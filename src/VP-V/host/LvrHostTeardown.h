// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// =========================================================================
// LvrHostTeardown.h — Centralized 7-Stage Renderer Teardown Engine (SCO-S-3)
// =========================================================================
// Purpose:
//   Declares the compile-time ordered 7-stage host teardown pipeline
//   (kHostTeardownTable[]) and the single authoritative Stage 3 post-worker
//   host GPU release sequence (ReleasePostWorkerHostGpu). Replaces scattered,
//   disconnected teardown logic across CaptureHost.h, OnGpuReleased,
//   BeforeStop, AfterRetire, BeforeRendererDestroying, and ~ImplState().
//
// Ownership & Lifetime:
//   - Stateless orchestration over VpvHostAccess::ImplState and
//     VpvHostAccess::RendererState (never owns GPU handles or heap state).
//   - Callers MUST hold an owning std::shared_ptr<ImplState> across
//     TeardownAll() for GpuReleased so ImplState stays alive until Stage 5
//     completes VpvHostStore::DestroyImpl().
//
// Thread-Affinity Contract:
//   - BeforeStop:         UI / Config / Stop thread (non-blocking WithImplLocked).
//   - GpuReleased:        Render thread (renderMutex held during RetireOutput /
//                         device recreate) OR Destructor thread (strictly AFTER
//                         BeforeRendererDestroying joins m_stopWorker,
//                         m_renderThread, and m_conversionThread).
//   - AfterRetire:        Caller thread after Bill's RetireOutput() returns.
//   - RendererDestroying: Destructor thread (~Vpv::Renderer(), BEFORE base
//                         ~LibplaceboVideoRenderer()).
//   - ImplDestroying:     Thread dropping the final shared_ptr<ImplState>
//                         (strictly OUTSIDE VpvHostStore::StoreMutex()).
//
// TU Membership:
//   - Header is lightweight (VpvLvrSeam.h + SourceUnpackGpu.h only) so it can
//     be included by CaptureHost.h and unit tests without pulling VpvHostState.h.
//   - Implementation (LvrHostTeardown.cpp) compiles strictly into renderer DLLs
//     via src/VP-V/build/VpvRendererCommon.items.props — NEVER into
//     VideoProcessor-Lib.lib (prevents EXE <-> DLL singleton split-brain).
// =========================================================================

#include <VP-V/host/VpvLvrSeam.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>

#include <cstddef>
#include <cstdint>

namespace VpvHostTeardown
{
	// =====================================================================
	// 1. Teardown Reasons & Ordered 7-Stage Pipeline Identifiers
	// =====================================================================

	enum class TeardownReason : uint8_t
	{
		GpuReleased = 0,                    // RetireOutput / GPU device recreate / pre-base dtor release
		BeforeStop = 1,                     // Cooperative stop before worker thread joins
		AfterRetire = 2,                    // Post-RetireOutput orphan ImplState slot cleanup
		RendererDestroying = 3,             // Derived ~Vpv::Renderer() teardown before base dtor
		ImplDestroying = 4,                 // ~ImplState() last-resort safety net
		PathwaySwitchOriginal = 5,          // Phase 1b unified live VP-V -> Original pre-hub teardown (Stages 0, 1, 4)
		PathwaySwitchOriginalPostWorker = 6 // Phase 1b post-SettingsApplied worker-stepdown GPU release (Stage 3)
	};

	constexpr uint32_t ReasonBit(TeardownReason reason) noexcept
	{
		return 1u << static_cast<uint8_t>(reason);
	}

	// Fixed ascending teardown order enforced at compile time in kHostTeardownTable[]:
	//   Stage 0 -> Stage 1 -> Stage 2 -> Stage 3 -> Stage 4 -> Stage 5 -> Stage 6.
	// Key ordering invariants:
	//   - Stage 0 withdraws async demands / joins threads BEFORE touching host hooks or GPU state.
	//   - Stage 1 releases pre-hub hooks, staging, side-data, and timers BEFORE ExtensionHub fan-out.
	//   - Stage 2 fans out ExtensionHub (dependents -> skeleton [joins lane workers] -> input.capture
	//     [capture-only GPU release] -> compute_once) BEFORE Stage 3 frees shared host GPU resources.
	//   - Stage 3 frees post-worker host GPU textures, dispatches, and pools while pl_gpu is still live.
	//   - Stage 4 clears status/fallback registries (used by live Original pathway switch in Phase 1b).
	//   - Stage 5 saves test shader cache override and erases/forgets ImplState / RendererState slots.
	//   - Stage 6 runs inside ~ImplState() as a last-resort safety net for holds and S3 saved params.
	enum class TeardownStage : uint8_t
	{
		StopAsyncDemands = 0,
		PreHubHostResources = 1,
		HubFanOut = 2,
		PostWorkerHostGpu = 3,
		FallbackAndStatus = 4,
		ShaderCacheAndHubForget = 5,
		DestructorSafetyNet = 6
	};

	constexpr size_t kHostTeardownStageCount = 7u;

	constexpr uint32_t HostTeardownStageReasonMask(TeardownStage stage) noexcept
	{
		return stage == TeardownStage::StopAsyncDemands
			? (ReasonBit(TeardownReason::GpuReleased) |
			   ReasonBit(TeardownReason::BeforeStop) |
			   ReasonBit(TeardownReason::RendererDestroying) |
			   ReasonBit(TeardownReason::PathwaySwitchOriginal))
			: stage == TeardownStage::PreHubHostResources
			? (ReasonBit(TeardownReason::GpuReleased) |
			   ReasonBit(TeardownReason::PathwaySwitchOriginal))
			: stage == TeardownStage::HubFanOut
			? ReasonBit(TeardownReason::GpuReleased)
			: stage == TeardownStage::PostWorkerHostGpu
			? (ReasonBit(TeardownReason::GpuReleased) |
			   ReasonBit(TeardownReason::PathwaySwitchOriginalPostWorker))
			: stage == TeardownStage::FallbackAndStatus
			? ReasonBit(TeardownReason::PathwaySwitchOriginal)
			: stage == TeardownStage::ShaderCacheAndHubForget
			? (ReasonBit(TeardownReason::GpuReleased) |
			   ReasonBit(TeardownReason::AfterRetire) |
			   ReasonBit(TeardownReason::RendererDestroying))
			: stage == TeardownStage::DestructorSafetyNet
			? ReasonBit(TeardownReason::ImplDestroying)
			: 0u;
	}

	// =====================================================================
	// 2. Teardown Execution Context & Table Entry Descriptor
	// =====================================================================

	struct TeardownContext
	{
		TeardownReason reason = TeardownReason::GpuReleased;
		void* billImpl = nullptr;                                // Bill's LibplaceboVideoRenderer::Impl* key
		VpvHostAccess::ImplState* impl = nullptr;                // Caller-pinned ImplState* (may be null)
		LibplaceboVideoRenderer* renderer = nullptr;             // Outer Bill renderer (when known)
		VpvHostAccess::RendererState* rendererState = nullptr;   // Resolved RendererState* (populated internally)
		bool keepSettingsProblem = false;                        // Stage 4: preserve "pipeline settings" on fail-closed corrupt vpv.cfg
	};

	struct TeardownStageEntry
	{
		TeardownStage stage;
		const char* name;
		uint32_t reasonMask;
		void (*run)(TeardownContext& ctx);
	};

	// Read-only accessors for the compile-time ordered kHostTeardownTable[] (LvrHostTeardown.cpp).
	const TeardownStageEntry* HostTeardownTable() noexcept;
	size_t HostTeardownStageCount() noexcept;

	// Execute every stage in kHostTeardownTable[] matching ctx.reason in strict [0..6] order.
	void TeardownAll(TeardownContext& ctx);

	// =====================================================================
	// 3. Stage 3 Authoritative Post-Worker Host GPU Release Sequence
	// =====================================================================

	// Single authoritative post-worker GPU release sequence moved out of CaptureHost.h:86-102.
	// Preserves exact RetireOutput order (LibplaceboVideoRenderer.cpp 6391-6397 at 57f9a545a,
	// including rebaseDispatch) with zero behavioral change in Phase 1a.
	//
	// Thread affinity: Render thread (renderMutex held) or Destructor thread (post-join).
	// Precondition:    Stage 2 (ExtensionHub GpuReleased fan-out) has already stopped and joined
	//                  skeleton / vector_engine / input.capture workers while d3d11->gpu is live.
	template<class Impl>
	inline void ReleasePostWorkerHostGpu(Impl& impl)
	{
		if (!impl.d3d11 || !impl.d3d11->gpu)
			return;
		const auto gpu = impl.d3d11->gpu;
		SourceUnpack::ReleaseRangeTableCache(gpu);   // IN-A-05: per-gpu DV range table goes with its pl_gpu
		impl.ReleaseDejudder();
		impl.motionEngineBudgetAdapter.Release();
		impl.adaptiveDownscale.Release();
		impl.sourceRebase.Release(gpu);
		impl.vpv.sourceAnalysis.sourceMonitor.Release(gpu);
		impl.tdHost.ReleaseGpu(gpu);
		impl.debander.Release(gpu);
		impl.detailPulse.Release(gpu);
		impl.textureRestore.Release(gpu);
		impl.entrance.ReleaseDevice(gpu);
		impl.crossfadeMixer.Release(gpu);
		impl.entranceSpans.Release();
		if (impl.rebaseDispatch)
			pl_dispatch_destroy(&impl.rebaseDispatch);
		impl.extendedRangeHooks.Release();
		impl.calibrationHost.ReleaseGpu(gpu);
		impl.outputFinish.ReleaseGpu(gpu);
		if (impl.lastPreCompPictureTex)
			pl_tex_destroy(gpu, &impl.lastPreCompPictureTex);
		impl.lastPreCompPictureGpu = nullptr;
		impl.lastPreCompPictureValid = false;
		impl.lastPreCompTargetCrop = {};
		impl.lastPreCompTargetRepr = {};
		impl.lastPreCompTargetValid = false;
	}
}
