// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Wave 1 Prompt 10 (P2 Group A) Independent Adversarial CPU Test Suite:
//   - M1-05: Live switch to LatencyMode::Competitive with queueAheadCapacity = 3 > 0 forces motion-free
//            suppression across SynthesisRunsProducer, DecideForHost, MotionCutVetoWanted, MatcherRunsForSlot
//            (6-arg and 7-arg), and OnDemand::Wanted, with Games / Standard in-test negative controls.
//   - M1-06: VpLongPair::SeededSearchPair forward-splats negated hints onto frame B's grid so backward search
//            recovers large (> kSearchRadius = 6 px) foreground motion (+20, -12) -> (-20, +12) with < 0.5 px
//            FB consistency, whereas in-place negation on frame A's grid misses x_B (> 10 px error).
//   - M1-07: VpMotion::LaneAhead::LaneAheadSpareWork resolution-scaled unmeasured prior (PriorPairMsForPixels,
//            exact 1:4 1080p vs 4K scaling, 0 px -> 0.0 ms) prevents 4K PostPresentSpare budget overruns,
//            ignores async CPU submit times (estimateIsGpuTimed = false), and records real NoteGpuPairMs(3.8).
//   - M2-08: Multi-scale {1, 2, 4} symmetric vector curvature detects long-wavelength (Lambda = 240 px) marine
//            swell missed 100% by stride-1 curvature so CameraModel::Fitter recovers true shoreline pan;
//            temporalIncoh evaluates independently of single-frame candIncoh while preserving 0 excluded
//            interior blocks on rigid pan, 8-DOF homography, and rigid 6x5 object interior; CameraSettings::
//            ActiveProfileFit() enables waterExclude + dynTexture under model = true and honours explicit off.
//   - M2-09: Exhaustive iteration over all CameraModel::Reason enum values (0 .. Disabled) pinning
//            BuildMeasurementPlan 1:1 to CameraModel::ReasonUsable.
//   - M3-09: Directional 4-sample chord chroma sums use gradient-regularized sigmaCb/sigmaCr on a 90-code
//            stadium touchline / LED board under camSigmaPx = 0.45f (0 false directional streak triggers vs
//            > 10x unregularized dChi2 inflation negative control).
//   - M3-10: Translucent motion-blurred ball streak (r = 5 px, L = 25 px, shutter alpha = 0.40, 60% background
//            transmission) moving (+28.4, +6.2) px across high-contrast clutter recovers sub-pixel displacement
//            (< 0.6 px) with background subtraction vs large clutter-lock bias when camUsable = false.

#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/LaneAheadSpareWork.h>
#include <VP-V/modules/motion/estimation/OnDemandEstimate.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/VectorEngineLaneAhead.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectRefineRef.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/DynamicTexture.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelMeasurement.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <VP-V/modules/motion/estimation/longpair/SeededSearch.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace P2GroupAAuditDetail
	{
		constexpr double kPi = 3.14159265358979323846;

		// Deterministic non-periodic 8-bit texture hash for synthetic luma patches.
		inline uint8_t HashTexSample(int x, int y, uint32_t salt, int lo, int span)
		{
			uint32_t h = static_cast<uint32_t>(x * 374761393u) ^ static_cast<uint32_t>(y * 668265263u) ^ salt;
			h = (h ^ (h >> 13)) * 1274126177u;
			h ^= (h >> 16);
			return static_cast<uint8_t>(lo + static_cast<int>(h % static_cast<uint32_t>(span)));
		}

		// C++14 SFINAE wiring helpers for LaneAhead::Input / LaneAheadSpareWork active pixel & GPU-timing fields.
		template <class In>
		auto SetActivePixelsField(int, In& in, uint32_t w, uint32_t h)
			-> decltype((void)(in.activePixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h)))
		{
			in.activePixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
		}
		template <class In>
		void SetActivePixelsField(long, In&, uint32_t, uint32_t) {}

		template <class In>
		auto SetActiveWidthHeightFields(int, In& in, uint32_t w, uint32_t h)
			-> decltype((void)(in.activeWidth = w), (void)(in.activeHeight = h))
		{
			in.activeWidth = w;
			in.activeHeight = h;
		}
		template <class In>
		void SetActiveWidthHeightFields(long, In&, uint32_t, uint32_t) {}

		template <class In>
		auto SetPicturePixelsField(int, In& in, uint32_t w, uint32_t h)
			-> decltype((void)(in.picturePixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h)))
		{
			in.picturePixels = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
		}
		template <class In>
		void SetPicturePixelsField(long, In&, uint32_t, uint32_t) {}

		template <class In>
		auto SetEstimateIsGpuTimedField(int, In& in, bool gpuTimed)
			-> decltype((void)(in.estimateIsGpuTimed = gpuTimed))
		{
			in.estimateIsGpuTimed = gpuTimed;
		}
		template <class In>
		void SetEstimateIsGpuTimedField(long, In&, bool) {}

		template <class Work>
		auto SetWorkActivePixels(int, Work& work, uint32_t w, uint32_t h)
			-> decltype((void)work.SetActivePixels(static_cast<uint64_t>(w) * static_cast<uint64_t>(h)))
		{
			work.SetActivePixels(static_cast<uint64_t>(w) * static_cast<uint64_t>(h));
		}
		template <class Work>
		void SetWorkActivePixels(long, Work&, uint32_t, uint32_t) {}

		template <class Work>
		auto SetWorkGpuTimed(int, Work& work, bool gpuTimed)
			-> decltype((void)work.SetEstimateIsGpuTimed(gpuTimed))
		{
			work.SetEstimateIsGpuTimed(gpuTimed);
		}
		template <class Work>
		void SetWorkGpuTimed(long, Work&, bool) {}

		// C++14 SFINAE wrapper for Stage A CPU residual reference (calls ComputeResidualMapRef if declared, else DetectFastObjectBlobs).
		template <class Cfg>
		auto RunFastObjectResidualStageA(int, const Cfg& cfg, const FastObjects::ResidualInput& in,
			FastObjects::ResidualWorkspace& ws, FastObjects::ResidualOutput& out)
			-> decltype(ComputeResidualMapRef(cfg, in, ws, out))
		{
			return ComputeResidualMapRef(cfg, in, ws, out);
		}
		template <class Cfg>
		bool RunFastObjectResidualStageA(long, const Cfg& cfg, const FastObjects::ResidualInput& in,
			FastObjects::ResidualWorkspace& ws, FastObjects::ResidualOutput& out)
		{
			return FastObjects::DetectFastObjectBlobs(cfg, in, ws, out);
		}

		class FakeM107Engine : public VpMotion::LaneAhead::ILaneAheadEngine
		{
		public:
			VpMotion::LaneAhead::Input baseIn;
			uint64_t render = 1;
			uint64_t lastQueued = 3;
			uint64_t epoch = 11;
			uint32_t activeW = 0;
			uint32_t activeH = 0;
			bool estimateIsGpuTimed = true;
			double estimateReturnMs = 1.0;

			FakeM107Engine()
			{
				baseIn.key = VpMotion::LaneAhead::SpareKey::On;
				baseIn.matcherActive = true;
				baseIn.requestedDepth = 1;
			}

			VpMotion::LaneAhead::Input Facts() const override
			{
				VpMotion::LaneAhead::Input f = baseIn;
				const uint64_t next = render + 1u;
				f.queuedAfterNext = lastQueued > next ? static_cast<int>(lastQueued - next) : 0;
				SetActivePixelsField(0, f, activeW, activeH);
				SetActiveWidthHeightFields(0, f, activeW, activeH);
				SetPicturePixelsField(0, f, activeW, activeH);
				SetEstimateIsGpuTimedField(0, f, estimateIsGpuTimed);
				return f;
			}

			bool PairFrom(uint64_t from, VpMotion::LaneAhead::EntryKey* out) const override
			{
				const uint64_t a = (from == 0u) ? (render + 1u) : from;
				if (a + 1u > lastQueued)
					return false;
				out->from = a;
				out->to = a + 1u;
				out->epoch = epoch;
				return true;
			}

			double Estimate(const VpMotion::LaneAhead::EntryKey&, int,
				const VpSkeleton::AcquireResult&, const VpSkeleton::AcquireResult&) override
			{
				return estimateReturnMs;
			}

			uint64_t SourceFrame() const override { return render; }
		};

		inline VpMotion::LaneAhead::AcquireFn OkP13Acquire()
		{
			return [](VpSkeleton::ProductId, uint64_t seq, VpSkeleton::AcquireForm) {
				VpSkeleton::AcquireResult r;
				r.status = VpSkeleton::AcquireStatus::Reused;
				r.source = VpSkeleton::AcquireSource::Memo;
				r.cpuBytes = static_cast<size_t>(seq);
				return r;
			};
		}

		inline std::shared_ptr<CameraModel::CameraMotion> MakeUsabilityTestRecord(CameraModel::Reason reason, double conf)
		{
			auto rec = std::make_shared<CameraModel::CameraMotion>();
			rec->pairFrom = 10;
			rec->pairTo = 11;
			rec->pairSeconds = 1.0 / 24.0;
			rec->valid = true;
			rec->confidence = conf;
			rec->reason = reason;
			rec->picture = CameraModel::Rect{ 0, 0, 320, 192 };
			rec->params.type = CameraModel::ModelType::Translation;
			rec->params.h[0] = 1.0; rec->params.h[1] = 0.0; rec->params.h[2] = 6.0;
			rec->params.h[3] = 0.0; rec->params.h[4] = 1.0; rec->params.h[5] = -2.0;
			rec->params.h[6] = 0.0; rec->params.h[7] = 0.0; rec->params.h[8] = 1.0;

			auto blk = std::make_shared<CameraModel::BlockData>();
			blk->gridW = 20;
			blk->gridH = 12;
			blk->blockSize = 16.0;
			const size_t n = static_cast<size_t>(blk->gridW) * static_cast<size_t>(blk->gridH);
			blk->label.assign(n, static_cast<uint8_t>(CameraModel::Label::Camera));
			blk->modelX.assign(n, 6.0f);
			blk->modelY.assign(n, -2.0f);
			blk->resX.assign(n, 0.0f);
			blk->resY.assign(n, 0.0f);
			blk->excluded.assign(n, 0u);
			blk->absThresholdPx = 0.75f;
			blk->relThreshold = 0.05f;
			rec->blocks = blk;
			return rec;
		}
	}

	TEST_CLASS(P2GroupAAuditFixTests)
	{
	public:
		// =================================================================================================
		// M1-05: Live switch to LatencyMode::Competitive while queueAheadCapacity = 3 > 0 must suppress
		// every motion producer, cut-veto raise, post-present slot matcher, and on-demand optical flow.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M105LiveCompetitiveSwitchOverridesPositiveQueueAheadCapacity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M105LiveCompetitiveSwitchOverridesPositiveQueueAheadCapacity)
		{
			using VpSkeleton::Admission::LatencyMode;

			// 1. VectorDemand::SynthesisRunsProducer with motionAheadFrames = 4, lowLatency = false:
			Assert::IsFalse(
				VectorDemand::SynthesisRunsProducer(true, true, true, true, true, 4, false, LatencyMode::Competitive),
				L"M1-05: Competitive must suppress SynthesisRunsProducer even when lowLatency == false and motionAheadFrames == 4");
			Assert::IsFalse(
				VectorDemand::SynthesisRunsProducer(true, true, true, true, true, 4, true, LatencyMode::Competitive),
				L"M1-05: Competitive must suppress SynthesisRunsProducer when lowLatency == true");
			// In-test negative controls: Standard with identical args and legacy 7-arg overload without LatencyMode.
			Assert::IsTrue(
				VectorDemand::SynthesisRunsProducer(true, true, true, true, true, 4, false, LatencyMode::Standard),
				L"Negative control: Standard with identical args must allow SynthesisRunsProducer");
			Assert::IsTrue(
				VectorDemand::SynthesisRunsProducer(true, true, true, true, true, 4, false),
				L"Negative control: legacy 7-arg SynthesisRunsProducer returns true when lowLatency == false");

			// 2. DecideForHost + VpMotion::MotionCutVetoWanted while queueAheadCapacity = 3 > 0:
			VectorDemand::Input vdIn;
			vdIn.enabled = true;
			vdIn.slotsRun = true;
			vdIn.lowLatency = false;
			vdIn.queueAheadCapacity = 3;
			vdIn.pairsExpected = true;
			vdIn.wants[static_cast<int>(VectorDemand::Consumer::SigmaDelta)] = true;
			vdIn.wants[static_cast<int>(VectorDemand::Consumer::TemporalDetail)] = true;
			vdIn.wants[static_cast<int>(VectorDemand::Consumer::CameraFit)] = true;

			vdIn.latencyMode = LatencyMode::Standard;
			const VectorDemand::Decision dStd = VectorDemand::DecideForHost(vdIn);
			Assert::IsTrue(dStd.mode == VectorDemand::Mode::Forward && dStd.producer,
				L"Negative control: Standard with queueAheadCapacity = 3 must run forward producer");

			vdIn.latencyMode = LatencyMode::Competitive;
			const VectorDemand::Decision dComp = VectorDemand::DecideForHost(vdIn);
			Assert::IsTrue(dComp.mode == VectorDemand::Mode::Off && dComp.reason == VectorDemand::Reason::LowLatency &&
				dComp.served == 0u && !dComp.producer && !dComp.estimate,
				L"M1-05: DecideForHost in Competitive must force Mode::Off with queueAheadCapacity = 3");

			// Test MotionCutVetoWanted against BOTH dComp and an active decision dStd so policyEngaged / d.producer cannot leak.
			Assert::IsFalse(
				VpMotion::MotionCutVetoWanted(dComp, true, true, 3, LatencyMode::Competitive),
				L"M1-05: MotionCutVetoWanted(dComp, true, true, 3, Competitive) must be false");
			Assert::IsFalse(
				VpMotion::MotionCutVetoWanted(dComp, true, false, 3, LatencyMode::Competitive),
				L"M1-05: MotionCutVetoWanted(dComp, true, false, 3, Competitive) must be false");
			Assert::IsFalse(
				VpMotion::MotionCutVetoWanted(dStd, true, true, 3, LatencyMode::Competitive),
				L"M1-05: MotionCutVetoWanted(dStd, true, true, 3, Competitive) must be false even if decision still had producer");
			Assert::IsFalse(
				VpMotion::MotionCutVetoWanted(dStd, true, false, 3, LatencyMode::Competitive),
				L"M1-05: MotionCutVetoWanted(dStd, true, false, 3, Competitive) must be false during live switch");
			// In-test negative controls: Games and Standard with queueAheadCapacity = 3.
			Assert::IsTrue(
				VpMotion::MotionCutVetoWanted(dComp, true, true, 3, LatencyMode::Games),
				L"Negative control: Games with queueAheadCapacity = 3 and policyEngaged = true must keep MotionCutVetoWanted");
			Assert::IsTrue(
				VpMotion::MotionCutVetoWanted(dStd, true, false, 3, LatencyMode::Standard),
				L"Negative control: Standard with queueAheadCapacity = 3 must keep MotionCutVetoWanted");

			// 3. VpMotion::LaneAhead::MatcherRunsForSlot (6-arg and 7-arg) with queueAheadCapacity = 3:
			Assert::IsFalse(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, true, 3, false, LatencyMode::Competitive),
				L"M1-05: 6-arg MatcherRunsForSlot(lowLatency=true, cap=3, Competitive) must be false");
			Assert::IsFalse(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, false, 3, false, LatencyMode::Competitive),
				L"M1-05: 6-arg MatcherRunsForSlot(lowLatency=false, cap=3, Competitive) must be false");
			Assert::IsFalse(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, true, true, 3, false, LatencyMode::Competitive),
				L"M1-05: 7-arg MatcherRunsForSlot(pairs=true, lowLatency=true, cap=3, Competitive) must be false");
			Assert::IsFalse(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, true, false, 3, false, LatencyMode::Competitive),
				L"M1-05: 7-arg MatcherRunsForSlot(pairs=true, lowLatency=false, cap=3, Competitive) must be false");
			// In-test negative controls: Games and Standard with queueAheadCapacity = 3.
			Assert::IsTrue(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, true, 3, false, LatencyMode::Games),
				L"Negative control: 6-arg MatcherRunsForSlot in Games with queueAheadCapacity = 3 must be true");
			Assert::IsTrue(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, true, true, 3, false, LatencyMode::Games),
				L"Negative control: 7-arg MatcherRunsForSlot in Games with queueAheadCapacity = 3 must be true");
			Assert::IsTrue(
				VpMotion::LaneAhead::MatcherRunsForSlot(true, true, false, 3, false, LatencyMode::Standard),
				L"Negative control: 6-arg MatcherRunsForSlot in Standard with queueAheadCapacity = 3 must be true");

			// 4. VpMotion::OnDemand::Wanted with Setting::On and queueAheadCapacity = 3:
			Assert::IsFalse(
				VpMotion::OnDemand::Wanted(VpMotion::OnDemand::Setting::On, true, 3, LatencyMode::Competitive),
				L"M1-05: OnDemand::Wanted(On, true, 3, Competitive) must be false");
			Assert::IsFalse(
				VpMotion::OnDemand::Wanted(VpMotion::OnDemand::Setting::On, false, 3, LatencyMode::Competitive),
				L"M1-05: OnDemand::Wanted(On, false, 3, Competitive) must be false");
			// In-test negative controls: Games and Standard with queueAheadCapacity = 3.
			Assert::IsTrue(
				VpMotion::OnDemand::Wanted(VpMotion::OnDemand::Setting::On, true, 3, LatencyMode::Games),
				L"Negative control: OnDemand::Wanted(On, true, 3, Games) must be true");
			Assert::IsTrue(
				VpMotion::OnDemand::Wanted(VpMotion::OnDemand::Setting::On, false, 3, LatencyMode::Standard),
				L"Negative control: OnDemand::Wanted(On, false, 3, Standard) must be true");
		}

		// =================================================================================================
		// M1-06: VpLongPair::SeededSearchPair forward-warps negated seeds onto frame B's grid so large
		// displacements (+20, -12) half-luma px (> kSearchRadius = 6) recover (-20, +12) at x_B.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M106SeededSearchPairForwardSplatsBackwardSeedAndPassesFbConsistency)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M106SeededSearchPairForwardSplatsBackwardSeedAndPassesFbConsistency)
		{
			using namespace P2GroupAAuditDetail;

			const int w = 128;
			const int h = 64;
			const int dxTrue = 20;
			const int dyTrue = -12;
			Assert::IsTrue(std::abs(dxTrue) > VpLongPair::kSearchRadius && std::abs(dyTrue) > VpLongPair::kSearchRadius,
				L"Displacement (+20, -12) must strictly exceed kSearchRadius = 6 px on both axes");

			// Static non-periodic background in [16, 96), disjoint foreground patch in [160, 248).
			std::vector<uint8_t> bg(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					bg[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = HashTexSample(x, y, 0xA511E9B3u, 16, 80);

			// Foreground patch at x_A = [16, 32) x [32, 48) in A, moving by (+20, -12) to disjoint x_B = [36, 52) x [20, 36) in B.
			const int ax0 = 16, ay0 = 32, pw = 16, ph = 16;
			const int bx0 = ax0 + dxTrue; // 36 (>= ax0 + pw = 32: 100% disjoint from x_A!)
			const int by0 = ay0 + dyTrue; // 20
			std::vector<uint8_t> frameA = bg;
			std::vector<uint8_t> frameB = bg;
			for (int py = 0; py < ph; ++py)
			{
				for (int px = 0; px < pw; ++px)
				{
					const uint8_t fg = HashTexSample(px, py, 0x5F3759DFu, 160, 88);
					frameA[static_cast<size_t>(ay0 + py) * static_cast<size_t>(w) + static_cast<size_t>(ax0 + px)] = fg;
					frameB[static_cast<size_t>(by0 + py) * static_cast<size_t>(w) + static_cast<size_t>(bx0 + px)] = fg;
				}
			}

			// HintField on frame A's 8x8 half-luma hint grid: (+20, -12) on x_A cells hx in [2..3], hy in [4..5], (0, 0) elsewhere.
			VpLongPair::HintField hint;
			hint.cellPx = 8;
			hint.gridW = w / hint.cellPx; // 16
			hint.gridH = h / hint.cellPx; // 8
			hint.vx.assign(static_cast<size_t>(hint.gridW) * static_cast<size_t>(hint.gridH), 0.0f);
			hint.vy.assign(hint.vx.size(), 0.0f);
			for (int hy = ay0 / hint.cellPx; hy < (ay0 + ph) / hint.cellPx; ++hy)
			{
				for (int hx = ax0 / hint.cellPx; hx < (ax0 + pw) / hint.cellPx; ++hx)
				{
					const size_t hi = static_cast<size_t>(hy) * static_cast<size_t>(hint.gridW) + static_cast<size_t>(hx);
					hint.vx[hi] = static_cast<float>(dxTrue);
					hint.vy[hi] = static_cast<float>(dyTrue);
				}
			}
			Assert::IsTrue(hint.Valid(), L"HintField must be valid");

			// 1. Run SeededSearchPair and verify backward recovery at x_B AND forward-backward consistency from x_A.
			VpLongPair::Field out;
			Assert::IsTrue(VpLongPair::SeededSearchPair(frameA.data(), frameB.data(), w, h, &hint, out),
				L"SeededSearchPair must succeed");

			// Interior 4x4 cells of x_A: cx_A in {5, 6}, cy_A in {9, 10} (8x8 window stays 100% inside [16,32)x[32,48)).
			// Corresponding destination cells on frame B's grid: cx_B = cx_A + 5 in {10, 11}, cy_B = cy_A - 3 in {6, 7}.
			for (int cyA = 9; cyA <= 10; ++cyA)
			{
				for (int cxA = 5; cxA <= 6; ++cxA)
				{
					const size_t ciA = static_cast<size_t>(cyA) * static_cast<size_t>(out.gridW) + static_cast<size_t>(cxA);
					const float fwdVx = VpLongPair::FromS105(out.forward[ciA * 2u]);
					const float fwdVy = VpLongPair::FromS105(out.forward[ciA * 2u + 1u]);
					const double fwdErr = std::hypot(static_cast<double>(fwdVx) - dxTrue, static_cast<double>(fwdVy) - dyTrue);
					Assert::IsTrue(fwdErr <= 0.25, L"Forward vector at x_A must match (+20, -12) within 0.25 px");

					const int cxB = cxA + dxTrue / VpLongPair::kGrid;
					const int cyB = cyA + dyTrue / VpLongPair::kGrid;
					const size_t ciB = static_cast<size_t>(cyB) * static_cast<size_t>(out.gridW) + static_cast<size_t>(cxB);
					const float bwdVx = VpLongPair::FromS105(out.backward[ciB * 2u]);
					const float bwdVy = VpLongPair::FromS105(out.backward[ciB * 2u + 1u]);
					const double bwdErr = std::hypot(static_cast<double>(bwdVx) - (-dxTrue), static_cast<double>(bwdVy) - (-dyTrue));
					Assert::IsTrue(bwdErr <= 0.25,
						L"M1-06: Backward vector at destination cell x_B on frame B's grid must recover (-20, +12) within 0.25 px");

					const double fbCycleErr = std::hypot(static_cast<double>(fwdVx + bwdVx), static_cast<double>(fwdVy + bwdVy));
					Assert::IsTrue(fbCycleErr < 0.5,
						L"M1-06: Forward-backward consistency |v_A->B(x_A) + v_B->A(x_A + v_A->B)| must be < 0.5 px");
				}
			}

			// 2. Mandatory in-test negative control: unpatched in-place negation on frame A's grid leaves seed == (0, 0) at x_B!
			std::vector<int16_t> inPlaceNegatedSeedOnAGrid;
			Assert::IsTrue(VpLongPair::ResampleHint(hint, w, h, inPlaceNegatedSeedOnAGrid));
			for (size_t i = 0; i < inPlaceNegatedSeedOnAGrid.size(); ++i)
				inPlaceNegatedSeedOnAGrid[i] = static_cast<int16_t>(-inPlaceNegatedSeedOnAGrid[i]);

			std::vector<int16_t> unpatchedBwdVec;
			std::vector<uint8_t> unpatchedBwdCost;
			VpLongPair::SearchDirection(frameB.data(), frameA.data(), w, h,
				inPlaceNegatedSeedOnAGrid, VpLongPair::kSearchRadius, unpatchedBwdVec, unpatchedBwdCost);

			for (int cyB = 6; cyB <= 7; ++cyB)
			{
				for (int cxB = 10; cxB <= 11; ++cxB)
				{
					const size_t ciB = static_cast<size_t>(cyB) * static_cast<size_t>(out.gridW) + static_cast<size_t>(cxB);
					Assert::AreEqual<int16_t>(0, inPlaceNegatedSeedOnAGrid[ciB * 2u],
						L"Negative control premise: in-place A-grid seed at disjoint x_B has vx == 0");
					Assert::AreEqual<int16_t>(0, inPlaceNegatedSeedOnAGrid[ciB * 2u + 1u],
						L"Negative control premise: in-place A-grid seed at disjoint x_B has vy == 0");
					const float badVx = VpLongPair::FromS105(unpatchedBwdVec[ciB * 2u]);
					const float badVy = VpLongPair::FromS105(unpatchedBwdVec[ciB * 2u + 1u]);
					const double badErr = std::hypot(static_cast<double>(badVx) - (-dxTrue), static_cast<double>(badVy) - (-dyTrue));
					Assert::IsTrue(badErr > 10.0,
						L"Negative control: unpatched in-place negation on A's grid must miss the +20 px actor at x_B (|err| > 10 px)");
				}
			}
		}

		// =================================================================================================
		// M1-07: LaneAheadSpareWork resolution-scaled unmeasured prior & async CPU submit poisoning guard.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M107LaneAheadSpareWorkResolutionScaledPriorAndGpuTimingGuard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M107LaneAheadSpareWorkResolutionScaledPriorAndGpuTimingGuard)
		{
			using namespace P2GroupAAuditDetail;
			using namespace VpMotion::LaneAhead;

			// 1. Resolution-scaled unmeasured prior: 0 px -> 0.0 ms, 1080p (~1.0 ms) vs 4K (~4.0 ms) exact 1:4 ratio.
			const double prior0 = LaneAheadSpareWork::PriorPairMsForPixels(0ull);
			const double prior1080 = LaneAheadSpareWork::PriorPairMsForPixels(1920ull * 1080ull);
			const double prior4k = LaneAheadSpareWork::PriorPairMsForPixels(3840ull * 2160ull);
			Assert::AreEqual(0.0, prior0, 1e-12, L"Negative control: 0 active pixels must report 0.0 ms prior");
			Assert::IsTrue(prior1080 >= 0.8 && prior1080 <= 1.25, L"1080p unmeasured prior must be ~1.0 ms");
			Assert::IsTrue(prior4k >= 3.6 && prior4k <= 5.0, L"4K unmeasured prior must be ~4.0 ms (> 3.5 ms tight 4K budget)");
			Assert::AreEqual(4.0, prior4k / prior1080, 1e-9, L"1080p vs 4K PriorPairMsForPixels must scale in exact 1:4 ratio");

			AheadRing ring0(1), ring1080(1), ring4k(1);
			FakeM107Engine eng0, eng1080, eng4k;
			eng1080.activeW = 1920; eng1080.activeH = 1080;
			eng4k.activeW = 3840;   eng4k.activeH = 2160;

			LaneAheadSpareWork work0(&eng0, OkP13Acquire(), 1u, ring0);
			LaneAheadSpareWork work1080(&eng1080, OkP13Acquire(), 1u, ring1080);
			LaneAheadSpareWork work4k(&eng4k, OkP13Acquire(), 1u, ring4k);
			SetWorkActivePixels(0, work0, 0u, 0u);
			SetWorkActivePixels(0, work1080, 1920u, 1080u);
			SetWorkActivePixels(0, work4k, 3840u, 2160u);

			Assert::IsTrue(work0.HasWork() && work1080.HasWork() && work4k.HasWork());
			Assert::AreEqual(0u, work1080.PairCost().Samples());
			Assert::AreEqual(0u, work4k.PairCost().Samples());
			Assert::AreEqual(0.0, work0.PredictMs(), 1e-12, L"Negative control: 0-pixel unmeasured work predicts 0.0 ms");
			Assert::AreEqual(prior1080, work1080.PredictMs(), 1e-9, L"1080p PredictMs() before samples must equal PriorPairMsForPixels");
			Assert::AreEqual(prior4k, work4k.PredictMs(), 1e-9, L"4K PredictMs() before samples must equal PriorPairMsForPixels");
			Assert::AreEqual(4.0, work4k.PredictMs() / work1080.PredictMs(), 1e-9, L"PredictMs() must scale 1:4 from 1080p to 4K");

			// Verify PostPresentSpare does NOT schedule 4K P3 + Slice past a tight 3.5 ms 4K budget!
			VpSkeleton::FunctionSpareWork sliceWork(300u, VpSkeleton::SpareClass::Slice, 5u);
			sliceWork.hasWork = []() { return true; };
			sliceWork.run = [](uint32_t) { return 1.5; };
			(void)sliceWork.Run(0u); // Seed sliceWork's measured cost to 1.5 ms
			Assert::AreEqual(1.5, sliceWork.PredictMs(), 1e-9);

			{
				VpSkeleton::PostPresentSpare spare4k;
				spare4k.Register(&work4k);
				spare4k.Register(&sliceWork);

				VpSkeleton::SpareSlotInput slotIn;
				slotIn.enabled = true;
				slotIn.frameKey = 1u;
				slotIn.budgetMs = 3.5;
				slotIn.sliceMs = 2.0;
				const VpSkeleton::SpareReport rep4k = spare4k.Run(slotIn);
				Assert::AreEqual(1u, rep4k.coreDeferred,
					L"M1-07: ~4.0 ms 4K P3 prior must defer P3 on a tight 3.5 ms 4K slot instead of overrunning P3 + Slice");
				Assert::AreEqual(0ull, work4k.Estimated(), L"Deferred 4K P3 must not execute past the 3.5 ms budget");

				// In-test negative control: 0-pixel unmeasured prior (0.0 ms) runs P3 unmeasured AND stacks Slice!
				VpSkeleton::PostPresentSpare spare0;
				spare0.Register(&work0);
				spare0.Register(&sliceWork);
				const VpSkeleton::SpareReport rep0 = spare0.Run(slotIn);
				Assert::AreEqual(1u, rep0.unmeasured, L"Negative control: 0.0 ms prior runs unmeasured");
				Assert::AreEqual(2u, rep0.ran, L"Negative control: 0.0 ms prior stacks P3 + Slice in the same 3.5 ms slot");
			}

			// 2. Async CPU submission (estimateIsGpuTimed = false, ms = 0.25) must NOT poison PairCost() with 0.25 ms!
			eng4k.render = 2u;
			eng4k.lastQueued = 4u;
			eng4k.estimateIsGpuTimed = false;
			eng4k.estimateReturnMs = 0.25;
			SetWorkGpuTimed(0, work4k, false);

			VpSkeleton::PostPresentSpare spareGpuGuard;
			spareGpuGuard.Register(&work4k);
			spareGpuGuard.Register(&sliceWork);
			{
				VpSkeleton::SpareSlotInput generousSlot;
				generousSlot.enabled = true;
				generousSlot.frameKey = 2u;
				generousSlot.budgetMs = 5.5;
				generousSlot.sliceMs = 2.0;
				const VpSkeleton::SpareReport repRun = spareGpuGuard.Run(generousSlot);
				Assert::IsTrue(repRun.ran >= 1u && work4k.Estimated() == 1ull,
					L"4K P3 must run when slot budget (5.5 ms) exceeds 4K prior (~4.0 ms)");
			}
			Assert::IsFalse(work4k.PairCost().Samples() > 0u && work4k.PairCost().PredictMs() < 1.0,
				L"M1-07: Async CPU submit duration (0.25 ms, estimateIsGpuTimed=false) must NEVER poison PairCost()");

			// Consume pair (3, 4) at render frame 3 and verify next frame still predicts conservative >= 4.0 ms GPU budget!
			int slotOut = -1;
			Assert::IsTrue(work4k.ConsumeAtRender(3u, 4u, eng4k.epoch, &slotOut));
			eng4k.render = 3u;
			eng4k.lastQueued = 5u;
			Assert::IsTrue(work4k.HasWork());
			Assert::IsTrue(work4k.PredictMs() >= 4.0 || std::fabs(work4k.PredictMs() - prior4k) < 1e-9,
				L"M1-07: After untimed CPU submit, PredictMs() must still report conservative GPU budget (>= 4.0 ms)");
			{
				VpSkeleton::SpareSlotInput tightNextSlot;
				tightNextSlot.enabled = true;
				tightNextSlot.frameKey = 3u;
				tightNextSlot.budgetMs = 3.5;
				tightNextSlot.sliceMs = 2.0;
				const VpSkeleton::SpareReport repNext = spareGpuGuard.Run(tightNextSlot);
				Assert::AreEqual(1u, repNext.coreDeferred,
					L"M1-07: Unpoisoned 4K P3 cost must continue preventing P3 + Slice overrun on a 3.5 ms 4K slot");
			}

			// Recording real GPU duration via NoteGpuPairMs(3.8) updates PairCost() and PredictMs() to 3.8 ms (exact single sample)!
			work4k.NoteGpuPairMs(3.8);
			Assert::AreEqual(1u, work4k.PairCost().Samples(), L"NoteGpuPairMs(3.8) must record exactly one GPU timing sample");
			Assert::AreEqual(3.8, work4k.PredictMs(), 1e-9, L"M1-07: NoteGpuPairMs(3.8) must set single-pair PredictMs() to 3.8 ms");

			// Subsequent unsampled / disjoint slot (estimateIsGpuTimed = false, ms = 0.25) must NOT re-note PairCost()
			// while charging the measured 3.8 ms EWMA (not 4.0 ms unmeasured prior or 0.25 ms submit time) against slot budget!
			Assert::IsTrue(work4k.HasWork());
			const double usedAfterGpuSample = work4k.Run(1u);
			Assert::AreEqual(1u, work4k.PairCost().Samples(), L"Unsampled slot after GPU sample must not re-feed stale or CPU samples into PairCost()");
			Assert::AreEqual(3.8, usedAfterGpuSample, 1e-9, L"Unsampled slot after GPU sample must charge measured 3.8 ms EWMA against slot budget");
		}

		// =================================================================================================
		// M2-08 (Part A): Long-wavelength marine swell (Lambda = 240 px = 15 blocks of 16 px, A = 5.0 px)
		// missed 100% by stride-1 curvature is excluded by 3-scale {1, 2, 4} curvature so Fitter recovers
		// the true rigid shoreline camera pan.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M208MultiScaleWaterSwellCurvatureAndShorelineCameraFitRecovery)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M208MultiScaleWaterSwellCurvatureAndShorelineCameraFitRecovery)
		{
			using namespace P2GroupAAuditDetail;
			using namespace CameraModel;

			const int gw = 80;
			const int gh = 45;
			const double blockSize = 16.0;
			const Rect pic{ 0, 0, gw * 16, gh * 16 }; // 1280x720
			const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			const double precPx = 0.25;
			const double camVx = 4.0;
			const double camVy = -1.5;
			const double swellDriftX = 6.5; // Onshore mean swell drift biasing majority ocean blocks away from camVx
			const double swellAmp = 5.0;    // Orbital amplitude A = 5.0 px
			const double lambdaPx = 240.0;  // 15 blocks of 16 px

			// Top 42% (rows 0..18) = rigid shoreline pan (camVx, camVy); bottom 58% (rows 19..44) = majority marine swell.
			const int oceanStartRow = 19;
			auto buildSwellFrame = [&](uint64_t fromSeq, double phaseRad, std::vector<float>& fx, std::vector<float>& fy)
			{
				fx.assign(nb, static_cast<float>(camVx));
				fy.assign(nb, static_cast<float>(camVy));
				for (int by = oceanStartRow; by < gh; ++by)
				{
					for (int bx = 0; bx < gw; ++bx)
					{
						const double xPx = (static_cast<double>(bx) + 0.5) * blockSize;
						const double theta = (2.0 * kPi * xPx / lambdaPx) + phaseRad;
						const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
						fx[idx] = static_cast<float>(camVx + swellDriftX + swellAmp * std::sin(theta));
						fy[idx] = static_cast<float>(camVy + swellAmp * std::cos(theta));
					}
				}
				(void)fromSeq;
			};

			std::vector<float> fx1, fy1, fx2, fy2;
			std::vector<float> trust(nb, 1.0f);
			buildSwellFrame(1u, 0.0, fx1, fy1);
			buildSwellFrame(2u, kPi, fx2, fy2);

			// 1. Analytical + empirical stride-1 negative control:
			//    |v(x) - 0.5*(v(x-16)+v(x+16))| = A*(1 - cos(2*pi/15)) ~= 0.4323 px < 3 * sigma_C (0.8385 px for 4-pt, 0.9186 px for 2-pt).
			const double kSigma4 = (std::sqrt(5.0) * 0.5) * precPx;
			const double kSigma2 = std::sqrt(1.5) * precPx;
			const double analyticalStride1 = swellAmp * (1.0 - std::cos(2.0 * kPi / 15.0));
			Assert::IsTrue(analyticalStride1 > 0.40 && analyticalStride1 < 0.46 && analyticalStride1 < 3.0 * kSigma4,
				L"Analytical stride-1 marine swell curvature (~0.43 px) must be strictly below 3 * sigma_C (~0.84 px)");

			int stride1DetectedOcean = 0;
			int interiorOceanCount = 0;
			for (int by = oceanStartRow + 1; by + 1 < gh; ++by)
			{
				for (int bx = 1; bx + 1 < gw; ++bx)
				{
					++interiorOceanCount;
					const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
					const double avgX = 0.25 * (fx1[b - 1] + fx1[b + 1] + fx1[b - gw] + fx1[b + gw]);
					const double avgY = 0.25 * (fy1[b - 1] + fy1[b + 1] + fy1[b - gw] + fy1[b + gw]);
					const double c4 = std::hypot(static_cast<double>(fx1[b]) - avgX, static_cast<double>(fy1[b]) - avgY);
					const double avgLRX = 0.5 * (fx1[b - 1] + fx1[b + 1]);
					const double avgLRY = 0.5 * (fy1[b - 1] + fy1[b + 1]);
					const double c2 = std::hypot(static_cast<double>(fx1[b]) - avgLRX, static_cast<double>(fy1[b]) - avgLRY);
					if (c4 > 3.0 * kSigma4 || c2 > 3.0 * kSigma2)
						++stride1DetectedOcean;
				}
			}
			Assert::IsTrue(interiorOceanCount > 1500);
			Assert::AreEqual(0, stride1DetectedOcean,
				L"Negative control: stride-1 curvature alone must miss 100% of interior Lambda=240 px marine swell blocks");

			// 2. ComputeWaterExclusionMask with 3-scale {1, 2, 4} curvature detects and excludes the swell sheet!
			PairInput in1;
			in1.pairFrom = 1u; in1.pairTo = 2u; in1.pairSeconds = 1.0 / 24.0;
			in1.gridW = gw; in1.gridH = gh; in1.blockSize = blockSize; in1.picture = pic;
			in1.precisionPx = precPx;
			in1.fwdX = fx1.data(); in1.fwdY = fy1.data(); in1.fwdTrust = trust.data();

			DynTextureExcludeConfig wCfg;
			DynTextureState wState;
			std::vector<uint8_t> mask1;
			const WaterExcludeStats ws1 = ComputeWaterExclusionMask(wCfg, in1, wState, precPx, mask1);
			int excludedOcean1 = 0;
			int excludedShore1 = 0;
			for (int by = 0; by < oceanStartRow - 4; ++by)
				for (int bx = 0; bx < gw; ++bx)
					excludedShore1 += mask1[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)];
			for (int by = oceanStartRow + 4; by < gh; ++by)
				for (int bx = 0; bx < gw; ++bx)
					excludedOcean1 += mask1[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)];

			const int deepOceanBlocks = (gh - (oceanStartRow + 4)) * gw;
			Assert::AreEqual(0, excludedShore1, L"Rigid shoreline interior must have 0 excluded blocks");
			Assert::IsTrue(ws1.excluded > 0 && excludedOcean1 >= static_cast<int>(0.85 * deepOceanBlocks),
				L"M2-08: 3-scale {1, 2, 4} ComputeWaterExclusionMask must exclude >= 85% of Lambda=240 px marine swell blocks");

			// 3. CameraModel::Fitter recovery of rigid shoreline pan vs waterBlockExclude = false negative control:
			PairInput in2 = in1;
			in2.pairFrom = 2u; in2.pairTo = 3u;
			in2.fwdX = fx2.data(); in2.fwdY = fy2.data();

			Config fitOffCfg;
			fitOffCfg.waterBlockExclude = false;
			Fitter fitterOff(fitOffCfg);
			(void)fitterOff.Fit(in1);
			const CameraMotion recOff = fitterOff.Fit(in2);
			double offDx = 0.0, offDy = 0.0;
			Displacement(recOff.params, 0.0, 0.0, &offDx, &offDy);
			const double errOff = std::hypot(offDx - camVx, offDy - camVy);
			Assert::IsTrue(!ReasonUsable(recOff.reason) || errOff > 3.0,
				L"Negative control: without waterBlockExclude, majority 58% marine swell biases or breaks the shoreline camera fit");

			Config fitOnCfg;
			fitOnCfg.waterBlockExclude = true;
			Fitter fitterOn(fitOnCfg);
			const CameraMotion recOn1 = fitterOn.Fit(in1);
			const CameraMotion recOn2 = fitterOn.Fit(in2);
			Assert::IsTrue(recOn1.valid && ReasonUsable(recOn1.reason), L"M2-08: Frame 1 fit with waterBlockExclude must be usable");
			Assert::IsTrue(recOn2.valid && ReasonUsable(recOn2.reason), L"M2-08: Frame 2 fit with waterBlockExclude must be usable");
			double onDx = 0.0, onDy = 0.0;
			Displacement(recOn2.params, 0.0, 0.0, &onDx, &onDy);
			const double errOn = std::hypot(onDx - camVx, onDy - camVy);
			Assert::IsTrue(errOn < 0.35,
				L"M2-08: Fitter with waterBlockExclude=true must recover true rigid shoreline pan (+4.0, -1.5) within < 0.35 px");
		}

		// =================================================================================================
		// M2-08 (Part B): Independent temporalIncoh scintillation, rigid pan/homography/6x5 object interior
		// zero-exclusion negative controls, and CameraSettings::ActiveProfileFit().
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M208IndependentTemporalScintillationRigidNegativesAndActiveProfileFit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M208IndependentTemporalScintillationRigidNegativesAndActiveProfileFit)
		{
			using namespace CameraModel;

			const int gw = 40;
			const int gh = 24;
			const double blockSize = 16.0;
			const Rect pic{ 0, 0, gw * 16, gh * 16 };
			const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
			const double precPx = 0.25;
			std::vector<float> trust(nb, 1.0f);
			DynTextureExcludeConfig wCfg;

			// 1. Temporal scintillation evaluated independently of single-frame candIncoh:
			//    A broad 14x10 uniform surge patch has 0 spatial curvature at all {1, 2, 4} scales on its inner 6x2 core
			//    (candIncoh == false on a single pair), yet flips from (+3, +4) to (+3, -4) across pair 1 -> pair 2.
			{
				Params camPan;
				camPan.type = ModelType::Translation;
				camPan.h[2] = 3.0;
				camPan.h[5] = -1.0;

				std::vector<float> p1x(nb, 3.0f), p1y(nb, -1.0f);
				std::vector<float> p2x(nb, 3.0f), p2y(nb, -1.0f);
				const int sx0 = 12, sy0 = 6, sw = 14, sh = 10;
				for (int by = sy0; by < sy0 + sh; ++by)
				{
					for (int bx = sx0; bx < sx0 + sw; ++bx)
					{
						const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
						p1x[idx] = 3.0f; p1y[idx] = 4.0f;
						p2x[idx] = 3.0f; p2y[idx] = -4.0f;
					}
				}

				PairInput pair1;
				pair1.pairFrom = 1u; pair1.pairTo = 2u; pair1.pairSeconds = 1.0 / 24.0;
				pair1.gridW = gw; pair1.gridH = gh; pair1.blockSize = blockSize; pair1.picture = pic;
				pair1.precisionPx = precPx;
				pair1.fwdX = p1x.data(); pair1.fwdY = p1y.data(); pair1.fwdTrust = trust.data();

				DynTextureState st;
				std::vector<uint8_t> mask1, mask2;
				(void)ComputeWaterExclusionMask(wCfg, pair1, st, precPx, mask1, &camPan);

				int coreExcluded1 = 0;
				for (int by = sy0 + 4; by < sy0 + sh - 4; ++by)
					for (int bx = sx0 + 4; bx < sx0 + sw - 4; ++bx)
						coreExcluded1 += mask1[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)];
				Assert::AreEqual(0, coreExcluded1,
					L"Premise: on single-frame pair 1 alone, inner 6x2 core has candIncoh == false (0 excluded)");

				RecordRawFieldForWaterExclusion(pair1, st);

				PairInput pair2 = pair1;
				pair2.pairFrom = 2u; pair2.pairTo = 3u;
				pair2.fwdX = p2x.data(); pair2.fwdY = p2y.data();
				(void)ComputeWaterExclusionMask(wCfg, pair2, st, precPx, mask2, &camPan);

				int coreExcluded2 = 0;
				int coreTotal = 0;
				for (int by = sy0 + 4; by < sy0 + sh - 4; ++by)
				{
					for (int bx = sx0 + 4; bx < sx0 + sw - 4; ++bx)
					{
						++coreTotal;
						coreExcluded2 += mask2[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)];
					}
				}
				Assert::AreEqual(coreTotal, coreExcluded2,
					L"M2-08: temporalIncoh must fire independently of single-frame candIncoh on the scintillating core");
			}

			// 2. Negative control A: rigid uniform pan AND 8-DOF perspective homography exclude 0 blocks!
			{
				Params hom;
				hom.type = ModelType::Homography;
				hom.h[0] = 1.008;  hom.h[1] = 0.003;  hom.h[2] = 5.5;
				hom.h[3] = -0.002; hom.h[4] = 0.994;  hom.h[5] = -2.0;
				hom.h[6] = 1.2e-5; hom.h[7] = -0.8e-5; hom.h[8] = 1.0;

				std::vector<float> hx(nb, 0.0f), hy(nb, 0.0f);
				for (int by = 0; by < gh; ++by)
				{
					for (int bx = 0; bx < gw; ++bx)
					{
						double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
						BlockCentre(bx, by, blockSize, pic, &x, &y);
						Displacement(hom, x, y, &dx, &dy);
						const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
						hx[idx] = static_cast<float>(dx);
						hy[idx] = static_cast<float>(dy);
					}
				}

				PairInput pH1;
				pH1.pairFrom = 10u; pH1.pairTo = 11u; pH1.pairSeconds = 1.0 / 24.0;
				pH1.gridW = gw; pH1.gridH = gh; pH1.blockSize = blockSize; pH1.picture = pic;
				pH1.precisionPx = precPx;
				pH1.fwdX = hx.data(); pH1.fwdY = hy.data(); pH1.fwdTrust = trust.data();

				DynTextureState stH;
				std::vector<uint8_t> mH1, mH2;
				const WaterExcludeStats sH1 = ComputeWaterExclusionMask(wCfg, pH1, stH, precPx, mH1, &hom);
				RecordRawFieldForWaterExclusion(pH1, stH);
				PairInput pH2 = pH1;
				pH2.pairFrom = 11u; pH2.pairTo = 12u;
				const WaterExcludeStats sH2 = ComputeWaterExclusionMask(wCfg, pH2, stH, precPx, mH2, &hom);
				Assert::AreEqual(0, sH1.excluded, L"Negative control: 8-DOF perspective homography must exclude 0 blocks (frame 1)");
				Assert::AreEqual(0, sH2.excluded, L"Negative control: 8-DOF perspective homography must exclude 0 blocks (frame 2)");
			}

			// 3. Negative control B: rigid 6x5 translating object (+16, 0 px/frame) excludes 0 interior (4x3) blocks!
			{
				Params staticCam;
				staticCam.type = ModelType::Translation;

				auto paintObject = [&](int ox0, int oy0, std::vector<float>& vx, std::vector<float>& vy)
				{
					vx.assign(nb, 0.0f);
					vy.assign(nb, 0.0f);
					for (int by = oy0; by < oy0 + 5; ++by)
						for (int bx = ox0; bx < ox0 + 6; ++bx)
							vx[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)] = 16.0f;
				};

				std::vector<float> ox1, oy1, ox2, oy2;
				paintObject(10, 8, ox1, oy1);
				paintObject(11, 8, ox2, oy2);

				PairInput pO1;
				pO1.pairFrom = 20u; pO1.pairTo = 21u; pO1.pairSeconds = 1.0 / 24.0;
				pO1.gridW = gw; pO1.gridH = gh; pO1.blockSize = blockSize; pO1.picture = pic;
				pO1.precisionPx = precPx;
				pO1.fwdX = ox1.data(); pO1.fwdY = oy1.data(); pO1.fwdTrust = trust.data();

				DynTextureState stO;
				std::vector<uint8_t> mO1, mO2;
				(void)ComputeWaterExclusionMask(wCfg, pO1, stO, precPx, mO1, &staticCam);
				RecordRawFieldForWaterExclusion(pO1, stO);

				PairInput pO2 = pO1;
				pO2.pairFrom = 21u; pO2.pairTo = 22u;
				pO2.fwdX = ox2.data(); pO2.fwdY = oy2.data();
				(void)ComputeWaterExclusionMask(wCfg, pO2, stO, precPx, mO2, &staticCam);

				int interiorExcluded1 = 0, interiorExcluded2 = 0;
				for (int by = 9; by <= 11; ++by)
				{
					for (int bx = 11; bx <= 14; ++bx)
						interiorExcluded1 += mO1[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)];
					for (int bx = 12; bx <= 15; ++bx)
						interiorExcluded2 += mO2[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)];
				}
				Assert::AreEqual(0, interiorExcluded1, L"Negative control: rigid 6x5 object interior must exclude 0 blocks on pair 1");
				Assert::AreEqual(0, interiorExcluded2, L"Negative control: rigid 6x5 object interior must exclude 0 blocks on pair 2");
			}

			// 4. Vpv::Camera::CameraSettings::ActiveProfileFit():
			{
				// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): default CameraSettings{} has model == true
				// (legacy switches false), while CameraSettings::AllOff() preserves the all-false invariant.
				const Vpv::Camera::CameraSettings allOff = Vpv::Camera::CameraSettings::AllOff();
				Assert::IsFalse(allOff.model || allOff.AnySet() || allOff.Fit().Any() || allOff.ActiveProfileFit().Any(),
					L"CameraSettings::AllOff() must preserve all-false invariant");

				const Vpv::Camera::CameraSettings def;
				Assert::IsTrue(def.model && !def.AnyLegacySet() && !def.Fit().Any(),
					L"Default CameraSettings{} has camera_model default on (owner 28 Dec 2026) and legacy switches off");
				Assert::IsTrue(def.ActiveProfileFit().waterExclude && def.ActiveProfileFit().dynTexture,
					L"Default CameraSettings{} with model=true enables profile-default fit switches");

				std::map<std::string, std::string> secOn;
				secOn["camera_model"] = "on";
				const Vpv::Camera::CameraSettings sOn = Vpv::Camera::ParseSection(&secOn);
				const Vpv::Camera::FitSwitches profOn = sOn.ActiveProfileFit();
				Assert::IsTrue(profOn.waterExclude && profOn.dynTexture,
					L"M2-08: ActiveProfileFit() must enable waterExclude and dynTexture when camera_model = on");

				Vpv::Camera::CameraSettings sOrig = sOn;
				sOrig.originalPathway = true;
				Assert::IsFalse(sOrig.ActiveProfileFit().Any(),
					L"Original pathway must force ActiveProfileFit() all-false");

				std::map<std::string, std::string> secOptOut;
				secOptOut["camera_model"] = "on";
				secOptOut["camera_fit_water_exclude"] = "off";
				const Vpv::Camera::CameraSettings sOptOut = Vpv::Camera::ParseSection(&secOptOut);
				const Vpv::Camera::FitSwitches profOptOut = sOptOut.ActiveProfileFit();
				Assert::IsFalse(profOptOut.waterExclude,
					L"M2-08: Explicit camera_fit_water_exclude: off must opt out of waterExclude in ActiveProfileFit()");
				Assert::IsTrue(profOptOut.dynTexture,
					L"M2-08: Opting out of waterExclude alone must keep dynTexture enabled in ActiveProfileFit()");
			}
		}

		// =================================================================================================
		// M2-09: Exhaustively iterate EVERY CameraModel::Reason (0 .. int(Reason::Disabled)) and pin
		// BuildMeasurementPlan acceptance/refusal 1:1 to CameraModel::ReasonUsable.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M209BuildMeasurementPlanExhaustiveReasonGateMatchesReasonUsable)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M209BuildMeasurementPlanExhaustiveReasonGateMatchesReasonUsable)
		{
			using namespace P2GroupAAuditDetail;
			using namespace CameraModel;

			MeasurementSwitches swGlobalOnly;
			swGlobalOnly.modelGlobal = true;

			MeasurementSwitches swFull;
			swFull.modelGlobal = true;
			swFull.guidedCandidate = true;
			swFull.narrowWindow = true;

			int acceptedCount = 0;
			int refusedCount = 0;
			for (int i = 0; i <= static_cast<int>(Reason::Disabled); ++i)
			{
				const Reason r = static_cast<Reason>(i);
				const bool expectedUsable = (r == Reason::Ok || r == Reason::PostCutSeeded || r == Reason::FlashBridged);
				Assert::AreEqual(expectedUsable, ReasonUsable(r), L"ReasonUsable set contract");

				const std::shared_ptr<CameraMotion> prev = MakeUsabilityTestRecord(r, 0.95);
				MeasurementInput mi;
				mi.prev = prev.get();
				mi.nextPairSeconds = 1.0 / 24.0;

				const MeasurementPlan planGlobal = BuildMeasurementPlan(swGlobalOnly, MeasurementConfig(), mi);
				const MeasurementPlan planFull = BuildMeasurementPlan(swFull, MeasurementConfig(), mi);
				const bool hasGlobalFallback = (planGlobal.fallbackReason != nullptr && planGlobal.fallbackReason[0] != '\0');
				const bool hasFullFallback = (planFull.fallbackReason != nullptr && planFull.fallbackReason[0] != '\0');

				if (expectedUsable)
				{
					++acceptedCount;
					Assert::IsFalse(hasGlobalFallback,
						L"M2-09: Usable reason (Ok / PostCutSeeded / FlashBridged) must pass the model usability gate with nullptr fallbackReason");
					Assert::IsTrue(planGlobal.useModelGlobal && planFull.useModelGlobal,
						L"M2-09: Usable reason must activate useModelGlobal");
					if (r == Reason::PostCutSeeded)
					{
						// PostCutSeeded passes the model gate (useModelGlobal == true) while keeping full per-block search on the first post-cut pair.
						Assert::IsTrue(planFull.hint.empty() && hasFullFallback,
							L"M2-09: PostCutSeeded preserves full per-block search on first post-cut pair while keeping useModelGlobal active");
					}
					else
					{
						Assert::IsFalse(hasFullFallback,
							L"M2-09: Ok and FlashBridged must have no fallbackReason for full per-block guidance");
						Assert::IsTrue(!planFull.hint.empty() && planFull.counters.narrowBlocks > 0u,
							L"M2-09: Ok and FlashBridged must activate narrow per-block hints");
					}
				}
				else
				{
					++refusedCount;
					Assert::IsTrue(planGlobal.fallbackReason != nullptr && hasGlobalFallback &&
						planFull.fallbackReason != nullptr && hasFullFallback,
						L"M2-09 negative control: Unusable reason must refuse guidance with non-null non-empty fallbackReason even at confidence=0.95");
					Assert::IsTrue(!planGlobal.useModelGlobal && !planFull.useModelGlobal &&
						planFull.hint.empty() && planFull.counters.narrowBlocks == 0u,
						L"M2-09 negative control: Unusable reason must emit zero modelGlobal or per-block narrow hints");
				}
			}
			Assert::AreEqual(3, acceptedCount, L"Exactly 3 usable reasons (Ok, PostCutSeeded, FlashBridged)");
			Assert::AreEqual(11, refusedCount, L"All 11 remaining Reason values must be refused");
		}

		// =================================================================================================
		// M3-09: High-saturation stadium touchline / LED perimeter board (90-code Cb/Cr step, flat luma)
		// under camSigmaPx = 0.45f: directional chord chroma sums use regularized sigmaCb/sigmaCr.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M309DirectionalChordChromaGradientRegularizationSuppressesTouchlineStreaks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M309DirectionalChordChromaGradientRegularizationSuppressesTouchlineStreaks)
		{
			using namespace P2GroupAAuditDetail;
			using namespace FastObjects;

			const int hw = 128;
			const int hh = 64;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const float stepNorm = 90.0f / 255.0f; // 90 8-bit chroma codes (~0.3529)
			const double grainSigma = 0.0025;

			// Flat luma everywhere; C-infinity smooth horizontal stadium touchline / LED perimeter board chroma step
			// of 90 codes across y = 33.5 half-px, under sub-pixel vertical camera jitter (+0.38 half-px = +0.76 src px)
			// within camSigmaPx = 0.45f.
			std::vector<float> yP(n, 0.50f), yC(n, 0.50f), yN(n, 0.50f);
			std::vector<float> cbP(n, 0.0f), cbC(n, 0.0f), cbN(n, 0.0f);
			std::vector<float> crP(n, 0.0f), crC(n, 0.0f), crN(n, 0.0f);

			auto evalTouchlineChroma = [&](double yHalf) -> float
			{
				return static_cast<float>(0.5 * static_cast<double>(stepNorm) * std::tanh((yHalf - 33.5) / 1.8));
			};

			const double jitterHalfPx = 0.38;
			for (int y = 0; y < hh; ++y)
			{
				const float c0 = evalTouchlineChroma(static_cast<double>(y));
				const float cJ = evalTouchlineChroma(static_cast<double>(y) - jitterHalfPx);
				for (int x = 0; x < hw; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x);
					cbP[idx] = c0; crP[idx] = -c0;
					cbC[idx] = cJ; crC[idx] = -cJ;
					cbN[idx] = c0; crN[idx] = -c0;
				}
			}

			CameraModel::Params ident;
			ident.type = CameraModel::ModelType::Translation;

			ResidualInput in;
			in.lumaPrev = yP.data(); in.lumaCur = yC.data(); in.lumaNext = yN.data();
			in.cbPrev = cbP.data();  in.cbCur = cbC.data();  in.cbNext = cbN.data();
			in.crPrev = crP.data();  in.crCur = crC.data();  in.crNext = crN.data();
			in.width = hw;
			in.height = hh;
			in.sourceScale = 2.0f;
			in.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
			in.camPrevToCur = ident;
			in.camCurToNext = ident;
			in.camPrevUsable = true;
			in.camNextUsable = true;
			in.camSigmaPx = 0.45;
			in.uniformGrainSigma = grainSigma;
			in.uniformChromaGrainSigma = grainSigma;

			Config cfg;
			cfg.enabled = true;
			cfg.enableChromaResidual = true;
			cfg.enableDirectionalStreakFilter = true;

			ResidualWorkspace ws;
			ResidualOutput out;
			Assert::IsTrue(RunFastObjectResidualStageA(0, cfg, in, ws, out), L"Stage A residual evaluation must succeed");
			Assert::IsTrue(out.chromaUsed, L"Chroma residual path must be active");

			// Verify 0 directional streak chord triggers, 0 active streak-seeded blobs, and 0 dirLineTrigMask across all cells!
			Assert::AreEqual(0u, out.dirStreakTriggeredCells,
				L"M3-09: Regularized directional chord chroma sums must produce 0 dirStreakTriggeredCells on touchline jitter");
			Assert::AreEqual(0u, out.blobCount,
				L"M3-09: Touchline / LED board camera jitter must produce 0 false directional streak blobs");
			for (size_t ci = 0; ci < ws.cells.size(); ++ci)
			{
				Assert::AreEqual<uint16_t>(0u, ws.cells[ci].dirLineTrigMask,
					L"M3-09: Every 4x4 cell must have dirLineTrigMask == 0 on jittered touchline");
			}

			// Analytical in-test negative control on the horizontal chord at y = 33, x = [56..59]:
			// Compare regularized chord dChi2 vs unregularized noise-only signedRes / sqrt(diffVar).
			const double streakSampleSigma = kSeedSigma / static_cast<double>(kCellSizeHalfPx);
			const double streakChi2Dof3 = Chi2Dof3ThresholdForSigma(streakSampleSigma);
			const double dirLineSeedChi2Dof3 = Chi2Dof3ThresholdForTail(
				BivariateSameSignTailRhoHalf(kSeedSigma) / static_cast<double>(kCombinedSubCellFilterTrials));
			const double sigmaQ = (1.0 / 255.0) * kInvSqrt12;
			const double diffVarNoiseOnly = 2.0 * (grainSigma * grainSigma) + 2.0 * (sigmaQ * sigmaQ);
			const double sigmaHInSamples = in.camSigmaPx / static_cast<double>(in.sourceScale);

			double regSumZCb = 0.0, regSumZCr = 0.0;
			double unregSumZCb = 0.0, unregSumZCr = 0.0;
			for (int x = 56; x < 60; ++x)
			{
				const size_t idx = static_cast<size_t>(33) * static_cast<size_t>(hw) + static_cast<size_t>(x);
				const double resCb = static_cast<double>(ws.signedResCb[idx]);
				const double resCr = static_cast<double>(ws.signedResCr[idx]);
				const double gradCb = static_cast<double>(ws.refGradCb[idx]);
				const double gradCr = static_cast<double>(ws.refGradCr[idx]);
				const double bilinCb = static_cast<double>(ws.bilinErrCb[idx]);
				const double bilinCr = static_cast<double>(ws.bilinErrCr[idx]);
				const double sigCb = std::sqrt(diffVarNoiseOnly + (sigmaHInSamples * gradCb) * (sigmaHInSamples * gradCb) + bilinCb * bilinCb);
				const double sigCr = std::sqrt(diffVarNoiseOnly + (sigmaHInSamples * gradCr) * (sigmaHInSamples * gradCr) + bilinCr * bilinCr);
				regSumZCb += resCb / sigCb;
				regSumZCr += resCr / sigCr;
				unregSumZCb += resCb / std::sqrt(diffVarNoiseOnly);
				unregSumZCr += resCr / std::sqrt(diffVarNoiseOnly);
			}
			const double dChi2Reg = 0.25 * (regSumZCb * regSumZCb + regSumZCr * regSumZCr);
			const double dChi2Unreg = 0.25 * (unregSumZCb * unregSumZCb + unregSumZCr * unregSumZCr);
			Assert::IsTrue(dChi2Reg < dirLineSeedChi2Dof3,
				L"Regularized chord dChi2 must stay below dirLineSeedChi2Dof3");
			Assert::IsTrue(dChi2Unreg > 10.0 * streakChi2Dof3 && dChi2Unreg > 10.0 * dirLineSeedChi2Dof3 && dChi2Unreg > 10.0 * dChi2Reg,
				L"Negative control: unregularized noise-only signedRes/sqrt(diffVar) inflates chord dChi2 by > 10x past streakChi2Dof3 and dirLineSeedChi2Dof3");
		}

		// =================================================================================================
		// M3-10: Fast translucent motion-blurred ball streak (radiusPx = 5, streakLenPx = 25 -> alpha = 0.40,
		// 60% background transmission) moving (+28.4, +6.2) px across high-contrast clutter.
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M310TranslucentMotionBlurredStreakRefineWithBackgroundSubtraction)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M310TranslucentMotionBlurredStreakRefineWithBackgroundSubtraction)
		{
			using namespace P2GroupAAuditDetail;
			using namespace FastObjects;

			const int w = 192;
			const int h = 128;
			const float radiusPx = 5.0f;
			const float streakLenPx = 25.0f;
			const float alpha = (2.0f * radiusPx) / streakLenPx; // 10 / 25 = 0.40 physical shutter opacity
			Assert::AreEqual(0.40f, alpha, 1e-6f);

			const float cxA = 64.0f;
			const float cyA = 56.0f;
			const float trueVx = 28.4f;
			const float trueVy = 6.2f;
			const float cxB = cxA + trueVx; // 92.4
			const float cyB = cyA + trueVy; // 62.2
			const float camPanX = 2.0f;
			const float angleRad = std::atan2(trueVy, trueVx);
			const float ux = std::cos(angleRad);
			const float uy = std::sin(angleRad);
			const float halfSeg = 0.5f * (streakLenPx - 2.0f * radiusPx); // 7.5 px capsule core half-segment

			// High-contrast periodic stadium crowd/advertising clutter background warped by camPanX = +2.0 px.
			auto evalWorldBg = [&](double wx, double wy) -> float
			{
				const double v = 0.48 + 0.36 * std::sin(wx * (2.0 * kPi / 22.0)) * std::cos(wy * (2.0 * kPi / 18.0));
				return static_cast<float>((std::max)(0.05, (std::min)(0.95, v)));
			};

			// Textured motion-blurred ball streak footprint with physical shutter opacity alpha = 0.40 (1 - alpha = 0.60 bg transmission).
			auto evalBallPattern = [&](double relX, double relY, float& outMaskWeight) -> float
			{
				const double s = relX * ux + relY * uy;
				const double n = -relX * uy + relY * ux;
				const double clampedS = (std::max)(static_cast<double>(-halfSeg), (std::min)(static_cast<double>(halfSeg), s));
				if (std::hypot(s - clampedS, n) > static_cast<double>(radiusPx))
				{
					outMaskWeight = 0.0f;
					return 0.0f;
				}
				outMaskWeight = alpha;
				const double panel = 0.62 + 0.28 * std::cos(s * 0.65) * std::sin(n * 0.85) + 0.14 * std::sin(s * 1.2);
				return static_cast<float>((std::max)(0.15, (std::min)(1.0, panel)));
			};

			std::vector<float> planeA(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
			std::vector<float> planeB(planeA.size(), 0.0f);
			for (int y = 0; y < h; ++y)
			{
				const double sy = static_cast<double>(y) + 0.5;
				for (int x = 0; x < w; ++x)
				{
					const double sx = static_cast<double>(x) + 0.5;
					const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x);

					const float bgA = evalWorldBg(sx, sy);
					float wA = 0.0f;
					const float fgA = evalBallPattern(sx - cxA, sy - cyA, wA);
					planeA[idx] = wA * fgA + (1.0f - wA) * bgA;

					const float bgB = evalWorldBg(sx - camPanX, sy);
					float wB = 0.0f;
					const float fgB = evalBallPattern(sx - cxB, sy - cyB, wB);
					planeB[idx] = wB * fgB + (1.0f - wB) * bgB;
				}
			}

			// Build compact 16x16 capsule support mask around (cxA, cyA), marking cells strictly interior to the capsule.
			CameraModel::Rect maskBox{
				static_cast<int>(std::floor(cxA - 12.0f)),
				static_cast<int>(std::floor(cyA - 6.0f)),
				static_cast<int>(std::ceil(cxA + 12.0f)),
				static_cast<int>(std::ceil(cyA + 6.0f))
			};
			uint64_t maskBits[4] = { 0ull, 0ull, 0ull, 0ull };
			MaskClear(maskBits);
			for (int my = 0; my < kMaskDim; ++my)
			{
				for (int mx = 0; mx < kMaskDim; ++mx)
				{
					bool allCornersIn = true;
					for (int cyC = 0; cyC <= 1; ++cyC)
					{
						for (int cxC = 0; cxC <= 1; ++cxC)
						{
							const double sx = maskBox.left + (static_cast<double>(mx) + 0.15 + 0.70 * cxC) *
								(static_cast<double>(maskBox.Width()) / kMaskDim);
							const double sy = maskBox.top + (static_cast<double>(my) + 0.15 + 0.70 * cyC) *
								(static_cast<double>(maskBox.Height()) / kMaskDim);
							const double relX = sx - cxA;
							const double relY = sy - cyA;
							const double s = relX * ux + relY * uy;
							const double n = -relX * uy + relY * ux;
							const double cs = (std::max)(static_cast<double>(-halfSeg), (std::min)(static_cast<double>(halfSeg), s));
							if (std::hypot(s - cs, n) > static_cast<double>(radiusPx) - 0.35)
								allCornersIn = false;
						}
					}
					if (allCornersIn)
						MaskSetBit(maskBits, mx, my);
				}
			}

			CameraModel::Params camAToB;
			camAToB.type = CameraModel::ModelType::Translation;
			camAToB.h[2] = static_cast<double>(camPanX);

			RefineInput rin;
			rin.lumaA = planeA.data();
			rin.lumaB = planeB.data();
			rin.width = w;
			rin.height = h;
			rin.planeScale = 1.0f;
			rin.camAToB = camAToB;
			rin.camUsable = true;
			rin.picture = CameraModel::Rect{ 0, 0, w, h };
			rin.cx = cxA;
			rin.cy = cyA;
			rin.predVx = 25.0f;
			rin.predVy = 3.0f;
			rin.radiusPx = radiusPx;
			rin.streakLenPx = streakLenPx;
			rin.streakAngleRad = angleRad;
			rin.searchRadiusPx = 7.0f;
			rin.maskBox = maskBox;
			for (int i = 0; i < 4; ++i)
				rin.maskBits[i] = maskBits[i];
			rin.hasMaskBits = true;

			// 1. Mandatory in-test negative control: camUsable = false (useBgSub = false) on the exact same frames!
			RefineInput negIn = rin;
			negIn.camUsable = false;
			RefineWorkspace wsNeg;
			RefineOutput outNeg;
			RefineFastObjectVector(negIn, wsNeg, outNeg);
			Assert::IsFalse(outNeg.usedBackgroundSub, L"Negative control must run with usedBackgroundSub == false");
			const double errNeg = std::hypot(static_cast<double>(outNeg.vx - trueVx), static_cast<double>(outNeg.vy - trueVy));
			Assert::IsTrue(errNeg > 4.0,
				L"Negative control: without background subtraction, 60% transmitted background clutter must bias ZNCC > 4 px");

			// 2. Positive M3-10 check: camUsable = true (useBgSub = true) cancels background clutter inside the streak!
			RefineWorkspace wsPos;
			RefineOutput outPos;
			RefineFastObjectVector(rin, wsPos, outPos);
			Assert::IsFalse(outPos.usedCentroidFallback, L"Translucent streak ZNCC must not fall back to centroid");
			Assert::IsTrue(outPos.usedBackgroundSub, L"M3-10: Disjoint fast streak with usable camera must set usedBackgroundSub == true");
			const double errPos = std::hypot(static_cast<double>(outPos.vx - trueVx), static_cast<double>(outPos.vy - trueVy));
			Assert::IsTrue(errPos < 0.6,
				L"M3-10: Background-subtracted sub-pixel ZNCC must recover (+28.4, +6.2) within < 0.6 px");
			Assert::IsTrue(outPos.bestZncc > 0.80f && errPos < 0.15 * errNeg,
				L"M3-10: Background-subtracted ZNCC must achieve high correlation (> 0.80) and > 6x lower error than camUsable=false");
		}

		// =================================================================================================
		// M4-10 (CPU Parity): TdV2ChromaEngine SC-12 lean luma-weight reuse:
		//   Part 1: K_luma = 2 (w_prev = 1/3, w_next = 1/3) -> K_chroma = 1 renormalizes to w_0 ~ 0.500
		//           (~1.50x stronger than un-renormalized 0.333 negative control at lumaActiveRefCount = 1).
		//   Part 2: Coded chroma gradient Huber floor across Yuv420, Yuv422, and Yuv444 prevents premature
		//           Huber clamping on isoluminant chroma edges vs flat-chroma negative control (< 0.60 codes).
		// =================================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(M410TdV2ChromaCpuLeanReuseActiveRefRenormAndSubsampledEdgeHuberFloor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M410TdV2ChromaCpuLeanReuseActiveRefRenormAndSubsampledEdgeHuberFloor)
		{
			using namespace TdV2;

			const int lumaW = 128;
			const int lumaH = 64;
			const int cellPx = 16;
			const int cw = lumaW / cellPx;
			const int ch = lumaH / cellPx;
			const int cW = lumaW / 2;
			const int cH = lumaH / 2;
			const size_t numCells = static_cast<size_t>(cw * ch);

			Config leanCfg = MakePreset(Preset::Reference, Mode::On);
			leanCfg.chromaReuseLumaWeights = true;
			leanCfg.enableLeanChromaLumaReuse = true;
			leanCfg.enablePerCornerHuber = true;
			leanCfg.enableAnchoredCarry = false;
			leanCfg.enableDpbDetailBankV2 = false;
			leanCfg.enableLongAnchor = false;

			const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			const RefRole twoRefRoles[kMaxBlendRefs] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::Carry, RefRole::Carry };

			// Part 1: K_luma = 2 -> K_chroma = 1 renormalization (curCbVal = 508.0 -> prevCbVal = 512.0, below 3.188 band-0 bound)
			{
				const double curCbVal = 508.0;
				const double prevCbVal = 512.0;
				const double trueDiffCb = prevCbVal - curCbVal;
				TdV2Plane curCb(cW, cH, curCbVal), curCr(cW, cH, 512.0);
				TdV2Plane prevCb(cW, cH, prevCbVal), prevCr(cW, cH, 512.0);

				std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> wTwo, wOne, largeDiag;
				for (int b = 0; b < 3; ++b)
				{
					for (size_t k = 0; k < kMaxBlendRefs; ++k)
					{
						wTwo[b][k].assign(numCells, (k < 2u) ? (1.0 / 3.0) : 0.0);
						wOne[b][k].assign(numCells, (k == 0u) ? (1.0 / 3.0) : 0.0);
						largeDiag[b][k].assign(numCells, 1000.0);
					}
				}

				ChromaProcessInput inPos{};
				inPos.seq = 100u;
				inPos.lumaW = lumaW;
				inPos.lumaH = lumaH;
				inPos.deliveredFormat = DeliveredChromaFormat::Yuv420;
				inPos.codedSubsampling = ChromaSubsampling::Yuv420;
				inPos.siting = SitingSpec::Left();
				inPos.activeRect = ActiveRect::Full(lumaW, lumaH);
				inPos.receivedCb = curCb;
				inPos.receivedCr = curCr;
				inPos.cleanCb = curCb;
				inPos.cleanCr = curCr;
				inPos.hasCleanSplit = true;
				inPos.prevPeak.cleanCb = &prevCb;
				inPos.prevPeak.cleanCr = &prevCr;
				inPos.prevPeak.lumaMotion = &stillMf;
				inPos.hasStepPrior = true;
				inPos.estimatedStepDelta = 64.0;
				inPos.lumaCellWeights = &wTwo;
				inPos.lumaCellDiagC = &largeDiag;
				inPos.lumaRefRoles = twoRefRoles;
				inPos.lumaActiveRefCount = 2;

				TdV2ChromaEngine eng(leanCfg);
				const ChromaProcessResult resPos = eng.ProcessFrame(inPos);
				const double wEffRenorm = resPos.codedDeltaCb.at(cW / 2, cH / 2) / trueDiffCb;

				ChromaProcessInput inNeg = inPos;
				inNeg.seq = 101u;
				inNeg.lumaCellWeights = &wOne;
				inNeg.lumaActiveRefCount = 1;
				eng.ResetAnchor();
				const ChromaProcessResult resNeg = eng.ProcessFrame(inNeg);
				const double wEffNoRenorm = resNeg.codedDeltaCb.at(cW / 2, cH / 2) / trueDiffCb;

				Assert::AreEqual(1.0 / 3.0, wEffNoRenorm, 0.02, L"Negative control: lumaActiveRefCount=1 keeps w ~ 0.333");
				Assert::AreEqual(0.50, wEffRenorm, 0.025, L"M4-10: K_luma=2 -> K_chroma=1 must renormalize w_0 to ~0.50");
				const double ratio = wEffRenorm / (std::max)(1e-9, wEffNoRenorm);
				Assert::IsTrue(ratio >= 1.44 && ratio <= 1.56, L"M4-10: Active-subset renorm must yield ~1.5x restoration ratio");
			}

			// Part 2: Isoluminant edge Huber floor across Yuv420, Yuv422, and Yuv444 vs flat-chroma negative control
			const ChromaSubsampling subs[3] = { ChromaSubsampling::Yuv420, ChromaSubsampling::Yuv422, ChromaSubsampling::Yuv444 };
			const DeliveredChromaFormat fmts[3] = { DeliveredChromaFormat::Yuv420, DeliveredChromaFormat::Yuv422, DeliveredChromaFormat::Yuv444 };
			std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> halfW, tinyDiag;
			for (int b = 0; b < 3; ++b)
			{
				for (size_t k = 0; k < kMaxBlendRefs; ++k)
				{
					halfW[b][k].assign(numCells, (k == 0u) ? 0.50 : 0.0);
					tinyDiag[b][k].assign(numCells, 0.01);
				}
			}
			for (int si = 0; si < 3; ++si)
			{
				const int sx = SubsampleX(subs[si]);
				const int sy = SubsampleY(subs[si]);
				const int pw = lumaW / sx;
				const int ph = lumaH / sy;
				const int pxProbe = pw / 2;
				const int pyProbe = ph / 2;
				TdV2Plane eCurCb(pw, ph, 512.0), eCurCr(pw, ph, 512.0);
				TdV2Plane ePrevCb(pw, ph, 512.0), ePrevCr(pw, ph, 512.0);
				for (int y = 0; y < ph; ++y)
				{
					const double ly = (static_cast<double>(y) - static_cast<double>(pyProbe)) * static_cast<double>(sy);
					const double dPrev = 180.0 * std::tanh(ly / 3.2);
					const double dCur = 180.0 * std::tanh((ly - 0.40) / 3.2);
					for (int x = 0; x < pw; ++x)
					{
						ePrevCb.at(x, y) = 512.0 + dPrev;
						ePrevCr.at(x, y) = 512.0 - dPrev;
						eCurCb.at(x, y) = 512.0 + dCur;
						eCurCr.at(x, y) = 512.0 - dCur;
					}
				}
				const double edgeDiff = ePrevCb.at(pxProbe, pyProbe) - eCurCb.at(pxProbe, pyProbe);

				ChromaProcessInput edgeIn{};
				edgeIn.seq = 200u + static_cast<uint64_t>(si) * 2u;
				edgeIn.lumaW = lumaW;
				edgeIn.lumaH = lumaH;
				edgeIn.deliveredFormat = fmts[si];
				edgeIn.codedSubsampling = subs[si];
				edgeIn.siting = SitingSpec::Left();
				edgeIn.activeRect = ActiveRect::Full(lumaW, lumaH);
				edgeIn.receivedCb = eCurCb;
				edgeIn.receivedCr = eCurCr;
				edgeIn.cleanCb = eCurCb;
				edgeIn.cleanCr = eCurCr;
				edgeIn.hasCleanSplit = true;
				edgeIn.prevPeak.cleanCb = &ePrevCb;
				edgeIn.prevPeak.cleanCr = &ePrevCr;
				edgeIn.prevPeak.lumaMotion = &stillMf;
				edgeIn.hasStepPrior = true;
				edgeIn.estimatedStepDelta = 64.0;
				edgeIn.lumaCellWeights = &halfW;
				edgeIn.lumaCellDiagC = &tinyDiag;
				edgeIn.lumaRefRoles = twoRefRoles;
				edgeIn.lumaActiveRefCount = 1;

				TdV2ChromaEngine eng(leanCfg);
				const ChromaProcessResult edgeRes = eng.ProcessFrame(edgeIn);
				const double absEdgeCb = std::fabs(edgeRes.codedDeltaCb.at(pxProbe, pyProbe));
				const double absEdgeCr = std::fabs(edgeRes.codedDeltaCr.at(pxProbe, pyProbe));

				TdV2Plane flatCurCb(pw, ph, 512.0 - edgeDiff), flatCurCr(pw, ph, 512.0 + edgeDiff);
				TdV2Plane flatPrevCb(pw, ph, 512.0), flatPrevCr(pw, ph, 512.0);
				ChromaProcessInput flatIn = edgeIn;
				flatIn.seq = edgeIn.seq + 1u;
				flatIn.receivedCb = flatCurCb;
				flatIn.receivedCr = flatCurCr;
				flatIn.cleanCb = flatCurCb;
				flatIn.cleanCr = flatCurCr;
				flatIn.prevPeak.cleanCb = &flatPrevCb;
				flatIn.prevPeak.cleanCr = &flatPrevCr;
				eng.ResetAnchor();
				const ChromaProcessResult flatRes = eng.ProcessFrame(flatIn);
				const double absFlatCb = std::fabs(flatRes.codedDeltaCb.at(pxProbe, pyProbe));
				const double absFlatCr = std::fabs(flatRes.codedDeltaCr.at(pxProbe, pyProbe));

				Assert::IsTrue(absFlatCb < 0.60 && absFlatCr < 0.60, L"Negative control: flat chroma with tiny diagC=0.01 must clamp < 0.60");
				Assert::IsTrue(absEdgeCb > 0.25 * std::fabs(edgeDiff) && absEdgeCr > 0.25 * std::fabs(edgeDiff),
					L"M4-10: Subsampling-aware chroma gradient floor must prevent premature Huber clamping across 4:2:0, 4:2:2, and 4:4:4");
				Assert::IsTrue(absEdgeCb > 5.0 * absFlatCb && absEdgeCr > 5.0 * absFlatCr,
					L"M4-10: Isoluminant edge delta must exceed flat-chroma tiny-diagC clamp by > 5x");
			}
		}
	};
}
