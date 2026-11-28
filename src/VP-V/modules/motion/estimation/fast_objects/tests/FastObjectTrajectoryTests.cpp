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
		// Audit L5 / H1 (2026-11-28): FastObjectTracker::ProcessFrame now resolves the PREVIOUS frame (with look-ahead). These
		// tests were written for the old newest-frame (causal) resolve; this helper keeps exactly that call pattern.
		bool ProcessFrameAtNewest(FastObjects::FastObjectTracker& tracker, const FastObjects::Config& cfg,
			const FastObjects::TrackerFrameInput& in, const FastObjects::TrackerRefinePlanes* rp, FastObjects::FastObjectTrackSet& out)
		{
			const bool pushed = tracker.PushFrame(cfg, in, nullptr);
			const bool resolved = tracker.ResolveAt(cfg, in.frameIndex, rp, out);
			return pushed && resolved;
		}

		// Audit H1: at the newest frame (no look-ahead) a track is Predicted, never Valid. The birth / relock assertions below
		// resolve the newest frame, so they count a lock as Valid OR Predicted; the Valid-only contract has its own tests
		// (FastObjectAuditFixTests).
		uint32_t LockedTracks(const FastObjects::FastObjectTrackSet& s) { return s.diag.validTracks + s.diag.predictedTracks; }
		bool IsLockedState(FastObjects::ValidityState v)
		{
			return v == FastObjects::ValidityState::Valid || v == FastObjects::ValidityState::Predicted;
		}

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
						// Audit M2: the TD veto is one-sided, so a coasting (occluded) ball stays protected; vectors stay zero.
						if (ts.tracks[i].state == ValidityState::Coasting)
							// Review L-d: checked at the TRUE (ground-truth) ball position, not at the track's own centre (always true).
							Assert::IsTrue(IsProtectedForTemporalDetail(ts, gt.cx, gt.cy),
								L"M2: TD protection covers the occluded ball at its true position while the track coasts");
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
			Assert::IsFalse(ProcessFrameAtNewest(offTracker, defaultCfg, tfi0, nullptr, offSet));
			Assert::AreEqual(static_cast<int>(SchedulerMode::Off), static_cast<int>(offSet.mode));
			Assert::IsTrue((offSet.abstainReason & AbstainReason::Disabled) != 0u);
			Assert::AreEqual(std::string("fast_objects: off"), offSet.FormatStatus());

			Config origCfg;
			origCfg.enabled = true;
			origCfg.originalPathway = true;
			Assert::IsFalse(ProcessFrameAtNewest(offTracker, origCfg, tfi0, nullptr, offSet));
			Assert::AreEqual(static_cast<int>(SchedulerMode::Off), static_cast<int>(offSet.mode));
			Assert::IsTrue((offSet.abstainReason & AbstainReason::OriginalPathway) != 0u);
			Assert::AreEqual(std::string("fast_objects: off (original pathway)"), offSet.FormatStatus());

			// 2. Dormant / Active scheduler + OverloadArbiter budget shedding!
			Config activeCfg;
			activeCfg.enabled = true;
			activeCfg.dormantSkipAlternateFrames = true;   // audit L3: idle Dormant scans every frame unless this is set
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
				const bool okq = ProcessFrameAtNewest(schedTracker, activeCfg, qIn, nullptr, qs);
				Assert::IsTrue(okq || qs.diag.scanSkippedDormant, L"a quiet frame resolves, or was skipped (bridged) by Dormant");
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
				ProcessFrameAtNewest(schedTracker, activeCfg, wakeIn, nullptr, wakeSet);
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
			ProcessFrameAtNewest(schedTracker, activeCfg, wakeIn, nullptr, wakeSet);
			Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT2), static_cast<int>(wakeSet.mode));

			schedTracker.SetBudgetTier(SchedulerMode::ShedBudget);
			wakeIn.frameIndex = 23;
			wakeIn.timestampSec = 23.0 / 60.0;
			Assert::IsFalse(ProcessFrameAtNewest(schedTracker, activeCfg, wakeIn, nullptr, wakeSet));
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
				Assert::AreEqual(1u, LockedTracks(tinyOut),
					L"M6-2: tiny 1.5 -> 3.6 px blurred ball (<= 2*1.5 + 1.0 = 4.0 px) must lock Valid immediately at birth");
				Assert::IsTrue(IsLockedState(tinyOut.tracks[0].state));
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
				// Review MEDIUM-1: frames 1 and 2 are in the ring, so frame 0 has look-ahead and the track must be Valid (not Predicted).
				Assert::AreEqual(1u, pxResolved.diag.validTracks,
					L"End-to-end rendered sub-2px blurred streak must lock Valid immediately on frame 0 with look-ahead");
				Assert::AreEqual(0u, pxResolved.diag.predictedTracks, L"with look-ahead the streak is never only Predicted");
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
					return LockedTracks(ts);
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

		// =====================================================================
		// Milestone 7 Independent Carbon High Synthetic Red-Team Test Suite
		// =====================================================================

		TEST_METHOD(M7RedTeamOcclusionCoastingOneFrameRelockAndOverflowBridge)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Config cfg;
			cfg.enabled = true;

			CameraModel::Rect pic;
			pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;
			constexpr double kDt = 1.0 / 60.0;

			auto makeArcBlob = [](float cx, float cy, bool nearObj, float r = 5.5f, float snr = 16.0f, float area = 24.0f, float flux = 14.0f) -> BlobCandidate
			{
				BlobCandidate b;
				b.cx = cx;
				b.cy = cy;
				b.radiusPx = r;
				b.areaHalfPx = area;
				b.peakSnr = snr;
				b.intSnr = snr;
				b.lumaIntSnr = snr;
				b.polarity = 1;
				b.flux = flux;
				b.meanBgLuma = 0.30f;
				b.nearLargeObject = nearObj;
				b.maskBox.left = static_cast<int>(std::floor(cx - 6.0f));
				b.maskBox.top = static_cast<int>(std::floor(cy - 6.0f));
				b.maskBox.right = static_cast<int>(std::ceil(cx + 6.0f));
				b.maskBox.bottom = static_cast<int>(std::ceil(cy + 6.0f));
				MaskClear(b.maskBits);
				for (int my = 0; my < kMaskDim; ++my)
					for (int mx = 0; mx < kMaskDim; ++mx)
						MaskSetBit(b.maskBits, mx, my);
				b.hasMaskBits = true;
				return b;
			};

			// -----------------------------------------------------------------
			// 1. Pre-Occlusion Jersey-Edge Clipping + 4-Frame P8 Occlusion Coasting:
			//    0 vectors while Coasting, synchronous P8 raw-pointer clear, exact Frame-1
			//    Valid relock with same ID & kOcclusionRelock, and 5-frame caught-ball cap!
			// -----------------------------------------------------------------
			{
				const int gw = 120, gh = 68;
				const size_t gn = static_cast<size_t>(gw) * static_cast<size_t>(gh);
				std::vector<uint8_t> playerLabels(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
				std::vector<uint8_t> tempExcluded(gn, 0u);
				// Mark P8 Label::Object player spanning x in [480, 640) (gbx 30..39), y in [432, 672) (gby 27..41)
				// covering frames 5..8 (x = 500, 536, 572, 608):
				for (int gby = 27; gby <= 41; ++gby)
					for (int gbx = 30; gbx <= 39; ++gbx)
						playerLabels[static_cast<size_t>(gby) * static_cast<size_t>(gw) + static_cast<size_t>(gbx)] =
							static_cast<uint8_t>(CameraModel::Label::Object);

				// Broadcast parabolic lob: ay = 4500 px/s^2 (0.5 * ay * dt^2 = 0.625 px/f^2 <= maxPhysAccel 8640 px/s^2).
				auto evalTrueArc = [](int f, float& outX, float& outY)
				{
					outX = 320.0f + 36.0f * static_cast<float>(f);
					outY = 540.0f - 10.0f * static_cast<float>(f) + 0.625f * static_cast<float>(f * f);
				};

				// Mandatory Same-Input Negative Control (pre-M7 raw 2/3-point finite-difference coasting + 3-frame repay):
				// Frame 4's half-disc jersey-clipped sliver (-1.1 px X, +1.6 px Y) biases raw 3-point finite-difference
				// velocity/acceleration across the 4-frame coast (frames 5..8) by > 30 px AND pre-M7 fixed backSpan=6
				// loses pre-occlusion Ballistic support on frame 9 -> 0 valid tracks on emergence frame 1!
				{
					float x2 = 0.0f, y2 = 0.0f, x3 = 0.0f, y3 = 0.0f, x4 = 0.0f, y4 = 0.0f, x9 = 0.0f, y9 = 0.0f;
					evalTrueArc(2, x2, y2);
					evalTrueArc(3, x3, y3);
					evalTrueArc(4, x4, y4);
					evalTrueArc(9, x9, y9);
					const double x4Clipped = static_cast<double>(x4) - 1.1;
					const double y4Clipped = static_cast<double>(y4) + 1.6;
					const double vx34 = (x4Clipped - static_cast<double>(x3)) / kDt;
					const double vy34 = (y4Clipped - static_cast<double>(y3)) / kDt;
					const double vx23 = (static_cast<double>(x3) - static_cast<double>(x2)) / kDt;
					const double vy23 = (static_cast<double>(y3) - static_cast<double>(y2)) / kDt;
					const double axNaive = (vx34 - vx23) / kDt;
					const double ayNaive = (vy34 - vy23) / kDt;
					const double dtCoast = 5.0 * kDt; // Frame 4 -> Frame 9
					const double naivePredX = x4Clipped + vx34 * dtCoast + 0.5 * axNaive * dtCoast * dtCoast;
					const double naivePredY = y4Clipped + vy34 * dtCoast + 0.5 * ayNaive * dtCoast * dtCoast;
					const double naiveMissPx = std::hypot(static_cast<double>(x9) - naivePredX, static_cast<double>(y9) - naivePredY);
					Assert::IsTrue(naiveMissPx > 32.0,
						L"Negative control: pre-M7 3-point finite difference amplifies half-disc jersey clip into > 32 px miss across 4-frame occlusion");

					// Fresh post-occlusion seed negative control (without M7-2 relock): frame 9 alone has winCount==1 -> 0 valid tracks!
					TrajectoryTracker freshPostOcc;
					FrameObservation f9Only;
					f9Only.frameIndex = 9;
					f9Only.timestampSec = 9.0 * kDt;
					f9Only.dtFromPrevSec = kDt;
					f9Only.camPrevToCur = IdentityHomography();
					f9Only.camPrevUsable = true;
					f9Only.picture = pic;
					f9Only.blobCount = 1;
					f9Only.blobs[0] = makeArcBlob(x9, y9, false);
					f9Only.valid = true;
					freshPostOcc.PushFrame(cfg, f9Only);
					FastObjectTrackSet freshSet;
					freshSet.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(freshPostOcc.ResolveAt(cfg, 9, freshSet));
					Assert::AreEqual(0u, LockedTracks(freshSet),
						L"Negative control: broken track forced to re-birth after occlusion emits 0 valid tracks on emergence frame 1");
				}

				TrajectoryTracker relockTraj;
				TrajectoryTracker caughtTraj;
				uint32_t lockedId = 0;

				for (int f = 0; f <= 11; ++f)
				{
					float tx = 0.0f, ty = 0.0f;
					evalTrueArc(f, tx, ty);

					std::vector<uint8_t> localLabels = playerLabels;
					std::vector<uint8_t> localExcluded = tempExcluded;

					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = static_cast<double>(f) * kDt;
					obs.dtFromPrevSec = kDt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.15;
					obs.picture = pic;
					obs.blockLabels = localLabels.data();
					obs.blockExcluded = localExcluded.data();
					obs.guardGridW = gw;
					obs.guardGridH = gh;
					obs.guardBlockSrcPx = 16.0;
					obs.valid = true;

					if (f <= 3 || f >= 9)
					{
						obs.blobCount = 1;
						obs.blobs[0] = makeArcBlob(tx, ty, false);
					}
					else if (f == 4)
					{
						obs.blobCount = 1;
						// Half-disc visible sliver grazing P8 player edge (4R/(3*pi) centroid shift, reduced sliver SNR/area):
						obs.blobs[0] = makeArcBlob(tx - 1.1f, ty + 1.6f, true, 4.2f, 4.5f, 12.0f, 7.0f);
					}
					else
					{
						obs.blobCount = 0; // Frames 5..8 occluded behind P8 player!
					}

					relockTraj.PushFrame(cfg, obs);

					// Poison temporary caller buffers immediately after PushFrame to verify non-owning pointers were nulled!
					std::fill(localLabels.begin(), localLabels.end(), static_cast<uint8_t>(0xFFu));
					std::fill(localExcluded.begin(), localExcluded.end(), static_cast<uint8_t>(0xFFu));

					// Twin caught-ball tracker: stays hidden in P8 mask on frame 9 too (5th occluded frame > the kOcclusionCoastSec ceiling = 4 f at 60p)!
					if (f <= 9)
					{
						std::vector<uint8_t> caughtLabels(gn, static_cast<uint8_t>(CameraModel::Label::Object));
						FrameObservation cObs = obs;
						cObs.blockLabels = caughtLabels.data();
						cObs.blockExcluded = nullptr;
						if (f == 9)
							cObs.blobCount = 0;
						caughtTraj.PushFrame(cfg, cObs);
					}

					if (f == 3)
					{
						FastObjectTrackSet ts3;
						ts3.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
						Assert::IsTrue(relockTraj.ResolveAt(cfg, 3, ts3));
						Assert::AreEqual(1u, LockedTracks(ts3));
						lockedId = ts3.tracks[0].id;
						Assert::IsTrue(lockedId > 0u);
					}
					else if (f >= 5 && f <= 8)
					{
						FastObjectTrackSet coastSet;
						coastSet.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
						Assert::IsTrue(relockTraj.ResolveAt(cfg, static_cast<uint64_t>(f), coastSet));
						Assert::AreEqual(0u, LockedTracks(coastSet),
							L"Coasting track behind P8 player must emit ZERO valid tracks");
						Assert::AreEqual(1u, coastSet.diag.coastingTracks,
							L"Confirmed track must remain alive in Coasting state across 4 P8-occluded frames");
						Assert::AreEqual(static_cast<int>(ValidityState::Coasting), static_cast<int>(coastSet.tracks[0].state));
						Assert::AreEqual(lockedId, coastSet.tracks[0].id);
						Assert::AreEqual(0.0f, coastSet.tracks[0].vx, 0.0f);
						Assert::AreEqual(0.0f, coastSet.tracks[0].vy, 0.0f);
						Assert::AreEqual(0.0f, coastSet.tracks[0].confidence, 0.0f);
						float svx = 1.0f, svy = 1.0f;
						bool disocc = false;
						Assert::IsFalse(SampleObjectVector(coastSet, tx, ty, 0.0f, svx, svy, disocc),
							L"SampleObjectVector must emit ZERO vectors while track is Coasting");
					}
					else if (f == 9)
					{
						// Exact Frame 1 of emergence (causal W_a == 0): MUST immediately lock Valid with same ID & kOcclusionRelock!
						FastObjectTrackSet relockSet;
						relockSet.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
						Assert::IsTrue(relockTraj.ResolveAt(cfg, 9, relockSet));
						Assert::AreEqual(1u, LockedTracks(relockSet),
							L"M7-2: confirmed ball emerging after 4-frame P8 occlusion must re-lock Valid on EXACT frame 1");
						Assert::AreEqual(lockedId, relockSet.tracks[0].id,
							L"M7-2: 1-frame occlusion relock must preserve exact pre-occlusion track ID");
						Assert::IsTrue(IsLockedState(relockSet.tracks[0].state));
						Assert::IsTrue((relockSet.tracks[0].flags & TrackFlags::kOcclusionRelock) != 0u,
							L"M7-2: frame-1 emergence must visibly set TrackFlags::kOcclusionRelock (Rule 4)");

						// Caught-ball twin at 5th occluded frame (> the kOcclusionCoastSec ceiling = 4 f at 60p) must be pruned promptly!
						Assert::IsFalse(caughtTraj.HasActiveOrCoastingTracks(),
							L"M7-2: P8-occluded ball caught for > 4 frames must retire promptly instead of coasting 200 ms");
					}
					else if (f == 11)
					{
						FastObjectTrackSet nextSet;
						nextSet.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
						Assert::IsTrue(relockTraj.ResolveAt(cfg, 10, nextSet));
						Assert::AreEqual(1u, LockedTracks(nextSet));
						Assert::AreEqual(lockedId, nextSet.tracks[0].id);
						Assert::AreEqual(0u, (nextSet.tracks[0].flags & TrackFlags::kOcclusionRelock),
							L"kOcclusionRelock must tag only the relock frame itself, not subsequent frames");
					}
				}
			}

			// -----------------------------------------------------------------
			// 2. End-to-End Pixel-Rendered 4-Frame P8 Player Occlusion + 1-Frame ClutterOverflow Bridge!
			// -----------------------------------------------------------------
			{
				SceneRecipe occRec;
				occRec.srcW = 1920;
				occRec.srcH = 1080;
				occRec.numFrames = 15;
				occRec.fps = 60.0;
				occRec.shutterFraction = 0.20;
				occRec.surface = SurfaceKind::HardwoodCourt;
				occRec.camPanVxPxFrame = 8.0; // Non-zero camera pan so dropping a frame breaks homography composition!
				occRec.grainSigma = 0.004;
				occRec.seed = 20261127720ull;

				BallSpec pass;
				pass.id = 1;
				pass.expectedType = TrajectoryType::Ballistic;
				pass.radiusPx = 6.5;
				pass.x0 = 420.0;
				pass.y0 = 540.0;
				pass.vx0 = 1920.0; // +32 px/frame world X
				pass.vy0 = -480.0;
				pass.ay = 2400.0;
				pass.baseY = 0.92f;
				pass.baseCb = -0.14f;
				pass.baseCr = 0.18f;
				pass.textured = true;
				occRec.balls.push_back(pass);

				// Player box [566, 690] x [380, 680]: grazes frame 4 (x=548) and fully occludes 4 frames 5, 6, 7, 8 (x=580, 612, 644, 676)!
				occRec.player.enabled = true;
				occRec.player.wx0 = 566.0;
				occRec.player.wx1 = 690.0;
				occRec.player.wy0 = 380.0;
				occRec.player.wy1 = 680.0;

				const SynthSequence occSeq = RenderSequence(occRec);
				Config pxCfg = cfg;
				pxCfg.enableMaskedRefine = false;

				// 2A. End-to-end 4-frame P8 player occlusion through FastObjectTracker (causal ProcessFrame):
				{
					FastObjectTracker tracker;
					uint32_t preOccId = 0;
					bool sawEmergenceRelock = false;
					const int numTrip = static_cast<int>(occSeq.frames.size()) - 2;
					for (int t = 0; t < numTrip; ++t)
					{
						const int synthFi = t + 1;
						const TrackerFrameInput tfi = BuildTrackerFrameInput(occSeq, synthFi, true);
						FastObjectTrackSet ts;
						Assert::IsTrue(ProcessFrameAtNewest(tracker, pxCfg, tfi, nullptr, ts));
						if (t == 2)
						{
							Assert::AreEqual(1u, LockedTracks(ts));
							preOccId = ts.tracks[0].id;
						}
						if (occSeq.frames[static_cast<size_t>(synthFi)].gtBalls[0].occludedByPlayer)
						{
							Assert::AreEqual(0u, LockedTracks(ts),
								L"End-to-end pixel-rendered P8 player occlusion must emit 0 valid vectors while occluded");
						}
						else if (t >= 8 && !sawEmergenceRelock && LockedTracks(ts) == 1u)
						{
							// Exact 1st visible post-occlusion frame!
							Assert::AreEqual(preOccId, ts.tracks[0].id,
								L"End-to-end pixel-rendered 4-frame P8 occlusion must keep exact same track ID on frame-1 emergence");
							Assert::IsTrue((ts.tracks[0].flags & TrackFlags::kOcclusionRelock) != 0u,
								L"End-to-end pixel-rendered frame-1 emergence must flag kOcclusionRelock");
							sawEmergenceRelock = true;
						}
					}
					Assert::IsTrue(sawEmergenceRelock, L"Must observe immediate frame-1 Valid relock after 4-frame player occlusion");
				}

				// 2B. End-to-end 1-frame ClutterOverflow camera bridge on panning court (camPanVx = 8 px/f):
				{
					SceneRecipe panRec = occRec;
					panRec.player.enabled = false;
					panRec.numFrames = 10;
					const SynthSequence panSeq = RenderSequence(panRec);

					FastObjectTracker bridgedTracker;
					TrajectoryTracker unbridgedPreM7Ctrl;
					uint32_t lockedPanId = 0;

					for (int t = 0; t <= 5; ++t)
					{
						const int synthFi = t + 1;
						TrackerFrameInput tfi = BuildTrackerFrameInput(panSeq, synthFi, true);
						std::vector<float> spikedCurY;

						if (t == 4)
						{
							// Inject 1-frame stadium flashbulb/confetti clutter spike (> effectiveMaxActiveCells) into lumaCur!
							spikedCurY = panSeq.frames[static_cast<size_t>(synthFi)].halfY;
							for (int cy = 4; cy < panSeq.frames[static_cast<size_t>(synthFi)].halfH - 4; cy += 4)
							{
								for (int cx = 4; cx < panSeq.frames[static_cast<size_t>(synthFi)].halfW - 4; cx += 4)
								{
									spikedCurY[static_cast<size_t>(cy) * static_cast<size_t>(tfi.residual.width) + static_cast<size_t>(cx)] = 0.99f;
								}
							}
							tfi.residual.lumaCur = spikedCurY.data();
						}

						ResidualOutput stageA;
						const bool pushOk = bridgedTracker.PushFrame(pxCfg, tfi, &stageA);

						if (t != 4)
						{
							Assert::IsTrue(pushOk);
							// Feed exact same non-overflow frames into pre-M7 unbridged control (which drops frame 4 on overflow!):
							FrameObservation rawObs;
							rawObs.frameIndex = static_cast<uint64_t>(t);
							rawObs.timestampSec = tfi.timestampSec;
							rawObs.dtFromPrevSec = tfi.dtFromPrevSec;
							rawObs.camPrevToCur = tfi.residual.camPrevToCur;
							rawObs.camPrevUsable = tfi.residual.camPrevUsable;
							rawObs.camSigmaPx = tfi.residual.camSigmaPx;
							rawObs.picture = tfi.residual.picture;
							rawObs.blobCount = stageA.blobCount;
							for (uint32_t bi = 0; bi < stageA.blobCount; ++bi)
								rawObs.blobs[bi] = stageA.blobs[bi];
							rawObs.valid = true;
							unbridgedPreM7Ctrl.PushFrame(pxCfg, rawObs);
						}
						else
						{
							// Frame 4 itself MUST visibly report ClutterOverflow and abstain (Rule 4)!
							Assert::IsFalse(pushOk, L"PushFrame on 1-frame clutterOverflow must still return false");
							Assert::IsTrue(stageA.clutterOverflow);
							Assert::IsTrue((stageA.abstainReason & AbstainReason::ClutterOverflow) != 0u);
							FastObjectTrackSet overflowSet;
							Assert::IsFalse(bridgedTracker.ResolveAt(pxCfg, 4, nullptr, overflowSet));
							Assert::AreEqual(0u, overflowSet.count);
							Assert::IsTrue(overflowSet.FormatStatus().find("clutter overflow") != std::string::npos);
						}

						if (t == 3)
						{
							FastObjectTrackSet ts3;
							Assert::IsTrue(bridgedTracker.ResolveAt(pxCfg, 3, nullptr, ts3));
							Assert::AreEqual(1u, LockedTracks(ts3));
							lockedPanId = ts3.tracks[0].id;
						}
					}

					// Mandatory Same-Input Negative Control: without M7-2 cameraBridgeOnly on frame 4,
					// ComposeHomographyBetween(3, 5) breaks across the missing pan frame -> 0 valid tracks on frame 5!
					FastObjectTrackSet unbridgedOut;
					unbridgedOut.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(unbridgedPreM7Ctrl.ResolveAt(pxCfg, 5, unbridgedOut));
					Assert::AreEqual(0u, LockedTracks(unbridgedOut),
						L"Negative control: dropping 1-frame clutterOverflow from ring breaks homography chain and loses track on t+1");

					// M7-2 Protected Path: frame 5 immediately re-locks Valid with exact same lockedPanId & cameraBridgeOnly reset!
					FastObjectTrackSet bridgedOut;
					Assert::IsTrue(bridgedTracker.ResolveAt(pxCfg, 5, nullptr, bridgedOut),
						L"cameraBridgeOnly must not stick onto frame 5");
					Assert::AreEqual(1u, LockedTracks(bridgedOut),
						L"M7-2 1-frame clutterOverflow camera bridge must re-lock Valid immediately on frame t+1");
					Assert::AreEqual(lockedPanId, bridgedOut.tracks[0].id,
						L"M7-2 1-frame clutterOverflow camera bridge must preserve exact same track ID");
					Assert::IsTrue((bridgedOut.tracks[0].flags & TrackFlags::kOcclusionRelock) != 0u);
				}
			}
		}

		TEST_METHOD(M7RedTeamTwoFrameCometStreakAirborneBirthAndClutterRejection)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Config cfg;
			cfg.enabled = true;

			// -----------------------------------------------------------------
			// 1. End-to-End Pixel-Rendered 54.6 px/f Full-Diameter Comet-Streaked Serve:
			//    Locks Valid on Frame 2 (kFastTwoFrameBirth) vs Opt-Out Negative Control,
			//    Upgrades Seamlessly on Frame 3, and NEVER Coasts Without a 3rd Frame!
			// -----------------------------------------------------------------
			{
				SceneRecipe serveRec;
				serveRec.srcW = 1920;
				serveRec.srcH = 1080;
				serveRec.numFrames = 6;
				serveRec.fps = 60.0;
				serveRec.shutterFraction = 0.50; // 180-deg shutter -> L = 27.3 px >= 2*r (7.0 px)!
				serveRec.surface = SurfaceKind::TennisCourt;
				serveRec.camPanVxPxFrame = 4.0;
				serveRec.grainSigma = 0.004;
				serveRec.seed = 20261127730ull;

				BallSpec serve;
				serve.id = 1;
				serve.expectedType = TrajectoryType::LinearGlide;
				serve.radiusPx = 3.5;
				serve.x0 = 420.0;
				serve.y0 = 440.0;
				serve.vx0 = 2880.0; // +48 px/f X
				serve.vy0 = 1560.0; // +26 px/f Y -> speed = 54.59 px/f (>= 54 px/f, <= 64 px/f v_max!)
				serve.baseY = 0.95f;
				serve.baseCb = -0.18f;
				serve.baseCr = 0.12f;
				serve.textured = true;
				serveRec.balls.push_back(serve);

				const SynthSequence serveSeq = RenderSequence(serveRec);

				Config m7Cfg = cfg;
				m7Cfg.enableMaskedRefine = false;
				Config optOutCfg = m7Cfg;
				optOutCfg.enableFastTwoFrameBirth = false;

				FastObjectTracker m7Tracker;
				FastObjectTracker optOutTracker;
				FastObjectTracker transient2FrameTracker;

				// Push ONLY 2 frames (t = 0 and t = 1):
				for (int t = 0; t < 2; ++t)
				{
					const TrackerFrameInput tfi = BuildTrackerFrameInput(serveSeq, t + 1, true);
					Assert::IsTrue(m7Tracker.PushFrame(m7Cfg, tfi, nullptr));
					Assert::IsTrue(optOutTracker.PushFrame(optOutCfg, tfi, nullptr));
					Assert::IsTrue(transient2FrameTracker.PushFrame(m7Cfg, tfi, nullptr));
				}

				// Mandatory Same-Input Negative Control: opt-out enableFastTwoFrameBirth=false emits 0 valid tracks on frame 2!
				FastObjectTrackSet optOutSet;
				Assert::IsTrue(optOutTracker.ResolveAt(optOutCfg, 1, nullptr, optOutSet));
				Assert::AreEqual(0u, LockedTracks(optOutSet),
					L"Negative control: enableFastTwoFrameBirth=false must emit 0 valid tracks with only 2 frames");
				Assert::AreEqual(0u, optOutSet.count);

				// M7-3 Enabled: frame 2 (t = 1, winCount == 2) locks Valid immediately with kFastTwoFrameBirth!
				FastObjectTrackSet m7BirthSet;
				Assert::IsTrue(m7Tracker.ResolveAt(m7Cfg, 1, nullptr, m7BirthSet));
				Assert::AreEqual(1u, LockedTracks(m7BirthSet),
					L"M7-3: 54.6 px/f full-diameter comet-streaked serve must lock Valid on frame 2");
				Assert::IsTrue(IsLockedState(m7BirthSet.tracks[0].state));
				Assert::AreEqual(static_cast<int>(TrajectoryType::LinearGlide), static_cast<int>(m7BirthSet.tracks[0].type));
				Assert::AreEqual(2u, m7BirthSet.tracks[0].ageFrames);
				Assert::IsTrue((m7BirthSet.tracks[0].flags & TrackFlags::kFastTwoFrameBirth) != 0u,
					L"M7-3: 2-frame airborne birth must set TrackFlags::kFastTwoFrameBirth (Rule 4)");
				Assert::IsTrue((m7BirthSet.tracks[0].flags & TrackFlags::kBlurStretched) != 0u);
				const uint32_t birthId = m7BirthSet.tracks[0].id;
				const GroundTruthBall& gt1 = serveSeq.frames[2].gtBalls[0];
				Assert::IsTrue(std::hypot(m7BirthSet.tracks[0].vx - gt1.vx, m7BirthSet.tracks[0].vy - gt1.vy) < 2.0,
					L"M7-3 2-frame serve velocity error must stay < 2.0 px");

				// Seamless upgrade on 3rd confirming frame (t = 2): preserves exact ID and clears kFastTwoFrameBirth!
				Assert::IsTrue(m7Tracker.PushFrame(m7Cfg, BuildTrackerFrameInput(serveSeq, 3, true), nullptr));
				FastObjectTrackSet m7Frame3Set;
				Assert::IsTrue(m7Tracker.ResolveAt(m7Cfg, 2, nullptr, m7Frame3Set));
				Assert::AreEqual(1u, LockedTracks(m7Frame3Set));
				Assert::AreEqual(birthId, m7Frame3Set.tracks[0].id);
				Assert::AreEqual(3u, m7Frame3Set.tracks[0].ageFrames);
				Assert::AreEqual(0u, (m7Frame3Set.tracks[0].flags & TrackFlags::kFastTwoFrameBirth));

				// Mandatory Non-Coasting Invariant: a 2-frame track MUST NEVER coast without a 3rd confirming frame!
				{
					FastObjectTrackSet transCheck;
					Assert::IsTrue(transient2FrameTracker.ResolveAt(m7Cfg, 1, nullptr, transCheck));
					Assert::AreEqual(1u, LockedTracks(transCheck));

					// Feed quiet empty frames t = 2, 3 (ball vanished after only 2 frames -> trk.confirmed stayed false!):
					SceneRecipe quietRec = serveRec;
					quietRec.balls.clear();
					const SynthSequence quietSeq = RenderSequence(quietRec);
					for (int t = 2; t <= 3; ++t)
					{
						Assert::IsTrue(transient2FrameTracker.PushFrame(m7Cfg, BuildTrackerFrameInput(quietSeq, t + 1, true), nullptr));
						FastObjectTrackSet postMissSet;
						Assert::IsTrue(transient2FrameTracker.ResolveAt(m7Cfg, static_cast<uint64_t>(t), nullptr, postMissSet));
						Assert::AreEqual(0u, postMissSet.count,
							L"M7-3 safety invariant: unconfirmed 2-frame birth must NEVER coast when frame 3 misses");
						Assert::AreEqual(0u, postMissSet.diag.coastingTracks);
						Assert::AreEqual(0u, LockedTracks(postMissSet));
					}
				}
			}

			// -----------------------------------------------------------------
			// 2. Six Adversarial 2-Frame Clutter Traps (0 Valid Tracks on Every One!):
			//    Perpendicular streak, near-player limb / overlay, waving hand (L < 2r),
			//    confetti (> 2x shutter mismatch), unstreaked 280 px/f clutter, stationary flicker!
			// -----------------------------------------------------------------
			{
				CameraModel::Rect pic4k;
				pic4k.left = 0; pic4k.top = 0; pic4k.right = 3840; pic4k.bottom = 2160;
				constexpr double kDt25 = 1.0 / 25.0; // maxJump = 307.2 px/f (allows 280 px/f jump!)

				auto makeClutterBlob = [](float cx, float cy, float r, float streakL, float streakAng,
					float snr = 14.0f, bool nearObj = false, bool onOverlay = false) -> BlobCandidate
				{
					BlobCandidate b;
					b.cx = cx;
					b.cy = cy;
					b.radiusPx = r;
					b.areaHalfPx = std::fmax(6.0f, r * std::fmax(r, streakL) * 0.5f);
					b.streakLenPx = streakL;
					b.streakAngleRad = streakAng;
					b.peakSnr = snr;
					b.intSnr = snr;
					b.lumaIntSnr = snr;
					b.polarity = 1;
					b.flux = 15.0f;
					b.meanBgLuma = 0.30f;
					b.nearLargeObject = nearObj;
					b.overlapsOverlay = onOverlay;
					return b;
				};

				// Un-gated 0-DOF two-point CV negative control: any two high-SNR blobs within v_max*dt define a line!
				auto naiveZeroDofTwoFrameAccepts = [&](const BlobCandidate& b0, const BlobCandidate& b1) -> bool
				{
					const double maxJump = cfg.maxSpeedWidthFracPerSec * static_cast<double>(pic4k.Width()) * kDt25;
					const double dist = std::hypot(static_cast<double>(b1.cx - b0.cx), static_cast<double>(b1.cy - b0.cy));
					return (dist <= maxJump) && (b0.intSnr >= cfg.seedSigma) && (b1.intSnr >= cfg.seedSigma);
				};

				auto runTwoFramePair = [&](const BlobCandidate& b0, const BlobCandidate& b1) -> FastObjectTrackSet
				{
					Assert::IsTrue(naiveZeroDofTwoFrameAccepts(b0, b1),
						L"Negative control: un-gated 0-DOF 2-point CV fit falsely accepts 2-frame clutter pair");
					TrajectoryTracker trk;
					for (int f = 0; f < 2; ++f)
					{
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = static_cast<double>(f) * kDt25;
						obs.dtFromPrevSec = kDt25;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.picture = pic4k;
						obs.blobCount = 1;
						obs.blobs[0] = (f == 0) ? b0 : b1;
						obs.valid = true;
						trk.PushFrame(cfg, obs);
					}
					FastObjectTrackSet ts;
					ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(trk.ResolveAt(cfg, 1, ts));
					return ts;
				};

				const float kHalfPi = static_cast<float>(0.5 * kPi);

				// 2A. Perpendicular streak (|u . e| = 0 < cos(30 deg)):
				const FastObjectTrackSet perpOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 3.5f, 22.0f, kHalfPi),
					makeClutterBlob(560.0f, 600.0f, 3.5f, 22.0f, kHalfPi));
				Assert::AreEqual(0u, perpOut.count, L"Perpendicular streak must yield 0 tracks on 2-frame birth");

				// 2B. Near-player limb (nearLargeObject == true) & scoreboard overlay (overlapsOverlay == true):
				const FastObjectTrackSet limbOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 3.5f, 22.0f, 0.0f, 14.0f, true, false),
					makeClutterBlob(560.0f, 600.0f, 3.5f, 22.0f, 0.0f, 14.0f, true, false));
				Assert::AreEqual(0u, limbOut.count, L"Near-player limb (nearLargeObject) must yield 0 tracks on 2-frame birth");

				const FastObjectTrackSet ovlOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 3.5f, 22.0f, 0.0f, 14.0f, false, true),
					makeClutterBlob(560.0f, 600.0f, 3.5f, 22.0f, 0.0f, 14.0f, false, true));
				Assert::AreEqual(0u, ovlOut.count, L"Overlay-overlapping streak must yield 0 tracks on 2-frame birth");

				// 2C. Waving hand (aligned L = 7.8 px < 2*r = 10.0 px):
				const FastObjectTrackSet handOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 5.0f, 7.8f, 0.0f),
					makeClutterBlob(558.0f, 600.0f, 5.0f, 7.8f, 0.0f));
				Assert::AreEqual(0u, handOut.count, L"Waving hand (L < 2*r) must yield 0 tracks on 2-frame birth");

				// 2D. Tumbling confetti (> 2x shutter-length mismatch: L0 = 8.5 px, L1 = 20.0 px > 2 * 8.5):
				const FastObjectTrackSet confOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 3.5f, 8.5f, 0.0f),
					makeClutterBlob(558.0f, 600.0f, 3.5f, 20.0f, 0.0f));
				Assert::AreEqual(0u, confOut.count, L"Tumbling confetti (max(L) > 2*min(L)) must yield 0 tracks on 2-frame birth");

				// 2E. Unstreaked 280 px/f clutter jump (L == 0, d = 280 px <= 307.2 px v_max):
				const FastObjectTrackSet jumpOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 3.5f, 0.0f, 0.0f, 13.0f),
					makeClutterBlob(780.0f, 600.0f, 3.5f, 0.0f, 0.0f, 13.0f));
				Assert::AreEqual(0u, jumpOut.count, L"Unstreaked 280 px/f clutter must yield 0 tracks on 2-frame birth");

				// 2F. Stationary flicker (d = 4.0 px < 4 * rRef = 14.0 px):
				const FastObjectTrackSet flickOut = runTwoFramePair(
					makeClutterBlob(500.0f, 600.0f, 3.5f, 8.0f, 0.0f),
					makeClutterBlob(504.0f, 600.0f, 3.5f, 8.0f, 0.0f));
				Assert::AreEqual(0u, flickOut.count, L"Stationary flicker (d < 4*r) must yield 0 tracks on 2-frame birth");
			}
		}

		TEST_METHOD(M8OcclusionGaussMarkovRelockContinuityAndSingleOverflowBridgeCap)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			Config cfg;
			cfg.evaluationCameraStandIn = true;   // audit H2: the overflow-bridge cases drop P7 and use the evaluation stand-in
			cfg.evaluationNoiseStandIn = true;
			cfg.enabled = true;
			cfg.enableDormantScheduler = false;
			const CameraModel::Rect pic{ 0, 0, 1920, 1080 };
			const double dt = 1.0 / 60.0;

			auto makeBallBlob = [](float cx, float cy, float r = 4.5f, float snr = 12.0f, bool nearObj = false)
			{
				BlobCandidate b;
				b.cx = cx;
				b.cy = cy;
				b.radiusPx = r;
				b.areaHalfPx = 16.0f;
				b.intSnr = snr;
				b.polarity = 1;
				b.flux = 9.0f;
				b.meanBgLuma = 0.30f;
				b.nearLargeObject = nearObj;
				return b;
			};

			// -----------------------------------------------------------------
			// 1. M7-AUD-M1 (Exact Orthogonal Gram-Schmidt Gauss-Markov Coast Variance)
			//    + M7-AUD-M2 (No 1-Frame Causal Blink-Out on relockFrameIndex + 1..+2)
			// -----------------------------------------------------------------
			{
				// Negative control on exact orthogonal Gauss-Markov math:
				// For 4 points {-3h, -2h, -h, 0} extrapolated to +5h, exact orthogonal variance is 428.95*sigma^2
				// whereas endpoint-uncorrelated (1/4 + 25/5 + 0.25*625/1) = 161.50*sigma^2 (> 2.5x underestimate!).
				const double exactGmFactor = 0.25 + (6.5 * 6.5) / 5.0 + (20.5 * 20.5) / 1.0;
				const double naiveUncorrFactor = 0.25 + (5.0 * 5.0) / 5.0 + 0.25 * (625.0) / 1.0;
				Assert::IsTrue(exactGmFactor > 2.5 * naiveUncorrFactor,
					L"Negative control: naive endpoint-uncorrelated variance underestimates exact 4-point Gauss-Markov by > 2.5x");

				// Causal (W_a = 0) strong-gravity Ballistic arc across 4-frame P8 occlusion (frames 5..8):
				// Pre-M8: ResolveAt(9) locked Valid (backSpan=10), ResolveAt(10) blinked out (backSpan=6 -> winCount=3 < 4)!
				// M8: ResolveAt(9), ResolveAt(10), AND ResolveAt(11) all stay Valid continuously with exact same ID,
				// while TrackFlags::kOcclusionRelock stays strictly on frame 9!
				TrajectoryTracker traj;
				uint32_t preId = 0;
				for (int f = 0; f <= 11; ++f)
				{
					const double t = static_cast<double>(f) * dt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;
					if (f < 5 || f >= 9)
					{
						const float cx = static_cast<float>(340.0 + 1800.0 * t);
						const float cy = static_cast<float>(440.0 - 480.0 * t + 0.5 * 3600.0 * t * t);
						obs.blobs[0] = makeBallBlob(cx, cy);
						obs.blobCount = 1;
					}
					traj.PushFrame(cfg, obs);
					FastObjectTrackSet ts;
					ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(traj.ResolveAt(cfg, static_cast<uint64_t>(f), ts));
					if (f == 4)
					{
						Assert::AreEqual(1u, LockedTracks(ts));
						preId = ts.tracks[0].id;
					}
					else if (f == 9)
					{
						Assert::AreEqual(1u, LockedTracks(ts), L"M7-AUD-M2: frame 9 must relock Valid");
						Assert::AreEqual(preId, ts.tracks[0].id);
						Assert::IsTrue((ts.tracks[0].flags & TrackFlags::kOcclusionRelock) != 0u,
							L"kOcclusionRelock must be set on exact relockFrameIndex");
					}
					else if (f == 10 || f == 11)
					{
						Assert::AreEqual(1u, LockedTracks(ts),
							L"M7-AUD-M2: causal Ballistic track must NOT blink out on relockFrameIndex + 1..+2");
						Assert::AreEqual(preId, ts.tracks[0].id);
						Assert::IsTrue((ts.tracks[0].flags & TrackFlags::kOcclusionRelock) == 0u,
							L"kOcclusionRelock must stay strictly on relockFrameIndex (cleared on +1/+2)");
					}
				}
			}

			// -----------------------------------------------------------------
			// 2. M7-AUD-L2: 0-Frame Jersey-Edge Graze Uses Open-Air WLS State
			// -----------------------------------------------------------------
			{
				TrajectoryTracker traj;
				uint32_t preId = 0;
				for (int f = 0; f <= 6; ++f)
				{
					const double t = static_cast<double>(f) * dt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;
					// Frame 4 grazes a P8 player body (nearLargeObject=true) with a -1.5 px clipped centroid (~r/3),
					// NO missed frame (coastFrames == 0); pre-M8 2-point diff extrapolates -3.0 px error onto frame 5,
					// whereas M7-AUD-L2 predicts frame 5 directly from clean frame-3 WLS state (~0.0 px error, tight NIS)!
					const double clipX = (f == 4) ? -1.5 : 0.0;
					const float cx = static_cast<float>(300.0 + 1500.0 * t + clipX);
					const float cy = static_cast<float>(400.0 + 200.0 * t);
					obs.blobs[0] = makeBallBlob(cx, cy, 4.5f, 12.0f, (f == 4));
					obs.blobCount = 1;
					traj.PushFrame(cfg, obs);
					FastObjectTrackSet ts;
					ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
					Assert::IsTrue(traj.ResolveAt(cfg, static_cast<uint64_t>(f), ts));
					if (f == 3) preId = ts.tracks[0].id;
					if (f == 5)
					{
						Assert::AreEqual(1u, LockedTracks(ts),
							L"M7-AUD-L2: 0-frame jersey graze must keep track Valid on t_graze + 1 via open-air WLS state");
						Assert::AreEqual(preId, ts.tracks[0].id);
						Assert::IsTrue(ts.tracks[0].nis < 4.0f,
							L"M7-AUD-L2: clean open-air WLS prediction must keep tight NIS on t_graze + 1");
					}
				}
			}

			// -----------------------------------------------------------------
			// 3. M7-AUD-M3 (Strict 1-Consecutive-Frame Overflow Bridge Cap + P8 Bridge Coast Increment)
			//    + M7-AUD-L1 (ProcessFrame Early-Return Preserves usedCameraFallback & droppedBlobs)
			// -----------------------------------------------------------------
			{
				// 3A. Verify cameraBridgeOnly increments occludedCoastFrames when occludedByP8 so a caught ball
				//     still retires promptly after the kOcclusionCoastSec ceiling (4 f at 60p) total occluded frames!
				const int gw = 120, gh = 68;
				std::vector<uint8_t> p8Obj(static_cast<size_t>(gw) * static_cast<size_t>(gh),
					static_cast<uint8_t>(CameraModel::Label::Object));
				TrajectoryTracker p8Traj;
				for (int f = 0; f <= 9; ++f)
				{
					const double t = static_cast<double>(f) * dt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;
					if (f <= 3)
					{
						obs.blobs[0] = makeBallBlob(static_cast<float>(300.0 + 1200.0 * t), 400.0f);
						obs.blobCount = 1;
					}
					else if (f == 4)
					{
						// Enters P8 Object mask -> occludedByP8=true, occludedCoastFrames=1.
						obs.blockLabels = p8Obj.data();
						obs.guardGridW = gw;
						obs.guardGridH = gh;
						obs.guardBlockSrcPx = 16.0;
						obs.blobCount = 0;
					}
					else if (f <= 8)
					{
						// 4 cameraBridgeOnly frames (f=5,6,7,8 -> occludedCoastFrames becomes 2,3,4,5 > 4 -> pruned!).
						obs.cameraBridgeOnly = true;
						obs.blobCount = 0;
					}
					else
					{
						obs.blobs[0] = makeBallBlob(static_cast<float>(300.0 + 1200.0 * t), 400.0f);
						obs.blobCount = 1;
					}
					p8Traj.PushFrame(cfg, obs);
				}
				FastObjectTrackSet afterCap;
				afterCap.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(p8Traj.ResolveAt(cfg, 9, afterCap));
				Assert::AreEqual(0u, LockedTracks(afterCap),
					L"M7-AUD-M3: cameraBridgeOnly frames must advance occludedCoastFrames and retire P8-occluded track after > 4 frames");

				// 3B. Pixel-rendered 1-frame vs 2-consecutive-frame clutterOverflow cap in FastObjectTracker:
				SceneRecipe rec;
				rec.srcW = 640;
				rec.srcH = 360;
				rec.numFrames = 10;
				rec.fps = 60.0;
				rec.shutterFraction = 0.20;
				rec.surface = SurfaceKind::SoccerGrass;
				rec.camPanVxPxFrame = 4.0;
				rec.grainSigma = 0.004;
				rec.seed = 2026112801ull;
				BallSpec ball;
				ball.id = 1;
				ball.expectedType = TrajectoryType::LinearGlide;
				ball.radiusPx = 4.5;
				ball.x0 = 120.0;
				ball.y0 = 240.0; // Clean green turf (away from y=180 white centerline!)
				ball.vx0 = 1200.0; // 20 px/f world, 16 px/f image (> 2*r = 9 px -> clean disjoint 3-frame residual!)
				ball.vy0 = 0.0;
				ball.baseY = 0.96f;
				rec.balls.push_back(ball);
				const SynthSequence seq = RenderSequence(rec);

				const int seqHalfW = seq.frames[0].halfW;
				const int seqHalfH = seq.frames[0].halfH;
				// Inject stride-4 stadium flashbulb spike (> 256 active cells while keeping MAD calm!).
				auto makeSpikedPlane = [&](int fi)
				{
					std::vector<float> sp = seq.frames[static_cast<size_t>(fi)].halfY;
					for (int cy = 4; cy < seqHalfH - 4; cy += 4)
						for (int cx = 4; cx < seqHalfW - 4; cx += 4)
							sp[static_cast<size_t>(cy) * static_cast<size_t>(seqHalfW) + static_cast<size_t>(cx)] = 0.99f;
					return sp;
				};

				auto runOverflowCount = [&](int consecutiveOverflows, bool dropCamOnOverflow, bool& outDiagFb) -> uint32_t
				{
					FastObjectTracker tracker;
					tracker.Reserve(seqHalfW, seqHalfH);
					uint32_t preId = 0;
					outDiagFb = false;
					for (int t = 0; t <= 6; ++t)
					{
						TrackerFrameInput tfi = BuildTrackerFrameInput(seq, t + 1, true);
						tfi.frameIndex = static_cast<uint64_t>(t);
						std::vector<float> stormCur;
						const bool isOverflowFrame = (t >= 4 && t < 4 + consecutiveOverflows);
						if (isOverflowFrame)
						{
							stormCur = makeSpikedPlane(t + 1);
							tfi.residual.lumaCur = stormCur.data();
							if (dropCamOnOverflow)
							{
								tfi.residual.camPrevUsable = false;
								tfi.residual.camNextUsable = false;
							}
						}
						FastObjectTrackSet ts;
						const bool ok = ProcessFrameAtNewest(tracker, cfg, tfi, nullptr, ts);
						if (t == 3)
						{
							Assert::IsTrue(ok && LockedTracks(ts) == 1u, L"Pre-overflow track must be Valid at t==3");
							preId = ts.tracks[0].id;
						}
						if (isOverflowFrame)
						{
							Assert::IsFalse(ok, L"ClutterOverflow frame must return false from ProcessFrame");
							Assert::IsTrue(ts.diag.clutterOverflow, L"ClutterOverflow frame must set diag.clutterOverflow");
							if (ts.diag.usedCameraFallback)
								outDiagFb = true;
						}
						if (t == 4 + consecutiveOverflows)
						{
							return (LockedTracks(ts) == 1u && ts.tracks[0].id == preId) ? 1u : 0u;
						}
					}
					return 0u;
				};

				bool dummyFb = false;
				Assert::AreEqual(1u, runOverflowCount(1, false, dummyFb),
					L"Positive control: single 1-frame clutterOverflow must bridge cleanly and preserve track ID");
				Assert::AreEqual(0u, runOverflowCount(2, false, dummyFb),
					L"M7-AUD-M3: 2 consecutive clutterOverflow frames must NOT bridge past 1-frame cap");

				// 3C. M7-AUD-L1: ProcessFrame early-return preserves diag.usedCameraFallback when pan fallback ran before overflow!
				{
					Config tinyCapCfg = cfg;
					tinyCapCfg.maxActiveCells = 8; // Below active-cell count of 20 moving clutter dots -> guaranteed ClutterOverflow!
					SceneRecipe panRec = rec;
					panRec.camPanVxPxFrame = 36.0; // Genuine whip-pan so M7-1 recovers cleanly before Stage A overflows!
					for (int i = 0; i < 20; ++i)
					{
						ClutterParticle cp;
						cp.kind = ClutterParticle::Kind::RandomWalk;
						cp.baseWx = 100.0 + 22.0 * i;
						cp.baseWy = 90.0 + 40.0 * (i % 4);
						cp.ampX = 18.0;
						cp.ampY = 18.0;
						cp.radiusPx = 4.0;
						cp.luma = 0.96f;
						cp.seed = 4000ull + static_cast<uint64_t>(i) * 19ull;
						panRec.clutter.push_back(cp);
					}
					const SynthSequence panSeq = RenderSequence(panRec);
					FastObjectTracker l1Tracker;
					l1Tracker.Reserve(panSeq.frames[0].halfW, panSeq.frames[0].halfH);
					TrackerFrameInput tfi = BuildTrackerFrameInput(panSeq, 2, true);
					tfi.frameIndex = 0;
					tfi.residual.camPrevUsable = false;
					tfi.residual.camNextUsable = false;
					FastObjectTrackSet ts;
					const bool ok = ProcessFrameAtNewest(l1Tracker, tinyCapCfg, tfi, nullptr, ts);
					Assert::IsFalse(ok, L"tinyCapCfg overflow must cause ProcessFrame early-return false");
					Assert::IsTrue(ts.diag.clutterOverflow, L"Expected ClutterOverflow on early-return");
					Assert::IsTrue(ts.diag.usedCameraFallback,
						L"M7-AUD-L1: ProcessFrame early-return must preserve diag.usedCameraFallback when M7-1 succeeded before overflow");
				}
			}
		}
	};
}
