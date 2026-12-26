// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// repair.grain_split / GrainLevelTemporalGpu: GPU compute implementation of multi-frame grain separation
// matching GrainLevel.h CPU v5 reference math (L1 temporal NLF_t, L2 coherence gate, Option B 8+4 / Lean 8 /
// Minimal 6 neighbour-window Wiener with 8x8 DCT over 4 or 2 half-shifted grids, leave-one-out gate looGate=4.0,
// flat-tile PSD shape estimation, and C8 repeat gate with captureRepeat + block-test primary fallback).
//
// Invariants:
//   - Zero private texture allocations: all internal textures are created strictly through VpSkeleton::PlTexBackend
//     and destroyed cleanly in Release(pl_gpu) / ReleaseOpaque(void*) with zero VRAM leaks.
//   - RGBA32F output precision for kP10gGrainLevel (Products.h:1236: 12-bit codes^2 variance overflows FP16).
//   - Bit-identical single-frame unit-4 output on ActiveGrainTier::Off, cut, fade, motion epoch reset, or settings change.
//   - Rotating multi-timer pl_timer pool (<= 12 queries per timer per frame, never overflowing libplacebo's 16-query
//     ring) feeds GrainTierLadder with complete-frame GPU ms for 12% step-down / <10% 10 s calm return.
//   - Zero blocking CPU-GPU readbacks on the live render path (C8 repeat rejection and PSD white flag stay GPU-resident;
//     diagnostics read back non-blockingly across 4 async slots unless readbackDiagnostics=true is explicitly requested).
//   - Supports both standalone GPU callers and GrainLevelGpu.h via OwnerGpuContext.

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace VpSkeleton
{
	class OwnerGpuContext;
}

namespace GrainSplit
{
	namespace LevelGpu
	{
		// Motion vector source for one pair (current frame -> target neighbour).
		// Supports either a GPU RGBA32F flow texture (dx, dy, trust, unc), a CPU GrainLevel::BlockField,
		// or a CPU VpComposed::Plane (uploaded via per-slot readonly SSBO; zero private texture copies).
		struct TemporalFlowInput
		{
			pl_tex flowTex = nullptr;                              // optional GPU RGBA32F/RGBA16F (dx, dy, trust, unc)
			int flowStepPx = 16;                                   // source px per flow cell (e.g. B or VpComposed::kBlockStep)
			float vectorScale = 1.0f;                              // scale factor multiplying (dx, dy) into source px
			bool bilinear = false;                                 // false = BlockField nearest block; true = ComposedVectors bilinear
			bool invertForward = false;                            // true when flowTex holds forward (t-1 -> t) vectors to invert into (t -> t-1)
			const GrainLevel::BlockField* blockField = nullptr;    // optional CPU block field
			const VpComposed::Plane* composedPlane = nullptr;      // optional CPU composed vector plane
			std::shared_ptr<const VpComposed::Plane> ownedPlane;   // optional value-owned composed vector plane

			const VpComposed::Plane* EffectiveComposedPlane() const
			{
				return composedPlane != nullptr ? composedPlane : ownedPlane.get();
			}

			bool Has() const
			{
				if (flowTex != nullptr && flowStepPx > 0)
					return true;
				const VpComposed::Plane* const cp = EffectiveComposedPlane();
				if (cp != nullptr && cp->w > 0 && cp->h > 0 && cp->step > 0)
					return true;
				if (blockField != nullptr && blockField->Has() && blockField->B > 0)
					return true;
				return false;
			}
		};

		// One candidate temporal neighbour frame for Option B neighbour-window Wiener.
		struct TemporalNeighbourInput
		{
			pl_tex dTex = nullptr;                                 // optional pre-extracted R32F D_k band in codes
			pl_tex lumaTex = nullptr;                              // optional luma texture (used with split when dTex == nullptr)
			const Gpu::Frame* split = nullptr;                     // optional Unit-4 split (for base when dTex == nullptr)
			int lumaComponent = 0;                                 // luma plane component (0..3)
			double lumaCodeUnit = 0.0;                             // luma code unit (plane value / codeUnit = codes)
			float nScale = 1.0f;                                   // Q6 depth-scale multiplier for split (1.0f native; base scales by sqrt(nScale))
			TemporalFlowInput flow;                                // current -> neighbour displacement & trust
			int epoch = 0;                                         // continuity epoch id (must match curEpoch)
			int offset = 0;                                        // signed frame offset (< 0 back, > 0 ahead; 0 ignored)
			GrainLevel::RepeatFact repeatFact = GrainLevel::RepeatFact::Unknown;   // C8 producer repeat fact
			int activeX0 = 0, activeY0 = 0, activeX1 = 0, activeY1 = 0;            // optional neighbour active rect (empty = inherit split/cur)
			std::shared_ptr<const void> lumaPin;                                   // optional keep-alive pin for P13 source plane
			std::shared_ptr<const void> splitPin;                                  // optional keep-alive pin for P10 single split
			std::shared_ptr<const void> dPin;                                      // optional keep-alive pin for kP10dSingleSplitD (M3)
		};

		// Optional caller-supplied output textures (null = owned internally when requested, destroyed in Release).
		struct TemporalTargets
		{
			pl_tex p10g = nullptr;     // bw x bh RGBA32F: (N_b, g, f'^2 N_b, rho1)
			pl_tex cleanD = nullptr;   // w x h R32F: Option B / L1+L2 clean detail band D_clean (codes)
			pl_tex grainD = nullptr;   // w x h R32F: D_t - cleanD (codes; cleanD + grainD == D_t)
			pl_tex keff = nullptr;     // w x h R32F: kept neighbour count per pixel (0 on L1+L2 fallback)
		};

		// Per-frame inputs for TemporalEstimator::Compute.
		struct TemporalInput
		{
			const Gpu::Frame* curSplit = nullptr;                  // required: current frame Unit-4 GrainSplit::Gpu::Frame
			pl_tex curLuma = nullptr;                              // required when curD == nullptr on temporal frames
			int curLumaComponent = 0;                              // component index in curLuma (0..3)
			double curLumaCodeUnit = 0.0;                          // code unit of curLuma
			pl_tex curD = nullptr;                                 // optional pre-extracted R32F D_t band in codes
			pl_tex prevD = nullptr;                                // optional explicit R32F D_{t-1}; null uses saved previous frame
			TemporalFlowInput prevFlow;                            // current -> previous (t-1) flow for L1/L2
			const TemporalNeighbourInput* neighbours = nullptr;    // candidate Option B neighbours
			size_t neighbourCount = 0;
			double sourceHz = 0.0;                                 // measured source frame rate (never hard-coded; <= 0 -> single-frame)
			GrainLevel::Reset reset = GrainLevel::Reset::None;     // cut / fade start / motion epoch / settings change
			uint16_t epochCause = 0;                               // MotionValidity / ResyncCause diagnostic id
			bool fading = false;                                   // active fade (single-frame while fading)
			bool engineOn = true;                                  // motion engine availability
			bool pairTrusted = true;                               // (t-1, t) pair validity for L1/L2
			bool lagged = false;                                   // low-latency lagged pair indicator
			bool dynamicTexture = false;                           // camera dynamic-texture verdict (vetoes mirrorGate)
			int curEpoch = 0;                                      // current continuity epoch id
			int sourceBits = 0;                                    // source depth (8/10/12); <= 0 falls back to params.split.sourceBits
			int activeX0 = 0, activeY0 = 0, activeX1 = 0, activeY1 = 0;   // active picture rect (empty = full frame)
			int prevActiveX0 = 0, prevActiveY0 = 0, prevActiveX1 = 0, prevActiveY1 = 0; // optional explicit prevD active rect
			float nScale = 1.0f;                                   // Q6 depth-scale multiplier for N_unit4 (1.0f native; base scales by sqrt(nScale))
			GrainLevel::ActiveGrainTier activeTier = GrainLevel::ActiveGrainTier::Off;
			int queueAhead = 4;                                    // available look-ahead frames in queue
			bool lowLatency = false;                               // low-latency backward-only clamp
			bool hasSettledWindow = false;                         // F34 Must-Fix #1: when true, use settledWindow verbatim instead of recomputing ResolveWindow
			GrainLevel::ResolvedWindow settledWindow;              // settled dynamic window (8+4..8+0 or 10+0 low latency, capped by user sub-setting)
			bool wantPixelOutputs = false;                         // true = allocate/produce cleanD, grainD, keff even when targets.* are null
			bool readbackDiagnostics = false;                      // false = zero-stall async diag (live path); true = synchronous same-frame diag (tests)
			GrainLevel::Params params;                             // complete v5 law parameters
			TemporalTargets targets;                               // optional caller-supplied output textures
			pl_timer timer = nullptr;                              // optional external pl_timer (null = internal rotating timer pool)
		};

		// Per-frame results and visible diagnostics from TemporalEstimator::Compute.
		struct TemporalResult
		{
			bool ok = false;
			bool usedTemporal = false;                             // true when L1/L2 (and optionally Option B) ran
			bool usedOptionB = false;                              // true when Option B neighbour-window Wiener ran
			GrainLevel::Mode mode = GrainLevel::Mode::SingleFrame;
			GrainLevel::Reason reason = GrainLevel::Reason::None;
			uint16_t epochCause = 0;
			int ageFrames = 0;
			GrainLevel::ActiveGrainTier activeTier = GrainLevel::ActiveGrainTier::Off;
			GrainLevel::ResolvedWindow window;
			int offered = 0;
			int usedNeighbours = 0;
			int usedBack = 0;
			int usedAhead = 0;
			int droppedCrossEpoch = 0;
			int droppedRepeat = 0;
			int droppedByFacts = 0;
			int droppedByBlockTest = 0;
			int blockTestRuns = 0;
			int repeatJudged = 0;
			bool psdWhite = false;
			int temporalDispatches = 0;                            // 0 when Off / single-frame reset
			double lastMeasuredGpuMs = 0.0;
			bool hasMeasuredGpuMs = false;
			pl_tex p10g = nullptr;
			pl_tex cleanD = nullptr;
			pl_tex grainD = nullptr;
			pl_tex keff = nullptr;
			std::string error;
		};

		class TemporalEstimator
		{
		public:
			static constexpr int kMaxNeighbours = 12;              // Full tier: 8 back + 4 ahead (OD:722)
			static constexpr int kMaxLevelBins = 16;               // upper bound on NLF_t luma bins (default 8)
			static constexpr int kPsdStrips = 64;                  // deterministic flat-tile PSD reduction strips
			static constexpr int kFlowBufSlots = 1 + kMaxNeighbours;   // slot 0 = prevFlow, slots 1..12 = neighbours
			static constexpr int kTimerSets = 3;                   // triple-buffered in-flight timer sets (matches ParamSsboInFlightFrames)
			static constexpr int kTimersPerSet = 8;                // 8 timers x 12 queries = 96 dispatches/frame (< 16-query ring per timer)
			static constexpr int kMaxDispatchesPerTimer = 12;      // strictly below libplacebo D3D11 16-query circular ring capacity

			TemporalEstimator() = default;
			~TemporalEstimator() = default;                        // GPU resources must be freed via Release(gpu) before device destroy
			TemporalEstimator(const TemporalEstimator&) = delete;
			TemporalEstimator& operator=(const TemporalEstimator&) = delete;

			// Compute kP10gGrainLevel (and Option B cleanD / grainD / keff when requested and activeTier != Off).
			// When activeTier == Off (or on Cut/Fade/MotionEpoch/SettingsChange), runs exact single-frame unit-4 law
			// with zero temporal compute dispatches. Rejects device mismatch visibly if Release() was not called first.
			bool Compute(pl_gpu gpu, pl_dispatch dispatch, const TemporalInput& in, TemporalResult& out);

			// OwnerGpuContext entry point for GrainLevelGpu.h (never requires the caller to name pl_gpu).
			bool Compute(VpSkeleton::OwnerGpuContext& ctx, const TemporalInput& in, TemporalResult& out);

			// GLV-01: Same-sequence VSync cadence repeat replay cache (replays bw x bh RGBA32F P10g without forgetting
			// or corrupting m_prevD / glt_acc when frameScoped P10g is re-acquired for the same source sequence number).
			bool CanReplayLastP10g(const void* opaqueGpu, int w, int h, int bw, int bh,
				int ax0, int ay0, int ax1, int ay1, int depth, GrainLevel::ActiveGrainTier tier) const;
			bool SaveLastP10g(pl_gpu gpu, pl_dispatch dispatch, pl_tex srcP10g, int w, int h, int bw, int bh,
				int ax0, int ay0, int ax1, int ay1, int depth, GrainLevel::ActiveGrainTier tier);
			bool SaveLastP10g(VpSkeleton::OwnerGpuContext& ctx, pl_tex srcP10g, int w, int h, int bw, int bh,
				int ax0, int ay0, int ax1, int ay1, int depth, GrainLevel::ActiveGrainTier tier);
			bool ReplayLastP10g(pl_gpu gpu, pl_dispatch dispatch, pl_tex dstP10g);
			bool ReplayLastP10g(VpSkeleton::OwnerGpuContext& ctx, pl_tex dstP10g);

			// Drops L1 temporal histogram and previous-frame band history (e.g. source change / resync).
			void Forget();

			// Non-blocking drain of completed internal timer sets; updates LastMeasuredGpuMs() only on complete frames.
			double PollMeasuredGpuMs(pl_gpu gpu);
			double PollMeasuredGpuMsOpaque(void* opaqueGpu);
			bool HasMeasuredGpuMs() const { return m_hasMeasuredGpuMs; }
			double LastMeasuredGpuMs() const { return m_lastMeasuredGpuMs; }

			// Total GPU texture bytes currently held by this estimator (0 after Release).
			uint64_t AllocatedTexBytes() const { return m_allocatedTexBytes; }

			// Worst-case VRAM estimate for internal working textures at geometry (w, h, B).
			static uint64_t WorkingBytes(int w, int h, int B, bool includePixelOutputs = true, int cachedNeighbourD = kMaxNeighbours);

			// Destroys working textures and Option B scratch buffers immediately (e.g. on Off / FillOff step-down),
			// drains/clears pending timer & diag state without updating timing, and forgets temporal history.
			void ReleaseWorking(pl_gpu gpu);
			void ReleaseWorkingOpaque(void* opaqueGpu);

			// Forgets stale GPU handles without dereferencing a destroyed pl_gpu (SCO-S-3 device recreation / shutdown).
			void ForgetGpuHandles();

			// Destroys every internal pl_tex (via PlTexBackend::Destroy), pl_buf, and pl_timer cleanly.
			void Release(pl_gpu gpu);
			void ReleaseOpaque(void* opaqueGpu);

			const std::string& LastError() const { return m_error; }

			// Diagnostic/test accessor returning the exact production GLSL flow sampler snippet (F163 / X-motion X23).
			static std::string FlowSamplerGlslSnippet(int flowW, int flowH, int flowStepPx, bool bilinear, bool useSsbo = false);

			// F34 Review Point 1 (no self-feeding): validates that curSplit and all neighbour splits use kSplitLawSingle.
			static bool ValidateSingleFrameInputs(const TemporalInput& in, std::string& errorOut);

		private:
			struct TimerSet
			{
				pl_timer timers[kTimersPerSet] = {};
				int expectedQueries = 0;
				int collectedQueries = 0;
				uint64_t collectedNs = 0;
				uint64_t submittedFrame = 0;
				bool pending = false;
				bool validForTiming = false;
			};

			struct DiagSlot
			{
				pl_buf repCountsBuf = nullptr;
				pl_buf psdBuf = nullptr;
				int candidateSlots[kMaxNeighbours] = {};
				int candidateCount = 0;
				int offered = 0;
				int droppedByFacts = 0;
				int blockTestRuns = 0;
				double repeatShare = 0.9;
				uint64_t submittedFrame = 0;
				bool hasRepeatTest = false;
				bool hasPsd = false;
				bool pending = false;
			};

			bool EnsureWorkTextures(pl_gpu gpu, int w, int h, int bw, int bh, int rw, int rh,
				bool needL1L2, bool needOptionB, bool needP10gOut, bool needCleanD, bool needGrainD, bool needKeff);
			bool EnsureL1Buffers(pl_gpu gpu);
			bool EnsureOptionBBuffers(pl_gpu gpu);
			void DestroyOptionBResources(pl_gpu gpu);
			void DrainAndResetPendingState(pl_gpu gpu);
			void ClearLastP10gCacheMeta();
			void ResetDiagTelemetry();
			bool EnsureFlowBuffer(pl_gpu gpu, int slot, size_t vec4Count);
			bool UploadFlow(pl_gpu gpu, int slot, const TemporalFlowInput& flow,
				int& flowW, int& flowH, int& flowStepPx, float& flowScale,
				bool& bilinear, bool& invertForward, bool& useSsbo, int& ssboElemCount);
			bool DispatchCopyTexR32F(pl_dispatch dispatch, pl_tex src, pl_tex dst, int w, int h, pl_timer timer);
			bool DispatchCopyTexRGBA32F(pl_dispatch dispatch, pl_tex src, pl_tex dst, int w, int h, pl_timer timer);
			bool DispatchExtractD(pl_dispatch dispatch, const Gpu::Frame& split, pl_tex luma, int comp,
				double codeUnit, float baseScale, int ax0, int ay0, int ax1, int ay1, pl_tex dstD, pl_timer timer);
			bool DispatchSingleFrameP10g(pl_dispatch dispatch, const Gpu::Frame& split,
				int ax0, int ay0, int ax1, int ay1, float nScale, pl_tex dstP10g, pl_timer timer);
			bool DispatchSingleFramePixels(pl_dispatch dispatch, const Gpu::Frame& split, pl_tex curD,
				float baseScale, pl_tex dstCleanD, pl_tex dstGrainD, pl_tex dstKeff);
			bool DispatchResetOrDecayAcc(pl_dispatch dispatch, int bins, double decay, bool clearFrameHist,
				int percentile, double minEvidence, pl_timer timer);
			void DrainCompletedDiagSlots(pl_gpu gpu, bool blocking);
			void DestroyTex(pl_gpu gpu, pl_tex& tex, VpSkeleton::TexShape& shape);
			bool EnsureTex(pl_gpu gpu, pl_tex& tex, VpSkeleton::TexShape& curShape, uint32_t w, uint32_t h, VpSkeleton::TexFormat fmt);

			pl_gpu m_gpu = nullptr;

			// Internal GPU textures (created strictly via VpSkeleton::PlTexBackend; zero private texture allocations).
			pl_tex m_curD = nullptr;
			pl_tex m_prevD = nullptr;
			pl_tex m_nbDCache[kMaxNeighbours] = {};
			pl_tex m_regTex = nullptr;
			pl_tex m_gateRegTex = nullptr;
			pl_tex m_nbTex = nullptr;
			pl_tex m_t1Tex = nullptr;
			pl_tex m_workA = nullptr;
			pl_tex m_workB = nullptr;
			pl_tex m_workC = nullptr;
			pl_tex m_p10gOut = nullptr;
			pl_tex m_lastP10gCache = nullptr;
			pl_tex m_cleanDOut = nullptr;
			pl_tex m_grainDOut = nullptr;
			pl_tex m_keffOut = nullptr;

			VpSkeleton::TexShape m_curDShape{};
			VpSkeleton::TexShape m_prevDShape{};
			VpSkeleton::TexShape m_nbDCacheShape[kMaxNeighbours] = {};
			VpSkeleton::TexShape m_regShape{};
			VpSkeleton::TexShape m_gateRegShape{};
			VpSkeleton::TexShape m_nbShape{};
			VpSkeleton::TexShape m_t1Shape{};
			VpSkeleton::TexShape m_workAShape{};
			VpSkeleton::TexShape m_workBShape{};
			VpSkeleton::TexShape m_workCShape{};
			VpSkeleton::TexShape m_p10gOutShape{};
			VpSkeleton::TexShape m_lastP10gCacheShape{};
			VpSkeleton::TexShape m_cleanDOutShape{};
			VpSkeleton::TexShape m_grainDOutShape{};
			VpSkeleton::TexShape m_keffOutShape{};

			// Internal SSBOs (destroyed cleanly in Release).
			pl_buf m_frameHistBuf = nullptr;
			pl_buf m_accBuf = nullptr;
			pl_buf m_levelTBuf = nullptr;
			pl_buf m_repFlagsBuf = nullptr;
			pl_buf m_psdStripBuf = nullptr;
			pl_buf m_gpuRepCountsScratch = nullptr;
			pl_buf m_gpuPsdScratch = nullptr;
			pl_buf m_flowBufs[kFlowBufSlots] = {};
			size_t m_flowBufElems[kFlowBufSlots] = {};

			// Quad-buffered diagnostic readback slots (GLV-07: zero blocking readback on live path; self-consistent per-slot C8 telemetry).
			static constexpr int kDiagSlots = 4;
			DiagSlot m_diagSlots[kDiagSlots] = {};
			int m_diagCursor = 0;
			uint64_t m_lastCompletedDiagFrame = 0;
			bool m_hasCompletedRepeatDiag = false;
			int m_lastDiagOffered = 0;
			int m_lastDiagDroppedByFacts = 0;
			int m_lastDiagCandidates = 0;
			int m_lastDiagBlockTestRuns = 0;
			int m_lastDiagDroppedByBlockTest = 0;
			int m_lastDiagRepeatJudged = 0;
			bool m_lastDiagPsdWhite = false;

			// Rotating multi-timer pool (eliminates 16-query overflow, disjoint-query wedging, and partial-frame timing corruption).
			TimerSet m_timerSets[kTimerSets] = {};
			int m_timerSetCursor = 0;
			uint64_t m_temporalFrameSeq = 0;

			// GLV-01: same-sequence VSync cadence repeat cache metadata.
			bool m_hasLastP10gCache = false;
			int m_cacheW = 0;
			int m_cacheH = 0;
			int m_cacheBw = 0;
			int m_cacheBh = 0;
			int m_cacheAx0 = 0;
			int m_cacheAy0 = 0;
			int m_cacheAx1 = 0;
			int m_cacheAy1 = 0;
			int m_cacheDepth = 0;
			GrainLevel::ActiveGrainTier m_cacheTier = GrainLevel::ActiveGrainTier::Off;

			bool m_accInitialized = false;
			bool m_hasPrev = false;
			int m_prevW = 0;
			int m_prevH = 0;
			int m_prevActiveRect[4] = {};
			int m_ageFrames = 0;
			bool m_hasMeasuredGpuMs = false;
			double m_lastMeasuredGpuMs = 0.0;
			uint64_t m_allocatedTexBytes = 0;
			std::string m_error;
		};
	}
}
