// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// LvrHostTeardown.cpp — Centralized 7-Stage Teardown Engine (SCO-S-3)
// =========================================================================
// Purpose:
//   Implements the compile-time ordered 7-stage teardown pipeline
//   (kHostTeardownTable[]) and all host teardown entry points:
//     - VpvHostAccess::OnGpuReleased
//     - VpvHostAccess::BeforeStop
//     - VpvHostAccess::AfterRetire
//     - VpvHostAccess::BeforeRendererDestroying
//     - VpvHostAccess::ImplState::~ImplState
//     - VpvHostAccess::RendererState::~RendererState
//
// Ownership & Lifetime:
//   - Executes in strict ascending stage order [Stage 0 .. Stage 6]:
//       Stage 0 — Stop / Withdraw Async Demands & Frame Guards (thread joins,
//                 warm-up cancellation, tdHost, fastObjectsHost)
//       Stage 1 — Pre-Hub Host-Owned Hooks, Staging, Side-Data & Timers
//       Stage 2 — ExtensionHub Fan-Out (dependents -> skeleton [joins lane
//                 workers] -> input.capture [CaptureReleaseGpu() ONLY] ->
//                 compute_once -> ForgetHost)
//       Stage 3 — Post-Worker Host-Owned GPU Textures, Dispatches & Pools
//                 (16 releases moved out of CaptureHost.h:86-102; runs while
//                 d3d11->gpu is live and strictly AFTER Stage 2 worker joins)
//       Stage 4 — Fallback & Status Registry Cleanup (unified live
//                 VP-V -> Original pathway switch)
//       Stage 5 — Test Shader Cache Override Save, Hold Flush & Store Cleanup
//                 (DestroyImpl / DestroyRenderer outside StoreMutex)
//       Stage 6 — ~ImplState() Destructor Safety Net
//
// Phase 1a Contract (Pure Parity):
//   - Preserves exact pre-refactor behavior across every teardown path so
//     Phase 1b's Red -> Green teardown-leak proof (11+ live VP-V -> Original
//     leaks + ClearSceneSeamDemand / HdrInference on GpuReleased) remains
//     cleanly isolated.
//
// Thread-Affinity Contract:
//   - BeforeStop:         UI / Config / Stop thread (non-blocking WithImplLocked).
//   - GpuReleased:        Render thread (renderMutex held) or Destructor thread
//                         (strictly after Stage 0 joins all worker threads).
//   - AfterRetire:        Caller thread after RetireOutput completes.
//   - RendererDestroying: Destructor thread (~Vpv::Renderer(), BEFORE base
//                         ~LibplaceboVideoRenderer::RetireOutput()).
//   - ImplDestroying:     Thread dropping final shared_ptr<ImplState> outside
//                         VpvHostStore::StoreMutex().
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib.
// =========================================================================

#include <pch.h>

#include <VP-V/core/VramUsers.h>
#include <VP-V/host/LvrHostInternal.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwctype>
#include <exception>
#include <mutex>
#include <unordered_map>

namespace Vpv { namespace SoakV3 {

namespace
{
	std::mutex& SoakCaptureSessionMutex() noexcept
	{
		static std::mutex m;
		return m;
	}

	std::unordered_map<std::wstring, uint32_t>& SoakCaptureSessionCounts()
	{
		static std::unordered_map<std::wstring, uint32_t> counts;
		return counts;
	}

	std::wstring CanonicalizeSoakCaptureKey(const std::wstring& path)
	{
		if (path.empty()) return {};
		std::wstring key = path;
		const DWORD needed = GetFullPathNameW(path.c_str(), 0u, nullptr, nullptr);
		if (needed > 1u && needed <= 32768u)
		{
			std::wstring full(static_cast<size_t>(needed), L'\0');
			const DWORD got = GetFullPathNameW(path.c_str(), needed, &full[0], nullptr);
			if (got > 0u && got < needed)
			{
				full.resize(static_cast<size_t>(got));
				key = std::move(full);
			}
		}
		std::transform(key.begin(), key.end(), key.begin(),
			[](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
		return key;
	}
}

uint32_t AllocateNextSoakCaptureSession(const std::wstring& baseOutputPath)
{
	const std::wstring key = CanonicalizeSoakCaptureKey(baseOutputPath);
	std::lock_guard<std::mutex> lock(SoakCaptureSessionMutex());
	uint32_t& next = SoakCaptureSessionCounts()[key];
	return next++;
}

void ResetSoakCaptureSessionRegistryForTest(const std::wstring& baseOutputPath)
{
	std::lock_guard<std::mutex> lock(SoakCaptureSessionMutex());
	if (baseOutputPath.empty())
	{
		SoakCaptureSessionCounts().clear();
		return;
	}
	SoakCaptureSessionCounts().erase(CanonicalizeSoakCaptureKey(baseOutputPath));
}

} } // namespace Vpv::SoakV3

namespace
{
	void LogTeardownException(const char* phase, const char* what) noexcept
	{
		try
		{
			DebugLog::Log("VpvHostAccess::%s caught exception: %s",
				phase ? phase : "?",
				what ? what : "unknown");
		}
		catch (...) {}
	}

	void EmitSoakPresentSummary(
		VpvHostAccess::ImplState& s,
		bool allowZero,
		bool allowLiveRendererLookup) noexcept
	{
		// Emit the exact delta of newly presented frames and cadence repeats (plus player
		// cumulative drop total, stop-time queue depth, and scene-correction repeats) since
		// the last summary so GPU device recreates on the same ImplState never double-count
		// or lose frames, while still emitting a single zero-frame summary if torn down
		// before first present.
		const uint64_t total = s.presentedFrameCount.load(std::memory_order_acquire);
		const uint64_t alreadyLogged = s.presentedFramesLogged.exchange(total, std::memory_order_acq_rel);
		const uint64_t delta = (total >= alreadyLogged) ? (total - alreadyLogged) : total;
		const uint64_t totalRepeats = s.presentedRepeatCount.load(std::memory_order_acquire);
		const uint64_t repeatsLogged = s.presentedRepeatsLogged.exchange(totalRepeats, std::memory_order_acq_rel);
		const uint64_t repeatDelta = (totalRepeats >= repeatsLogged) ? (totalRepeats - repeatsLogged) : totalRepeats;
		const bool hadAnyLogged = s.presentedSummaryLoggedAny.load(std::memory_order_acquire);
		if (delta == 0u && (!allowZero || hadAnyLogged))
			return;
		s.presentedSummaryLoggedAny.store(true, std::memory_order_release);

		// Copy mutex-guarded snapshot coherently (M5/M6): OnQueueFlush only clears queueDepth
		// and snapshot validity while preserving cumulative droppedTotal/sceneRepeats.
		VpvHostAccess::ImplState::SoakStopSnapshot snap{};
		{
			std::lock_guard<std::mutex> snapGuard(s.soakStopSnapshotMutex);
			snap = s.soakStopSnapshot;
		}
		bool snapshotValid = snap.captured;
		uint64_t droppedTotal = snap.droppedTotal;
		uint64_t queueDepth = snap.queueDepth;
		uint64_t sceneRepeats = snap.sceneRepeats;
		if (!snapshotValid && allowLiveRendererLookup && s.ownerRenderer)
		{
			if (VpvHostAccess::RendererState* const rs = VpvHostStore::FindRenderer(s.ownerRenderer))
			{
				// Safe post-join / non-queue-locked path (RetireOutput runs without m_queueMutex):
				// refresh all three counters coherently while preserving monotonic floor.
				uint64_t liveDrop = 0u;
				uint64_t liveQueue = 0u;
				uint64_t liveSceneRep = 0u;
				const bool ok = VpvHostAccess::RendererState::CaptureSoakStopSnapshot(
					rs->bill, liveDrop, liveQueue, liveSceneRep);
				if (ok)
				{
					droppedTotal = (std::max)(droppedTotal, liveDrop);
					sceneRepeats = (std::max)(sceneRepeats, liveSceneRep);
					queueDepth = liveQueue;
					snapshotValid = true;
				}
			}
		}
		try
		{
			const uint64_t gen = (s.diagRendererGeneration > 0u)
				? static_cast<uint64_t>(s.diagRendererGeneration)
				: s.lastPresentedGeneration.load(std::memory_order_acquire);
			const bool isOriginal = (total > 0u)
				? s.lastPresentedPathwayOriginal.load(std::memory_order_acquire)
				: (s.unattachedOriginalLock.load(std::memory_order_acquire) ||
				   s.pipelineSlots.OriginalPathway());
			DebugLog::Log(
				"SoakV3PresentSummary: presented_frames=%llu pathway=%s generation=%llu "
				"dropped_total=%llu queue_depth=%llu repeated_frames=%llu scene_repeats=%llu "
				"snapshot_valid=%d post_join=%d",
				static_cast<unsigned long long>(delta),
				isOriginal ? "original" : "vpv",
				static_cast<unsigned long long>(gen),
				static_cast<unsigned long long>(droppedTotal),
				static_cast<unsigned long long>(queueDepth),
				static_cast<unsigned long long>(repeatDelta),
				static_cast<unsigned long long>(sceneRepeats),
				snapshotValid ? 1 : 0,
				snap.postJoin ? 1 : 0);
		}
		catch (...) {}
	}
}

void VpvDrainEarlyUploadWorker(const VpvHostAccess::ImplState* target) noexcept;
void VpvClearAnalysisCaches(const VpvHostAccess::ImplState* host) noexcept;
void VpvResetLastAcceptedVpvConfig(const void* rendererKey) noexcept;
#include <VP-V/modules/control/diagnostics/ActivityToastGpu.h>
#include <VP-V/modules/motion/consumers/TimelinePlanner.h>
#include <VP-V/modules/motion/estimation/DitherVectorSource.h>

// =========================================================================
// 1. RendererState Friend-Access Teardown Helpers & Destructor
// =========================================================================

void* VpvHostAccess::RendererState::BillImplPtr(const LibplaceboVideoRenderer& billRenderer) noexcept
{
	return static_cast<void*>(billRenderer.m_impl.get());
}

void VpvHostAccess::RendererState::ReadSoakAtomicCounters(
	const LibplaceboVideoRenderer& billRenderer,
	uint64_t& droppedTotal,
	uint64_t& sceneRepeats) noexcept
{
	droppedTotal = billRenderer.m_droppedFrames.load(std::memory_order_acquire);
	sceneRepeats = billRenderer.m_sceneCorrectionRepeatCount.load(std::memory_order_acquire);
}

bool VpvHostAccess::RendererState::CaptureSoakStopSnapshot(
	LibplaceboVideoRenderer& billRenderer,
	uint64_t& droppedTotal,
	uint64_t& queueDepth,
	uint64_t& sceneRepeats) noexcept
{
	try
	{
		// Read all three counters coherently inside m_queueMutex to avoid torn drop/queue snapshots.
		std::lock_guard<std::mutex> guard(billRenderer.m_queueMutex);
		ReadSoakAtomicCounters(billRenderer, droppedTotal, sceneRepeats);
		queueDepth = static_cast<uint64_t>(billRenderer.m_frameQueue.size());
		return true;
	}
	catch (const std::exception& ex)
	{
		LogTeardownException("CaptureSoakStopSnapshot", ex.what());
		ReadSoakAtomicCounters(billRenderer, droppedTotal, sceneRepeats);
		queueDepth = 0u;
		return false;
	}
	catch (...)
	{
		LogTeardownException("CaptureSoakStopSnapshot", "unknown exception");
		ReadSoakAtomicCounters(billRenderer, droppedTotal, sceneRepeats);
		queueDepth = 0u;
		return false;
	}
}

void VpvHostAccess::RendererState::JoinWorkerThreadsForDestroy(LibplaceboVideoRenderer& billRenderer)
{
	if (billRenderer.m_stopWorker.joinable())
		billRenderer.m_stopWorker.join();
	{
		std::lock_guard<std::mutex> guard(billRenderer.m_queueMutex);
		billRenderer.m_stopRequested = true;
	}
	billRenderer.m_queueChanged.notify_all();
	if (billRenderer.m_renderThread.joinable())
		billRenderer.m_renderThread.join();
	if (billRenderer.m_conversionThread.joinable())
		billRenderer.m_conversionThread.join();
}

// Thread affinity: Destructor thread (invoked outside VpvHostStore::StoreMutex).
VpvHostAccess::ImplState::~ImplState()
{
	VpvHostTeardown::TeardownContext ctx;
	ctx.reason = VpvHostTeardown::TeardownReason::ImplDestroying;
	ctx.impl = this;
	VpvHostTeardown::TeardownAll(ctx);
}

// Thread affinity: Destructor thread (invoked outside VpvHostStore::StoreMutex).
void VpvHostAccess::RendererState::ReleasePreviewAheadFrames() noexcept
{
	for (auto& qf : m_motionAheadFrames)
		qf.frame.SourceBufferRelease();
	m_motionAheadFrames.clear();
	for (auto& qf : m_sourceAheadFrames)
		qf.frame.SourceBufferRelease();
	m_sourceAheadFrames.clear();
	m_pendingBypassedAnalysis.Release();
}

VpvHostAccess::RendererState::~RendererState()
{
	ReleasePreviewAheadFrames();
	VpvHostStore::UnregisterUnattachedBuildConfig(m_unattachedBuildConfig);
	m_unattachedBuildConfig = nullptr;
}

// =========================================================================
// 2. Centralized 7-Stage Teardown Handlers (kHostTeardownTable[])
// =========================================================================

namespace VpvHostTeardown
{
	namespace
	{
		using ImplState = VpvHostAccess::ImplState;
		using RendererState = VpvHostAccess::RendererState;

		// ---- Stage 0: Stop / Withdraw Async Demands & Frame Guards ------
		// Thread affinity:
		//   - BeforeStop:         Stop / UI thread (WithImplLocked non-blocking).
		//   - RendererDestroying: Destructor thread (joins stop/render/conversion workers).
		//   - GpuReleased:        Render thread (or Destructor thread post-join).
		void Stage0_StopAsyncDemands(TeardownContext& ctx)
		{
			if (ctx.reason == TeardownReason::BeforeStop)
			{
				const std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(ctx.billImpl);
				if (ctx.renderer)
				{
					if (RendererState* rs = VpvHostStore::FindRenderer(ctx.renderer))
					{
						rs->m_fileSlotGate.Cancel();
						rs->m_testInjectCadenceRepeats.store(0u, std::memory_order_release);
						rs->m_pendingDynamicDriveAttach.store(false, std::memory_order_release);
						{
							std::lock_guard<std::mutex> queueGuard(rs->m_queueMutex);
							rs->m_queueFlight.ResetLocked(
								RendererState::QueueFlightState::ResetMode::StopTeardown);
						}
						rs->EndCalibrationPatternsForTeardown(s.get());
					}
				}
				if (s)
				{
					if (ctx.renderer)
					{
						// Capture pre-join snapshot (never overwrites an already-captured post-join snapshot).
						uint64_t droppedTotal = 0u;
						uint64_t queueDepth = 0u;
						uint64_t sceneRepeats = 0u;
						const bool ok = RendererState::CaptureSoakStopSnapshot(
							*ctx.renderer, droppedTotal, queueDepth, sceneRepeats);
						std::lock_guard<std::mutex> snapGuard(s->soakStopSnapshotMutex);
						if (!s->soakStopSnapshot.postJoin)
						{
							s->soakStopSnapshot.captured = ok;
							s->soakStopSnapshot.postJoin = false;
							s->soakStopSnapshot.droppedTotal = (std::max)(s->soakStopSnapshot.droppedTotal, droppedTotal);
							s->soakStopSnapshot.queueDepth = queueDepth;
							s->soakStopSnapshot.sceneRepeats = (std::max)(s->soakStopSnapshot.sceneRepeats, sceneRepeats);
						}
					}
					s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
					s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
					s->rebaseWarmup.Cancel();
					s->motionWarmup.Cancel();
					s->contrastRecoveryWarmup.Cancel();
					HdrInference::SyncSceneDemand(s.get(), false);
				}
				return;
			}

			if (ctx.reason == TeardownReason::RendererDestroying)
			{
				if (!ctx.renderer)
					return;
				// Cooperative cancellation first, then join all Bill worker threads so zero
				// concurrent render or conversion access can race with Stages 1-5 below.
				VpvHostAccess::BeforeStop(*ctx.renderer);
				RendererState::JoinWorkerThreadsForDestroy(*ctx.renderer);

				RendererState* const rs = VpvHostStore::FindRenderer(ctx.renderer);
				ctx.rendererState = rs;
				if (rs)
				{
					rs->EndCalibrationPatternsForTeardown(nullptr);
					VpvHostStore::UnregisterUnattachedBuildConfig(rs->m_unattachedBuildConfig);
					rs->m_unattachedBuildConfig = nullptr;
					rs->m_pendingDynamicDriveAttach.store(false, std::memory_order_release);
					rs->m_dynamicDrive.ParkForHoldover(rs->DynamicDriveContext());
					if (rs->m_boundImpl && rs->m_boundImpl == RendererState::BillImplPtr(*ctx.renderer))
					{
						// Derived ~Vpv::Renderer runs BEFORE base ~LibplaceboVideoRenderer::RetireOutput():
						// clear Bill's scene-seam demand before firing GpuReleased in Stage 5 while
						// m_impl and d3d11->gpu are still live. Also refresh the authoritative soak
						// stop snapshot strictly post-join (after worker threads have stopped).
						if (ImplState* bound = VpvHostStore::FindImpl(static_cast<void*>(rs->m_boundImpl)))
						{
							uint64_t droppedTotal = 0u;
							uint64_t queueDepth = 0u;
							uint64_t sceneRepeats = 0u;
							const bool ok = RendererState::CaptureSoakStopSnapshot(
								*ctx.renderer, droppedTotal, queueDepth, sceneRepeats);
							{
								std::lock_guard<std::mutex> snapGuard(bound->soakStopSnapshotMutex);
								bound->soakStopSnapshot.captured = ok;
								bound->soakStopSnapshot.postJoin = true;
								bound->soakStopSnapshot.droppedTotal = (std::max)(bound->soakStopSnapshot.droppedTotal, droppedTotal);
								bound->soakStopSnapshot.queueDepth = queueDepth;
								bound->soakStopSnapshot.sceneRepeats = (std::max)(bound->soakStopSnapshot.sceneRepeats, sceneRepeats);
							}
							VpvHostInternal::ClearSceneSeamDemand(bound->vpv.sourceAnalysis, bound);
						}
					}
				}
				return;
			}

			if (ctx.reason == TeardownReason::GpuReleased)
			{
				ImplState* const s = ctx.impl;
				if (!s)
					return;
				s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
				s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
				if (s->ownerRenderer)
					if (RendererState* const rs = VpvHostStore::FindRenderer(s->ownerRenderer))
						rs->EndCalibrationPatternsForTeardown(s);
				// Withdraw async demands, scene-seam / HDR-inference demands & tracker state strictly
				// before Stage 2 ExtensionHub teardown and device release (SCO-S-3 / Phase 1b).
				VpvHostInternal::ClearSceneSeamDemand(s->vpv.sourceAnalysis, s);
				HdrInference::SyncSceneDemand(s, false);
				s->rebaseWarmup.Cancel();
				s->motionWarmup.Cancel();
				s->contrastRecoveryWarmup.Cancel();
				s->shaderCompile.Disarm();
				s->tdHost.Release(s->d3d11 ? s->d3d11->gpu : nullptr);   // Stage 4: withdraws demand, spare work, VramUsers & live GPU state
				s->fastObjectsHost.Release([s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });
				return;
			}

			if (ctx.reason == TeardownReason::PathwaySwitchOriginal)
			{
				ImplState* const s = ctx.impl;
				if (!s)
					return;
				// M3/F6/F71: last accepted vpv.cfg is process-wide keyed by file path and must
				// survive pathway switches / renderer rebuilds during play.
				s->hasDequeuedTimingTimestamp.store(false, std::memory_order_release);
				s->vpvExitLatencyMs.store(-1.0, std::memory_order_release);
				if (s->ownerRenderer)
					if (RendererState* const rs = VpvHostStore::FindRenderer(s->ownerRenderer))
						rs->EndCalibrationPatternsForTeardown(s);
				VpMotion::ReleaseVpTimeline(s->dejudderPolicy, [s](const char* what) { VpvImpl::LogVpTimeline(*s, what); });
				s->tdHost.Release(s->d3d11 ? s->d3d11->gpu : nullptr);
				s->fastObjectsHost.Release([s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });
				s->passTimerHook.AttachCompileCounter(nullptr, nullptr);
				s->shaderCompile.Disarm();
				VpvHostInternal::ClearSceneSeamDemand(s->vpv.sourceAnalysis, s);
				HdrInference::SyncSceneDemand(s, false);
				s->vectorEngine.motionAheadP1BypassShown = false;
				s->vectorEngine.motionAheadP1WaitSeq = 0;
				s->vectorEngine.motionAheadP1WaitPasses = 0;
				s->vectorEngine.motionAheadLastBypassedSeq = 0;
				s->vectorEngine.motionAheadP1DeferStreak.store(0, std::memory_order_relaxed);
				s->vpPhasePlanesValid = false;
				s->startupHoldBlack = false;
				s->startupCropHold.SetEnabled(false);
				const VpRebaseWarmup::Controller::Outcome warm = s->rebaseWarmup.EnterOriginalPathway();
				if (warm.fallbackChanged) s->SyncFallback(warm.fallback);
				const VpMotionWarmup::Controller::Outcome motionWarm = s->motionWarmup.EnterOriginalPathway();   // fix soak-shader
				if (motionWarm.fallbackChanged) s->SyncFallback(motionWarm.fallback);
				const VpContrastRecoveryWarmup::Controller::Outcome crWarm = s->contrastRecoveryWarmup.EnterOriginalPathway();
				s->contrastRecoveryWarmupHeld = false;
				if (crWarm.fallbackChanged) s->SyncFallback(crWarm.fallback);
				Vpv::Diagnostics::ActivityToastGpu::ReleaseForOriginalPathway(s);
			}
		}

		// ---- Stage 1: Pre-Hub Host-Owned Hooks, Staging & Side-Data -----
		// Thread affinity: Render thread (renderMutex held) or Destructor thread (post-join).
		void Stage1_PreHubHostResources(TeardownContext& ctx)
		{
			ImplState* const s = ctx.impl;
			if (!s)
				return;
			if (ctx.reason == TeardownReason::GpuReleased)
			{
				s->soakOutputCapture.Release();
				EmitSoakPresentSummary(*s, true, true);
			}
			VpvClearAnalysisCaches(s);
			s->vpUploadedRepr = VpvUploadedRepr{};
			s->customHooks.Clear();
			s->appliedTemporalDither.clear();
			s->appliedCustomShaderParams.reset();
			s->dynamicDrive.Release();
			s->outputColour.ReleaseGpu();
			s->sdrToneShape.Clear();
			s->sdrToneShapeConfigured = false;
			s->dvStage.ReleaseHooks();
			s->dvStage.ResetParameterSwitches();
			s->dvStage.ResetHdr10PlusState();
			s->drawHasHdr10Plus = false;
			s->drawHdr10Plus = Hdr10PlusMetadata{};
			s->extendedRange.Release();
			Vpv::RendererHost::RestoreBillNlsShaderSource(s, s->nlsShaderSource);
			Vpv::RendererHost::ReleaseVpNlsHook(s->vpNlsHook, s->vpNlsHookKey, s->vpNlsMissingReason);
			Vpv::RendererHost::ForgetVpNlsHost(s);
			s->ReleaseFallback("vp_nls_shader");
			s->ResetLowLatencyState(true);
			s->grainSeparationHost.Release(s, [s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });
			s->ReleaseOutputDepthState();
			s->linkDepthBackend.Shutdown();
			s->contrastRecoveryWarmupHeld = false;
			s->lastSdrToneShapeTex = nullptr;
			++s->sdrToneShapeTexGen;
			if (s->ownerRenderer)
			{
				if (RendererState* rs = VpvHostStore::FindRenderer(s->ownerRenderer))
				{
					rs->ClearPendingHdr10Plus();
					rs->ReleasePreviewAheadFrames();
				}
			}
			const pl_gpu activeGpu = (s->d3d11 && s->d3d11->gpu) ? s->d3d11->gpu : nullptr;
			if (s->outputMerger)
			{
				s->outputMerger->Release(activeGpu);
				s->outputMerger.reset();
			}
			if (!activeGpu)
				s->outputFinish.ReleaseGpu(nullptr);
			s->dejudderExtras.dejudderOutput.Release();
			s->dejudderExtras.dejudderOutputSwapchain = nullptr;
			s->dejudderExtras.dejudderOutputFailedSwapchain = nullptr;
			s->dejudderExtras.dejudderExtraIds.clear();
			s->dejudderExtras.dejudderMainRefresh.clear();
			s->dejudderExtras.dejudderIdsSwapchain = nullptr;
			s->dejudderPredictedVsync = 0.0;
			if (s->dejudderReasonChangesNotLogged > 0)
			{
				DebugLog::Log(
					"De-judder: %s at teardown (%llu changes not logged)",
					DejudderPolicy::Name(s->dejudderReason),
					s->dejudderReasonChangesNotLogged);
				s->dejudderReasonChangesNotLogged = 0;
			}
			s->renderAheadExtraTimer.ReleaseResources();
			s->renderAheadEstimateTimer.ReleaseResources();
			s->renderAheadTimersReady = false;
		}

		// ---- Stage 2: ExtensionHub Fan-Out ------------------------------
		// Ordering invariant enforced inside ExtensionHub::OnLifecycle(GpuReleased):
		//   1. Dependent modules (drop pinned OwnerGpuDevice textures)
		//   2. "skeleton" (detaches OwnerGpuDevice & joins lane workers)
		//   3. "input.capture" (CaptureImplHost::ReleaseGpu -> CaptureReleaseGpu ONLY,
		//      since ImplState binds MakeCaptureOnlyHost)
		//   4. "compute_once" (logs teardown report & resets if last host)
		//   5. ExtensionHub::ForgetHost(s) (drops pathway/cache entries)
		// Thread affinity: Render thread (renderMutex held) or Destructor thread (post-join).
		void Stage2_HubFanOut(TeardownContext& ctx)
		{
			ImplState* const s = ctx.impl;
			if (!s)
				return;
			RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::GpuReleased, s);
			s->gpuCreatedNotified = false;
		}

		// ---- Stage 3: Post-Worker Host-Owned GPU Textures & Dispatches --
		// Moved out of CaptureHost.h:86-102 so CaptureImplHost owns ONLY capture
		// GPU resources while the host teardown engine owns the 16 non-capture GPU
		// subsystems in exact RetireOutput order (LVR 6391-6397 at 57f9a545a).
		// Runs strictly AFTER Stage 2 has joined all skeleton/motion/capture workers
		// and strictly BEFORE Bill destroys d3d11->gpu.
		// Thread affinity: Render thread (renderMutex held) or Destructor thread (post-join).
		void Stage3_PostWorkerHostGpu(TeardownContext& ctx)
		{
			ImplState* const s = ctx.impl;
			if (!s)
				return;
			if (ctx.reason == TeardownReason::PathwaySwitchOriginalPostWorker)
			{
				// LOW-3 + Phase 1b teardown order: runs strictly AFTER NotifyLifecycle(SettingsApplied, original=1)
				// has stepped down SkeletonModule and MotionAheadProducer workers while d3d11->gpu is still live.
				s->CaptureReleaseGpu();
				VpMotion::VectorEngine::ReleaseProducerFor(s);
			}
			ReleasePostWorkerHostGpu(*s);
		}

		// ---- Stage 4: Fallback & Status Registry Cleanup ----------------
		// Phase 1b unified live VP-V -> Original status and fallback cleanup
		// (preserving "pipeline settings" only on fail-closed corrupt vpv.cfg).
		void Stage4_FallbackAndStatus(TeardownContext& ctx)
		{
			ImplState* const s = ctx.impl;
			if (!s)
				return;
			s->motionAheadFailures = FallbackCatalog::MotionAheadWorker();
			{
				std::lock_guard<std::mutex> guard(s->dejudderPairFailuresMutex);
				s->dejudderPairFailures = FallbackCatalog::DejudderPairUnpackFailures();
			}
			{
				std::lock_guard<std::mutex> guard(s->dejudderStatusMutex);
				s->dejudderStatus.clear();
			}
			{
				auto& ledIntent = s->vpv.led.intent;
				std::lock_guard<std::mutex> guard(ledIntent.intentMutex);
				ledIntent.intentBlackPublished = BlackIntentMode::Off;
				ledIntent.blackIntentStatus = {};
				ledIntent.intentDisplayPublished = false;
				ledIntent.displayIntentStatus = {};
			}
			{
				std::lock_guard<std::mutex> guard(s->shaderStatusMutex);
				s->activeCustomShaders.clear();
			}
			for (const char* id : { "timeline", "calibration LUT", "calibration LUT BTB/WTW", "delay budget",
				"look-ahead", "motion look-ahead", "motion look-ahead worker", "occlusion mask",
				"calibration LUT stage", "calibration LUT slope", "output.encoding_repair",
				"temporal entrance", "libplacebo errors", "picture precision",
				"product.debander", "product.debander.extra", "product.debander.crop",
				"product.detail_pulse", "product.detail_pulse.crop", "product.texture_restore",
				"queue analysis floor", "re-base factor", "de-judder pair unpack",
				"motion.u7_scene", "motion.pair_global_unavailable", "motion ahead P1",
				"shader warm-up teardown", "rate assumed", "invalid setting value",
				"retired setting value", "bill settings replaced", "Dynamic Drive profile",
				"vp_nls_shader", "low_latency_mode", "low_latency_slip",
				"grain_separation_stepdown", "grain_separation_queue_clamp", "grain_sep_repeat_gate",
				"output_depth_mismatch", "output_depth_query",
				"HDR10+ metadata", "HDR10+ DTM fallback", "HDR10+ tone LUT",
				"product.temporal_detail", "scratch_arena" })
				s->ReleaseFallback(id);
			// Clear any remaining latched VP-V fallbacks on live VP-V -> Original (keeping "pipeline settings"
			// only if a broken/rejected vpv.cfg forced fail-closed onto Original).
			const bool keepSettingsProblem = ctx.keepSettingsProblem;
			for (const FallbackStatus::Entry& entry : s->fallbacks.Entries())
			{
				if (keepSettingsProblem && entry.id == "pipeline settings")
					continue;
				s->ReleaseFallback(entry.id.c_str());
			}
			s->retiredChoiceSynced = ~uint64_t(0);
			s->invalidChoiceSynced = ~uint64_t(0);
			s->rateAssumedSynced = ~uint64_t(0);
			s->outputEncodingRepairLogged = false;
			s->dejudderMaskNlsLogged = false;
			s->dejudderMaskNoSigmaLogged = false;
			s->dejudderMaskState.clear();
		}

		// ---- Stage 5: Test Shader Cache Override & Host Store Cleanup ---
		// Thread affinity:
		//   - GpuReleased:        Render thread or Destructor thread (post-join).
		//   - AfterRetire:        Caller thread after RetireOutput.
		//   - RendererDestroying: Destructor thread (~Vpv::Renderer(), BEFORE base dtor).
		void Stage5_ShaderCacheAndHubForget(TeardownContext& ctx)
		{
			if (ctx.reason == TeardownReason::GpuReleased)
			{
				ImplState* const s = ctx.impl;
				if (!s)
					return;
				VpvHostInternal::SaveTestShaderCacheOverride(*s);
				s->FlushDejudderHolds();
				VpSkeleton::VramUsers::Instance().WithdrawAll(s);
				VpWarmupReaper::UnbindHostOwner(s, s->warmupReaperOwnerId);
				VpvHostStore::DestroyImpl(ctx.billImpl);
				return;
			}

			if (ctx.reason == TeardownReason::AfterRetire)
			{
				if (!ctx.renderer)
					return;
				RendererState* const rs = VpvHostStore::FindRenderer(ctx.renderer);
				if (rs)
					rs->EndCalibrationPatternsForTeardown(nullptr);
				if (rs && !RendererState::BillImplPtr(*ctx.renderer) && rs->m_boundImpl)
				{
					if (const auto bound = VpvHostStore::FindImplShared(rs->m_boundImpl))
					{
						VpSkeleton::VramUsers::Instance().WithdrawAll(bound.get());
						VpWarmupReaper::UnbindHostOwner(bound.get(), bound->warmupReaperOwnerId);
					}
					VpvHostStore::DestroyImpl(rs->m_boundImpl);
					rs->m_boundImpl = nullptr;
				}
				if (rs)
					rs->ResetHookFaults();
				return;
			}

			if (ctx.reason == TeardownReason::RendererDestroying)
			{
				if (!ctx.renderer)
					return;
				RendererState* const rs = ctx.rendererState;
				void* const liveImpl = RendererState::BillImplPtr(*ctx.renderer);
				if (rs && rs->m_boundImpl)
				{
					if (rs->m_boundImpl == liveImpl)
					{
						// Fire GpuReleased while m_impl and d3d11->gpu are still live so
						// SkeletonModule never retains a stale pl_gpu pointer across address
						// reuse and ComputeOnce logs cleanly. Base RetireOutput()'s later
						// OnGpuReleased sees FindImplShared == nullptr (idempotent no-op).
						VpvHostAccess::OnGpuReleased(static_cast<void*>(rs->m_boundImpl));
					}
					else
					{
						if (const auto bound = VpvHostStore::FindImplShared(rs->m_boundImpl))
						{
							VpSkeleton::VramUsers::Instance().WithdrawAll(bound.get());
							VpWarmupReaper::UnbindHostOwner(bound.get(), bound->warmupReaperOwnerId);
						}
						VpvHostStore::DestroyImpl(rs->m_boundImpl);
					}
					rs->m_boundImpl = nullptr;
				}
				if (void* const remainingImpl = RendererState::BillImplPtr(*ctx.renderer))
					VpvHostAccess::OnGpuReleased(remainingImpl);
				if (rs)
					rs->ResetHookFaults();
				VpvHostStore::DestroyRenderer(ctx.renderer);
			}
		}

		// ---- Stage 6: ~ImplState() Destructor Safety Net ----------------
		// Thread affinity: Thread dropping the final shared_ptr<ImplState>
		// (strictly OUTSIDE VpvHostStore::StoreMutex()).
		void Stage6_DestructorSafetyNet(TeardownContext& ctx)
		{
			ImplState* const s = ctx.impl;
			if (!s)
				return;
			s->soakOutputCapture.Release();
			EmitSoakPresentSummary(*s, true, false);
			VpvDrainEarlyUploadWorker(s);
			VpvClearAnalysisCaches(s);
			VpSkeleton::VramUsers::Instance().WithdrawAll(s);
			VpWarmupReaper::ForgetOwner(s, s->warmupReaperOwnerId);
			Vpv::Diagnostics::ActivityToastGpu::ForgetHostOnDestroy(s);
			s->FlushDejudderHolds();
			Vpv::RendererHost::ForgetVpNlsHostState(s);
			Vpv::MotionHost::ResetCameraBlend(s);
			VpMotion::DitherVectors::Registry::Forget(s);
			VpvHostInternal::EraseS3RenderParams(s);
		}

		// Compile-time ordered 7-stage teardown table (zero virtual dispatch, zero heap alloc).
		constexpr TeardownStageEntry kHostTeardownTable[kHostTeardownStageCount] = {
			{
				TeardownStage::StopAsyncDemands,
				"Stage0_StopAsyncDemands",
				HostTeardownStageReasonMask(TeardownStage::StopAsyncDemands),
				&Stage0_StopAsyncDemands
			},
			{
				TeardownStage::PreHubHostResources,
				"Stage1_PreHubHostResources",
				HostTeardownStageReasonMask(TeardownStage::PreHubHostResources),
				&Stage1_PreHubHostResources
			},
			{
				TeardownStage::HubFanOut,
				"Stage2_HubFanOut",
				HostTeardownStageReasonMask(TeardownStage::HubFanOut),
				&Stage2_HubFanOut
			},
			{
				TeardownStage::PostWorkerHostGpu,
				"Stage3_PostWorkerHostGpu",
				HostTeardownStageReasonMask(TeardownStage::PostWorkerHostGpu),
				&Stage3_PostWorkerHostGpu
			},
			{
				TeardownStage::FallbackAndStatus,
				"Stage4_FallbackAndStatus",
				HostTeardownStageReasonMask(TeardownStage::FallbackAndStatus),
				&Stage4_FallbackAndStatus
			},
			{
				TeardownStage::ShaderCacheAndHubForget,
				"Stage5_ShaderCacheAndHubForget",
				HostTeardownStageReasonMask(TeardownStage::ShaderCacheAndHubForget),
				&Stage5_ShaderCacheAndHubForget
			},
			{
				TeardownStage::DestructorSafetyNet,
				"Stage6_DestructorSafetyNet",
				HostTeardownStageReasonMask(TeardownStage::DestructorSafetyNet),
				&Stage6_DestructorSafetyNet
			}
		};

		static_assert(kHostTeardownTable[0].stage == TeardownStage::StopAsyncDemands, "Stage 0 ordering invariant");
		static_assert(kHostTeardownTable[1].stage == TeardownStage::PreHubHostResources, "Stage 1 ordering invariant");
		static_assert(kHostTeardownTable[2].stage == TeardownStage::HubFanOut, "Stage 2 ordering invariant");
		static_assert(kHostTeardownTable[3].stage == TeardownStage::PostWorkerHostGpu, "Stage 3 ordering invariant");
		static_assert(kHostTeardownTable[4].stage == TeardownStage::FallbackAndStatus, "Stage 4 ordering invariant");
		static_assert(kHostTeardownTable[5].stage == TeardownStage::ShaderCacheAndHubForget, "Stage 5 ordering invariant");
		static_assert(kHostTeardownTable[6].stage == TeardownStage::DestructorSafetyNet, "Stage 6 ordering invariant");
	}

	const TeardownStageEntry* HostTeardownTable() noexcept
	{
		return kHostTeardownTable;
	}

	size_t HostTeardownStageCount() noexcept
	{
		return kHostTeardownStageCount;
	}

	void TeardownAll(TeardownContext& ctx)
	{
		const uint32_t mask = ReasonBit(ctx.reason);
		for (size_t i = 0; i < kHostTeardownStageCount; ++i)
		{
			const TeardownStageEntry& entry = kHostTeardownTable[i];
			if ((entry.reasonMask & mask) != 0 && entry.run != nullptr)
				entry.run(ctx);
		}
	}
}

// =========================================================================
// 3. VpvHostAccess Teardown Entry Points
// =========================================================================

// Thread affinity: Render thread (renderMutex held during RetireOutput / device recreate)
// or Destructor thread (after BeforeRendererDestroying joins all worker threads).
void VpvHostAccess::OnGpuReleased(void* h)
{
	std::shared_ptr<ImplState> sHold;
	ImplState* s = nullptr;
	try
	{
		sHold = VpvHostStore::FindImplShared(h);
		s = sHold.get();
		if (!s)
			return;
		VpvHostTeardown::TeardownContext ctx;
		ctx.reason = VpvHostTeardown::TeardownReason::GpuReleased;
		ctx.billImpl = h;
		ctx.impl = s;
		ctx.renderer = s->ownerRenderer;
		VpvHostTeardown::TeardownAll(ctx);
	}
	catch (const std::exception& e)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			s ? s->ownerRenderer : nullptr,
			RendererState::HookFaultSlot::OnGpuReleased,
			"OnGpuReleased",
			"host hook fault",
			"OnGpuReleased repeated exception during teardown",
			e.what(),
			s);
	}
	catch (...)
	{
		VpvHostInternal::RecordRendererHookFaultNoAlloc(
			s ? s->ownerRenderer : nullptr,
			RendererState::HookFaultSlot::OnGpuReleased,
			"OnGpuReleased",
			"host hook fault",
			"OnGpuReleased repeated exception during teardown",
			"unknown",
			s);
	}
}

// Thread affinity: UI / Config / Stop thread (non-blocking WithImplLocked).
void VpvHostAccess::BeforeStop(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		VpvHostTeardown::TeardownContext ctx;
		ctx.reason = VpvHostTeardown::TeardownReason::BeforeStop;
		ctx.billImpl = RendererState::BillImplPtr(r);
		ctx.renderer = &r;
		VpvHostTeardown::TeardownAll(ctx);
	}
	catch (const std::exception& e)
	{
		LogTeardownException("BeforeStop", e.what());
	}
	catch (...)
	{
		LogTeardownException("BeforeStop", "unknown");
	}
}

// Thread affinity: Caller thread after Bill's RetireOutput() finishes.
void VpvHostAccess::AfterRetire(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		VpvHostTeardown::TeardownContext ctx;
		ctx.reason = VpvHostTeardown::TeardownReason::AfterRetire;
		ctx.billImpl = RendererState::BillImplPtr(r);
		ctx.renderer = &r;
		VpvHostTeardown::TeardownAll(ctx);
	}
	catch (const std::exception& e)
	{
		LogTeardownException("AfterRetire", e.what());
	}
	catch (...)
	{
		LogTeardownException("AfterRetire", "unknown");
	}
}

// Thread affinity: Destructor thread (~Vpv::Renderer(), BEFORE base ~LibplaceboVideoRenderer()).
void VpvHostAccess::BeforeRendererDestroying(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		// M3/F6/F71: do NOT wipe the process-wide last accepted vpv.cfg cache on renderer
		// destroy so a source change / renderer rebuild during play keeps last good settings.
		VpvHostTeardown::TeardownContext ctx;
		ctx.reason = VpvHostTeardown::TeardownReason::RendererDestroying;
		ctx.billImpl = RendererState::BillImplPtr(r);
		ctx.renderer = &r;
		VpvHostTeardown::TeardownAll(ctx);
	}
	catch (const std::exception& e)
	{
		LogTeardownException("BeforeRendererDestroying", e.what());
	}
	catch (...)
	{
		LogTeardownException("BeforeRendererDestroying", "unknown");
	}
}
