// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <CppUnitTest.h>

#include <VP-V/modules/input/queue_timing/IngressPulldownStep.h>
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionWarmup.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmup.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmupJob.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Batch2bTests
{
	uint16_t Code8ToQ6(double code8)
	{
		const double clamped = (std::max)(0.0, (std::min)(255.0, code8));
		const long v = std::lround(clamped * 256.0);
		return static_cast<uint16_t>((std::max)(0L, (std::min)(65535L, v)));
	}

	template <class PixelFn>
	VpUnit::SourceStats::Record BuildStatsRecord(uint32_t hw, uint32_t hh, PixelFn fn)
	{
		std::vector<uint16_t> half(static_cast<size_t>(hw) * static_cast<size_t>(hh), 0);
		for (uint32_t y = 0; y < hh; ++y)
			for (uint32_t x = 0; x < hw; ++x)
				half[static_cast<size_t>(y) * hw + x] = Code8ToQ6(fn(x, y));
		VpUnit::SourceStats::Accumulator acc;
		acc.Reset(hw, hh);
		acc.AddRows(half.data(), 0, hh);
		VpUnit::SourceStats::Record rec;
		acc.Finish(&rec);
		return rec;
	}

	// 320x180 half-plane (10x10 px per 32x18 grid cell) with 4-sided pillarbox + letterbox black bars
	// outside active cells [4, 28) x [2, 16) => active pixels [40, 280) x [20, 160) (58.3% area >= 50%).
	VpUnit::SourceStats::Record MakePillarLetterboxRecord(bool sceneB, int shiftCellX, int shiftCellY)
	{
		constexpr uint32_t kHW = 320;
		constexpr uint32_t kHH = 180;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			if (x < 40u || x >= 280u || y < 20u || y >= 160u)
				return 16.0;   // pure black pillarbox + letterbox bar
			const double gx = static_cast<double>(x) / 10.0 - static_cast<double>(shiftCellX);
			const double gy = static_cast<double>(y) / 10.0 - static_cast<double>(shiftCellY);
			if (!sceneB)
				return 130.0 + 40.0 * std::sin(0.70 * gx + 0.60 * gy);
			return 130.0 + 40.0 * std::sin(1.30 * gx - 1.10 * gy);
		});
	}

	// 320x180 half-plane with standard 2.39:1 cinema letterbox bars ([0, 320) x [23, 157), 74.4% area).
	VpUnit::SourceStats::Record MakeCinemaLetterboxRecord(bool sceneB)
	{
		constexpr uint32_t kHW = 320;
		constexpr uint32_t kHH = 180;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			if (y < 23u || y >= 157u)
				return 16.0;
			const double gx = static_cast<double>(x) / 10.0;
			const double gy = static_cast<double>(y) / 10.0;
			if (!sceneB)
				return 64.0 + 20.0 * std::sin(0.65 * gx + 0.55 * gy);
			return 190.0 + 20.0 * std::cos(1.25 * gx - 0.90 * gy);
		});
	}

	double BaseShotA(double gx, double gy)
	{
		return 16.0 + 140.0 * (0.50 + 0.22 * std::sin(0.65 * gx + 0.55 * gy) + 0.18 * std::cos(0.45 * gx - 0.80 * gy));
	}

	double BaseShotB(double gx, double gy)
	{
		return 16.0 + 140.0 * (0.50 + 0.22 * std::cos(1.15 * gx - 0.70 * gy) - 0.18 * std::sin(0.35 * gx + 1.05 * gy));
	}

	VpUnit::SourceStats::Record MakeFadeRecord(bool useB, double alpha)
	{
		constexpr uint32_t kHW = 160;
		constexpr uint32_t kHH = 90;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			const double gx = static_cast<double>(x) / 5.0;
			const double gy = static_cast<double>(y) / 5.0;
			const double base = useB ? BaseShotB(gx, gy) : BaseShotA(gx, gy);
			return 16.0 + alpha * (base - 16.0);
		});
	}

	VpUnit::SourceStats::Record MakeFlashSceneRecord(int kind)
	{
		// kind 0: Shot A ([40, 100]), kind 1: non-flat flash on Shot A ([160, 220]),
		// kind 2: Shot B ([40, 100]), kind 3: non-flat flash with unrelated structure ([170, 235]).
		constexpr uint32_t kHW = 160;
		constexpr uint32_t kHH = 90;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			const double gx = static_cast<double>(x) / 5.0;
			const double gy = static_cast<double>(y) / 5.0;
			if (kind == 2)
			{
				return 40.0
					+ 35.0 * (0.5 + 0.5 * std::cos(1.15 * gx - 0.70 * gy))
					+ 25.0 * (0.5 + 0.5 * std::sin(0.35 * gx + 1.05 * gy));
			}
			if (kind == 3)
			{
				return 170.0
					+ 35.0 * (0.5 + 0.5 * std::sin(1.40 * gx - 1.25 * gy))
					+ 30.0 * (0.5 + 0.5 * std::cos(0.95 * gx + 1.15 * gy));
			}
			const double shotA = 40.0
				+ 35.0 * (0.5 + 0.5 * std::sin(0.65 * gx + 0.55 * gy))
				+ 25.0 * (0.5 + 0.5 * std::cos(0.45 * gx - 0.80 * gy));
			return kind == 1 ? (shotA + 120.0) : shotA;
		});
	}

	VpUnit::SourceStats::Record MakeContrastLosingPanRecord(double shiftCells, double contrastScale)
	{
		// Contrast drops around mid-gray 120.0 (implied black = 120 >= kFadeMaxBlack 48), preserving spatial structure.
		constexpr uint32_t kHW = 160;
		constexpr uint32_t kHH = 90;
		return BuildStatsRecord(kHW, kHH, [=](uint32_t x, uint32_t y) -> double {
			const double gx = static_cast<double>(x) / 5.0 - shiftCells;
			const double gy = static_cast<double>(y) / 5.0;
			const double detail = 48.0 * std::sin(0.35 * gx + 0.25 * gy) + 20.0 * std::cos(0.55 * gx - 0.40 * gy);
			return 120.0 + contrastScale * detail;
		});
	}

	struct FakeRebaseSourceFrame
	{
		pl_fmt_t fmtY{};
		pl_fmt_t fmtUV{};
		pl_tex_t yTex{};
		pl_tex_t uvTex{};
		pl_frame src{};

		FakeRebaseSourceFrame()
		{
			fmtY.name = "r16";
			fmtUV.name = "rg16";
			yTex.params.w = 3840;
			yTex.params.h = 2160;
			yTex.params.format = &fmtY;
			uvTex.params.w = 1920;
			uvTex.params.h = 1080;
			uvTex.params.format = &fmtUV;

			src.num_planes = 2;
			src.planes[0].texture = &yTex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = &uvTex;
			src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_BT_709;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.color.primaries = PL_COLOR_PRIM_BT_709;
			src.color.transfer = PL_COLOR_TRC_BT_1886;
		}
	};

	SourceResolutionMonitor::Snapshot MakeUpscaleSnap(double ratio, double conf, uint64_t moments,
		uint64_t frames, uint64_t analysedSeq, bool frameBlack = false)
	{
		SourceResolutionMonitor::Snapshot s;
		s.reading = true;
		s.nativeWidth = 3840;
		s.nativeHeight = 2160;
		s.declaredRatio = ratio;
		s.liveRatio = ratio;
		s.frameRatio = ratio;
		s.confidence = conf;
		s.moments = moments;
		s.cuts = moments;
		s.momentSpan = 0.05;
		s.frames = frames;
		s.analysedSequence = analysedSeq;
		s.frameBlack = frameBlack;
		s.frameBlank = frameBlack;
		return s;
	}

	Pulldown::Detector LockDetector24In60()
	{
		// Standard 3:2 pulldown pattern at 60 Hz ("NRRNR": 2 unique film frames per 5-frame cycle).
		Pulldown::Detector det;
		const bool cycle[5] = { false, true, true, false, true };
		for (int i = 0; i < 600; ++i)
		{
			const Pulldown::Decision d = det.Next(cycle[i % 5], false, 60.0);
			if (d.locked && (i % 5) == 4)
				break;
		}
		return det;
	}

	SourceResolution::FrameReading MakeTrackerReading(double ratio, double baseLevel, int shotSeed, int frameIndex = 0)
	{
		SourceResolution::FrameReading f;
		f.tiles = 8;
		f.informativeTiles = 8;
		f.ratio = ratio;
		f.ratioH = ratio;
		f.ratioV = ratio;
		f.mean = baseLevel;
		f.signature = baseLevel + 0.01 * static_cast<double>(shotSeed) + 0.0005 * static_cast<double>(frameIndex);
		f.contrast = 0.4;
		f.blackLevel = 64.0 / 1023.0;
		f.noiseLevel = 2.0 / 1023.0;
		f.pattern.resize(32);
		f.patternFlat.assign(32, 0);
		for (int i = 0; i < 32; ++i)
		{
			const double phase = static_cast<double>(i) * (0.4 + 0.37 * static_cast<double>(shotSeed)) + static_cast<double>(shotSeed) * 1.7;
			f.pattern[static_cast<size_t>(i)] = (std::max)(0.1, (std::min)(0.9, baseLevel + 0.25 * std::sin(phase)));
		}
		f.distribution.assign(16, 0.0);
		const size_t bin = static_cast<size_t>((shotSeed * 3 + 2) % 14);
		f.distribution[bin] = 0.6;
		f.distribution[bin + 1] = 0.4;
		return f;
	}

	void FillLetterboxFlowField(
		int gridW,
		int gridH,
		const int activeRect[4],
		int16_t activeVxRaw,
		int16_t activeVyRaw,
		std::vector<int16_t>& vectors,
		std::vector<uint8_t>& costs)
	{
		const size_t cells = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
		vectors.assign(cells * 2, 0);
		costs.assign(cells, 200);
		for (int y = 0; y < gridH; ++y)
		{
			for (int x = 0; x < gridW; ++x)
			{
				const size_t i = static_cast<size_t>(y) * static_cast<size_t>(gridW) + static_cast<size_t>(x);
				const bool inActive = x >= activeRect[0] && x < activeRect[2] && y >= activeRect[1] && y < activeRect[3];
				if (!inActive)
				{
					vectors[i * 2] = 0;
					vectors[i * 2 + 1] = 0;
					costs[i] = 1;
				}
				else if (((x + y) & 1) == 0)
				{
					// Textured panning active picture cells (half of active area): low cost.
					vectors[i * 2] = activeVxRaw;
					vectors[i * 2 + 1] = activeVyRaw;
					costs[i] = 10;
				}
				else
				{
					// Low-texture active sky/shadow cells (other half of active area): high cost.
					vectors[i * 2] = activeVxRaw;
					vectors[i * 2 + 1] = activeVyRaw;
					costs[i] = 80;
				}
			}
		}
	}

	TEST_CLASS(Batch2bRegressionTests)
	{
	public:
		// Must-Fix #2 (SID-23): 2.0 s is the visible hold limit — NEVER a trigger to bypass and compile shaders
		// on the render thread. After 2.0 s, stay on the current path with a visible notice until the worker
		// finishes, and only allow on-demand compile when the worker actually failed.
		TEST_METHOD(Batch2b_SID23_WarmupExceedingTwoSecondsStaysOnCurrentPathWithNoticeNeverCompilesOnRenderThread)
		{
			Assert::AreEqual(2.0, VpRebaseWarmup::Gate::kVisibleHoldSeconds, 1e-9,
				L"SID-23: Visible pre-warm hold threshold must be 2.0 s.");
			Assert::AreEqual(VpMotionWarmup::Gate::kTimeoutSeconds, VpRebaseWarmup::Gate::kTimeoutSeconds, 1e-9,
				L"SID-23: Per-attempt timeout must stay aligned with MotionWarmup::Gate (45 s).");
			Assert::AreEqual(VpMotionWarmup::Gate::kHoldBudgetSeconds, VpRebaseWarmup::Gate::kHoldBudgetSeconds, 1e-9,
				L"SID-23: Hold budget must stay aligned with MotionWarmup::Gate (135 s).");

			VpRebaseWarmup::Gate gate;
			// t = 0.0 s: initial submit, held silently within 2.0 s visible hold.
			const VpRebaseWarmup::Step s0 = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Missing, 0.0);
			Assert::IsFalse(s0.allow, L"SID-23: must hold on current path at t = 0.0 s.");
			Assert::IsFalse(s0.bypass, L"SID-23: must not bypass at t = 0.0 s.");
			Assert::IsFalse(s0.visibleNotice, L"SID-23: no >2 s visible notice at t = 0.0 s.");
			Assert::IsTrue(s0.submit);

			// t = 1.5 s: still inside 2.0 s hold.
			const VpRebaseWarmup::Step s1 = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Pending, 1.5);
			Assert::IsFalse(s1.allow);
			Assert::IsFalse(s1.bypass);
			Assert::IsFalse(s1.visibleNotice);

			// t = 2.4 s (past 2.0 s cold compile time): MUST STAY HELD (allow == false, bypass == false)
			// with visibleNotice == true and visible status + log — NEVER compile on render thread!
			const VpRebaseWarmup::Step s2 = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Pending, 2.4);
			Assert::IsFalse(s2.allow,
				L"SID-23: after 2.0 s while worker is Pending, MUST stay on current path (NO render-thread compile!).");
			Assert::IsFalse(s2.bypass, L"SID-23: must NOT bypass to on-demand compile at 2.4 s.");
			Assert::IsTrue(s2.visibleNotice, L"SID-23: must emit visible notice after 2.0 s.");
			Assert::IsTrue(s2.pending, L"SID-23: background worker is still pending.");
			Assert::IsFalse(s2.status.empty(), L"SID-23: visible notice must populate status text.");
			Assert::IsTrue(s2.status.find("on demand") == std::string::npos,
				L"SID-23: post-2s notice must NOT claim on-demand render-thread compilation.");
			Assert::IsFalse(s2.log.empty(), L"SID-23: first >2 s frame logs the visible notice once.");

			// t = 2.8 s: still held, notice stays visible in status, log not spammed.
			const VpRebaseWarmup::Step s3 = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Pending, 2.8);
			Assert::IsFalse(s3.allow);
			Assert::IsFalse(s3.bypass);
			Assert::IsTrue(s3.visibleNotice);
			Assert::IsTrue(s3.log.empty(), L"SID-23: >2 s notice is logged once per epoch.");

			// Continuous ticks through t = 50.0 s (> kTimeoutSeconds) and t = 150.0 s (> kHoldBudgetSeconds)
			// without exceeding kEpochGraceSeconds (10 s) between frames: while Status::Pending (worker actively
			// compiling), MUST STILL stay on current path with visibleNotice == true and NEVER bypass onto render thread!
			for (double t = 5.0; t <= 150.0; t += 5.0)
			{
				const VpRebaseWarmup::Step st = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Pending, t);
				Assert::IsFalse(st.allow, L"SID-23: slow Pending (even past 45 s / 135 s) must NEVER compile on render thread.");
				Assert::IsFalse(st.bypass);
				Assert::IsFalse(st.failed);
				Assert::IsTrue(st.pending);
				Assert::IsTrue(st.visibleNotice, L"SID-23: visible notice must stay active throughout >2 s Pending hold.");
				Assert::IsTrue(st.log.empty(), L"SID-23: >2 s notice is logged once per epoch.");
			}

			// t = 155.0 s: worker finishes (Status::Ready) -> releases cleanly (allow == true, bypass == false).
			const VpRebaseWarmup::Step sReady = gate.Evaluate(true, "keyA", "1920x1080", VpRebaseWarmup::Status::Ready, 155.0);
			Assert::IsTrue(sReady.allow, L"SID-23: once worker finishes, re-base is allowed.");
			Assert::IsFalse(sReady.bypass, L"SID-23: Ready release is warm, not a bypass.");
			Assert::IsFalse(sReady.visibleNotice);
			Assert::IsTrue(sReady.status.empty());

			// Negative control: when the background worker actually FAILS 3 times, on-demand compile IS allowed.
			VpRebaseWarmup::Gate failGate;
			(void)failGate.Evaluate(true, "kFail", "1920x1080", VpRebaseWarmup::Status::Missing, 0.0);
			Assert::IsFalse(failGate.Evaluate(true, "kFail", "1920x1080", VpRebaseWarmup::Status::Failed, 1.0).allow);
			Assert::IsFalse(failGate.Evaluate(true, "kFail", "1920x1080", VpRebaseWarmup::Status::Failed, 6.5).allow);
			const VpRebaseWarmup::Step failedOut = failGate.Evaluate(true, "kFail", "1920x1080", VpRebaseWarmup::Status::Failed, 17.0);
			Assert::IsTrue(failedOut.allow && failedOut.bypass,
				L"Negative control: after 3 real worker failures, on-demand compile must be allowed visibly.");
		}

		// Must-Fix #3 (F35): No hard switches mid-shot (warm-up release after cut, settings revision change,
		// delayed reactive trigger / queue dip, and non-event factor-in-force change).
		TEST_METHOD(Batch2b_F35_WarmupReleaseAndDelayedTriggersCrossfadeAndSourceSigIgnoresRevision)
		{
			// 1. Route 1: cut-armed change (fade=0) held by warm-up MUST land via crossfade on release, never hard-switch.
			{
				SourceResolutionMonitor::Monitor mon;
				mon.SetEngageTiming(20.0, 1.5, 0.25);
				mon.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 3, 10, 10), 10);
				std::string why;
				double fx = 1.0, fy = 1.0;
				mon.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.0, 10);
				Assert::AreEqual(1.0, fx, 1e-12);

				// Look-ahead verified cut on frame 11: arms a fade=0 switch on frame 11.
				SourceResolutionMonitor::Monitor::AheadState agree;
				agree.eventSequence = 11;
				agree.targetSequence = 12;
				agree.ready = true;
				agree.informative = true;
				agree.ratio = 0.5;
				mon.SetAheadForTest(agree, 12);
				mon.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.5, 11);
				Assert::AreEqual(0.5, fx, 1e-12);
				// Positive control: on the exact unheld cut frame 11 itself, duration is 0.0 (hidden on cut).
				Assert::AreEqual(0.0, mon.AutoTransition(1.5).duration, 1e-12,
					L"Control: unheld exact-cut frame 11 starts with fade=0.");

				// Now warm-up holds frame 11..frame 60 (t = 1.5 s through t = 3.5 s) on native (1.0, 1.0):
				mon.DeferTransitionWhileHeld(1.0, 1.0, 1.5);
				mon.DeferTransitionWhileHeld(1.0, 1.0, 3.5);

				// Warm-up releases on frame 61 at t = 3.54 s: MUST crossfade (NEVER hard-switch)!
				const SourceResolutionMonitor::Monitor::Transition tr = mon.AutoTransition(3.54);
				Assert::IsTrue(tr.Active(),
					L"F35 Route 1: cut-armed change released after warm-up hold MUST be an active crossfade.");
				Assert::AreEqual(1.5, tr.duration, 1e-9,
					L"F35 Route 1: warm-up hold must upgrade fade=0 cut switch to CrossfadeSeconds (1.5 s).");
				Assert::AreEqual(1.0, tr.fromX, 1e-9);
				Assert::AreEqual(0.5, tr.toX, 1e-9);
				Assert::IsTrue(tr.weight > 0.0 && tr.weight < 0.2,
					L"F35 Route 1: crossfade must start near 0 weight on release frame, not jump to 1.0.");
			}

			// 2. Route 2: VisitSourceSignature / MakeSourceSignature MUST ignore unrelated settings revision,
			//    while remaining sensitive to kernel and source plane dimensions.
			{
				FakeRebaseSourceFrame a;
				FakeRebaseSourceFrame diffSize;
				diffSize.yTex.params.w = 1920;

				const unsigned long long sigRev1 = VpRebaseWarmup::MakeSourceSignature(1ull, a.src, -1);
				const unsigned long long sigRev99 = VpRebaseWarmup::MakeSourceSignature(99ull, a.src, -1);
				Assert::AreNotEqual(0ull, sigRev1);
				Assert::AreEqual(sigRev1, sigRev99,
					L"F35 Route 2: unrelated settings/LUT revision must NOT change sourceSignature (no mid-shot drop).");
				Assert::AreNotEqual(sigRev1, VpRebaseWarmup::MakeSourceSignature(1ull, a.src, 2),
					L"Negative control: kernel change MUST still change sourceSignature.");
				Assert::AreNotEqual(sigRev1, VpRebaseWarmup::MakeSourceSignature(1ull, diffSize.src, -1),
					L"Negative control: source plane size change MUST still change sourceSignature.");
			}

			// 3. Routes 3 & 5: delayed reactive cut/black (e.g. short queue dip or frame-bound lag where
			//    s.analysedSequence < renderSequence) MUST crossfade instead of hard-switching mid-shot.
			{
				SourceResolutionMonitor::Monitor mon;
				mon.SetEngageTiming(20.0, 1.5, 0.25);
				mon.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 3, 10, 10, false), 10);
				std::string why;
				double fx = 1.0, fy = 1.0;
				mon.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.0, 14);
				Assert::AreEqual(1.0, fx, 1e-12);

				// Delayed snapshot from seq 11 (cut / black observed 4 frames ago) evaluated on renderSequence 15:
				mon.InjectResultForTest(MakeUpscaleSnap(0.5, 0.95, 4, 11, 11, true), 11);
				mon.AutoFactors(3840, 2160, 0.8, why, fx, fy, 1.2, 15);
				Assert::AreEqual(0.5, fx, 1e-12);
				const SourceResolutionMonitor::Monitor::Transition tr = mon.AutoTransition(1.2);
				Assert::IsTrue(tr.Active(),
					L"F35 Routes 3 & 5: delayed reactive trigger off event frame MUST crossfade.");
				Assert::AreEqual(1.5, tr.duration, 1e-9,
					L"F35 Routes 3 & 5: delayed reactive trigger must use CrossfadeSeconds, not 0.0 hard switch.");
			}

			// 4. Routes 6, 7, 8: unified rule on non-event factor-in-force change (e.g. pause/temporal/slot exit).
			{
				SourceResolutionMonitor::Monitor mon;
				mon.SetEngageTiming(20.0, 1.5, 0.25);
				mon.EnsureCrossfadeOnFactorChange(1.0, 1.0, 0.5, 0.5, 5.0, 42);
				const SourceResolutionMonitor::Monitor::Transition tr = mon.AutoTransition(5.15);
				Assert::IsTrue(tr.Active(),
					L"F35 Routes 6-8: factor-in-force change off event frame must trigger crossfade.");
				Assert::AreEqual(1.5, tr.duration, 1e-9);
				Assert::AreEqual(1.0, tr.fromX, 1e-9);
				Assert::AreEqual(0.5, tr.toX, 1e-9);
			}
		}

		// S5 (F96): While re-based, adopt a new kernel on the next cut (never mid-shot), and when
		// rebase_kernel_match is turned OFF, transition out immediately by crossfade.
		TEST_METHOD(Batch2b_F96_KernelSwitchAdoptsOnCutAndCrossfadesOutWhenDisabled)
		{
			// 1. Re-based + setting ON + mid-shot (onCut == false): keep current kernel, no mid-shot switch.
			const VpRebaseWarmup::KernelSwitchDecision midShot =
				VpRebaseWarmup::EvaluateKernelSwitch(/*rebaseActiveNow=*/true, /*kernelMatchEnabled=*/true,
					/*currentKernel=*/-1, /*identifiedKernel=*/2, /*onCut=*/false);
			Assert::IsFalse(midShot.adopt, L"F96: newly identified kernel while re-based must wait for cut.");
			Assert::AreEqual(-1, midShot.targetKernel);
			Assert::IsFalse(midShot.crossfadeOut);

			// 2. Re-based + setting ON + on cut (onCut == true): adopt new kernel cleanly on the cut.
			const VpRebaseWarmup::KernelSwitchDecision onCut =
				VpRebaseWarmup::EvaluateKernelSwitch(true, true, -1, 2, true);
			Assert::IsTrue(onCut.adopt, L"F96: newly identified kernel must be adopted on the next cut.");
			Assert::AreEqual(2, onCut.targetKernel);
			Assert::IsFalse(onCut.crossfadeOut);

			// 3. Re-based + setting turned OFF mid-shot: adopt polar (-1) at once by crossfade!
			const VpRebaseWarmup::KernelSwitchDecision turnedOff =
				VpRebaseWarmup::EvaluateKernelSwitch(true, false, 2, 2, false);
			Assert::IsTrue(turnedOff.adopt, L"F96: turning rebase_kernel_match off while re-based must act at once.");
			Assert::AreEqual(-1, turnedOff.targetKernel);
			Assert::IsTrue(turnedOff.crossfadeOut, L"F96: turning setting off while re-based must crossfade out.");

			// 3b. Verify the kernel-off crossfade stays at active factor 0.5 -> 0.5 (previous kernel -> polar -1)
			//     and NEVER snaps `from` to native 1.0!
			{
				SourceResolutionMonitor::Monitor mon;
				mon.SetEngageTiming(20.0, 1.5, 0.25);
				mon.StartCrossfade(0.5, 0.5, 0.5, 0.5, 10.0);
				const SourceResolutionMonitor::Monitor::Transition tStart = mon.AutoTransition(10.0);
				Assert::IsTrue(tStart.Active(), L"F96: kernel-off crossfade must be active at t=0.");
				Assert::AreEqual(0.0, tStart.weight, 1e-9, L"F96: weight must start at 0.0 (100% previous kernel).");
				Assert::AreEqual(0.5, tStart.fromX, 1e-9, L"F96: fromX must stay 0.5 (never snap to native 1.0).");
				Assert::AreEqual(0.5, tStart.fromY, 1e-9, L"F96: fromY must stay 0.5 (never snap to native 1.0).");
				Assert::AreEqual(0.5, tStart.toX, 1e-9);
				Assert::AreEqual(0.5, tStart.toY, 1e-9);
				const SourceResolutionMonitor::Monitor::Transition tMid = mon.AutoTransition(10.75);
				Assert::IsTrue(tMid.Active());
				Assert::AreEqual(0.5, tMid.weight, 1e-9);
				Assert::AreEqual(0.5, tMid.fromY, 1e-9);
				const SourceResolutionMonitor::Monitor::Transition tEnd = mon.AutoTransition(11.6);
				Assert::IsFalse(tEnd.Active(), L"F96: crossfade completes cleanly after CrossfadeSeconds.");
			}

			// 4. Negative control: while native (not re-based), adopt immediately without waiting for cut.
			const VpRebaseWarmup::KernelSwitchDecision nativeAdopt =
				VpRebaseWarmup::EvaluateKernelSwitch(false, true, -1, 2, false);
			Assert::IsTrue(nativeAdopt.adopt);
			Assert::AreEqual(2, nativeAdopt.targetKernel);
			Assert::IsFalse(nativeAdopt.crossfadeOut);
		}

		// Must-Fix #4: Keep film lock on seek when the seek ALSO breaks capture timestamps (gapBefore == true, missed == 0).
		TEST_METHOD(Batch2b_KeepFilmLockOnSeekWithTimestampBreakKeeps24In60Lock)
		{
			// 1. Protected path: locked 24-in-60 detector + liveResetReq + timestamp break (gapBefore = true, missed = 0).
			Pulldown::Detector lockedDet = LockDetector24In60();
			Assert::IsTrue(lockedDet.Locked(), L"Precondition: detector must be locked onto 24-in-60.");
			Assert::AreEqual(5, lockedDet.Cycle());
			Assert::AreEqual(2, lockedDet.Unique());

			bool absorb = false;
			const bool keep = Vpv::Ingress::ResolveKeepFilmLockOnLiveReset(
				/*driving=*/false, /*liveResetReq=*/true, /*resetReq=*/false, lockedDet.Locked(), absorb);
			Assert::IsTrue(keep, L"Live seek reset on locked film cadence must keep lock.");
			Assert::IsTrue(absorb, L"Must-Fix #4: keep-film-lock-on-seek MUST set absorb = true.");

			lockedDet.MarkDiscontinuity();
			const bool gapBefore = true;
			const bool detectorGap = gapBefore && !absorb;
			const int missedArg = detectorGap ? 0 : -1;
			const Pulldown::Decision afterSeek = lockedDet.Next(false, detectorGap, 60.0, missedArg);
			Assert::IsTrue(afterSeek.locked,
				L"Must-Fix #4: locked 24-in-60 MUST survive liveResetReq + timestamp break when absorb == true.");
			Assert::AreEqual(5, afterSeek.cycle);
			Assert::AreEqual(2, afterSeek.unique);

			// 2. Same-state negative control: WITHOUT setting absorb = true (pre-fix bug), detectorGap stays true
			//    with missed = 0 and resets the locked detector!
			Pulldown::Detector naiveDet = LockDetector24In60();
			Assert::IsTrue(naiveDet.Locked());
			naiveDet.MarkDiscontinuity();
			const bool naiveDetectorGap = gapBefore;   // pre-fix: absorb stayed false
			const Pulldown::Decision naiveAfterSeek = naiveDet.Next(false, naiveDetectorGap, 60.0, 0);
			Assert::IsFalse(naiveAfterSeek.locked,
				L"Negative control: without absorb=true, timestamp break (gapBefore=true, missed=0) resets the film lock.");

			// 3. Explicit full reset request (resetReq == true) must NOT keep lock or set absorb.
			bool resetAbsorb = false;
			Assert::IsFalse(Vpv::Ingress::ResolveKeepFilmLockOnLiveReset(false, true, true, true, resetAbsorb));
			Assert::IsFalse(resetAbsorb);
		}

		// Must-Fix #5 (F89): Production wiring of active picture rect in MotionAhead::Producer AND CameraLink::AheadCopy.
		TEST_METHOD(Batch2b_F89_ProducerAndCameraAheadWireActiveRectToExcludeBlackBars)
		{
			// 3840x2160 2.39:1 letterbox: active rows [276, 1884) -> on 40x22 NVOF grid, rows [3, 19) (72.7% >= 50%).
			constexpr int kW = 3840, kH = 2160;
			constexpr int kGridW = 40, kGridH = 22;
			int expectedRect[4] = {};
			Assert::IsTrue(MotionAhead::ComputeFlowActiveRect(0, 276, kW, 1884, kW, kH, kGridW, kGridH, expectedRect),
				L"2.39:1 letterbox must map to valid NVOF activeRect.");
			Assert::AreEqual(0, expectedRect[0]);
			Assert::AreEqual(3, expectedRect[1]);
			Assert::AreEqual(kGridW, expectedRect[2]);
			Assert::AreEqual(19, expectedRect[3]);

			// Construct flow where static black bars (rows 0..2, 19..21) have 0 motion at cost 1 and
			// active picture has +4.0 texels X pan (512 raw S10.5 units) at cost 10.
			// Make bars wider (4-sided 56% active area [4, 36) x [3, 19)) so unmasked bars outvote active picture!
			constexpr int kPillarLeft = 384, kPillarRight = 3456; // 4..36
			const int active4[4] = { 4, 3, 36, 19 };
			MotionAhead::Flow flow;
			flow.halfW = kGridW * 4;
			flow.halfH = kGridH * 4;
			flow.gridW = kGridW;
			flow.gridH = kGridH;
			FillLetterboxFlowField(kGridW, kGridH, active4, 512, 0, flow.forward, flow.forwardCost);
			FillLetterboxFlowField(kGridW, kGridH, active4, -512, 0, flow.backward, flow.backwardCost);

			// 1. MotionAhead::Producer::SetActivePicture -> ApplyActivePictureToFlow -> FlowGlobals:
			MotionAhead::Producer producer;
			// Negative control: default producer (no active picture set) leaves hasActiveRect == false
			// and static black bars (368 low-cost cells vs 256 textured active cells) capture the global vote.
			producer.ApplyActivePictureToFlow(flow);
			Assert::IsFalse(flow.hasActiveRect);
			MotionAhead::FlowGlobals(flow, true);
			Assert::IsTrue(std::fabs(flow.global[0][0]) < 0.5f,
				L"Negative control: without SetActivePicture, static black bars capture the global flow vote.");

			// Protected: sequence-keyed SetActivePicture wires flow.hasActiveRect = true for seq 10,
			// while a subsequent aspect-ratio transition on seq 11 (full frame) does NOT clobber seq 10!
			producer.SetActivePicture(10u, kPillarLeft, 276, kPillarRight, 1884, kW, kH);
			producer.SetActivePicture(11u, 0, 0, 0, 0, 0, 0);
			producer.ApplyActivePictureToFlow(flow, 10u);
			Assert::IsTrue(flow.hasActiveRect, L"F89: Producer::SetActivePicture(seq 10) must set Flow::hasActiveRect for seq 10 even after seq 11 is published.");
			Assert::AreEqual(4, flow.activeRect[0]);
			Assert::AreEqual(3, flow.activeRect[1]);
			Assert::AreEqual(36, flow.activeRect[2]);
			Assert::AreEqual(19, flow.activeRect[3]);
			MotionAhead::FlowGlobals(flow, true);
			Assert::AreEqual(4.0f, flow.global[0][0], 1e-5f,
				L"F89: Producer activeRect must recover exact +4.0f active-picture pan.");
			Assert::AreEqual(-4.0f, flow.global[1][0], 1e-5f,
				L"F89: Producer activeRect must recover exact -4.0f backward pan.");
			Assert::IsTrue(flow.global[0][2] < 0.25f, L"F89: activeRect vote must yield low ambiguity.");

			// Seq 11 switched to full-frame: ApplyActivePictureToFlow(flow11, 11) must NOT inherit seq 10's bars,
			// and older seq 9 (prior to seq 10) must NOT peek future seq 10's bars.
			MotionAhead::Flow flow11 = flow;
			producer.ApplyActivePictureToFlow(flow11, 11u);
			Assert::IsFalse(flow11.hasActiveRect, L"F89: seq 11 full-frame transition must clear hasActiveRect.");
			MotionAhead::Flow flow9 = flow;
			producer.ApplyActivePictureToFlow(flow9, 9u);
			Assert::IsFalse(flow9.hasActiveRect, L"F89: older seq 9 must never inherit future seq 10's activeRect.");

			// 2. CameraLink::ComputeAheadActiveRect (CameraExtension::AheadGlobal path):
			CameraLink::AheadCopy ahead;
			ahead.gridW = kGridW;
			ahead.gridH = kGridH;
			ahead.cellEnginePx = 4;
			ahead.engineW = kGridW * 4;
			ahead.engineH = kGridH * 4;
			ahead.enginePxToSource = static_cast<double>(kW) / static_cast<double>(ahead.engineW);
			ahead.enginePxToSourceY = static_cast<double>(kH) / static_cast<double>(ahead.engineH);
			ahead.forward = flow.forward;
			ahead.forwardCost = flow.forwardCost;
			CameraModel::Rect pic{};
			pic.left = static_cast<double>(kPillarLeft);
			pic.top = 276.0;
			pic.right = static_cast<double>(kPillarRight);
			pic.bottom = 1884.0;
			int camRect[4] = {};
			Assert::IsTrue(CameraLink::ComputeAheadActiveRect(ahead, pic, camRect),
				L"F89: CameraLink::ComputeAheadActiveRect must map active picture onto NVOF grid.");
			float gCam[4] = {}, sCam[4] = {};
			MotionAhead::FlowGlobal(ahead.forward, ahead.forwardCost, ahead.gridW, ahead.gridH, gCam, sCam, true, camRect);
			Assert::AreEqual(4.0f, gCam[0], 1e-5f,
				L"F89: CameraExtension AheadGlobal activeRect must recover exact +4.0f active pan.");

			// Negative control: sub-50% lit box in a dark scene must be rejected (returns false -> full grid).
			int tinyRect[4] = {};
			Assert::IsFalse(MotionAhead::ComputeFlowActiveRect(1200, 700, 2640, 1460, kW, kH, kGridW, kGridH, tinyRect),
				L"Negative control: sub-50% lit box must be rejected by ComputeFlowActiveRect.");
		}

		TEST_METHOD(Batch2b_RP19_SceneRestartIgnoresVectorVetoWhileRawResolverVetoes)
		{
			constexpr uint64_t kSeq = 42u;
			auto cutSceneReader = [](uint64_t, FrameAnalysis::Scene& scene) -> bool {
				scene = FrameAnalysis::Scene{};
				scene.cut = true;
				scene.cutHere = true;
				scene.confirmed = true;
				scene.cutStrength = 1.0f;
				scene.origin = FrameAnalysis::SceneOrigin::Vp;
				return true;
			};
			auto fullTrustReader = [](uint64_t, double* trustOut) -> bool {
				if (trustOut)
					*trustOut = 1.0;
				return true;
			};

			// Negative control on exact same (seq, trustReader): raw ResolveSceneVectorVeto would veto the cut.
			bool naiveVetoed = false;
			const bool naiveCut = VpUnit::CutFadeJudge::ResolveSceneVectorVeto(kSeq, true, fullTrustReader, nullptr, &naiveVetoed);
			Assert::IsFalse(naiveCut, L"Negative control: raw ResolveSceneVectorVeto must veto cut under full vector trust.");
			Assert::IsTrue(naiveVetoed, L"Negative control: naiveVetoed must be true when ResolveSceneVectorVeto overrules cut.");

			// RP-19 protected behavior: SceneRestartOf must NOT allow matcher vector trust to overrule U7 cut.
			const VpDetailRestore::SceneRestartAnswer ans = VpDetailRestore::SceneRestartOf(
				kSeq, cutSceneReader, /*softReset=*/false, /*vectorVeto=*/true, fullTrustReader, nullptr);
			Assert::IsTrue(ans.fromRecord, L"RP-19: SceneRestartOf must read the provided scene record.");
			Assert::IsTrue(ans.restart, L"RP-19: U7 cut must still trigger full restart even when vectorVeto=true.");
			Assert::AreEqual(0.0f, ans.historyKeep, 1e-6f, L"RP-19: Restart must zero historyKeep.");
			Assert::IsFalse(ans.vectorVetoed, L"RP-19: vectorVetoed must remain false.");
		}

		TEST_METHOD(Batch2b_F1_GridOfAndScorePairMaskPillarLetterboxAndRecoverAllUnitShifts)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			const VpUnit::SourceStats::Record recA = MakePillarLetterboxRecord(false, 0, 0);
			const VpUnit::SourceStats::Record recB = MakePillarLetterboxRecord(true, 0, 0);
			Assert::AreEqual(1u, recA.rectFound, L"Accumulator must detect 4-sided pillarbox+letterbox active rect.");
			Assert::AreEqual(1u, recB.rectFound);

			CFJ::Grid gridA{}, gridB{};
			CFJ::GridOf(recA, &gridA);
			CFJ::GridOf(recB, &gridB);
			Assert::IsTrue(gridA.rectFound, L"GridOf must preserve active cell rect for >=50% pillarbox+letterbox.");
			Assert::AreEqual(4, gridA.cellX0);
			Assert::AreEqual(28, gridA.cellX1);
			Assert::AreEqual(2, gridA.cellY0);
			Assert::AreEqual(16, gridA.cellY1);

			const CFJ::PairScore maskedCut = CFJ::ScorePair(gridA, gridB);

			// 1. All four +-1 cell shifts (horizontal and vertical) must recover S > 0.90 via ScorePair
			// and keep local residual L far below a genuine cut.
			const int shifts[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
			for (const auto& sh : shifts)
			{
				const VpUnit::SourceStats::Record recShifted = MakePillarLetterboxRecord(false, sh[0], sh[1]);
				CFJ::Grid gridShifted{};
				CFJ::GridOf(recShifted, &gridShifted);
				Assert::IsTrue(gridShifted.rectFound);
				const CFJ::PairScore scoreShift = CFJ::ScorePair(gridA, gridShifted);
				Assert::IsTrue(scoreShift.S > 0.90,
					L"F1: ScorePair must recover S > 0.90 across +1/-1 horizontal and vertical shifts inside active rect.");
				Assert::IsTrue(scoreShift.L < maskedCut.L * 0.5,
					L"F1: ScorePair local residual L across unit shifts must stay well below an unrelated-scene cut.");
			}

			// 2. Unrelated active scenes sharing identical 4-sided black bars:
			// Masked ScorePair keeps S < 0.35 and undiluted G/L/H, whereas unmasked negative control
			// (rectFound = 0) has S strongly inflated by the identical bar boundaries and G/H diluted by bars.
			VpUnit::SourceStats::Record unmaskedRecA = recA;
			VpUnit::SourceStats::Record unmaskedRecB = recB;
			unmaskedRecA.rectFound = 0;
			unmaskedRecB.rectFound = 0;
			CFJ::Grid unmaskedGridA{}, unmaskedGridB{};
			CFJ::GridOf(unmaskedRecA, &unmaskedGridA);
			CFJ::GridOf(unmaskedRecB, &unmaskedGridB);
			Assert::IsFalse(unmaskedGridA.rectFound);
			Assert::IsFalse(unmaskedGridB.rectFound);

			const CFJ::PairScore unmaskedCut = CFJ::ScorePair(unmaskedGridA, unmaskedGridB);

			Assert::IsTrue(maskedCut.S < 0.35,
				L"F1: Masked ScorePair.S across unrelated active scenes with identical bars must stay < 0.35.");
			Assert::IsTrue(unmaskedCut.S > maskedCut.S + 0.25,
				L"Negative control: unmasked rectFound=0 bars must inflate ScorePair.S above masked active correlation.");
			Assert::IsTrue(maskedCut.G > unmaskedCut.G * 1.4,
				L"F1: Masked ScorePair.G must reflect active picture difference without bar dilution.");
			Assert::IsTrue(maskedCut.L > unmaskedCut.L,
				L"F1: Masked ScorePair.L must not be diluted by zero-residual black-bar cells.");
		}

		// S1 & S2 (F1 & F88) + F172/B16: dark scene / title card (<50% lit box, asymmetric dark half, or
		// uneven border) MUST fall back to full grid in BOTH CutFadeJudge and PictureFromStats, while
		// genuine cinema letterbox bars (>=50% area, dark even symmetric edges) use active rect + scaled HistHalfL1!
		TEST_METHOD(Batch2b_S1S2_DarkSceneAndTitleCardRejectBarShrinkWhileLetterboxScalesHist)
		{
			namespace SS = VpUnit::SourceStats;
			namespace CFJ = VpUnit::CutFadeJudge;
			constexpr uint32_t kHW = 320, kHH = 180;
			constexpr int kW = 640, kH = 360;

			// 1. Dark scene with small centered title card ([110, 210) x [70, 110) = 6.9% area < 50%):
			const SS::Record titleCard = BuildStatsRecord(kHW, kHH, [](uint32_t x, uint32_t y) -> double {
				if (x >= 110u && x < 210u && y >= 70u && y < 110u)
					return 200.0;
				return 16.0;
			});
			Assert::AreEqual(1u, titleCard.rectFound, L"Precondition: raw evidence rect shrinks to lit title card.");
			Assert::IsFalse(SS::IsValidBarRect(titleCard),
				L"S1/S2: <50% title card MUST be rejected by shared IsValidBarRect.");
			CFJ::Grid titleGrid{};
			CFJ::GridOf(titleCard, &titleGrid);
			Assert::IsFalse(titleGrid.rectFound, L"S1: CutFadeJudge::GridOf must fall back to full grid on title card.");
			const RegionEvidence::Rect titlePic = VpLaneProducts::PictureFromStats(
				reinterpret_cast<const uint8_t*>(&titleCard), sizeof(titleCard), kW, kH);
			Assert::AreEqual(0, titlePic.left);
			Assert::AreEqual(0, titlePic.top);
			Assert::AreEqual(kW, titlePic.right, L"S2: PictureFromStats must fall back to full frame on title card.");
			Assert::AreEqual(kH, titlePic.bottom);

			// 2. One-sided dark scene (left dark, right lit [120, 320) x [0, 180) = 62.5% area but asymmetric):
			const SS::Record oneSided = BuildStatsRecord(kHW, kHH, [](uint32_t x, uint32_t) -> double {
				return x >= 120u ? 180.0 : 16.0;
			});
			Assert::AreEqual(1u, oneSided.rectFound);
			Assert::IsFalse(SS::IsValidBarRect(oneSided),
				L"S1/S2: asymmetric one-sided dark scene must be rejected by shared IsValidBarRect.");

			// 3. Uneven dark foliage border (symmetric >= 50% area, but bar cells span 16..30 codes > 4 codes):
			const SS::Record unevenBorder = BuildStatsRecord(kHW, kHH, [](uint32_t x, uint32_t y) -> double {
				if (y < 24u || y >= 156u)
					return (x < 160u) ? 16.0 : 28.0;
				return 180.0;
			});
			Assert::IsFalse(SS::IsValidBarRect(unevenBorder),
				L"S1/S2: uneven bar cells (> 4 codes spread) must be rejected by shared IsValidBarRect.");

			// 4. Genuine 2.39:1 cinema letterbox (>= 50% area, dark even symmetric bars):
			const SS::Record lbA = MakeCinemaLetterboxRecord(false);
			const SS::Record lbB = MakeCinemaLetterboxRecord(true);
			Assert::IsTrue(SS::IsValidBarRect(lbA), L"S1/S2: genuine 2.39:1 letterbox must pass IsValidBarRect.");
			Assert::IsTrue(SS::IsValidBarRect(lbB));

			// S2 / F172 / B16: PictureFromStats and ActivePictureFromStats return active letterbox rect.
			const RegionEvidence::Rect lbPic = VpLaneProducts::PictureFromStats(
				reinterpret_cast<const uint8_t*>(&lbA), sizeof(lbA), kW, kH);
			Assert::IsTrue(lbPic.top >= 40 && lbPic.bottom <= kH - 40,
				L"S2: PictureFromStats must return active letterbox picture rect.");
			const SS::ValidatedActivePicture actPic = SS::ActivePictureFromStats(lbA, 3840, 2160);
			Assert::IsTrue(actPic.valid && actPic.top > 200 && actPic.bottom < 1960,
				L"F172/B16: ActivePictureFromStats must return full-raster active rect without Bill's detector.");

			// S1: HistHalfL1 scales by active picture share (recovering undiluted ~1.0 instead of ~0.744)!
			CFJ::Grid gLbA{}, gLbB{};
			CFJ::GridOf(lbA, &gLbA);
			CFJ::GridOf(lbB, &gLbB);
			Assert::IsTrue(gLbA.rectFound && gLbB.rectFound);
			const double scaledH = CFJ::HistHalfL1(gLbA, gLbB);

			SS::Record unmaskedLbA = lbA, unmaskedLbB = lbB;
			unmaskedLbA.rectFound = 0;
			unmaskedLbB.rectFound = 0;
			CFJ::Grid gUnmA{}, gUnmB{};
			CFJ::GridOf(unmaskedLbA, &gUnmA);
			CFJ::GridOf(unmaskedLbB, &gUnmB);
			const double rawH = CFJ::HistHalfL1(gUnmA, gUnmB);
			Assert::IsTrue(rawH < 0.80, L"Negative control: unscaled full-frame HalfL1 is diluted by ~25.6% bars.");
			Assert::IsTrue(scaledH > 0.95,
				L"S1: HistHalfL1 scaled by active picture share must recover undiluted disjoint-scene distance (>0.95).");
			Assert::IsTrue(scaledH > rawH * 1.25,
				L"S1: scaled HistHalfL1 must remove black-bar dilution.");
		}

		TEST_METHOD(Batch2b_F38_CutAfterNonFlatFlashEmitsCutOnPersistentNewShotNotOnReturn)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			const VpUnit::SourceStats::Record shotA = MakeFlashSceneRecord(0);
			const VpUnit::SourceStats::Record flash = MakeFlashSceneRecord(1);
			const VpUnit::SourceStats::Record shotB = MakeFlashSceneRecord(2);

			// Verify the flash frame is genuinely non-flat (Flatness >= kFlatF) so F38's non-flat branch is exercised.
			CFJ::Grid flashGrid{};
			CFJ::GridOf(flash, &flashGrid);
			Assert::IsTrue(CFJ::Flatness(flashGrid) >= CFJ::kFlatF,
				L"F38 precondition: flash frame must be non-flat (Flatness >= kFlatF).");

			// Protected case: [Shot A -> non-flat flash -> persistent Shot B at k=5 and k+1=6].
			CFJ::CutTracker trackerCut;
			(void)trackerCut.Push(1, shotA);
			(void)trackerCut.Push(2, shotA);
			(void)trackerCut.Push(3, shotA);
			(void)trackerCut.Push(4, flash);
			const CFJ::CutVerdict flashVerdictCut = trackerCut.Push(5, shotB);   // confirms seq 4 (flash)
			const CFJ::CutVerdict kVerdictCut = trackerCut.Push(6, shotB);       // confirms seq 5 (Shot B)

			Assert::AreEqual(static_cast<uint64_t>(4u), flashVerdictCut.seq);
			Assert::IsTrue(flashVerdictCut.confirmed);
			Assert::IsTrue(flashVerdictCut.flash, L"Frame 4 must be judged as a non-flat flash.");
			Assert::IsFalse(flashVerdictCut.cut);

			Assert::AreEqual(static_cast<uint64_t>(5u), kVerdictCut.seq);
			Assert::IsTrue(kVerdictCut.confirmed);
			Assert::IsTrue(kVerdictCut.cut,
				L"F38: Persistent Shot B after a non-flat flash must confirm cut == true at k.");

			// Same-prefix negative control: [Shot A -> non-flat flash -> return to Shot A at k=5 and k+1=6].
			CFJ::CutTracker trackerReturn;
			(void)trackerReturn.Push(1, shotA);
			(void)trackerReturn.Push(2, shotA);
			(void)trackerReturn.Push(3, shotA);
			(void)trackerReturn.Push(4, flash);
			const CFJ::CutVerdict flashVerdictRet = trackerReturn.Push(5, shotA);   // confirms seq 4 (flash)
			const CFJ::CutVerdict kVerdictRet = trackerReturn.Push(6, shotA);       // confirms seq 5 (return to Shot A)

			Assert::AreEqual(static_cast<uint64_t>(4u), flashVerdictRet.seq);
			Assert::IsTrue(flashVerdictRet.confirmed);
			Assert::IsTrue(flashVerdictRet.flash, L"Negative control: frame 4 must share the exact same flash verdict.");
			Assert::IsFalse(flashVerdictRet.cut);

			Assert::AreEqual(static_cast<uint64_t>(5u), kVerdictRet.seq);
			Assert::IsTrue(kVerdictRet.confirmed);
			Assert::IsFalse(kVerdictRet.cut,
				L"Negative control: returning to Shot A after a non-flat flash must NOT emit a cut.");
		}

		// S3 (F38): 2-frame and 3-frame non-flat flashes without matching structure MUST suppress false cuts:
		// - With 2..3-frame look-ahead (PushWithLookahead): BOTH flash entry (seq 4) AND return (seq 6 / seq 7)
		//   emit cut == false (zero false cuts across EVERY frame in the sequence).
		// - With strictly causal 1-frame Push(): seq 4 cannot foresee seq 6/7, while return seq 6/7 suppresses cut.
		// - Negative controls: 2-frame flash -> NEW Shot B, and 4-frame Shot B -> Shot A still emit cuts!
		TEST_METHOD(Batch2b_S3_F38_TwoAndThreeFrameNonFlatFlashSuppressesReturnCut)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			const VpUnit::SourceStats::Record shotA = MakeFlashSceneRecord(0);
			const VpUnit::SourceStats::Record flashUnrelated = MakeFlashSceneRecord(3);
			const VpUnit::SourceStats::Record shotB = MakeFlashSceneRecord(2);

			CFJ::Grid gA{}, gF{};
			CFJ::GridOf(shotA, &gA);
			CFJ::GridOf(flashUnrelated, &gF);
			Assert::IsTrue(CFJ::Flatness(gF) >= CFJ::kFlatF, L"Precondition: flash must be non-flat.");
			Assert::IsTrue(CFJ::StructureCorrelation(gA, gF) < CFJ::kSameStructure,
				L"Precondition: flash must NOT share structure with Shot A.");

			auto runWithLookahead = [](const std::vector<VpUnit::SourceStats::Record>& seqRecs) {
				CFJ::CutTracker tr;
				std::vector<CFJ::CutVerdict> verdicts;
				for (size_t i = 0; i < seqRecs.size(); ++i)
				{
					const int rem = static_cast<int>(seqRecs.size() - 1u - i);
					const int extra = rem > 2 ? 2 : rem;
					const VpUnit::SourceStats::Record* extraPtr = extra > 0 ? &seqRecs[i + 1u] : nullptr;
					const CFJ::CutVerdict v = tr.PushWithLookahead(static_cast<uint64_t>(i + 1u), seqRecs[i], extraPtr, extra);
					if (v.known)
						verdicts.push_back(v);
				}
				return verdicts;
			};

			// 1a. 2-frame flash with look-ahead: [A, A, A, F, F, A, A, A] -> ZERO cuts on EVERY frame (seq 1..7)!
			{
				const std::vector<VpUnit::SourceStats::Record> seq2 = {
					shotA, shotA, shotA, flashUnrelated, flashUnrelated, shotA, shotA, shotA
				};
				const std::vector<CFJ::CutVerdict> v = runWithLookahead(seq2);
				Assert::AreEqual(static_cast<size_t>(7u), v.size());
				for (size_t i = 0; i < v.size(); ++i)
				{
					Assert::AreEqual(static_cast<uint64_t>(i + 1u), v[i].seq);
					Assert::IsFalse(v[i].cut, L"S3 (F38) look-ahead: 2-frame flash must emit ZERO cuts on EVERY frame (including entry seq 4 and return seq 6).");
				}
				Assert::IsTrue(v[3].flash, L"S3 (F38) look-ahead: flash entry seq 4 must be classified as flash.");
				Assert::IsTrue(v[5].flash, L"S3 (F38) look-ahead: flash return seq 6 must be classified as flash.");
			}

			// 1b. 2-frame flash on strictly causal 1-frame Push: assert EVERY frame explicitly.
			//     (Causal 1-frame Push cannot foresee seq 6 at seq 4, so seq 4 cuts while seq 5 and return seq 6 do not.)
			{
				const std::vector<VpUnit::SourceStats::Record> seq2 = {
					shotA, shotA, shotA, flashUnrelated, flashUnrelated, shotA, shotA, shotA
				};
				CFJ::CutTracker t2;
				std::vector<CFJ::CutVerdict> v;
				for (size_t i = 0; i < seq2.size(); ++i)
				{
					const CFJ::CutVerdict cv = t2.Push(static_cast<uint64_t>(i + 1u), seq2[i]);
					if (cv.known)
						v.push_back(cv);
				}
				Assert::AreEqual(static_cast<size_t>(7u), v.size());
				Assert::IsFalse(v[0].cut);   // seq 1 (partStart)
				Assert::IsFalse(v[1].cut);   // seq 2 (A)
				Assert::IsFalse(v[2].cut);   // seq 3 (A)
				Assert::IsTrue(v[3].cut);    // seq 4 (causal 1-frame entry: seq 6 not yet pushed)
				Assert::IsFalse(v[4].cut);   // seq 5 (F)
				Assert::IsFalse(v[5].cut, L"S3 (F38) causal: 2-frame flash return seq 6 must NOT emit a false cut.");
				Assert::IsTrue(v[5].flash, L"S3 (F38) causal: 2-frame flash return seq 6 must be classified as flash.");
				Assert::IsFalse(v[6].cut);   // seq 7 (A)
			}

			// 2a. 3-frame flash with look-ahead: [A, A, A, F, F, F, A, A, A] -> ZERO cuts on EVERY frame (seq 1..8)!
			{
				const std::vector<VpUnit::SourceStats::Record> seq3 = {
					shotA, shotA, shotA, flashUnrelated, flashUnrelated, flashUnrelated, shotA, shotA, shotA
				};
				const std::vector<CFJ::CutVerdict> v = runWithLookahead(seq3);
				Assert::AreEqual(static_cast<size_t>(8u), v.size());
				for (size_t i = 0; i < v.size(); ++i)
				{
					Assert::AreEqual(static_cast<uint64_t>(i + 1u), v[i].seq);
					Assert::IsFalse(v[i].cut, L"S3 (F38) look-ahead: 3-frame flash must emit ZERO cuts on EVERY frame (including entry seq 4 and return seq 7).");
				}
				Assert::IsTrue(v[3].flash, L"S3 (F38) look-ahead: 3-frame flash entry seq 4 must be classified as flash.");
				Assert::IsTrue(v[6].flash, L"S3 (F38) look-ahead: 3-frame flash return seq 7 must be classified as flash.");
			}

			// 2b. 3-frame flash on strictly causal 1-frame Push: assert EVERY frame explicitly.
			{
				const std::vector<VpUnit::SourceStats::Record> seq3 = {
					shotA, shotA, shotA, flashUnrelated, flashUnrelated, flashUnrelated, shotA, shotA, shotA
				};
				CFJ::CutTracker t3;
				std::vector<CFJ::CutVerdict> v;
				for (size_t i = 0; i < seq3.size(); ++i)
				{
					const CFJ::CutVerdict cv = t3.Push(static_cast<uint64_t>(i + 1u), seq3[i]);
					if (cv.known)
						v.push_back(cv);
				}
				Assert::AreEqual(static_cast<size_t>(8u), v.size());
				Assert::IsFalse(v[0].cut);   // seq 1
				Assert::IsFalse(v[1].cut);   // seq 2
				Assert::IsFalse(v[2].cut);   // seq 3
				Assert::IsTrue(v[3].cut);    // seq 4 (causal 1-frame entry)
				Assert::IsFalse(v[4].cut);   // seq 5 (F)
				Assert::IsFalse(v[5].cut);   // seq 6 (F)
				Assert::IsFalse(v[6].cut, L"S3 (F38) causal: 3-frame flash return seq 7 must NOT emit a false cut.");
				Assert::IsTrue(v[6].flash, L"S3 (F38) causal: 3-frame flash return seq 7 must be classified as flash.");
				Assert::IsFalse(v[7].cut);   // seq 8 (A)
			}

			// 3. Negative control 1 (with look-ahead): 2-frame flash followed by NEW persistent Shot B -> seq 4 & seq 6 MUST cut!
			{
				const std::vector<VpUnit::SourceStats::Record> seqNew = {
					shotA, shotA, shotA, flashUnrelated, flashUnrelated, shotB, shotB, shotB
				};
				const std::vector<CFJ::CutVerdict> v = runWithLookahead(seqNew);
				Assert::AreEqual(static_cast<size_t>(7u), v.size());
				Assert::IsTrue(v[3].cut, L"Negative control: flash into new Shot B must not suppress entry cut.");
				Assert::IsTrue(v[5].cut, L"Negative control: 2-frame flash followed by new persistent Shot B must emit cut at seq 6.");
			}

			// 4. Negative control 2 (with look-ahead): 4-frame real Shot B returning to Shot A (outside 3-frame flash window) -> seq 4 & seq 8 MUST cut!
			{
				const std::vector<VpUnit::SourceStats::Record> seq4 = {
					shotA, shotA, shotA, shotB, shotB, shotB, shotB, shotA, shotA, shotA
				};
				const std::vector<CFJ::CutVerdict> v = runWithLookahead(seq4);
				Assert::AreEqual(static_cast<size_t>(9u), v.size());
				Assert::IsTrue(v[3].cut, L"Negative control: genuine 4-frame Shot B entry at seq 4 must emit cut.");
				Assert::IsTrue(v[7].cut, L"Negative control: genuine 4-frame shot cut-back at seq 8 must emit cut.");
			}
		}

		// S4 (F36): A stray single higher reading (0.67) BEFORE initial declaration MUST be omitted from
		// Tracker::Candidate() so 0.50 is declared instead of 0.67 sticking for 120 s.
		TEST_METHOD(Batch2b_S4_F36_StraySingleHigherReadingExcludedFromCandidateBeforeDeclaration)
		{
			// 1. Protected case: 25 distinct frames (12 s) of 0.50 with ONE stray 0.67 reading at frame 5 before declaration.
			SourceResolution::Tracker t;
			for (int i = 0; i < 25; ++i)
			{
				const double r = (i == 5) ? 0.67 : 0.50;
				t.Update(MakeTrackerReading(r, 0.45, i / 8, i), 0.5 * static_cast<double>(i));
			}
			Assert::IsTrue(t.EvidenceSeconds() >= 10.0, L"Precondition: distinct frames must accumulate >= 10 s of evidence.");
			Assert::AreEqual(0.50, t.Candidate(), 1e-6,
				L"S4 (F36): unconfirmed single 0.67 reading must be excluded from Candidate().");
			Assert::AreEqual(0.50, t.Ratio(), 1e-6,
				L"S4 (F36): Tracker must declare 0.50, not let a single stray 0.67 stick for 120 s.");

			// 2. Negative control: TWO agreeing 0.67 readings in the window ARE confirmed and MUST be returned!
			SourceResolution::Tracker tTwo;
			for (int i = 0; i < 25; ++i)
			{
				const double r = (i == 5 || i == 6) ? 0.67 : 0.50;
				tTwo.Update(MakeTrackerReading(r, 0.45, i / 8, i), 0.5 * static_cast<double>(i));
			}
			Assert::AreEqual(0.67, tTwo.Candidate(), 1e-6,
				L"Negative control: two agreeing 0.67 readings must confirm and be returned by Candidate().");
			Assert::AreEqual(0.67, tTwo.Ratio(), 1e-6,
				L"Negative control: two agreeing 0.67 readings must conservatively declare 0.67.");

			// 3. Symmetric-agreement negative control: two disagreeing singles [0.50, 0.80] MUST NOT falsely
			//    confirm 0.50 (Candidate() must stay 1.0 until a second sample agrees within tolerance).
			SourceResolution::Tracker tDisagree;
			tDisagree.Update(MakeTrackerReading(0.50, 0.45, 0, 0), 0.0);
			tDisagree.Update(MakeTrackerReading(0.80, 0.45, 0, 1), 0.5);
			Assert::AreEqual(1.0, tDisagree.Candidate(), 1e-6,
				L"S4 (F36): [0.50, 0.80] has no symmetric pair within tolerance and must NOT confirm 0.50.");
			tDisagree.Update(MakeTrackerReading(0.50, 0.45, 0, 2), 1.0);
			Assert::AreEqual(0.50, tDisagree.Candidate(), 1e-6,
				L"S4 (F36): [0.50, 0.80, 0.50] confirms 0.50 via symmetric agreement while ignoring single 0.80.");
		}

		// Must-Fix #5 (F40): In default frame-bound mode, SourceResolutionMonitor MUST wire causal shared U7
		// evidence into Tracker::Update (so coveredSteps advances without peeking future frames).
		TEST_METHOD(Batch2b_F40_FrameBoundModePassesCausalSharedU7EvidenceToTracker)
		{
			constexpr int kW = 1920, kH = 1080, kTile = 64, kTiles = 8;
			auto makeTiles = [kTiles, kTile](int seed) -> std::vector<float> {
				// Orthogonal tile & quadrant spatial layouts (NOT linearly anti-correlated, since PatternChange
				// measures regression residual sqrt(1 - r^2) across the 32 quadrant means).
				static const double basesA[8] = { 0.20, 0.25, 0.35, 0.50, 0.22, 0.28, 0.40, 0.55 };
				static const double basesB[8] = { 0.80, 0.30, 0.75, 0.25, 0.35, 0.82, 0.28, 0.78 };
				std::vector<float> buf(static_cast<size_t>(kTiles) * kTile * kTile, 0.0f);
				for (int t = 0; t < kTiles; ++t)
				{
					const double base = (seed == 0) ? basesA[t] : basesB[t];
					for (int y = 0; y < kTile; ++y)
					{
						const int qy = (y >= kTile / 2) ? 1 : 0;
						for (int x = 0; x < kTile; ++x)
						{
							const int qx = (x >= kTile / 2) ? 1 : 0;
							const double quadBias = (seed == 0)
								? ((qx == 0 ? -0.05 : 0.05) + (qy == 0 ? -0.04 : 0.04))
								: ((qx == qy) ? 0.07 : -0.07);
							const double wave = (seed == 0)
								? 0.08 * std::sin(0.25 * x + 0.18 * y + t)
								: 0.08 * std::cos(0.45 * x - 0.35 * y + 2.0 * t);
							const double v = (std::max)(0.08, (std::min)(0.92, base + quadBias + wave));
							buf[(static_cast<size_t>(t) * kTile + y) * kTile + x] = static_cast<float>(v);
						}
					}
				}
				return buf;
			};
			const std::vector<float> tilesA = makeTiles(0);
			const std::vector<float> tilesB = makeTiles(1);

			// 1. Protected frame-bound mode WITH causal shared U7 scene reader covering (10, 20],
			//    with BOTH a causal cut at seq 15 AND a future cut at seq 21: seq 21 must NEVER be queried or visible at j.sequence == 20!
			uint64_t maxQueriedSeq = 0;
			SourceResolutionMonitor::Monitor mon;
			mon.SetFrameBound(true, 1);
			mon.SetLatchFixes(true);
			mon.SetCutFixes(true);
			mon.SetSharedSceneReader([&maxQueriedSeq](uint64_t seq, SourceResolutionMonitor::Monitor::SharedSceneInput& out, const char** why) -> bool {
				if (seq > maxQueriedSeq)
					maxQueriedSeq = seq;
				out.cut = (seq == 15 || seq == 21);
				out.fade = false;
				out.fadeBoundaryCompleted = false;
				if (why) *why = "";
				return seq >= 10 && seq <= 25;
			});
			mon.AnalyseTilesForTest(tilesA, kTiles, 1.0, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 10);
			mon.AnalyseTilesForTest(tilesB, kTiles, 1.5, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 20);
			mon.FrameFrontForTest(21, 1.55);   // release held results through seq 20 (lead = 1)
			const SourceResolutionMonitor::Snapshot snap = mon.Read();
			Assert::IsTrue(snap.coveredSteps >= 1ull,
				L"F40: default frame-bound mode must pass causal shared U7 evidence into Tracker (coveredSteps >= 1).");
			Assert::IsTrue(snap.cuts >= 1ull,
				L"F40: shared U7 cut at seq 15 must be confirmed through frame-bound tracker evidence.");
			Assert::IsTrue(maxQueriedSeq <= 20ull,
				L"F40: causal shared U7 reader at j.sequence == 20 must NEVER query future seq 21.");

			// 2. Zero-future-peeking proof: ONLY a future cut at seq 21 (no cut in (10, 20]), with distinct
			//    frames at seq 10 (tilesA) and seq 20 (tilesB) so CutFixesStep runs and queries causal U7.
			//    At j.sequence == 20, cuts MUST stay 0 (ev.cut == false for (10, 20]); only once seq 25 is released does seq 21 appear!
			uint64_t futureMaxQueried = 0;
			SourceResolutionMonitor::Monitor futureMon;
			futureMon.SetFrameBound(true, 1);
			futureMon.SetLatchFixes(true);
			futureMon.SetCutFixes(true);
			futureMon.SetSharedSceneReader([&futureMaxQueried](uint64_t seq, SourceResolutionMonitor::Monitor::SharedSceneInput& out, const char** why) -> bool {
				if (seq > futureMaxQueried)
					futureMaxQueried = seq;
				out.cut = (seq == 21);
				out.fade = false;
				out.fadeBoundaryCompleted = false;
				if (why) *why = "";
				return seq >= 10 && seq <= 25;
			});
			futureMon.AnalyseTilesForTest(tilesA, kTiles, 1.0, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 10);
			futureMon.AnalyseTilesForTest(tilesB, kTiles, 1.5, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 20);
			futureMon.FrameFrontForTest(21, 1.55);
			const SourceResolutionMonitor::Snapshot snap20 = futureMon.Read();
			Assert::IsTrue(snap20.coveredSteps >= 1ull,
				L"F40 future-peek check: (10, 20] must be covered by causal U7 evidence.");
			Assert::AreEqual(0ull, snap20.cuts,
				L"F40 future-peek check: future cut at seq 21 MUST NOT be visible at j.sequence == 20.");
			Assert::IsTrue(futureMaxQueried <= 20ull,
				L"F40 future-peek check: shared U7 reader must never be queried beyond j.sequence == 20.");
			futureMon.AnalyseTilesForTest(tilesA, kTiles, 2.0, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 25);
			futureMon.FrameFrontForTest(26, 2.05);
			Assert::IsTrue(futureMon.Read().cuts >= 1ull,
				L"F40 future-peek control: cut at seq 21 MUST become visible once causal time reaches seq 25.");

			// 3. Negative control: same frame-bound mode WITHOUT shared U7 reader -> coveredSteps == 0.
			SourceResolutionMonitor::Monitor naiveMon;
			naiveMon.SetFrameBound(true, 1);
			naiveMon.SetLatchFixes(true);
			naiveMon.SetCutFixes(true);
			naiveMon.SetSharedSceneReader([](uint64_t, SourceResolutionMonitor::Monitor::SharedSceneInput&, const char** why) -> bool {
				if (why) *why = "test: unavailable";
				return false;
			});
			naiveMon.AnalyseTilesForTest(tilesA, kTiles, 1.0, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 10);
			naiveMon.AnalyseTilesForTest(tilesB, kTiles, 1.5, kW, kH, {}, {}, kTiles, kTile, 64.0 / 1023.0, 20);
			naiveMon.FrameFrontForTest(21, 1.55);
			Assert::AreEqual(0ull, naiveMon.Read().coveredSteps,
				L"Negative control: without shared U7 reader, frame-bound coveredSteps must stay 0.");
		}

		TEST_METHOD(Batch2b_F39_ContrastLosingPanDoesNotCompleteFadeBoundaryWhileRealFadeDoes)
		{
			namespace CFJ = VpUnit::CutFadeJudge;

			// 1. Contrast-losing pan: spatial structure preserved across 1-cell steps, spread shrinks slightly
			// around mid-gray 120 (failing 576-cell FitGridFadeAligned), then settles on a shifted view differing
			// from the initial frame. Must produce ZERO cuts and ZERO fade boundaries.
			CFJ::CutTracker panTracker;
			struct PanStep { double shift; double contrast; };
			const PanStep panSteps[] = {
				{ 0.0, 1.00 },
				{ 1.0, 0.94 },
				{ 2.0, 0.88 },
				{ 3.0, 0.82 },
				{ 4.0, 0.76 },
				{ 5.0, 0.76 },
				{ 5.0, 0.76 },
				{ 5.0, 0.76 },
			};
			uint64_t seq = 1;
			int panCuts = 0;
			for (const PanStep& st : panSteps)
			{
				const CFJ::CutVerdict v = panTracker.Push(seq++, MakeContrastLosingPanRecord(st.shift, st.contrast));
				if (v.known && v.cut)
					++panCuts;
			}
			Assert::AreEqual(0, panCuts,
				L"Contrast-losing pan must stay non-cut so F39 tests the fade-boundary path cleanly.");
			Assert::AreEqual(static_cast<uint64_t>(0u), panTracker.FadeBoundariesCompleted(),
				L"F39: Contrast-losing pan failing 576-cell FitGridFadeAligned must NOT complete a fade boundary.");

			// 2. Positive control: genuine 576-cell affine fade-out of Shot A -> black -> fade-in of Shot B
			// must complete at least one fade boundary without hard-cutting.
			CFJ::CutTracker fadeTracker;
			uint64_t fadeSeq = 1;
			int fadeCuts = 0;
			auto pushFade = [&](bool useB, double alpha) {
				const CFJ::CutVerdict v = fadeTracker.Push(fadeSeq++, MakeFadeRecord(useB, alpha));
				if (v.known && v.cut)
					++fadeCuts;
			};

			pushFade(false, 1.00);
			pushFade(false, 1.00);
			for (int step = 1; step <= 15; ++step)
			{
				const double alpha = 1.00 - 0.06 * static_cast<double>(step);   // 0.94 down to 0.10
				pushFade(false, alpha);
			}
			pushFade(false, 0.00);
			pushFade(false, 0.00);
			for (int step = 0; step <= 15; ++step)
			{
				const double alpha = 0.10 + 0.06 * static_cast<double>(step);   // 0.10 up to 1.00
				pushFade(true, alpha);
			}
			pushFade(true, 1.00);
			pushFade(true, 1.00);

			Assert::AreEqual(0, fadeCuts,
				L"Positive control: genuine affine fade-out/in should complete as a fade boundary, not a hard cut.");
			Assert::IsTrue(fadeTracker.FadeBoundariesCompleted() >= 1u,
				L"Positive control: genuine 576-cell affine fade-out/in must complete FadeBoundariesCompleted() >= 1.");
		}
	};
}
