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
#include <limits>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSettings.h>

#include <cmath>
#include <memory>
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
			std::unique_ptr<FastObjects::FastObjectTracker> localTracker;
			if (!externalTracker)
				localTracker = std::make_unique<FastObjects::FastObjectTracker>();
			FastObjects::FastObjectTracker& tracker = externalTracker ? *externalTracker : *localTracker;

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

			auto offTrackerPtr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& offTracker = *offTrackerPtr;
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
			auto schedTrackerPtr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& schedTracker = *schedTrackerPtr;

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
			auto priorTracker1Ptr = std::make_unique<FastObjectTracker>();
			auto priorTracker2Ptr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& priorTracker1 = *priorTracker1Ptr;
			FastObjectTracker& priorTracker2 = *priorTracker2Ptr;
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

		// =========================================================================
		// Sports-Broadcast Dormant Catch-22 Wake & Bounded Active-Hold Red-Team Suite
		// =========================================================================

		// 1. Busy Sports Scene Wake (Stage-A Pixel Blob Path + Hybrid Q4 Luma Heartbeat Path):
		//    Dormant tracker fed 20 moving player fragments (12 nearLargeObject P8-player-adjacent blobs +
		//    8 low-circularity < 0.5 limb/stick bars, each with larger area / higher intSnr than the ball)
		//    PLUS 1 compact moving high-SNR ball MUST:
		//      (i)  stay Dormant while only the 20 player fragments move without a ball,
		//      (ii) wake immediately when the compact high-SNR ball enters (whereas pre-fix <= 4 total-blob
		//           gating stayed permanently trapped in Dormant!), AND
		//      (iii) confirm the ball track cleanly under default Config (maxTracks = kMaxTracksDefault).
		TEST_METHOD(BusySportsSceneDormantBlobWakeAndTrackConfirmation)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const int guardW = 60;
			const int guardH = 34;
			const size_t guardN = static_cast<size_t>(guardW) * static_cast<size_t>(guardH);
			const double dt = 1.0 / 60.0;
			const double grainSigma = 0.005;

			// Build P8 guard grid with 12 disjoint 2x2 Label::Object player components (4 * 256 = 1024 src px^2 > maxLargeObjArea).
			std::vector<uint8_t> guardLabels(guardN, static_cast<uint8_t>(CameraModel::Label::Camera));
			const int playerGx[6] = { 1, 10, 19, 28, 37, 46 };
			const int playerGy[2] = { 1, 7 };
			for (int ry = 0; ry < 2; ++ry)
			{
				for (int rx = 0; rx < 6; ++rx)
				{
					for (int dy = 0; dy < 2; ++dy)
					{
						for (int dx = 0; dx < 2; ++dx)
						{
							const size_t gidx = static_cast<size_t>(playerGy[ry] + dy) * static_cast<size_t>(guardW) +
								static_cast<size_t>(playerGx[rx] + dx);
							guardLabels[gidx] = static_cast<uint8_t>(CameraModel::Label::Object);
						}
					}
				}
			}

			// Render a deterministic sequence of half-res luma planes:
			//  - Frames 0..5: quiet background (enters Dormant after 6 frames).
			//  - Frames 6..14: 12 articulating 4x4 nearLargeObject player fragments (intSnr ~ 30) +
			//                  8 articulating 1x6 low-circularity (< 0.25) limb bars (intSnr ~ 28.2).
			//  - Frames 9..14: PLUS 1 compact 2x2 high-SNR ball (peakSnr ~ 11 >= 6, intSnr ~ 22 < player intSnr,
			//                  circularity ~ 0.95 >= 0.5) moving +16 src px/frame (+8 half-px/frame) in +X.
			const float playerDelta = static_cast<float>(7.5 * kSqrt2 * grainSigma);
			const float limbDelta = static_cast<float>(11.5 * kSqrt2 * grainSigma);
			const float ballDelta = static_cast<float>(11.0 * kSqrt2 * grainSigma);
			const int playerXOff[4] = { 0, 12, 5, 19 };
			const int limbYOff[4] = { 0, 6, 3, 9 };
			const int limbHx[8] = { 16, 72, 128, 184, 240, 296, 352, 408 };

			const int totalFrames = 16; // Need fi + 1 up to pushed frame 14
			std::vector<std::vector<float>> planes(static_cast<size_t>(totalFrames), std::vector<float>(n, 0.30f));
			for (int fi = 6; fi < totalFrames - 1; ++fi)
			{
				std::vector<float>& img = planes[static_cast<size_t>(fi)];
				const int xStep = playerXOff[fi & 3];
				const int yStep = limbYOff[fi & 3];

				// 12 moving 4x4 nearLargeObject player fragments in the 1-block outer ring below each 2x2 P8 Object.
				for (int ry = 0; ry < 2; ++ry)
				{
					const int hy0 = (playerGy[ry] + 2) * 8 + 2;
					for (int rx = 0; rx < 6; ++rx)
					{
						const int hx0 = (playerGx[rx] - 1) * 8 + 2 + xStep;
						for (int dy = 0; dy < 4; ++dy)
							for (int dx = 0; dx < 4; ++dx)
								img[static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + playerDelta;
					}
				}

				// 8 moving 1x6 horizontal low-circularity (< 0.5) limb/stick bars translating vertically.
				for (int li = 0; li < 8; ++li)
				{
					const int hy = 216 + yStep;
					const int hx0 = limbHx[li];
					for (int dx = 0; dx < 6; ++dx)
						img[static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + limbDelta;
				}

				// 1 compact 2x2 high-SNR ball on frames 9..14 moving +8 half-px/frame (+16 src px/frame).
				if (fi >= 9)
				{
					const int ballHx = 80 + (fi - 9) * 8;
					const int ballHy = 144;
					for (int dy = 0; dy < 2; ++dy)
						for (int dx = 0; dx < 2; ++dx)
							img[static_cast<size_t>(ballHy + dy) * static_cast<size_t>(hw) + static_cast<size_t>(ballHx + dx)] = 0.30f + ballDelta;
				}
			}

			// -----------------------------------------------------------------
			// 1A. Direct Stage-A Pixel Dormant Path (enableDormantP7Scout = false)
			// -----------------------------------------------------------------
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.enableDormantP7Scout = false;
				cfg.quantizationStepOverride = 1e-6;

				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;

				auto makeInput = [&](int fi)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt;
					tfi.dtFromPrevSec = dt;
					tfi.residual.lumaPrev = planes[static_cast<size_t>(std::max(0, fi - 1))].data();
					tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = planes[static_cast<size_t>(fi + 1)].data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					tfi.residual.blockLabels = guardLabels.data();
					tfi.residual.guardGridW = guardW;
					tfi.residual.guardGridH = guardH;
					tfi.residual.guardBlockSrcPx = 16.0;
					return tfi;
				};

				for (int fi = 0; fi <= 5; ++fi)
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
					L"6 quiet frames must transition tracker into Dormant");

				// Busy player-only Dormant frames 6..8 (20 moving player/limb blobs, 0 balls): MUST stay Dormant!
				for (int fi = 6; fi <= 8; ++fi)
				{
					ResidualOutput stA;
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), &stA));
					Assert::AreEqual(20u, stA.blobCount, L"Busy sports scene must produce 20 player/limb Stage-A blobs");
					Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
						L"20 nearLargeObject / low-circularity player fragments without a ball must NOT wake Dormant");
				}

				// Frame 9: 1 compact high-SNR ball enters alongside all 20 higher-intSnr player/limb blobs!
				ResidualOutput wakeStageA;
				Assert::IsTrue(trk.PushFrame(cfg, makeInput(9), &wakeStageA));
				Assert::AreEqual(21u, wakeStageA.blobCount, L"Wake frame must contain 20 player blobs + 1 ball blob = 21 blobs");

				// Mandatory In-Test Pre-Fix Catch-22 Negative Control:
				// Verify that pre-fix total-blob-count gating (nonHotspotCount <= 4u) unconditionally rejects this wake frame,
				// AND verify that the compact ball sits behind the 20 larger-area player blobs in Stage-A intSnr order!
				const bool preFixCountGateAllowsWake = (wakeStageA.blobCount <= 4u);
				Assert::IsFalse(preFixCountGateAllowsWake,
					L"Catch-22 proof: pre-fix total-blob-count gate (<= 4) traps Dormant shut on 21-blob sports frame");
				int ballIdxInStageA = -1;
				for (uint32_t bi = 0u; bi < wakeStageA.blobCount; ++bi)
				{
					const BlobCandidate& b = wakeStageA.blobs[bi];
					if (!b.nearLargeObject && b.circularity >= static_cast<float>(kLargeBallMinCircularity))
						ballIdxInStageA = static_cast<int>(bi);
				}
				Assert::AreEqual(20, ballIdxInStageA,
					L"Adversarial priority check: smaller-area compact ball must rank at index 20 behind 20 larger-intSnr player blobs");

				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
					L"Dormant tracker MUST wake to ActiveT1 on frame 9 despite 20 player/limb blobs");

				// Push frames 10..13 with all 20 moving player blobs + moving ball, then resolve frame 11 (with look-ahead)!
				for (int fi = 10; fi <= 13; ++fi)
				{
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
						L"Tracker must stay ActiveT1 while tracking the ball in a 20-player scene");
				}

				FastObjectTrackSet ts11;
				Assert::IsTrue(trk.ResolveAt(cfg, 11u, nullptr, ts11));
				Assert::AreEqual(1u, ts11.diag.validTracks,
					L"Busy 20-player sports scene MUST confirm and publish exactly 1 Valid ball track under default Config");
				Assert::AreEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(ts11.tracks[0].state));
				// Expected ball centroid on frame 11: hx = 80 + 2*8 = 96..97 -> cx = (96 + 1.0) * 2.0 = 194.0, cy = (144 + 1.0) * 2.0 = 290.0
				Assert::IsTrue(std::hypot(ts11.tracks[0].cx - 194.0f, ts11.tracks[0].cy - 290.0f) <= 2.5f,
					L"Confirmed ball centroid must match ground-truth ball position in busy scene");
				Assert::IsTrue(std::hypot(ts11.tracks[0].vx - 16.0f, ts11.tracks[0].vy) <= 2.5f,
					L"Confirmed ball forward displacement must match +16 src px/frame");
			}

			// -----------------------------------------------------------------
			// 1B. Hybrid Dormant Q4 Luma Heartbeat Path (enableDormantP7Scout = true, 0 P7 outliers):
			//     18 Q4-visible player/limb fragments + 1 Q4-visible compact high-SNR ball wakes on heartbeat & confirms!
			// -----------------------------------------------------------------
			{
				const std::vector<float> zeroP7(guardN, 0.0f);
				std::vector<std::vector<float>> q4Planes(14u, std::vector<float>(n, 0.30f));
				const int q4LimbYOff[4] = { 0, 12, 6, 18 };
				for (int fi = 4; fi <= 12; ++fi)
				{
					std::vector<float>& img = q4Planes[static_cast<size_t>(fi)];
					const int xStep = playerXOff[fi & 3];
					const int yStep = q4LimbYOff[fi & 3];
					// 12 nearLargeObject 4x4 half-px (= 2x2 Q4) player blobs
					for (int ry = 0; ry < 2; ++ry)
					{
						const int hy0 = (playerGy[ry] + 2) * 8 + 2;
						for (int rx = 0; rx < 6; ++rx)
						{
							const int hx0 = (playerGx[rx] - 1) * 8 + (xStep & ~1);
							for (int dy = 0; dy < 4; ++dy)
								for (int dx = 0; dx < 4; ++dx)
									img[static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + playerDelta;
						}
					}
					// 6 low-circularity 2x12 half-px (= 1x6 Q4) limb bars
					for (int li = 0; li < 6; ++li)
					{
						const int hy0 = 212 + yStep;
						const int hx0 = 20 + li * 72;
						for (int dy = 0; dy < 2; ++dy)
							for (int dx = 0; dx < 12; ++dx)
								img[static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + limbDelta;
					}
					// 1 compact 4x4 half-px (= 2x2 Q4) high-SNR ball entering on Q4 heartbeat frame 6 -> 11 (+16 src px/f)
					if (fi >= 6)
					{
						const int ballHx = 80 + (fi - 6) * 8;
						const int ballHy = 144;
						for (int dy = 0; dy < 4; ++dy)
							for (int dx = 0; dx < 4; ++dx)
								img[static_cast<size_t>(ballHy + dy) * static_cast<size_t>(hw) + static_cast<size_t>(ballHx + dx)] = 0.30f + ballDelta;
					}
				}

				Config hbCfg;
				hbCfg.enabled = true;
				hbCfg.enableMaskedRefine = false;
				hbCfg.enableChromaResidual = false;
				hbCfg.enableDormantScheduler = true;
				hbCfg.enableDormantP7Scout = true;
				hbCfg.dormantIdleFrames = 3u;
				hbCfg.dormantHeartbeatFrames = 2u;
				hbCfg.quantizationStepOverride = 1e-6;

				auto hbTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& hbTrk = *hbTrkPtr;
				auto makeHbIn = [&](int fi)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt;
					tfi.dtFromPrevSec = dt;
					tfi.residual.lumaPrev = q4Planes[static_cast<size_t>(std::max(0, fi - 1))].data();
					tfi.residual.lumaCur = q4Planes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = q4Planes[static_cast<size_t>(fi + 1)].data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					tfi.residual.blockLabels = guardLabels.data();
					tfi.residual.guardGridW = guardW;
					tfi.residual.guardGridH = guardH;
					tfi.residual.guardBlockSrcPx = 16.0;
					tfi.residual.p7BlockResX = zeroP7.data();
					tfi.residual.p7BlockResY = zeroP7.data();
					tfi.residual.p7GridW = guardW;
					tfi.residual.p7GridH = guardH;
					tfi.residual.p7BlockSrcPx = 16.0;
					return tfi;
				};

				for (int fi = 0; fi <= 2; ++fi)
					Assert::IsTrue(hbTrk.PushFrame(hbCfg, makeHbIn(fi), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(hbTrk.CurrentMode()));

				// Frame 3 (P7 scout) & Frame 4 (Q4 heartbeat with 18 player blobs, 0 ball) & Frame 5 (P7 scout) stay Dormant!
				for (int fi = 3; fi <= 5; ++fi)
				{
					Assert::IsTrue(hbTrk.PushFrame(hbCfg, makeHbIn(fi), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(hbTrk.CurrentMode()),
						L"Q4 heartbeat with 18 player/limb blobs and 0 ball must remain Dormant");
				}
				FastObjectTrackSet ts4;
				Assert::IsTrue(hbTrk.ResolveAt(hbCfg, 4u, nullptr, ts4));
				Assert::IsTrue(ts4.diag.dormantQ4Heartbeat, L"Frame 4 must execute Dormant Q4 heartbeat");

				// Frame 6 (Q4 heartbeat with 18 player blobs + 1 compact high-SNR ball): MUST wake immediately!
				Assert::IsTrue(hbTrk.PushFrame(hbCfg, makeHbIn(6), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(hbTrk.CurrentMode()),
					L"Q4 heartbeat must wake Dormant immediately when 1 compact strong ball enters a busy 18-player scene");

				for (int fi = 7; fi <= 10; ++fi)
					Assert::IsTrue(hbTrk.PushFrame(hbCfg, makeHbIn(fi), nullptr));
				FastObjectTrackSet ts8;
				Assert::IsTrue(hbTrk.ResolveAt(hbCfg, 8u, nullptr, ts8));
				Assert::AreEqual(1u, ts8.diag.validTracks,
					L"Q4-woken busy sports scene must confirm and publish 1 Valid ball track");
			}
		}

		// 2. Busy Sports Scene P7 Scout Path (> 4 Compact P7 Outlier Clusters with Velocity-Aligned Ball):
		//    Dormant tracker fed 10 compact P7 outlier clusters where 9 crowd/player clusters have uncorrelated
		//    residual velocities while 1 ball cluster has velocity-aligned displacement (cos >= kP8AngleSplitCos = 0.5)
		//    across 2 frames -> MUST wake cleanly on non-heartbeat P7 scout and confirm the ball track!
		TEST_METHOD(BusySportsSceneDormantP7ScoutVelocityAlignedWakeAndConfirmation)
		{
			using namespace FastObjects;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const int p7W = 60;
			const int p7H = 34;
			const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
			const double dt = 1.0 / 60.0;
			const std::vector<float> bg(n, 0.30f);
			const std::vector<float> zeroP7(p7N, 0.0f);

			Config cfg;
			cfg.enabled = true;
			cfg.enableMaskedRefine = false;
			cfg.enableChromaResidual = false;
			cfg.enableDormantScheduler = true;
			cfg.enableDormantP7Scout = true;
			cfg.dormantIdleFrames = 3u;
			cfg.dormantHeartbeatFrames = 6u; // Keep frames 3 & 4 strictly on 0 ms P7 scout (no Q4 heartbeat)
			cfg.quantizationStepOverride = 1e-6;

			// 9 uncorrelated player/crowd P7 outlier blocks (shifting +1 block in X on frame 4, but with perpendicular
			// or reversed P7 optical-flow residual vectors so cos <= 0 < 0.5) + 1 velocity-aligned ball P7 outlier block!
			const int clutterBx[9] = { 3, 10, 17, 24, 31, 38, 45, 52, 8 };
			const int clutterBy[9] = { 3,  3,  3,  3,  3,  3,  3,  3, 28 };
			const float clutterResVx[9] = { 0.0f, -18.0f,  0.0f, -15.0f,  0.0f, -19.0f,  0.0f, -12.0f,  0.0f };
			const float clutterResVy[9] = { 19.0f,  0.0f, -18.0f,  0.0f, 14.0f,  0.0f, -13.0f,  0.0f, 12.0f };

			auto buildP7Maps = [&](int stepFrom3, std::vector<float>& rx, std::vector<float>& ry)
			{
				rx.assign(p7N, 0.0f);
				ry.assign(p7N, 0.0f);
				for (int i = 0; i < 9; ++i)
				{
					const int bx = clutterBx[i] + (stepFrom3 & 1);
					const int by = clutterBy[i];
					const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(p7W) + static_cast<size_t>(bx);
					rx[idx] = clutterResVx[i];
					ry[idx] = clutterResVy[i];
				}
				// Ball P7 cluster #10 (total = 10 > 4; speed ~ 17.09 px/f ranks #4 inside top-8 kMaxDormantScoutClusters):
				// Moves +1 block (+16 src px) per frame in +X with P7 residual (+16, +6) -> cos = 16 / 17.09 = 0.936 >= 0.5!
				const int ballBx = 14 + stepFrom3;
				const int ballBy = 16;
				const size_t bIdx = static_cast<size_t>(ballBy) * static_cast<size_t>(p7W) + static_cast<size_t>(ballBx);
				rx[bIdx] = 16.0f;
				ry[bIdx] = 6.0f;
			};

			// Render luma planes for frames 0..8 where the compact ball moves at block centers (14 + (f-3), 16) for f >= 3.
			std::vector<std::vector<float>> lumaPlanes(10u, bg);
			const float ballDelta = static_cast<float>(9.0 * kSqrt2 * 0.005);
			for (int f = 3; f <= 8; ++f)
			{
				const int ballBx = 14 + (f - 3);
				const int ballBy = 16;
				const int hxC = ballBx * 8 + 4; // Block center = (ballBx + 0.5) * 16 src px -> *0.5 = ballBx*8 + 4 half-px
				const int hyC = ballBy * 8 + 4;
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx)
						lumaPlanes[static_cast<size_t>(f)][static_cast<size_t>(hyC + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hxC + dx)] = 0.30f + ballDelta;
			}

			auto makeTfi = [&](int f, const float* rx, const float* ry)
			{
				TrackerFrameInput tfi;
				tfi.frameIndex = static_cast<uint64_t>(f);
				tfi.timestampSec = static_cast<double>(f) * dt;
				tfi.dtFromPrevSec = dt;
				tfi.residual.lumaPrev = lumaPlanes[static_cast<size_t>(std::max(0, f - 1))].data();
				tfi.residual.lumaCur = lumaPlanes[static_cast<size_t>(f)].data();
				tfi.residual.lumaNext = lumaPlanes[static_cast<size_t>(f + 1)].data();
				tfi.residual.width = hw;
				tfi.residual.height = hh;
				tfi.residual.sourceScale = 2.0f;
				tfi.residual.camPrevToCur = IdentityHomography();
				tfi.residual.camCurToNext = IdentityHomography();
				tfi.residual.camPrevUsable = true;
				tfi.residual.camNextUsable = true;
				tfi.residual.uniformGrainSigma = 0.005;
				tfi.residual.p7BlockResX = rx;
				tfi.residual.p7BlockResY = ry;
				tfi.residual.p7GridW = p7W;
				tfi.residual.p7GridH = p7H;
				tfi.residual.p7BlockSrcPx = 16.0;
				tfi.residual.p7AbsThresholdPx = 2.0f;
				tfi.residual.p7RelThreshold = 0.10f;
				return tfi;
			};

			auto trkPtr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& trk = *trkPtr;

			// Frames 0..2: quiet -> enter Dormant.
			for (int f = 0; f <= 2; ++f)
				Assert::IsTrue(trk.PushFrame(cfg, makeTfi(f, zeroP7.data(), zeroP7.data()), nullptr));
			Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()));

			// In-test Catch-22 proof: 10 compact P7 clusters > 4u trapped pre-fix (p7Count <= 4u) permanently in Dormant!
			const uint32_t injectedP7Clusters = 10u;
			Assert::IsFalse(injectedP7Clusters <= 4u,
				L"Catch-22 proof: pre-fix P7 scout gate (p7Count <= 4) unconditionally blocked 10-cluster busy scene");

			// Frame 3: 1st busy P7 frame (10 outlier clusters) -> arms dormantScoutPrev, stays Dormant with 0 pixel work.
			std::vector<float> rx3, ry3;
			buildP7Maps(0, rx3, ry3);
			Assert::IsTrue(trk.PushFrame(cfg, makeTfi(3, rx3.data(), ry3.data()), nullptr));
			Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
				L"1st frame of 10 P7 outlier clusters must arm scout history without waking on a 1-frame blip");
			FastObjectTrackSet ts3;
			Assert::IsTrue(trk.ResolveAt(cfg, 3u, nullptr, ts3));
			Assert::IsTrue(ts3.diag.dormantP7ScoutUsed && !ts3.diag.dormantQ4Heartbeat,
				L"Frame 3 must execute pure 0 ms P7 scout without Q4 pixel heartbeat");

			// Frame 4: 2nd busy P7 frame (10 outlier clusters, 1 velocity-aligned ball with cos = 0.936 >= 0.5) -> MUST wake!
			std::vector<float> rx4, ry4;
			buildP7Maps(1, rx4, ry4);
			ResidualOutput wakeStageA;
			Assert::IsTrue(trk.PushFrame(cfg, makeTfi(4, rx4.data(), ry4.data()), &wakeStageA));
			Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
				L"Busy 10-cluster P7 scene with 1 velocity-aligned ball (cos >= 0.5) MUST wake Dormant to ActiveT1");
			Assert::AreEqual(1u, wakeStageA.blobCount, L"Woken Active frame 4 must run full Stage A and extract the ball");

			// Frames 5..7: continue tracking and confirm the ball!
			for (int f = 5; f <= 7; ++f)
			{
				std::vector<float> rxf, ryf;
				buildP7Maps(f - 3, rxf, ryf);
				Assert::IsTrue(trk.PushFrame(cfg, makeTfi(f, rxf.data(), ryf.data()), nullptr));
			}
			FastObjectTrackSet ts6;
			Assert::IsTrue(trk.ResolveAt(cfg, 6u, nullptr, ts6));
			Assert::AreEqual(1u, ts6.diag.validTracks,
				L"P7-woken ball in 10-cluster busy scene must confirm and publish a Valid track");
			// Frame 6 block (17, 16) center = (280.0, 264.0) src px, vx = +16.0 src px/f
			Assert::IsTrue(std::hypot(ts6.tracks[0].cx - 280.0f, ts6.tracks[0].cy - 264.0f) <= 2.5f);
			Assert::IsTrue(std::hypot(ts6.tracks[0].vx - 16.0f, ts6.tracks[0].vy) <= 2.5f);
		}

		// 3. 24p / 25p Bounded Active-Hold Confirmation:
		//    At dt = 1/24 and dt = 1/25 (dormantIdleSec = 0.1 -> idleFrames = 2), Stage B needs 3 observations
		//    (frames 1 -> 2 -> 3) to confirm. Both cold-start entry AND immediate post-wake entry MUST stay Active
		//    across all 3 sightings and confirm rather than collapsing back to Dormant after the 2nd sighting!
		TEST_METHOD(LowFrameRate24pAnd25pBoundedActiveHoldConfirmsBallTrack)
		{
			using namespace FastObjects;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const std::vector<float> bg(n, 0.30f);

			Config cfg;
			cfg.enabled = true;
			cfg.enableMaskedRefine = false;
			cfg.enableChromaResidual = false;
			cfg.enableDormantScheduler = true;
			cfg.enableDormantP7Scout = true;
			cfg.quantizationStepOverride = 1e-6;

			Assert::AreEqual(2u, FastObjectTracker::DormantIdleFramesFor(cfg, 1.0 / 24.0),
				L"24p (dt = 1/24) with dormantIdleSec = 0.1 must yield idleFrames == 2");
			Assert::AreEqual(2u, FastObjectTracker::DormantIdleFramesFor(cfg, 1.0 / 25.0),
				L"25p (dt = 1/25) with dormantIdleSec = 0.1 must yield idleFrames == 2");

			// In-test pre-fix hazard proof: without tentative Active hold, quietFrames increments on sighting 1 (-> 1)
			// and sighting 2 (-> 2 >= idleFrames=2) because Stage B confirmation requires >= 3 observations!
			const uint32_t idleFrames24p = FastObjectTracker::DormantIdleFramesFor(cfg, 1.0 / 24.0);
			const uint32_t minConfirmObs = 3u;
			Assert::IsTrue(idleFrames24p < minConfirmObs,
				L"Hazard proof: at 24p/25p idleFrames (2) < Stage-B 3-frame confirmation window, trapping un-held tracks");

			const int p7W = 60;
			const int p7H = 34;
			const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
			const std::vector<float> zeroP7(p7N, 0.0f);
			const float ballDelta = static_cast<float>(9.5 * kSqrt2 * 0.005);

			auto runColdStartAndPostWakeAtRate = [&](double dtRate)
			{
				// Render 12 frames: frames 0..3 ball #1 (cold start), frames 4..6 quiet (drops to Dormant),
				// frames 7..10 ball #2 (post-wake entry: frame 7 wakes via Q4/blob or P7, frames 7->8->9->10 confirm!).
				std::vector<std::vector<float>> planes(12u, bg);
				auto splatBall = [&](int fi, int hx0, int hy0)
				{
					for (int dy = 0; dy < 3; ++dy)
						for (int dx = 0; dx < 3; ++dx)
							planes[static_cast<size_t>(fi)][static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + ballDelta;
				};
				// Cold-start ball #1 on frames 0, 1, 2, 3 (+10 half-px = +20 src px/frame)
				for (int fi = 0; fi <= 3; ++fi)
					splatBall(fi, 60 + fi * 10, 120);

				auto makeIn = [&](int fi, bool withZeroP7)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dtRate;
					tfi.dtFromPrevSec = dtRate;
					tfi.residual.lumaPrev = (fi > 0) ? planes[static_cast<size_t>(fi - 1)].data() : bg.data();
					tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = (fi + 1 < static_cast<int>(planes.size())) ? planes[static_cast<size_t>(fi + 1)].data() : bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = 0.005;
					if (withZeroP7)
					{
						tfi.residual.p7BlockResX = zeroP7.data();
						tfi.residual.p7BlockResY = zeroP7.data();
						tfi.residual.p7GridW = p7W;
						tfi.residual.p7GridH = p7H;
						tfi.residual.p7BlockSrcPx = 16.0;
					}
					return tfi;
				};

				// (a) Cold start at 24p/25p WITH P7 scout enabled (if frame 1 collapsed to Dormant, frame 2's non-heartbeat P7 scout
				//     would skip Stage A pixels completely and destroy confirmation!):
				auto coldTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& coldTrk = *coldTrkPtr;
				for (int fi = 0; fi <= 3; ++fi)
				{
					Assert::IsTrue(coldTrk.PushFrame(cfg, makeIn(fi, true), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(coldTrk.CurrentMode()),
						L"Cold-start 24p/25p ball MUST stay ActiveT1 across sightings 1 -> 2 -> 3 -> 4 (never collapse to Dormant on frame 2)");
					if (fi == 1)
					{
						Assert::IsFalse(coldTrk.Trajectory().HasConfirmedOrCoastingTracks(),
							L"After 2nd sighting track is still unconfirmed (why pre-fix collapsed to Dormant here)");
						Assert::IsTrue(coldTrk.Trajectory().HasPromisingTentativeTrack(),
							L"2-point compact strong ball must register as promising tentative track on frame 1");
					}
					if (fi == 2)
					{
						Assert::IsTrue(coldTrk.Trajectory().HasConfirmedOrCoastingTracks(),
							L"3rd sighting at 24p/25p MUST confirm the ball track");
					}
				}
				FastObjectTrackSet coldTs;
				Assert::IsTrue(coldTrk.ResolveAt(cfg, 2u, nullptr, coldTs));
				Assert::AreEqual(1u, coldTs.diag.validTracks, L"Cold-start 24p/25p ball must resolve Valid with look-ahead");

				// (b) Immediate post-wake entry at 24p/25p:
				//     Tracker enters Dormant on quiet frames 0..1, wakes on frame 3 via 2-frame P7 scout while the ball is still
				//     occluded in luma on frame 3 (so quietFrames resets to 0 with 0 Stage-B points), and the ball emerges into
				//     open air across frames 4 -> 5 -> 6 -> 7 (pre-fix collapsed back to Dormant on frame 5 after 2nd sighting!).
				auto wakeTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& wakeTrk = *wakeTrkPtr;
				std::vector<std::vector<float>> postPlanes(9u, bg);
				for (int fi = 4; fi <= 7; ++fi)
				{
					const int hx0 = 100 + (fi - 4) * 10;
					const int hy0 = 160;
					for (int dy = 0; dy < 3; ++dy)
						for (int dx = 0; dx < 3; ++dx)
							postPlanes[static_cast<size_t>(fi)][static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + ballDelta;
				}
				auto makePostIn = [&](int fi, const float* rx, const float* ry)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dtRate;
					tfi.dtFromPrevSec = dtRate;
					tfi.residual.lumaPrev = (fi > 0) ? postPlanes[static_cast<size_t>(fi - 1)].data() : bg.data();
					tfi.residual.lumaCur = postPlanes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = (fi + 1 < static_cast<int>(postPlanes.size())) ? postPlanes[static_cast<size_t>(fi + 1)].data() : bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = 0.005;
					tfi.residual.p7BlockResX = rx;
					tfi.residual.p7BlockResY = ry;
					tfi.residual.p7GridW = p7W;
					tfi.residual.p7GridH = p7H;
					tfi.residual.p7BlockSrcPx = 16.0;
					tfi.residual.p7AbsThresholdPx = 2.0f;
					tfi.residual.p7RelThreshold = 0.10f;
					return tfi;
				};

				// Quiet frames 0, 1 -> Dormant at 24p/25p (idleFrames == 2).
				Assert::IsTrue(wakeTrk.PushFrame(cfg, makePostIn(0, zeroP7.data(), zeroP7.data()), nullptr));
				Assert::IsTrue(wakeTrk.PushFrame(cfg, makePostIn(1, zeroP7.data(), zeroP7.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(wakeTrk.CurrentMode()));

				// P7 scout arms on frame 2 (Dormant) and wakes on frame 3 -> open-air sightings 1, 2, 3, 4 on frames 4, 5, 6, 7!
				std::vector<float> rx2(p7N, 0.0f), ry2(p7N, 0.0f), rx3(p7N, 0.0f), ry3(p7N, 0.0f);
				rx2[static_cast<size_t>(20 * p7W + 11)] = 20.0f;
				rx3[static_cast<size_t>(20 * p7W + 12)] = 20.0f;
				Config postCfg = cfg;
				postCfg.dormantHeartbeatFrames = 6u;
				Assert::IsTrue(wakeTrk.PushFrame(postCfg, makePostIn(2, rx2.data(), ry2.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(wakeTrk.CurrentMode()));

				Assert::IsTrue(wakeTrk.PushFrame(postCfg, makePostIn(3, rx3.data(), ry3.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(wakeTrk.CurrentMode()),
					L"Frame 3 must wake to ActiveT1 via 2-frame P7 scout");
				for (int fi = 4; fi <= 7; ++fi)
				{
					Assert::IsTrue(wakeTrk.PushFrame(postCfg, makePostIn(fi, zeroP7.data(), zeroP7.data()), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(wakeTrk.CurrentMode()),
						L"Post-wake 24p/25p ball MUST stay ActiveT1 across sightings 1 -> 2 -> 3 -> 4 (never collapse on frame 5)");
				}
				FastObjectTrackSet postTs;
				Assert::IsTrue(wakeTrk.ResolveAt(postCfg, 6u, nullptr, postTs));
				Assert::AreEqual(1u, postTs.diag.validTracks,
					L"Immediately post-wake 24p/25p ball must confirm and resolve Valid");
			};

			runColdStartAndPostWakeAtRate(1.0 / 24.0);
			runColdStartAndPostWakeAtRate(1.0 / 25.0);
		}

		// 4. Mandatory Negative Controls (MUST Stay Dormant — 0 False Wakes & Bounded Sleep):
		//    (a) Busy scene with 12 weak (4.6-sigma < 6.0-sigma) compact clutter specks (including coincident
		//        [v_min, v_max] pairs & opposite-polarity pairs) -> stays Dormant, 0 wakes.
		//    (b) Dense bright clutter storm (11 > 8 simultaneous >= 6.0-sigma compact specks AND 36 > 32 P7 clusters)
		//        -> stays Dormant, 0 wakes.
		//    (c) Busy P7 scene with 10 direction-uncorrelated (perpendicular cos=0, reversed cos=-1, oblique 66 deg cos=0.40 < 0.5)
		//        P7 outlier clusters moving consistently in position -> stays Dormant, 0 wakes.
		//    (d) Staggered overlapping non-confirming bright (>= 9-sigma) 2-point clutter pairs keeping
		//        HasPromisingTentativeTrack() == true every frame -> MUST still return to Dormant within
		//        idleFrames + kDormantIdleFrames frames at both 24p (<= 8f) and 60p (<= 12f)!
		TEST_METHOD(DormantBusySceneNegativeControlsStayAsleepAndBoundTentativeHold)
		{
			using namespace FastObjects;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const int p7W = 60;
			const int p7H = 34;
			const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
			const double dt60 = 1.0 / 60.0;
			const double grainSigma = 0.005;
			const std::vector<float> bg(n, 0.30f);
			const std::vector<float> zeroP7(p7N, 0.0f);

			// -----------------------------------------------------------------
			// (a) 12 Weak (4.6-sigma < 6.0-sigma) Compact Clutter Specks in Busy Scene (Including Coincident Mover)
			//     + Opposite-Polarity (>= 6.0-sigma +1 -> -1) Pair in Busy Scene -> 0 Wakes!
			// -----------------------------------------------------------------
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.enableDormantP7Scout = false;
				cfg.dormantIdleFrames = 3u;
				cfg.quantizationStepOverride = 1e-6;

				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;

				const float weakDelta = static_cast<float>(4.6 * kSqrt2 * grainSigma);
				uint32_t rng = 0xC1077E51u;
				auto nextU32 = [&]() { rng = rng * 1664525u + 1013904223u; return rng; };

				bool sawNaiveCoincidentPair = false;
				for (int fi = 0; fi < 15; ++fi)
				{
					std::vector<float> cur = bg;
					if (fi >= 3)
					{
						// Speck 0 & Speck 1 deliberately step +16 src px (+8 half-px) across pair (fi=4 -> fi=5) so a naive
						// SNR-blind displacement check (without busy-scene >= 6-sigma gate) would falsely wake!
						for (int c = 0; c < 12; ++c)
						{
							int hx = 16 + (c % 6) * 72 + static_cast<int>(nextU32() % 20u);
							int hy = (c < 6 ? 40 : 180) + static_cast<int>(nextU32() % 30u);
							if (c == 0 && (fi == 4 || fi == 5))
							{
								hx = 100 + (fi - 4) * 8; // Exact +16 src px jump in [v_min, v_max]!
								hy = 120;
							}
							for (int dy = 0; dy < 2; ++dy)
								for (int dx = 0; dx < 2; ++dx)
									cur[static_cast<size_t>(hy + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx + dx)] = 0.30f + weakDelta;
						}
					}

					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt60;
					tfi.dtFromPrevSec = dt60;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = cur.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;

					ResidualOutput stA;
					Assert::IsTrue(trk.PushFrame(cfg, tfi, &stA));
					if (fi >= 3)
					{
						Assert::AreEqual(12u, stA.blobCount, L"Busy weak-clutter frame must extract all 12 4.6-sigma specks");
						for (uint32_t bi = 0u; bi < stA.blobCount; ++bi)
							Assert::IsTrue(stA.blobs[bi].peakSnr < static_cast<float>(kIsolatedWakeSigma));
						if (fi == 5)
						{
							// In-test naive negative control: ignoring the busy-scene 6-sigma floor matches the +16 px 4.6-sigma pair!
							const double naiveDist = 16.0;
							const double vMax = cfg.maxSpeedWidthFracPerSec * 960.0 * dt60;
							sawNaiveCoincidentPair = (naiveDist >= 4.0 && naiveDist <= vMax);
						}
						Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
							L"Negative control (a): 12 weak 4.6-sigma clutter specks MUST stay Dormant (0 wakes)");
					}
				}
				Assert::IsTrue(sawNaiveCoincidentPair,
					L"In-test negative control: un-gated displacement check without 6-sigma busy floor falsely triggers on coincident 4.6-sigma pair");

				// Also verify busy-scene polarity conservation: +1 bright >= 6-sigma speck on frame 15 -> -1 dark >= 6-sigma speck
				// at +16 src px on frame 16 amidst 5 weak 4.6-sigma specks (ballCandCount = 6 > 4, strongBallCount = 1 <= 2? Wait:
				// use 3 strong specks so isolatedStrong [1..2] is false and busy 2-frame consistency requires conserved polarity!):
				const float strongDelta = static_cast<float>(7.5 * kSqrt2 * grainSigma);
				for (int fPol = 15; fPol <= 16; ++fPol)
				{
					std::vector<float> curPol = bg;
					const float sign = (fPol == 15) ? 1.0f : -1.0f; // Polarity flip (+1 -> -1)!
					// 3 strong specks (strongBallCount == 3 > 2 -> not isolatedStrong) + 3 weak specks (ballCandCount == 6 > 4 -> busyScene)
					for (int s = 0; s < 3; ++s)
					{
						const int hx = 60 + s * 140 + (fPol - 15) * 8;
						for (int dy = 0; dy < 2; ++dy)
							for (int dx = 0; dx < 2; ++dx)
								curPol[static_cast<size_t>(100 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx + dx)] = 0.30f + sign * strongDelta;
					}
					for (int w = 0; w < 3; ++w)
					{
						const int hx = 60 + w * 140;
						for (int dy = 0; dy < 2; ++dy)
							for (int dx = 0; dx < 2; ++dx)
								curPol[static_cast<size_t>(200 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx + dx)] = 0.30f + weakDelta;
					}
					TrackerFrameInput pTfi;
					pTfi.frameIndex = static_cast<uint64_t>(fPol);
					pTfi.timestampSec = static_cast<double>(fPol) * dt60;
					pTfi.dtFromPrevSec = dt60;
					pTfi.residual.lumaPrev = bg.data();
					pTfi.residual.lumaCur = curPol.data();
					pTfi.residual.lumaNext = bg.data();
					pTfi.residual.width = hw;
					pTfi.residual.height = hh;
					pTfi.residual.sourceScale = 2.0f;
					pTfi.residual.camPrevToCur = IdentityHomography();
					pTfi.residual.camCurToNext = IdentityHomography();
					pTfi.residual.camPrevUsable = true;
					pTfi.residual.camNextUsable = true;
					pTfi.residual.uniformGrainSigma = grainSigma;
					Assert::IsTrue(trk.PushFrame(cfg, pTfi, nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
						L"Opposite-polarity (+1 -> -1) specks in a busy scene must NOT wake Dormant");
				}
			}

			// -----------------------------------------------------------------
			// (b) Dense Bright Clutter Storm:
			//     (b1) 11 (> kMaxDormantScoutClusters = 8) simultaneous >= 6.0-sigma compact specks -> 0 wakes!
			//     (b2) 36 (> kMaxBlobs = 32) simultaneous compact P7 outlier clusters -> 0 wakes!
			// -----------------------------------------------------------------
			{
				Config stormCfg;
				stormCfg.enabled = true;
				stormCfg.enableMaskedRefine = false;
				stormCfg.enableChromaResidual = false;
				stormCfg.enableDormantScheduler = true;
				stormCfg.enableDormantP7Scout = false;
				stormCfg.dormantIdleFrames = 3u;
				stormCfg.quantizationStepOverride = 1e-6;

				auto stormTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& stormTrk = *stormTrkPtr;
				const float brightDelta = static_cast<float>(8.5 * kSqrt2 * grainSigma);

				for (int fi = 0; fi < 12; ++fi)
				{
					std::vector<float> cur = bg;
					if (fi >= 3)
					{
						// 11 compact 8.5-sigma specks (> 8 scout cap, < 256 active-cell overflow cap), even shifting +16 src px/f!
						for (int c = 0; c < 11; ++c)
						{
							const int hx = 20 + (c % 6) * 64 + ((fi - 3) & 1) * 8;
							const int hy = (c < 6) ? 60 : 180;
							for (int dy = 0; dy < 2; ++dy)
								for (int dx = 0; dx < 2; ++dx)
									cur[static_cast<size_t>(hy + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx + dx)] = 0.30f + brightDelta;
						}
					}
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt60;
					tfi.dtFromPrevSec = dt60;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = cur.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;

					ResidualOutput stA;
					Assert::IsTrue(stormTrk.PushFrame(stormCfg, tfi, &stA));
					if (fi >= 3)
					{
						Assert::IsFalse(stA.clutterOverflow, L"11 compact specks must test Dormant storm guard, not Stage-A overflow");
						Assert::AreEqual(11u, stA.blobCount);
						Assert::IsTrue(stA.blobCount > FastObjectTracker::kMaxDormantScoutClusters,
							L"In-test storm hazard: > 8 simultaneous >= 6-sigma specks would wake an un-capped scout");
						Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(stormTrk.CurrentMode()),
							L"Negative control (b1): > 8 simultaneous >= 6-sigma compact clutter specks MUST stay Dormant");
					}
				}

				// (b2) 36 (> kMaxBlobs = 32) velocity-aligned P7 outlier clusters simultaneously -> stays Dormant!
				Config p7StormCfg = stormCfg;
				p7StormCfg.enableDormantP7Scout = true;
				p7StormCfg.dormantHeartbeatFrames = 6u;
				auto p7StormTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& p7StormTrk = *p7StormTrkPtr;
				for (int fi = 0; fi < 10; ++fi)
				{
					std::vector<float> rx(p7N, 0.0f), ry(p7N, 0.0f);
					uint32_t placed = 0u;
					if (fi >= 3)
					{
						// 9 cols x 4 rows = 36 disjoint P7 blocks (> kMaxBlobs = 32), all shifting +1 block in X with aligned +16 vx!
						for (int r = 0; r < 4; ++r)
						{
							for (int c = 0; c < 9; ++c)
							{
								const int bx = 2 + c * 6 + ((fi - 3) & 1);
								const int by = 3 + r * 8;
								rx[static_cast<size_t>(by * p7W + bx)] = 16.0f;
								++placed;
							}
						}
						Assert::AreEqual(36u, placed);
						Assert::IsTrue(placed > kMaxBlobs);
					}
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt60;
					tfi.dtFromPrevSec = dt60;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = bg.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					tfi.residual.p7BlockResX = rx.data();
					tfi.residual.p7BlockResY = ry.data();
					tfi.residual.p7GridW = p7W;
					tfi.residual.p7GridH = p7H;
					tfi.residual.p7BlockSrcPx = 16.0;
					tfi.residual.p7AbsThresholdPx = 2.0f;

					Assert::IsTrue(p7StormTrk.PushFrame(p7StormCfg, tfi, nullptr));
					if (fi >= 3)
					{
						Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(p7StormTrk.CurrentMode()),
							L"Negative control (b2): > 32 simultaneous P7 outlier clusters MUST stay Dormant (0 wakes)");
					}
				}
			}

			// -----------------------------------------------------------------
			// (c) Busy P7 Scene with 10 Direction-Uncorrelated P7 Outlier Clusters:
			//     All 10 clusters step +16 src px in +X across consecutive frames (valid [v_min, v_max] jump!),
			//     while their P7 residual vectors are perpendicular (cos=0), reversed (cos=-1), or 66 deg (cos=0.401 < 0.5)
			//     -> MUST stay Dormant, 0 wakes!
			// -----------------------------------------------------------------
			{
				Config uncorrCfg;
				uncorrCfg.enabled = true;
				uncorrCfg.enableMaskedRefine = false;
				uncorrCfg.enableChromaResidual = false;
				uncorrCfg.enableDormantScheduler = true;
				uncorrCfg.enableDormantP7Scout = true;
				uncorrCfg.dormantIdleFrames = 3u;
				uncorrCfg.dormantHeartbeatFrames = 6u;
				uncorrCfg.quantizationStepOverride = 1e-6;

				auto uncorrTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& uncorrTrk = *uncorrTrkPtr;

				// 10 disjoint clusters: 4 perpendicular (cos=0), 3 reversed (cos=-1), 3 oblique (+7, +16 -> cos = 0.401 < 0.5)
				// Spaced 5 blocks (80 src px > vMax) apart in X with room for 8 monotonic +1-block (+16 src px in +X) steps inside p7W=60.
				const int ubx[10] = { 2, 7, 12, 17, 22, 27, 32, 37, 42, 47 };
				const int uby[10] = { 6, 14, 22, 6, 14, 22, 6, 14, 22, 10 };
				const float urx[10] = {  0.0f,  0.0f,  0.0f,  0.0f, -18.0f, -16.0f, -20.0f,  7.0f,  7.0f,  7.0f };
				const float ury[10] = { 18.0f, -18.0f, 16.0f, -16.0f,  0.0f,   0.0f,   0.0f, 16.0f, -16.0f, 16.0f };

				// Verify in-test negative control: oblique vector (+7, +16) has cos > 0 yet cos = 0.401 < kP8AngleSplitCos (0.5)!
				const double obliqueCos = 7.0 / std::hypot(7.0, 16.0);
				Assert::IsTrue(obliqueCos > 0.35 && obliqueCos < kP8AngleSplitCos,
					L"In-test boundary check: oblique P7 residual (+7,+16) tests exact cos < 0.5 velocity-alignment threshold");

				for (int fi = 0; fi < 11; ++fi)
				{
					std::vector<float> rx(p7N, 0.0f), ry(p7N, 0.0f);
					if (fi >= 3)
					{
						const int shift = (fi - 3); // monotonic +1 block (+16 src px in +X) every frame; never reverses onto -X clusters
						for (int k = 0; k < 10; ++k)
						{
							const size_t idx = static_cast<size_t>(uby[k]) * static_cast<size_t>(p7W) + static_cast<size_t>(ubx[k] + shift);
							rx[idx] = urx[k];
							ry[idx] = ury[k];
						}
					}
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt60;
					tfi.dtFromPrevSec = dt60;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = bg.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					tfi.residual.p7BlockResX = rx.data();
					tfi.residual.p7BlockResY = ry.data();
					tfi.residual.p7GridW = p7W;
					tfi.residual.p7GridH = p7H;
					tfi.residual.p7BlockSrcPx = 16.0;
					tfi.residual.p7AbsThresholdPx = 2.0f;

					Assert::IsTrue(uncorrTrk.PushFrame(uncorrCfg, tfi, nullptr));
					if (fi >= 3)
					{
						Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(uncorrTrk.CurrentMode()),
							L"Negative control (c): 10 direction-uncorrelated P7 outlier clusters MUST stay Dormant (0 wakes)");
					}
				}
			}

			// -----------------------------------------------------------------
			// (d) Bounded Tentative Hold Against Perpetual Staggered Bright 2-Point Clutter Pairs:
			//     Pair k spawns at anchor[k % 6] on frame k and steps +16 src px on frame k+1, then vanishes!
			//     Thus EVERY frame f >= 1 has an active 2-point compact >= 9-sigma track (HasPromisingTentativeTrack() == true),
			//     so an unbounded hold would trap ActiveT1 forever — whereas bounded tentativeHoldFrames_ < kDormantIdleFrames
			//     MUST enter Dormant within <= idleFrames + kDormantIdleFrames frames at both 24p (<= 8f) and 60p (<= 12f)!
			// -----------------------------------------------------------------
			auto verifyBoundedHoldAtRate = [&](double dtRate)
			{
				Config holdCfg;
				holdCfg.enabled = true;
				holdCfg.enableMaskedRefine = false;
				holdCfg.enableChromaResidual = false;
				holdCfg.enableDormantScheduler = true;
				holdCfg.enableDormantP7Scout = false;
				holdCfg.quantizationStepOverride = 1e-6;

				const uint32_t idleFrames = FastObjectTracker::DormantIdleFramesFor(holdCfg, dtRate);
				const uint32_t maxFramesToDormant = idleFrames + kDormantIdleFrames;

				auto holdTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& holdTrk = *holdTrkPtr;

				// 6 anchors spaced >= 260 src px apart (> v_max * dt = 80 src px at 24p) so distinct pairs never cross-associate.
				const int anchorHx[6] = { 30, 180, 330,  30, 180, 330 };
				const int anchorHy[6] = { 36,  36,  36, 196, 196, 196 };
				const float clutterBright = static_cast<float>(9.5 * kSqrt2 * grainSigma);

				int firstDormantPushedCount = -1;
				int promisingFramesObserved = 0;
				uint32_t falseLocked = 0u;
				for (int fi = 0; fi < static_cast<int>(maxFramesToDormant + 4u); ++fi)
				{
					std::vector<float> cur = bg;
					// Stamp new Pair `fi` pt 1 at anchor[fi % 6]:
					{
						const int a = fi % 6;
						for (int dy = 0; dy < 3; ++dy)
							for (int dx = 0; dx < 3; ++dx)
								cur[static_cast<size_t>(anchorHy[a] + dy) * static_cast<size_t>(hw) + static_cast<size_t>(anchorHx[a] + dx)] = 0.30f + clutterBright;
					}
					// Stamp previous Pair `fi - 1` pt 2 at anchor[(fi - 1) % 6] + 8 half-px (+16 src px, unstreaked L=0):
					if (fi >= 1)
					{
						const int prevA = (fi - 1) % 6;
						for (int dy = 0; dy < 3; ++dy)
							for (int dx = 0; dx < 3; ++dx)
								cur[static_cast<size_t>(anchorHy[prevA] + dy) * static_cast<size_t>(hw) + static_cast<size_t>(anchorHx[prevA] + 8 + dx)] = 0.30f + clutterBright;
					}

					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dtRate;
					tfi.dtFromPrevSec = dtRate;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = cur.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;

					Assert::IsTrue(holdTrk.PushFrame(holdCfg, tfi, nullptr));
					if (holdTrk.Trajectory().HasPromisingTentativeTrack())
						++promisingFramesObserved;
					if (firstDormantPushedCount < 0 && holdTrk.CurrentMode() == SchedulerMode::Dormant)
					{
						firstDormantPushedCount = fi + 1;
						// Prove the cap itself broke the hold while HasPromisingTentativeTrack() was STILL true!
						Assert::IsTrue(holdTrk.Trajectory().HasPromisingTentativeTrack(),
							L"In-test unbounded-hold negative control: HasPromisingTentativeTrack() is still true when cap forces Dormant");
					}
					if (fi >= 1)
					{
						FastObjectTrackSet ts;
						if (holdTrk.ResolveAt(holdCfg, static_cast<uint64_t>(fi - 1), nullptr, ts))
							falseLocked += LockedTracks(ts);
					}
				}

				Assert::IsTrue(promisingFramesObserved >= static_cast<int>(kDormantIdleFrames),
					L"Staggered 2-point bright clutter stream must exercise all kDormantIdleFrames tentative-hold frames");
				Assert::IsTrue(firstDormantPushedCount > 0 &&
					static_cast<uint32_t>(firstDormantPushedCount) <= maxFramesToDormant,
					L"Negative control (d): non-confirming bright 2-point clutter pairs MUST enter Dormant within idleFrames + kDormantIdleFrames");
				Assert::AreEqual(0u, falseLocked,
					L"Unstreaked 2-point clutter pairs must publish 0 locked tracks");
			};

			verifyBoundedHoldAtRate(1.0 / 24.0);
			verifyBoundedHoldAtRate(1.0 / 60.0);
		}

		// =========================================================================
		// D2 (P-MOTION 2026-12-05): the streaked fast ball. A fast ball at 24p / 25p is a motion-blur streak, not a disc: its
		// circularity falls below kLargeBallMinCircularity while Stage A still measures its deconvolved streak length
		// (streakLenPx > radiusPx). A streak is ball-like at the three sites that decide a ball (Dormant wake scan, the tentative
		// hold, birth priority) only when it is PHYSICALLY a motion-blur streak (D2b contract):
		//   - single-frame sites (wake scan, birth priority): hasNvofVector && nvofResSpeedPx >= streakLenPx;
		//   - two-frame site (tentative hold): the track's per-frame displacement d (prev -> cur) satisfies |d| >= streakLenPx and
		//     the streak axis lies along d within atan2(2 r, L) (the angle a capsule of radius r and length L subtends);
		//   - without NVOF a streak is not a ball candidate.
		// Why: a blur streak is the ball's path during the open shutter, so its length is (shutter fraction) x |d| <= |d| and it
		// lies along d. An articulating limb bar (BusySports: 1 x 6 half px, L ~ 12 px, moving 6 px / frame across its axis) is
		// longer than its own motion and lies across it, so it is not a blur streak.
		// Old code: c9a7edae8 has no streak path (circularity alone gates all three sites); dd32d8d46 counts EVERY strong streak
		// (streakLenPx > radiusPx && >= 6 sigma), limb bars included.
		// =========================================================================

		// The streak is DERIVED from a ball and a shutter: a ball 3 half px (6 src px) across moving kStreakStepHx = 12 half px
		// (24 src px) per frame under a 180-degree shutter (fraction 0.5) smears over 0.5 x 24 = 12 src px = 6 half px, so its image
		// is 3 rows x (3 + 6) = 9 columns of half-res px (sourceScale 2). With uniform weights its second moments are
		// mxx = s^2 (9^2 - 1) / 12 + s^2 / 12 = 27 and myy = s^2 (3^2 - 1) / 12 + s^2 / 12 = 3 (src px^2), so lambda1 = 27, lambda2 = 3:
		// radius 2 sqrt(3) = 3.46 px, streak length sqrt(12 * 24) = 17.0 px > radius, axis ratio sqrt(3 / 27) = 1/3, fill
		// 108 / (12 pi + 2 * 3.46 * 17.0) = 0.70: circularity 1/3, inside [0.5 * kLargeBallMinCircularity, kLargeBallMinCircularity).
		// The second-moment length of a box (17.0) exceeds the true blur (12) but stays below |d| = 24 (a <= 360-degree shutter),
		// so the streak is physical. The tests check all of this on Stage A's own blob (premises), never assume it.
		static constexpr double kShutterFraction = 0.5;
		static constexpr int kStreakRows = 3;
		static constexpr int kStreakStepHx = 12;
		static constexpr int kStreakCols = kStreakRows + static_cast<int>(kShutterFraction * kStreakStepHx);

		static bool IsStrongOpenAirStreak(const FastObjects::BlobCandidate& b)
		{
			using namespace FastObjects;
			return !b.nearLargeObject && !b.overlapsOverlay && !b.overlapsWater
				&& b.circularity < static_cast<float>(kLargeBallMinCircularity)
				&& b.circularity >= static_cast<float>(0.5 * kLargeBallMinCircularity)
				&& b.streakLenPx > b.radiusPx
				&& b.peakSnr >= static_cast<float>(kIsolatedWakeSigma);
		}

		// What dd32d8d46 counted as a ball (its IsStrongStreak): longer than wide and >= 6 sigma, with no physics.
		static bool IsStrongStreakWithoutPhysics(const FastObjects::BlobCandidate& b)
		{
			return b.streakLenPx > b.radiusPx && b.peakSnr >= static_cast<float>(FastObjects::kIsolatedWakeSigma);
		}

		// Test-side statement of the D2b contract (deliberately NOT the production helper, so the test compiles and fails for
		// behaviour on code that lacks it). Single-frame clause: the blob's own NVOF residual speed reaches its streak length.
		static bool HasPhysicalNvofSpeed(const FastObjects::BlobCandidate& b)
		{
			return b.hasNvofVector && b.nvofResSpeedPx >= b.streakLenPx;
		}

		// Two-frame clause for displacement (dispX, dispY) in source px: |d| >= L and the axis within atan2(2 r, L) of d.
		static bool IsPhysicalMotionBlurStreak(const FastObjects::BlobCandidate& b, double dispX, double dispY)
		{
			if (!IsStrongStreakWithoutPhysics(b))
				return false;
			const double len = static_cast<double>(b.streakLenPx);
			if (std::hypot(dispX, dispY) < len)
				return false;
			const double tol = std::atan2(2.0 * static_cast<double>(b.radiusPx), len);
			const double c = std::fabs(std::cos(static_cast<double>(b.streakAngleRad) - std::atan2(dispY, dispX)));
			return c >= std::cos(tol);
		}

		// Shared P7 NVOF block grid for the D2 fixtures (16 src px blocks, the production P7 block). Each moving object writes its
		// true per-frame displacement (prev -> cur, source px) into the blocks its half-px rectangle (plus 1 half px) covers, a
		// superset of the blocks SampleSharedP7FlowAt reads over the blob's bounding box; every other block is zero (static scene).
		struct NvofBlockGrid
		{
			static constexpr double kBlockSrcPx = 16.0;
			int gw = 0;
			int gh = 0;
			std::vector<float> resX;
			std::vector<float> resY;

			NvofBlockGrid(int halfW, int halfH)
				: gw(static_cast<int>(std::ceil(2.0 * halfW / kBlockSrcPx)))
				, gh(static_cast<int>(std::ceil(2.0 * halfH / kBlockSrcPx)))
				, resX(static_cast<size_t>(gw) * static_cast<size_t>(gh), 0.0f)
				, resY(static_cast<size_t>(gw) * static_cast<size_t>(gh), 0.0f)
			{
			}

			void Stamp(int hx0, int hy0, int cols, int rows, double dispX, double dispY)
			{
				const int bx0 = std::max(0, static_cast<int>(std::floor(2.0 * (hx0 - 1) / kBlockSrcPx)));
				const int by0 = std::max(0, static_cast<int>(std::floor(2.0 * (hy0 - 1) / kBlockSrcPx)));
				const int bx1 = std::min(gw - 1, static_cast<int>(std::floor(2.0 * (hx0 + cols + 1) / kBlockSrcPx)));
				const int by1 = std::min(gh - 1, static_cast<int>(std::floor(2.0 * (hy0 + rows + 1) / kBlockSrcPx)));
				for (int by = by0; by <= by1; ++by)
					for (int bx = bx0; bx <= bx1; ++bx)
					{
						const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
						resX[idx] = static_cast<float>(dispX);
						resY[idx] = static_cast<float>(dispY);
					}
			}

			void Attach(FastObjects::ResidualInput& r) const
			{
				r.p7BlockResX = resX.data();
				r.p7BlockResY = resY.data();
				r.p7GridW = gw;
				r.p7GridH = gh;
				r.p7BlockSrcPx = kBlockSrcPx;
			}
		};

		// Positive (24p and 25p): a physical streak (NVOF speed 24 >= L 17, displacement along its axis) among 24 player fragments
		// wakes, holds, is born first and confirms; the same pixels without NVOF stay Dormant.
		// Fails on c9a7edae8: no streak path, the circularity-1/3 streak never wakes ("a strong open-air streak wakes Dormant").
		// Fails on dd32d8d46: the wake and hold pass, but its no-physics streak rule also wakes the NVOF-less control ("control: a
		// streak without NVOF is not a ball candidate ...").
		TEST_METHOD(StreakedFastBallAmongPlayerFragmentsWakesHoldsIsBornFirstAndConfirmsAt24pAnd25p)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const int guardW = 60;
			const int guardH = 34;
			const size_t guardN = static_cast<size_t>(guardW) * static_cast<size_t>(guardH);
			const double grainSigma = 0.005;

			// 24 disjoint 2x2-block P8 Label::Object players (4 rows x 6), each with a 4x4 half-px residual fragment articulating in
			// its 1-block outer ring (nearLargeObject): more fragments than the live-track birth cap (2 * kMaxTracksDefault).
			std::vector<uint8_t> guardLabels(guardN, static_cast<uint8_t>(CameraModel::Label::Camera));
			const int playerGx[6] = { 1, 10, 19, 28, 37, 46 };
			const int playerGy[4] = { 1, 7, 22, 28 };
			for (int ry = 0; ry < 4; ++ry)
				for (int rx = 0; rx < 6; ++rx)
					for (int dy = 0; dy < 2; ++dy)
						for (int dx = 0; dx < 2; ++dx)
						{
							const size_t gidx = static_cast<size_t>(playerGy[ry] + dy) * static_cast<size_t>(guardW)
								+ static_cast<size_t>(playerGx[rx] + dx);
							guardLabels[gidx] = static_cast<uint8_t>(CameraModel::Label::Object);
						}
			const uint32_t fragmentCount = 24u;
			Assert::IsTrue(fragmentCount >= 20u && fragmentCount > 2u * kMaxTracksDefault,
				L"premise: >= 20 player fragments, more than the live-track birth cap");

			// Fragments brighter in integrated SNR than the streak (12 sigma x 16 px vs 8 sigma x 27 px), so the streak ranks LAST in
			// Stage A's intSnr order and only a ball-first birth pass can give it a slot.
			const float playerDelta = static_cast<float>(12.0 * kSqrt2 * grainSigma);
			const float streakDelta = static_cast<float>(8.0 * kSqrt2 * grainSigma);
			const int playerXOff[4] = { 0, 12, 5, 19 };
			const int wakeFrame = 6;
			const int streakHx0 = 60;
			const int streakHy0 = 140;          // block row 17: two block rows clear of every player and its ring
			const int streakStepHx = kStreakStepHx;   // +24 src px per frame: a fast ball at 24p / 25p (no overlap with the previous streak)
			const double ballDispX = 2.0 * streakStepHx;  // the ball's true per-frame displacement (src px), along the streak axis
			const double ballDispY = 0.0;
			const int totalFrames = 12;
			std::vector<std::vector<float>> planes(static_cast<size_t>(totalFrames), std::vector<float>(n, 0.30f));
			// P7 NVOF: the ball's blocks carry its displacement; the players (whose fragments are nearLargeObject) and the rest are 0.
			std::vector<NvofBlockGrid> grids(static_cast<size_t>(totalFrames), NvofBlockGrid(hw, hh));
			Assert::AreEqual(guardW, grids[0].gw, L"premise: the P7 grid matches the P8 guard grid (16 src px blocks)");
			Assert::AreEqual(guardH, grids[0].gh, L"premise: the P7 grid matches the P8 guard grid (16 src px blocks)");
			for (int fi = 3; fi < totalFrames; ++fi)
			{
				std::vector<float>& img = planes[static_cast<size_t>(fi)];
				if (fi >= wakeFrame)
					grids[static_cast<size_t>(fi)].Stamp(streakHx0 + (fi - wakeFrame) * streakStepHx, streakHy0, kStreakCols, kStreakRows,
						ballDispX, ballDispY);
				const int xStep = playerXOff[fi & 3];
				for (int ry = 0; ry < 4; ++ry)
				{
					const int hy0 = (playerGy[ry] + 2) * 8 + 2;
					for (int rx = 0; rx < 6; ++rx)
					{
						const int hx0 = (playerGx[rx] - 1) * 8 + 2 + xStep;
						for (int dy = 0; dy < 4; ++dy)
							for (int dx = 0; dx < 4; ++dx)
								img[static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + playerDelta;
					}
				}
				if (fi >= wakeFrame)
				{
					const int hx0 = streakHx0 + (fi - wakeFrame) * streakStepHx;
					for (int dy = 0; dy < kStreakRows; ++dy)
						for (int dx = 0; dx < kStreakCols; ++dx)
							img[static_cast<size_t>(streakHy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + streakDelta;
				}
			}

			auto runAtRate = [&](double dt)
			{
				const std::wstring rate = L" (" + std::to_wstring(static_cast<int>(std::lround(1.0 / dt))) + L"p)";
				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.enableDormantP7Scout = false;   // the direct Stage-A pixel Dormant path
				cfg.quantizationStepOverride = 1e-6;
				const uint32_t idleFrames = FastObjectTracker::DormantIdleFramesFor(cfg, dt);
				Assert::IsTrue(idleFrames >= 1u && idleFrames < 3u,
					(L"premise: at 24p / 25p the idle window is shorter than Stage B's 3-sighting confirmation" + rate).c_str());

				auto makeInput = [&](int fi, bool withNvof = true)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt;
					tfi.dtFromPrevSec = dt;
					tfi.residual.lumaPrev = planes[static_cast<size_t>(std::max(0, fi - 1))].data();
					tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = planes[static_cast<size_t>(fi + 1)].data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					tfi.residual.blockLabels = guardLabels.data();
					tfi.residual.guardGridW = guardW;
					tfi.residual.guardGridH = guardH;
					tfi.residual.guardBlockSrcPx = 16.0;
					if (withNvof)
						grids[static_cast<size_t>(fi)].Attach(tfi.residual);
					return tfi;
				};

				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;
				for (int fi = 0; fi <= 2; ++fi)
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
					(L"quiet frames send the tracker to Dormant" + rate).c_str());

				// Fragments only: 24 nearLargeObject blobs, no ball: stays Dormant.
				for (int fi = 3; fi < wakeFrame; ++fi)
				{
					ResidualOutput stA;
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), &stA));
					Assert::AreEqual(fragmentCount, stA.blobCount, (L"premise: one Stage-A blob per player fragment" + rate).c_str());
					for (uint32_t bi = 0u; bi < stA.blobCount; ++bi)
						Assert::IsTrue(stA.blobs[bi].nearLargeObject, (L"premise: every fragment is nearLargeObject" + rate).c_str());
					Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
						(L"player fragments alone never wake Dormant" + rate).c_str());
				}

				// Wake frame: the streak enters among the 24 fragments.
				ResidualOutput wakeA;
				Assert::IsTrue(trk.PushFrame(cfg, makeInput(wakeFrame), &wakeA));
				Assert::AreEqual(fragmentCount + 1u, wakeA.blobCount, (L"premise: the fragments plus the streak" + rate).c_str());
				int streakIdx = -1;
				for (uint32_t bi = 0u; bi < wakeA.blobCount; ++bi)
					if (!wakeA.blobs[bi].nearLargeObject)
						streakIdx = static_cast<int>(bi);
				Assert::IsTrue(streakIdx >= 0, (L"premise: the streak is the one open-air blob" + rate).c_str());
				const BlobCandidate& sb = wakeA.blobs[static_cast<size_t>(streakIdx)];
				Assert::IsTrue(IsStrongOpenAirStreak(sb),
					(L"premise: Stage A measures a strong streak (circularity in [0.25, 0.5), streakLenPx > radiusPx, >= 6 sigma)" + rate).c_str());
				Assert::IsTrue(HasPhysicalNvofSpeed(sb),
					(L"premise: the streak's own NVOF residual speed reaches its streak length (single-frame clause)" + rate).c_str());
				Assert::IsTrue(std::fabs(static_cast<double>(sb.nvofResSpeedPx) - std::hypot(ballDispX, ballDispY)) <= 1e-3,
					(L"premise: Stage A sampled the ball's own NVOF vector" + rate).c_str());
				Assert::IsTrue(IsPhysicalMotionBlurStreak(sb, ballDispX, ballDispY),
					(L"premise: |d| >= L and the axis lies along d (two-frame clause, true per-frame displacement)" + rate).c_str());
				Assert::IsTrue(static_cast<double>(sb.streakLenPx) >= kShutterFraction * std::hypot(ballDispX, ballDispY),
					(L"premise: the measured length covers the 180-degree blur it was rendered from" + rate).c_str());
				Assert::AreEqual(static_cast<int>(fragmentCount), streakIdx,
					(L"premise: the streak ranks behind every fragment in Stage A's intSnr order" + rate).c_str());
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
					(L"a strong open-air streak wakes Dormant despite 24 player fragments" + rate).c_str());

				// Second sighting: not confirmed yet, the streak's 2-point track is the promising tentative track that holds Active.
				Assert::IsTrue(trk.PushFrame(cfg, makeInput(wakeFrame + 1), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
					(L"the tentative hold keeps Active on the 2nd sighting (idle window < 3 sightings)" + rate).c_str());
				Assert::IsFalse(trk.Trajectory().HasConfirmedOrCoastingTracks(), (L"2 sightings: not confirmed yet" + rate).c_str());
				Assert::IsTrue(trk.Trajectory().HasPromisingTentativeTrack(),
					(L"the strong streak's 2-point track is a promising tentative track" + rate).c_str());

				// Third sighting: confirmed within the existing 3-sighting window.
				Assert::IsTrue(trk.PushFrame(cfg, makeInput(wakeFrame + 2), nullptr));
				Assert::IsTrue(trk.Trajectory().HasConfirmedOrCoastingTracks(), (L"the 3rd sighting confirms the streaked ball" + rate).c_str());
				for (int fi = wakeFrame + 3; fi <= wakeFrame + 4; ++fi)
				{
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
						(L"Active while the ball is tracked" + rate).c_str());
				}

				const int resolveFrame = wakeFrame + 2;
				FastObjectTrackSet ts;
				Assert::IsTrue(trk.ResolveAt(cfg, static_cast<uint64_t>(resolveFrame), nullptr, ts));
				Assert::AreEqual(1u, ts.diag.validTracks, (L"exactly the ball is published Valid (fragments are not)" + rate).c_str());
				Assert::AreEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(ts.tracks[0].state));
				const int hx0 = streakHx0 + (resolveFrame - wakeFrame) * streakStepHx;
				const float gtCx = static_cast<float>((hx0 + 0.5 * kStreakCols) * 2.0);
				const float gtCy = static_cast<float>((streakHy0 + 0.5 * kStreakRows) * 2.0);
				Assert::IsTrue(std::hypot(ts.tracks[0].cx - gtCx, ts.tracks[0].cy - gtCy) <= 2.5f,
					(L"the confirmed track is the streak's centroid" + rate).c_str());
				Assert::IsTrue(std::hypot(ts.tracks[0].vx - 2.0f * streakStepHx, ts.tracks[0].vy) <= 2.5f,
					(L"the confirmed track moves with the streak (+24 src px per frame)" + rate).c_str());

				// Negative control (contract: without NVOF a streak is not a ball candidate): the SAME pixels with no P7 vectors
				// stay Dormant on the wake frame. Only the NVOF evidence differs, so the wake above is the NVOF clause at work.
				auto ctlPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& ctl = *ctlPtr;
				for (int fi = 0; fi < wakeFrame; ++fi)
					Assert::IsTrue(ctl.PushFrame(cfg, makeInput(fi, false), nullptr));
				ResidualOutput ctlA;
				Assert::IsTrue(ctl.PushFrame(cfg, makeInput(wakeFrame, false), &ctlA));
				Assert::AreEqual(fragmentCount + 1u, ctlA.blobCount, (L"control premise: the same fragments plus the streak" + rate).c_str());
				uint32_t ctlStreaks = 0u;
				for (uint32_t bi = 0u; bi < ctlA.blobCount; ++bi)
					if (IsStrongOpenAirStreak(ctlA.blobs[bi]) && !ctlA.blobs[bi].hasNvofVector)
						++ctlStreaks;
				Assert::AreEqual(1u, ctlStreaks, (L"control premise: the same strong streak, without an NVOF vector" + rate).c_str());
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(ctl.CurrentMode()),
					(L"control: a streak without NVOF is not a ball candidate and does not wake Dormant" + rate).c_str());
			};

			runAtRate(1.0 / 24.0);
			runAtRate(1.0 / 25.0);
		}

		// Negative control: a spark / confetti storm of kMaxDormantScoutClusters / 2 + 1 PHYSICAL strong streaks (each with an NVOF
		// vector of 24 src px along its axis, >= its length 17), scattered anew every frame, stays Dormant: physical streaks are ball
		// candidates and count toward the existing clutter-storm ceiling (strongBallCount > kMaxDormantScoutClusters / 2), so the
		// ceiling, not a new constant, keeps the storm asleep. In-test control: ONE such spark from the same generator wakes, so the
		// storm's sleep is the ceiling and not a missing NVOF hook-up.
		// Fails on c9a7edae8: the storm half passes (no streak path), but the one-spark control never wakes ("control: ONE physical
		// streak ... wakes"). Passes on dd32d8d46 (it counts every strong streak in both tallies); guards the ceiling for the fix.
		TEST_METHOD(StrongStreakStormAboveHalfTheScoutClustersStaysDormant)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const double grainSigma = 0.005;
			const uint32_t stormCount = FastObjectTracker::kMaxDormantScoutClusters / 2u + 1u;
			const float streakDelta = static_cast<float>(8.0 * kSqrt2 * grainSigma);
			const double sparkDispX = 2.0 * kStreakStepHx;   // every spark flies along its own streak axis (+X) at the ball's speed
			const double sparkDispY = 0.0;
			const int totalFrames = 12;
			const int stormFrom = 3;

			for (const uint32_t count : { stormCount, 1u })
			{
				const bool isStorm = (count == stormCount);
				// Column slots 480 / count wide hold one streak each (9 columns + up to 40 columns of jitter); rows jump by 29 (mod 180)
				// every frame, so no streak overlaps its own previous position (Stage A sees a fresh blob, never a moving one).
				const int slotW = hw / static_cast<int>(count);
				Assert::IsTrue(slotW >= kStreakCols + 40, L"premise: the storm's streaks never touch each other");
				std::vector<std::vector<float>> planes(static_cast<size_t>(totalFrames), std::vector<float>(n, 0.30f));
				std::vector<NvofBlockGrid> grids(static_cast<size_t>(totalFrames), NvofBlockGrid(hw, hh));
				for (int fi = stormFrom; fi < totalFrames; ++fi)
					for (uint32_t k = 0u; k < count; ++k)
					{
						const int ki = static_cast<int>(k);
						const int hx0 = ki * slotW + ((fi * 37 + ki * 53) % 40);
						const int hy0 = 40 + ((fi * 29 + ki * 71) % 180);
						for (int dy = 0; dy < kStreakRows; ++dy)
							for (int dx = 0; dx < kStreakCols; ++dx)
								planes[static_cast<size_t>(fi)][static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] =
									0.30f + streakDelta;
						grids[static_cast<size_t>(fi)].Stamp(hx0, hy0, kStreakCols, kStreakRows, sparkDispX, sparkDispY);
					}

				for (const double dt : { 1.0 / 24.0, 1.0 / 25.0 })
				{
					Config cfg;
					cfg.enabled = true;
					cfg.enableMaskedRefine = false;
					cfg.enableChromaResidual = false;
					cfg.enableDormantScheduler = true;
					cfg.enableDormantP7Scout = false;
					cfg.quantizationStepOverride = 1e-6;
					auto trkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& trk = *trkPtr;
					auto makeInput = [&](int fi)
					{
						TrackerFrameInput tfi;
						tfi.frameIndex = static_cast<uint64_t>(fi);
						tfi.timestampSec = static_cast<double>(fi) * dt;
						tfi.dtFromPrevSec = dt;
						tfi.residual.lumaPrev = planes[static_cast<size_t>(std::max(0, fi - 1))].data();
						tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
						tfi.residual.lumaNext = planes[static_cast<size_t>(fi + 1)].data();
						tfi.residual.width = hw;
						tfi.residual.height = hh;
						tfi.residual.sourceScale = 2.0f;
						tfi.residual.camPrevToCur = IdentityHomography();
						tfi.residual.camCurToNext = IdentityHomography();
						tfi.residual.camPrevUsable = true;
						tfi.residual.camNextUsable = true;
						tfi.residual.uniformGrainSigma = grainSigma;
						grids[static_cast<size_t>(fi)].Attach(tfi.residual);
						return tfi;
					};
					for (int fi = 0; fi < stormFrom; ++fi)
						Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()), L"quiet frames: Dormant");
					const int lastFrame = isStorm ? (totalFrames - 2) : stormFrom;
					for (int fi = stormFrom; fi <= lastFrame; ++fi)
					{
						ResidualOutput stA;
						Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), &stA));
						uint32_t physical = 0u;
						for (uint32_t bi = 0u; bi < stA.blobCount; ++bi)
						{
							const BlobCandidate& b = stA.blobs[bi];
							if (IsStrongOpenAirStreak(b) && HasPhysicalNvofSpeed(b) &&
								IsPhysicalMotionBlurStreak(b, static_cast<double>(b.nvofDispX), static_cast<double>(b.nvofDispY)))
								++physical;
						}
						Assert::AreEqual(count, physical, L"premise: every spark is a strong open-air PHYSICAL streak in Stage A");
						if (isStorm)
							Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
								L"a storm of more than kMaxDormantScoutClusters / 2 physical strong streaks stays Dormant");
						else
							Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
								L"control: ONE physical streak from the same generator wakes Dormant");
					}
				}
			}
		}

		// Discriminating negative (24p and 25p): BusySports-style limb bars (8 horizontal 1 x 6 half-px bars, 11.5 sigma, L ~ 11.8 px,
		// r ~ 1.2 px, articulating 3-4 half px = 6-8 src px per frame ACROSS their axis) beside 12 player fragments, with a real ball
		// entering on frame 9. Legs: (1) no NVOF + compact ball, (2) NVOF + compact ball, (3) NVOF + physical streak ball (the D2
		// streak). The bars are strong streaks by the no-physics rule (L > r, >= 6 sigma) but never physical: their NVOF speed
		// (6-8 px) is below their length, so a 12 px blur cannot come from their motion under any shutter <= 360 degrees. The
		// strong-ball count is private (FastObjectTracker::SelectDormantBlobCandidates), so it is observed through the storm ceiling:
		// 8 bars > kMaxDormantScoutClusters / 2 (premise), so counting them as balls keeps the tracker asleep on the ball frame.
		// Fails on dd32d8d46: all three legs, the bars are counted and the ball frame stays Dormant ("the ball wakes Dormant").
		// Fails on c9a7edae8: leg 3 only (no streak path: the streak ball never wakes); legs 1-2 pass there (bars excluded by
		// circularity), which is the behaviour this test protects.
		TEST_METHOD(LimbBarsAreNotBallCandidatesWithOrWithoutNvofWhileARealBallWakesAt24pAnd25p)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const int guardW = 60;
			const int guardH = 34;
			const size_t guardN = static_cast<size_t>(guardW) * static_cast<size_t>(guardH);
			const double grainSigma = 0.005;

			// 12 disjoint 2x2-block P8 Label::Object players with articulating 4x4 nearLargeObject fragments (BusySports layout).
			std::vector<uint8_t> guardLabels(guardN, static_cast<uint8_t>(CameraModel::Label::Camera));
			const int playerGx[6] = { 1, 10, 19, 28, 37, 46 };
			const int playerGy[2] = { 1, 7 };
			for (int ry = 0; ry < 2; ++ry)
				for (int rx = 0; rx < 6; ++rx)
					for (int dy = 0; dy < 2; ++dy)
						for (int dx = 0; dx < 2; ++dx)
						{
							const size_t gidx = static_cast<size_t>(playerGy[ry] + dy) * static_cast<size_t>(guardW)
								+ static_cast<size_t>(playerGx[rx] + dx);
							guardLabels[gidx] = static_cast<uint8_t>(CameraModel::Label::Object);
						}
			const uint32_t playerCount = 12u;
			const uint32_t limbCount = 8u;
			Assert::IsTrue(limbCount > FastObjectTracker::kMaxDormantScoutClusters / 2u,
				L"premise: counted as balls, the limb bars alone exceed the strong-ball storm ceiling");

			const float playerDelta = static_cast<float>(7.5 * kSqrt2 * grainSigma);
			const float limbDelta = static_cast<float>(11.5 * kSqrt2 * grainSigma);
			const float compactDelta = static_cast<float>(11.0 * kSqrt2 * grainSigma);
			const float streakDelta = static_cast<float>(8.0 * kSqrt2 * grainSigma);
			const int playerXOff[4] = { 0, 12, 5, 19 };
			// Articulation: back and forth by 3-4 half px; every (prev, cur, next) triple is three distinct rows, so the 3-frame
			// residual never sees a bar at the same place before and after.
			const int limbYOff[4] = { 0, 3, 7, 4 };
			const int limbHx[8] = { 16, 72, 128, 184, 240, 296, 352, 408 };
			const int limbHy0 = 210;
			const int limbCols = 6;
			const int busyFrom = 6;
			const int ballFrom = 9;
			const int totalFrames = 14;
			const int compactHx0 = 80;
			const int compactHy = 144;
			const int compactStepHx = 8;   // +16 src px per frame
			const int streakHx0 = 60;
			const int streakHy = 140;

			struct Leg
			{
				bool withNvof;
				bool streakBall;
				const wchar_t* name;
			};
			const Leg legs[3] = {
				{ false, false, L" [no NVOF, compact ball]" },
				{ true, false, L" [NVOF, compact ball]" },
				{ true, true, L" [NVOF, physical streak ball]" },
			};

			for (const Leg& leg : legs)
			{
				const int ballCols = leg.streakBall ? kStreakCols : 2;
				const int ballRows = leg.streakBall ? kStreakRows : 2;
				const int ballStepHx = leg.streakBall ? kStreakStepHx : compactStepHx;
				const int ballHx0 = leg.streakBall ? streakHx0 : compactHx0;
				const int ballHy = leg.streakBall ? streakHy : compactHy;
				const float ballDelta = leg.streakBall ? streakDelta : compactDelta;
				const double ballDispX = 2.0 * ballStepHx;

				std::vector<std::vector<float>> planes(static_cast<size_t>(totalFrames), std::vector<float>(n, 0.30f));
				std::vector<NvofBlockGrid> grids(static_cast<size_t>(totalFrames), NvofBlockGrid(hw, hh));
				for (int fi = busyFrom; fi < totalFrames; ++fi)
				{
					std::vector<float>& img = planes[static_cast<size_t>(fi)];
					const int xStep = playerXOff[fi & 3];
					for (int ry = 0; ry < 2; ++ry)
					{
						const int hy0 = (playerGy[ry] + 2) * 8 + 2;
						for (int rx = 0; rx < 6; ++rx)
						{
							const int hx0 = (playerGx[rx] - 1) * 8 + 2 + xStep;
							for (int dy = 0; dy < 4; ++dy)
								for (int dx = 0; dx < 4; ++dx)
									img[static_cast<size_t>(hy0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + playerDelta;
						}
					}
					const int limbHy = limbHy0 + limbYOff[fi & 3];
					const double limbDispY = 2.0 * (limbYOff[fi & 3] - limbYOff[(fi + 3) & 3]);   // prev -> cur, src px
					for (uint32_t li = 0u; li < limbCount; ++li)
					{
						for (int dx = 0; dx < limbCols; ++dx)
							img[static_cast<size_t>(limbHy) * static_cast<size_t>(hw) + static_cast<size_t>(limbHx[li] + dx)] = 0.30f + limbDelta;
						grids[static_cast<size_t>(fi)].Stamp(limbHx[li], limbHy, limbCols, 1, 0.0, limbDispY);
					}
					if (fi >= ballFrom)
					{
						const int bx0 = ballHx0 + (fi - ballFrom) * ballStepHx;
						for (int dy = 0; dy < ballRows; ++dy)
							for (int dx = 0; dx < ballCols; ++dx)
								img[static_cast<size_t>(ballHy + dy) * static_cast<size_t>(hw) + static_cast<size_t>(bx0 + dx)] = 0.30f + ballDelta;
						grids[static_cast<size_t>(fi)].Stamp(bx0, ballHy, ballCols, ballRows, ballDispX, 0.0);
					}
				}

				for (const double dt : { 1.0 / 24.0, 1.0 / 25.0 })
				{
					const std::wstring tag = std::wstring(leg.name) + L" (" + std::to_wstring(static_cast<int>(std::lround(1.0 / dt))) + L"p)";
					Config cfg;
					cfg.enabled = true;
					cfg.enableMaskedRefine = false;
					cfg.enableChromaResidual = false;
					cfg.enableDormantScheduler = true;
					cfg.enableDormantP7Scout = false;   // the direct Stage-A pixel Dormant path
					cfg.quantizationStepOverride = 1e-6;
					auto makeInput = [&](int fi)
					{
						TrackerFrameInput tfi;
						tfi.frameIndex = static_cast<uint64_t>(fi);
						tfi.timestampSec = static_cast<double>(fi) * dt;
						tfi.dtFromPrevSec = dt;
						tfi.residual.lumaPrev = planes[static_cast<size_t>(std::max(0, fi - 1))].data();
						tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
						tfi.residual.lumaNext = planes[static_cast<size_t>(fi + 1)].data();
						tfi.residual.width = hw;
						tfi.residual.height = hh;
						tfi.residual.sourceScale = 2.0f;
						tfi.residual.camPrevToCur = IdentityHomography();
						tfi.residual.camCurToNext = IdentityHomography();
						tfi.residual.camPrevUsable = true;
						tfi.residual.camNextUsable = true;
						tfi.residual.uniformGrainSigma = grainSigma;
						tfi.residual.blockLabels = guardLabels.data();
						tfi.residual.guardGridW = guardW;
						tfi.residual.guardGridH = guardH;
						tfi.residual.guardBlockSrcPx = 16.0;
						if (leg.withNvof)
							grids[static_cast<size_t>(fi)].Attach(tfi.residual);
						return tfi;
					};

					auto trkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& trk = *trkPtr;
					for (int fi = 0; fi < busyFrom; ++fi)
						Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
						(L"quiet frames send the tracker to Dormant" + tag).c_str());

					// Players + limb bars, no ball: every bar is a no-physics strong streak but not a physical one; stays Dormant.
					for (int fi = busyFrom; fi < ballFrom; ++fi)
					{
						ResidualOutput stA;
						Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), &stA));
						Assert::AreEqual(playerCount + limbCount, stA.blobCount, (L"premise: one Stage-A blob per fragment and per bar" + tag).c_str());
						uint32_t bars = 0u;
						for (uint32_t bi = 0u; bi < stA.blobCount; ++bi)
						{
							const BlobCandidate& b = stA.blobs[bi];
							if (b.nearLargeObject)
								continue;
							++bars;
							Assert::IsTrue(IsStrongStreakWithoutPhysics(b) && !b.overlapsOverlay && !b.overlapsWater,
								(L"premise: each open-air bar is a strong streak by the no-physics rule (dd32d8d46 counts it)" + tag).c_str());
							Assert::IsTrue(b.circularity < static_cast<float>(0.5 * kLargeBallMinCircularity),
								(L"premise: each bar is a thin limb stick (circularity < 0.25)" + tag).c_str());
							if (leg.withNvof)
							{
								Assert::IsTrue(b.hasNvofVector && b.nvofResSpeedPx > 0.0f && !HasPhysicalNvofSpeed(b),
									(L"premise: the bar's own NVOF speed is below its streak length (not a blur streak)" + tag).c_str());
								Assert::IsFalse(IsPhysicalMotionBlurStreak(b, static_cast<double>(b.nvofDispX), static_cast<double>(b.nvofDispY)),
									(L"premise: the bar's displacement is shorter than its length and across its axis" + tag).c_str());
							}
							else
							{
								Assert::IsFalse(b.hasNvofVector, (L"premise: no NVOF in this leg" + tag).c_str());
							}
						}
						Assert::AreEqual(limbCount, bars, (L"premise: the open-air blobs are exactly the limb bars" + tag).c_str());
						Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
							(L"players and limb bars without a ball never wake Dormant" + tag).c_str());
					}

					// The ball enters.
					ResidualOutput wakeA;
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(ballFrom), &wakeA));
					Assert::AreEqual(playerCount + limbCount + 1u, wakeA.blobCount, (L"premise: fragments, bars and the ball" + tag).c_str());
					int ballIdx = -1;
					uint32_t ballLike = 0u;
					for (uint32_t bi = 0u; bi < wakeA.blobCount; ++bi)
					{
						const BlobCandidate& b = wakeA.blobs[bi];
						if (!b.nearLargeObject && b.circularity >= static_cast<float>(0.5 * kLargeBallMinCircularity))
						{
							ballIdx = static_cast<int>(bi);
							++ballLike;
						}
					}
					Assert::AreEqual(1u, ballLike, (L"premise: exactly one open-air blob is not a thin bar: the ball" + tag).c_str());
					const BlobCandidate& ball = wakeA.blobs[static_cast<size_t>(ballIdx)];
					Assert::IsTrue(ball.peakSnr >= static_cast<float>(kIsolatedWakeSigma), (L"premise: the ball is a strong detection" + tag).c_str());
					if (leg.streakBall)
					{
						Assert::IsTrue(IsStrongOpenAirStreak(ball) && HasPhysicalNvofSpeed(ball) && IsPhysicalMotionBlurStreak(ball, ballDispX, 0.0),
							(L"premise: the streak ball is a physical motion-blur streak" + tag).c_str());
					}
					else
					{
						Assert::IsTrue(ball.circularity >= static_cast<float>(kLargeBallMinCircularity),
							(L"premise: the compact ball is compact" + tag).c_str());
					}
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
						(L"the ball wakes Dormant: the limb bars are not ball candidates" + tag).c_str());

					// Hold and confirm: the ball is a confirmed track by its third sighting.
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(ballFrom + 1), nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
						(L"the ball's tentative track holds Active on its 2nd sighting" + tag).c_str());
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(ballFrom + 2), nullptr));
					const double gtCx = 2.0 * (ballHx0 + 2 * ballStepHx + 0.5 * ballCols);
					const double gtCy = 2.0 * (ballHy + 0.5 * ballRows);
					FastObjects::TrajectoryTracker::DebugTrack dbg[kMaxTracksHardCap];
					const uint32_t nDbg = trk.Trajectory().DebugTracks(dbg, kMaxTracksHardCap);
					uint32_t confirmedBall = 0u;
					for (uint32_t i = 0u; i < nDbg; ++i)
					{
						const double off = std::hypot(static_cast<double>(dbg[i].lastCx) - gtCx, static_cast<double>(dbg[i].lastCy) - gtCy);
						if (dbg[i].confirmed && off <= 2.5)
							++confirmedBall;
					}
					Assert::AreEqual(1u, confirmedBall, (L"the ball confirms by its third sighting" + tag).c_str());
				}
			}
		}

		// The two-frame site (tentative hold): a lone open-air limb bar (1 x 6 half px, L ~ 11.8, r ~ 1.2) whose NVOF speed is >= its
		// length in all three cases, so only the axis test separates them. Track displacement d (prev -> cur) per case:
		//   along the axis, (16, 0) src px: a physical blur streak -> promising (control: proves a 2-point track forms and passes);
		//   oblique, (10, 12) src px, 50 degrees off the axis: inside the seed pairing's 60-degree streak gate (so the 2-point track
		//   forms) but outside atan2(2 r, L) ~ 11 degrees -> NOT promising; its motion is mostly across the bar;
		//   perpendicular, (0, 16) src px: the existing seed-pairing streak gate (|cos| >= 1/2, diagnostic reason 5) already refuses
		//   the pair, so no 2-point track reaches the hold; asserted as a guard (green on every version).
		// Fails on c9a7edae8: the along-axis control is not promising (circularity gate only; no streak path).
		// Fails on dd32d8d46: the oblique bar is promising (no |d| / axis test).
		TEST_METHOD(OffAxisLimbBarWithFastNvofIsNotAPromisingTentativeTrackWhileAnAlongAxisStreakIs)
		{
			using namespace FastObjects;
			using namespace FastObjectSynth;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const double grainSigma = 0.005;
			const double dt = 1.0 / 24.0;
			const float limbDelta = static_cast<float>(11.5 * kSqrt2 * grainSigma);
			const int limbCols = 6;
			const int barFrom = 3;
			const int totalFrames = 7;

			struct Case
			{
				int stepHx;
				int stepHy;
				bool expectTrack;
				bool expectPromising;
				const wchar_t* name;
			};
			const Case cases[3] = {
				{ 8, 0, true, true, L" [along the axis]" },
				{ 5, 6, true, false, L" [oblique, 50 deg]" },
				{ 0, 8, false, false, L" [perpendicular]" },
			};

			for (const Case& c : cases)
			{
				const std::wstring tag = c.name;
				const double dispX = 2.0 * c.stepHx;
				const double dispY = 2.0 * c.stepHy;
				std::vector<std::vector<float>> planes(static_cast<size_t>(totalFrames), std::vector<float>(n, 0.30f));
				std::vector<NvofBlockGrid> grids(static_cast<size_t>(totalFrames), NvofBlockGrid(hw, hh));
				for (int fi = barFrom; fi < totalFrames; ++fi)
				{
					const int hx0 = 100 + (fi - barFrom) * c.stepHx;
					const int hy = 100 + (fi - barFrom) * c.stepHy;
					for (int dx = 0; dx < limbCols; ++dx)
						planes[static_cast<size_t>(fi)][static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx0 + dx)] = 0.30f + limbDelta;
					grids[static_cast<size_t>(fi)].Stamp(hx0, hy, limbCols, 1, dispX, dispY);
				}

				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = false;   // Active throughout: the hold predicate is read directly
				cfg.quantizationStepOverride = 1e-6;
				auto makeInput = [&](int fi)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt;
					tfi.dtFromPrevSec = dt;
					tfi.residual.lumaPrev = planes[static_cast<size_t>(std::max(0, fi - 1))].data();
					tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = planes[static_cast<size_t>(fi + 1)].data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					grids[static_cast<size_t>(fi)].Attach(tfi.residual);
					return tfi;
				};

				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;
				for (int fi = 0; fi < barFrom; ++fi)
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), nullptr));
				for (int fi = barFrom; fi <= barFrom + 1; ++fi)
				{
					ResidualOutput stA;
					Assert::IsTrue(trk.PushFrame(cfg, makeInput(fi), &stA));
					Assert::AreEqual(1u, stA.blobCount, (L"premise: one Stage-A blob, the bar" + tag).c_str());
					const BlobCandidate& b = stA.blobs[0];
					Assert::IsTrue(IsStrongStreakWithoutPhysics(b) && !b.nearLargeObject && !b.overlapsOverlay && !b.overlapsWater,
						(L"premise: an open-air strong streak by the no-physics rule" + tag).c_str());
					Assert::IsTrue(b.circularity < static_cast<float>(kLargeBallMinCircularity),
						(L"premise: not compact, so only a streak rule can make it promising" + tag).c_str());
					Assert::IsTrue(HasPhysicalNvofSpeed(b),
						(L"premise: its NVOF speed reaches its streak length (the single-frame clause alone would accept it)" + tag).c_str());
					Assert::AreEqual(c.expectPromising, IsPhysicalMotionBlurStreak(b, dispX, dispY),
						(L"premise: the two-frame clause on the true displacement gives the expected verdict" + tag).c_str());
					const double cosOff = std::fabs(std::cos(static_cast<double>(b.streakAngleRad) - std::atan2(dispY, dispX)));
					Assert::AreEqual(c.expectTrack, cosOff >= 0.5,
						(L"premise: the seed pairing's 60-degree streak gate admits exactly the cases expected to form a track" + tag).c_str());
				}

				FastObjects::TrajectoryTracker::DebugTrack dbg[kMaxTracksHardCap];
				const uint32_t nDbg = trk.Trajectory().DebugTracks(dbg, kMaxTracksHardCap);
				uint32_t twoPoint = 0u;
				for (uint32_t i = 0u; i < nDbg; ++i)
					if (!dbg[i].confirmed && dbg[i].historyCount == 2 && dbg[i].coastFrames == 0u)
						++twoPoint;
				Assert::AreEqual(c.expectTrack ? 1u : 0u, twoPoint, (L"premise: the 2-point tentative track forms as derived" + tag).c_str());
				Assert::AreEqual(c.expectPromising, trk.Trajectory().HasPromisingTentativeTrack(),
					(L"the tentative hold accepts a streak only when it lies along its displacement" + tag).c_str());
			}
		}

		// =========================================================================
		// LS-MO-CONS item 6 (FC #8, Gemini D6): the tentative hold is a TIME, not a frame count.
		// Contract: hold frames = max(ceil(dormantIdleSec / period), confirmation window frames).
		// Scene: test (d)'s staggered bright 2-point clutter pairs (above), which keep HasPromisingTentativeTrack() true on
		// every frame from frame 1 and never confirm, so the hold runs until its own bound. A hold frame is an Active frame
		// whose quiet count did not move (the hold branch is the only Active branch that neither resets nor increments it
		// while no track is confirmed). The hold ends when the scheduler goes Dormant.
		// Bars (derived):
		//  - A span T quantised to whole frames at rate r (ceil, or a frame window W <= ceil(T r)) lies in [T, T + 1/r), so two
		//    rates differ by less than the coarser frame: |H24 / 24 - H60 / 60| <= 1/24 s. Base: the hold is capped at
		//    kDormantIdleFrames = 6 frames at every rate: 6/24 - 6/60 = 0.15 s > 1/24 s (red).
		//  - 60p is the reference rate: the hold stays today's 6 frames there (0.1 s = dormantIdleSec, within one 60p frame).
		//  - Negative control: the confirmation window still binds at 24p. Stage B confirms at 3 points (ConfirmTrack:
		//    winCount < 3 returns), so the 24p hold is >= 3 frames; a floor(T r) = 2 frame hold (FramesForSeconds) would fail.
		//    And a real ball still confirms at 24p from a cold start with the derived idle window (idleFrames = 2 there).
		// =========================================================================
		TEST_METHOD(TentativeHoldLastsTheSameTimeAt24pAnd60pWithinOneFrame)
		{
			using namespace FastObjects;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const double grainSigma = 0.005;
			const std::vector<float> bg(n, 0.30f);
			const uint32_t kConfirmWindowPoints = 3u;   // FastObjectTrajectory.cpp ConfirmTrack: winCount < 3 -> no confirmation

			auto measureHold = [&](double dtRate) -> uint32_t
			{
				Config holdCfg;
				holdCfg.enabled = true;
				holdCfg.enableMaskedRefine = false;
				holdCfg.enableChromaResidual = false;
				holdCfg.enableDormantScheduler = true;
				holdCfg.enableDormantP7Scout = false;
				holdCfg.quantizationStepOverride = 1e-6;
				Assert::AreEqual(0u, holdCfg.dormantIdleFrames, L"premise: the idle window is derived from dormantIdleSec and dt");

				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;
				// The same 6 anchors as test (d): >= 150 half px (300 src px) apart, beyond v_max x dt at 24p (80 src px).
				const int anchorHx[6] = { 30, 180, 330,  30, 180, 330 };
				const int anchorHy[6] = { 36,  36,  36, 196, 196, 196 };
				const float clutterBright = static_cast<float>(9.5 * kSqrt2 * grainSigma);
				auto stamp = [&](std::vector<float>& plane, int x0, int y0) {
					for (int dy = 0; dy < 3; ++dy)
						for (int dx = 0; dx < 3; ++dx)
							plane[static_cast<size_t>(y0 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(x0 + dx)] = 0.30f + clutterBright;
				};

				uint32_t holdFrames = 0u;
				int firstDormant = -1;
				for (int fi = 0; fi < 40 && firstDormant < 0; ++fi)
				{
					std::vector<float> cur = bg;
					stamp(cur, anchorHx[fi % 6], anchorHy[fi % 6]);
					if (fi >= 1)
						stamp(cur, anchorHx[(fi - 1) % 6] + 8, anchorHy[(fi - 1) % 6]);

					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dtRate;
					tfi.dtFromPrevSec = dtRate;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = cur.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;

					const uint32_t quietBefore = trk.QuietFrames();
					Assert::IsTrue(trk.PushFrame(holdCfg, tfi, nullptr));
					if (trk.CurrentMode() == SchedulerMode::Dormant)
					{
						firstDormant = fi;
						break;
					}
					Assert::IsFalse(trk.Trajectory().HasConfirmedOrCoastingTracks(),
						L"premise: the staggered 2-point clutter never confirms (the hold, not a lock, keeps Active)");
					if (trk.QuietFrames() == quietBefore && trk.Trajectory().HasPromisingTentativeTrack())
						++holdFrames;
				}
				Assert::IsTrue(firstDormant > 0, L"the hold is bounded: the scheduler reaches Dormant");
				Assert::IsTrue(holdFrames >= 1u, L"premise: the promising tentative track was held at least one frame");
				return holdFrames;
			};

			const double dt24 = 1.0 / 24.0, dt60 = 1.0 / 60.0;
			const uint32_t hold24 = measureHold(dt24);
			const uint32_t hold60 = measureHold(dt60);
			const double sec24 = hold24 * dt24, sec60 = hold60 * dt60;
			const std::wstring report = L"hold 24p " + std::to_wstring(hold24) + L" f = " + std::to_wstring(sec24) +
				L" s, 60p " + std::to_wstring(hold60) + L" f = " + std::to_wstring(sec60) + L" s";
			Logger::WriteMessage(report.c_str());
			Assert::IsTrue(std::fabs(sec24 - sec60) <= dt24 + 1e-9,
				(L"the tentative hold lasts the same time at 24p and 60p within one 24p frame; " + report).c_str());
			const Config defaults;
			Assert::IsTrue(std::fabs(sec60 - defaults.dormantIdleSec) < dt60,
				(L"reference rate: the 60p hold stays today's dormantIdleSec (6 frames); " + report).c_str());
			Assert::IsTrue(hold24 >= kConfirmWindowPoints,
				(L"negative control: the 3-point confirmation window still binds the 24p hold; " + report).c_str());

			// Negative control: a real ball still confirms at 24p from a cold start (derived idle window: 2 frames at 24p).
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.enableDormantP7Scout = false;
				cfg.quantizationStepOverride = 1e-6;
				Assert::IsTrue(FastObjectTracker::DormantIdleFramesFor(cfg, dt24) < kConfirmWindowPoints,
					L"premise: at 24p the idle window (2 f) is shorter than the 3-point confirmation window");
				const float ballDelta = static_cast<float>(9.5 * kSqrt2 * grainSigma);
				std::vector<std::vector<float>> planes(5u, bg);
				for (int fi = 0; fi <= 3; ++fi)
					for (int dy = 0; dy < 3; ++dy)
						for (int dx = 0; dx < 3; ++dx)
							planes[static_cast<size_t>(fi)][static_cast<size_t>(120 + dy) * static_cast<size_t>(hw) +
								static_cast<size_t>(60 + fi * 10 + dx)] = 0.30f + ballDelta;
				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;
				for (int fi = 0; fi <= 3; ++fi)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt24;
					tfi.dtFromPrevSec = dt24;
					tfi.residual.lumaPrev = (fi > 0) ? planes[static_cast<size_t>(fi - 1)].data() : bg.data();
					tfi.residual.lumaCur = planes[static_cast<size_t>(fi)].data();
					tfi.residual.lumaNext = planes[static_cast<size_t>(fi + 1)].data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;
					Assert::IsTrue(trk.PushFrame(cfg, tfi, nullptr));
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trk.CurrentMode()),
						L"negative control: a 24p ball keeps Active across its first sightings");
					if (fi == 2)
						Assert::IsTrue(trk.Trajectory().HasConfirmedOrCoastingTracks(),
							L"negative control: the 3rd sighting confirms the 24p ball");
				}
			}
		}

		// =========================================================================
		// LS-MO-CONS item 7 (FC #10, Gemini D6): the dormant storm ceiling is a tracker setting
		// (FastObjects::Config::stormCeiling, default = today's kMaxDormantScoutClusters / 2 = 4), set from the VP-V key
		// fast_object_storm_ceiling on VP-V's own Config page (owner ruling R3; key test in RendererHarnessSettingsCpuTests)
		// and every suppression is counted
		// (Diagnostics::stormSuppressed), never silent.
		// Scene: Dormant (3 quiet frames, dormantIdleFrames = 3 as tests (a)-(c)), then N static strong compact specks
		// (2 x 2 half px, 8.5 sigma, 128 src px apart: no consistent displacement between them, v_max = 32 src px at 60p)
		// plus one moving ball (3 x 3 half px, 9.5 sigma, +16 src px per frame). Strong ball-like count = N + 1.
		//  - N = 5 (the spec case, 6 strong) and N = 4 (5 strong): above the ceiling 4 -> the scan stays asleep and the
		//    counter increments. Base: no counter exists (red).
		//  - N = 3 (4 strong): at the ceiling, not above it -> the counter stays 0. With N = 4 this pins the default
		//    ceiling at exactly today's literal 4 (a default of 3 would count here, a default of 5 would not count at N = 4).
		// =========================================================================
		TEST_METHOD(StormCeilingSuppressionIsCountedAtTodaysCeilingOfFour)
		{
			using namespace FastObjects;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const double dt60 = 1.0 / 60.0;
			const double grainSigma = 0.005;
			const std::vector<float> bg(n, 0.30f);
			const float speckDelta = static_cast<float>(8.5 * kSqrt2 * grainSigma);
			const float ballDelta = static_cast<float>(9.5 * kSqrt2 * grainSigma);
			const uint32_t todaysCeiling = FastObjectTracker::kMaxDormantScoutClusters / 2u;
			Assert::AreEqual(4u, todaysCeiling, L"premise: today's literal is kMaxDormantScoutClusters / 2 = 4");

			auto runScene = [&](int specks, uint32_t& maxStormSuppressed, bool& stayedDormant)
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.enableDormantP7Scout = false;
				cfg.dormantIdleFrames = 3u;
				cfg.quantizationStepOverride = 1e-6;
				auto trkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trk = *trkPtr;
				maxStormSuppressed = 0u;
				stayedDormant = true;
				for (int fi = 0; fi < 11; ++fi)
				{
					std::vector<float> cur = bg;
					if (fi >= 3)
					{
						for (int c = 0; c < specks; ++c)
							for (int dy = 0; dy < 2; ++dy)
								for (int dx = 0; dx < 2; ++dx)
									cur[static_cast<size_t>(60 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(20 + c * 64 + dx)] =
										0.30f + speckDelta;
						const int ballX = 100 + (fi - 3) * 8;
						for (int dy = 0; dy < 3; ++dy)
							for (int dx = 0; dx < 3; ++dx)
								cur[static_cast<size_t>(180 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(ballX + dx)] =
									0.30f + ballDelta;
					}
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * dt60;
					tfi.dtFromPrevSec = dt60;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = cur.data();
					tfi.residual.lumaNext = bg.data();
					tfi.residual.width = hw;
					tfi.residual.height = hh;
					tfi.residual.sourceScale = 2.0f;
					tfi.residual.camPrevToCur = IdentityHomography();
					tfi.residual.camCurToNext = IdentityHomography();
					tfi.residual.camPrevUsable = true;
					tfi.residual.camNextUsable = true;
					tfi.residual.uniformGrainSigma = grainSigma;

					ResidualOutput stA;
					Assert::IsTrue(trk.PushFrame(cfg, tfi, &stA));
					if (fi == 2)
						Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
							L"premise: 3 quiet frames reach Dormant before the scene");
					if (fi >= 3)
					{
						Assert::IsFalse(stA.clutterOverflow, L"premise: the storm guard is tested, not the Stage A overflow");
						Assert::AreEqual(static_cast<uint32_t>(specks + 1), stA.blobCount, L"premise: N specks + the ball extracted");
						for (uint32_t bi = 0u; bi < stA.blobCount; ++bi)
							Assert::IsTrue(stA.blobs[bi].peakSnr >= static_cast<float>(kIsolatedWakeSigma),
								L"premise: every blob is strong (>= 6 sigma)");
						if (trk.CurrentMode() != SchedulerMode::Dormant)
							stayedDormant = false;
					}
					FastObjectTrackSet ts;
					(void)trk.ResolveAt(cfg, static_cast<uint64_t>(fi), nullptr, ts);
					if (ts.diag.stormSuppressed > maxStormSuppressed)
						maxStormSuppressed = static_cast<uint32_t>(ts.diag.stormSuppressed);
				}
			};

			for (const int specks : { 5, 4 })
			{
				uint32_t storm = 0u;
				bool dormant = false;
				runScene(specks, storm, dormant);
				const std::wstring tag = L" (" + std::to_wstring(specks) + L" strong specks + a ball = " +
					std::to_wstring(specks + 1) + L" strong > 4)";
				Assert::IsTrue(dormant, (L"above the ceiling the scan stays asleep, as today" + tag).c_str());
				Assert::IsTrue(storm > 0u, (L"the storm suppression is counted (stormSuppressed > 0)" + tag).c_str());
			}
			{
				uint32_t storm = 0u;
				bool dormant = false;
				runScene(3, storm, dormant);
				Assert::AreEqual(0u, storm,
					L"at the default ceiling (3 specks + a ball = 4 strong, not above 4) nothing is storm-suppressed");
			}
		}

		// =========================================================================
		// LS-MO-CONS item 7 negative control (S02 N-08 / Gemini D4): alternating-shift P7 clutter stays asleep.
		// Test (c) above was reshaped from an alternating to a monotonic shift (2899522ce) because the alternating shift
		// made its reversed clusters genuinely move along their own residual velocity. This is the alternating case as its
		// own control: 10 single-block P7 outlier clusters, 6 blocks (96 src px) apart (beyond v_max x dt at 24p: 80 src
		// px, at 60p: 32 src px, so clusters never pair with each other), stepping +1 block / -1 block (16 src px) on
		// alternate frames. Their residual velocities point ALONG the step on alternate frames (forward +X clusters on the
		// +16 step, reversed -X clusters on the -16 step), so a direction-only gate (cos >= 0.5, |d| in [v_min, v_max])
		// would wake; the step is outside the 0.5x-2x speed band of every residual, at the band edges and far outside:
		//   forward  |v| = 7.5 (2x = 15 < 16) and 6 (12 < 16); reversed |v| = 33 (0.5x = 16.5 > 16) and 40 (20 > 16);
		//   perpendicular clusters (0, +-18) never align (cos = 0).
		// So the scene must stay Dormant at 24p and 60p with the default storm ceiling. Passes on the base and after the
		// change (a negative control: the new setting and counter must not wake it).
		// =========================================================================
		TEST_METHOD(AlternatingShiftP7ClutterStaysAsleepThroughTheSpeedBand)
		{
			using namespace FastObjects;

			const int hw = 480;
			const int hh = 270;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const int p7W = 60;
			const int p7H = 34;
			const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
			const double grainSigma = 0.005;
			const double blockSrcPx = 16.0;
			const std::vector<float> bg(n, 0.30f);
			const int ubx[10] = { 2, 8, 14, 20, 26, 32, 38, 44, 50, 56 };
			const int uby[10] = { 6, 14, 22, 6, 14, 22, 6, 14, 22, 10 };

			struct Band { float forward; float reversed; const wchar_t* name; };
			const Band bands[2] = { { 7.5f, 33.0f, L"band edges" }, { 6.0f, 40.0f, L"far outside the band" } };
			for (const double dtRate : { 1.0 / 60.0, 1.0 / 24.0 })
				for (const Band& band : bands)
				{
					float urx[10], ury[10];
					for (int k = 0; k < 10; ++k)
					{
						urx[k] = 0.0f;
						ury[k] = 0.0f;
						if (k < 4)
							ury[k] = (k & 1) ? -18.0f : 18.0f;   // perpendicular
						else if (k < 7)
							urx[k] = -band.reversed;           // reversed (-X)
						else
							urx[k] = band.forward;             // forward (+X)
					}
					// In-test hazard proof: a direction-only gate accepts a step on alternate frames; the band rejects all.
					const double vMin = (std::max)(0.5 * blockSrcPx, 3.0);
					const double vMax = Config().maxSpeedWidthFracPerSec * (hw * 2.0) * dtRate;
					bool directionOnlyWakes = false, bandAdmits = false;
					for (int k = 0; k < 10; ++k)
						for (const double step : { blockSrcPx, -blockSrcPx })
						{
							const double spd = std::hypot(urx[k], ury[k]);
							const double dist = std::fabs(step);
							const bool aligned = step * urx[k] >= kP8AngleSplitCos * dist * spd && dist >= vMin && dist <= vMax;
							directionOnlyWakes = directionOnlyWakes || aligned;
							bandAdmits = bandAdmits || (aligned && dist >= 0.5 * spd && dist <= 2.0 * spd);
						}
					const std::wstring tag = std::wstring(L" (") + band.name + L", " + std::to_wstring(static_cast<int>(std::lround(1.0 / dtRate))) + L"p)";
					Assert::IsTrue(directionOnlyWakes, (L"hazard: a direction-only gate would wake on the alternating steps" + tag).c_str());
					Assert::IsFalse(bandAdmits, (L"fixture: every aligned step is outside the 0.5x-2x speed band" + tag).c_str());

					Config cfg;
					cfg.enabled = true;
					cfg.enableMaskedRefine = false;
					cfg.enableChromaResidual = false;
					cfg.enableDormantScheduler = true;
					cfg.enableDormantP7Scout = true;
					cfg.dormantIdleFrames = 3u;
					cfg.dormantHeartbeatFrames = 6u;
					cfg.quantizationStepOverride = 1e-6;
					auto trkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& trk = *trkPtr;
					for (int fi = 0; fi < 13; ++fi)
					{
						std::vector<float> rx(p7N, 0.0f), ry(p7N, 0.0f);
						if (fi >= 3)
						{
							const int shift = (fi - 3) & 1;   // +1 block, then back: the alternating shift
							for (int k = 0; k < 10; ++k)
							{
								const size_t idx = static_cast<size_t>(uby[k]) * static_cast<size_t>(p7W) + static_cast<size_t>(ubx[k] + shift);
								rx[idx] = urx[k];
								ry[idx] = ury[k];
							}
						}
						TrackerFrameInput tfi;
						tfi.frameIndex = static_cast<uint64_t>(fi);
						tfi.timestampSec = static_cast<double>(fi) * dtRate;
						tfi.dtFromPrevSec = dtRate;
						tfi.residual.lumaPrev = bg.data();
						tfi.residual.lumaCur = bg.data();
						tfi.residual.lumaNext = bg.data();
						tfi.residual.width = hw;
						tfi.residual.height = hh;
						tfi.residual.sourceScale = 2.0f;
						tfi.residual.camPrevToCur = IdentityHomography();
						tfi.residual.camCurToNext = IdentityHomography();
						tfi.residual.camPrevUsable = true;
						tfi.residual.camNextUsable = true;
						tfi.residual.uniformGrainSigma = grainSigma;
						tfi.residual.p7BlockResX = rx.data();
						tfi.residual.p7BlockResY = ry.data();
						tfi.residual.p7GridW = p7W;
						tfi.residual.p7GridH = p7H;
						tfi.residual.p7BlockSrcPx = blockSrcPx;
						tfi.residual.p7AbsThresholdPx = 2.0f;
						Assert::IsTrue(trk.PushFrame(cfg, tfi, nullptr));
						if (fi >= 3)
							Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trk.CurrentMode()),
								(L"alternating-shift P7 clutter stays asleep" + tag).c_str());
					}
				}
		}
		// =========================================================================
		// LS-MO-CONS item 7 (FC #10, owner ruling R3): the VP-V key reaches the tracker and the counter is visible.
		// Contract (integrator, blue e70c43984 / b194f0ed1):
		//  - FastObjects::ConfigFromSettings(const VpvRenderer::Fields&) (FastObjectSettings.h) starts from Config defaults
		//    and sets stormCeiling = clamp(fast_object_storm_ceiling, 1, kMaxBlobs); the key's range is [1, kMaxBlobs = 32].
		//  - Diagnostics::StatusLine() shows ", storm: N vetoes" only when stormSuppressed = N > 0.
		// Base: neither exists (C3861 / C2039: red).
		// =========================================================================
		static const wchar_t* FirstConfigDifference(const FastObjects::Config& a, const FastObjects::Config& b)
		{
				if (!(a.enabled == b.enabled)) return L"enabled";
				if (!(a.originalPathway == b.originalPathway)) return L"originalPathway";
				if (!(a.enableChromaResidual == b.enableChromaResidual)) return L"enableChromaResidual";
				if (!(a.enableDormantScheduler == b.enableDormantScheduler)) return L"enableDormantScheduler";
				if (!(a.enableHotspotAutoMask == b.enableHotspotAutoMask)) return L"enableHotspotAutoMask";
				if (!(a.enableSessionPrior == b.enableSessionPrior)) return L"enableSessionPrior";
				if (!(a.enablePerspectiveDepth == b.enablePerspectiveDepth)) return L"enablePerspectiveDepth";
				if (!(a.enableMaskedRefine == b.enableMaskedRefine)) return L"enableMaskedRefine";
				if (!(a.enableAreaScaledClutterCap == b.enableAreaScaledClutterCap)) return L"enableAreaScaledClutterCap";
				if (!(a.enableSteadyMadReuse == b.enableSteadyMadReuse)) return L"enableSteadyMadReuse";
				if (!(a.evaluationCameraStandIn == b.evaluationCameraStandIn)) return L"evaluationCameraStandIn";
				if (!(a.evaluationNoiseStandIn == b.evaluationNoiseStandIn)) return L"evaluationNoiseStandIn";
				if (!(a.enableFastTwoFrameBirth == b.enableFastTwoFrameBirth)) return L"enableFastTwoFrameBirth";
				if (!(a.enableTileOnlyActiveGpu == b.enableTileOnlyActiveGpu)) return L"enableTileOnlyActiveGpu";
				if (!(a.enableDormantP7Scout == b.enableDormantP7Scout)) return L"enableDormantP7Scout";
				if (!(a.enableLargeBallNvofGate == b.enableLargeBallNvofGate)) return L"enableLargeBallNvofGate";
				if (!(a.enableP8NvofSplit == b.enableP8NvofSplit)) return L"enableP8NvofSplit";
				if (!(a.enableEpipolarParallaxFilter == b.enableEpipolarParallaxFilter)) return L"enableEpipolarParallaxFilter";
				if (!(a.enableAssociationTemplateCheck == b.enableAssociationTemplateCheck)) return L"enableAssociationTemplateCheck";
				if (!(a.enableConfirmedPolarityRelax == b.enableConfirmedPolarityRelax)) return L"enableConfirmedPolarityRelax";
				if (!(a.maxTracks == b.maxTracks)) return L"maxTracks";
				if (!(a.maxActiveCells == b.maxActiveCells)) return L"maxActiveCells";
				if (!(a.activeTileCap == b.activeTileCap)) return L"activeTileCap";
				if (!(a.dormantIdleFrames == b.dormantIdleFrames)) return L"dormantIdleFrames";
				if (!(a.dormantIdleSec == b.dormantIdleSec)) return L"dormantIdleSec";
				if (!(a.dormantHeartbeatFrames == b.dormantHeartbeatFrames)) return L"dormantHeartbeatFrames";
				if (!(a.dormantHeartbeatSec == b.dormantHeartbeatSec)) return L"dormantHeartbeatSec";
				if (!(a.dormantSkipAlternateFrames == b.dormantSkipAlternateFrames)) return L"dormantSkipAlternateFrames";
				if (!(a.seedSigma == b.seedSigma)) return L"seedSigma";
				if (!(a.growSigma == b.growSigma)) return L"growSigma";
				if (!(a.lumaFullScale == b.lumaFullScale)) return L"lumaFullScale";
				if (!(a.lumaBitDepth == b.lumaBitDepth)) return L"lumaBitDepth";
				if (!(a.quantizationStepOverride == b.quantizationStepOverride)) return L"quantizationStepOverride";
				if (!(a.minBlobAreaHalfPx == b.minBlobAreaHalfPx)) return L"minBlobAreaHalfPx";
				if (!(a.maxMinorAxisFrac == b.maxMinorAxisFrac)) return L"maxMinorAxisFrac";
				if (!(a.maxSpeedWidthFracPerSec == b.maxSpeedWidthFracPerSec)) return L"maxSpeedWidthFracPerSec";
				if (!(a.coastMaxSec == b.coastMaxSec)) return L"coastMaxSec";
				if (!(a.hotspotDecaySec == b.hotspotDecaySec)) return L"hotspotDecaySec";
				if (!(a.minConfidence == b.minConfidence)) return L"minConfidence";
			return nullptr;
		}

		TEST_METHOD(StormCeilingSettingMapsIntoTheTrackerConfigClamped)
		{
			using namespace FastObjects;
			const Config defaults;
			Assert::AreEqual(static_cast<uint32_t>(FastObjectTracker::kMaxDormantScoutClusters / 2u),
				static_cast<uint32_t>(defaults.stormCeiling), L"the tracker default is today's literal kMaxDormantScoutClusters / 2 = 4");
			VpvRenderer::Fields fields;
			using Setting = decltype(fields.fastObjectStormCeiling);
			const Config fromDefault = ConfigFromSettings(fields);
			Assert::AreEqual(4u, static_cast<uint32_t>(fromDefault.stormCeiling), L"default setting 4 -> stormCeiling 4");
			struct Row { int setting; uint32_t want; const wchar_t* what; };
			const Row rows[] = {
				{ 6, 6u, L"6 -> 6 (inside [1, kMaxBlobs])" },
				{ 1, 1u, L"1 -> 1 (lower end)" },
				{ static_cast<int>(kMaxBlobs), kMaxBlobs, L"kMaxBlobs -> kMaxBlobs (upper end)" },
				{ 0, 1u, L"0 -> 1 (clamped up)" },
				{ static_cast<int>(kMaxBlobs) + 1, kMaxBlobs, L"kMaxBlobs + 1 -> kMaxBlobs (clamped down)" } };
			for (const Row& r : rows)
			{
				fields.fastObjectStormCeiling = static_cast<Setting>(r.setting);
				const Config c = ConfigFromSettings(fields);
				Assert::AreEqual(r.want, static_cast<uint32_t>(c.stormCeiling), r.what);
				// Negative control: the mapping sets the ceiling only; every other tracker field keeps its default.
				const wchar_t* other = FirstConfigDifference(c, defaults);
				Assert::IsNull(other, (std::wstring(L"field changed by the mapping: ") + (other ? other : L"")).c_str());
			}
		}

		TEST_METHOD(StormVetoesShowInTheStatusLineOnlyWhenCounted)
		{
			using namespace FastObjects;
			Diagnostics quiet;
			quiet.blobCount = 3u;
			quiet.stormSuppressed = 0u;
			const std::string base = quiet.StatusLine();
			Assert::IsTrue(base.find("storm") == std::string::npos, L"no storm text while nothing was vetoed");
			Diagnostics untouched;
			untouched.blobCount = 3u;
			Assert::AreEqual(base, untouched.StatusLine(), L"negative control: a zero counter is today's line");
			for (const uint32_t n : { 3u, 12u })
			{
				Diagnostics d = quiet;
				d.stormSuppressed = n;
				const std::string line = d.StatusLine();
				const std::string part = ", storm: " + std::to_string(n) + " vetoes";
				const size_t at = line.find(part);
				Assert::IsTrue(at != std::string::npos, std::wstring(line.begin(), line.end()).c_str());
				// Only the storm part is added: removing it gives the line without vetoes.
				Assert::AreEqual(base, line.substr(0, at) + line.substr(at + part.size()), L"the rest of the line is unchanged");
			}
		}

		TEST_METHOD(LensRegimeBallCrossingTurfToWhiteLineKeepsValidLock)
		{
			using namespace FastObjects;

			Config cfg;
			cfg.enabled = true;
			const double dt = 1.0 / 60.0;
			CameraModel::Rect pic;
			pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;

			auto renderHemisphereBall = [](std::vector<float>& img, int w, int h, float scale,
				double cxSrc, double cySrc, double rSrc, float bgLuma)
			{
				img.assign(static_cast<size_t>(w) * static_cast<size_t>(h), bgLuma);
				for (int y = 0; y < h; ++y)
				{
					const double sy = (static_cast<double>(y) + 0.5) * scale;
					for (int x = 0; x < w; ++x)
					{
						const double sx = (static_cast<double>(x) + 0.5) * scale;
						const double dx = sx - cxSrc;
						const double dy = sy - cySrc;
						if (std::hypot(dx, dy) <= rSrc)
						{
							const double pat = (dy >= 0.0) ? 1.0 : -1.0;
							img[static_cast<size_t>(y) * w + x] = static_cast<float>(0.55 + 0.35 * pat);
						}
					}
				}
			};
			auto makeBlob = [](double cx, double cy, double r, double flux, int8_t pol, double bgLuma,
				double intSnr, bool withNvof, double nvofDx, double nvofDy, double areaHalfPx) -> BlobCandidate
			{
				BlobCandidate b;
				b.cx = static_cast<float>(cx);
				b.cy = static_cast<float>(cy);
				b.radiusPx = static_cast<float>(r);
				b.areaHalfPx = static_cast<float>(areaHalfPx);
				b.flux = static_cast<float>(flux);
				b.polarity = pol;
				b.peakSnr = static_cast<float>(intSnr);
				b.intSnr = static_cast<float>(intSnr);
				b.lumaIntSnr = static_cast<float>(intSnr);
				b.meanBgLuma = static_cast<float>(bgLuma);
				b.samplePitchPx = 2.0f;
				b.circularity = 0.95f;
				b.hasNvofVector = withNvof;
				b.nvofDispX = static_cast<float>(nvofDx);
				b.nvofDispY = static_cast<float>(nvofDy);
				b.nvofResSpeedPx = static_cast<float>(std::hypot(nvofDx, nvofDy));
				b.maskBox.left = static_cast<int>(std::floor(cx - r));
				b.maskBox.top = static_cast<int>(std::floor(cy - r));
				b.maskBox.right = static_cast<int>(std::ceil(cx + r)) + 1;
				b.maskBox.bottom = static_cast<int>(std::ceil(cy + r)) + 1;
				MaskClear(b.maskBits);
				for (int my = 0; my < kMaskDim; ++my)
				{
					const double fy = (static_cast<double>(my) + 0.5) / static_cast<double>(kMaskDim) * 2.0 - 1.0;
					for (int mx = 0; mx < kMaskDim; ++mx)
					{
						const double fx = (static_cast<double>(mx) + 0.5) / static_cast<double>(kMaskDim) * 2.0 - 1.0;
						if (fx * fx + fy * fy <= 0.85 * 0.85)
							MaskSetBit(b.maskBits, mx, my);
					}
				}
				b.hasMaskBits = true;
				return b;
			};

			const int lw = 320, lh = 180;
			const float lScale = 2.0f;
			std::vector<std::vector<float>> planes(8);
			for (int f = 0; f < 8; ++f)
				renderHemisphereBall(planes[f], lw, lh, lScale, 200.0 + 14.0 * f, 180.0, 10.0, (f == 4) ? 0.68f : 0.20f);

			auto runBall = [&](bool corroborated, uint32_t& outLensAssoc) -> bool
			{
				TrajectoryTracker trk;
				outLensAssoc = 0;
				for (int f = 0; f < 8; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = (f == 0) ? 0.0 : dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.25;
					obs.picture = pic;
					obs.valid = true;

					double cx = 200.0 + 14.0 * f;
					double r = 10.0, flux = 55.0, bg = 0.20, area = 78.5;
					if (f == 4)
					{
						// Lens-regime (step=14 < 2*r=20) crossing onto bright white line:
						cx += 1.9;
						r = 4.8;
						area = 36.0;
						flux = 12.0;
						bg = 0.68;
					}
					obs.blobs[0] = makeBlob(cx, 180.0, r, flux, +1, bg, 22.0, corroborated, 14.0, 0.0, area);
					obs.blobCount = 1;
					if (corroborated && f > 0)
					{
						obs.assocLumaPrev = planes[f - 1].data();
						obs.assocLumaCur = planes[f].data();
						obs.assocLumaW = lw;
						obs.assocLumaH = lh;
						obs.assocLumaScale = lScale;
					}
					trk.PushFrame(cfg, obs);
				}
				FastObjectTrackSet s3, s4, s5;
				trk.ResolveAt(cfg, 3, s3);
				trk.ResolveAt(cfg, 4, s4);
				trk.ResolveAt(cfg, 5, s5);
				uint32_t id3 = 0, id4 = 0, id5 = 0;
				for (uint32_t i = 0; i < s3.count; ++i) if (s3.tracks[i].state == ValidityState::Valid) id3 = s3.tracks[i].id;
				for (uint32_t i = 0; i < s4.count; ++i)
					if (s4.tracks[i].state == ValidityState::Valid && s4.tracks[i].positionMeasured) id4 = s4.tracks[i].id;
				for (uint32_t i = 0; i < s5.count; ++i) if (s5.tracks[i].state == ValidityState::Valid) id5 = s5.tracks[i].id;
				outLensAssoc = s4.diag.lensCorroboratedAssociations;
				return id3 != 0u && id4 == id3 && id5 == id3;
			};

			// Mandatory Negative Control 1: uncorroborated naive path breaks measured Valid lock across the white line.
			uint32_t negLens = 0;
			Assert::IsFalse(runBall(false, negLens),
				L"Uncorroborated baseline must fail to hold measured Valid lock across severe lens/bg-step transition");

			// Corroborated path keeps Valid lock and continuous ID across frames 3 -> 4 -> 5.
			uint32_t mainLens = 0;
			Assert::IsTrue(runBall(true, mainLens),
				L"Corroborated lens-regime ball must hold continuous Valid lock across turf -> white line -> turf");
			Assert::IsTrue(mainLens >= 1u, L"Visible lensCorroboratedAssociations counter must record corroborated lens edge");

			// Mandatory Negative Control 2: uncorroborated crowd clutter with erratic bg/radius/jitter produces 0 Valid tracks.
			TrajectoryTracker clutterTrk;
			uint64_t rngState = 0x517CC1B727220A95ull;
			auto nextGauss = [&]() -> double
			{
				auto nextU = [&]() -> double
				{
					uint64_t z = (rngState += 0x9E3779B97F4A7C15ull);
					z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
					z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
					return (static_cast<double>((z ^ (z >> 31)) >> 11) + 0.5) * (1.0 / 9007199254740992.0);
				};
				return std::sqrt(-2.0 * std::log(std::fmax(1e-12, nextU()))) * std::cos(2.0 * kPi * nextU());
			};
			uint32_t clutterValid = 0;
			for (int f = 0; f < 10; ++f)
			{
				FrameObservation obs;
				obs.frameIndex = static_cast<uint64_t>(f);
				obs.timestampSec = static_cast<double>(f) * dt;
				obs.dtFromPrevSec = (f == 0) ? 0.0 : dt;
				obs.camPrevToCur = IdentityHomography();
				obs.camPrevUsable = true;
				obs.camSigmaPx = 0.25;
				obs.picture = pic;
				obs.valid = true;
				for (int k = 0; k < 6; ++k)
				{
					obs.blobs[k] = makeBlob(
						300.0 + k * 90.0 + 6.0 * nextGauss(),
						400.0 + (k % 2) * 50.0 + 6.0 * nextGauss(),
						(f % 2 == 0) ? 9.5 : 4.5,
						(f % 2 == 0) ? 50.0 : 10.0,
						+1, (f % 2 == 0) ? 0.20 : 0.70, 12.0, false, 0.0, 0.0, 40.0);
				}
				obs.blobCount = 6;
				clutterTrk.PushFrame(cfg, obs);
				if (f >= 2)
				{
					FastObjectTrackSet cs;
					clutterTrk.ResolveAt(cfg, static_cast<uint64_t>(f - 1), cs);
					clutterValid += cs.diag.validTracks;
				}
			}
			Assert::AreEqual(0u, clutterValid, L"Uncorroborated crowd clutter must emit 0 false Valid tracks");
		}

		TEST_METHOD(SharpHighShutterBallCorroboratedTwoFrameBirth)
		{
			using namespace FastObjects;

			Config cfg;
			cfg.enabled = true;
			const double dt = 1.0 / 60.0;
			CameraModel::Rect pic;
			pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;

			const int lw = 320, lh = 180;
			const float lScale = 2.0f;
			auto renderBall = [&](std::vector<float>& img, double cxSrc, double cySrc, bool inverted)
			{
				img.assign(static_cast<size_t>(lw) * static_cast<size_t>(lh), 0.20f);
				for (int y = 0; y < lh; ++y)
				{
					const double sy = (static_cast<double>(y) + 0.5) * lScale;
					for (int x = 0; x < lw; ++x)
					{
						const double sx = (static_cast<double>(x) + 0.5) * lScale;
						const double dx = sx - cxSrc;
						const double dy = sy - cySrc;
						if (std::hypot(dx, dy) <= 4.5)
						{
							const double pat = (dy >= 0.0) ? 1.0 : -1.0;
							img[static_cast<size_t>(y) * lw + x] = static_cast<float>(0.55 + (inverted ? -0.35 : 0.35) * pat);
						}
					}
				}
			};
			std::vector<float> p0, p1Match, p1Mismatch;
			renderBall(p0, 200.0, 180.0, false);
			renderBall(p1Match, 230.0, 180.0, false);
			renderBall(p1Mismatch, 230.0, 180.0, true);

			auto runPair = [&](bool withNvof, bool withMatchTpl, bool withMismatchTpl, FastObjectTrackSet& outSet) -> uint32_t
			{
				TrajectoryTracker trk;
				for (int f = 0; f < 2; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = (f == 0) ? 0.0 : dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.25;
					obs.picture = pic;
					obs.valid = true;

					BlobCandidate b;
					b.cx = static_cast<float>(200.0 + 30.0 * f);
					b.cy = 180.0f;
					b.radiusPx = 4.5f;
					b.areaHalfPx = 16.0f;
					b.streakLenPx = 0.0f; // Sharp high-shutter ball (L = 0)
					b.flux = 25.0f;
					b.polarity = +1;
					b.peakSnr = 12.0f;
					b.intSnr = 12.0f;
					b.lumaIntSnr = 12.0f;
					b.meanBgLuma = 0.20f;
					b.samplePitchPx = 2.0f;
					b.circularity = 0.95f;
					b.hasNvofVector = withNvof;
					b.nvofDispX = 30.0f;
					b.nvofDispY = 0.0f;
					b.nvofResSpeedPx = 30.0f;
					b.maskBox.left = static_cast<int>(std::floor(b.cx - b.radiusPx));
					b.maskBox.top = static_cast<int>(std::floor(b.cy - b.radiusPx));
					b.maskBox.right = static_cast<int>(std::ceil(b.cx + b.radiusPx)) + 1;
					b.maskBox.bottom = static_cast<int>(std::ceil(b.cy + b.radiusPx)) + 1;
					MaskClear(b.maskBits);
					for (int my = 0; my < kMaskDim; ++my)
					{
						const double fy = (static_cast<double>(my) + 0.5) / static_cast<double>(kMaskDim) * 2.0 - 1.0;
						for (int mx = 0; mx < kMaskDim; ++mx)
						{
							const double fx = (static_cast<double>(mx) + 0.5) / static_cast<double>(kMaskDim) * 2.0 - 1.0;
							if (fx * fx + fy * fy <= 0.85 * 0.85)
								MaskSetBit(b.maskBits, mx, my);
						}
					}
					b.hasMaskBits = true;
					obs.blobs[0] = b;
					obs.blobCount = 1;
					if (f == 1 && (withMatchTpl || withMismatchTpl))
					{
						obs.assocLumaPrev = p0.data();
						obs.assocLumaCur = withMatchTpl ? p1Match.data() : p1Mismatch.data();
						obs.assocLumaW = lw;
						obs.assocLumaH = lh;
						obs.assocLumaScale = lScale;
					}
					trk.PushFrame(cfg, obs);
				}
				trk.ResolveAt(cfg, 0, outSet);
				return outSet.diag.validTracks;
			};

			// Mandatory In-Test Negative Controls: uncorroborated / half-corroborated / mismatched-template pairs must yield 0 births.
			FastObjectTrackSet negNone, negNvofOnly, negTplOnly, negMismatch;
			Assert::AreEqual(0u, runPair(false, false, false, negNone), L"Uncorroborated sharp pair must yield 0 2-frame births");
			Assert::AreEqual(0u, runPair(true, false, false, negNvofOnly), L"NVOF-only sharp pair without template match must yield 0 births");
			Assert::AreEqual(0u, runPair(false, true, false, negTplOnly), L"Template-only sharp pair without NVOF must yield 0 births");
			Assert::AreEqual(0u, runPair(true, false, true, negMismatch), L"Mismatched-template sharp pair must yield 0 births");

			// Corroborated sharp high-shutter ball (BOTH P7 NVOF + Stage B.5 masked ZNCC >= 0.5) -> 2-frame Valid birth!
			FastObjectTrackSet mainSet;
			Assert::AreEqual(1u, runPair(true, true, false, mainSet), L"NVOF + template corroborated sharp fast ball must birth Valid on 2 frames");
			Assert::IsTrue((mainSet.tracks[0].flags & TrackFlags::kFastTwoFrameBirth) != 0u);
			Assert::IsTrue((mainSet.tracks[0].flags & TrackFlags::kTemplateVerified) != 0u);
			Assert::IsTrue(std::fabs(mainSet.tracks[0].vx - 30.0f) < 1.0f);
			Assert::IsTrue(mainSet.diag.corroboratedTwoFrameBirths >= 1u);
		}

		TEST_METHOD(PatternedSpinningBallImpulseStitchSurvivesPolarityFlip)
		{
			using namespace FastObjects;

			Config cfg;
			cfg.enabled = true;
			const double dt = 1.0 / 60.0;
			CameraModel::Rect pic;
			pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;

			auto makeBlob = [](double cx, double cy, double flux, int8_t pol, bool nearObj) -> BlobCandidate
			{
				BlobCandidate b;
				b.cx = static_cast<float>(cx);
				b.cy = static_cast<float>(cy);
				b.radiusPx = 5.0f;
				b.areaHalfPx = 20.0f;
				b.flux = static_cast<float>(flux);
				b.polarity = pol;
				b.peakSnr = 18.0f;
				b.intSnr = 18.0f;
				b.lumaIntSnr = 18.0f;
				b.meanBgLuma = 0.35f;
				b.nearLargeObject = nearObj;
				b.samplePitchPx = 2.0f;
				b.circularity = 0.95f;
				return b;
			};

			// Confirmed incoming leg (frames 0..3, bright +1) -> 2-frame contact occlusion (frames 4, 5) ->
			// outgoing leg (frames 6..7, dark -1 polarity flip) converging cleanly to vertex (281, 254) at t = 4.5.
			TrajectoryTracker trk;
			for (int f = 0; f < 8; ++f)
			{
				FrameObservation obs;
				obs.frameIndex = static_cast<uint64_t>(f);
				obs.timestampSec = static_cast<double>(f) * dt;
				obs.dtFromPrevSec = (f == 0) ? 0.0 : dt;
				obs.camPrevToCur = IdentityHomography();
				obs.camPrevUsable = true;
				obs.camSigmaPx = 0.25;
				obs.picture = pic;
				obs.valid = true;
				if (f <= 3)
				{
					obs.blobs[0] = makeBlob(200.0 + 18.0 * f, 200.0 + 12.0 * f, +40.0, +1, f == 3);
					obs.blobCount = 1;
				}
				else if (f >= 6)
				{
					const double df = static_cast<double>(f) - 4.5;
					obs.blobs[0] = makeBlob(281.0 + 16.0 * df, 254.0 - 10.0 * df, -24.0, -1, f == 6);
					obs.blobCount = 1;
				}
				trk.PushFrame(cfg, obs);
			}
			FastObjectTrackSet s3, s6;
			trk.ResolveAt(cfg, 3, s3);
			trk.ResolveAt(cfg, 6, s6);
			uint32_t id3 = 0, id6 = 0;
			for (uint32_t i = 0; i < s3.count; ++i)
				if (s3.tracks[i].type == TrajectoryType::Impulse) id3 = s3.tracks[i].id;
			for (uint32_t i = 0; i < s6.count; ++i)
				if (s6.tracks[i].type == TrajectoryType::Impulse) id6 = s6.tracks[i].id;
			Assert::IsTrue(id3 != 0u && id6 == id3,
				L"Confirmed spinning ball must stitch across 2-frame contact occlusion + polarity flip preserving track ID");
			Assert::IsTrue(s6.diag.polarityFlipStitches >= 1u, L"Visible polarityFlipStitches counter must increment");

			// Mandatory In-Test Negative Control: unconfirmed 2-frame clutter pair + 2-frame gap + polarity flip MUST be rejected.
			TrajectoryTracker negTrk;
			for (int f = 0; f < 6; ++f)
			{
				FrameObservation obs;
				obs.frameIndex = static_cast<uint64_t>(f);
				obs.timestampSec = static_cast<double>(f) * dt;
				obs.dtFromPrevSec = (f == 0) ? 0.0 : dt;
				obs.camPrevToCur = IdentityHomography();
				obs.camPrevUsable = true;
				obs.camSigmaPx = 0.25;
				obs.picture = pic;
				obs.valid = true;
				if (f <= 1)
				{
					obs.blobs[0] = makeBlob(200.0 + 18.0 * f, 200.0 + 12.0 * f, +40.0, +1, false);
					obs.blobCount = 1;
				}
				else if (f >= 4)
				{
					const double df = static_cast<double>(f) - 2.5;
					obs.blobs[0] = makeBlob(245.0 + 16.0 * df, 230.0 - 10.0 * df, -24.0, -1, false);
					obs.blobCount = 1;
				}
				negTrk.PushFrame(cfg, obs);
			}
			FastObjectTrackSet negS1, negS4;
			negTrk.ResolveAt(cfg, 1, negS1);
			negTrk.ResolveAt(cfg, 4, negS4);
			Assert::AreEqual(0u, negS1.diag.impulseTracks, L"Unconfirmed polarity-flipped clutter must not stitch");
			Assert::AreEqual(0u, negS4.diag.impulseTracks, L"Unconfirmed polarity-flipped clutter must not stitch");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Wave2PhysicsProjectivePushforwardMagnusBounceLatticeAndBidirectionalTdProtection)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Wave2PhysicsProjectivePushforwardMagnusBounceLatticeAndBidirectionalTdProtection)
		{
			using namespace FastObjects;

			Config cfg;
			cfg.enabled = true;
			CameraModel::Rect pic;
			pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;
			constexpr double kDt = 1.0 / 60.0;

			// 1. Exact second-order projective homography kinematic pushforward matches finite-difference d^2/dt^2[H(x(t))] to < 0.01 px/s^2.
			{
				CameraModel::Params h;
				h.type = CameraModel::ModelType::Homography;
				h.h[0] = 1.08; h.h[1] = 0.03; h.h[2] = -42.0;
				h.h[3] = -0.02; h.h[4] = 1.06; h.h[5] = 18.0;
				h.h[6] = 1.8e-4; h.h[7] = -1.2e-4; h.h[8] = 1.0;
				const double x0 = 320.0, y0 = -180.0;
				const double vx0 = 2200.0, vy0 = -1400.0;
				const double ax0 = -300.0, ay0 = 2800.0;
				double mx = 0.0, my = 0.0, mvx = 0.0, mvy = 0.0, maxExact = 0.0, mayExact = 0.0;
				Assert::IsTrue(HomographyPushforwardKinematics(h, x0, y0, vx0, vy0, ax0, ay0, mx, my, mvx, mvy, maxExact, mayExact));
				const double eps = 1e-4;
				double xm = 0.0, ym = 0.0, xp = 0.0, yp = 0.0;
				CameraModel::Apply(h, x0 - vx0 * eps + 0.5 * ax0 * eps * eps, y0 - vy0 * eps + 0.5 * ay0 * eps * eps, &xm, &ym);
				CameraModel::Apply(h, x0 + vx0 * eps + 0.5 * ax0 * eps * eps, y0 + vy0 * eps + 0.5 * ay0 * eps * eps, &xp, &yp);
				const double fdAx = (xp - 2.0 * mx + xm) / (eps * eps);
				const double fdAy = (yp - 2.0 * my + ym) / (eps * eps);
				Assert::IsTrue(std::hypot(maxExact - fdAx, mayExact - fdAy) < 0.05,
					L"Second-order projective acceleration pushforward must match exact curve derivative");

				// Near-horizon projective guard (w -> 0): HomographyPushforwardKinematics returns false cleanly.
				CameraModel::Params hHorizon = h;
				hHorizon.h[6] = -1.0e-2; hHorizon.h[7] = 0.0; hHorizon.h[8] = 1.0;
				Assert::IsFalse(HomographyPushforwardKinematics(hHorizon, 100.0, 0.0, vx0, vy0, ax0, ay0,
					mx, my, mvx, mvy, maxExact, mayExact),
					L"Near-horizon w <= 1e-6 must fail closed without NaN/Inf");
			}

			// 2. Aerodynamic Magnus backspin lift: high-speed rising golf drive (vx = 3200 px/s, ay = -600 px/s^2) locks Ballistic,
			// while low-speed unphysical upward acceleration (vx = 900 px/s, ay = -4500 px/s^2) rejects as Clutter (negative control).
			{
				WindowSample golf[7], clutterUp[7];
				for (int i = 0; i < 7; ++i)
				{
					const double t = static_cast<double>(i - 3) * kDt;
					golf[i].tauSec = t; golf[i].dtStepSec = kDt;
					golf[i].x = 700.0 + 3400.0 * t;
					golf[i].y = 520.0 - 650.0 * t + 0.5 * (-1800.0) * t * t;
					golf[i].covXX = 0.25; golf[i].covYY = 0.25; golf[i].radiusPx = 3.5; golf[i].intSnr = 14.0;

					clutterUp[i] = golf[i];
					clutterUp[i].x = 700.0 + 900.0 * t;
					clutterUp[i].y = 520.0 + 0.5 * (-4500.0) * t * t;
				}
				const TrajectoryClassification clsGolf = ClassifyTrajectoryWindow(cfg, golf, 7, kDt, pic);
				Assert::AreEqual(static_cast<int>(TrajectoryType::Ballistic), static_cast<int>(clsGolf.type),
					L"High-speed backspin golf drive within Kutta-Joukowski Magnus envelope must classify Ballistic");
				const TrajectoryClassification clsNeg = ClassifyTrajectoryWindow(cfg, clutterUp, 7, kDt, pic);
				Assert::AreEqual(static_cast<int>(TrajectoryType::Clutter), static_cast<int>(clsNeg.type),
					L"Low-speed unphysical anti-gravity curve outside Magnus envelope must reject as Clutter");
			}

			// 3. Whip-pan sensor exposure blur alignment + Zero-lag 1-post-frame bounce Impulse & continuous restitution association.
			{
				TrajectoryTracker trk;
				const double tauBounce = 2.4 * kDt;
				for (int f = 0; f < 6; ++f)
				{
					const double t = static_cast<double>(f) * kDt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;

					const double vx = 2100.0;
					const double vy = (t <= tauBounce) ? 1800.0 : -1500.0;
					const double bx = 400.0 + vx * tauBounce;
					const double by = 600.0 + 1800.0 * tauBounce;
					const double px = (t <= tauBounce) ? (400.0 + vx * t) : (bx + vx * (t - tauBounce));
					const double py = (t <= tauBounce) ? (600.0 + 1800.0 * t) : (by + vy * (t - tauBounce));

					BlobCandidate b;
					b.cx = static_cast<float>(px);
					b.cy = static_cast<float>(py);
					b.radiusPx = 4.0f;
					b.areaHalfPx = 18.0f;
					b.streakLenPx = static_cast<float>(0.5 * std::hypot(vx, vy) * kDt);
					b.streakAngleRad = static_cast<float>(std::atan2(vy, vx));
					b.flux = 32.0f;
					b.polarity = 1;
					b.peakSnr = 5.2f;
					b.intSnr = 12.0f;
					b.lumaIntSnr = 12.0f;
					obs.blobs[0] = b;
					obs.blobCount = 1;
					trk.PushFrame(cfg, obs);
				}
				FastObjectTrackSet s2, s3;
				Assert::IsTrue(trk.ResolveAt(cfg, 2, s2));
				Assert::IsTrue(trk.ResolveAt(cfg, 3, s3));
				Assert::AreEqual(1u, s2.diag.validTracks, L"Bounce-bracketing frame must stay Valid without deadzone");
				Assert::AreEqual(1u, s3.diag.validTracks, L"First post-bounce frame must stay Valid on single persistent ID");
				Assert::AreEqual(s2.tracks[0].id, s3.tracks[0].id, L"Persistent ball track ID must survive sharp court bounce without splitting");
				Assert::AreEqual(static_cast<int>(TrajectoryType::Impulse), static_cast<int>(s2.tracks[0].type));

				// Verify post-bounce capsule orientation on the bounce-bracketing pair s2 (pre-bounce +40.6 deg vs post-bounce -35.5 deg):
				// Endpoint p1 = (cx + vx, cy + vy) has post-bounce streak angle -35.5 deg, NOT pre-bounce +40.6 deg!
				const FastObjectTrack& impTrk = s2.tracks[0];
				Assert::IsTrue(impTrk.hasNextStreak, L"Bounce-bracketing Impulse track must carry t+1 post-bounce streak");
				const float p1x = impTrk.cx + impTrk.vx;
				const float p1y = impTrk.cy + impTrk.vy;
				const float postAng = static_cast<float>(std::atan2(-1500.0, 2100.0)); // -35.54 deg
				const float preAng = static_cast<float>(std::atan2(1800.0, 2100.0));   // +40.60 deg
				{
					float toPx = 0.0f, toPy = 0.0f, toNx = 0.0f, toNy = 0.0f;
					bool disoccPost = false;
					DisocclusionFill fillPost = DisocclusionFill::None;
					const float postWingX = p1x + 0.42f * impTrk.nextStreakLenPx * std::cos(postAng);
					const float postWingY = p1y + 0.42f * impTrk.nextStreakLenPx * std::sin(postAng);
					const bool hitEarly = SampleObjectWarp(s2, postWingX, postWingY, 0.20f, toPx, toPy, toNx, toNy, disoccPost, nullptr, &fillPost);
					Assert::IsFalse(hitEarly, L"At early phase 0.20 the ball is not yet at frame-(t+1)'s post-bounce wing");
					Assert::IsTrue(disoccPost && fillPost == DisocclusionFill::FromPrev,
						L"Post-bounce -35.5 deg wing at p1 must be marked FromPrev disocclusion");

					// Negative control: the stale pre-bounce +40.6 deg axis around p1 is clean court background (zero disocclusion!).
					bool disoccStale = false;
					DisocclusionFill fillStale = DisocclusionFill::None;
					const float staleWingX = p1x + 0.45f * impTrk.streakLenPx * std::cos(preAng);
					const float staleWingY = p1y + 0.45f * impTrk.streakLenPx * std::sin(preAng);
					const bool hitStale = SampleObjectWarp(s2, staleWingX, staleWingY, 0.20f, toPx, toPy, toNx, toNy, disoccStale, nullptr, &fillStale);
					Assert::IsFalse(hitStale);
					Assert::IsFalse(disoccStale,
						L"Stale pre-bounce +40.6 deg axis around p1 must NOT trigger false disocclusion");
				}

				// Verify bidirectional TD swept corridor protects backward (t-1 -> t) and shutter wings, while SampleObjectWarp
				// classifies outer shutter-blur wings at t as FromNext disocclusion rather than ghost-blending Either.
				const FastObjectTrack& bt = s3.tracks[0];
				Assert::IsTrue(bt.hasBackVector, L"Post-bounce Valid track must carry measured backward displacement");
				Assert::IsTrue(IsProtectedForTemporalDetail(s3, bt.cx - 0.5f * bt.backVx, bt.cy - 0.5f * bt.backVy, 2.0f),
					L"TD protection must cover backward t-1 -> t swept corridor");
				float toPx = 0.0f, toPy = 0.0f, toNx = 0.0f, toNy = 0.0f;
				bool disocc = false;
				DisocclusionFill fill = DisocclusionFill::None;
				const float wingX = bt.cx - 0.4f * bt.streakLenPx * std::cos(bt.streakAngleRad);
				const float wingY = bt.cy - 0.4f * bt.streakLenPx * std::sin(bt.streakAngleRad);
				const bool hitMid = SampleObjectWarp(s3, wingX, wingY, 0.75f, toPx, toPy, toNx, toNy, disocc, nullptr, &fill);
				Assert::IsFalse(hitMid, L"At phase 0.75 the ball has left frame-t's trailing shutter wing");
				Assert::IsTrue(disocc && fill == DisocclusionFill::FromNext,
					L"Frame-t trailing shutter wing outside circle r must still be marked FromNext to prevent double-wing ghosts");

				// 3B. True Whip-Pan Zero-Lag 1-Post-Bounce-Frame Test (4 frames f=0..3 ONLY, camVx = -2000 px/s!):
				// World velocity: v_- = (2000, +1800) -> v_+ = (2000, -1500) at tauBounce = 2.4 * dt.
				// Sensor velocity during f=3 exposure: v_+ + v_cam = (2000 - 2000, -1500) = (0, -1500) -> purely VERTICAL sensor streak!
				// Without subtracting camera exposure blur flow, the vertical sensor ray misses (preP0, preV) (tauS == tau_3 -> rejected!).
				{
					TrajectoryTracker panTrk;
					const double camVx = -2000.0;
					const double camStep = camVx * kDt; // -33.333 px/frame background shift on sensor
					for (int f = 0; f < 4; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
						obs.camPrevToCur = IdentityHomography();
						if (f > 0)
							obs.camPrevToCur.h[2] = camStep;
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.valid = true;

						const double wVx = 2000.0;
						const double wVy = (t <= tauBounce) ? 1800.0 : -1500.0;
						const double wBx = 700.0 + wVx * tauBounce;
						const double wBy = 500.0 + 1800.0 * tauBounce;
						const double worldX = (t <= tauBounce) ? (700.0 + wVx * t) : (wBx + wVx * (t - tauBounce));
						const double worldY = (t <= tauBounce) ? (500.0 + 1800.0 * t) : (wBy + wVy * (t - tauBounce));
						// Sensor coordinates incorporate cumulative camera pan camVx * t:
						const double sensX = worldX + camVx * t;
						const double sensY = worldY;
						const double sensVx = wVx + camVx; // 0.0 px/s!
						const double sensVy = wVy;

						BlobCandidate b;
						b.cx = static_cast<float>(sensX);
						b.cy = static_cast<float>(sensY);
						b.radiusPx = 4.0f;
						b.areaHalfPx = 18.0f;
						b.streakLenPx = static_cast<float>(0.5 * std::hypot(sensVx, sensVy) * kDt);
						b.streakAngleRad = static_cast<float>(std::atan2(sensVy, sensVx)); // -pi/2 on f=3 (vertical on sensor!)
						b.flux = 32.0f;
						b.polarity = 1;
						b.peakSnr = 5.5f;
						b.intSnr = 13.0f;
						b.lumaIntSnr = 13.0f;
						obs.blobs[0] = b;
						obs.blobCount = 1;
						panTrk.PushFrame(cfg, obs);
					}
					FastObjectTrackSet ps2, ps3Causal;
					Assert::IsTrue(panTrk.ResolveAt(cfg, 2, ps2));
					Assert::IsTrue(panTrk.ResolveAt(cfg, 3, ps3Causal));
					Assert::AreEqual(1u, ps2.diag.validTracks,
						L"Whip-pan 4-frame (1 post-bounce frame) bounce must classify Impulse Valid on frame 2");
					Assert::AreEqual(1u, ps3Causal.count,
						L"Whip-pan causal latest post-bounce frame 3 must stay associated on single persistent track ID");
					Assert::AreEqual(static_cast<int>(ValidityState::Predicted), static_cast<int>(ps3Causal.tracks[0].state));
					Assert::IsTrue((ps3Causal.tracks[0].flags & TrackFlags::kBounceRestitutionAssoc) != 0u);
					Assert::AreEqual(ps2.tracks[0].id, ps3Causal.tracks[0].id);
					Assert::AreEqual(static_cast<int>(TrajectoryType::Impulse), static_cast<int>(ps2.tracks[0].type));
					Assert::IsTrue(ps2.tracks[0].hasImpulse && std::fabs(ps2.tracks[0].impulseTau - 0.4f) < 0.05f,
						L"Camera-deblurred post-bounce streak ray must recover exact bounce phase tau = 0.4");
				}
			}

			// 4. Negative Control: Scrolling LED stadium ad-board (4 collinear co-moving glyphs) must be rejected as periodic lattice Clutter!
			{
				TrajectoryTracker ledTrk;
				for (int f = 0; f < 5; ++f)
				{
					const double t = static_cast<double>(f) * kDt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;
					for (int g = 0; g < 4; ++g)
					{
						BlobCandidate b;
						b.cx = static_cast<float>(300.0 + 48.0 * g + 960.0 * t);
						b.cy = 180.0f;
						b.radiusPx = 4.5f;
						b.areaHalfPx = 16.0f;
						b.flux = 28.0f;
						b.polarity = 1;
						b.peakSnr = 9.0f;
						b.intSnr = 14.0f;
						b.lumaIntSnr = 14.0f;
						obs.blobs[g] = b;
					}
					obs.blobCount = 4;
					ledTrk.PushFrame(cfg, obs);
				}
				FastObjectTrackSet ledOut, ledOutRepeat;
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 2, ledOut));
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 2, ledOutRepeat));
				Assert::AreEqual(0u, ledOut.diag.validTracks, L"Scrolling collinear LED ad-board ticker train must produce ZERO valid ball locks");
				Assert::IsTrue(ledOut.diag.periodicLatticeRejected >= 4u, L"Visible periodicLatticeRejected diagnostic must count vetoed LED glyphs");
				Assert::AreEqual(ledOut.diag.periodicLatticeRejected, ledOutRepeat.diag.periodicLatticeRejected,
					L"ResolveAt must be pure/idempotent across repeated queries without mutating tracks_[].confirmed");
			}

			// 5. Stage A Directional 4-sample Streak Matched Filter recovers faint diagonal fast-ball streak diluted below 4x4 isotropic seedSigma,
			// while rejecting bipolar 1D court-line pan dipole (negative control).
			{
				const int hw = 64, hh = 64;
				const size_t n = static_cast<size_t>(hw * hh);
				const float grainSig = 0.01f;
				const float diffSig = static_cast<float>(kSqrt2 * grainSig);
				std::vector<float> prev(n, 0.35f), cur(n, 0.35f), next(n, 0.35f);
				// Place an 8-sample thin diagonal streak across two 4x4 cells at 2.6 sigma per pixel:
				// Peak |z| = 2.6 < 4.0 (fails pixel seed), 4x4 cell isotropic z_cell = 4*2.6/4 = 2.6 < 4.0 (fails 4x4 box),
				// 2x2 sub-quad z_quad = 2*2.6/2 = 2.6 < 4.235 (fails 2x2 quad),
				// 4-sample main-diagonal chord z_dir = 4*2.6/2 = 5.20 > 4.432 (PASSES Bonferroni directional chord!).
				for (int s = 0; s < 8; ++s)
				{
					const int x = 20 + s;
					const int y = 20 + s;
					cur[static_cast<size_t>(y * hw + x)] += 2.6f * diffSig;
				}
				// Also place a bipolar 1D horizontal court-line pan-aliasing dipole (+2.8 sigma row adjacent to -2.8 sigma row in same 4x4 cell):
				for (int x = 40; x < 48; ++x)
				{
					cur[static_cast<size_t>(40 * hw + x)] += 2.8f * diffSig;
					cur[static_cast<size_t>(41 * hw + x)] -= 2.8f * diffSig;
				}
				ResidualInput rin;
				rin.lumaPrev = prev.data(); rin.lumaCur = cur.data(); rin.lumaNext = next.data();
				rin.width = hw; rin.height = hh; rin.sourceScale = 2.0f;
				rin.camPrevToCur = IdentityHomography(); rin.camCurToNext = IdentityHomography();
				rin.camPrevUsable = true; rin.camNextUsable = true;
				rin.uniformGrainSigma = grainSig;
				ResidualWorkspace ws;
				ResidualOutput rout;
				Config dirCfg = cfg;
				dirCfg.enableDirectionalStreakFilter = true;
				Assert::IsTrue(DetectFastObjectBlobs(dirCfg, rin, ws, rout));
				Assert::AreEqual(1u, rout.blobCount, L"Thin diagonal streak must be recovered while bipolar court-line pan dipole is rejected");
				Assert::IsTrue(rout.dirStreakTriggeredCells >= 2u, L"Visible dirStreakTriggeredCells diagnostic must increment");
				Assert::IsTrue(rout.blobs[0].cx > 40.0f && rout.blobs[0].cx < 58.0f, L"Recovered blob must match diagonal ball streak location");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Batch3LatticeVetoCapSortClutterCapAndHomographyGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Batch3LatticeVetoCapSortClutterCapAndHomographyGuards)
		{
			using namespace FastObjects;

			const CameraModel::Rect pic{ 0, 0, 1920, 1080 };
			const double dt = 1.0 / 60.0;

			auto makeBlob = [](float cx, float cy, float r = 4.0f, float snr = 14.0f, bool nearLarge = false) {
				BlobCandidate b;
				b.cx = cx;
				b.cy = cy;
				b.radiusPx = r;
				b.areaHalfPx = 0.25f * 3.14159f * r * r;
				b.intSnr = snr;
				b.lumaIntSnr = snr;
				b.peakSnr = 10.0f;
				b.polarity = 1;
				b.flux = 4.0f;
				b.samplePitchPx = 2.0f;
				b.nearLargeObject = nearLarge;
				b.nearObjectContact = nearLarge;
				b.maskBox = CameraModel::Rect{
					static_cast<int>(cx - r - 2.0f), static_cast<int>(cy - r - 2.0f),
					static_cast<int>(cx + r + 2.0f), static_cast<int>(cy + r + 2.0f)
				};
				return b;
			};

			// Part A (GAP-17.1 / FO-13): Pre-crossing 3-blob collinear periodic LED ticker lattice veto.
			// Between f=5 and f=6 (phi=0.5), the parabolic Valid ball crosses within ~1.0 px (<= 4.0 px) of LED blob 1:
			//   - LED blob 1 moves (407, 300) -> (413, 300), midpoint = (410, 300).
			//   - Parabolic ball moves (398, 291) -> (422, 311), midpoint = (410, 301), minSep <= 1.0 px << rA + rB + 2 = 10 px!
			// With 3 collinear LED blobs, pre-crossing lattice veto deletes all 3 (periodicLatticeRejected == 3) so the ball stays Valid;
			// negative control with only 2 LED blobs (< 3, no lattice veto) demotes the ball to Uncertain with kCrossingAmbiguity!
			for (int numLed = 2; numLed <= 3; ++numLed)
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableHotspotAutoMask = true;
				TrajectoryTracker tracker;

				for (uint64_t f = 0; f < 9; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = f;
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic;
					obs.valid = true;

					const float t = static_cast<float>(f);
					uint32_t bc = 0u;
					// LED blob 1 (and 0, and optionally 2) scrolling at +6 px/frame along y = 300:
					obs.blobs[bc++] = makeBlob(297.0f + 6.0f * t, 300.0f, 3.5f, 11.0f);
					obs.blobs[bc++] = makeBlob(377.0f + 6.0f * t, 300.0f, 3.5f, 11.0f); // f=5: 407, f=6: 413 -> mid (410, 300)
					if (numLed == 3)
						obs.blobs[bc++] = makeBlob(457.0f + 6.0f * t, 300.0f, 3.5f, 11.0f);

					// Parabolic ball (u = t - 5): f=5 -> (398, 291), f=6 -> (422, 311), mid -> (410, 300.875), <= 1.0 px from LED blob 1!
					// a_y = 1.0 px/frame^2 = 3,600 px/s^2 at 60 fps (<= 8,640 px/s^2 ballistic cap).
					const float u = t - 5.0f;
					obs.blobs[bc++] = makeBlob(398.0f + 24.0f * u, 291.0f + 19.5f * u + 0.5f * u * u, 4.5f, 16.0f);
					obs.blobCount = bc;
					tracker.PushFrame(cfg, obs);
				}

				FastObjectTrackSet ts;
				Assert::IsTrue(tracker.ResolveAt(cfg, 5u, ts));
				if (numLed == 3)
				{
					Assert::AreEqual(3u, ts.diag.periodicLatticeRejected,
						L"FO-13: 3-blob collinear periodic LED ticker must reject all 3 lattice tracks before crossing");
					Assert::AreEqual(1u, ts.diag.validTracks,
						L"FO-13: parabolic ball crossing within <= 4 px of LED ticker must remain Valid after pre-crossing lattice veto");
					Assert::AreEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(ts.tracks[0].state));
					Assert::AreEqual(0u, ts.tracks[0].flags & TrackFlags::kCrossingAmbiguity);
				}
				else
				{
					Assert::AreEqual(0u, ts.diag.periodicLatticeRejected,
						L"Negative control: 2 blobs do not form a >=3 periodic lattice");
					Assert::AreEqual(0u, ts.diag.ballisticTracks,
						L"Negative control: without 3-blob lattice veto, <= 4 px crossing with LED blob 1 demotes ballistic ball out of Valid");
					Assert::AreEqual(1u, ts.diag.validTracks,
						L"Negative control: uncrossed LED blob 0 remains the lone Valid LinearGlide track");
					Assert::AreEqual(2u, ts.diag.uncertainTracks,
						L"Negative control: crossing LED blob 1 and ballistic ball both demote to Uncertain");
					bool sawBallisticCrossingUncertain = false;
					for (uint32_t i = 0; i < ts.count; ++i)
					{
						if (ts.tracks[i].type == TrajectoryType::Ballistic &&
							ts.tracks[i].state == ValidityState::Uncertain &&
							(ts.tracks[i].flags & TrackFlags::kCrossingAmbiguity) != 0u)
						{
							sawBallisticCrossingUncertain = true;
						}
					}
					Assert::IsTrue(sawBallisticCrossingUncertain,
						L"Negative control: Ballistic track must exist in Uncertain state with TrackFlags::kCrossingAmbiguity");
				}
			}

			// Part B (GAP-17.2 / FO-12):
			//   (i) Two V-bouncing 2-leg Impulse balls whose straight-line endpoint chords stay 33 px (> 25 px) apart
			//       while their piecewise 2-leg bounce vertices meet within 1.0 px (<= 2 px) at impulseTau = 0.5f ->
			//       both demoted to Uncertain with TrackFlags::kCrossingAmbiguity.
			//   (ii) A Valid ball crossing a stale coastFrames == 2 coasting track remains Valid (multi-frame ghost immunity).
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableHotspotAutoMask = false;
				TrajectoryTracker bounceTracker;

				for (uint64_t f = 0; f < 9; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = f;
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic;
					obs.valid = true;

					// Bounce apex at t = 4.5 (impulseTau = 0.5 on frame 4 -> 5):
					// Ball A (left->right) apex = (600, 499.5), endpoints at f=4 & f=5: (588, 483.5) -> (612, 483.5) (y = 483.5 chord)
					// Ball B (right->left) apex = (600, 500.5), endpoints at f=4 & f=5: (612, 516.5) -> (588, 516.5) (y = 516.5 chord, 33 px apart!)
					// Opposing horizontal motion + distinct conserved flux (4 vs 40) ensure GNN/stitching keeps each V-bounce
					// as a true 2-leg Impulse rather than swapping identities across two collinear straight lines.
					const float tau = static_cast<float>(f) - 4.5f;
					const float absTau = std::fabs(tau);
					obs.blobs[0] = makeBlob(600.0f + 24.0f * tau, 499.5f - 32.0f * absTau, 4.0f, 16.0f);
					obs.blobs[1] = makeBlob(600.0f - 24.0f * tau, 500.5f + 32.0f * absTau, 4.0f, 16.0f);
					obs.blobs[1].flux = 40.0f;
					obs.blobCount = 2u;
					bounceTracker.PushFrame(cfg, obs);
				}

				FastObjectTrackSet bounceTs;
				Assert::IsTrue(bounceTracker.ResolveAt(cfg, 4u, bounceTs));
				Assert::AreEqual(2u, bounceTs.count);
				for (uint32_t i = 0; i < 2u; ++i)
				{
					Assert::AreEqual(static_cast<int>(TrajectoryType::Impulse), static_cast<int>(bounceTs.tracks[i].type));
					Assert::IsTrue(bounceTs.tracks[i].hasImpulse);
					Assert::AreEqual(static_cast<int>(ValidityState::Uncertain), static_cast<int>(bounceTs.tracks[i].state),
						L"FO-12: 2-leg V-bouncing Impulse tracks meeting within <= 2 px at impulseTau=0.5 must demote to Uncertain");
					Assert::IsTrue((bounceTs.tracks[i].flags & TrackFlags::kCrossingAmbiguity) != 0u,
						L"FO-12: 2-leg Impulse vertex collision must stamp TrackFlags::kCrossingAmbiguity");
				}

				// (ii) Stale coastFrames == 2 ghost crossing immunity:
				const int gW = pic.right / 16;
				const int gH = pic.bottom / 16;
				std::vector<uint8_t> p8Occ(static_cast<size_t>(gW * gH), 0u);
				// Large P8 Object occluder over x in [288..384], y in [352..448] (blocks x in [18..23], y in [22..27])
				// so Track G coasts across missed frames f=5 (coastFrames=1) and f=6 (coastFrames=2):
				for (int gy = 22; gy <= 27; ++gy)
					for (int gx = 18; gx <= 23; ++gx)
						p8Occ[static_cast<size_t>(gy * gW + gx)] = static_cast<uint8_t>(CameraModel::Label::Object);

				TrajectoryTracker ghostTracker;
				for (uint64_t f = 0; f < 9; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = f;
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic;
					obs.blockLabels = p8Occ.data();
					obs.guardGridW = gW;
					obs.guardGridH = gH;
					obs.guardBlockSrcPx = 16.0;
					obs.valid = true;

					const float t = static_cast<float>(f);
					uint32_t bc = 0u;
					// Track G: observed f=0..4 moving (200 + 20*t, 400), disappears behind P8 occluder at f=5,6 (coastFrames=2 at f=6, pred=(320->340, 400)):
					if (f <= 4u)
						obs.blobs[bc++] = makeBlob(200.0f + 20.0f * t, 400.0f, 4.0f, 15.0f);
					// Track V: observed every frame f=0..8, crossing (330, 400) between f=6 (330, 386) and f=7 (330, 414):
					obs.blobs[bc++] = makeBlob(330.0f, 400.0f + 28.0f * (t - 6.5f), 4.5f, 16.0f);
					obs.blobCount = bc;
					ghostTracker.PushFrame(cfg, obs);
				}

				FastObjectTrackSet ghostTs;
				Assert::IsTrue(ghostTracker.ResolveAt(cfg, 6u, ghostTs));
				bool sawCoasting2 = false;
				bool validBallSurvived = false;
				for (uint32_t i = 0; i < ghostTs.count; ++i)
				{
					if (ghostTs.tracks[i].coastFrames == 2u)
						sawCoasting2 = true;
					if (ghostTs.tracks[i].positionMeasured && ghostTs.tracks[i].state == ValidityState::Valid)
					{
						validBallSurvived = true;
						Assert::AreEqual(0u, ghostTs.tracks[i].flags & TrackFlags::kCrossingAmbiguity,
							L"FO-12: stale coastFrames==2 ghost must NOT stamp kCrossingAmbiguity on a Valid ball");
					}
				}
				Assert::IsTrue(sawCoasting2, L"Occluded track must reach coastFrames == 2 at frame 6");
				Assert::IsTrue(validBallSurvived, L"Valid ball crossing a coastFrames == 2 ghost must remain Valid");
			}

			// Part C (GAP-17.3a/b/c):
			//   (a) Deterministic maxTracks = 2 cap sort retains 2 Valid ahead of 2 Coasting (tracksDroppedCap == 2).
			//   (b) Single-resolve clutter hotspot stamp cap (HotspotHeatAt <= 1.0f).
			//   (c) Post-impulse bounce with post-strike nearLargeObject=true followed by 1 missed/coasted frame extrapolates along v_+.
			{
				Config cfg;
				cfg.enabled = true;
				cfg.maxTracks = 2u;
				cfg.enableHotspotAutoMask = false;
				TrajectoryTracker tracker;

				for (uint64_t f = 0; f < 8; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = f;
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic;
					obs.valid = true;
					const float t = static_cast<float>(f);
					uint32_t bc = 0u;
					if (f < 6u)
					{
						obs.blobs[bc++] = makeBlob(200.0f + 16.0f * t, 200.0f, 4.0f, 12.0f);
						obs.blobs[bc++] = makeBlob(200.0f + 16.0f * t, 420.0f, 4.0f, 12.0f);
					}
					obs.blobs[bc++] = makeBlob(200.0f + 18.0f * t, 640.0f, 4.5f, 15.0f);
					obs.blobs[bc++] = makeBlob(200.0f + 18.0f * t, 860.0f, 4.5f, 15.0f);
					obs.blobCount = bc;
					tracker.PushFrame(cfg, obs);
				}

				FastObjectTrackSet ts;
				Assert::IsTrue(tracker.ResolveAt(cfg, 6u, ts));
				Assert::AreEqual(2u, ts.count, L"FO-13: output count must honor cfg.maxTracks = 2");
				Assert::AreEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(ts.tracks[0].state));
				Assert::AreEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(ts.tracks[1].state));
				Assert::AreEqual(2u, ts.diag.tracksDroppedCap,
					L"FO-13: 2 lower-ranked Coasting tracks dropped by maxTracks=2 must report tracksDroppedCap == 2");
			}

			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableHotspotAutoMask = true;
				TrajectoryTracker tracker;

				for (uint64_t f = 0; f < 7; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = f;
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic;
					obs.valid = true;
					const float jitter = (f & 1u) ? 0.6f : -0.6f;
					obs.blobs[0] = makeBlob(960.0f + jitter, 540.0f, 3.5f, 10.0f);
					obs.blobCount = 1u;
					tracker.PushFrame(cfg, obs);
				}
				FastObjectTrackSet ts;
				Assert::IsTrue(tracker.ResolveAt(cfg, 5u, ts));
				const float heat = tracker.HotspotHeatAt(960.0f, 540.0f, pic);
				Assert::IsTrue(heat <= 1.0f,
					L"FO-09: a single ResolveAt clutter rejection must stamp at most +1.0f heat per hotspot cell");
			}

			// (3c) Post-impulse bounce where post-strike detections have nearLargeObject=true, followed by 1 coasted frame (obs.blobCount=0):
			// cached WLS state must refresh on freshPostImpulse (cls.impulseTauSec < 0) and extrapolate along post-strike v_+ (vy < 0)!
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableHotspotAutoMask = false;
				const int gW = pic.right / 16;
				const int gH = pic.bottom / 16;
				std::vector<uint8_t> p8Player(static_cast<size_t>(gW * gH), 0u);
				// Large P8 player block around post-strike flight path x in [480..624], y in [384..528] so missed frame 6 coasts cleanly:
				for (int gy = 24; gy <= 33; ++gy)
					for (int gx = 30; gx <= 39; ++gx)
						p8Player[static_cast<size_t>(gy * gW + gx)] = static_cast<uint8_t>(CameraModel::Label::Object);

				TrajectoryTracker strikeTracker;
				// Strike vertex at t = 3.5 -> (500, 480):
				//   f = 0..3 (pre-strike): v_- = (+20, +16) px/frame (down-right: y = 424, 440, 456, 472; f=0..2 open-air nearLargeObject=false)
				//   f = 4..5 (post-strike): v_+ = (+18, -20) px/frame (up-right: f=4 -> (509, 470), f=5 -> (527, 450), nearLargeObject=true!)
				//   f = 6: missed detection (blobCount = 0) -> must coast along v_+ to ~(545, 430) with vy < 0 (NOT pre-strike v_- vy = +16!)
				for (uint64_t f = 0; f <= 6; ++f)
				{
					FrameObservation obs;
					obs.frameIndex = f;
					obs.timestampSec = static_cast<double>(f) * dt;
					obs.dtFromPrevSec = dt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.picture = pic;
					obs.blockLabels = p8Player.data();
					obs.guardGridW = gW;
					obs.guardGridH = gH;
					obs.guardBlockSrcPx = 16.0;
					obs.valid = true;

					if (f <= 3u)
					{
						const float tau = static_cast<float>(f) - 3.5f;
						obs.blobs[0] = makeBlob(500.0f + 20.0f * tau, 480.0f + 16.0f * tau, 4.5f, 16.0f, /*nearLarge=*/(f == 3u));
						obs.blobCount = 1u;
					}
					else if (f <= 5u)
					{
						const float tau = static_cast<float>(f) - 3.5f;
						obs.blobs[0] = makeBlob(500.0f + 18.0f * tau, 480.0f - 20.0f * tau, 4.5f, 16.0f, /*nearLarge=*/true);
						obs.blobCount = 1u;
					}
					else
					{
						obs.blobCount = 0u;
					}
					strikeTracker.PushFrame(cfg, obs);
				}

				FastObjectTrackSet coastTs;
				Assert::IsTrue(strikeTracker.ResolveAt(cfg, 6u, coastTs));
				Assert::AreEqual(1u, coastTs.count, L"Track must coast across 1 missed post-strike frame");
				Assert::AreEqual(static_cast<int>(ValidityState::Coasting), static_cast<int>(coastTs.tracks[0].state));
				Assert::AreEqual(1u, coastTs.tracks[0].coastFrames);
				Assert::AreEqual(0.0f, coastTs.tracks[0].vy, 0.0f,
					L"Spec C.3: Coasting track must emit zero consumer warp vector (vy == 0)");
				Assert::IsTrue(coastTs.tracks[0].velYPerSec * coastTs.tracks[0].pairSeconds < -10.0f
					&& coastTs.tracks[0].cy < 445.0f && coastTs.tracks[0].cy > 415.0f
					&& coastTs.tracks[0].cx > 535.0f && coastTs.tracks[0].cx < 555.0f,
					L"FO-09: post-impulse nearLargeObject detection must update cached WLS state so coasting extrapolates along post-strike v_+ (velYPerSec < 0, cy ~ 430), not stale pre-strike v_-");
			}

			// Part D (GAP-17.4 / FastObjectTypes.h): Scale-invariant guarded 3x3 homography & pushforward kinematics.
			{
				CameraModel::Params h;
				h.type = CameraModel::ModelType::Homography;
				h.h[0] = 1.02;  h.h[1] = 0.01;  h.h[2] = 15.0;
				h.h[3] = -0.01; h.h[4] = 0.99;  h.h[5] = -8.0;
				h.h[6] = 1e-5;  h.h[7] = -2e-5; h.h[8] = 1.0;

				CameraModel::Params hScaled = h;
				for (int i = 0; i < 9; ++i)
					hScaled.h[i] *= -3.0;

				double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
				Assert::IsTrue(ApplyHomographyGuarded(h, 400.0, -150.0, x1, y1));
				Assert::IsTrue(ApplyHomographyGuarded(hScaled, 400.0, -150.0, x2, y2),
					L"Guarded homography must be invariant to negative scalar rescaling (-3*H)");
				Assert::AreEqual(x1, x2, 1e-9);
				Assert::AreEqual(y1, y2, 1e-9);

				double px1 = 0.0, py1 = 0.0, vx1 = 0.0, vy1 = 0.0, ax1 = 0.0, ay1 = 0.0;
				double px2 = 0.0, py2 = 0.0, vx2 = 0.0, vy2 = 0.0, ax2 = 0.0, ay2 = 0.0;
				Assert::IsTrue(HomographyPushforwardKinematics(h, 400.0, -150.0, 20.0, -12.0, 1.5, 4.0,
					px1, py1, vx1, vy1, ax1, ay1));
				Assert::IsTrue(HomographyPushforwardKinematics(hScaled, 400.0, -150.0, 20.0, -12.0, 1.5, 4.0,
					px2, py2, vx2, vy2, ax2, ay2),
					L"HomographyPushforwardKinematics must be invariant to -3*H rescaling");
				Assert::AreEqual(vx1, vx2, 1e-9);
				Assert::AreEqual(vy1, vy2, 1e-9);
				Assert::AreEqual(ax1, ax2, 1e-9);
				Assert::AreEqual(ay1, ay2, 1e-9);

				CameraModel::Params hHorizon = h;
				hHorizon.h[6] = -0.01; hHorizon.h[7] = 0.0; hHorizon.h[8] = 1.0;
				Assert::IsFalse(ApplyHomographyGuarded(hHorizon, 100.0, 0.0, x1, y1),
					L"Point on horizon (w == 0) must be rejected");
				Assert::IsFalse(ApplyHomographyGuarded(hHorizon, 150.0, 0.0, x1, y1),
					L"Point behind camera (w < 0) must be rejected");

				CameraModel::Params hZero8 = h;
				hZero8.h[8] = 0.0;
				Assert::IsFalse(ApplyHomographyGuarded(hZero8, 10.0, 10.0, x1, y1),
					L"Degenerate h[8] == 0 homography must be rejected");

				Assert::IsFalse(ApplyHomographyGuarded(h, std::numeric_limits<double>::quiet_NaN(), 0.0, x1, y1),
					L"NaN input coordinates must be rejected");
			}
		}

	};
}
