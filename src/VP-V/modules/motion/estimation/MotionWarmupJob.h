// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsPipelinePreparation.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/core/WarmCacheMarker.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/RenderedWarp.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/motion/consumers/OcclusionMaskHook.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>

#include <DebugLog.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <set>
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
// The occlusion-mask hook and the NLS user shader are twinned too when the contract has them (the NLS shader text comes from the
// renderer; the twin parses it on the private device). A twin that cannot be built, and a live hook that has no twin, is named in
// ONE log line ("Motion warm-up: not warmed: ..."): the gate then treats the key as Ready for the parts warmed only, and the
// render-thread compile counter stays the judge. The optical-flow producer has no shaders (driver objects).
//
// Worker entry points: Job (the job type), Job::Compile, Submit (the submit function), Job::CreateDevice (the private-device
// factory), Job::BuildRepairTwin / BuildCacheTwin / BuildOcclusionTwin / BuildNlsTwin (the hook-twin builders), Controller.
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

	// The render part of the contract from the live frames (the entrance's image and target): the target format and a signature
	// of the frames' colour contract.
	inline void DescribeRender(Contract& c, const pl_frame& source, const pl_frame& target)
	{
		c.targetFormat.clear();
		c.renderSignature = 0;
		if (source.num_planes <= 0 || target.num_planes <= 0 || !source.planes[0].texture || !target.planes[0].texture)
			return;
		c.targetFormat = Describe(target.planes[0].texture).format;
		detail::HashSink sink;
		for (const pl_frame* frame : { &source, &target })
		{
			sink.Int(frame->num_planes);
			sink.Text(Describe(frame->planes[0].texture).format.c_str());
			sink.Int(static_cast<long long>(frame->repr.sys));
			sink.Int(static_cast<long long>(frame->repr.levels));
			sink.Int(static_cast<long long>(frame->repr.alpha));
			sink.Int(frame->repr.bits.sample_depth);
			sink.Int(frame->repr.bits.color_depth);
			sink.Int(static_cast<long long>(frame->color.primaries));
			sink.Int(static_cast<long long>(frame->color.transfer));
		}
		c.renderSignature = sink.hash;
	}

	// What only the job needs (not part of the key): the matcher's plane descriptions and settings, the NLS facts.
	struct Plan
	{
		PlaneDesc luma, chroma;
		bool fullRange = false;
		Dejudder::Settings matcher;
		NlsMaskMapping::Mapping nls;
		pl_rect2df nlsDomain{};
		std::string nlsShader;   // the NLS user shader text (parameters applied), or empty
	};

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

	// Persistent contract identity across renderer restarts (preserves `revision` so in-session
	// device/settings revision bumps still force a fresh warm-up, while fresh startups at the
	// initial revision match the persisted cache marker). Skips NLS user shaders since external
	// shader text on disk can change without a rebuild.
	inline std::string PersistentKey(const Contract& c)
	{
		if (c.nlsMapping)
			return std::string();
		return MakeKey(c);
	}

	inline std::string PersistentKey(
		const Contract& c,
		LUID adapterLuid,
		int featureLevel,
		bool noCompute,
		bool hasDeviceEnv = true)
	{
		std::string base = PersistentKey(c);
		if (base.empty() || (!hasDeviceEnv && !noCompute))
			return base;
		base += VpWarmCacheMarker::FormatAdapterEnvTag(
			adapterLuid.HighPart, adapterLuid.LowPart, featureLevel, noCompute);
		return base;
	}

	inline std::string PersistentKey(const Contract& c, ID3D11Device* device, bool noCompute)
	{
		std::string base = PersistentKey(c);
		if (base.empty() || (!device && !noCompute))
			return base;
		LUID luid{};
		int fl = 0;
		if (device)
		{
			fl = static_cast<int>(device->GetFeatureLevel());
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC desc{};
			if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) &&
				SUCCEEDED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) &&
				SUCCEEDED(adapter->GetDesc(&desc)))
			{
				luid = desc.AdapterLuid;
			}
		}
		return PersistentKey(c, luid, fl, noCompute, device != nullptr);
	}

	// One request: CPU snapshots of the live frames and render parameters (hooks, callbacks and the info sink are
	// dropped by the copy), the contract, the plan, and the adapter facts of the render device.
	struct Job
	{
		NlsPipelinePreparation::Request base;
		Contract contract;
		Plan plan;
		LUID adapter{};
		int featureLevel = 0;
		bool noCompute = false;
		bool hasDeviceEnv = false;
		std::shared_ptr<std::atomic<bool>> cancel;
		std::vector<uint8_t> seedBlob;

		bool Cancelled() const { return cancel && cancel->load(std::memory_order_acquire); }

		// Throws (std::runtime_error / bad_alloc) when a frame carries state the snapshot refuses: the caller then records a
		// failed warm-up of this key (the gate retries, then lets the engine through on demand, visibly).
		Job(const pl_frame& source, const pl_frame& target, const pl_render_params& params, const Contract& c, const Plan& p)
			: base(source, target, params, std::string()), contract(c), plan(p) {}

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
			std::unique_ptr<OcclusionMask::Hook> occlusion;
			const pl_hook* nls = nullptr;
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
				if (nls)
					pl_mpv_user_shader_destroy(&nls);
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

		// The private-device factory: the render device's adapter and feature level, and the JOB'S OWN pl_cache (never the renderer's:
		// the worker writes nothing into the shared cache; the render thread adopts the serialized result between frames).
		bool CreateDevice(Owned& o, pl_cache privateCache) const
		{
			pl_d3d11_params p = pl_d3d11_default_params;
			p.adapter_luid = adapter;
			p.no_compute = noCompute;
			p.min_feature_level = p.max_feature_level = featureLevel;
			o.device = pl_d3d11_create(nullptr, &p);
			if (!o.device)
				return false;
			pl_gpu_set_cache(o.device->gpu, privateCache);
			o.renderer = pl_renderer_create(nullptr, o.device->gpu);
			return o.renderer != nullptr;
		}

		// True when the matcher (the dominant compile) was warmed; the optional steps log their own failure and go on. The compiled
		// shaders are serialized (pl_cache_save of the job's private cache) into `blob` for the render thread to adopt.
		bool Compile(std::vector<uint8_t>& blob)
		{
			VpSkeleton::VramUsers::SuppressThreadScope vramSuppress;
			GpuAttribution::SuppressThreadScope attrSuppress;
			if (Cancelled())
				return false;
			// Declared before `owned` so `pl_d3d11_destroy` finishes before the seed-backed cache tears down.
			// Serves pre-existing shaders from `seedBlob` on demand (zero redundant D3DCompile) while
			// tracking ONLY the exact shader keys used/compiled by this contract for WriteMarker.
			VpWarmCacheMarker::SeedBackedPrivateCache priv(seedBlob);
			std::vector<uint8_t>().swap(seedBlob);
			if (!priv.cache || Cancelled())
				return false;
			Owned owned(*this);
			if (!CreateDevice(owned, priv.cache))
				return false;
			if (Cancelled())
				return false;
			pl_gpu gpu = owned.device->gpu;
			if (!WarmMatcher(owned, gpu))
				return false;
			if (Cancelled())
				return false;
			Optional("interpolator", [&] { return WarmInterpolator(owned, gpu); });
			if (Cancelled())
				return false;
			// Release interpolator and matcher input planes before any render-variant allocations to
			// minimize peak private-device VRAM at 4K.
			owned.interpolator.reset();
			for (pl_tex& tex : owned.planes)
				pl_tex_destroy(gpu, &tex);
			if (contract.warp || !contract.hooks.empty() || contract.nlsMapping)
			{
				Optional("render variant", [&] { return WarmRender(owned, gpu); });
				if (Cancelled())
					return false;
			}
			pl_gpu_finish(gpu);
			if (Cancelled())
				return false;
			const bool envKnown = hasDeviceEnv || adapter.HighPart != 0 || adapter.LowPart != 0 ||
				featureLevel != 0 || noCompute;
			const std::string pkey = PersistentKey(contract, adapter, featureLevel, noCompute, envKnown);
			const std::vector<uint64_t> usedSeedKeys = priv.UsedSeedKeys();
			const uint64_t markerKey = pkey.empty()
				? 0
				: VpWarmCacheMarker::WriteMarkerWithExtraKeys(priv.cache, "motion", pkey, usedSeedKeys);
			if (!pkey.empty() && markerKey == 0)
				DebugLog::Log("Motion warm-up: warm-cache marker write failed (%d objects in private cache, %zu seed hits)",
					pl_cache_objects(priv.cache), usedSeedKeys.size());
			VpWarmCacheMarker::SaveDeltaBlob(priv.cache, priv.SeedKeys(), markerKey, blob);
			return true;
		}

		// ---- the hook-twin builders: the same classes as the render device's, so they emit the same GLSL ----
		static constexpr const char* kRepairName = "encoding_repair";
		static constexpr const char* kCacheName = "dejudder_cache";
		static constexpr const char* kOcclusionName = "occlusion_mask";
		static constexpr const char* kNlsName = "nls";

		const pl_hook* BuildRepairTwin(Owned& o) const
		{
			o.repair.reset(new OutputEncodingRepair::Hook());
			o.repair->SetTarget(base.target.value.repr);
			return o.repair->Get();
		}
		const pl_hook* BuildCacheTwin(Owned& o) const
		{
			o.cache.reset(new DejudderRendered::Cache());
			return o.cache->Hook();
		}
		// B's mask from the second estimate (slot 0); null when the matcher made none.
		const pl_hook* BuildOcclusionTwin(Owned& o) const
		{
			const pl_tex mask = o.matcher ? o.matcher->Occlusion(0) : nullptr;
			if (!mask)
				return nullptr;
			o.occlusion.reset(new OcclusionMask::Hook());
			o.occlusion->SetFrame(mask, base.source.value.crop, base.target.value.crop);
			if (plan.nls.valid)
				o.occlusion->SetNls(plan.nls, plan.nlsDomain);
			return o.occlusion->Get();
		}
		// The NLS user shader parsed on the private device; null when the contract has no NLS or its text is not available.
		const pl_hook* BuildNlsTwin(Owned& o, pl_gpu gpu) const
		{
			if (!contract.nlsMapping || plan.nlsShader.empty())
				return nullptr;
			o.nls = pl_mpv_user_shader_parse(gpu, plan.nlsShader.data(), plan.nlsShader.size());
			return o.nls;
		}

	private:
		template <class Step>
		void Optional(const char* what, Step step)
		{
			bool ok = false;
			try { ok = step(); }
			catch (const std::exception& error) { DebugLog::Log("Motion warm-up: %s threw (%s)", what, error.what()); }
			if (!ok && !Cancelled())
				DebugLog::Log("Motion warm-up: the %s step did not complete; it compiles on demand when first used", what);
		}

		Dejudder::Planes Planes(const Owned& o, int index) const
		{
			Dejudder::Planes planes;
			planes.luma = o.planes[index * 2];
			planes.chroma = o.planes[index * 2 + 1];
			planes.chromaShiftX = static_cast<int>(contract.chromaShiftX);
			planes.chromaShiftY = static_cast<int>(contract.chromaShiftY);
			planes.fullRange = plan.fullRange;
			return planes;
		}

		bool WarmMatcher(Owned& o, pl_gpu gpu)
		{
			if (Cancelled())
				return false;
			for (int i = 0; i < 2; ++i)
			{
				o.planes[i * 2] = detail::MakeTexture(gpu, plan.luma);
				if (!o.planes[i * 2])
					return false;
				if (!plan.chroma.format.empty() && !(o.planes[i * 2 + 1] = detail::MakeTexture(gpu, plan.chroma)))
					return false;
			}
			if (Cancelled())
				return false;
			// A different clear colour for B, so the pair has something to match and the history passes run.
			const float other[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
			pl_tex_clear(gpu, o.planes[2], other);
			o.matcher.reset(new Dejudder::MotionWarp(nullptr, gpu, plan.matcher));
			o.matcher->SetPictureArea(0, 0, 0, 0);
			o.matcher->SetWarmUp(true);
			const Dejudder::Planes a = Planes(o, 0), b = Planes(o, 1);
			const int maskSlot = (contract.occlusionMask || contract.interpolator) ? 0 : -1;
			const bool first = !Cancelled() && o.matcher->Estimate(a, a, maskSlot, false);
			if (Cancelled())
			{
				o.matcher->SetWarmUp(false);
				return false;
			}
			const bool second = o.matcher->Estimate(a, b, maskSlot < 0 ? -1 : 0, false);
			if ((first || second) && !Cancelled())
				(void)o.matcher->WarmSnapshot();
			o.matcher->SetWarmUp(false);
			return !Cancelled() && (first || second);
		}

		bool WarmInterpolator(Owned& o, pl_gpu gpu)
		{
			if (Cancelled())
				return false;
			if (!contract.interpolator && !contract.dejudderConfigured)
				return true;   // neither interpolation nor de-judder source warp is configured (e.g. sigma-delta-only demand)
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
			motion.occlusionB = o.matcher->Occlusion(0);
			motion.softOcclusion = true;
			motion.minTrustedShare = o.matcher->GetSettings().minTrustedShare;
			Dejudder::Planes out;
			return o.interpolator->Run(a, b, motion, 0.5f, InterpolationPolicy::Fallback::Hold, out);
		}

		bool WarmRender(Owned& o, pl_gpu gpu)
		{
			if (Cancelled())
				return false;
			// The hooks in the live chain's order, each as its twin; whatever has none is named, once, below.
			std::vector<const pl_hook*> hooks;
			std::string notWarmed;
			if (const pl_hook* nls = BuildNlsTwin(o, gpu))
				hooks.push_back(nls);
			else if (contract.nlsMapping)
				notWarmed += " nls(no shader text or parse failed)";
			for (const std::string& name : contract.hooks)
			{
				if (name == kNlsName)
					continue;   // handled above
				const pl_hook* twin = name == kRepairName ? BuildRepairTwin(o) : name == kCacheName ? BuildCacheTwin(o) :
					name == kOcclusionName ? BuildOcclusionTwin(o) : nullptr;
				if (twin)
					hooks.push_back(twin);
				else
					notWarmed += " " + name;
			}
			if (!notWarmed.empty())
				DebugLog::Log("Motion warm-up: not warmed:%s (no twin on the worker, or it could not be built); "
					"those compile on first use and are counted by the shader-compile counter", notWarmed.c_str());
			if (!o.cache)
				return true;   // no rendered-picture cache in the live chain: nothing of the 6d variant to warm
			if (Cancelled())
				return false;
			if (!base.source.Create(gpu) || !base.target.Create(gpu))
				return false;
			if (Cancelled())
				return false;
			pl_render_params params = base.options->params;
			params.hooks = hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());
			o.cache->Arm(1);
			pl_frame image = base.source.value;
			image.prev = image.next = nullptr;
			if (!pl_render_image(o.renderer, &image, &base.target.value, &params))
				return false;
			if (Cancelled())
				return false;
			const pl_tex cached = o.cache->Texture(1);
			if (!cached || !contract.warp || !o.matcher || !o.matcher->Field())
				return cached != nullptr;
			return WarmRenderedWarp(o, gpu, cached, hooks);
		}

		bool WarmRenderedWarp(Owned& o, pl_gpu gpu, pl_tex cached, const std::vector<const pl_hook*>& hooks)
		{
			if (Cancelled())
				return false;
			DejudderRendered::Geometry geometry;
			const pl_tex targetTex = base.target.value.planes[0].texture;
			const DejudderRendered::Rects rects = DejudderRendered::Rounded(base.source.value.crop, base.target.value.crop,
				static_cast<float>(targetTex ? targetTex->params.w : cached->params.w),
				static_cast<float>(targetTex ? targetTex->params.h : cached->params.h));
			geometry.sourceCrop = rects.source;
			geometry.targetCrop = rects.target;
			geometry.nls = plan.nls;
			geometry.nlsDomain = plan.nlsDomain;
			const Dejudder::Settings& m = o.matcher->GetSettings();
			o.warp.reset(new DejudderRendered::Warp(nullptr, gpu));
			pl_tex warped = nullptr;
			if (!o.warp->Run(cached, o.matcher->Field(), o.matcher->FrameTrust(), m.minTrustedShare, 0.5f, geometry, warped,
				o.matcher->SubField(), &m, o.matcher->Camera(), o.matcher->PixelMask()))
				return false;
			if (Cancelled())
				return false;
			o.vectors.reset(new DejudderRendered::VectorField(nullptr, gpu));
			pl_tex vectorsOut = nullptr;
			if (!o.vectors->Run(o.matcher->Field(), o.matcher->FrameTrust(), m.minTrustedShare, 0.5f, geometry, cached->params.w,
				cached->params.h, vectorsOut, o.matcher->SubField(), &m, o.matcher->Camera()))
				return false;
			// Release vector-field scratch before the final rendered-warp output pass; keep o.matcher alive until
			// pl_render_image finishes because o.occlusion (PL_HOOK_OUTPUT) samples o.matcher->Occlusion(0).
			o.vectors.reset();
			if (Cancelled())
				return false;
			// The extra: the warped picture 1:1 with only the OUTPUT-stage hooks (matching DejudderExtrasPresent.cpp:
			// strip OutputEncodingRepair when no PRE_OUTPUT hook/target LUT triggers it, and clear target LUT/apply targetCrop).
			std::vector<const pl_hook*> kept;
			pl_render_params extra = DejudderRendered::OutputOnly(base.options->params, hooks, kept);
			if (o.repair)
			{
				const auto repairHook = std::find(kept.begin(), kept.end(), o.repair->Get());
				if (repairHook != kept.end())
				{
					std::vector<const pl_hook*> withoutRepair(kept);
					withoutRepair.erase(withoutRepair.begin() + (repairHook - kept.begin()));
					// VPV-FALLBACK motion-warmup-output-repair: OutputEncodingRepair::Needed query on private warm-up renderer; warm-up failures surface via MotionWarmup::Controller
					const pl_render_errors errors = pl_renderer_get_errors(o.renderer);
					if (!OutputEncodingRepair::Needed(withoutRepair, &errors, PL_LUT_UNKNOWN, nullptr))
						kept = std::move(withoutRepair);
					extra.hooks = kept.empty() ? nullptr : kept.data();
					extra.num_hooks = static_cast<int>(kept.size());
				}
			}
			pl_frame frame = DejudderRendered::Frame(warped, o.cache->Repr(), o.cache->Color());
			pl_frame target = base.target.value;
			target.crop = geometry.targetCrop;
			target.lut = nullptr;
			target.lut_type = PL_LUT_UNKNOWN;
			const bool ok = pl_render_image(o.renderer, &frame, &target, &extra);
			o.occlusion.reset();
			o.matcher.reset();
			return ok;
		}
	};

	// The renderer's live facts for one frame (references; nothing is kept).
	struct Context
	{
		const pl_frame& source;
		const pl_frame& target;
		const pl_render_params& params;
		ID3D11Device* device;          // the render device: the adapter and feature level of the worker's own
		pl_cache cache;                // the renderer's shared libplacebo cache (adoption target; the worker never writes it)
		bool cacheEnabled;             // false: the render device does not use the cache, nothing to warm
		bool noCompute;
	};

	// The serialized caches the worker has finished, waiting for the render thread to adopt them (the worker writes only here).
	struct Published
	{
		std::mutex mutex;
		std::map<std::string, std::vector<uint8_t>> blobs;
		std::atomic<bool> any{ false };
	};

	// #1131 #4: re-check cooperative cancellation INSIDE published.mutex so a concurrent
	// Controller::Reset / Cancel cannot clear published.blobs before a cancelled worker publishes.
	inline bool PublishBlobIfNotCancelled(
		Published& published,
		const std::string& key,
		std::vector<uint8_t>&& blob,
		const std::atomic<bool>* cancel)
	{
		std::lock_guard<std::mutex> lock(published.mutex);
		if (cancel != nullptr && cancel->load(std::memory_order_acquire))
			return false;
		published.blobs[key] = std::move(blob);   // published BEFORE the worker reports Ready
		published.any.store(true, std::memory_order_release);
		return true;
	}

	// Hands one key to the worker. True when the worker took it (or recorded its failure).
	inline bool Submit(NlsPipelinePreparation& worker, const std::string& key, const std::string& label,
		const Context& context, const Contract& contract, const Plan& plan,
		const std::shared_ptr<Published>& published,
		const std::shared_ptr<std::atomic<bool>>& cancel = nullptr)
	{
		try
		{
			auto job = std::make_shared<Job>(context.source, context.target, context.params, contract, plan);
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC description{};
			if (!context.device || FAILED(context.device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) ||
				FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) || FAILED(adapter->GetDesc(&description)))
				throw std::runtime_error("preparation adapter unavailable");
			job->adapter = description.AdapterLuid;
			job->featureLevel = context.device->GetFeatureLevel();
			job->noCompute = context.noCompute;
			job->hasDeviceEnv = true;
			job->cancel = cancel;
			if (context.cache && pl_cache_objects(context.cache) > 0)
			{
				const size_t required = pl_cache_save(context.cache, nullptr, 0);
				if (required > 0)
				{
					job->seedBlob.resize(required);
					const size_t written = pl_cache_save(context.cache, job->seedBlob.data(), job->seedBlob.size());
					if (written != required)
						job->seedBlob.clear();
				}
			}
			return worker.Submit(key, [job, label, published, key]() {
				const auto start = std::chrono::steady_clock::now();
				bool prepared = false;
				std::vector<uint8_t> blob;
				try
				{
					prepared = !job->Cancelled() && job->Compile(blob);
				}
				catch (const std::exception& error)
				{
					DebugLog::Log("Motion shader warm-up threw (%s)", error.what());
				}
				bool cancelled = job->Cancelled();
				if (prepared && !cancelled)
				{
					if (!PublishBlobIfNotCancelled(*published, key, std::move(blob), job->cancel.get()))
					{
						cancelled = true;
						prepared = false;
					}
				}
				else
				{
					prepared = false;
				}
				DebugLog::Log("VP motion background warm-up: target=%s thread=%lu ready=%d cancelled=%d elapsed_ms=%.2f",
					label.c_str(), GetCurrentThreadId(), prepared ? 1 : 0, cancelled ? 1 : 0,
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

	// The renderer-facing side: the gate, the worker and the cached key, in two calls (render thread only).
	//  - Prepare (once per picture, from the entrance planner): computes the key and hands it to the worker whenever the motion
	//    engine MAY be used. Silent apart from one log line per key; it never holds anything and never shows a fallback.
	//  - Engage (whenever the engine is about to be USED: its estimate, the estimate ahead, the idle keeper): every hold goes through
	//    Gate::Evaluate, the hold-budget epoch starts at the first held frame (the source's very first frame included). The
	//    "motion warm-up" fallback and the "preparing" flag exist only while an engagement is requested and held.
	class Controller
	{
	public:
		Controller() = default;
		~Controller() { Stop(); }
		Controller(const Controller&) = delete;
		Controller& operator=(const Controller&) = delete;
		void SetReaperOwnerId(uint64_t ownerId) noexcept { reaperOwnerId = ownerId; }
		uint64_t ReaperOwnerId() const noexcept { return reaperOwnerId; }

		struct Outcome
		{
			bool hold = false;               // the engagement stays on the current path
			bool fallbackChanged = false;    // sync `fallback` into the fallback registry (state change only)
			FallbackCatalog::Decision fallback;
		};

		// `wanted`: the motion engine may be used for this source (Wanted()); makePlan() builds the job-only inputs (called only
		// when a job is submitted).
		template <class PlanFn>
		Outcome Prepare(bool wanted, const Contract& contract, const Context& context, PlanFn makePlan)
		{
			Outcome out;
			if (!engageSeen)
				Release(out);   // no engagement was requested since the last picture: nothing is held, nothing is shown
			engageSeen = false;
			if (!wanted || !contract.sceneCamera)
				CancelSceneCameraBackgroundWarmup(true);
			if (!wanted)
				return out;
			// Entry #40 Should-Fix 3 & 4: load/compile the 37 scene camera DXBC shaders (via disk pl_cache)
			// and prebuild the ~27 MB D3D11_1 device resources on an independent sceneCameraWorker job so
			// de-judder's motion warm-up is never delayed and first use does not hitch the drawing thread.
			if (contract.sceneCamera)
				EnsureSceneCameraBackgroundWarmup(context);
			prepared.store(true, std::memory_order_release);
			cacheEnabled.store(context.cacheEnabled, std::memory_order_release);
			const KeyInfo& k = Refresh(contract);
			if (k.key.empty() || !context.cacheEnabled)
				return out;
			if (Lookup(k.key) == Status::Missing && context.cache)
			{
				const std::string pkey = PersistentKey(contract, context.device, context.noCompute);
				if (!pkey.empty() && VpWarmCacheMarker::IsSatisfied(context.cache, "motion", pkey))
				{
					// Cancel any superseded background compile for a previous motion contract key
					// (never cancel the independent sceneCameraWorker).
					CancelMotionJob();
					if (activeWorker)
						activeWorker->Invalidate(false);
					RememberAdopted(k.key);
					gate.NoteReady(k.key);
					retry = false;
					if (loggedKey != k.key)
					{
						loggedKey = k.key;
						DebugLog::Log("Motion warm-up: %s already satisfied by shader cache; skipping background compile", k.label.c_str());
					}
					return out;
				}
			}
			const double now = Now();
			if (Lookup(k.key) == Status::Missing || retry)
			{
				if (now >= submitHoldoff)
				{
					if (stopped.load(std::memory_order_acquire))
					{
						submitHoldoff = now + 0.25;
					}
					else
					{
						if (!activeWorker)
							activeWorker = std::make_shared<NlsPipelinePreparation>();
						auto jobCancel = std::make_shared<std::atomic<bool>>(false);
						if (Submit(*activeWorker, k.key, k.label, context, contract, makePlan(), published, jobCancel))
						{
							AdoptCancelToken(std::move(jobCancel));
							retry = false;
							if (loggedKey != k.key)
							{
								loggedKey = k.key;
								DebugLog::Log("Motion warm-up: compiling %s in the background", k.label.c_str());
							}
						}
						else
						{
							// Worker busy or stopping: leave any already-running job uncancelled and retry after backoff.
							submitHoldoff = now + 0.25;
						}
					}
				}
			}
			return out;
		}

		// The engine is about to be used. hold = true: stay on the current path this time (visible while it lasts).
		Outcome Engage()
		{
			Outcome out;
			engageSeen = true;
			const double now = Now();
			Step step;
			if (!prepared.load(std::memory_order_acquire))
				// Before the first picture reached the entrance there is no key yet: hold, through the gate (the budget epoch starts
				// here, with the source's first frame), under a placeholder key that the real one replaces.
				step = gate.Evaluate(true, "unkeyed", "motion engine", Status::Missing, now);
			else if (!cacheEnabled.load(std::memory_order_acquire))
				step = gate.Skip("the shader cache is disabled by a diagnostic setting", info.label);
			else
				step = gate.Evaluate(true, info.key, info.label, info.key.empty() ? Status::Missing : Lookup(info.key), now);
			if (step.submit)
				retry = true;
			if (!step.log.empty())
				DebugLog::Log("%s", step.log.c_str());
			pending.store(step.pending, std::memory_order_release);
			Publish(out, step.status);
			out.hold = !step.allow;
			return out;
		}

		bool Pending() const { return pending.load(std::memory_order_acquire); }

		// Render thread, at FrameBegin and BEFORE the window opens (the call site skips the Original pathway; the blobs wait): loads
		// every finished blob into the renderer's shared cache through the counter, which attributes the added objects to the
		// worker. Returns the objects adopted.
		int Adopt(ShaderCompileCounter& counter, pl_cache shared)
		{
			if (!shared || !published->any.load(std::memory_order_acquire))
				return 0;
			std::map<std::string, std::vector<uint8_t>> taken;
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				taken.swap(published->blobs);
				published->any.store(false, std::memory_order_release);
			}
			int total = 0;
			for (auto& entry : taken)
			{
				total += counter.AdoptWorkerCache(shared, entry.second.data(), entry.second.size());
				RememberAdopted(entry.first);
				DebugLog::Log("Motion warm-up: adopted the compiled shaders (%zu bytes) into the shared cache", entry.second.size());
			}
			return total;
		}
		// Cooperative cancel (callable from any thread, e.g. BeforeStop): tells any in-flight job to stop at its next checkpoint.
		void Cancel()
		{
			std::lock_guard<std::mutex> lk(cancelMutex);
			if (activeCancel)
				activeCancel->store(true, std::memory_order_release);
			if (sceneCameraCancel)
				sceneCameraCancel->store(true, std::memory_order_release);
		}
		// Non-blocking teardown: cancels active jobs and retires self-contained workers to the bounded reaper
		// so Stop()+Destroy() never stalls on an in-flight D3DCompile call.
		void Stop()
		{
			stopped.store(true, std::memory_order_release);
			std::shared_ptr<std::atomic<bool>> cancelToRetire;
			std::shared_ptr<std::atomic<bool>> sceneCameraCancelToRetire;
			{
				std::lock_guard<std::mutex> lk(cancelMutex);
				cancelToRetire = activeCancel;
				if (activeCancel)
					activeCancel->store(true, std::memory_order_release);
				activeCancel.reset();
				sceneCameraCancelToRetire = sceneCameraCancel;
				if (sceneCameraCancel)
					sceneCameraCancel->store(true, std::memory_order_release);
				sceneCameraCancel.reset();
			}
			if (activeWorker)
				VpWarmupReaper::Retire(std::move(activeWorker), cancelToRetire, reaperOwnerId);
			if (sceneCameraWorker)
				VpWarmupReaper::Retire(std::move(sceneCameraWorker), sceneCameraCancelToRetire, reaperOwnerId);
			if (trackedSceneCameraDevice)
			{
				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(trackedSceneCameraDevice);
				trackedSceneCameraDevice = nullptr;
			}
			sceneCameraWarmupActive = false;
			sceneCameraDeviceSubmitted = false;
			sceneCameraCachePublished = false;
			sceneCameraCacheProbedInvalid = false;
			sceneCameraCachePublishSubmitted = false;
			sceneCameraShaderCompileSubmitted = false;
			activeSceneCameraJobKey.clear();
			sceneCameraCachePublishedFlag = std::make_shared<std::atomic<bool>>(false);
			++sceneCameraJobEpoch;
			worker.Invalidate(true);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			gate.Reset();
			info = KeyInfo();
			ClearAdopted();
			prepared.store(false, std::memory_order_release);
			pending.store(false, std::memory_order_release);
			engaged = false;
			engageSeen = false;
			retry = false;
			lastStatus.clear();
			loggedKey.clear();
			submitHoldoff = 0.0;
		}
		// Re-arms submission on a live renderer returning to VP-V after an Original-pathway Stop().
		void Resume() noexcept { stopped.store(false, std::memory_order_release); }
		// A device / settings generation change: the compiled variants no longer apply.
		void Reset()
		{
			stopped.store(false, std::memory_order_release);
			CancelMotionJob();
			CancelSceneCameraBackgroundWarmup(true);
			sceneCameraCachePublished = false;
			sceneCameraCacheProbedInvalid = false;
			sceneCameraCachePublishSubmitted = false;
			sceneCameraShaderCompileSubmitted = false;
			activeSceneCameraJobKey.clear();
			sceneCameraCachePublishedFlag = std::make_shared<std::atomic<bool>>(false);
			if (activeWorker)
				activeWorker->Invalidate(true);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			gate.Reset();
			info = KeyInfo();
			ClearAdopted();
			prepared.store(false, std::memory_order_release);
			pending.store(false, std::memory_order_release);
			engaged = false;
			engageSeen = false;
			retry = false;
			lastStatus.clear();
			loggedKey.clear();
			submitHoldoff = 0.0;
		}
		// Entering the Original pathway (idempotent): nothing announced, nothing held.
		Outcome EnterOriginalPathway()
		{
			Outcome out;
			pending.store(false, std::memory_order_release);
			retry = false;
			// Signal cooperative cancel and clear queued work without joining (render thread).
			CancelMotionJob();
			CancelSceneCameraBackgroundWarmup(true);
			sceneCameraCachePublished = false;
			sceneCameraCacheProbedInvalid = false;
			sceneCameraCachePublishSubmitted = false;
			sceneCameraShaderCompileSubmitted = false;
			activeSceneCameraJobKey.clear();
			sceneCameraCachePublishedFlag = std::make_shared<std::atomic<bool>>(false);
			if (activeWorker)
				activeWorker->Invalidate(true);
			worker.Invalidate(true);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			Release(out);
			gate.Reset();
			info = KeyInfo();
			ClearAdopted();
			prepared.store(false, std::memory_order_release);
			engaged = false;
			engageSeen = false;
			lastStatus.clear();
			loggedKey.clear();
			submitHoldoff = 0.0;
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

		// Installs the accepted job's cancel token and signals any superseded prior job only after Submit succeeds.
		void AdoptCancelToken(std::shared_ptr<std::atomic<bool>> next)
		{
			std::lock_guard<std::mutex> lk(cancelMutex);
			if (activeCancel)
				activeCancel->store(true, std::memory_order_release);
			activeCancel = std::move(next);
		}

		// Ready only AFTER the render thread adopted the worker's blob (Adopt), so an engagement never runs before the shaders are
		// in the shared cache. A completed key whose blob is not adopted yet is Pending (EnterOriginalPathway clears completed
		// via Invalidate(true) alongside published->blobs and adopted so keys are not stranded in Pending).
		Status Lookup(const std::string& key) const
		{
			if (adopted.count(key) > 0)
				return Status::Ready;
			const NlsPipelinePreparation::Status st = activeWorker ? activeWorker->Get(key) : NlsPipelinePreparation::Status::Missing;
			switch (st)
			{
			case NlsPipelinePreparation::Status::Pending: return Status::Pending;
			case NlsPipelinePreparation::Status::Ready: return adopted.count(key) ? Status::Ready : Status::Pending;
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

		// No engagement requested: the gate is told the engine is not wanted, the entry and the flag are released.
		void Release(Outcome& out)
		{
			if (!engaged && !pending.load(std::memory_order_acquire))
				return;
			pending.store(false, std::memory_order_release);
			gate.Evaluate(false, std::string(), std::string(), Status::Missing, 0.0);
			Publish(out, std::string());
		}

		void CancelMotionJob()
		{
			std::lock_guard<std::mutex> lk(cancelMutex);
			if (activeCancel)
				activeCancel->store(true, std::memory_order_release);
		}

		void CancelSceneCameraBackgroundWarmup(bool forgetCompleted)
		{
			if (forgetCompleted)
			{
				sceneCameraCachePublished = false;
				sceneCameraCacheProbedInvalid = false;
				sceneCameraCachePublishSubmitted = false;
				sceneCameraCachePublishedFlag = std::make_shared<std::atomic<bool>>(false);
			}
			if (!sceneCameraWarmupActive && !trackedSceneCameraDevice && !sceneCameraDeviceSubmitted)
				return;
			{
				std::lock_guard<std::mutex> lk(cancelMutex);
				if (sceneCameraCancel)
					sceneCameraCancel->store(true, std::memory_order_release);
				sceneCameraCancel.reset();
			}
			if (sceneCameraWorker)
				sceneCameraWorker->Invalidate(forgetCompleted);
			if (trackedSceneCameraDevice)
			{
				VpSceneCamera::ReleasePrebuiltSceneCameraDeviceResources(trackedSceneCameraDevice);
				trackedSceneCameraDevice = nullptr;
			}
			sceneCameraWarmupActive = false;
			sceneCameraDeviceSubmitted = false;
			sceneCameraShaderCompileSubmitted = false;
			activeSceneCameraJobKey.clear();
			if (!forgetCompleted && (!sceneCameraCachePublishedFlag || !sceneCameraCachePublishedFlag->load(std::memory_order_acquire)))
				sceneCameraCachePublishSubmitted = false;
			// Always advance the epoch when cancelling or releasing staged resources so repeated
			// on->off->on cycles never hit a retained Status::Ready entry after its bundle was destroyed.
			++sceneCameraJobEpoch;
		}

		void EnsureSceneCameraBackgroundWarmup(const Context& context)
		{
			if (stopped.load(std::memory_order_acquire) ||
				VpSceneCamera::DidSceneCameraShaderCompileFail())
				return;
			if (context.device && context.device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_1)
				return;
			if (trackedSceneCameraDevice && trackedSceneCameraDevice != context.device)
				CancelSceneCameraBackgroundWarmup(true);

			// M-17: latch sceneCameraCachePublished ONLY after PublishBlobIfNotCancelled returned true.
			if (!sceneCameraCachePublished && sceneCameraCachePublishedFlag &&
				sceneCameraCachePublishedFlag->load(std::memory_order_acquire))
			{
				sceneCameraCachePublished = true;
				sceneCameraCacheProbedInvalid = false;
				sceneCameraCachePublishSubmitted = false;
			}

			// Never cancel/replace an in-flight scene-camera warm-up job on subsequent frames while it
			// is still compiling shaders, publishing the disk cache, or prebuilding device resources.
			if (sceneCameraWorker && !activeSceneCameraJobKey.empty())
			{
				const auto scStatus = sceneCameraWorker->Get(activeSceneCameraJobKey);
				if (scStatus == NlsPipelinePreparation::Status::Pending)
					return;
				activeSceneCameraJobKey.clear();
				sceneCameraShaderCompileSubmitted = false;
				if (scStatus != NlsPipelinePreparation::Status::Ready)
				{
					if (!sceneCameraCachePublishedFlag || !sceneCameraCachePublishedFlag->load(std::memory_order_acquire))
						sceneCameraCachePublishSubmitted = false;
					if (!VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(context.device))
						sceneCameraDeviceSubmitted = false;
				}
			}

			// Fast read-only disk-cache lookup (zero mutation of pl_cache, zero D3DCompile on cache hit).
			// M-01/M-17: never re-probe an already-invalidated cache entry every frame while republishing.
			bool probedCacheMiss = false;
			if (!VpSceneCamera::AreSceneCameraShadersReady() && context.cacheEnabled && context.cache &&
				!sceneCameraCacheProbedInvalid)
			{
				std::string cacheErr;
				if (VpSceneCamera::TryLoadSceneCameraShadersFromPlCache(context.cache, &cacheErr, context.device))
				{
					sceneCameraCachePublished = true;
					sceneCameraCacheProbedInvalid = false;
					sceneCameraCachePublishSubmitted = false;
					if (sceneCameraCachePublishedFlag)
						sceneCameraCachePublishedFlag->store(true, std::memory_order_release);
					DebugLog::Log("Scene camera shaders: loaded 37 DXBC binaries from shared disk cache");
				}
				else if (!cacheErr.empty())
				{
					sceneCameraCacheProbedInvalid = true;
					sceneCameraCachePublished = false;
					DebugLog::Log("Scene camera shaders: cached DXBC bundle invalid (%s); recompiling in background", cacheErr.c_str());
				}
				else
				{
					probedCacheMiss = true;
				}
			}

			const bool inPlCache = sceneCameraCachePublished
				? true
				: ((context.cacheEnabled && context.cache && !sceneCameraCacheProbedInvalid && !sceneCameraCachePublishSubmitted && !probedCacheMiss)
					? VpSceneCamera::HasSceneCameraShadersInPlCache(context.cache, context.device)
					: false);
			if (inPlCache)
			{
				sceneCameraCachePublished = true;
				sceneCameraCacheProbedInvalid = false;
			}

			const bool needShaders = !VpSceneCamera::AreSceneCameraShadersReady() && !sceneCameraShaderCompileSubmitted;
			const bool needPublishCache = context.cacheEnabled && context.cache &&
				!sceneCameraCachePublished && !sceneCameraCachePublishSubmitted &&
				(sceneCameraCacheProbedInvalid || !inPlCache);
			const bool canPrebuildDevice = (context.device != nullptr) &&
				((context.device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED) == 0);
			const bool needDevicePrebuild = canPrebuildDevice &&
				!sceneCameraDeviceSubmitted &&
				!VpSceneCamera::HasPrebuiltSceneCameraDeviceResources(context.device);

			if (!needShaders && !needPublishCache && !needDevicePrebuild)
			{
				if (context.device)
					trackedSceneCameraDevice = context.device;
				return;
			}

			if (!sceneCameraWorker)
				sceneCameraWorker = std::make_shared<NlsPipelinePreparation>();
			trackedSceneCameraDevice = context.device;
			sceneCameraWarmupActive = true;

			const std::string jobKey = "scene_camera_v1:" +
				std::to_string(reinterpret_cast<uintptr_t>(context.device)) + ":" +
				std::to_string(sceneCameraJobEpoch) + ":" +
				(needPublishCache ? "p" : "n") + ":" +
				(needDevicePrebuild ? "d" : "s");
			if (sceneCameraWorker->Get(jobKey) != NlsPipelinePreparation::Status::Missing)
				return;

			Microsoft::WRL::ComPtr<ID3D11Device> devRef(context.device);
			const bool wantPublishCache = needPublishCache;
			const bool wantDevicePrebuild = needDevicePrebuild;
			auto jobCancel = std::make_shared<std::atomic<bool>>(false);
			std::shared_ptr<Published> pub = published;
			std::shared_ptr<std::atomic<bool>> pubFlag = sceneCameraCachePublishedFlag;
			// M-10: per-job token so a cancelled older job can never clear a newer job's in-flight state.
			uint64_t inFlightToken = 0;
			if (wantDevicePrebuild)
				inFlightToken = VpSceneCamera::AcquireSceneCameraPrebuildInFlightToken(context.device);
			struct SubmitTokenGuard
			{
				ID3D11Device* dev = nullptr;
				uint64_t token = 0;
				~SubmitTokenGuard()
				{
					if (token != 0 && dev)
						VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(dev, token);
				}
			} submitTokenGuard{ context.device, inFlightToken };

			const bool submitted = sceneCameraWorker->Submit(jobKey, [devRef, wantPublishCache, wantDevicePrebuild, jobCancel, pub, pubFlag, inFlightToken]() {
				struct InFlightGuard
				{
					ID3D11Device* dev = nullptr;
					uint64_t token = 0;
					~InFlightGuard()
					{
						if (token != 0 && dev)
							VpSceneCamera::ReleaseSceneCameraPrebuildInFlightToken(dev, token);
					}
				} inFlightGuard{ devRef.Get(), inFlightToken };

				if (jobCancel->load(std::memory_order_acquire))
					return false;
				if (!VpSceneCamera::AreSceneCameraShadersReady())
				{
					std::string err;
					if (!VpSceneCamera::PrecompileAllSceneCameraShaders(&err))
					{
						if (!err.empty())
							DebugLog::Log("Scene camera shader warm-up failed (%s)", err.c_str());
						return false;
					}
				}
				if (jobCancel->load(std::memory_order_acquire))
					return false;
				if (wantPublishCache)
				{
					std::vector<uint8_t> cacheBlob;
					if (VpSceneCamera::SerializeSceneCameraShadersToPlCacheBlob(cacheBlob, devRef.Get()) && !cacheBlob.empty())
					{
						if (PublishBlobIfNotCancelled(*pub, "scene_camera_dxbc_v1", std::move(cacheBlob), jobCancel.get()))
						{
							if (pubFlag)
								pubFlag->store(true, std::memory_order_release);
						}
					}
				}
				if (jobCancel->load(std::memory_order_acquire))
					return false;
				if (wantDevicePrebuild && devRef)
				{
					std::string err;
					if (!VpSceneCamera::PrebuildSceneCameraDeviceResources(devRef.Get(), &err, jobCancel.get()))
					{
						// VPV-FALLBACK camera_model: non-fatal prebuild deferral uses bounded spread init (TimingTelemetry::spreadInitSteps); fatal device failures engage camera_model fallback.
						if (!jobCancel->load(std::memory_order_acquire) && !err.empty())
							DebugLog::Log("Scene camera device resource prebuild deferred (%s)", err.c_str());
						return false;
					}
				}
				return true;
			});
			if (submitted)
			{
				submitTokenGuard.token = 0;
				{
					std::lock_guard<std::mutex> lk(cancelMutex);
					if (sceneCameraCancel)
						sceneCameraCancel->store(true, std::memory_order_release);
					sceneCameraCancel = std::move(jobCancel);
				}
				activeSceneCameraJobKey = jobKey;
				if (needShaders)
					sceneCameraShaderCompileSubmitted = true;
				if (wantPublishCache)
					sceneCameraCachePublishSubmitted = true;
				if (wantDevicePrebuild)
					sceneCameraDeviceSubmitted = true;
			}
		}

		NlsPipelinePreparation worker;   // retained for MotionWarmupControllerTests ABI; production jobs run on activeWorker
		std::shared_ptr<NlsPipelinePreparation> activeWorker;
		std::shared_ptr<NlsPipelinePreparation> sceneCameraWorker;
		ID3D11Device* trackedSceneCameraDevice = nullptr;   // non-owning key for ReleasePrebuiltSceneCameraDeviceResources
		bool sceneCameraWarmupActive = false;
		bool sceneCameraDeviceSubmitted = false;
		bool sceneCameraCachePublished = false;
		bool sceneCameraCacheProbedInvalid = false;
		bool sceneCameraCachePublishSubmitted = false;
		bool sceneCameraShaderCompileSubmitted = false;
		std::string activeSceneCameraJobKey;
		std::shared_ptr<std::atomic<bool>> sceneCameraCachePublishedFlag = std::make_shared<std::atomic<bool>>(false);
		uint64_t sceneCameraJobEpoch = 1;
		uint64_t reaperOwnerId = 0;
		mutable std::mutex cancelMutex;
		std::shared_ptr<std::atomic<bool>> activeCancel;
		std::shared_ptr<std::atomic<bool>> sceneCameraCancel;
		std::shared_ptr<Published> published = std::make_shared<Published>();
		static constexpr size_t kMaxAdoptedKeys = 64;
		void RememberAdopted(const std::string& key)
		{
			if (key.empty() || adopted.count(key) > 0)
				return;
			while (adopted.size() >= kMaxAdoptedKeys && !adoptedOrder.empty())
			{
				adopted.erase(adoptedOrder.front());
				adoptedOrder.erase(adoptedOrder.begin());
			}
			adopted.insert(key);
			adoptedOrder.push_back(key);
		}
		void ClearAdopted()
		{
			adopted.clear();
			adoptedOrder.clear();
		}

		std::set<std::string> adopted;   // render thread only
		std::vector<std::string> adoptedOrder;
		Gate gate;
		std::atomic<bool> pending{ false };
		std::atomic<bool> prepared{ false };
		std::atomic<bool> cacheEnabled{ true };
		KeyInfo info;
		bool engaged = false;
		bool engageSeen = false;
		bool retry = false;
		std::atomic<bool> stopped{ false };
		std::string lastStatus;
		std::string loggedKey;
		double submitHoldoff = 0.0;
	};
}
