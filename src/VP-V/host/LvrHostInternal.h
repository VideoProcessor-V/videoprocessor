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

#include <chrono>
#include <cstdint>
#include <string>

namespace VpvHostInternal
{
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
}
