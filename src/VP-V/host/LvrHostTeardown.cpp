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
//     - VpvHostAccess::RendererState::~RendererState
//   (ImplState::~ImplState in LvrHostAccess.inl delegates directly to Stage 6
//   via TeardownAll(ImplDestroying) so CoreSegments.inl's S3 render-param
//   table stays TU-consistent until Phase 4/5.)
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
//       Stage 4 — Fallback & Status Registry Cleanup (reserved for Phase 1b
//                 live VP-V -> Original unified teardown)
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

#include <VP-V/host/LvrHostInternal.h>

// =========================================================================
// 1. RendererState Friend-Access Teardown Helpers & Destructor
// =========================================================================

void* VpvHostAccess::RendererState::BillImplPtr(const LibplaceboVideoRenderer& billRenderer) noexcept
{
	return static_cast<void*>(billRenderer.m_impl.get());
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
VpvHostAccess::RendererState::~RendererState()
{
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
				if (ctx.renderer)
				{
					if (RendererState* rs = VpvHostStore::FindRenderer(ctx.renderer))
						rs->m_fileSlotGate.Cancel();
				}
				VpvHostStore::WithImplLocked(ctx.billImpl, [](ImplState& s) {
					s.rebaseWarmup.Cancel();
					s.motionWarmup.Cancel();
					s.contrastRecoveryWarmup.Cancel();
					HdrInference::SyncSceneDemand(&s, false);
				});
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
					VpvHostStore::UnregisterUnattachedBuildConfig(rs->m_unattachedBuildConfig);
					rs->m_unattachedBuildConfig = nullptr;
					rs->m_dynamicDrive.ParkForHoldover(rs->DynamicDriveContext());
					if (rs->m_boundImpl && rs->m_boundImpl == RendererState::BillImplPtr(*ctx.renderer))
					{
						// Derived ~Vpv::Renderer runs BEFORE base ~LibplaceboVideoRenderer::RetireOutput():
						// clear Bill's scene-seam demand before firing GpuReleased in Stage 5 while
						// m_impl and d3d11->gpu are still live.
						if (ImplState* bound = VpvHostStore::FindImpl(static_cast<void*>(rs->m_boundImpl)))
							VpvHostInternal::ClearSceneSeamDemand(bound->vpv.sourceAnalysis, bound);
					}
				}
				return;
			}

			if (ctx.reason == TeardownReason::GpuReleased)
			{
				ImplState* const s = ctx.impl;
				if (!s)
					return;
				// Withdraw async demands & tracker state strictly before Stage 2 ExtensionHub
				// teardown and device release (SCO-S-3).
				// Phase 1a parity note: ClearSceneSeamDemand and HdrInference::SyncSceneDemand(false)
				// are intentionally deferred to Phase 1b so Phase 1b's Red -> Green leak proof is isolated.
				s->tdHost.Release();   // FP4: withdraws the temporal-detail demand and the engine request
				s->fastObjectsHost.Release([s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });
			}
		}

		// ---- Stage 1: Pre-Hub Host-Owned Hooks, Staging & Side-Data -----
		// Thread affinity: Render thread (renderMutex held) or Destructor thread (post-join).
		void Stage1_PreHubHostResources(TeardownContext& ctx)
		{
			ImplState* const s = ctx.impl;
			if (!s)
				return;
			s->vpUploadedRepr = VpvUploadedRepr{};
			s->customHooks.Clear();
			s->dynamicDrive.Release();
			s->outputColour.ReleaseGpu();
			s->sdrToneShape.Clear();
			s->sdrToneShapeConfigured = false;
			s->dvStage.ReleaseHooks();
			s->dvStage.ResetHdr10PlusState();
			s->drawHasHdr10Plus = false;
			s->drawHdr10Plus = Hdr10PlusMetadata{};
			Vpv::RendererHost::ReleaseVpNlsHook(s->vpNlsHook, s->vpNlsHookKey, s->vpNlsMissingReason);
			s->ReleaseFallback("vp_nls_shader");
			s->ResetLowLatencyState(true);
			s->grainSeparationHost.Release(s, [s](const FallbackCatalog::Decision& d) { s->SyncFallback(d); });
			s->ReleaseOutputDepthState();
			s->linkDepthBackend.Shutdown();
			if (s->ownerRenderer)
			{
				if (RendererState* rs = VpvHostStore::FindRenderer(s->ownerRenderer))
					rs->ClearPendingHdr10Plus();
			}
			if (s->d3d11 && s->d3d11->gpu)
			{
				if (s->outputMerger)
				{
					s->outputMerger->Release();
					s->outputMerger.reset();
				}
				s->dejudderExtras.dejudderOutput.Release();
				s->dejudderExtras.dejudderOutputSwapchain = nullptr;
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
			ReleasePostWorkerHostGpu(*s);
		}

		// ---- Stage 4: Fallback & Status Registry Cleanup ----------------
		// Reserved for Phase 1b unified live VP-V -> Original teardown
		// (preserving "pipeline settings" on fail-closed corrupt vpv.cfg).
		void Stage4_FallbackAndStatus(TeardownContext& /*ctx*/)
		{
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
				VpvHostStore::DestroyImpl(ctx.billImpl);
				return;
			}

			if (ctx.reason == TeardownReason::AfterRetire)
			{
				if (!ctx.renderer)
					return;
				RendererState* const rs = VpvHostStore::FindRenderer(ctx.renderer);
				if (rs && !RendererState::BillImplPtr(*ctx.renderer) && rs->m_boundImpl)
				{
					VpvHostStore::DestroyImpl(rs->m_boundImpl);
					rs->m_boundImpl = nullptr;
				}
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
						VpvHostStore::DestroyImpl(rs->m_boundImpl);
					}
					rs->m_boundImpl = nullptr;
				}
				if (void* const remainingImpl = RendererState::BillImplPtr(*ctx.renderer))
					VpvHostAccess::OnGpuReleased(remainingImpl);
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
			s->FlushDejudderHolds();
			if (ctx.eraseS3RenderParams)
				ctx.eraseS3RenderParams(s);
		}

		// Compile-time ordered 7-stage teardown table (zero virtual dispatch, zero heap alloc).
		constexpr TeardownStageEntry kHostTeardownTable[kHostTeardownStageCount] = {
			{
				TeardownStage::StopAsyncDemands,
				"Stage0_StopAsyncDemands",
				ReasonBit(TeardownReason::GpuReleased) |
					ReasonBit(TeardownReason::BeforeStop) |
					ReasonBit(TeardownReason::RendererDestroying),
				&Stage0_StopAsyncDemands
			},
			{
				TeardownStage::PreHubHostResources,
				"Stage1_PreHubHostResources",
				ReasonBit(TeardownReason::GpuReleased),
				&Stage1_PreHubHostResources
			},
			{
				TeardownStage::HubFanOut,
				"Stage2_HubFanOut",
				ReasonBit(TeardownReason::GpuReleased),
				&Stage2_HubFanOut
			},
			{
				TeardownStage::PostWorkerHostGpu,
				"Stage3_PostWorkerHostGpu",
				ReasonBit(TeardownReason::GpuReleased),
				&Stage3_PostWorkerHostGpu
			},
			{
				TeardownStage::FallbackAndStatus,
				"Stage4_FallbackAndStatus",
				ReasonBit(TeardownReason::PathwaySwitchOriginal),
				&Stage4_FallbackAndStatus
			},
			{
				TeardownStage::ShaderCacheAndHubForget,
				"Stage5_ShaderCacheAndHubForget",
				ReasonBit(TeardownReason::GpuReleased) |
					ReasonBit(TeardownReason::AfterRetire) |
					ReasonBit(TeardownReason::RendererDestroying),
				&Stage5_ShaderCacheAndHubForget
			},
			{
				TeardownStage::DestructorSafetyNet,
				"Stage6_DestructorSafetyNet",
				ReasonBit(TeardownReason::ImplDestroying),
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
	const std::shared_ptr<ImplState> sHold = VpvHostStore::FindImplShared(h);
	ImplState* const s = sHold.get();
	if (!s)
		return;
	VpvHostTeardown::TeardownContext ctx;
	ctx.reason = VpvHostTeardown::TeardownReason::GpuReleased;
	ctx.billImpl = h;
	ctx.impl = s;
	ctx.renderer = s->ownerRenderer;
	VpvHostTeardown::TeardownAll(ctx);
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
	catch (...)
	{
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
	catch (...)
	{
	}
}

// Thread affinity: Destructor thread (~Vpv::Renderer(), BEFORE base ~LibplaceboVideoRenderer()).
void VpvHostAccess::BeforeRendererDestroying(LibplaceboVideoRenderer& r) noexcept
{
	try
	{
		VpvHostTeardown::TeardownContext ctx;
		ctx.reason = VpvHostTeardown::TeardownReason::RendererDestroying;
		ctx.billImpl = RendererState::BillImplPtr(r);
		ctx.renderer = &r;
		VpvHostTeardown::TeardownAll(ctx);
	}
	catch (...)
	{
	}
}
