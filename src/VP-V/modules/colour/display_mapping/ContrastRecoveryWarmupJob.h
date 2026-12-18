// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/NlsPipelinePreparation.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/ShaderCompileCounter.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/WarmupWorkerReaper.h>
#include <VP-V/core/WarmCacheMarker.h>
#include <VP-V/modules/colour/display_mapping/ContrastRecoveryWarmup.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>

#include <DebugLog.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/filters.h>
#include <libplacebo/gamut_mapping.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/dithering.h>
#include <libplacebo/shaders/sampling.h>
#include <libplacebo/tone_mapping.h>

#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Contrast-recovery 0 <-> >0 crossing shader warm-up worker and renderer-facing controller (L2 Stage B).
//
// Pattern (same as VpMotionWarmup in MotionWarmupJob.h + VpWarmupReaper):
//   - Private D3D11 device + PRIVATE pl_cache (worker never writes into the renderer's shared pl_cache);
//   - Snapshots the finalized source/target pl_frame, pl_render_params, pl_color_map_params (with the
//     target contrast_recovery polarity), and live hook stage-barrier topology;
//   - Runs ONE private pl_render_image with zero-dispatch PL_HOOK_SIG_TEX stage-barrier hooks matching the
//     live chain's FBO flush boundaries (plus an OutputEncodingRepair twin when present), so libplacebo
//     emits the exact GLSL and pl_cache key of the live render;
//   - Serializes the private cache (pl_cache_save) into a shared_ptr<Published> map;
//   - Render thread adopts finished blobs BETWEEN frame windows (OnFrameDequeued, VP-V pathway only) via
//     ShaderCompileCounter::AdoptWorkerCache; Ready only AFTER adoption;
//   - Cooperative cancel + VpWarmupReaper::Retire ensures Stop()/Destroy() never blocks on D3DCompile.
namespace VpContrastRecoveryWarmup
{
	namespace detail
	{
		constexpr unsigned long long kExtendedRangeRestoreSignature = 0x5650585252535452ULL;      // "VPXRRSTR"
		constexpr unsigned long long kExtendedRangeRestoreTexSignature = 0x5650585252535454ULL;   // "VPXRRSTT"
		constexpr unsigned long long kExtendedRangeLateRestoreSignature = 0x565058524C415445ULL;  // "VPXRLATE"

		// Stage barriers that control libplacebo pass fusion / intermediate FBO boundaries around tone mapping.
		constexpr unsigned int kTrackedBarrierStages =
			static_cast<unsigned int>(PL_HOOK_RGB) |
			static_cast<unsigned int>(PL_HOOK_LINEAR) |
			static_cast<unsigned int>(PL_HOOK_SIGMOID) |
			static_cast<unsigned int>(PL_HOOK_PRE_KERNEL) |
			static_cast<unsigned int>(PL_HOOK_POST_KERNEL) |
			static_cast<unsigned int>(PL_HOOK_SCALED) |
			static_cast<unsigned int>(PL_HOOK_PRE_OUTPUT) |
			static_cast<unsigned int>(PL_HOOK_OUTPUT);

		inline std::string FilterIdentity(const pl_filter_config* cfg)
		{
			if (!cfg)
				return std::string();
			std::string out = cfg->name ? cfg->name : "";
			out += ":";
			out += (cfg->kernel && cfg->kernel->name) ? cfg->kernel->name : "";
			out += ":";
			out += (cfg->window && cfg->window->name) ? cfg->window->name : "";
			out += cfg->polar ? ":P" : ":O";
			return out;
		}

		inline FrameKey DescribeFrame(const pl_frame& frame)
		{
			FrameKey fk;
			const int count = (frame.num_planes > 0 && frame.num_planes <= PL_MAX_PLANES) ? frame.num_planes : 0;
			fk.planes.reserve(static_cast<size_t>(count));
			for (int i = 0; i < count; ++i)
			{
				const pl_plane& pl = frame.planes[i];
				if (!pl.texture)
				{
					fk.planes.clear();
					return fk;
				}
				PlaneKey pk;
				pk.format = pl.texture->params.format && pl.texture->params.format->name
					? pl.texture->params.format->name : "";
				pk.w = pl.texture->params.w;
				pk.h = pl.texture->params.h;
				pk.components = pl.components;
				pk.flipped = pl.flipped;
				pk.shiftX = pl.shift_x;
				pk.shiftY = pl.shift_y;
				for (int c = 0; c < 4; ++c)
					pk.mapping[c] = pl.component_mapping[c];
				fk.planes.push_back(std::move(pk));
			}
			fk.reprSys = static_cast<int>(frame.repr.sys);
			fk.reprLevels = static_cast<int>(frame.repr.levels);
			fk.reprAlpha = static_cast<int>(frame.repr.alpha);
			fk.sampleDepth = frame.repr.bits.sample_depth;
			fk.colorDepth = frame.repr.bits.color_depth;
			fk.bitShift = frame.repr.bits.bit_shift;
			fk.hasDovi = frame.repr.dovi != nullptr;
			if (frame.repr.dovi)
			{
				for (int c = 0; c < 3; ++c)
				{
					const auto& comp = frame.repr.dovi->comp[c];
					fk.doviPivots[c] = static_cast<int>(comp.num_pivots);
					const int numSegs = comp.num_pivots > 1
						? (std::min)(static_cast<int>(comp.num_pivots) - 1, 8)
						: 0;
					unsigned int packedReshape = 0u;
					for (int s = 0; s < numSegs; ++s)
					{
						const unsigned int m = static_cast<unsigned int>(comp.method[s]) & 0x3u;
						const unsigned int ord = (m != 0u) ? (static_cast<unsigned int>(comp.mmr_order[s]) & 0x3u) : 0u;
						packedReshape |= ((m | (ord << 2)) << (s * 4));
					}
					fk.doviMethod[c] = packedReshape;
				}
			}
			fk.primaries = static_cast<int>(frame.color.primaries);
			fk.transfer = static_cast<int>(frame.color.transfer);
			fk.isHdr = pl_color_space_is_hdr(&frame.color);
			fk.hdrPrim[0] = static_cast<double>(frame.color.hdr.prim.red.x);
			fk.hdrPrim[1] = static_cast<double>(frame.color.hdr.prim.red.y);
			fk.hdrPrim[2] = static_cast<double>(frame.color.hdr.prim.green.x);
			fk.hdrPrim[3] = static_cast<double>(frame.color.hdr.prim.green.y);
			fk.hdrPrim[4] = static_cast<double>(frame.color.hdr.prim.blue.x);
			fk.hdrPrim[5] = static_cast<double>(frame.color.hdr.prim.blue.y);
			fk.hdrPrim[6] = static_cast<double>(frame.color.hdr.prim.white.x);
			fk.hdrPrim[7] = static_cast<double>(frame.color.hdr.prim.white.y);
			const double cw = std::fabs(static_cast<double>(frame.crop.x1) - static_cast<double>(frame.crop.x0));
			const double ch = std::fabs(static_cast<double>(frame.crop.y1) - static_cast<double>(frame.crop.y0));
			fk.cropW = cw > 0.0 ? cw : (!fk.planes.empty() ? static_cast<double>(fk.planes[0].w) : 0.0);
			fk.cropH = ch > 0.0 ? ch : (!fk.planes.empty() ? static_cast<double>(fk.planes[0].h) : 0.0);
			fk.cropFlipX = frame.crop.x1 < frame.crop.x0;
			fk.cropFlipY = frame.crop.y1 < frame.crop.y0;
			fk.rotation = static_cast<int>(frame.rotation);
			fk.field = static_cast<int>(frame.field);
			fk.lutSignature = frame.lut ? static_cast<unsigned long long>(frame.lut->signature) : 0ULL;
			fk.lutType = static_cast<int>(frame.lut_type);
			fk.hasProfile = frame.profile.data != nullptr && frame.profile.len > 0;
			return fk;
		}

		// Zero-dispatch PL_HOOK_SIG_TEX barrier hook: forces libplacebo to flush the upstream pass to its
		// stage FBO without dispatching or compiling any dummy shader of its own.
		inline pl_hook_res PassthroughBarrier(void*, const pl_hook_params*)
		{
			pl_hook_res none{};
			none.output = PL_HOOK_SIG_NONE;
			return none;
		}

		inline pl_hook MakeBarrierHook(enum pl_hook_stage stage)
		{
			pl_hook h{};
			h.stages = stage;
			h.input = PL_HOOK_SIG_TEX;
			// Low 16 bits reserved strictly for pl_hook_stage bitmask (bits 0..15) so no stages collide.
			h.signature = 0x5650435242410000ULL | static_cast<unsigned long long>(stage);
			h.hook = &PassthroughBarrier;
			return h;
		}
	}

	// Matches libplacebo renderer.c:2261 HDR tone-adaptation check: true when tone mapping (and therefore
	// contrast recovery's feature-map extraction) actually runs between source and target.
	inline bool NeedsToneAdaptation(const pl_frame& source, const pl_frame& target, const pl_render_params& params)
	{
		pl_color_space src = source.color;
		pl_color_space dst = target.color;
		pl_color_space_infer_map(&src, &dst);
		if (!pl_color_space_is_hdr(&src))
			return false;
		float srcMax = src.hdr.max_luma;
		if (src.hdr.max_pq_y > 0.0f)
		{
			const float pqMax = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, src.hdr.max_pq_y);
			if (pqMax > srcMax)
				srcMax = pqMax;
		}
		const float dstMax = dst.hdr.max_luma;
		if (srcMax > dstMax + 1e-6f)
			return true;
		if (params.peak_detect_params != nullptr)
			return true;
		const pl_color_map_params& cm = params.color_map_params
			? *params.color_map_params
			: pl_color_map_default_params;
		if (cm.inverse_tone_mapping && dstMax > srcMax + 1e-6f)
			return true;
		return false;
	}

#if defined(VP_LIBPLACEBO_BETA)
	// Matches libplacebo colorspace.c:2319 film_strength clamp [0.0, 2.0] (NaN -> 0.0).
	inline float ClampFilmStrength(float strength)
	{
		if (!(strength >= 0.0f))
			return 0.0f;
		if (strength > 2.0f)
			return 2.0f;
		return strength;
	}
#endif

	struct SteadyHookFacts
	{
		const pl_hook* dejudderCacheHook = nullptr;
		const pl_hook* occlusionMaskHook = nullptr;
		bool steadyDejudderCache = false;
		bool steadyOcclusionMask = false;
		bool steadyEncodingRepair = false;
	};

	// Builds the full warm-up contract from the finalized live frame, render parameters, and hook chain.
	inline Contract BuildContract(unsigned long long revision, const pl_frame& source, const pl_frame& target,
		const pl_render_params& params, const pl_hook* const* hooks, int numHooks,
		const pl_hook* repairHook, bool targetActive, bool processedSource = false,
		float targetRecoveryValue = -1.0f, const SteadyHookFacts* steadyHooks = nullptr)
	{
		Contract c;
		c.revision = revision;
		c.targetActive = targetActive;
		c.processedSource = processedSource;
		c.needsToneAdaptation = NeedsToneAdaptation(source, target, params);
		c.source = detail::DescribeFrame(source);
		c.target = detail::DescribeFrame(target);

		const pl_color_map_params& cm = params.color_map_params
			? *params.color_map_params
			: pl_color_map_default_params;
		if (cm.tone_mapping_function)
		{
			c.toneMappingFunction = cm.tone_mapping_function->name ? cm.tone_mapping_function->name : "custom";
			c.toneMappingScaling = static_cast<int>(cm.tone_mapping_function->scaling);
		}
		if (cm.gamut_mapping && cm.gamut_mapping->name)
			c.gamutMapping = cm.gamut_mapping->name;
		c.hdrMetadata = static_cast<int>(cm.metadata);
		c.contrastSmoothness = static_cast<double>(cm.contrast_smoothness);
		const float effRecovery = targetRecoveryValue >= 0.0f ? targetRecoveryValue : cm.contrast_recovery;
		c.contrastRecoveryValue = (params.dynamic_constants || !targetActive) ? 0.0 : static_cast<double>(effRecovery);
		c.showClipping = cm.show_clipping;
#if defined(VP_LIBPLACEBO_BETA)
		c.filmStrength = static_cast<double>(ClampFilmStrength(cm.film_strength));
		c.vpGamutCompression = cm.vp_gamut_compression;
		c.masteringClip = static_cast<double>(cm.mastering_clip);
		c.dynamicTarget = cm.dynamic_target;
#endif
		c.lut3dTricubic = cm.lut3d_tricubic;
		c.gamutExpansion = cm.gamut_expansion;
		c.inverseToneMapping = cm.inverse_tone_mapping;
		c.forceToneMappingLut = cm.force_tone_mapping_lut;
		c.visualizeLut = cm.visualize_lut;
#if defined(PL_COLOR_MAP_PARAMS_VPV_IDENTITY_PQ_PASSTHROUGH)
		c.vpvIdentityPqPassthrough = cm.vpv_identity_pq_passthrough;
#endif

		c.upscaler = detail::FilterIdentity(params.upscaler);
		c.downscaler = detail::FilterIdentity(params.downscaler);
		c.planeUpscaler = detail::FilterIdentity(params.plane_upscaler);
		c.planeDownscaler = detail::FilterIdentity(params.plane_downscaler);
		c.frameMixer = detail::FilterIdentity(params.frame_mixer);
		c.hasSigmoid = params.sigmoid_params != nullptr;
		c.hasPeakDetect = params.peak_detect_params != nullptr;
		c.peakAllowDelayed = params.peak_detect_params && params.peak_detect_params->allow_delayed;
		c.hasDeband = params.deband_params != nullptr;
		c.debandIterations = params.deband_params ? params.deband_params->iterations : 0;
		c.hasDither = params.dither_params != nullptr;
		if (params.dither_params)
		{
			c.ditherMethod = static_cast<int>(params.dither_params->method);
			c.ditherLutSize = params.dither_params->lut_size;
			c.ditherTemporal = params.dither_params->temporal;
			c.ditherTransfer = static_cast<int>(params.dither_params->transfer);
		}
		if (params.error_diffusion && params.error_diffusion->name)
			c.errorDiffusion = params.error_diffusion->name;
		c.hasColorAdjustment = params.color_adjustment != nullptr;
		c.hasCone = params.cone_params != nullptr;
		if (params.cone_params)
		{
			c.coneMask = static_cast<int>(params.cone_params->cones);
			c.coneStrength = static_cast<double>(params.cone_params->strength);
		}
		c.hasBlend = params.blend_params != nullptr;
		c.hasDeinterlace = params.deinterlace_params != nullptr;
		c.hasDistort = params.distort_params != nullptr;
		c.renderLutSignature = params.lut ? static_cast<unsigned long long>(params.lut->signature) : 0ULL;
		c.renderLutType = static_cast<int>(params.lut_type);
		c.skipAntiAliasing = params.skip_anti_aliasing;
		c.disableLinearScaling = params.disable_linear_scaling;
		c.disableBuiltinScalers = params.disable_builtin_scalers;
		c.correctSubpixelOffsets = params.correct_subpixel_offsets;
		c.forceDither = params.force_dither;
		c.disableDitherGammaCorrection = params.disable_dither_gamma_correction;
		c.disableFbos = params.disable_fbos;
		c.forceLowBitDepthFbos = params.force_low_bit_depth_fbos;
		c.dynamicConstants = params.dynamic_constants;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
		c.fboFloat32 = params.fbo_float32;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
		c.outputFboFloat32 = params.output_fbo_float32;
#endif

		detail::HashSink hookSink;
		if (steadyHooks == nullptr)
		{
			hookSink.Int(numHooks > 0 ? numHooks : 0);
			for (int i = 0; hooks && i < numHooks; ++i)
			{
				const pl_hook* h = hooks[i];
				if (!h)
					continue;
				hookSink.Int(static_cast<long long>(h->stages));
				hookSink.Int(static_cast<long long>(h->input));
				hookSink.Int(static_cast<long long>(h->signature));
				const bool isRepair = (h == repairHook || h->signature == OutputEncodingRepair::kSignature);
				const bool isExtendedRangeRestore =
					(h->signature == detail::kExtendedRangeRestoreSignature ||
					 h->signature == detail::kExtendedRangeRestoreTexSignature ||
					 h->signature == detail::kExtendedRangeLateRestoreSignature);
				if (isRepair)
					c.hasEncodingRepair = true;
				if (h->signature == detail::kExtendedRangeRestoreTexSignature)
					c.hasExtendedRangeRestoreTex = true;
				if (isExtendedRangeRestore)
				{
					c.hasExtendedRangeRestore = true;
					const unsigned int stMask = static_cast<unsigned int>(h->stages) & detail::kTrackedBarrierStages;
					c.barrierBeforeErRestoreStages |= (c.hookBarrierStages & stMask);
				}
				if (h->input == PL_HOOK_SIG_TEX)
					c.hookBarrierStages |= (static_cast<unsigned int>(h->stages) & detail::kTrackedBarrierStages);
				else if (h->input == PL_HOOK_SIG_COLOR && !isRepair)
				{
					c.colorHookStages |= (static_cast<unsigned int>(h->stages) & detail::kTrackedBarrierStages);
					if (!isExtendedRangeRestore)
						c.hasUntwinnedColorHook = true;
				}
			}
		}
		else
		{
			int steadyCount = (steadyHooks->steadyEncodingRepair ? 1 : 0)
				+ (steadyHooks->steadyDejudderCache ? 1 : 0)
				+ (steadyHooks->steadyOcclusionMask ? 1 : 0);
			if (steadyHooks->steadyEncodingRepair)
				c.hasEncodingRepair = true;
			for (int i = 0; hooks && i < numHooks; ++i)
			{
				const pl_hook* h = hooks[i];
				if (!h || h->input == PL_HOOK_SIG_NONE)
					continue;
				const bool isRepair = (h == repairHook || h->signature == OutputEncodingRepair::kSignature);
				if (isRepair || h == steadyHooks->dejudderCacheHook || h == steadyHooks->occlusionMaskHook)
					continue;
				++steadyCount;
				hookSink.Int(static_cast<long long>(h->stages));
				hookSink.Int(static_cast<long long>(h->input));
				hookSink.Int(static_cast<long long>(h->signature));
				const bool isExtendedRangeRestore =
					(h->signature == detail::kExtendedRangeRestoreSignature ||
					 h->signature == detail::kExtendedRangeRestoreTexSignature ||
					 h->signature == detail::kExtendedRangeLateRestoreSignature);
				if (h->signature == detail::kExtendedRangeRestoreTexSignature)
					c.hasExtendedRangeRestoreTex = true;
				if (isExtendedRangeRestore)
				{
					c.hasExtendedRangeRestore = true;
					const unsigned int stMask = static_cast<unsigned int>(h->stages) & detail::kTrackedBarrierStages;
					c.barrierBeforeErRestoreStages |= (c.hookBarrierStages & stMask);
				}
				if (h->input == PL_HOOK_SIG_TEX)
					c.hookBarrierStages |= (static_cast<unsigned int>(h->stages) & detail::kTrackedBarrierStages);
				else if (h->input == PL_HOOK_SIG_COLOR)
				{
					c.colorHookStages |= (static_cast<unsigned int>(h->stages) & detail::kTrackedBarrierStages);
					if (!isExtendedRangeRestore)
						c.hasUntwinnedColorHook = true;
				}
			}
			if (steadyHooks->steadyDejudderCache)
				c.hookBarrierStages |= (static_cast<unsigned int>(PL_HOOK_PRE_OUTPUT) & detail::kTrackedBarrierStages);
			if (steadyHooks->steadyOcclusionMask)
				c.hookBarrierStages |= (static_cast<unsigned int>(PL_HOOK_OUTPUT) & detail::kTrackedBarrierStages);
			hookSink.Int(steadyCount);
			hookSink.Int(steadyHooks->steadyEncodingRepair ? 1 : 0);
			hookSink.Int(steadyHooks->steadyDejudderCache ? 1 : 0);
			hookSink.Int(steadyHooks->steadyOcclusionMask ? 1 : 0);
		}
		c.liveHooksSignature = hookSink.hash;
		return c;
	}

	struct Job
	{
		NlsPipelinePreparation::Request base;
		pl_color_map_params colorMap{};
		Contract contract;
		LUID adapter{};
		int featureLevel = 0;
		bool noCompute = false;
		bool fboFloat32 = false;
		bool outputFboFloat32 = false;
		std::shared_ptr<std::atomic<bool>> cancel;
		std::vector<uint8_t> seedBlob;

		Job(const pl_frame& source, const pl_frame& target, const pl_render_params& params,
			const Contract& c, float targetRecovery)
			: base(source, target, params, std::string()), contract(c)
		{
			colorMap = params.color_map_params ? *params.color_map_params : pl_color_map_default_params;
			colorMap.contrast_recovery = targetRecovery;
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			fboFloat32 = params.fbo_float32;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			outputFboFloat32 = params.output_fbo_float32;
#endif
		}

		bool Cancelled() const { return cancel && cancel->load(std::memory_order_acquire); }

		struct Owned
		{
			pl_d3d11 device = nullptr;
			pl_renderer renderer = nullptr;
			std::unique_ptr<OutputEncodingRepair::Hook> repair;
			std::unique_ptr<ExtendedRange::Hooks> extendedRange;
			std::vector<pl_hook> barriers;
			Job& job;
			explicit Owned(Job& j) : job(j) {}
			~Owned()
			{
				if (!device)
					return;
				pl_gpu gpu = device->gpu;
				if (extendedRange)
					extendedRange->Release();
				extendedRange.reset();
				job.base.source.Destroy(gpu);
				job.base.target.Destroy(gpu);
				pl_renderer_destroy(&renderer);
				pl_d3d11_destroy(&device);
			}
		};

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

		// Compiles the target contrast_recovery polarity into the job's private pl_cache and saves the
		// serialized bytes into `blob` for render-thread adoption between windows.
		bool Compile(std::vector<uint8_t>& blob)
		{
			VpSkeleton::VramUsers::SuppressThreadScope vramSuppress;
			GpuAttribution::SuppressThreadScope attrSuppress;
			if (Cancelled())
				return false;
			// Declared before `owned`: destroyed after the device that used it. Serves pre-existing
			// shaders from `seedBlob` on demand while keeping WriteMarker strictly domain-isolated.
			VpWarmCacheMarker::SeedBackedPrivateCache priv(seedBlob);
			std::vector<uint8_t>().swap(seedBlob);
			if (!priv.cache || Cancelled())
				return false;
			Owned owned(*this);
			if (!CreateDevice(owned, priv.cache) || Cancelled())
				return false;
			pl_gpu gpu = owned.device->gpu;
			if (contract.processedSource)
			{
				const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 16, 0,
					static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_BLITTABLE));
				if (!fmt)
					return false;
				const int dstW = base.target.textures[0].w;
				const int dstH = base.target.textures[0].h;
				base.target.formats[0] = fmt->name;
				base.target.textures[0] = {};
				base.target.textures[0].w = dstW;
				base.target.textures[0].h = dstH;
				base.target.textures[0].sampleable = true;
				base.target.textures[0].renderable = true;
				base.target.textures[0].blit_src = true;
				base.target.textures[0].blit_dst = true;
				base.target.value.num_planes = 1;
				base.target.value.planes[0] = {};
				base.target.value.planes[0].components = 4;
				for (int c = 0; c < 4; ++c)
					base.target.value.planes[0].component_mapping[c] = c;
				base.target.value.planes[0].flipped = false;
				base.target.value.repr = pl_color_repr_rgb;
				base.target.value.repr.levels = PL_COLOR_LEVELS_FULL;
				base.target.value.repr.alpha = PL_ALPHA_NONE;
				base.target.value.field = PL_FIELD_NONE;
				base.target.value.first_field = PL_FIELD_NONE;
			}
			if (!base.source.Create(gpu) || !base.target.Create(gpu) || Cancelled())
				return false;

			static const enum pl_hook_stage kPreOutputStages[] = {
				PL_HOOK_RGB, PL_HOOK_LINEAR, PL_HOOK_SIGMOID, PL_HOOK_PRE_KERNEL,
				PL_HOOK_POST_KERNEL, PL_HOOK_SCALED, PL_HOOK_PRE_OUTPUT
			};
			owned.barriers.reserve(8);
			std::vector<const pl_hook*> hooks;
			ExtendedRange::Decision erDecision;
			if (contract.hasExtendedRangeRestore)
			{
				ExtendedRange::Settings erSettings;
				erSettings.hdrDynamicToneMapping = base.options->params.peak_detect_params != nullptr;
				erDecision = ExtendedRange::Decide(true, erSettings, base.source.value.color, base.target.value.color,
					base.target.value.lut, base.target.value.lut ? base.target.value.lut_type : PL_LUT_UNKNOWN);
				if (erDecision.Active())
				{
					owned.extendedRange.reset(new ExtendedRange::Hooks());
					owned.extendedRange->SetFrame(erDecision, base.target.value.color);
				}
			}
			for (enum pl_hook_stage st : kPreOutputStages)
			{
				const unsigned int stBit = static_cast<unsigned int>(st);
				const pl_hook* erHook = nullptr;
				if (owned.extendedRange)
				{
					if (st == PL_HOOK_RGB)
					{
						erHook = owned.extendedRange->Carry();
					}
					else if (st == PL_HOOK_SCALED && erDecision.ScaledRestore())
					{
						erHook = owned.extendedRange->Restore(true);
						if (erHook && ((erHook->input == PL_HOOK_SIG_TEX) != contract.hasExtendedRangeRestoreTex))
							erHook = owned.extendedRange->Restore(false);
					}
					else if (st == PL_HOOK_PRE_OUTPUT && erDecision.LateRestore())
					{
						erHook = owned.extendedRange->LateRestore();
					}
				}
				const bool needBarrier = (contract.hookBarrierStages & stBit) != 0 &&
					(!erHook || erHook->input != PL_HOOK_SIG_TEX);
				const bool barrierBeforeEr = needBarrier && (contract.barrierBeforeErRestoreStages & stBit) != 0;
				if (barrierBeforeEr)
				{
					owned.barriers.push_back(detail::MakeBarrierHook(st));
					hooks.push_back(&owned.barriers.back());
				}
				if (erHook)
					hooks.push_back(erHook);
				if (needBarrier && !barrierBeforeEr)
				{
					owned.barriers.push_back(detail::MakeBarrierHook(st));
					hooks.push_back(&owned.barriers.back());
				}
			}
			if (contract.hasUntwinnedColorHook)
				DebugLog::Log("Contrast-recovery warm-up: untwinned color hook stage(s) 0x%x; those pass variants compile on first use",
					contract.colorHookStages);
			if (contract.hasEncodingRepair && !contract.processedSource)
			{
				owned.repair.reset(new OutputEncodingRepair::Hook());
				owned.repair->SetTarget(base.target.value.repr);
				if (const pl_hook* rh = owned.repair->Get())
					hooks.push_back(rh);
			}
			if ((contract.hookBarrierStages & static_cast<unsigned int>(PL_HOOK_OUTPUT)) != 0 && !contract.processedSource)
			{
				owned.barriers.push_back(detail::MakeBarrierHook(PL_HOOK_OUTPUT));
				hooks.push_back(&owned.barriers.back());
			}

			if (Cancelled())
				return false;
			pl_render_params params = base.options->params;
			params.color_map_params = &colorMap;
			params.hooks = hooks.empty() ? nullptr : hooks.data();
			params.num_hooks = static_cast<int>(hooks.size());
#if defined(PL_RENDER_PARAMS_FBO_FLOAT32)
			params.fbo_float32 = fboFloat32;
#endif
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			params.output_fbo_float32 = outputFboFloat32;
#endif
			if (contract.processedSource)
			{
				params.frame_mixer = nullptr;
				params.dither_params = nullptr;
				params.error_diffusion = nullptr;
				params.blend_params = nullptr;
			}
			pl_frame image = base.source.value;
			image.prev = image.next = nullptr;
			if (!pl_render_image(owned.renderer, &image, &base.target.value, &params))
				return false;
			if (Cancelled())
				return false;
			pl_gpu_finish(gpu);
			if (Cancelled())
				return false;
#if defined(VP_LIBPLACEBO_BETA)
			// libplacebo 7.388 mastering_clip (> 1e-3f shader branch guard) only activates once peak detection
			// has populated obj->peak.max_y_pq (> 0) after Frame 1. Render a second pass on the same renderer
			// so priv.cache captures both mclip == 0 (Frame 1) and mclip > 1e-3f (Frame 2+) shader keys.
			if (params.peak_detect_params != nullptr && colorMap.mastering_clip > 1e-3f)
			{
				if (!pl_render_image(owned.renderer, &image, &base.target.value, &params))
					return false;
				if (Cancelled())
					return false;
				pl_gpu_finish(gpu);
				if (Cancelled())
					return false;
			}
#endif
			const std::string pkey = MakeKey(contract);
			const uint64_t markerKey = pkey.empty()
				? 0
				: VpWarmCacheMarker::WriteMarkerWithExtraKeys(priv.cache, "contrast_recovery", pkey, priv.UsedSeedKeys());
			VpWarmCacheMarker::SaveDeltaBlob(priv.cache, priv.SeedKeys(), markerKey, blob);
			return !Cancelled() && (!blob.empty() || priv.UsedAnyShader());
		}
	};

	struct Context
	{
		const pl_frame& source;
		const pl_frame& target;
		const pl_render_params& params;
		ID3D11Device* device;
		pl_cache cache;
		bool cacheEnabled;
		bool noCompute;
	};

	struct Published
	{
		std::mutex mutex;
		std::map<std::string, std::vector<uint8_t>> blobs;
		std::atomic<bool> any{ false };
	};

	inline bool Submit(NlsPipelinePreparation& worker, const std::string& key, const std::string& label,
		const Context& context, const Contract& contract, float targetRecovery,
		const std::shared_ptr<Published>& published,
		const std::shared_ptr<std::atomic<bool>>& cancel = nullptr)
	{
		try
		{
			auto job = std::make_shared<Job>(context.source, context.target, context.params, contract, targetRecovery);
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
			Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC description{};
			if (!context.device || FAILED(context.device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) ||
				FAILED(dxgiDevice->GetAdapter(adapter.GetAddressOf())) || FAILED(adapter->GetDesc(&description)))
				throw std::runtime_error("preparation adapter missing");
			job->adapter = description.AdapterLuid;
			job->featureLevel = context.device->GetFeatureLevel();
			job->noCompute = context.noCompute;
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
					DebugLog::Log("Contrast-recovery shader warm-up threw (%s)", error.what());
				}
				bool cancelled = job->Cancelled();
				if (prepared && !cancelled)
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
				else
				{
					prepared = false;
				}
				DebugLog::Log("VP contrast-recovery background warm-up: target=%s thread=%lu ready=%d cancelled=%d elapsed_ms=%.2f",
					label.c_str(), GetCurrentThreadId(), prepared ? 1 : 0, cancelled ? 1 : 0,
					std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
				return prepared;
			});
		}
		catch (const std::exception& error)
		{
			DebugLog::Log("Contrast-recovery shader warm-up rejected for %s (%s)", label.c_str(), error.what());
			return worker.Submit(key, [] { return false; });
		}
	}

	inline std::string ResolveAdapterEnvTag(ID3D11Device* device, bool noCompute)
	{
		if (device == nullptr && !noCompute)
			return std::string();
		int32_t luidHigh = 0;
		uint32_t luidLow = 0;
		int featureLevel = 0;
		if (device != nullptr)
		{
			featureLevel = static_cast<int>(device->GetFeatureLevel());
			Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
			if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgiDev.GetAddressOf()))) && dxgiDev)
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
		return VpWarmCacheMarker::FormatAdapterEnvTag(luidHigh, luidLow, featureLevel, noCompute);
	}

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
			bool hold = false;               // true: keep color_map_params.contrast_recovery on heldRecovery
			float heldRecovery = 0.0f;       // the currently compiled polarity's contrast_recovery value
			bool hasHeldFilmStrength = false;
			float heldFilmStrength = 0.0f;   // libplacebo 7.377 film_strength matching the held polarity
			bool fallbackChanged = false;
			FallbackCatalog::Decision fallback;
		};

		// Render thread, once per VP-V frame after entrance, frameParams, and frameHooks are finalized.
		// `makeContract` is invoked ONLY when a polarity crossing (effective CR on <-> off) is actually requested
		// on a tone-adapted frame (zero allocations on steady or non-tone-adapted frames).
		template <class ContractFn>
		Outcome Evaluate(unsigned long long revision, float wantRecovery, const Context& context, ContractFn makeContract)
		{
			Outcome out;
			if (!NeedsToneAdaptation(context.source, context.target, context.params))
			{
				Release(out);
				return out;
			}
			const float smoothness = context.params.color_map_params
				? context.params.color_map_params->contrast_smoothness
				: pl_color_map_default_params.contrast_smoothness;
			const bool wantActive = EffectiveContrastRecoveryActive(wantRecovery, smoothness);
			const bool dynamicConstants = context.params.dynamic_constants;
#if defined(VP_LIBPLACEBO_BETA)
			const float rawFilmStrength = context.params.color_map_params
				? context.params.color_map_params->film_strength
				: pl_color_map_default_params.film_strength;
			const float wantFilmClamped = ClampFilmStrength(rawFilmStrength);
#else
			const float wantFilmClamped = 0.0f;
#endif
			if (hasLastPolarity && revision != lastRevision)
			{
				Cancel();
				if (activeWorker)
					activeWorker->Invalidate(true);
				{
					std::lock_guard<std::mutex> lock(published->mutex);
					published->blobs.clear();
					published->any.store(false, std::memory_order_release);
				}
				gate.Reset();
				ClearAdopted();
				hasLastPolarity = false;
				lastBakedRecovery = 0.0f;
				hasLastFilmStrength = false;
				lastFilmStrength = 0.0f;
				retry = false;
				loggedKey.clear();
				submitHoldoff = 0.0;
				Release(out);
			}
			lastRevision = revision;
			if (!hasLastPolarity)
			{
				hasLastPolarity = true;
				lastPolarity = wantActive;
				lastBakedRecovery = wantActive ? wantRecovery : 0.0f;
				if (wantActive)
					lastPositiveRecovery = wantRecovery;
				RecordFilmStrength(wantFilmClamped);
				Release(out);
				return out;
			}
			const bool polarityChanged = (wantActive != lastPolarity);
#if defined(VP_LIBPLACEBO_BETA)
			const bool filmChanged = hasLastFilmStrength && (wantFilmClamped != lastFilmStrength);
#else
			const bool filmChanged = false;
#endif
			const bool bakedRecoveryChanged = (!dynamicConstants && wantActive && wantRecovery != lastBakedRecovery);
			if (!polarityChanged && !filmChanged && !bakedRecoveryChanged)
			{
				if (wantActive)
				{
					lastPositiveRecovery = wantRecovery;
					lastBakedRecovery = wantRecovery;
				}
				RecordFilmStrength(wantFilmClamped);
				retry = false;
				Release(out);
				return out;
			}

			// Crossing requested between effective contrast_recovery off and on.
			Contract contract = makeContract();
			if (contract.adapterEnvTag.empty() && (context.device != nullptr || context.noCompute))
				contract.adapterEnvTag = ResolveAdapterEnvTag(context.device, context.noCompute);
			const std::string key = MakeKey(contract);
			const std::string label = Label(contract);
			const double now = Now();
			Step step;
			if (!context.cacheEnabled)
			{
				step = gate.Skip("the shader cache is off by diagnostic setting", label);
			}
			else
			{
				if (!key.empty() && Lookup(key) == Status::Missing && context.cache)
				{
					if (VpWarmCacheMarker::IsSatisfied(context.cache, "contrast_recovery", key))
					{
						Cancel();
						if (activeWorker)
							activeWorker->Invalidate(false);
						RememberAdopted(key);
						gate.NoteReady(key);
						retry = false;
						if (loggedKey != key)
						{
							loggedKey = key;
							DebugLog::Log("Contrast-recovery warm-up: %s already satisfied by shader cache; skipping background compile", label.c_str());
						}
					}
				}
				const Status status = key.empty() ? Status::Missing : Lookup(key);
				step = gate.Evaluate(true, key, label, status, now);
				if (step.submit)
					retry = true;
				if (retry && !key.empty() && now >= submitHoldoff)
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
						if (Submit(*activeWorker, key, label, context, contract, wantRecovery, published, jobCancel))
						{
							AdoptCancelToken(std::move(jobCancel));
							retry = false;
							if (loggedKey != key)
							{
								loggedKey = key;
								DebugLog::Log("Contrast-recovery warm-up: compiling %s in the background", label.c_str());
							}
						}
						else
						{
							// Matches VpMotionWarmup::Controller submit-contention backoff (0.25 s); keep running job uncancelled.
							submitHoldoff = now + 0.25;
						}
					}
				}
			}
			// VPV-FALLBACK contrast recovery warm-up
			if (!step.log.empty())
				DebugLog::Log("%s", step.log.c_str());
			pending.store(step.pending, std::memory_order_release);
			Publish(out, step.status);
			if (step.allow)
			{
				lastPolarity = wantActive;
				lastBakedRecovery = wantActive ? wantRecovery : 0.0f;
				if (wantActive)
					lastPositiveRecovery = wantRecovery;
				RecordFilmStrength(wantFilmClamped);
				retry = false;
				out.hold = false;
			}
			else
			{
				out.hold = true;
				out.heldRecovery = lastPolarity ? lastPositiveRecovery : 0.0f;
				ApplyHeldFilmStrength(out);
			}
			return out;
		}

		// Direct overload for callers / unit tests that already constructed `Contract`.
		Outcome Evaluate(const Context& context, const Contract& contract, float wantRecovery)
		{
			return Evaluate(contract.revision, wantRecovery, context, [&contract]() { return contract; });
		}

		bool Pending() const { return pending.load(std::memory_order_acquire); }

		// Render thread, at FrameBegin and BEFORE the window opens (VP-V pathway only).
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
				DebugLog::Log("Contrast-recovery warm-up: adopted compiled shaders (%zu bytes) into the shared cache",
					entry.second.size());
			}
			return total;
		}

		void Cancel()
		{
			std::lock_guard<std::mutex> lk(cancelMutex);
			if (activeCancel)
				activeCancel->store(true, std::memory_order_release);
		}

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
			gate.Reset();
			ClearAdopted();
			hasLastPolarity = false;
			lastPolarity = false;
			lastPositiveRecovery = 0.0f;
			lastBakedRecovery = 0.0f;
			hasLastFilmStrength = false;
			lastFilmStrength = 0.0f;
			pending.store(false, std::memory_order_release);
			retry = false;
			loggedKey.clear();
			submitHoldoff = 0.0;
		}

		// Re-arms submission on a live renderer returning to VP-V after an Original-pathway Stop().
		void Resume() noexcept { stopped.store(false, std::memory_order_release); }

		void Reset()
		{
			stopped.store(false, std::memory_order_release);
			Cancel();
			if (activeWorker)
				activeWorker->Invalidate(true);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			gate.Reset();
			ClearAdopted();
			hasLastPolarity = false;
			lastPolarity = false;
			lastPositiveRecovery = 0.0f;
			lastBakedRecovery = 0.0f;
			hasLastFilmStrength = false;
			lastFilmStrength = 0.0f;
			pending.store(false, std::memory_order_release);
			retry = false;
			loggedKey.clear();
			submitHoldoff = 0.0;
		}

		Outcome EnterOriginalPathway()
		{
			Outcome out;
			pending.store(false, std::memory_order_release);
			retry = false;
			Cancel();
			if (activeWorker)
				activeWorker->Invalidate(true);
			{
				std::lock_guard<std::mutex> lock(published->mutex);
				published->blobs.clear();
				published->any.store(false, std::memory_order_release);
			}
			gate.Reset();
			ClearAdopted();
			hasLastPolarity = false;
			lastBakedRecovery = 0.0f;
			hasLastFilmStrength = false;
			lastFilmStrength = 0.0f;
			Release(out);
			return out;
		}

	private:
		static double Now()
		{
			return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		// Installs the accepted job's cancel token and signals any superseded prior job only after Submit succeeds.
		void AdoptCancelToken(std::shared_ptr<std::atomic<bool>> next)
		{
			std::lock_guard<std::mutex> lk(cancelMutex);
			if (activeCancel)
				activeCancel->store(true, std::memory_order_release);
			activeCancel = std::move(next);
		}

		Status Lookup(const std::string& key) const
		{
			if (adopted.count(key) > 0)
				return Status::Ready;
			const NlsPipelinePreparation::Status st = activeWorker
				? activeWorker->Get(key)
				: NlsPipelinePreparation::Status::Missing;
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

		void Release(Outcome& out)
		{
			if (!engaged && !pending.load(std::memory_order_acquire))
				return;
			pending.store(false, std::memory_order_release);
			gate.Evaluate(false, std::string(), std::string(), Status::Missing, 0.0);
			Publish(out, std::string());
		}

		void RecordFilmStrength(float clampedStrength)
		{
#if defined(VP_LIBPLACEBO_BETA)
			hasLastFilmStrength = true;
			lastFilmStrength = clampedStrength;
#else
			(void)clampedStrength;
#endif
		}

		void ApplyHeldFilmStrength(Outcome& out) const
		{
#if defined(VP_LIBPLACEBO_BETA)
			if (hasLastFilmStrength)
			{
				out.hasHeldFilmStrength = true;
				out.heldFilmStrength = lastFilmStrength;
			}
#else
			(void)out;
#endif
		}

		std::shared_ptr<NlsPipelinePreparation> activeWorker;
		uint64_t reaperOwnerId = 0;
		mutable std::mutex cancelMutex;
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

		std::set<std::string> adopted;   // render thread only
		std::vector<std::string> adoptedOrder;
		Gate gate;
		std::atomic<bool> pending{ false };
		bool hasLastPolarity = false;
		bool lastPolarity = false;
		float lastPositiveRecovery = 0.0f;
		float lastBakedRecovery = 0.0f;
		bool hasLastFilmStrength = false;
		float lastFilmStrength = 0.0f;
		unsigned long long lastRevision = 0;
		bool engaged = false;
		bool retry = false;
		std::atomic<bool> stopped{ false };
		std::string lastStatus;
		std::string loggedKey;
		double submitHoldoff = 0.0;
	};
}
