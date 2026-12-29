// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// =========================================================================
// LvrHostInternal.h — Shared Internal Preamble & Helpers for Host TUs
// =========================================================================
// Purpose:
//   Single shared internal header included by all compiled VP-V renderer host
//   translation units (VpvHostImpl.cpp, VpvHostStore.cpp, LvrHostTeardown.cpp,
//   and future Phase 2-5 LvrHost*.cpp slices). Centralizes the common Bill,
//   D3D11, DXGI, libplacebo, and VP-V host includes plus shared helpers
//   previously trapped in anonymous namespaces inside VpvHostImpl.cpp and
//   LvrHostAccess.inl.
//
// Ownership & Lifetime:
//   - Header-only inline helpers and declarations for out-of-line utilities
//     defined once in VpvHostStore.cpp.
//   - Zero static or thread_local storage is defined in this header; all
//     process-wide / per-thread host storage lives strictly in VpvHostStore.cpp.
//
// Thread-Affinity Contract:
//   - Every helper documents its exact thread affinity and lock contract below.
//   - Callers MUST include <pch.h> BEFORE including this header (MSVC PCH rule).
//
// TU Membership:
//   - Included ONLY by renderer-DLL host TUs registered in
//     src/VP-V/build/VpvRendererCommon.items.props (VPRenderer.dll and
//     VPRendererBeta.dll).
//   - NEVER included by Bill's LibplaceboVideoRenderer.cpp and NEVER compiled
//     into VideoProcessor-Lib.lib.
// =========================================================================

// ---- Common Bill, DXGI/D3D11, libplacebo & VP-V Host Dependencies -------

#include <vprenderer/LibplaceboVideoRenderer.h>

#include <ConfigFile.h>
#include <DebugLog.h>
#include <DolbyVisionTunnelInput.h>
#include <HdrTargetLuminance.h>
#include <MotionConfig.h>
#include <NlsGeometryPolicy.h>
#include <RendererConfigView.h>
#include <SceneDetector.h>
#include <SubtitleBoxDetector.h>
#include <SubtitleCutPaste.h>
#include <ToneMappingTuning.h>
#include <UnifiedProfileRuntime.h>
#include <microsoft_directshow/MadVRShaderLoader.h>
#include <video_frame_formatter/IVideoFrameFormatter.h>
#include <vprenderer/AlphaD3D11FrameGpuTimer.h>
#include <vprenderer/AlphaNativeRgbIngress.h>
#include <vprenderer/AlphaPresentationTelemetry.h>
#include <vprenderer/AlphaQueuePolicy.h>
#include <vprenderer/AlphaSourceCropPolicy.h>
#include <vprenderer/AnamorphicPresentation.h>
#include <vprenderer/HdrPeakAnalysisCrop.h>
#include <vprenderer/LibplaceboDisplayLut.h>
#include <vprenderer/LibplaceboOutputPolicy.h>
#include <vprenderer/LibplaceboRenderParameters.h>
#include <vprenderer/NlsHookRecovery.h>
#include <vprenderer/TemporalRenderer.h>

#include <d3d11.h>
#include <dxgi1_6.h>

#pragma warning(push)
#pragma warning(disable : 4201 4244 4324)
#include <libplacebo/cache.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/filters.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/swapchain.h>
#include <libplacebo/tone_mapping.h>
#include <libplacebo/utils/upload.h>
#pragma warning(pop)

#include <VP-V/host/VpvHostBridge.h>
#include <VP-V/host/VpvLvrSeam.h>
#include <VP-V/modules/colour/VpvRenderParameters.h>
#include <VP-V/modules/control/diagnostics/DiagnosticsAdapter.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/motion/estimation/MatcherSettings.h>
#include <VP-V/modules/output/presentation/MonitorRefreshQuery.h>
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>

#include <VP-V/host/VpvHostState.h>
#include <VP-V/host/LvrHostTeardown.h>
#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/OriginalPathway.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/host/VpvSceneTestHost.h>
#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/config/VpvSettingsDump.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoices.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/source_analysis/FrameQuiet.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <PresentationConfig.h>

#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <set>
#include <string>

namespace VpvHostInternal
{
	// =====================================================================
	// 0. Per-Renderer Host Hook Fault Recording (F63, Any Thread, No-Throw)
	// =====================================================================

	inline void RecordHookFaultNoAlloc(
		VpvHostAccess::RendererState::HookFaultState& st,
		const char* hookName,
		const char* fallbackId,
		const char* fallbackReason,
		const char* what,
		VpvHostAccess::ImplState* impl) noexcept
	{
		const uint64_t n = st.count.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if (n == 1u)
		{
			try
			{
				DebugLog::Log("VP-V hook %s caught exception (count=1; further faults counted): %s",
					hookName, what ? what : "unknown");
			}
			catch (...) {}
		}
		if (n >= 2u && impl && !st.fallbackRaised.exchange(true, std::memory_order_acq_rel))
		{
			try
			{
				impl->EngageFallback(fallbackId, fallbackReason);
			}
			catch (...)
			{
				// Keep fallbackRaised latched to prevent unbounded OOM retry allocations.
			}
		}
	}

	inline void RecordRendererHookFaultNoAlloc(
		const LibplaceboVideoRenderer* r,
		VpvHostAccess::RendererState::HookFaultSlot slot,
		const char* hookName,
		const char* fallbackId,
		const char* fallbackReason,
		const char* what,
		VpvHostAccess::ImplState* implOverride = nullptr) noexcept
	{
		VpvHostAccess::RendererState* rs = nullptr;
		if (r)
		{
			try { rs = VpvHostStore::FindRenderer(r); } catch (...) { rs = nullptr; }
		}
		if (!rs)
		{
			try
			{
				DebugLog::Log("VP-V hook %s caught exception (no renderer state): %s",
					hookName, what ? what : "unknown");
			}
			catch (...) {}
			return;
		}
		VpvHostAccess::ImplState* impl = implOverride;
		if (!impl)
		{
			try { impl = rs->FindImpl(); } catch (...) { impl = nullptr; }
		}
		RecordHookFaultNoAlloc(
			rs->m_hookFaults[static_cast<size_t>(slot)],
			hookName,
			fallbackId,
			fallbackReason,
			what,
			impl);
	}

	// =====================================================================
	// 1. Clock, Format & Alignment Helpers (Any Thread, Lock-Free)
	// =====================================================================

	using SteadyClock = std::chrono::steady_clock;

	// Thread affinity: Any thread (lock-free QPC wrapper matching Bill's clock).
	inline int64_t PerformanceCounterNow()
	{
		return Vpv::PresentationHost::PerformanceCounterNow();
	}

	// Thread affinity: Any thread (pure predicate).
	inline bool IsNativeRgbUpload(
		VideoFrameEncoding encoding,
		VideoConversionOverride videoConversionOverride,
		bool dolbyVisionTunnel)
	{
		return videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE &&
			AlphaCanUseNativeRgbUpload(encoding, dolbyVisionTunnel);
	}

	// Thread affinity: Any thread (pure predicate; matches LibplaceboVideoRenderer.cpp IsNativePlanarUpload).
	inline bool IsNativePlanarUpload(
		VideoFrameEncoding encoding,
		VideoConversionOverride videoConversionOverride,
		bool dolbyVisionTunnel) noexcept
	{
		return (encoding == VideoFrameEncoding::P210 ||
			encoding == VideoFrameEncoding::P010) &&
			!dolbyVisionTunnel &&
			videoConversionOverride == VideoConversionOverride::VIDEOCONVERSION_NONE;
	}

	// Thread affinity: Any thread (pure mapping).
	inline AlphaSourceCrop::VerticalPictureAlignment ResolveVerticalPictureAlignment(
		const std::string& alignment)
	{
		if (alignment == "top")
			return AlphaSourceCrop::VerticalPictureAlignment::TOP;
		if (alignment == "bottom")
			return AlphaSourceCrop::VerticalPictureAlignment::BOTTOM;
		return AlphaSourceCrop::VerticalPictureAlignment::CENTER;
	}

	// =====================================================================
	// 2. Original-Pathway Dispatch Predicates (Cross-Thread Mutex-Guarded)
	// =====================================================================

	// Thread affinity: Any thread (acquires VpvHostStore::StoreMutex briefly via FindRenderer/FindImplShared).
	inline bool OriginalPathwayOf(const LibplaceboVideoRenderer& r) noexcept
	{
		return VpvHostAccess::IsRendererOriginalPathway(r);
	}

	// Thread affinity: Any thread (acquires VpvHostStore::StoreMutex briefly via FindImpl).
	inline bool OriginalPathwayOf(const void* h) noexcept
	{
		return VpvHostAccess::IsOriginalPathway(h);
	}

	// Shared implementation backing IsRendererOriginalPathway / IsRendererOriginalPathwayForTest
	// (defined out-of-line in VpvHostStore.cpp).
	// Thread affinity: Any thread (cross-thread mutex-guarded via VpvHostStore).
	bool RendererOriginalPathwayOver(const LibplaceboVideoRenderer& r, const void* implKey) noexcept;

	// =====================================================================
	// 3. Scene Demand Cleanup & Bill Bridge Utilities
	// =====================================================================

	// Clears Bill's external scene-seam skeleton demand if active on this ImplState.
	// Thread affinity: Render thread, Destructor thread (post-join), or Test thread.
	inline void ClearSceneSeamDemand(Vpv::SourceAnalysisState& sa, const void* owner)
	{
		if (!sa.billSceneDemandActive)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand())
			if (sa.billSceneDemandHost != nullptr)
				demand->ClearExternalDemand(sa.billSceneDemandHost, owner);
		sa.billSceneDemandActive = false;
		sa.billSceneDemandHost = nullptr;
		sa.billSceneDemandErasures = 0;
	}

	// Loads a user GLSL shader via VP_TEST_SHADER_DIR override, Bill's static hook, or
	// DLL-directory fallback (defined out-of-line in VpvHostStore.cpp).
	// Thread affinity: Render thread or UI/Config thread.
	bool ReadUserShader(
		const std::string& filename,
		std::string& source,
		std::string& resolvedPath,
		std::string& reason);

	// Computes Bill's canonical format key for resync/file-frame tracking
	// (defined out-of-line in VpvHostStore.cpp).
	// Thread affinity: Any thread (reads immutable LvrStaticHooks entry registered at DLL load).
	uint64_t AlphaSourceFormatKey(const VideoState& state);

	// =====================================================================
	// 4. Test Shader Cache Override (RC1, Defined Out-of-Line in VpvHostStore.cpp)
	// =====================================================================

	// Thread affinity: Render thread (called once on OnGpuCreated after Bill creates s.cache).
	void LoadTestShaderCacheOverrideOnce(VpvHostAccess::ImplState& s);

	// Thread affinity: Render thread or Destructor thread (called in LvrHostTeardown Stage 5
	// before Bill's SaveShaderCache() runs; resets s.cache on exit so test runs never touch
	// the production exe-relative shader cache).
	void SaveTestShaderCacheOverride(VpvHostAccess::ImplState& s);

	// =====================================================================
	// 5. Saved S3 Render-Params Table (Defined Out-of-Line in VpvHostStore.cpp)
	// =====================================================================

	// Thread affinity: Render thread (Save/Restore) and Destructor thread (Erase, Stage 6).
	void SaveS3RenderParams(
		VpvHostAccess::ImplState* host,
		pl_render_params* target,
		const pl_render_params& original);
	void RestoreS3RenderParams(VpvHostAccess::ImplState* host) noexcept;
	void EraseS3RenderParams(VpvHostAccess::ImplState* host) noexcept;

	// =====================================================================
	// 6. Ingress / Queue-Dispatch Shared Helpers (Wave C.3)
	// =====================================================================

	void ArmRenderSourceTransitionReset(VpvHostAccess::ImplState& s);
	void DrainPendingDynamicDriveAttach(VpvHostAccess::RendererState& rs);
	bool IsResolvingQueueTarget() noexcept;
	void SetResolvingQueueTarget(bool active) noexcept;
	struct QueueTargetResolvingScope
	{
		QueueTargetResolvingScope() noexcept { SetResolvingQueueTarget(true); }
		~QueueTargetResolvingScope() noexcept { SetResolvingQueueTarget(false); }
	};
	size_t ResolveSteadyQueueTarget(
		const LibplaceboVideoRenderer* r,
		size_t billTarget,
		size_t desired,
		size_t capacity);
}

namespace VpvLvrHelpers
{
	// The GPU RGB unpack's texture as libplacebo must read it: derived from what the kernel wrote (GpuRgbUnpack::Repr).
	inline void SetKernelRgbRepr(pl_frame& image, VideoFrameEncoding enc, GpuRgbUnpack::RangeOverride range)
	{
		const GpuRgbUnpack::TextureRepr repr = GpuRgbUnpack::Repr(enc, range);
		image.repr.sys = PL_COLOR_SYSTEM_RGB;
		image.repr.levels = repr.full ? PL_COLOR_LEVELS_FULL : PL_COLOR_LEVELS_LIMITED;
		image.repr.bits.sample_depth = 16;
		image.repr.bits.color_depth = repr.colorDepth;
		image.repr.bits.bit_shift = repr.bitShift;
	}

	inline bool UploadRgbCpuFallbackPlanes(VpvHostAccess::ImplState& s, const VideoState& state,
		int width, int height, pl_frame& image)
	{
		const size_t yStride = static_cast<size_t>(width) * 2;
		// PRECISION-OK 119#60: raw byte pointer to 16-bit UNORM plane (pixel_stride=2, component_size[0]=16)
		const uint8_t* const yPtr = s.rgbCpuPixels.data();
		struct pl_plane_data yData{};
		yData.type = PL_FMT_UNORM;
		yData.pixel_stride = 2;
		yData.row_stride = yStride;
		yData.width = width;
		yData.height = height;
		yData.pixels = yPtr;
		yData.component_size[0] = 16;
		yData.component_map[0] = PL_CHANNEL_Y;
		struct pl_plane_data uvData{};
		uvData.type = PL_FMT_UNORM;
		uvData.pixel_stride = 4;
		uvData.row_stride = yStride;
		uvData.width = width / 2;
		uvData.height = (height + 1) / 2;
		uvData.pixels = yPtr + yStride * static_cast<size_t>(height);
		uvData.component_size[0] = 16;
		uvData.component_size[1] = 16;
		uvData.component_map[0] = PL_CHANNEL_CB;
		uvData.component_map[1] = PL_CHANNEL_CR;
		if (!pl_upload_plane(s.d3d11->gpu, &image.planes[0], &s.textures[0], &yData) ||
			!pl_upload_plane(s.d3d11->gpu, &image.planes[1], &s.textures[1], &uvData))
			return false;
		image.num_planes = 2;
		for (int plane = 0; plane < 2; ++plane)
		{
			image.planes[plane].shift_x = 0.0f;
			image.planes[plane].shift_y = 0.0f;
			image.planes[plane].flipped = state.invertedVertical;
		}
		s.dejudderRgbLuma = nullptr;
		s.drawRgbCpuFallback = true;
		return true;
	}

	// IN-A-04. 1: uploaded P010 from Bill's CPU formatter. -1: ARGB / BGRA, Bill's native 8-bit upload takes the frame (return 0
	// to the caller). 0: nothing worked, the caller aborts the frame as before.
	inline int RgbCpuFallbackUpload(VpvHostAccess::ImplState& s, const VideoState& state,
		const VpvHostAccess::ImplState::ConvertedPayload& payload, int width, int height, pl_frame& image)
	{
		if (GpuRgbUnpack::Is8Bit(Vpv::Capture::RawEncodingOf(payload)))
			return -1;
		if (!s.UnpackRgbOnCpu(payload, state))
			return 0;
		return UploadRgbCpuFallbackPlanes(s, state, width, height, image) ? 1 : 0;
	}

	inline void ReleaseAdapter(void* ptr) noexcept
	{
		if (ptr)
			static_cast<IDXGIAdapter1*>(ptr)->Release();
	}

	inline bool RuleIsContentGated(const ConfigFile& config, const std::string& section)
	{
		std::string whenExpr;
		if (!config.TryGetString(section, "when", whenExpr) || whenExpr.empty())
			return false;
		const std::string lower = ConfigFile::NormalizeName(whenExpr);
		return lower.find("content") != std::string::npos;
	}

	inline void PruneFrameMetaBeforeLocked(
		std::unordered_map<uint64_t, VpvQueuedFrameMeta>& frameMeta,
		uint64_t minKeepSequence,
		uint64_t* outUndequeuedDropped = nullptr)
	{
		uint64_t undequeuedDropped = 0;
		for (auto it = frameMeta.begin(); it != frameMeta.end();)
		{
			if (it->first < minKeepSequence)
			{
				if (!it->second.dequeuedOnce)
					++undequeuedDropped;
				it = frameMeta.erase(it);
			}
			else
			{
				++it;
			}
		}
		if (outUndequeuedDropped)
			*outUndequeuedDropped = undequeuedDropped;
	}

	// Out-of-line host helpers defined once in LvrHostSettingsAndPathway.cpp / LvrHostSubsystemBridges.cpp.
	void ApplyVpvSettingsToImpl(VpvHostAccess::ImplState& s, const RendererSettingsExtension& nextVpv);
	void ConsumePendingVpvSettingsLocked(VpvHostAccess::ImplState& s);
	bool PresentDejudderExtrasImpl(VpvHostAccess::ImplState& i, const Vpv::Dejudder::ExtrasFrame& f);
}
