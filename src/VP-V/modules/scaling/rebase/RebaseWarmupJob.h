// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsPipelinePreparation.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/core/WarmCacheMarker.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmup.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/VramUsers.h>

#include <DebugLog.h>

#include <libplacebo/cache.h>
#include <libplacebo/dispatch.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Re-base shader warm-up job (scaling.rebase; fix FX-RB). Runs on the generic preparation worker
// (NlsPipelinePreparation: one background thread, generation-aware, no lock held while compiling).
// Only CPU-owned snapshots cross the thread boundary: the worker owns a PRIVATE D3D11 device, the
// re-base module, its dispatch, a renderer and every texture it makes; the only shared object is
// libplacebo's pl_cache, which is documented thread-safe and content-addressed. The renderer's own
// first use of the same shader then finds the translated SPIR-V / HLSL / DXBC in that cache and
// skips the seconds-long translation.
//
// What is warmed, from the real contracts rather than guesses: (1) the re-base passes themselves
// (SourceRebase::Module::Apply on a frame with the live plane sizes, the candidate factors and the
// identified kernel, for the main slot and the crossfade slot); (2) the main libplacebo render of the
// RE-BASED planes to the live target with the live render parameters (VP-owned hooks are private to
// the renderer's device and are not part of this; see README "Not warmed").
namespace VpRebaseWarmup
{
	namespace detail
	{
		// Sinks for VisitContract: the readable key text, and a cheap 64-bit signature (FNV-1a) used to
		// notice a changed contract without building the text every frame.
		struct StringSink
		{
			std::ostringstream out;
			void Text(const char* text) { out << '|' << text; }
			void Int(long long value) { out << '|' << value; }
			void Real(double value) { out << '|' << value; }
		};
		struct HashSink
		{
			unsigned long long hash = 14695981039346656037ULL;
			void Byte(unsigned char value) {
				hash ^= value;
				hash *= 1099511628211ULL;
			}
			void Mix(unsigned long long value) { for (int i = 0; i < 8; ++i) Byte(static_cast<unsigned char>(value >> (8 * i))); }
			void Text(const char* text) {
				for (; *text; ++text) Byte(static_cast<unsigned char>(*text));
				Byte(0xFF);
			}
			void Int(long long value) { Mix(static_cast<unsigned long long>(value)); }
			void Real(double value) {
				unsigned long long bits = 0;
				std::memcpy(&bits, &value, sizeof(bits));
				Mix(bits);
			}
		};

		// F-07 + F35 (Route 2): Source-only contract signature for FactorsInForce::Covers/Allowed/Hold.
		// Excludes presentation target dims/crop, float source.crop, AND settings `revision` so window
		// resizes, automatic_crop steps, and unrelated shader/LUT settings applies never drop an active
		// re-base to 1.0 mid-shot (while keeping `kernel` so kernel switches remain distinct).
		template <class Sink>
		inline bool VisitSourceSignature(unsigned long long revision, const pl_frame& source, int kernel, Sink& sink)
		{
			(void)revision;
			if (source.num_planes <= 0 || source.num_planes > PL_MAX_PLANES || !source.planes[0].texture)
				return false;
			sink.Text("rebase_src");
			sink.Int(kernel);
			sink.Int(source.num_planes);
			sink.Int(static_cast<long long>(source.repr.sys));
			sink.Int(static_cast<long long>(source.repr.levels));
			sink.Int(static_cast<long long>(source.repr.alpha));
			sink.Int(source.repr.bits.sample_depth);
			sink.Int(source.repr.bits.color_depth);
			sink.Int(source.repr.bits.bit_shift);
			sink.Int(static_cast<long long>(source.color.primaries));
			sink.Int(static_cast<long long>(source.color.transfer));
			sink.Int(static_cast<long long>(source.rotation));
			sink.Int(static_cast<long long>(source.field));
			sink.Int(source.lut ? static_cast<long long>(source.lut->signature) : 0LL);
			sink.Int(static_cast<long long>(source.lut_type));
			sink.Int(source.icc ? 1 : 0);
			sink.Int(static_cast<long long>(source.film_grain.type));
			for (int i = 0; i < source.num_planes; ++i)
			{
				const pl_plane& plane = source.planes[i];
				if (!plane.texture) return false;
				const pl_tex_params& p = plane.texture->params;
				sink.Int(p.w);
				sink.Int(p.h);
				sink.Text(p.format ? p.format->name : "?");
				sink.Int(plane.components);
				sink.Int(plane.flipped ? 1 : 0);
				sink.Real(plane.shift_x);
				sink.Real(plane.shift_y);
				for (int mapping : plane.component_mapping) sink.Int(mapping);
			}
			return true;
		}

		// F-07: Bucketed warmKey contract for pl_cache / background compilation.
		// Replaces raw float frame->crop with boolean hasCropOrSubpixel + axis-flip flags, and
		// (when dynamicConstants == true) replaces raw target w/h with per-axis DOWN/NOOP/UP +
		// downscale inv_scale tap-count bucket and polar 8-aligned shmem tile bucket.
		template <class Sink>
		inline bool VisitContract(unsigned long long revision, const pl_frame& source, const pl_frame& target, int kernel,
			Sink& sink, bool dynamicConstants = true)
		{
			sink.Text("rebase");
			sink.Int(static_cast<long long>(revision));
			sink.Int(kernel);
			if (source.num_planes <= 0 || source.num_planes > PL_MAX_PLANES || !source.planes[0].texture)
				return false;
			const int srcLumaW = source.planes[0].texture->params.w;
			const int srcLumaH = source.planes[0].texture->params.h;
			const pl_frame* frames[2] = { &source, &target };
			for (int fIdx = 0; fIdx < 2; ++fIdx)
			{
				const pl_frame* frame = frames[fIdx];
				const bool isTarget = (fIdx == 1);
				if (frame->num_planes < 0 || frame->num_planes > PL_MAX_PLANES) return false;
				sink.Int(frame->num_planes);
				sink.Int(static_cast<long long>(frame->repr.sys));
				sink.Int(static_cast<long long>(frame->repr.levels));
				sink.Int(static_cast<long long>(frame->repr.alpha));
				sink.Int(frame->repr.bits.sample_depth);
				sink.Int(frame->repr.bits.color_depth);
				sink.Int(frame->repr.bits.bit_shift);
				sink.Int(static_cast<long long>(frame->color.primaries));
				sink.Int(static_cast<long long>(frame->color.transfer));
				sink.Int(static_cast<long long>(frame->rotation));
				sink.Int(static_cast<long long>(frame->field));
				sink.Int(frame->lut ? static_cast<long long>(frame->lut->signature) : 0LL);
				sink.Int(static_cast<long long>(frame->lut_type));
				sink.Int(frame->icc ? 1 : 0);
				sink.Int(static_cast<long long>(frame->film_grain.type));
				const pl_tex refTex = (frame->num_planes > 0) ? frame->planes[0].texture : nullptr;
				if (!refTex) return false;
				const float cx0 = (std::min)(frame->crop.x0, frame->crop.x1);
				const float cx1 = (std::max)(frame->crop.x0, frame->crop.x1);
				const float cy0 = (std::min)(frame->crop.y0, frame->crop.y1);
				const float cy1 = (std::max)(frame->crop.y0, frame->crop.y1);
				const bool hasNonEmptyCrop = (cx1 > cx0 && cy1 > cy0);
				const bool isFullIntegerFrame = hasNonEmptyCrop
					&& std::fabs(cx0) <= 1e-4f && std::fabs(cy0) <= 1e-4f
					&& std::fabs(cx1 - static_cast<float>(refTex->params.w)) <= 1e-4f
					&& std::fabs(cy1 - static_cast<float>(refTex->params.h)) <= 1e-4f;
				const bool hasCropOrSubpixel = hasNonEmptyCrop && !isFullIntegerFrame;
				const bool flipX = frame->crop.x0 > frame->crop.x1;
				const bool flipY = frame->crop.y0 > frame->crop.y1;
				sink.Int(hasCropOrSubpixel ? 1 : 0);
				sink.Int(flipX ? 1 : 0);
				sink.Int(flipY ? 1 : 0);
				for (int i = 0; i < frame->num_planes; ++i)
				{
					const pl_plane& plane = frame->planes[i];
					if (!plane.texture) return false;
					const pl_tex_params& p = plane.texture->params;
					if (isTarget && dynamicConstants)
					{
						auto hashTargetAxis = [&](int dstDim, int srcDim) {
							const int dir = (dstDim < srcDim) ? -1 : (dstDim == srcDim ? 0 : 1);
							sink.Int(dir);
							const int downTapBucket = (dstDim > 0 && dstDim < srcDim)
								? static_cast<int>(std::ceil(static_cast<double>(srcDim) / static_cast<double>(dstDim)))
								: 0;
							sink.Int(downTapBucket);
							const int tileBucket = (dstDim > 0 && srcDim > 0)
								? (((static_cast<int>(std::ceil(16.0 / (std::max)(static_cast<double>(dstDim) / static_cast<double>(srcDim), 1e-3))) + 7) + 7) & ~7)
								: 0;
							sink.Int(tileBucket);
						};
						hashTargetAxis(p.w, srcLumaW);
						hashTargetAxis(p.h, srcLumaH);
					}
					else
					{
						sink.Int(p.w);
						sink.Int(p.h);
					}
					sink.Text(p.format ? p.format->name : "?");
					sink.Int(plane.components);
					sink.Int(plane.flipped ? 1 : 0);
					sink.Real(plane.shift_x);
					sink.Real(plane.shift_y);
					for (int mapping : plane.component_mapping) sink.Int(mapping);
				}
			}
			return source.num_planes > 0 && source.planes[0].texture;
		}
	}

	// F-07: Source-only signature (excludes presentation target dims/crop and float source.crop).
	inline unsigned long long MakeSourceSignature(unsigned long long revision, const pl_frame& source, int kernel,
		const std::string& envSuffix = std::string())
	{
		detail::HashSink hash;
		if (!detail::VisitSourceSignature(revision, source, kernel, hash)) return 0ULL;
		if (!envSuffix.empty()) hash.Text(envSuffix.c_str());
		return hash.hash;
	}

	// A stable identity for the bucketed warmKey contract of one candidate (everything except the factors);
	// empty when a frame cannot be keyed.
	inline std::string MakeContractKey(unsigned long long revision, const pl_frame& source, const pl_frame& target, int kernel,
		bool dynamicConstants = true)
	{
		detail::StringSink sink;
		if (!detail::VisitContract(revision, source, target, kernel, sink, dynamicConstants)) return std::string();
		return sink.out.str();
	}

	// The candidate factors as the exact scaled plane size, so nothing is rounded twice or hard-coded.
	inline std::string TargetSuffix(const pl_frame& source, double factorX, double factorY)
	{
		const pl_tex luma = source.num_planes > 0 ? source.planes[0].texture : nullptr;
		if (!luma) return std::string();
		return "|to:" + std::to_string(SourceRebase::Scaled(luma->params.w, factorX)) + "x" +
			std::to_string(SourceRebase::Scaled(luma->params.h, factorY));
	}

	// A stable identity for one candidate: the contract key plus the candidate's plane size.
	inline std::string MakeKey(unsigned long long revision, const pl_frame& source, const pl_frame& target,
		double factorX, double factorY, int kernel, bool dynamicConstants = true)
	{
		const std::string contract = MakeContractKey(revision, source, target, kernel, dynamicConstants);
		return contract.empty() ? contract : contract + TargetSuffix(source, factorX, factorY);
	}

	inline std::string Label(const pl_frame& source, double factorX, double factorY)
	{
		const pl_tex luma = source.num_planes > 0 ? source.planes[0].texture : nullptr;
		if (!luma) return "?";
		return std::to_string(SourceRebase::Scaled(luma->params.w, factorX)) + "x" +
			std::to_string(SourceRebase::Scaled(luma->params.h, factorY));
	}

	// One request: CPU snapshots of the live source / target frames and the live render parameters
	// (hooks, callbacks and the info sink are dropped by the copy), the candidate factors and kernel.
	struct Job
	{
		NlsPipelinePreparation::Request base;
		double factorX = 1.0, factorY = 1.0;
		int kernel = -1;
		LUID adapter{};
		int featureLevel = 0;
		bool noCompute = false;
		std::vector<uint8_t> seedBlob;
		std::string persistentKey;
		std::shared_ptr<std::atomic<bool>> cancel;

		// Throws (std::runtime_error / bad_alloc) when a frame carries state the snapshot refuses
		// (external ICC objects, acquire/release callbacks, H.274 grain): the caller then lets the
		// re-base through on demand, visibly, instead of holding it forever.
		Job(const pl_frame& source, const pl_frame& target, const pl_render_params& params)
			: base(source, target, params, std::string()) {}

		bool Cancelled() const
		{
			return cancel && cancel->load(std::memory_order_acquire);
		}

		bool Compile(pl_cache cache)
		{
			VpSkeleton::VramUsers::SuppressThreadScope vramSuppress;
			GpuAttribution::SuppressThreadScope attrSuppress;
			if (Cancelled())
				return false;
			struct Owned
			{
				pl_d3d11 device = nullptr;
				pl_renderer renderer = nullptr;
				pl_dispatch dispatch = nullptr;
				SourceRebase::Module module;
				Job& job;
				explicit Owned(Job& j) : job(j) {}
				~Owned()
				{
					if (!device) return;
					pl_gpu gpu = device->gpu;
					module.Release(gpu);
					job.base.source.Destroy(gpu);
					job.base.target.Destroy(gpu);
					if (dispatch) pl_dispatch_destroy(&dispatch);
					pl_renderer_destroy(&renderer);
					pl_d3d11_destroy(&device);
				}
			} owned(*this);

			pl_d3d11_params p = pl_d3d11_default_params;
			p.adapter_luid = adapter;
			p.no_compute = noCompute;
			p.min_feature_level = p.max_feature_level = featureLevel;
			owned.device = pl_d3d11_create(nullptr, &p);
			if (!owned.device || Cancelled()) return false;
			pl_gpu gpu = owned.device->gpu;
			pl_gpu_set_cache(gpu, cache);
			owned.renderer = pl_renderer_create(nullptr, gpu);
			owned.dispatch = pl_dispatch_create(nullptr, gpu);
			GpuAttribution::Watch(owned.dispatch, "rebase_warmup");
			if (!owned.renderer || !owned.dispatch || !base.source.Create(gpu) || !base.target.Create(gpu)) return false;

			owned.module.SetKernel(kernel);
			if (Cancelled()) return false;
			// The main slot, then the crossfade slot (same passes; its own textures).
			pl_frame rebased{};
			if (!owned.module.Apply(gpu, owned.dispatch, base.source.value, factorX, factorY, rebased, 0)) return false;
			if (Cancelled()) return false;
			pl_frame crossfade{};
			if (!owned.module.Apply(gpu, owned.dispatch, base.source.value, factorX, factorY, crossfade,
				SourceRebase::Module::kSlotCrossfade)) return false;
			if (Cancelled()) return false;
			// The main render of the re-based planes (hooks were dropped by the snapshot).
			rebased.prev = rebased.next = nullptr;
			if (!pl_render_image(owned.renderer, &rebased, &base.target.value, &base.options->params)) return false;
			if (Cancelled()) return false;
			pl_gpu_finish(gpu);
			return !Cancelled();
		}

		// D6 #7: compiles strictly into a private worker pl_cache (seeded from seedBlob),
		// never touching the live renderer's shared pl_cache off-thread, and serializes
		// the compiled cache objects into `outBlob` for between-frame adoption.
		bool Compile(std::vector<uint8_t>& outBlob)
		{
			outBlob.clear();
			if (Cancelled())
				return false;
			VpWarmCacheMarker::SeedBackedPrivateCache priv(seedBlob);
			std::vector<uint8_t>().swap(seedBlob);
			if (!priv.cache || Cancelled())
				return false;
			if (!Compile(priv.cache) || Cancelled())
				return false;
			const uint64_t markerKey = persistentKey.empty()
				? 0
				: VpWarmCacheMarker::WriteMarkerWithExtraKeys(priv.cache, "rebase", persistentKey, priv.UsedSeedKeys());
			VpWarmCacheMarker::SaveDeltaBlob(priv.cache, priv.SeedKeys(), markerKey, outBlob);
			return !Cancelled() && (!outBlob.empty() || priv.UsedAnyShader());
		}
	};

	// The renderer's live facts for one frame (references; nothing is kept).
	struct Context
	{
		const pl_frame& source;
		const pl_frame& target;
		const pl_render_params& params;
		ID3D11Device* device;          // the render device: the adapter and feature level of the worker's own
		pl_cache cache;                // the shared libplacebo cache (snapshotted on render thread; never mutated off-thread)
		bool cacheEnabled;             // false: the render device does not use the cache, nothing to warm
		unsigned long long revision;   // device / settings generation
		bool noCompute;
		int kernel;                    // the identified kernel (SourceRebase::Module::Kernel())
	};

	struct Published
	{
		std::mutex mutex;
		std::map<std::string, std::vector<uint8_t>> blobs;
		std::atomic<bool> any{ false };
	};

	// Hands one candidate to the worker. True when the worker took it (or recorded its failure).
	inline bool Submit(NlsPipelinePreparation& worker, const std::string& key, const std::string& label,
		const Context& context, double factorX, double factorY,
		const std::shared_ptr<Published>& published = nullptr,
		const std::shared_ptr<std::atomic<bool>>& cancel = nullptr)
	{
		try
		{
			auto job = std::make_shared<Job>(context.source, context.target, context.params);
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC description{};
			if (!context.device || FAILED(context.device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) ||
				FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) || FAILED(adapter->GetDesc(&description)))
				throw std::runtime_error("preparation adapter unavailable");
			job->adapter = description.AdapterLuid;
			job->featureLevel = context.device->GetFeatureLevel();
			job->noCompute = context.noCompute;
			job->factorX = factorX;
			job->factorY = factorY;
			job->kernel = context.kernel;
			job->cancel = cancel;
			job->persistentKey = key;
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
					DebugLog::Log("Re-base shader warm-up threw (%s)", error.what());
				}
				bool cancelled = job->Cancelled();
				if (prepared && !cancelled)
				{
					if (published)
					{
						std::lock_guard<std::mutex> lock(published->mutex);
						cancelled = job->Cancelled();
						if (!cancelled)
						{
							published->blobs[key] = std::move(blob);   // published BEFORE worker reports Ready
							published->any.store(true, std::memory_order_release);
						}
						else
						{
							prepared = false;
						}
					}
				}
				else
				{
					prepared = false;
				}
				DebugLog::Log("VP re-base background warm-up: target=%s thread=%lu ready=%d cancelled=%d elapsed_ms=%.2f",
					label.c_str(), GetCurrentThreadId(), prepared ? 1 : 0, cancelled ? 1 : 0,
					std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
				return prepared;
			});
		}
		catch (const std::exception& error)
		{
			// A frame contract the snapshot refuses: recorded as a failed warm-up of this key; the gate
			// retries with back-off and, after kMaxFailures, lets the re-base through on demand (visibly).
			DebugLog::Log("Re-base shader warm-up rejected for %s (%s)", label.c_str(), error.what());
			return worker.Submit(key, [] { return false; });
		}
	}

	// The renderer-facing side of the warm-up: the gate, the worker, the cached key and the factors in
	// force, behind ONE call per frame (render thread only). The host keeps generic call sites.
	inline std::string ContextEnvSuffix(const Context& context)
	{
		std::string s;
		s += "|rp:";
		s += (context.params.upscaler && context.params.upscaler->name) ? context.params.upscaler->name : "null";
		s += ",";
		s += (context.params.downscaler && context.params.downscaler->name) ? context.params.downscaler->name : "null";
		s += context.params.dynamic_constants ? ",dc1" : ",dc0";
		s += context.params.sigmoid_params ? ",sig1" : ",sig0";
		s += context.params.deband_params ? ",deb1" : ",deb0";
		s += context.params.dither_params ? ",dith1" : ",dith0";
		if (context.device != nullptr || context.noCompute)
		{
			int32_t luidHigh = 0;
			uint32_t luidLow = 0;
			int featureLevel = 0;
			if (context.device != nullptr)
			{
				featureLevel = static_cast<int>(context.device->GetFeatureLevel());
				Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
				if (SUCCEEDED(context.device->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()))) && dxgiDev)
				{
					Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
					if (SUCCEEDED(dxgiDev->GetAdapter(adapter.GetAddressOf())) && adapter)
					{
						DXGI_ADAPTER_DESC desc{};
						if (SUCCEEDED(adapter->GetDesc(&desc)))
						{
							luidHigh = desc.AdapterLuid.HighPart;
							luidLow = desc.AdapterLuid.LowPart;
						}
					}
				}
			}
			s += "|";
			s += VpWarmCacheMarker::FormatAdapterEnvTag(luidHigh, luidLow, featureLevel, context.noCompute);
		}
		return s;
	}

	class Controller
	{
	public:
		// S04 N5: `now` returns seconds on any monotonic scale (the gate's and the submit hold-off's clock); empty = the
		// steady clock. A test injects its own so the 0.25 s hold-off is exercised without sleeping.
		explicit Controller(std::function<double()> now = {}) : clock(std::move(now)) {}
		~Controller() { Stop(); }
		Controller(const Controller&) = delete;
		Controller& operator=(const Controller&) = delete;
		void SetReaperOwnerId(uint64_t ownerId) noexcept { reaperOwnerId = ownerId; }
		uint64_t ReaperOwnerId() const noexcept { return reaperOwnerId; }

		struct Outcome
		{
			bool hold = false;               // stay on the current path this frame
			double x = 1.0, y = 1.0;         // when `hold`: the factors to keep (the ones in force, else native)
			bool fallbackChanged = false;    // sync `fallback` into the fallback registry (state change only)
			FallbackCatalog::Decision fallback;
		};

		// `applies`: a re-base may run this frame (not temporal, not paused, the slot runs, not the
		// Original pathway). candidate*: the factors wanted (1.0 on an axis that is not reduced);
		// previous*: the factors in force on the previous frame.
		Outcome Frame(bool applies, const Context& context, double candidateX, double candidateY,
			double previousX, double previousY)
		{
			Outcome out;
			if (!applies || !(candidateX < 1.0 || candidateY < 1.0))
			{
				Idle(out);
				inForce.Clear();
				return out;
			}
			const KeyInfo& k = Refresh(context, candidateX, candidateY);
			// F-07: The candidate equals the factors already in force on an unchanged sourceSignature:
			// keep (candidateX, candidateY) engaged across window resizes and crop steps without dropping
			// to 1.0 or double-flushing temporal histories, optionally warming a missed bucketed warmKey
			// in the background.
			if (k.sourceSignature != 0ULL && inForce.Covers(candidateX, candidateY, k.sourceSignature))
			{
				if (context.cacheEnabled && !k.key.empty() && adopted.count(k.key) == 0)
				{
					if (context.cache && VpWarmCacheMarker::IsSatisfied(context.cache, "rebase", k.key))
					{
						Cancel();
						if (activeWorker)
							activeWorker->Invalidate(false);
						RememberAdopted(k.key);
						gate.NoteReady(k.key);
					}
					else
					{
						const Status bgStatus = Lookup(k.key, context.cache);
						if (bgStatus == Status::Ready)
						{
							RememberAdopted(k.key);
							gate.NoteReady(k.key);
						}
						else if (bgStatus == Status::Missing && !stopped.load(std::memory_order_acquire))
						{
							const double now = Now();
							if (now >= submitHoldoff)
							{
								++submitAttempts;
								if (!activeWorker)
									activeWorker = std::make_shared<NlsPipelinePreparation>();
								std::shared_ptr<std::atomic<bool>> cancelFlag = std::make_shared<std::atomic<bool>>(false);
								if (Submit(*activeWorker, k.key, k.label, context, candidateX, candidateY, published, cancelFlag))
									AdoptCancelToken(std::move(cancelFlag));
								else
									submitHoldoff = now + 0.25;
							}
						}
					}
				}
				Idle(out);
				return out;
			}
			const double now = Now();
			Step step;
			if (!context.cacheEnabled)
				step = gate.Skip("the shader cache is disabled by a diagnostic setting", k.label);
			else
			{
				if (!k.key.empty() && adopted.count(k.key) == 0 && context.cache &&
					VpWarmCacheMarker::IsSatisfied(context.cache, "rebase", k.key))
				{
					Cancel();
					if (activeWorker)
						activeWorker->Invalidate(false);
					RememberAdopted(k.key);
					gate.NoteReady(k.key);
					DebugLog::Log("Re-base warm-up: %s already satisfied by shader cache; skipping background compile", k.label.c_str());
				}
				step = gate.Evaluate(true, k.key, k.label, k.key.empty() ? Status::Missing : Lookup(k.key, context.cache), now);
			}
			if (step.submit && now >= submitHoldoff)
			{
				++submitAttempts;
				if (stopped.load(std::memory_order_acquire))
				{
					submitHoldoff = now + 0.25;   // stopped controller refuses submission without resurrecting a worker
				}
				else
				{
					if (!activeWorker)
						activeWorker = std::make_shared<NlsPipelinePreparation>();
					std::shared_ptr<std::atomic<bool>> cancelFlag = std::make_shared<std::atomic<bool>>(false);
					if (Submit(*activeWorker, k.key, k.label, context, candidateX, candidateY, published, cancelFlag))
						AdoptCancelToken(std::move(cancelFlag));
					else
						submitHoldoff = now + 0.25;   // refused (worker busy or stopping): do not cancel running job or rebuild every frame
				}
			}
			if (!step.log.empty())
				DebugLog::Log("%s", step.log.c_str());
			pending.store(step.pending, std::memory_order_release);
			Publish(out, step.status);
			if (step.allow)
			{
				inForce.Allowed(candidateX, candidateY, k.sourceSignature, step.status.empty());   // a bypass is not "warm"
				return out;
			}
			// Held: keep the factors in force while sourceSignature is unchanged, else drop to native 1.0.
			out.hold = true;
			const FactorsInForce::Factors keep = inForce.Hold(previousX, previousY, k.sourceSignature);
			out.x = keep.x;
			out.y = keep.y;
			return out;
		}

		// Render thread, at FrameBegin and BEFORE the window opens (VP-V pathway only): adopts
		// finished private-cache blobs into the renderer's shared pl_cache through the counter.
		int Adopt(ShaderCompileCounter& counter, pl_cache shared)
		{
			if (shared != nullptr)
				externalAdoptWired = true;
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
				DebugLog::Log("Re-base warm-up: adopted compiled shaders (%zu bytes) into the shared cache",
					entry.second.size());
			}
			return total;
		}

		// The renderer's "Preparing shaders..." status flag (any thread).
		bool Pending() const { return pending.load(std::memory_order_acquire); }
		// The number of Submit() calls this controller made (accepted or refused); read-only, for the hold-off tests.
		unsigned long long SubmitAttempts() const { return submitAttempts; }
		// Cooperative cancel (callable from any thread, e.g. BeforeStop): stops any in-flight job at its next checkpoint.
		void Cancel()
		{
			std::lock_guard<std::mutex> lk(cancelMutex);
			if (activeCancel)
				activeCancel->store(true, std::memory_order_release);
		}
		// Non-blocking teardown: cancels the active job and retires the self-contained private-device/private-cache
		// worker to the bounded reaper so Stop()+Destroy() never stalls on an in-flight D3DCompile call.
		void Stop()
		{
			stopped.store(true, std::memory_order_release);
			std::shared_ptr<std::atomic<bool>> cancelToRetire;
			{
				std::lock_guard<std::mutex> lk(cancelMutex);
				cancelToRetire = activeCancel;
				if (activeCancel)
					activeCancel->store(true, std::memory_order_release);
				activeCancel.reset();
			}
			if (activeWorker)
				VpWarmupReaper::Retire(std::move(activeWorker), cancelToRetire, reaperOwnerId);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			ClearAdopted();
			pending.store(false, std::memory_order_release);
			gate = Gate();
			inForce.Clear();
			info = KeyInfo();
			engaged = false;
			lastStatus.clear();
			submitHoldoff = 0.0;
		}
		// Re-arms submission on a live renderer returning to VP-V after an Original-pathway Stop().
		void Resume() noexcept { stopped.store(false, std::memory_order_release); }

		// The settings seam ENTERING the Original pathway (refs/113 F2; owner E3: the host's per-frame call is gated in
		// Original, so a warm-up in flight at the switch would otherwise keep `pending`, the "Preparing shaders..." status
		// and the fallback entry until Stop()). Ends the announcement like an idle frame (pending off, the gate told the
		// re-base is no longer wanted, the fallback entry released when it was engaged) and forgets the factors in force:
		// once the VP-V pathway resumes, the next Frame evaluates its candidate afresh. Render thread (renderMutex held). Idempotent.
		Outcome EnterOriginalPathway()
		{
			Outcome out;
			pending.store(false, std::memory_order_release);
			Cancel();
			if (activeWorker)
				activeWorker->Invalidate(true);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			// Idle() skips the gate when !engaged (ph2 audit 3), safely: every gate wait (pending, announced, epoch, retry) comes with a non-empty status (RebaseWarmup.h:131-194) and any non-empty status engages the entry (Publish, RebaseWarmupJob.h:393-396); empty = the Ready path, which clears announced and the epoch (RebaseWarmup.h:104-118).
			Idle(out);
			ClearAdopted();
			gate = Gate();
			info = KeyInfo();
			engaged = false;
			lastStatus.clear();
			submitHoldoff = 0.0;
			inForce.Clear();
			return out;
		}

	private:
		struct KeyInfo
		{
			bool valid = false;
			bool keyed = false;
			unsigned long long sourceSignature = 0;
			unsigned long long signature = 0;
			double factorX = 0.0, factorY = 0.0;
			std::string contract, key, label;
		};

		double Now() const
		{
			return clock ? clock() : std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		// The key and label are rebuilt only when the contract signature or the factors change.
		const KeyInfo& Refresh(const Context& c, double factorX, double factorY)
		{
			const std::string envSuffix = ContextEnvSuffix(c);
			const unsigned long long srcSig = MakeSourceSignature(c.revision, c.source, c.kernel, envSuffix);
			detail::HashSink hash;
			const bool keyed = detail::VisitContract(c.revision, c.source, c.target, c.kernel, hash, c.params.dynamic_constants);
			if (keyed) hash.Text(envSuffix.c_str());
			const unsigned long long signature = keyed ? hash.hash : 0ULL;
			const bool contractChanged = !info.valid || keyed != info.keyed || signature != info.signature;
			info.sourceSignature = srcSig;
			if (contractChanged)
			{
				info.keyed = keyed;
				info.signature = signature;
				const std::string baseContract = keyed ? MakeContractKey(c.revision, c.source, c.target, c.kernel, c.params.dynamic_constants) : std::string();
				info.contract = baseContract.empty() ? std::string() : (baseContract + envSuffix);
			}
			if (contractChanged || factorX != info.factorX || factorY != info.factorY)
			{
				info.factorX = factorX;
				info.factorY = factorY;
				info.key = info.contract.empty() ? std::string() : info.contract + TargetSuffix(c.source, factorX, factorY);
				info.label = Label(c.source, factorX, factorY);
			}
			info.valid = true;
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

		Status Lookup(const std::string& key, pl_cache fallbackAdoptCache)
		{
			if (adopted.count(key) > 0)
				return Status::Ready;
			if (!activeWorker)
				return Status::Missing;
			switch (activeWorker->Get(key))
			{
			case NlsPipelinePreparation::Status::Pending: return Status::Pending;
			case NlsPipelinePreparation::Status::Ready:
			{
				if (externalAdoptWired)
					return Status::Pending;   // production host adopts between frames at FrameBegin via Adopt()
				// Standalone callers (e.g. unit tests calling Frame() directly without Adopt()): adopt on the calling thread.
				std::vector<uint8_t> blob;
				bool found = false;
				{
					std::lock_guard<std::mutex> lock(published->mutex);
					const auto it = published->blobs.find(key);
					if (it != published->blobs.end())
					{
						blob = std::move(it->second);
						published->blobs.erase(it);
						published->any.store(!published->blobs.empty(), std::memory_order_release);
						found = true;
					}
				}
				if (found && fallbackAdoptCache && !blob.empty())
					pl_cache_load(fallbackAdoptCache, blob.data(), blob.size());
				RememberAdopted(key);
				return Status::Ready;
			}
			case NlsPipelinePreparation::Status::Failed: return Status::Failed;
			default: return Status::Missing;
			}
		}

		// The fallback entry follows the status; the host is told only when it changes.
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

		std::shared_ptr<NlsPipelinePreparation> activeWorker;
		uint64_t reaperOwnerId = 0;
		std::mutex cancelMutex;
		std::shared_ptr<std::atomic<bool>> activeCancel;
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

		std::set<std::string> adopted;
		std::vector<std::string> adoptedOrder;
		bool externalAdoptWired = false;
		Gate gate;
		std::atomic<bool> pending{ false };
		KeyInfo info;
		FactorsInForce inForce;
		bool engaged = false;
		std::atomic<bool> stopped{ false };
		std::string lastStatus;
		double submitHoldoff = 0.0;
		unsigned long long submitAttempts = 0;
		std::function<double()> clock;
	};
}
