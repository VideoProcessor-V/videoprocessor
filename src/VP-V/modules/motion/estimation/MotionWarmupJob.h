// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsPipelinePreparation.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/motion/estimation/ShaderCompileCounter.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>

#include <DebugLog.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

// Motion engine shader warm-up job and its renderer-facing controller (fix soak-shader, spec 4a). Copies the pattern of
// VpRebaseWarmup (RebaseWarmupJob.h): the job runs on the generic preparation worker, which owns a PRIVATE D3D11 device,
// the matcher, the interpolator, the rendered warps, a renderer and every texture it makes; the only shared object is
// libplacebo's thread-safe, content-addressed pl_cache. The render thread's own first use of the same shaders then finds
// the translated SPIR-V / HLSL / DXBC in that cache and skips the seconds-long translation.
//
// What is warmed, from the live contracts (MotionWarmup.h Contract):
//  (1) the matcher: an A -> A estimate and an A -> B estimate on worker-owned textures of the live plane formats and
//      sizes (the YUV, RGB-luma and luma-only paths differ only in the textures given), with the live matcher settings;
//      this builds D1 global motion, the pyramid, the search and refinement passes, the trust / occlusion passes;
//  (2) the interpolator's planes and passes (when interpolation or hiccup repair uses them) or the source warp;
//  (3) the 6d render variant: one private pl_render_image of the live frames with TWINS of the VP-owned hooks in the
//      live set (the cache hook and the output-encoding repair), which emit the same GLSL as the render device's;
//  (4) the rendered warp, the sigma-delta vector field and the extra's 1:1 render with the encoding repair.
// Not warmed (named, so the gate's Ready is read for what it covers): an NLS mapping in the warp geometry and the
// occlusion-mask hook (they need NLS state of the render device), the optical-flow producer (driver objects, no shaders).
namespace VpMotionWarmup
{
	// A plane's description from a live texture (empty for none).
	inline PlaneDesc Describe(pl_tex tex)
	{
		PlaneDesc d;
		if (!tex)
			return d;
		d.format = tex->params.format ? tex->params.format->name : "";
		d.w = tex->params.w;
		d.h = tex->params.h;
		return d;
	}

	// The render part of the contract from the live frames (the entrance's image and target).
	inline void DescribeRender(Contract& c, const pl_frame& source, const pl_frame& target)
	{
		c.hasRender = source.num_planes > 0 && target.num_planes > 0 && source.planes[0].texture && target.planes[0].texture;
		if (!c.hasRender)
			return;
		c.source = Describe(source.planes[0].texture);
		c.target = Describe(target.planes[0].texture);
		c.sourcePlanes = source.num_planes;
		c.targetPlanes = target.num_planes;
		c.reprSys = static_cast<int>(target.repr.sys);
		c.reprLevels = static_cast<int>(target.repr.levels);
		c.reprAlpha = static_cast<int>(target.repr.alpha);
		c.bitDepth = target.repr.bits.sample_depth;
		c.colorDepth = target.repr.bits.color_depth;
		c.primaries = static_cast<int>(target.color.primaries);
		c.transfer = static_cast<int>(target.color.transfer);
	}

	namespace detail
	{
		inline pl_tex MakeTexture(pl_gpu gpu, const PlaneDesc& d)
		{
			const pl_fmt format = d.format.empty() ? nullptr : pl_find_named_fmt(gpu, d.format.c_str());
			if (!format || d.w <= 0 || d.h <= 0)
				return nullptr;
			pl_tex_params p{};
			p.w = d.w;
			p.h = d.h;
			p.format = format;
			p.sampleable = (format->caps & PL_FMT_CAP_SAMPLEABLE) != 0;
			p.renderable = (format->caps & PL_FMT_CAP_RENDERABLE) != 0;
			p.storable = (format->caps & PL_FMT_CAP_STORABLE) != 0;
			p.blit_src = p.blit_dst = (format->caps & PL_FMT_CAP_BLITTABLE) != 0;
			p.host_writable = true;
			pl_tex tex = pl_tex_create(gpu, &p);
			if (tex)
			{
				const float grey[4] = { 0.25f, 0.5f, 0.5f, 1.0f };
				pl_tex_clear(gpu, tex, grey);
			}
			return tex;
		}
	}

	// One request: CPU snapshots of the live frames and render parameters (hooks, callbacks and the info sink are
	// dropped by the copy), the contract, and the adapter facts of the render device.
	struct Job
	{
		NlsPipelinePreparation::Request base;
		Contract contract;
		LUID adapter{};
		int featureLevel = 0;
		bool noCompute = false;
		bool extrasHooks = false;

		// Throws (std::runtime_error / bad_alloc) when a frame carries state the snapshot refuses: the caller then records a
		// failed warm-up of this key (the gate retries, then lets the engine through on demand, visibly).
		Job(const pl_frame& source, const pl_frame& target, const pl_render_params& params, const Contract& c)
			: base(source, target, params, std::string()), contract(c) {}

		// Everything the worker built, destroyed in the reverse order of creation and before the device.
		struct Owned
		{
			pl_d3d11 device = nullptr;
			pl_renderer renderer = nullptr;
			std::unique_ptr<Dejudder::MotionWarp> matcher;
			std::unique_ptr<Interpolator::FrameInterpolator> interpolator;
			std::unique_ptr<DejudderRendered::Warp> warp;
			std::unique_ptr<DejudderRendered::VectorField> vectors;
			std::unique_ptr<DejudderRendered::Cache> cache;
			std::unique_ptr<OutputEncodingRepair::Hook> repair;
			pl_tex planes[4] = {};   // A luma, A chroma, B luma, B chroma
			Job& job;
			explicit Owned(Job& j) : job(j) {}
			~Owned()
			{
				if (!device)
					return;
				pl_gpu gpu = device->gpu;
				if (cache)
					cache->Release();
				vectors.reset();
				warp.reset();
				interpolator.reset();
				matcher.reset();
				for (pl_tex& tex : planes)
					pl_tex_destroy(gpu, &tex);
				job.base.source.Destroy(gpu);
				job.base.target.Destroy(gpu);
				pl_renderer_destroy(&renderer);
				pl_d3d11_destroy(&device);
			}
		};

		// True when the matcher (the dominant compile) was warmed; the optional steps log their own failure and go on.
		bool Compile(pl_cache sharedCache)
		{
			Owned owned(*this);
			pl_d3d11_params p = pl_d3d11_default_params;
			p.adapter_luid = adapter;
			p.no_compute = noCompute;
			p.min_feature_level = p.max_feature_level = featureLevel;
			owned.device = pl_d3d11_create(nullptr, &p);
			if (!owned.device)
				return false;
			pl_gpu gpu = owned.device->gpu;
			pl_gpu_set_cache(gpu, sharedCache);
			owned.renderer = pl_renderer_create(nullptr, gpu);
			if (!owned.renderer || !base.source.Create(gpu) || !base.target.Create(gpu))
				return false;
			const bool matched = WarmMatcher(owned, gpu);
			if (!matched)
				return false;
			Optional("interpolator", [&] { return WarmInterpolator(owned, gpu); });
			Optional("render variant", [&] { return WarmRender(owned, gpu); });
			pl_gpu_finish(gpu);
			return true;
		}

	private:
		template <class Step>
		void Optional(const char* what, Step step)
		{
			bool ok = false;
			try { ok = step(); }
			catch (const std::exception& error) { DebugLog::Log("Motion warm-up: %s threw (%s)", what, error.what()); }
			if (!ok)
				DebugLog::Log("Motion warm-up: the %s step did not complete; it compiles on demand when first used", what);
		}

		Dejudder::Planes Planes(const Owned& o, int index) const
		{
			Dejudder::Planes planes;
			planes.luma = o.planes[index * 2];
			planes.chroma = o.planes[index * 2 + 1];
			planes.chromaShiftX = contract.chromaShiftX;
			planes.chromaShiftY = contract.chromaShiftY;
			planes.fullRange = contract.fullRange;
			return planes;
		}

		bool WarmMatcher(Owned& o, pl_gpu gpu)
		{
			for (int i = 0; i < 2; ++i)
			{
				o.planes[i * 2] = detail::MakeTexture(gpu, contract.luma);
				if (!o.planes[i * 2])
					return false;
				if (!contract.chroma.format.empty() && !(o.planes[i * 2 + 1] = detail::MakeTexture(gpu, contract.chroma)))
					return false;
			}
			// A different clear colour for B, so the pair has something to match and the history passes run.
			const float other[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
			pl_tex_clear(gpu, o.planes[2], other);
			o.matcher.reset(new Dejudder::MotionWarp(nullptr, gpu, contract.matcher));
			o.matcher->SetPictureArea(0, 0, 0, 0);
			o.matcher->SetWarmUp(true);
			const Dejudder::Planes a = Planes(o, 0), b = Planes(o, 1);
			const int maskSlot = contract.hooks.occlusionMask ? 0 : -1;   // the live estimate writes B's mask only with the mask on
			const bool first = o.matcher->Estimate(a, a, maskSlot, false);
			const bool second = o.matcher->Estimate(a, b, maskSlot < 0 ? -1 : 1, false);
			o.matcher->SetWarmUp(false);
			return first || second;
		}

		bool WarmInterpolator(Owned& o, pl_gpu gpu)
		{
			if (!o.matcher || !o.matcher->Field())
				return false;
			const Dejudder::Planes a = Planes(o, 0), b = Planes(o, 1);
			if (!contract.interpolator)
			{
				Dejudder::Planes warped;
				return o.matcher->Warp(a, 0.5f, warped, true);   // the source warp path
			}
			o.interpolator.reset(new Interpolator::FrameInterpolator(nullptr, gpu));
			o.interpolator->SetGrain(static_cast<InterpolationPolicy::Grain>(contract.grain));
			Interpolator::Motion motion;
			motion.field = o.matcher->Field();
			motion.frameTrust = o.matcher->FrameTrust();
			motion.subField = o.matcher->SubField();
			motion.minTrustedShare = o.matcher->GetSettings().minTrustedShare;
			Dejudder::Planes out;
			return o.interpolator->Run(a, b, motion, 0.5f, InterpolationPolicy::Fallback::Hold, out);
		}

		bool WarmRender(Owned& o, pl_gpu gpu)
		{
			if (!contract.hasRender || !contract.hooks.cacheHook)
				return true;   // nothing of the render variant is wanted for this contract
			o.cache.reset(new DejudderRendered::Cache());
			o.repair.reset(new OutputEncodingRepair::Hook());
			o.repair->SetTarget(base.target.value.repr);
			std::vector<const pl_hook*> hooks;
			if (contract.hooks.encodingRepair)
				hooks.push_back(o.repair->Get());
			hooks.push_back(o.cache->Hook());
			pl_render_params params = base.options->params;
			params.hooks = hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());
			o.cache->Arm(1);
			pl_frame image = base.source.value;
			image.prev = image.next = nullptr;
			if (!pl_render_image(o.renderer, &image, &base.target.value, &params))
				return false;
			const pl_tex cached = o.cache->Texture(1);
			if (!cached || !contract.warpRendered || !o.matcher || !o.matcher->Field())
				return cached != nullptr;
			return WarmRenderedWarp(o, gpu, cached);
		}

		bool WarmRenderedWarp(Owned& o, pl_gpu gpu, pl_tex cached)
		{
			DejudderRendered::Geometry geometry;
			const pl_tex targetTex = base.target.value.planes[0].texture;
			const DejudderRendered::Rects rects = DejudderRendered::Rounded(base.source.value.crop, base.target.value.crop,
				static_cast<float>(targetTex ? targetTex->params.w : cached->params.w),
				static_cast<float>(targetTex ? targetTex->params.h : cached->params.h));
			geometry.sourceCrop = rects.source;
			geometry.targetCrop = rects.target;
			const Dejudder::Settings& m = o.matcher->GetSettings();
			o.warp.reset(new DejudderRendered::Warp(nullptr, gpu));
			pl_tex warped = nullptr;
			if (!o.warp->Run(cached, o.matcher->Field(), o.matcher->FrameTrust(), m.minTrustedShare, 0.5f, geometry, warped,
				o.matcher->SubField(), &m, o.matcher->Camera(), o.matcher->PixelMask()))
				return false;
			o.vectors.reset(new DejudderRendered::VectorField(nullptr, gpu));
			pl_tex vectorsOut = nullptr;
			if (!o.vectors->Run(o.matcher->Field(), o.matcher->FrameTrust(), m.minTrustedShare, 0.5f, geometry, cached->params.w,
				cached->params.h, vectorsOut, o.matcher->SubField(), &m, o.matcher->Camera()))
				return false;
			// The extra: the warped picture 1:1 with only the OUTPUT-stage hooks (the encoding repair).
			std::vector<const pl_hook*> outputHooks;
			if (contract.hooks.encodingRepair)
				outputHooks.push_back(o.repair->Get());
			std::vector<const pl_hook*> kept;
			const pl_render_params extra = DejudderRendered::OutputOnly(base.options->params, outputHooks, kept);
			pl_frame frame = DejudderRendered::Frame(warped, o.cache->Repr(), o.cache->Color());
			return pl_render_image(o.renderer, &frame, &base.target.value, &extra);
		}
	};

	// The renderer's live facts for one frame (references; nothing is kept).
	struct Context
	{
		const pl_frame& source;
		const pl_frame& target;
		const pl_render_params& params;
		ID3D11Device* device;          // the render device: the adapter and feature level of the worker's own
		pl_cache cache;                // the shared libplacebo cache the worker compiles into
		bool cacheEnabled;             // false: the render device does not use the cache, nothing to warm
		bool noCompute;
		VpShaderCompile::WorkerBracket* bracket;   // the job's bracket for the render-thread compile counter (may be null)
	};

	// Hands one key to the worker. True when the worker took it (or recorded its failure).
	inline bool Submit(NlsPipelinePreparation& worker, const std::string& key, const std::string& label,
		const Context& context, const Contract& contract)
	{
		try
		{
			auto job = std::make_shared<Job>(context.source, context.target, context.params, contract);
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC description{};
			if (!context.device || FAILED(context.device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) ||
				FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) || FAILED(adapter->GetDesc(&description)))
				throw std::runtime_error("preparation adapter unavailable");
			job->adapter = description.AdapterLuid;
			job->featureLevel = context.device->GetFeatureLevel();
			job->noCompute = context.noCompute;
			const pl_cache sharedCache = context.cache;
			VpShaderCompile::WorkerBracket* const bracket = context.bracket;
			return worker.Submit(key, [job, sharedCache, label, bracket]() {
				const auto start = std::chrono::steady_clock::now();
				bool prepared = false;
				try
				{
					if (bracket)
					{
						VpShaderCompile::WorkerJobScope scope(*bracket, sharedCache);
						prepared = job->Compile(sharedCache);
					}
					else
						prepared = job->Compile(sharedCache);
				}
				catch (const std::exception& error)
				{
					DebugLog::Log("Motion shader warm-up threw (%s)", error.what());
				}
				DebugLog::Log("VP motion background warm-up: target=%s thread=%lu ready=%d elapsed_ms=%.2f",
					label.c_str(), GetCurrentThreadId(), prepared ? 1 : 0,
					std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
				return prepared;
			});
		}
		catch (const std::exception& error)
		{
			DebugLog::Log("Motion shader warm-up rejected for %s (%s)", label.c_str(), error.what());
			return worker.Submit(key, [] { return false; });
		}
	}

	// The renderer-facing side: the gate, the worker, the cached key and the answer for the estimate, behind ONE call per
	// frame (render thread only). The host keeps generic call sites.
	class Controller
	{
	public:
		struct Outcome
		{
			bool hold = false;               // the engine's estimate stays on the current path
			bool fallbackChanged = false;    // sync `fallback` into the fallback registry (state change only)
			FallbackCatalog::Decision fallback;
		};

		// `wanted`: the motion engine may be used for this source (Wanted()). `contract`: the live contract, already built.
		Outcome Frame(bool wanted, const Contract& contract, const Context& context)
		{
			Outcome out;
			if (!wanted)
			{
				Idle(out);
				allow.store(true, std::memory_order_release);
				return out;
			}
			const KeyInfo& k = Refresh(contract);
			const double now = Now();
			Step step;
			if (!context.cacheEnabled)
				step = gate.Skip("the shader cache is disabled by a diagnostic setting", k.label);
			else
				step = gate.Evaluate(true, k.key, k.label, k.key.empty() ? Status::Missing : Lookup(k.key), now);
			if (step.submit && now >= submitHoldoff && !Submit(worker, k.key, k.label, context, contract))
				submitHoldoff = now + 0.25;   // refused (worker busy or stopping): do not rebuild the job every frame
			if (!step.log.empty())
				DebugLog::Log("%s", step.log.c_str());
			pending.store(step.pending, std::memory_order_release);
			Publish(out, step.status);
			allow.store(step.allow, std::memory_order_release);
			out.hold = !step.allow;
			return out;
		}

		// The estimate gate (render thread): false until a frame evaluated the key to Ready (or a visible bypass).
		bool AllowsEstimate() const { return allow.load(std::memory_order_acquire); }
		bool Pending() const { return pending.load(std::memory_order_acquire); }
		// Joins the worker; before the shared cache or this DLL goes away.
		void Stop() { worker.Stop(); }
		// A device / settings generation change: the compiled variants no longer apply.
		void Reset()
		{
			gate.Reset();
			info = KeyInfo();
			allow.store(false, std::memory_order_release);
		}
		// Entering the Original pathway (idempotent): no announcement, nothing held.
		Outcome EnterOriginalPathway()
		{
			Outcome out;
			pending.store(false, std::memory_order_release);
			Idle(out);
			allow.store(true, std::memory_order_release);
			return out;
		}

	private:
		struct KeyInfo
		{
			bool valid = false;
			unsigned long long signature = 0;
			std::string key, label;
		};

		static double Now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

		const KeyInfo& Refresh(const Contract& c)
		{
			const unsigned long long signature = Signature(c);
			if (!info.valid || signature != info.signature)
			{
				info.signature = signature;
				info.key = signature ? MakeKey(c) : std::string();
				info.label = Label(c);
				info.valid = true;
			}
			return info;
		}

		Status Lookup(const std::string& key) const
		{
			switch (worker.Get(key))
			{
			case NlsPipelinePreparation::Status::Pending: return Status::Pending;
			case NlsPipelinePreparation::Status::Ready: return Status::Ready;
			case NlsPipelinePreparation::Status::Failed: return Status::Failed;
			default: return Status::Missing;
			}
		}

		void Publish(Outcome& out, const std::string& status)
		{
			const bool engagedNow = !status.empty();
			if (engagedNow == engaged && status == lastStatus)
				return;
			engaged = engagedNow;
			lastStatus = status;
			out.fallbackChanged = true;
			out.fallback = FallbackDecision(status);
		}

		void Idle(Outcome& out)
		{
			if (!engaged)
				return;
			pending.store(false, std::memory_order_release);
			gate.Evaluate(false, std::string(), std::string(), Status::Missing, 0.0);
			Publish(out, std::string());
		}

		NlsPipelinePreparation worker;
		Gate gate;
		std::atomic<bool> pending{ false };
		std::atomic<bool> allow{ false };
		KeyInfo info;
		bool engaged = false;
		std::string lastStatus;
		double submitHoldoff = 0.0;
	};
}
