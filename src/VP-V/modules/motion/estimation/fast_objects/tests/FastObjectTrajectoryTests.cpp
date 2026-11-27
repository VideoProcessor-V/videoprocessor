// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Milestone 1 Adversarial Unit Suite — Stage B & Orchestrator:
// Exact BIC 4-model trajectory classification (LinearGlide CV default / drag, Ballistic, Impulse
// court bounce & goalkeeper 180-deg rebound & active player strike, Clutter rejection), 2.5D
// approaching perspective ball, iso-luma chroma-only end-to-end tracking, 3-frame player occlusion
// coasting + re-association, crossing-ball ambiguity under look-ahead, Milestone 0 negative controls,
// 64x36 clutter-hotspot auto-mask, session appearance prior, Dormant/Active scheduler, OverloadArbiter
// budget shedding, and default-OFF / OriginalPathway zero-work invariance.
#include <VP-V/modules/motion/estimation/fast_objects/tests/FastObjectSynthScenes.h>

#include <cmath>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// Helper: run FastObjectTracker on a SynthSequence using standard sports look-ahead `aheadFrames`
		// (matching VP-V MotionAhead queue depth: push up to t + aheadFrames before ResolveAt(t)).
		std::vector<FastObjects::FastObjectTrackSet> RunTrackerWithLookAhead(
			const FastObjectSynth::SynthSequence& seq,
			const FastObjects::Config& cfg,
			int aheadFrames,
			bool passRefinePlanes,
			FastObjects::FastObjectTracker* externalTracker = nullptr)
		{
			FastObjects::FastObjectTracker localTracker;
			FastObjects::FastObjectTracker& tracker = externalTracker ? *externalTracker : localTracker;

			const int numTriplets = static_cast<int>(seq.frames.size()) - 2; // fi in [1 .. size-2]
			std::vector<FastObjects::FastObjectTrackSet> resolved(static_cast<size_t>(std::max(0, numTriplets)));
			if (numTriplets <= 0)
				return resolved;

			int nextPushIdx = 0;
			for (int t = 0; t < numTriplets; ++t)
			{
				const int targetMaxPush = std::min(numTriplets - 1, t + std::max(0, aheadFrames));
				while (nextPushIdx <= targetMaxPush)
				{
					const int synthFi = nextPushIdx + 1;
					const FastObjects::TrackerFrameInput tfi = FastObjectSynth::BuildTrackerFrameInput(seq, synthFi, true);
					tracker.PushFrame(cfg, tfi, nullptr);
					++nextPushIdx;
				}

				const int synthFi = t + 1;
				const FastObjects::TrackerRefinePlanes rp = FastObjectSynth::BuildRefinePlanes(seq, synthFi);
				tracker.ResolveAt(cfg, static_cast<uint64_t>(t), passRefinePlanes ? &rp : nullptr, resolved[static_cast<size_t>(t)]);
			}
			return resolved;
		}
	}

	TEST_CLASS(FastObjectTrajectoryTests)
	{
	public:
		TEST_METHOD(BicClassifierSelectsCvDefaultBallisticImpulseAndClutterAccurately)
		{
			using namespace FastObjects;

			Config cfg;
			cfg.enabled = true;
			CameraModel::Rect pic;
			pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;
			constexpr double kDt = 1.0 / 60.0;

			int totalCases = 0;
			int correctCases = 0;

			auto makeBaseSample = [&](int idx, double x, double y, double r = 5.0) -> WindowSample
			{
				WindowSample s;
				s.tauSec = static_cast<double>(idx - 3) * kDt;
				s.dtStepSec = kDt;
				s.x = x;
				s.y = y;
				s.covXX = 0.25;
				s.covYY = 0.25;
				s.radiusPx = r;
				s.intSnr = 16.0;
				return s;
			};

			// 1. Owner CV-Default Ruling: pure linear glide AND tiny sub-threshold curvature must select LinearGlide (d=4), NOT Ballistic (d=6)!
			for (int sub = 0; sub < 6; ++sub)
			{
				WindowSample win[7];
				const double tinyAy = (sub < 3) ? 0.0 : (30.0 * sub); // Sub-pixel sagitta (< 0.04 px) -> CV must win by BIC!
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * kDt;
					win[i] = makeBaseSample(i, 500.0 + (1800.0 + 120.0 * sub) * t, 400.0 - 300.0 * t + 0.5 * tinyAy * t * t);
				}
				const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, 7, kDt, pic);
				++totalCases;
				if (cls.type == TrajectoryType::LinearGlide)
					++correctCases;
			}

			// 2. LinearGlide with strong tangential ice/air drag (d=5) -> still classified as LinearGlide!
			for (int sub = 0; sub < 4; ++sub)
			{
				WindowSample win[7];
				const double v0 = 2800.0 + 150.0 * sub;
				const double decel = 4800.0;
				const double ang = 0.2 * sub;
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * kDt;
					const double d = v0 * t - 0.5 * decel * t * t;
					win[i] = makeBaseSample(i, 600.0 + d * std::cos(ang), 350.0 + d * std::sin(ang));
				}
				const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, 7, kDt, pic);
				++totalCases;
				if (cls.type == TrajectoryType::LinearGlide)
					++correctCases;
			}

			// 3. Ballistic parabolic arcs (d=6, downward gravity ay > 0) across 60p & 30p cadences.
			for (int sub = 0; sub < 6; ++sub)
			{
				WindowSample win[7];
				const double dt = (sub < 3) ? (1.0 / 60.0) : (1.0 / 30.0);
				const double ay = 2600.0 + 400.0 * sub;
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * dt;
					win[i] = makeBaseSample(i, 500.0 + 1100.0 * t, 320.0 - 550.0 * t + 0.5 * ay * t * t);
					win[i].tauSec = t;
					win[i].dtStepSec = dt;
				}
				const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, 7, dt, pic);
				++totalCases;
				if (cls.type == TrajectoryType::Ballistic && std::fabs(cls.aySec2 - ay) < 50.0)
					++correctCases;
			}

			// 4. Impulse passive bounces, active player kicks (||v+|| > ||v-|| near P8 Object), AND 180-deg goalkeeper/post rebound!
			// 4a. Court bounces (3 angles)
			for (int sub = 0; sub < 3; ++sub)
			{
				WindowSample win[7];
				const double tauS = 0.4 * kDt;
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * kDt;
					const double dtRel = t - tauS;
					const double vx = (t <= tauS) ? 2400.0 : 2000.0;
					const double vy = (t <= tauS) ? (1800.0 + 200.0 * sub) : -(1400.0 + 150.0 * sub);
					win[i] = makeBaseSample(i, 600.0 + vx * dtRel, 500.0 + vy * dtRel);
				}
				const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, 7, kDt, pic);
				++totalCases;
				if (cls.type == TrajectoryType::Impulse && cls.hasImpulse &&
					std::hypot(cls.impulseX - 600.0, cls.impulseY - 500.0) < 1.5)
					++correctCases;
			}

			// 4b. Active strike/kick (||v+|| = 3200 > ||v-|| = 1200): rejected when far from Object, accepted when nearLargeObject!
			{
				WindowSample winFar[7], winNear[7];
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * kDt;
					const double vx = (t <= 0.0) ? -1200.0 : 2600.0;
					const double vy = (t <= 0.0) ? 400.0 : -1400.0;
					winFar[i] = makeBaseSample(i, 700.0 + vx * t, 450.0 + vy * t);
					winNear[i] = winFar[i];
					if (i == 3 || i == 4)
						winNear[i].nearLargeObject = true;
				}
				const TrajectoryClassification clsFar = ClassifyTrajectoryWindow(cfg, winFar, 7, kDt, pic);
				Assert::AreEqual(static_cast<int>(TrajectoryType::Clutter), static_cast<int>(clsFar.type),
					L"Unexplained mid-air kinetic energy gain away from any player/object must be rejected");

				const TrajectoryClassification clsNear = ClassifyTrajectoryWindow(cfg, winNear, 7, kDt, pic);
				++totalCases;
				if (clsNear.type == TrajectoryType::Impulse && clsNear.hasImpulse)
					++correctCases;
			}

			// 4c. Symmetric 180-deg post/goalkeeper save rebound (spec B.3.3 Sidemen_Sketch_Save: p(0) == p(N-1) after 140 px flight + rebound!).
			{
				WindowSample winRebound[7];
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * kDt; // Vertex at i=3 (t=0): travels +40 px/frame to x=620, rebounds -40 px/frame back to x=500!
					const double vx = (t <= 0.0) ? 2400.0 : -2400.0;
					winRebound[i] = makeBaseSample(i, 620.0 + vx * t, 400.0 + 180.0 * std::fabs(t));
				}
				const TrajectoryClassification clsReb = ClassifyTrajectoryWindow(cfg, winRebound, 7, kDt, pic);
				++totalCases;
				if (clsReb.type == TrajectoryType::Impulse)
					++correctCases;
				Assert::AreEqual(static_cast<int>(TrajectoryType::Impulse), static_cast<int>(clsReb.type),
					L"Symmetric 180-deg post/goalkeeper rebound travelling 120 px and returning must classify as Impulse, NOT stationary Clutter");
			}

			// Verify overall BIC classification accuracy >= 95% (Milestone 1 exit gate) AND unphysical upward gravity rejection!
			const double accuracy = static_cast<double>(correctCases) / static_cast<double>(totalCases);
			Assert::IsTrue(accuracy >= 0.95, L"Trajectory-type BIC classification accuracy must be >= 95%");

			WindowSample antiGrav[7];
			for (int i = 0; i < 7; ++i)
			{
				const double t = static_cast<double>(i - 3) * kDt;
				antiGrav[i] = makeBaseSample(i, 500.0 + 900.0 * t, 500.0 + 0.5 * (-4500.0) * t * t); // Strong upward acceleration!
			}
			const TrajectoryClassification clsAnti = ClassifyTrajectoryWindow(cfg, antiGrav, 7, kDt, pic);
			Assert::AreEqual(static_cast<int>(TrajectoryType::Clutter), static_cast<int>(clsAnti.type),
				L"Strong upward anti-gravity parabola (ay << -3*sigma) must be rejected as Clutter");

			// End-to-end rendered Tennis Serve + Court Bounce (60p, 180-deg motion blur): must detect Impulse & accurate bounce chord!
			const FastObjectSynth::SynthSequence tennisSeq = FastObjectSynth::MakeTennisServeBounceScene(11);
			const auto tennisOut = RunTrackerWithLookAhead(tennisSeq, cfg, 4, true);
			bool sawImpulse = false;
			bool sawBracketedBouncePair = false;
			for (size_t t = 0; t < tennisOut.size(); ++t)
			{
				const FastObjectTrackSet& ts = tennisOut[t];
				const FastObjectSynth::GroundTruthBall& gt = tennisSeq.frames[t + 1].gtBalls[0];
				for (uint32_t i = 0; i < ts.count; ++i)
				{
					const FastObjectTrack& trk = ts.tracks[i];
					if (trk.state != ValidityState::Valid)
						continue;
					if (trk.type == TrajectoryType::Impulse)
						sawImpulse = true;
					if (gt.pairBracketsImpulse)
					{
						sawBracketedBouncePair = true;
						Assert::AreEqual(static_cast<int>(TrajectoryType::Impulse), static_cast<int>(trk.type),
							L"Bounce-bracketing frame pair must classify as TrajectoryType::Impulse");
						Assert::IsTrue((trk.flags & TrackFlags::kImpulsePair) != 0u && trk.hasImpulse,
							L"Bounce-bracketing pair must set kImpulsePair and bounce vertex");
						const double chordErr = std::hypot(trk.vx - gt.vx, trk.vy - gt.vy);
						const double vertErr = std::hypot(trk.impulseX - gt.impulseImgX, trk.impulseY - gt.impulseImgY);
						Assert::IsTrue(chordErr < 2.5, L"Impulse pair displacement must match true bounce chord");
						Assert::IsTrue(vertErr < 5.0, L"Impulse vertex must match court bounce point");
					}
				}
			}
			Assert::IsTrue(sawImpulse && sawBracketedBouncePair, L"Rendered 60p tennis serve bounce must lock as Impulse across vertex");
		}

		TEST_METHOD(PerspectiveApproachingBallSelectsDepthModelWithoutFalseClutterRejection)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const SynthSequence seq = MakePerspectiveApproachingBallScene(10);
			Config cfg;
			cfg.enabled = true;
			cfg.enablePerspectiveDepth = true;

			const auto results = RunTrackerWithLookAhead(seq, cfg, 4, true);
			int validFrames = 0;
			bool usedPerspective = false;
			for (size_t t = 1; t + 1 < results.size(); ++t)
			{
				const FastObjectTrackSet& ts = results[t];
				const GroundTruthBall& gt = seq.frames[t + 1].gtBalls[0];
				for (uint32_t i = 0; i < ts.count; ++i)
				{
					const FastObjectTrack& trk = ts.tracks[i];
					if (trk.state == ValidityState::Valid)
					{
						++validFrames;
						if ((trk.flags & TrackFlags::kDepthPerspective) != 0u && trk.radiusRate > 0.0f)
							usedPerspective = true;
						const double epe = std::hypot(trk.vx - gt.vx, trk.vy - gt.vy);
						Assert::IsTrue(epe < 1.8, L"2.5D approaching ball velocity EPE must stay accurate");
					}
				}
			}
			Assert::IsTrue(validFrames >= 5, L"2.5D approaching ball must NOT be falsely rejected as clutter");
			Assert::IsTrue(usedPerspective, L"2.5D approaching ball must activate kDepthPerspective with positive dr/dt");
		}

		TEST_METHOD(ChromaOnlyIsoLumaBallTracksEndToEndUnderGrainAndFullResRefine)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			// Realistic iso-luma optic-yellow ball (|Delta Y| == 0, strong Cb/Cr) with grain (sigma_g = 0.005)
			// AND real caller full-res luma TrackerRefinePlanes supplied!
			const SynthSequence seq = MakeChromaOnlyIsoLumaBallScene(10, 0.005);

			// Mandatory Negative Control: luma-only tracker sees zero valid tracks on the exact same inputs!
			Config lumaCfg;
			lumaCfg.enabled = true;
			lumaCfg.enableChromaResidual = false;
			const auto lumaRes = RunTrackerWithLookAhead(seq, lumaCfg, 4, true);
			uint32_t lumaValidTotal = 0;
			for (const auto& ts : lumaRes)
				lumaValidTotal += ts.diag.validTracks;
			Assert::AreEqual(0u, lumaValidTotal, L"Luma-only negative control must produce 0 valid tracks on iso-luma ball");

			// Luma + Chroma tracker with full-res refine planes active: must track cleanly across the sequence!
			Config chromaCfg;
			chromaCfg.enabled = true;
			chromaCfg.enableChromaResidual = true;
			const auto chromaRes = RunTrackerWithLookAhead(seq, chromaCfg, 4, true);

			int validCount = 0;
			double sumVelEpe = 0.0;
			for (size_t t = 0; t + 1 < chromaRes.size(); ++t)
			{
				const FastObjectTrackSet& ts = chromaRes[t];
				const GroundTruthBall& gt = seq.frames[t + 1].gtBalls[0];
				for (uint32_t i = 0; i < ts.count; ++i)
				{
					if (ts.tracks[i].state == ValidityState::Valid)
					{
						++validCount;
						Assert::IsTrue((ts.tracks[i].flags & TrackFlags::kChromaAssisted) != 0u);
						sumVelEpe += std::hypot(ts.tracks[i].vx - gt.vx, ts.tracks[i].vy - gt.vy);
					}
				}
			}
			Assert::IsTrue(validCount >= 6, L"Luma+chroma tracker must sustain Valid tracking across iso-luma court under grain + full-res refine");
			Assert::IsTrue((sumVelEpe / std::max(1, validCount)) < 1.0, L"Iso-luma chroma ball velocity EPE must be < 1.0 px");
		}

		TEST_METHOD(BasketballPlayerOcclusionCoastsWithZeroVectorsAndReassociates)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			// Test BOTH when ball enters right before occlusion under standard 4-frame sports look-ahead (W_a = 4)
			// AND across the full basketball pass sequence!
			const SynthSequence fullSeq = MakeBasketballOcclusionScene();
			Config cfg;
			cfg.enabled = true;

			// Slice starting 1 frame later so the ball has 3 visible frames (frames 1,2,3 -> tracker 0,1,2) before
			// entering the 3-frame player occlusion (tracker 3,4,5) under standard W_a = 4 look-ahead!
			SynthSequence seq = fullSeq;
			seq.frames.erase(seq.frames.begin() + 1);
			for (size_t i = 0; i < seq.frames.size(); ++i)
			{
				seq.frames[i].frameIndex = static_cast<uint64_t>(i);
				seq.frames[i].timestampSec = static_cast<double>(i) / seq.fps;
				if (i > 0)
				{
					seq.frames[i].camPrevToCur = ComposeHomography(
						seq.frames[i].camWorldToImg,
						InvertHomography(seq.frames[i - 1].camWorldToImg));
				}
			}

			const auto results = RunTrackerWithLookAhead(seq, cfg, 4, true);

			uint32_t preOccId = 0;
			int preValid = 0;
			int occCoasting = 0;
			int postValidSameId = 0;

			for (size_t t = 0; t + 1 < results.size(); ++t)
			{
				const FastObjectTrackSet& ts = results[t];
				const SynthFrame& curFr = seq.frames[t + 1];
				const GroundTruthBall& gt = curFr.gtBalls[0];

				if (gt.occludedByPlayer)
				{
					Assert::AreEqual(0u, ts.diag.validTracks, L"Occluded ball behind player must emit ZERO Valid tracks");
					for (uint32_t i = 0; i < ts.count; ++i)
					{
						if (ts.tracks[i].state == ValidityState::Coasting)
							++occCoasting;
						// Spec C.3: Coasting track must emit ZERO vectors!
						float vx = 0.0f, vy = 0.0f;
						bool disocc = false;
						Assert::IsFalse(SampleObjectVector(ts, gt.cx, gt.cy, 0.5f, vx, vy, disocc),
							L"SampleObjectVector must emit ZERO vectors during occlusion coasting");
						Assert::IsFalse(IsProtectedForTemporalDetail(ts, gt.cx, gt.cy),
							L"TD protection mask must stay inactive during occlusion coasting");
					}
				}
				else if (t < 3)
				{
					for (uint32_t i = 0; i < ts.count; ++i)
					{
						if (ts.tracks[i].state == ValidityState::Valid)
						{
							++preValid;
							preOccId = ts.tracks[i].id;
						}
					}
				}
				else
				{
					for (uint32_t i = 0; i < ts.count; ++i)
					{
						if (ts.tracks[i].state == ValidityState::Valid && ts.tracks[i].id == preOccId)
							++postValidSameId;
					}
				}
			}

			Assert::IsTrue(preValid >= 2, L"Basketball must be tracked as Valid prior to player occlusion under W_a=4 look-ahead");
			Assert::AreEqual(3, occCoasting, L"Basketball must report ValidityState::Coasting across all 3 occluded frames");
			Assert::IsTrue(postValidSameId >= 3, L"Basketball must re-associate with persistent track ID after 3-frame player occlusion");
		}

		TEST_METHOD(CrossingBallsWithinOneRadiusFlagsUncertainWithZeroIdSwaps)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const SynthSequence seq = MakeCrossingBallsScene();
			Config cfg;
			cfg.enabled = true;

			// Run with standard 60p sports look-ahead W_a = 4!
			const auto results = RunTrackerWithLookAhead(seq, cfg, 4, true);

			// Identify persistent track IDs on pre-crossing frame t = 2 (synth frame 3: balls > 110 px apart).
			uint32_t idBall1 = 0, idBall2 = 0;
			{
				const FastObjectTrackSet& preTs = results[2];
				const auto& gts = seq.frames[3].gtBalls;
				for (uint32_t i = 0; i < preTs.count; ++i)
				{
					const FastObjectTrack& trk = preTs.tracks[i];
					if (trk.state != ValidityState::Valid)
						continue;
					if (std::hypot(trk.cx - gts[0].cx, trk.cy - gts[0].cy) < 4.0)
						idBall1 = trk.id;
					if (std::hypot(trk.cx - gts[1].cx, trk.cy - gts[1].cy) < 4.0)
						idBall2 = trk.id;
				}
			}
			Assert::IsTrue(idBall1 != 0u && idBall2 != 0u && idBall1 != idBall2,
				L"Both balls must have distinct Valid track IDs well before crossing (even when future crossing frame is in look-ahead ring)");

			// Crossing occurs at tracker frame t = 5 (synth frame 6, separation = 2.0 px <= 0.36 * radius):
			// MUST flag Uncertain / non-Valid (ZERO Valid vectors emitted on crossing frame!).
			{
				const FastObjectTrackSet& crossTs = results[5];
				const auto& gts = seq.frames[6].gtBalls;
				Assert::IsTrue(gts[0].crossingAmbiguous && gts[1].crossingAmbiguous);
				Assert::AreEqual(0u, crossTs.diag.validTracks,
					L"Crossing within 1 blob radius MUST flag Uncertain and emit ZERO Valid tracks even under W_a=4 look-ahead");
				Assert::IsTrue(crossTs.diag.uncertainTracks >= 1u,
					L"Crossing frame must explicitly report Uncertain track state");

				float vx = 0.0f, vy = 0.0f;
				bool disocc = false;
				Assert::IsFalse(SampleObjectVector(crossTs, gts[0].cx, gts[0].cy, 0.0f, vx, vy, disocc),
					L"Crossing ambiguity must emit ZERO object vectors to consumers");
			}

			// Post-crossing frame t = 8 (synth frame 9: balls separated by > 110 px): ZERO ID swaps and accurate vectors!
			{
				const FastObjectTrackSet& postTs = results[8];
				const auto& gts = seq.frames[9].gtBalls;
				uint32_t postId1 = 0, postId2 = 0;
				for (uint32_t i = 0; i < postTs.count; ++i)
				{
					const FastObjectTrack& trk = postTs.tracks[i];
					if (trk.state != ValidityState::Valid)
						continue;
					if (std::hypot(trk.cx - gts[0].cx, trk.cy - gts[0].cy) < 4.0)
					{
						postId1 = trk.id;
						Assert::IsTrue(std::hypot(trk.vx - gts[0].vx, trk.vy - gts[0].vy) < 1.5);
					}
					if (std::hypot(trk.cx - gts[1].cx, trk.cy - gts[1].cy) < 4.0)
					{
						postId2 = trk.id;
						Assert::IsTrue(std::hypot(trk.vx - gts[1].vx, trk.vy - gts[1].vy) < 1.5);
					}
				}
				Assert::AreEqual(idBall1, postId1, L"Ball 1 must retain its original ID after crossing (zero ID swap)");
				Assert::AreEqual(idBall2, postId2, L"Ball 2 must retain its original ID after crossing (zero ID swap)");
			}
		}

		TEST_METHOD(NegativeControlsProduceZeroFalseLocksAndHotspotAutoMaskSuppressesClutter)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Config cfg;
			cfg.enabled = true;

			// 1. Crowd hands & falling confetti (30p, random walk + oscillatory hands) — both causal (W_a=0) and look-ahead (W_a=4)!
			const SynthSequence confettiSeq = MakeCrowdConfettiClutterScene(20);
			for (int ahead : { 0, 4 })
			{
				const auto res = RunTrackerWithLookAhead(confettiSeq, cfg, ahead, true);
				uint32_t falseLocks = 0;
				for (const auto& ts : res)
					falseLocks += ts.diag.validTracks;
				Assert::AreEqual(0u, falseLocks, L"Crowd hands & falling confetti negative control MUST produce 0 false locks");
			}

			// 2. Rippling water + specular sun glints (CE-WATER waterProb >= 0.5 + unmasked oscillatory glints)!
			const SynthSequence waterSeq = MakeRipplingWaterGlintsScene(20);
			{
				const auto res = RunTrackerWithLookAhead(waterSeq, cfg, 4, true);
				uint32_t falseLocks = 0;
				for (const auto& ts : res)
					falseLocks += ts.diag.validTracks;
				Assert::AreEqual(0u, falseLocks, L"Rippling water + specular sun glints MUST produce 0 false locks");
			}

			// 3. Scrolling scoreboard ticker (P8 Overlay) + flashing stationary LED ad boards (64x36 hotspot auto-mask)!
			const SynthSequence ledSeq = MakeScoreboardAndLedClutterScene(22);
			{
				FastObjectTracker tracker;
				const auto res = RunTrackerWithLookAhead(ledSeq, cfg, 2, true, &tracker);
				uint32_t falseLocks = 0;
				uint32_t totalHotspotSuppressed = 0;
				for (const auto& ts : res)
				{
					falseLocks += ts.diag.validTracks;
					totalHotspotSuppressed += ts.diag.hotspotSuppressedBlobs;
				}
				Assert::AreEqual(0u, falseLocks, L"Scrolling scoreboard ticker & flashing LED boards MUST produce 0 false locks");

				const CameraModel::Rect pic = ledSeq.frames[1].picture;
				const float heatAtLed = tracker.Trajectory().HotspotHeatAt(180.0f, 72.0f, pic);
				Assert::IsTrue(heatAtLed >= 3.0f && totalHotspotSuppressed > 0u,
					L"64x36 clutter-hotspot auto-mask must accumulate heat >= 3.0 and suppress repeated LED clutter births");

				// Verify scene cut / ResetScene immediately clears hotspot heat!
				tracker.ResetScene();
				Assert::AreEqual(0.0f, tracker.Trajectory().HotspotHeatAt(180.0f, 72.0f, pic), 0.0f,
					L"Scene reset must immediately clear 64x36 clutter-hotspot heat map");
			}

			// 4. Heavy panning film grain (sigma_g = 0.03) + crisp high-contrast panning pitch lines!
			const SynthSequence grainSeq = MakeHeavyGrainPanningLinesScene(20);
			{
				const auto res = RunTrackerWithLookAhead(grainSeq, cfg, 4, true);
				uint32_t falseLocks = 0;
				for (const auto& ts : res)
					falseLocks += ts.diag.validTracks;
				Assert::AreEqual(0u, falseLocks, L"Heavy panning film grain + crisp white lines MUST produce 0 false locks");
			}
		}

		TEST_METHOD(SessionPriorDormantSchedulerBudgetSheddingAndDefaultOffInvariance)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const SynthSequence soccerSeq = MakeSoccerParabolicLobScene(60.0, 10);

			// 1. Default Config MUST be strictly OFF, and both enabled==false and originalPathway==true must do zero work!
			Config defaultCfg;
			Assert::IsFalse(defaultCfg.enabled, L"FastObjects::Config::enabled must default strictly to false");

			FastObjectTracker offTracker;
			FastObjectTrackSet offSet;
			const TrackerFrameInput tfi0 = BuildTrackerFrameInput(soccerSeq, 2, true);
			Assert::IsFalse(offTracker.ProcessFrame(defaultCfg, tfi0, nullptr, offSet));
			Assert::AreEqual(static_cast<int>(SchedulerMode::Off), static_cast<int>(offSet.mode));
			Assert::IsTrue((offSet.abstainReason & AbstainReason::Disabled) != 0u);
			Assert::AreEqual(std::string("fast_objects: off"), offSet.FormatStatus());

			Config origCfg;
			origCfg.enabled = true;
			origCfg.originalPathway = true;
			Assert::IsFalse(offTracker.ProcessFrame(origCfg, tfi0, nullptr, offSet));
			Assert::AreEqual(static_cast<int>(SchedulerMode::Off), static_cast<int>(offSet.mode));
			Assert::IsTrue((offSet.abstainReason & AbstainReason::OriginalPathway) != 0u);
			Assert::AreEqual(std::string("fast_objects: off (original pathway)"), offSet.FormatStatus());

			// 2. Dormant / Active scheduler + OverloadArbiter budget shedding!
			Config activeCfg;
			activeCfg.enabled = true;
			FastObjectTracker schedTracker;

			// Render 9 completely quiet grass-pan frames (no ball) followed by soccer ball frames.
			SceneRecipe quietRec;
			quietRec.srcW = 960;
			quietRec.srcH = 540;
			quietRec.numFrames = 11;
			quietRec.fps = 60.0;
			quietRec.surface = SurfaceKind::SoccerGrass;
			quietRec.camPanVxPxFrame = 6.0;
			quietRec.grainSigma = 0.003;
			const SynthSequence quietSeq = RenderSequence(quietRec);

			int skippedDormantCount = 0;
			for (int fi = 1; fi + 1 < static_cast<int>(quietSeq.frames.size()); ++fi)
			{
				FastObjectTrackSet qs;
				TrackerFrameInput qIn = BuildTrackerFrameInput(quietSeq, fi, true);
				Assert::IsTrue(schedTracker.ProcessFrame(activeCfg, qIn, nullptr, qs));
				if (qs.diag.scanSkippedDormant)
					++skippedDormantCount;
			}
			Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(schedTracker.CurrentMode()),
				L"Scheduler must enter Dormant after kDormantIdleFrames = 6 quiet frames");
			Assert::IsTrue(skippedDormantCount >= 1, L"Dormant scheduler must skip odd full-frame scans");

			// Wake immediately on active ball wake-up check (within the 2-frame Dormant scan cadence, spec C.4.1)!
			for (int step = 0; step < 2; ++step)
			{
				TrackerFrameInput wakeIn = BuildTrackerFrameInput(soccerSeq, 2 + step, true);
				wakeIn.frameIndex = static_cast<uint64_t>(20 + step);
				wakeIn.timestampSec = static_cast<double>(20 + step) / 60.0;
				FastObjectTrackSet wakeSet;
				schedTracker.ProcessFrame(activeCfg, wakeIn, nullptr, wakeSet);
				if (schedTracker.CurrentMode() == SchedulerMode::ActiveT1)
					break;
			}
			Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(schedTracker.CurrentMode()),
				L"Scheduler must snap immediately from Dormant to ActiveT1 on first active wake-up scan");
			Assert::AreEqual(0u, schedTracker.QuietFrames());

			FastObjectTrackSet wakeSet;
			TrackerFrameInput wakeIn = BuildTrackerFrameInput(soccerSeq, 4, true);
			// OverloadArbiter budget shedding step-down: ActiveT2 -> ActiveT1 -> Dormant -> ShedBudget!
			schedTracker.SetBudgetTier(SchedulerMode::ActiveT2);
			wakeIn.frameIndex = 22;
			wakeIn.timestampSec = 22.0 / 60.0;
			schedTracker.ProcessFrame(activeCfg, wakeIn, nullptr, wakeSet);
			Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT2), static_cast<int>(wakeSet.mode));

			schedTracker.SetBudgetTier(SchedulerMode::ShedBudget);
			wakeIn.frameIndex = 23;
			wakeIn.timestampSec = 23.0 / 60.0;
			Assert::IsFalse(schedTracker.ProcessFrame(activeCfg, wakeIn, nullptr, wakeSet));
			Assert::AreEqual(static_cast<int>(SchedulerMode::ShedBudget), static_cast<int>(wakeSet.mode));
			Assert::IsTrue((wakeSet.abstainReason & AbstainReason::BudgetShed) != 0u);
			Assert::AreEqual(std::string("fast_objects: off (budget)"), wakeSet.FormatStatus());

			// 3. SessionBallPrior persistence across scene cuts (ResetScene) + soft priority + ResetSession clear,
			// plus bit-exact determinism across two independent runs!
			FastObjectTracker priorTracker1, priorTracker2;
			const auto run1 = RunTrackerWithLookAhead(soccerSeq, activeCfg, 4, true, &priorTracker1);
			const auto run2 = RunTrackerWithLookAhead(soccerSeq, activeCfg, 4, true, &priorTracker2);
			Assert::AreEqual(run1.size(), run2.size());
			for (size_t i = 0; i < run1.size(); ++i)
			{
				Assert::AreEqual(run1[i].count, run2[i].count);
				for (uint32_t k = 0; k < run1[i].count; ++k)
				{
					Assert::AreEqual(run1[i].tracks[k].vx, run2[i].tracks[k].vx, 0.0f, L"Deterministic run parity vx");
					Assert::AreEqual(run1[i].tracks[k].vy, run2[i].tracks[k].vy, 0.0f, L"Deterministic run parity vy");
				}
			}

			Assert::IsTrue(priorTracker1.Trajectory().Prior().updates >= 3u);
			Assert::IsTrue(priorTracker1.Trajectory().Prior().polarityScore > 0.5);

			// Cut preserves session prior and sets kSessionPriorMatch on Play 2, YET still tracks a dark hockey puck!
			priorTracker1.ResetScene();
			Assert::IsTrue(priorTracker1.Trajectory().Prior().updates >= 3u, L"ResetScene (cut) must preserve SessionBallPrior");

			const auto play2 = RunTrackerWithLookAhead(soccerSeq, activeCfg, 4, true, &priorTracker1);
			bool sawPriorMatchFlag = false;
			for (const auto& ts : play2)
				for (uint32_t i = 0; i < ts.count; ++i)
					if ((ts.tracks[i].flags & TrackFlags::kSessionPriorMatch) != 0u)
						sawPriorMatchFlag = true;
			Assert::IsTrue(sawPriorMatchFlag, L"Play 2 after scene cut must prioritize matching ball via SessionBallPrior");

			// Verify SessionBallPrior is strictly soft (never blocks opposite-polarity dark hockey puck)!
			priorTracker1.ResetScene();
			const SynthSequence hockeySeq = MakeHockeySlapshotGlideScene(9);
			const auto puckPlay = RunTrackerWithLookAhead(hockeySeq, activeCfg, 4, true, &priorTracker1);
			uint32_t puckValid = 0;
			for (const auto& ts : puckPlay)
				puckValid += ts.diag.validTracks;
			Assert::IsTrue(puckValid >= 4u, L"SessionBallPrior must remain soft and never block an opposite-polarity puck");

			priorTracker1.ResetSession();
			Assert::AreEqual(0u, priorTracker1.Trajectory().Prior().updates, L"ResetSession must clear SessionBallPrior");
		}

		TEST_METHOD(M5RedTeamBirthPlausibilityFastServeLocksWhileLongJumpClutterRejects)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Config cfg;
			cfg.enabled = true;

			auto makeSynthBlob = [](float cx, float cy, float radiusPx, float areaHalfPx, float intSnr,
				int8_t polarity, float flux, float streakLenPx = 0.0f, float streakAngleRad = 0.0f, float meanBg = 0.35f)
			{
				BlobCandidate b;
				b.cx = cx;
				b.cy = cy;
				b.radiusPx = radiusPx;
				b.areaHalfPx = areaHalfPx;
				b.peakSnr = intSnr;
				b.intSnr = intSnr;
				b.lumaIntSnr = intSnr;
				b.polarity = polarity;
				b.flux = flux;
				b.streakLenPx = streakLenPx;
				b.streakAngleRad = streakAngleRad;
				b.meanBgLuma = meanBg;
				b.maskBox.left = static_cast<int>(std::floor(cx - radiusPx));
				b.maskBox.top = static_cast<int>(std::floor(cy - radiusPx));
				b.maskBox.right = static_cast<int>(std::ceil(cx + radiusPx));
				b.maskBox.bottom = static_cast<int>(std::ceil(cy + radiusPx));
				MaskClear(b.maskBits);
				for (int my = 0; my < kMaskDim; ++my)
					for (int mx = 0; mx < kMaskDim; ++mx)
						MaskSetBit(b.maskBits, mx, my);
				b.hasMaskBits = true;
				return b;
			};

			// Unprotected pre-M5 single-threshold birth baseline (checks maxJump + dFlux2 <= 16 + dRad2 <= 16 +
			// ClassifyTrajectoryWindow + single-threshold snrMargin = 1 - growSigma / intSnr >= minConfidence,
			// WITHOUT M5's 2.0x geometric size ratio or Bonferroni spatial-trial SNR scaling):
			auto unprotectedSingleThresholdAccepts3FrameBirth = [&](
				const FrameObservation obs[3], const CameraModel::Rect& pic) -> bool
			{
				const double maxSpeed = cfg.maxSpeedWidthFracPerSec * static_cast<double>(pic.Width());
				for (int i = 0; i < 3; ++i)
					if (obs[i].blobCount == 0) return false;
				const BlobCandidate& b0 = obs[0].blobs[0];
				const BlobCandidate& b1 = obs[1].blobs[0];
				const BlobCandidate& b2 = obs[2].blobs[0];
				const double dt1 = obs[1].timestampSec - obs[0].timestampSec;
				const double d01 = std::hypot(b1.cx - b0.cx, b1.cy - b0.cy);
				if (d01 > maxSpeed * dt1)
					return false;

				auto checkApp = [&](const BlobCandidate& prevB, const BlobCandidate& curB) -> bool
				{
					const double sigObs = std::fmax(0.5 * curB.radiusPx / std::fmax(1.0f, curB.intSnr), kInvSqrt12);
					const double varR = sigObs * sigObs + 1.0;
					const double dr = static_cast<double>(curB.radiusPx) - static_cast<double>(prevB.radiusPx);
					if ((dr * dr) / varR > 16.0)
						return false;
					if (prevB.polarity != 0 && curB.polarity != 0 && prevB.polarity == curB.polarity)
					{
						const double lnDiff = std::log(std::fmax(1e-6, static_cast<double>(std::fabs(curB.flux)))) -
							std::log(std::fmax(1e-6, static_cast<double>(std::fabs(prevB.flux))));
						const double varLn = 2.0 / std::fmax(1.0, static_cast<double>(curB.intSnr * curB.intSnr)) +
							2.0 / std::fmax(1.0, static_cast<double>(curB.areaHalfPx));
						if ((lnDiff * lnDiff) / std::fmax(varLn, 0.04) > 16.0)
							return false;
					}
					return true;
				};
				if (!checkApp(b0, b1) || !checkApp(b1, b2))
					return false;

				WindowSample win[3];
				for (int i = 0; i < 3; ++i)
				{
					const BlobCandidate& bi = obs[i].blobs[0];
					const double sig = std::fmax(0.5 * bi.radiusPx / std::fmax(1.0f, bi.intSnr), kInvSqrt12);
					win[i].tauSec = obs[i].timestampSec - obs[2].timestampSec;
					win[i].dtStepSec = obs[i].dtFromPrevSec;
					win[i].x = bi.cx;
					win[i].y = bi.cy;
					win[i].covXX = sig * sig;
					win[i].covYY = sig * sig;
					win[i].radiusPx = bi.radiusPx;
					win[i].streakLenPx = bi.streakLenPx;
					win[i].streakDirX = std::cos(bi.streakAngleRad);
					win[i].streakDirY = std::sin(bi.streakAngleRad);
					win[i].intSnr = bi.intSnr;
				}
				const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, 3, dt1, pic);
				if (cls.type == TrajectoryType::Clutter || cls.type == TrajectoryType::Unknown)
					return false;
				const double naiveSnrMargin = std::fmin(1.0, std::fmax(0.0,
					1.0 - cfg.growSigma / std::fmax(cfg.growSigma, static_cast<double>(b2.intSnr))));
				return static_cast<float>(naiveSnrMargin * cls.blurAlignFactor) >= cfg.minConfidence;
			};

			// -----------------------------------------------------------------
			// 1. Genuine Fast Serve / Slapshot (122 px/f) + Small Golf Drive (120 px/f)
			//    Simultaneous Multi-Ball on 4K60 (v_max = 128 px/f): MUST lock Valid immediately at frame 2!
			// -----------------------------------------------------------------
			{
				CameraModel::Rect pic4k;
				pic4k.left = 0; pic4k.top = 0; pic4k.right = 3840; pic4k.bottom = 2160;
				constexpr double kDt60 = 1.0 / 60.0;

				TrajectoryTracker fastTraj;
				for (int f = 0; f < 4; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = static_cast<double>(f) * kDt60;
					obs.dtFromPrevSec = kDt60;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.15;
					obs.picture = pic4k;
					obs.blobCount = 2;
					// Ball A: 122 px/frame fast tennis serve / slapshot (consistent r = 4.0 px, solid intSnr = 14.5)
					const float serveAng = std::atan2(22.0f, 120.0f);
					obs.blobs[0] = makeSynthBlob(
						400.0f + 120.0f * f, 500.0f + 22.0f * f,
						4.0f, 12.0f, 14.5f, 1, 5.4f, 30.0f, serveAng);
					// Ball B: 120 px/frame small golf ball drive in opposite half of screen (r = 2.1 px, solid intSnr = 11.0)
					const float golfAng = std::atan2(-24.0f, 117.5f);
					obs.blobs[1] = makeSynthBlob(
						600.0f + 117.5f * f, 1680.0f - 24.0f * f,
						2.1f, 4.0f, 11.0f, 1, 2.2f, 24.0f, golfAng);
					obs.valid = true;
					fastTraj.PushFrame(cfg, obs);
				}

				// Resolve right at 3-frame birth (targetFrameIndex = 2, winCount == 3 when only frames 0..2 pushed;
				// verify immediate lock on a dedicated 3-frame birth tracker too!):
				TrajectoryTracker birth3Traj;
				for (int f = 0; f < 3; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = static_cast<double>(f) * kDt60;
					obs.dtFromPrevSec = kDt60;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic4k;
					obs.blobCount = 2;
					const float serveAng = std::atan2(22.0f, 120.0f);
					obs.blobs[0] = makeSynthBlob(400.0f + 120.0f * f, 500.0f + 22.0f * f, 4.0f, 12.0f, 14.5f, 1, 5.4f, 30.0f, serveAng);
					const float golfAng = std::atan2(-24.0f, 117.5f);
					obs.blobs[1] = makeSynthBlob(600.0f + 117.5f * f, 1680.0f - 24.0f * f, 2.1f, 4.0f, 11.0f, 1, 2.2f, 24.0f, golfAng);
					obs.valid = true;
					birth3Traj.PushFrame(cfg, obs);
				}
				FastObjectTrackSet birthSet;
				birthSet.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(birth3Traj.ResolveAt(cfg, 2, birthSet));
				Assert::AreEqual(2u, birthSet.count,
					L"Genuine 122 px/f serve + 120 px/f small golf ball must BOTH spawn tracks without false rejection");
				uint32_t validAtBirth = 0;
				for (uint32_t i = 0; i < birthSet.count; ++i)
				{
					if (birthSet.tracks[i].confidence >= cfg.minConfidence)
						++validAtBirth;
				}
				Assert::AreEqual(2u, validAtBirth,
					L"Both genuine 120+ px/f fast balls (solid SNR, consistent area) must pass M5 birth plausibility immediately");
			}

			// Also verify pixel-rendered 122 px/f fast slapshot/serve end-to-end through FastObjectTracker (4K25 / 1080p30):
			{
				SceneRecipe fastRec;
				fastRec.srcW = 1920;
				fastRec.srcH = 1080;
				fastRec.numFrames = 7;
				fastRec.fps = 30.0; // v_max = 2 * 1920 / 30 = 128 px/frame -> 121 px/frame serve!
				fastRec.shutterFraction = 0.20;
				fastRec.surface = SurfaceKind::TennisCourt;
				fastRec.camPanVxPxFrame = 4.0;
				fastRec.grainSigma = 0.004;
				fastRec.seed = 2026112755ull;

				BallSpec serve;
				serve.id = 1;
				serve.expectedType = TrajectoryType::LinearGlide;
				serve.radiusPx = 4.5;
				serve.x0 = 240.0;
				serve.y0 = 420.0;
				serve.vx0 = 3600.0; // 120.0 px/frame X
				serve.vy0 = 480.0;  //  16.0 px/frame Y -> 121.1 px/frame total!
				serve.baseY = 0.96f;
				serve.baseCb = -0.18f;
				serve.baseCr = 0.14f;
				fastRec.balls.push_back(serve);

				const SynthSequence fastSeq = RenderSequence(fastRec);
				const auto tracked = RunTrackerWithLookAhead(fastSeq, cfg, 2, true);
				Assert::IsTrue(tracked.size() >= 3u);
				Assert::AreEqual(1u, tracked[0].diag.validTracks,
					L"End-to-end rendered 121 px/f fast serve must lock Valid immediately on frame 0 under W_a=2 look-ahead");
				const double velErr = std::hypot(
					tracked[0].tracks[0].vx - fastSeq.frames[1].gtBalls[0].vx,
					tracked[0].tracks[0].vy - fastSeq.frames[1].gtBalls[0].vy);
				Assert::IsTrue(velErr < 2.0, L"121 px/f fast serve velocity error must stay < 2.0 px");
			}

			// -----------------------------------------------------------------
			// 2. Marginal Long-Jump Clutter (280 px/f on 4K25 where maxJump = 307.2 px/f):
			//    Verify BOTH Bonferroni marginal-SNR rejection AND 2.0x inconsistent-area rejection,
			//    backed by same-input unprotected single-threshold negative controls!
			// -----------------------------------------------------------------
			CameraModel::Rect pic4k;
			pic4k.left = 0; pic4k.top = 0; pic4k.right = 3840; pic4k.bottom = 2160;
			constexpr double kDt25 = 1.0 / 25.0; // maxJump = 2.0 * 3840 * 0.04 = 307.2 px/frame (> 280 px/frame!)

			// 2A. Marginal-SNR (intSnr = 4.18) 280 px/f clutter jump:
			//     k_eff = sqrt(3^2 + 2 * ln(1 + 280 / 3.0)) = 4.253 > 4.18 -> rejected at seed pairing!
			{
				FrameObservation margObs[3];
				for (int f = 0; f < 3; ++f)
				{
					margObs[f].frameIndex = static_cast<uint64_t>(f);
					margObs[f].timestampSec = static_cast<double>(f) * kDt25;
					margObs[f].dtFromPrevSec = kDt25;
					margObs[f].camPrevToCur = IdentityHomography();
					margObs[f].camPrevUsable = true;
					margObs[f].picture = pic4k;
					margObs[f].blobCount = 1;
					margObs[f].blobs[0] = makeSynthBlob(500.0f + 280.0f * f, 700.0f, 3.0f, 6.0f, 4.18f, 1, 1.1f);
					margObs[f].valid = true;
				}

				// Mandatory Same-Input Negative Control: unprotected single-threshold birth ACCEPTS the 280 px/f clutter jump!
				Assert::IsTrue(unprotectedSingleThresholdAccepts3FrameBirth(margObs, pic4k),
					L"Negative control: unprotected single-threshold birth accepts 280 px/f marginal-SNR (4.18 sigma) clutter");

				TrajectoryTracker margTraj;
				for (int f = 0; f < 3; ++f)
					margTraj.PushFrame(cfg, margObs[f]);
				FastObjectTrackSet margOut;
				margOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(margTraj.ResolveAt(cfg, 2, margOut));
				Assert::AreEqual(0u, margOut.count,
					L"M5 Bonferroni spatial-trial gate must reject 280 px/f marginal-SNR (4.18 < 4.253) clutter at birth");
			}

			// 2B. Borderline-SNR (intSnr = 4.80) 280 px/f 3-frame jump:
			//     Passes 4.253 seed pairing, but ResolveAt winCount==3 confidence = 1 - 4.253/4.80 = 0.114 < 0.25 -> Uncertain!
			{
				FrameObservation borderObs[3];
				for (int f = 0; f < 3; ++f)
				{
					borderObs[f].frameIndex = static_cast<uint64_t>(f);
					borderObs[f].timestampSec = static_cast<double>(f) * kDt25;
					borderObs[f].dtFromPrevSec = kDt25;
					borderObs[f].camPrevToCur = IdentityHomography();
					borderObs[f].camPrevUsable = true;
					borderObs[f].picture = pic4k;
					borderObs[f].blobCount = 1;
					borderObs[f].blobs[0] = makeSynthBlob(500.0f + 280.0f * f, 900.0f, 3.0f, 6.0f, 4.80f, 1, 1.3f);
					borderObs[f].valid = true;
				}
				Assert::IsTrue(unprotectedSingleThresholdAccepts3FrameBirth(borderObs, pic4k),
					L"Negative control: unprotected growSigma=3.0 gives conf=0.375 >= 0.25 and locks Valid on 4.8-sigma 280 px/f jump");

				TrajectoryTracker borderTraj;
				for (int f = 0; f < 3; ++f)
					borderTraj.PushFrame(cfg, borderObs[f]);
				FastObjectTrackSet borderOut;
				borderOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(borderTraj.ResolveAt(cfg, 2, borderOut));
				for (uint32_t i = 0; i < borderOut.count; ++i)
				{
					Assert::IsTrue(borderOut.tracks[i].confidence < cfg.minConfidence,
						L"M5 ResolveAt winCount==3 Bonferroni snrMargin must keep confidence < minConfidence (Uncertain) on 4.8-sigma 280 px/f jump");
				}
			}

			// 2C. Inconsistent-Area Speck-to-Limb Clutter Jump at 280 px/f (r = 2.4 -> 6.1 -> 6.3 px, rRatio = 2.54 > 2.0):
			//     |dr| = 3.7 px passes legacy dRad2 <= 16.0 (3.7^2 / 1.08 = 12.7 <= 16.0), so unprotected birth ACCEPTS it!
			{
				const float radii[3] = { 2.4f, 6.1f, 6.3f };
				const float areas[3] = { 4.5f, 29.0f, 31.0f };
				FrameObservation sizeMismatchObs[3];
				for (int f = 0; f < 3; ++f)
				{
					sizeMismatchObs[f].frameIndex = static_cast<uint64_t>(f);
					sizeMismatchObs[f].timestampSec = static_cast<double>(f) * kDt25;
					sizeMismatchObs[f].dtFromPrevSec = kDt25;
					sizeMismatchObs[f].camPrevToCur = IdentityHomography();
					sizeMismatchObs[f].camPrevUsable = true;
					sizeMismatchObs[f].picture = pic4k;
					sizeMismatchObs[f].blobCount = 1;
					// Isoluminant polarity=0 (or conserved flux) speck jumping onto larger limb clutter
					sizeMismatchObs[f].blobs[0] = makeSynthBlob(
						600.0f + 280.0f * f, 1100.0f, radii[f], areas[f], 9.0f, 0, 0.0f);
					sizeMismatchObs[f].valid = true;
				}

				Assert::IsTrue(unprotectedSingleThresholdAccepts3FrameBirth(sizeMismatchObs, pic4k),
					L"Negative control: legacy dRad2 <= 16.0 without 2.0x birth size-ratio gate accepts 6.4x area jump (r=2.4 -> 6.1 px)");

				TrajectoryTracker sizeTraj;
				for (int f = 0; f < 3; ++f)
					sizeTraj.PushFrame(cfg, sizeMismatchObs[f]);
				FastObjectTrackSet sizeOut;
				sizeOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(sizeTraj.ResolveAt(cfg, 2, sizeOut));
				Assert::AreEqual(0u, sizeOut.count,
					L"M5 2.0x geometric birth size-consistency gate must reject 280 px/f speck-to-limb clutter jump at birth");
			}
		}

		TEST_METHOD(M6RedTeamBirthRadiusQuantSlackLocksTinyBlurredBallAndRejectsLimbJump)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Config cfg;
			cfg.enabled = true;

			auto makeSynthBlob = [](float cx, float cy, float radiusPx, float areaHalfPx, float intSnr,
				int8_t polarity, float flux, float streakLenPx = 0.0f, float streakAngleRad = 0.0f, float meanBg = 0.30f)
			{
				BlobCandidate b;
				b.cx = cx;
				b.cy = cy;
				b.radiusPx = radiusPx;
				b.areaHalfPx = areaHalfPx;
				b.peakSnr = intSnr;
				b.intSnr = intSnr;
				b.lumaIntSnr = intSnr;
				b.polarity = polarity;
				b.flux = flux;
				b.streakLenPx = streakLenPx;
				b.streakAngleRad = streakAngleRad;
				b.meanBgLuma = meanBg;
				b.maskBox.left = static_cast<int>(std::floor(cx - std::fmax(1.0f, radiusPx)));
				b.maskBox.top = static_cast<int>(std::floor(cy - std::fmax(1.0f, radiusPx)));
				b.maskBox.right = static_cast<int>(std::ceil(cx + std::fmax(1.0f, radiusPx)));
				b.maskBox.bottom = static_cast<int>(std::ceil(cy + std::fmax(1.0f, radiusPx)));
				MaskClear(b.maskBits);
				for (int my = 0; my < kMaskDim; ++my)
					for (int mx = 0; mx < kMaskDim; ++mx)
						MaskSetBit(b.maskBits, mx, my);
				b.hasMaskBits = true;
				return b;
			};

			// Pre-M6 strict 2.0x unconfirmed birth gate (WITHOUT M6-2's +1.0 src px Nyquist discretization slack):
			auto preM6StrictRatioAcceptsBirthSeed = [](const BlobCandidate& b0, const BlobCandidate& b1) -> bool
			{
				const double r0 = std::fmax(1.0, static_cast<double>(b0.radiusPx));
				const double r1 = std::fmax(1.0, static_cast<double>(b1.radiusPx));
				const double ratio = (r0 >= r1) ? (r0 / r1) : (r1 / r0);
				return ratio <= 2.0;
			};

			// Legacy pre-M5/M6 variance-only radius gate (dRad2 <= 16.0 without any 2x geometric ratio bound):
			auto legacyDRad2OnlyAcceptsBirthSeed = [](const BlobCandidate& b0, const BlobCandidate& b1) -> bool
			{
				const double sigObs = std::fmax(0.5 * static_cast<double>(b1.radiusPx) / std::fmax(1.0, static_cast<double>(b1.intSnr)), kInvSqrt12);
				const double varR = sigObs * sigObs + 1.0;
				const double dr = static_cast<double>(b1.radiusPx) - static_cast<double>(b0.radiusPx);
				return (dr * dr) / varR <= 16.0;
			};

			// -----------------------------------------------------------------
			// 1A. Synthetic Tiny 1.5 -> 3.6 px Blurred Ball (2.40x ratio, within 2*1.5 + 1.0 = 4.0 px):
			//     Must lock Valid immediately at frame 2, whereas strict 2.0x negative control rejects it!
			// -----------------------------------------------------------------
			{
				CameraModel::Rect pic4k;
				pic4k.left = 0; pic4k.top = 0; pic4k.right = 3840; pic4k.bottom = 2160;
				constexpr double kDt60 = 1.0 / 60.0;
				const float radii[3] = { 1.5f, 3.6f, 3.5f };
				const float areas[3] = { 4.0f, 8.0f, 8.0f };
				const float streakAng = std::atan2(14.0f, 78.0f);

				FrameObservation tinyObs[3];
				for (int f = 0; f < 3; ++f)
				{
					tinyObs[f].frameIndex = static_cast<uint64_t>(f);
					tinyObs[f].timestampSec = static_cast<double>(f) * kDt60;
					tinyObs[f].dtFromPrevSec = kDt60;
					tinyObs[f].camPrevToCur = IdentityHomography();
					tinyObs[f].camPrevUsable = true;
					tinyObs[f].picture = pic4k;
					tinyObs[f].blobCount = 1;
					tinyObs[f].blobs[0] = makeSynthBlob(
						320.0f + 78.0f * f, 440.0f + 14.0f * f,
						radii[f], areas[f], 11.5f, 1, 2.4f, 16.0f, streakAng);
					tinyObs[f].valid = true;
				}

				// Mandatory Same-Input Negative Control: pre-M6 strict 2.0x gate rejects 1.5 -> 3.6 px (2.40x > 2.0)!
				Assert::IsFalse(preM6StrictRatioAcceptsBirthSeed(tinyObs[0].blobs[0], tinyObs[1].blobs[0]),
					L"Negative control: strict 2.0x birth gate without +1.0 px quantization slack rejects tiny 1.5 -> 3.6 px ball");

				TrajectoryTracker tinyTraj;
				for (int f = 0; f < 3; ++f)
					tinyTraj.PushFrame(cfg, tinyObs[f]);
				FastObjectTrackSet tinyOut;
				tinyOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(tinyTraj.ResolveAt(cfg, 2, tinyOut));
				Assert::AreEqual(1u, tinyOut.count);
				Assert::AreEqual(1u, tinyOut.diag.validTracks,
					L"M6-2: tiny 1.5 -> 3.6 px blurred ball (<= 2*1.5 + 1.0 = 4.0 px) must lock Valid immediately at birth");
				Assert::AreEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(tinyOut.tracks[0].state));
				Assert::AreEqual(78.0f, tinyOut.tracks[0].vx, 0.25f);
				Assert::AreEqual(14.0f, tinyOut.tracks[0].vy, 0.25f);
			}

			// -----------------------------------------------------------------
			// 1B. End-to-End Pixel-Rendered Sub-2px Blurred Streak Through Stage A + FastObjectTracker:
			//     1-row half-res streak (r_est = 1.155 px) -> 3-row straddled blur (r_est = 3.141 px, 2.72x > 2.0)!
			// -----------------------------------------------------------------
			{
				const int hw = 480, hh = 270;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				std::vector<std::vector<float>> yFrames(5, std::vector<float>(n, 0.25f));

				// Frame 1 (target t=0): 4-sample horizontal streak on row hy=130 -> exact r_est = 2*sqrt(1/3) = 1.155 src px
				for (int dx = 0; dx < 4; ++dx)
					yFrames[1][130u * hw + static_cast<size_t>(100 + dx)] = 0.55f;
				// Frames 2 & 3 (targets t=1, 2): +24 src px/frame step (<= 32 px/f 960p60 maxSpeed) straddling rows 129..131 -> r_est = 3.141 src px (2.72x > 2.0, <= 3.31!)
				for (int fi = 2; fi <= 3; ++fi)
				{
					const int xBase = 100 + 12 * (fi - 1);
					for (int dx = 0; dx < 4; ++dx)
					{
						yFrames[fi][129u * hw + static_cast<size_t>(xBase + dx)] = 0.33f;
						yFrames[fi][130u * hw + static_cast<size_t>(xBase + dx)] = 0.39f;
						yFrames[fi][131u * hw + static_cast<size_t>(xBase + dx)] = 0.33f;
					}
				}

				Config lumaCfg = cfg;
				lumaCfg.enableChromaResidual = false;
				lumaCfg.enableMaskedRefine = false;

				FastObjectTracker pxTracker;
				ResidualOutput stageABlobs[3];
				for (int t = 0; t < 3; ++t)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(t);
					tfi.timestampSec = static_cast<double>(t) / 60.0;
					tfi.dtFromPrevSec = 1.0 / 60.0;
					tfi.residual.lumaPrev = yFrames[t].data();
					tfi.residual.lumaCur = yFrames[t + 1].data();
					tfi.residual.lumaNext = yFrames[t + 2].data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = 0.005;
					Assert::IsTrue(pxTracker.PushFrame(lumaCfg, tfi, &stageABlobs[t]));
					Assert::AreEqual(1u, stageABlobs[t].blobCount);
				}

				// Verify Stage A deconvolved radii genuinely trigger the > 2.0x lattice discretization ratio on real pixels!
				Assert::IsFalse(preM6StrictRatioAcceptsBirthSeed(stageABlobs[0].blobs[0], stageABlobs[1].blobs[0]),
					L"Negative control: Stage A deconvolved radii (1.155 -> 3.141 px, 2.72x) fail strict 2.0x birth gate");

				FastObjectTrackSet pxResolved;
				Assert::IsTrue(pxTracker.ResolveAt(lumaCfg, 0, nullptr, pxResolved));
				Assert::AreEqual(1u, pxResolved.diag.validTracks,
					L"End-to-end rendered sub-2px blurred streak must lock Valid immediately on frame 0 with look-ahead");
				Assert::AreEqual(24.0f, pxResolved.tracks[0].vx, 0.25f);
			}

			// -----------------------------------------------------------------
			// 2. Speck-to-Limb Clutter Jump (2.4 -> 6.1 px, 6.1 > 2*2.4 + 1.0 = 5.8 px)
			//    and Over-Slack Jump (1.5 -> 4.3 px, 4.3 > 4.0 px) Stay Strictly Rejected!
			// -----------------------------------------------------------------
			{
				CameraModel::Rect pic4k;
				pic4k.left = 0; pic4k.top = 0; pic4k.right = 3840; pic4k.bottom = 2160;
				constexpr double kDt25 = 1.0 / 25.0;

				const float limbRadii[3] = { 2.4f, 6.1f, 6.2f };
				FrameObservation limbObs[3], overSlackObs[3];
				for (int f = 0; f < 3; ++f)
				{
					limbObs[f].frameIndex = static_cast<uint64_t>(f);
					limbObs[f].timestampSec = static_cast<double>(f) * kDt25;
					limbObs[f].dtFromPrevSec = kDt25;
					limbObs[f].camPrevToCur = IdentityHomography();
					limbObs[f].camPrevUsable = true;
					limbObs[f].picture = pic4k;
					limbObs[f].blobCount = 1;
					limbObs[f].blobs[0] = makeSynthBlob(600.0f + 260.0f * f, 1000.0f, limbRadii[f], 28.0f, 9.5f, 0, 0.0f);
					limbObs[f].valid = true;

					overSlackObs[f] = limbObs[f];
					overSlackObs[f].blobs[0] = makeSynthBlob(
						600.0f + 120.0f * f, 1200.0f, (f == 0) ? 1.5f : 4.3f, 18.0f, 9.5f, 0, 0.0f);
				}

				// Mandatory Same-Input Negative Control: legacy dRad2 <= 16.0 accepts BOTH 2.4 -> 6.1 and 1.5 -> 4.3 jumps!
				Assert::IsTrue(legacyDRad2OnlyAcceptsBirthSeed(limbObs[0].blobs[0], limbObs[1].blobs[0]),
					L"Negative control: legacy dRad2 <= 16.0 accepts 2.4 -> 6.1 px speck-to-limb jump");
				Assert::IsTrue(legacyDRad2OnlyAcceptsBirthSeed(overSlackObs[0].blobs[0], overSlackObs[1].blobs[0]),
					L"Negative control: legacy dRad2 <= 16.0 accepts 1.5 -> 4.3 px jump");

				TrajectoryTracker limbTraj, overTraj;
				for (int f = 0; f < 3; ++f)
				{
					limbTraj.PushFrame(cfg, limbObs[f]);
					overTraj.PushFrame(cfg, overSlackObs[f]);
				}
				FastObjectTrackSet limbOut, overOut;
				limbOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				overOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(limbTraj.ResolveAt(cfg, 2, limbOut));
				Assert::IsTrue(overTraj.ResolveAt(cfg, 2, overOut));
				Assert::AreEqual(0u, limbOut.count, L"M6-2 must still reject 2.4 -> 6.1 px (> 5.8 px) speck-to-limb clutter jump");
				Assert::AreEqual(0u, overOut.count, L"M6-2 must reject 1.5 -> 4.3 px (> 4.0 px) jump beyond +1.0 px slack");
			}

			// -----------------------------------------------------------------
			// 3. M6-3 Q4 (scale = 4.0) (scale/2)^2 Flux Normalization Matches P1 (scale = 2.0)
			//    and Enforces Scale-Invariant Unconfirmed Polarity-Flip Veto!
			// -----------------------------------------------------------------
			{
				auto extractSingleSquareBall = [&](int w, int h, float scaleVal, float bgY, float ballY) -> BlobCandidate
				{
					const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
					std::vector<float> bgPlane(n, bgY), curPlane(n, bgY);
					std::vector<float> bgCb(n, 0.0f), curCb(n, 0.0f), bgCr(n, 0.0f), curCr(n, 0.0f);
					// 16x16 source-px square at [320, 336) x [256, 272) (exact 8x8 at P1, 4x4 at Q4):
					for (int iy = 0; iy < h; ++iy)
					{
						const double sy = (static_cast<double>(iy) + 0.5) * static_cast<double>(scaleVal);
						if (sy < 256.0 || sy >= 272.0) continue;
						for (int ix = 0; ix < w; ++ix)
						{
							const double sx = (static_cast<double>(ix) + 0.5) * static_cast<double>(scaleVal);
							if (sx >= 320.0 && sx < 336.0)
							{
								const size_t idx = static_cast<size_t>(iy) * static_cast<size_t>(w) + static_cast<size_t>(ix);
								curPlane[idx] = ballY;
								curCb[idx] = -0.12f;
								curCr[idx] = 0.16f;
							}
						}
					}
					Config c = cfg;
					c.enableChromaResidual = true;
					ResidualInput in;
					in.lumaPrev = bgPlane.data(); in.lumaCur = curPlane.data(); in.lumaNext = bgPlane.data();
					in.cbPrev = bgCb.data();      in.cbCur = curCb.data();      in.cbNext = bgCb.data();
					in.crPrev = bgCr.data();      in.crCur = curCr.data();      in.crNext = bgCr.data();
					in.width = w; in.height = h;
					in.sourceScale = scaleVal;
					in.camPrevToCur = IdentityHomography();
					in.camCurToNext = IdentityHomography();
					in.camPrevUsable = true; in.camNextUsable = true;
					in.uniformGrainSigma = 0.005;
					in.uniformChromaGrainSigma = 0.005;
					ResidualWorkspace ws;
					ResidualOutput out;
					Assert::IsTrue(DetectFastObjectBlobs(c, in, ws, out));
					Assert::AreEqual(1u, out.blobCount);
					return out.blobs[0];
				};

				const BlobCandidate p1Bright = extractSingleSquareBall(960, 540, 2.0f, 0.30f, 0.70f); // +0.40 contrast
				const BlobCandidate q4Bright = extractSingleSquareBall(480, 270, 4.0f, 0.30f, 0.70f); // +0.40 contrast
				Assert::AreEqual(64.0f, p1Bright.areaHalfPx, 1e-4f);
				Assert::AreEqual(64.0f, q4Bright.areaHalfPx, 1e-4f);
				Assert::AreEqual(p1Bright.flux, q4Bright.flux, 1e-4f,
					L"M6-3: Q4 (scale=4) luma flux scaled by (scale/2)^2 must match P1 (scale=2) identically");
				Assert::AreEqual(p1Bright.chromaFlux, q4Bright.chromaFlux, 1e-4f,
					L"M6-3: Q4 (scale=4) chromaFlux scaled by (scale/2)^2 must match P1 (scale=2) identically");

				// Behavioral Stage-B proof on luma-only unconfirmed polarity flip:
				// Frame 0 is bright (+0.40 contrast on bg = 0.30, avgContrast = 0.40).
				// Frame 1 & 2 are opposite-polarity dark clutter (-0.40 contrast) on a MILD bg shift (bg = 0.46 -> bgShift = 0.16 < 0.40).
				CameraModel::Rect pic1080;
				pic1080.left = 0; pic1080.top = 0; pic1080.right = 1920; pic1080.bottom = 1080;
				Config lumaTrackCfg = cfg;
				lumaTrackCfg.enableChromaResidual = false;

				auto runQ4PolarityFlipCase = [&](float fluxMult, float f12BgLuma) -> uint32_t
				{
					TrajectoryTracker trk;
					for (int f = 0; f < 3; ++f)
					{
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = static_cast<double>(f) / 60.0;
						obs.dtFromPrevSec = 1.0 / 60.0;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.picture = pic1080;
						obs.blobCount = 1;
						BlobCandidate b = q4Bright;
						b.hasChroma = false;
						b.chromaFlux = 0.0f;
						b.cx = 328.0f + 40.0f * f;
						b.cy = 264.0f;
						if (f == 0)
						{
							b.polarity = 1;
							b.flux = q4Bright.flux * fluxMult;
							b.meanBgLuma = 0.30f;
						}
						else
						{
							b.polarity = -1;
							b.flux = -q4Bright.flux * fluxMult;
							b.meanBgLuma = f12BgLuma;
						}
						obs.blobs[0] = b;
						obs.valid = true;
						trk.PushFrame(lumaTrackCfg, obs);
					}
					FastObjectTrackSet ts;
					ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(trk.ResolveAt(lumaTrackCfg, 2, ts));
					return ts.diag.validTracks;
				};

				// Mandatory Same-Input Negative Control: pre-M6 unscaled Q4 flux (fluxMult = 0.25 -> |flux| = 6.4) shrinks
				// avgContrast 4x to 0.10 < bgShift (0.16), falsely allowing opposite-polarity clutter to lock Valid!
				Assert::AreEqual(1u, runQ4PolarityFlipCase(0.25f, 0.46f),
					L"Negative control: unscaled Q4 flux shrinks avgContrast 4x and falsely accepts opposite-polarity clutter");

				// M6-3 Protected Q4 Flux (fluxMult = 1.0): avgContrast == 0.40 > bgShift (0.16) -> vetoes false polarity flip identically to P1!
				Assert::AreEqual(0u, runQ4PolarityFlipCase(1.0f, 0.46f),
					L"M6-3: (scale/2)^2-normalized Q4 flux must veto false unconfirmed polarity flip on mild bg shift");

				// Genuine full background contrast crossing (bg: 0.30 -> 0.85, bgShift = 0.55 > 0.40) still locks Valid!
				Assert::AreEqual(1u, runQ4PolarityFlipCase(1.0f, 0.85f),
					L"Genuine > 1.0x background luma crossing (shadow -> bright line) must still pair and lock Valid on Q4");
			}
		}
	};
}
