// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// 70b G4: the GPU kernel of P12 (light level) for the skeleton's render-thread dispatcher (modules/control/skeleton/gpu/
// SkeletonGpuDispatcher.h). One compute pass, one thread per block: LightLevel::Blocks::LightLevelBlocksPassGlsl() (the
// shader of the CPU twin LightLevelBlocks.h). Inputs: P11's grids S0 / S3 / S4 (terms 0, 3, 4 of its layout), the product's
// own previous frame (history 1, the one-pole state) and the 1024 x 1 rgba32f light-level LUT, which is part of the
// product: built on the CPU (LightLevel::Build / PackTexels) at Prepare() / the first Step after SetSettings(), uploaded
// through the dispatcher's texture store (IStaticTextures: kernels create no textures) and freed with it (Release()). The product is one rgba32f grid (J_surround, J_local, V, conf) at the block edge
// RegionEvidence::BlockSizeFor(height), 16 B per cell: the declaration of P12 (core/Products.h).
//
// The previous frame is used (ll_reset 0) only when the dispatcher found P12(N-1) (ownPrev*), it is not the output slot,
// and this kernel itself made N-1 in the full mode since the last Prepare(); anything else resets the one-pole (ll_reset 1,
// the CPU twin's First / NoHistory / Context reset).
//
// The frame-level value of the shader (ll_frame_j: the window fallback of blocks without picture support) is the J of
// P4's mean picture code through the LUT; the CPU twin takes the coverage-weighted mean of P11's J_local instead, which
// would need a read-back of the grid. It only reaches blocks with no picture inside their window (conf 0 there).
//
// Visible downgrades (Fallbacks(), never log-only): "P12 frame-level" (P11 has no content for the frame: every block gets
// one level from P4's APL, conf = Params::frameLevelConf; without the APL zeros, i.e. code only), "display facts: defaults"
// (the LUT is built from the default settings and an SDR context until SetSettings supplies them) and "P12 smoothing
// reset" (the previous frame was not available although this kernel had produced frames).

#include <VP-V/core/AnalysisLane.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelSettings.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace VpLaneProducts
{
	// ---- the P12 begin gate (70b section 3) ---------------------------------------------------------------------------
	// Lane P12(N) waits while P12(N-1) is genuinely in progress (it is the one-pole state): Pending. Ring and Live are readable;
	// None (never made / shed) and Failed will not become readable by waiting, so P12(N) starts without a previous frame and the
	// kernel resets the one-pole (ll_reset = 1, shown as light_level_smoothing). The integrator maps AnalysisLane::ProductRead::State onto this enum.
	enum class LightPrevState : uint8_t { None, Pending, Failed, Ring, Live };

	// The mapping the skeleton's P12 begin gate uses (AnalysisLane::ProductRead::State -> LightPrevState). Pending (a live fill
	// recorded for the Entrance phase) reads as None until G6 drives RunDeferredLive: nothing runs it before, so waiting for
	// it would hold P12(N) forever; P12(N) starts without a previous frame and the one-pole resets (shown). Once G6 Entrance
	// drives RunDeferredLive (`g6LiveDriven == true`), Pending maps to LightPrevState::Pending so P12(N) waits properly.
	inline LightPrevState LightPrevStateOf(VpSkeleton::AnalysisLane::ProductRead::State s, bool g6LiveDriven = false)
	{
		switch (s)
		{
		case VpSkeleton::AnalysisLane::ProductRead::Ring: return LightPrevState::Ring;
		case VpSkeleton::AnalysisLane::ProductRead::Live: return LightPrevState::Live;
		case VpSkeleton::AnalysisLane::ProductRead::Failed: return LightPrevState::Failed;
		case VpSkeleton::AnalysisLane::ProductRead::Pending:
			return g6LiveDriven ? LightPrevState::Pending : LightPrevState::None;
		default: return LightPrevState::None;
		}
	}

	// The same mapping, counting each Pending read downgraded to None in `pendingReadAsNone` (the skeleton shows it as
	// skeleton_gpu_light_pending: the mapping is a visible downgrade, never silent). When `g6LiveDriven` is true, Pending is
	// preserved as LightPrevState::Pending and is not counted as downgraded.
	inline LightPrevState LightPrevStateOf(VpSkeleton::AnalysisLane::ProductRead::State s, std::atomic<uint64_t>& pendingReadAsNone,
		bool g6LiveDriven = false)
	{
		if (s == VpSkeleton::AnalysisLane::ProductRead::Pending && !g6LiveDriven)
			pendingReadAsNone.fetch_add(1, std::memory_order_relaxed);
		return LightPrevStateOf(s, g6LiveDriven);
	}

	inline bool LightPrevReadable(LightPrevState s) { return s == LightPrevState::Ring || s == LightPrevState::Live; }
	// Only a previous frame still in progress holds the next one back.
	inline bool LightPrevWorthWaitingFor(LightPrevState s) { return s == LightPrevState::Pending; }

	// True = P12(seq) may start. The first frame (seq 0: no previous) is always allowed (the kernel resets). `stateOf(seq - 1)`
	// is the read state of P12(seq - 1) (the integrator's ReadOf call, render thread). `why` (optional) gets the reason text
	// when the answer is false.
	inline bool LightLevelBeginGate(uint64_t seq, const std::function<LightPrevState(uint64_t)>& stateOf, std::string* why = nullptr)
	{
		if (seq == 0)
			return true;
		if (!stateOf || !LightPrevWorthWaitingFor(stateOf(seq - 1)))
			return true;
		if (why != nullptr)
			*why = "waits for P12(N-1)";
		return false;
	}

	// Shared P12 predecessor gate wiring used by both SkeletonModule and dispatcher tests (zero duplicated gate logic).
	// Lives here (not LaneGpuJobs.h) so LaneGpuJobs.h stays pure C++14 without circularly including AnalysisLane.h.
	template <class LaneT, class IsAvailableFn>
	inline void WireLightLevelGates(
		GpuComputeLaneJob& job12,
		const LaneT* lane,
		IsAvailableFn isAvailable,
		std::atomic<uint64_t>* pendingAsNone,
		const std::atomic<bool>* entranceDriven)
	{
		job12.SetDeferGate([lane, isAvailable, entranceDriven](uint64_t seq) {
			if (seq == 0 || !isAvailable())
				return false;
			const typename LaneT::ProductRead pr = lane->ReadOf(VpSkeleton::kP12LightLevel, seq - 1u);
			if (pr.state == LaneT::ProductRead::None && lane->IsPublishedAwaitingSeal(VpSkeleton::kP12LightLevel, seq - 1u))
				return true;
			const bool g6Driven = entranceDriven != nullptr && entranceDriven->load(std::memory_order_acquire);
			return g6Driven && pr.state == LaneT::ProductRead::Pending;
		});
		job12.SetBeginGate([lane, isAvailable, pendingAsNone, entranceDriven](const VpSkeleton::LaneJobContext& job) {
			if (!isAvailable())
				return false;   // refused / not allocated yet: declined, shown by the dispatcher's own entry
			const bool g6Driven = entranceDriven != nullptr && entranceDriven->load(std::memory_order_acquire);
			return LightLevelBeginGate(job.seq, [lane, pendingAsNone, g6Driven](uint64_t s) {
				const typename LaneT::ProductRead pr = lane->ReadOf(VpSkeleton::kP12LightLevel, s);
				// A GPU product's Published (awaiting-seal) slot reads as None from ReadOf (ahead=true is CPU-only).
				// Unlike a deferred live fill, FrameSeal always seals it at the next OnRenderStart regardless of g6Driven;
				// return Pending directly so we wait for the seal without falsely incrementing skeleton_gpu_light_pending.
				if (pr.state == LaneT::ProductRead::None && lane->IsPublishedAwaitingSeal(VpSkeleton::kP12LightLevel, s))
					return LightPrevState::Pending;
				// LightPrevStateOf: Pending reads as Pending once G6 Entrance drives RunDeferredLive;
				// before Entrance runs, reads as None and counts into skeleton_gpu_light_pending.
				return LightPrevStateOf(pr.state, *pendingAsNone, g6Driven);
			});
		});
	}

	class LightLevelKernel : public IProductKernel
	{
	public:
		VpSkeleton::ProductId Product() const override { return VpSkeleton::kP12LightLevel; }
		// One absolute rgba32f term at shift 4 (bw x bh): the declaration's 16 B per cell (ProductTexLayout::MatchesDecl).
		VpSkeleton::ProductTexLayout Layout(VpSkeleton::Dims dims) const override;
		uint32_t Steps(VpSkeleton::Dims dims) const override { return StepsFor(Product(), dims); }
		bool NeedsTap() const override { return false; }
		// Builds the LUT (CPU) and uploads it; forgets the frame history (a size or settings change resets the one-pole).
		void SetStaticTextures(IStaticTextures* store) override { m_store = store; }
		void Abandon() override;
		bool Prepare(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims) override;
		bool WarmUp(pl_gpu gpu, pl_dispatch dispatch, VpSkeleton::Dims dims,
			const WarmUpScratch& scratch, std::string& error) override;
		bool Step(KernelContext& c, uint32_t step) override;
		void Release(pl_gpu gpu) override;
		std::string LastError() const override { return m_error; }
		std::vector<FallbackCatalog::Decision> Fallbacks() const override;

		// The light-level settings and display context the LUT is built from; bumps the generation (the next Prepare / Step
		// rebuilds and re-uploads the LUT and resets the one-pole). Until called, the defaults and an SDR context are used.
		void SetSettings(const LightLevel::Settings& settings, const LightLevel::Context& context);
		// The measured source frame rate (Hz) of the one-pole's per-frame weight (0 = unknown: the 60 Hz reference weight).
		void SetFrameRate(double hz) { m_frameRateHz = hz; }
		// The frame confidence gate (1 = P11 was made for this LUT, 0 = another display context). The GPU P11 form carries
		// no LUT fingerprint, so the integrator sets it when it knows better. Default 1.
		void SetFrameGate(float gate) { m_gate = gate; }
		// F184: shared U7 scene-cut query for (epoch, seq). When true, Step resets the one-pole
		// immediately (ll_reset = 1) without raising the unexpected light_level_smoothing fallback.
		// Persists across Release() / Prepare() (host binding, matching RegionStatsKernel::BindHost).
		void SetCutQuery(std::function<bool(uint64_t /*epoch*/, uint64_t /*seq*/)> fn) { m_cutFn = std::move(fn); }

		// E3b-2: the crop form (regions/P12CropFill.h). The SAME law and shader text as Step (one shared RunPass), over the grids of
		// a P11 CROP product (rect-anchored, rectW x rectH picture): the LUT, stand-ins and settings are this kernel's own; the
		// one-pole history (m_history) is NOT touched (the crop owner holds its own per-rect state). Render thread only.
		struct CropRun
		{
			pl_dispatch dispatch = nullptr;
			pl_timer timer = nullptr;
			int rectW = 0, rectH = 0;   // the rect's size in plane pixels (the picture the window sigma is derived from)
			int B = 0, gw = 0, gh = 0;  // block edge and the rect-anchored grid
			pl_tex s0 = nullptr, s3 = nullptr, s4 = nullptr;   // the crop P11 grids (terms 0 / 3 / 4)
			pl_tex prev = nullptr;                              // the previous frame's crop P12 grid of the same rect (null = reset)
			pl_tex out = nullptr;                               // the output grid (rgba32f, gw x gh)
		};
		bool RunCrop(const void* gpu, const CropRun& run, std::string& why);

		uint32_t Generation() const { return m_generation; }
		const std::string& LutFingerprint() const { return m_fingerprint; }
		// The last Step: the full per-block mode (false = frame level / code only), whether the previous frame was used.
		bool LastFull() const { return m_lastFull; }
		// The frame-level (J, V) of the last Step (from the source APL; both 0 when none was read).
		float LastFrameJ() const { return m_lastFrameJ; }
		float LastFrameV() const { return m_lastFrameV; }
		bool LastUsedPrev() const { return m_lastUsedPrev; }
		bool DisplayFactsAreDefaults() const { return m_defaultFacts; }

		// The pass GLSL (header and body) and its FNV-1a 64 fingerprint (pinned by the tests).
		static std::string HeaderGlsl();
		static std::string BodyGlsl();
		static uint64_t PassFingerprint();

	private:
		bool Fail(KernelContext& c, const std::string& why);
		bool EnsureDummy(pl_gpu gpu);
		bool EnsureLut(pl_gpu gpu);
		bool FullRecorded(uint64_t epoch, uint64_t seq) const;
		// The one pass of P12 (Step and RunCrop): the vars / descriptors and the dispatch, the law's single text.
		struct PassIn
		{
			pl_dispatch dispatch;
			pl_timer timer;
			int gw, gh;
			pl_tex s0, s3, s4, prev, out;
			float frameJ, frameVOut, frameConf, alpha, sigma;
			int radius, reset, mode;
		};
		bool RunPass(const PassIn& in);
		void Record(uint64_t epoch, uint64_t seq, bool full);

		// The S0 / S3 / S4 / previous-frame stand-ins (1 x 1, never read in the modes that bind them). FOUR textures, not one:
		// libplacebo refuses to bind one object to two descriptors of a pass (the frame-level pass binds all four stand-ins).
		static constexpr size_t kDummies = 4;
		// All of them (and the LUT) are owned by the texture store (m_store: the dispatcher), never created here.
		pl_tex m_dummy[kDummies] = { nullptr, nullptr, nullptr, nullptr };
		pl_tex m_lutTex = nullptr;
		IStaticTextures* m_store = nullptr;
		LightLevel::Settings m_settings = LightLevel::Read([](const std::string&, std::string&) { return false; });
		LightLevel::Context m_context;
		float m_lastFrameJ = 0.0f, m_lastFrameV = 0.0f;
		std::vector<float> m_texels;
		std::string m_fingerprint;
		std::string m_header, m_body;
		std::string m_error;
		std::string m_frameWhy;
		double m_frameRateHz = 0.0;
		float m_gate = 1.0f;
		uint32_t m_generation = 1;
		uint32_t m_builtGeneration = 0;
		VpSkeleton::Dims m_preparedDims{ 0, 0 };
		bool m_defaultFacts = true;
		bool m_lastFull = true;
		bool m_lastUsedPrev = false;
		bool m_resetUnexpected = false;
		// LN-3: keyed by (epoch, seq): a resync that keeps seq continuous but bumps the epoch must not feed the one-pole.
		struct HistoryEntry
		{
			uint64_t epoch;
			uint64_t seq;
			bool full;
		};
		std::vector<HistoryEntry> m_history;   // (epoch, seq, made in the full mode), newest last, bounded
		// F184: host-bound shared U7 cut query (true = confirmed scene cut at (epoch, seq) -> clean ll_reset = 1).
		std::function<bool(uint64_t, uint64_t)> m_cutFn;
	};
}
