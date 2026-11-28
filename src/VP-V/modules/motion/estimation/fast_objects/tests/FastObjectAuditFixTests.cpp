// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Audit fixes 2026-11-28 (C:\dev\gemini-handoff\reviews\2026-11-28_fast-objects-CLAUDE-opus-audit.md), one test per finding:
//  H1  causal predictions are never Valid; a bounce does not give a confident ghost; look-ahead ProcessFrame (L5).
//  H2  the shared camera's "unusable" verdict stands (visible); the 2-DOF search is an evaluation stand-in, default OFF;
//      a REAL CameraModel::Fitter fit drives the tracker through ApplySharedCamera (M7: no more ground-truth-only cameras).
//  H3  the GPU-fed tracker entry (FastObjectGpu -> PushFrameFromGpu) matches the CPU path (WARP); stale cells refused (L1).
//  M1  per-pair vectors-valid and explicit repeat flags; M2 TD mask covers doubtful balls, dilation grows with sigma;
//  M3  the disocclusion fill side, checked at PICTURE level (and a wrong-side fill is shown to ghost);
//  M4  no assumed 1/60 s, windows in seconds; M5 FallbackCatalog decisions; L2 no borrowed Stage A record; L3 idle Dormant
//      scans every frame.
// All production paths (FastObjectTracker / TrajectoryTracker / FastObjectOverlay / FastObjectGpu / CameraModel::Fitter).
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectFallbacks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectGpu.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSharedCamera.h>
#include <VP-V/modules/motion/estimation/fast_objects/tests/FastObjectSynthScenes.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>

#include <d3d11.h>
#include <wrl/client.h>

#pragma comment(lib, "d3d11.lib")

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace FastObjects;
		using namespace FastObjectSynth;

		// A 60p ball bouncing (vy flips) between synthetic frames 6 and 7, under a slow pan: the causal-bounce case of H1.
		SynthSequence MakeCausalBounceScene()
		{
			SceneRecipe r;
			r.srcW = 1280;
			r.srcH = 720;
			r.numFrames = 11;
			r.fps = 60.0;
			r.shutterFraction = 0.25;
			r.surface = SurfaceKind::TennisCourt;
			r.camPanVxPxFrame = 4.0;
			r.grainSigma = 0.003;
			r.seed = 2026112801ull;
			BallSpec b;
			b.id = 1;
			b.expectedType = TrajectoryType::Impulse;
			b.radiusPx = 6.0;
			b.x0 = 300.0;
			b.y0 = 200.0;
			b.vx0 = 900.0;    // 15 px/f
			b.vy0 = 1200.0;   // 20 px/f down
			b.hasBounce = true;
			b.tBounceSec = 6.5 / 60.0;
			b.vxPost = 900.0;
			b.vyPost = -1200.0;  // straight back up after the bounce
			b.baseY = 0.95f;
			b.baseCb = -0.15f;
			b.baseCr = 0.10f;
			b.textured = true;
			r.balls.push_back(b);
			return RenderSequence(r);
		}

		TrackerFrameInput CausalInput(const SynthSequence& seq, int fi)
		{
			TrackerFrameInput in;
			const SynthFrame& cur = seq.frames[static_cast<size_t>(fi)];
			in.frameIndex = static_cast<uint64_t>(fi);
			in.timestampSec = cur.timestampSec;
			in.dtFromPrevSec = cur.dtFromPrevSec;
			in.resyncGeneration = 1ull;
			in.residual = BuildCausalTwoBackInput(seq, fi);
			return in;
		}

		Config ActiveCfg()
		{
			Config cfg;
			cfg.enabled = true;
			cfg.enableMaskedRefine = false;
			cfg.enableDormantScheduler = false;
			return cfg;
		}

		// A hand-built shared camera record (what P7 publishes).
		CameraModel::CameraMotion Record(uint64_t from, uint64_t to, double conf, CameraModel::Reason reason, double dx = 0.0)
		{
			CameraModel::CameraMotion m;
			m.pairFrom = from;
			m.pairTo = to;
			m.valid = true;
			m.confidence = conf;
			m.reason = reason;
			m.params = IdentityHomography();
			m.params.h[2] = dx;
			m.absThresholdPx = 0.75;
			return m;
		}

		// Forward block vectors of the pair (fi-1 -> fi) from the synthetic camera, as an engine field would carry them, for the
		// REAL shared camera fitter (CameraModel::Fitter). Deterministic small noise; the ball's blocks keep the camera vector
		// (a few blocks of a small ball are inliers-or-outliers noise to a robust fit either way).
		struct SynthField
		{
			int gridW = 0, gridH = 0;
			std::vector<float> fx, fy, trust;
		};

		SynthField FieldFor(const SynthSequence& seq, int fi, double blockSize)
		{
			SynthField f;
			const SynthFrame& cur = seq.frames[static_cast<size_t>(fi)];
			f.gridW = static_cast<int>(std::ceil(cur.srcW / blockSize));
			f.gridH = static_cast<int>(std::ceil(cur.srcH / blockSize));
			const size_t n = static_cast<size_t>(f.gridW) * static_cast<size_t>(f.gridH);
			f.fx.resize(n);
			f.fy.resize(n);
			f.trust.assign(n, 1.0f);
			uint64_t s = 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(fi);
			auto noise = [&s]() {
				s ^= s << 13; s ^= s >> 7; s ^= s << 17;
				return (static_cast<double>(s % 2001ull) / 1000.0 - 1.0) * 0.1;   // +-0.1 px
			};
			for (int by = 0; by < f.gridH; ++by)
				for (int bx = 0; bx < f.gridW; ++bx)
				{
					double x = 0, y = 0, dx = 0, dy = 0;
					CameraModel::BlockCentre(bx, by, blockSize, cur.picture, &x, &y);
					CameraModel::Displacement(cur.camPrevToCur, x, y, &dx, &dy);
					const size_t i = static_cast<size_t>(by) * f.gridW + bx;
					f.fx[i] = static_cast<float>(dx + noise());
					f.fy[i] = static_cast<float>(dy + noise());
				}
			return f;
		}

		// A Stage A blob as the 3-frame residual gives it (work lane 11-28: Stage B on real residual blobs).
		BlobCandidate ResidualBlob(float cx, float cy, float r, float streakLen, float angleRad, float flux, float area, float snr, float bg)
		{
			BlobCandidate b;
			b.cx = cx;
			b.cy = cy;
			b.radiusPx = r;
			b.streakLenPx = streakLen;
			b.streakAngleRad = angleRad;
			b.areaHalfPx = area;
			b.peakSnr = snr;
			b.intSnr = snr;
			b.lumaIntSnr = snr;
			b.polarity = 1;
			b.flux = flux;
			b.meanBgLuma = bg;
			b.samplePitchPx = 2.0f;
			b.maskBox.left = static_cast<int>(std::floor(cx - r - 2.0f));
			b.maskBox.top = static_cast<int>(std::floor(cy - r - 2.0f));
			b.maskBox.right = static_cast<int>(std::ceil(cx + r + 2.0f));
			b.maskBox.bottom = static_cast<int>(std::ceil(cy + r + 2.0f));
			MaskClear(b.maskBits);
			for (int my = 0; my < kMaskDim; ++my)
				for (int mx = 0; mx < kMaskDim; ++mx)
					MaskSetBit(b.maskBits, mx, my);
			b.hasMaskBits = true;
			return b;
		}

		FrameObservation StaticCameraObs(uint64_t f, double dt, const BlobCandidate* blobs, uint32_t n)
		{
			FrameObservation o;
			o.frameIndex = f;
			o.timestampSec = static_cast<double>(f) * dt;
			o.dtFromPrevSec = dt;
			o.camPrevToCur = IdentityHomography();
			o.camPrevUsable = true;
			o.camSigmaPx = 0.4;
			o.picture.left = 0;
			o.picture.top = 0;
			o.picture.right = 1920;
			o.picture.bottom = 1080;
			for (uint32_t i = 0; i < n; ++i)
				o.blobs[i] = blobs[i];
			o.blobCount = n;
			o.valid = true;
			return o;
		}

		// Valid tracks within `gate` px of (x, y) at the resolved frame.
		uint32_t ValidNear(const FastObjectTrackSet& ts, float x, float y, float gate)
		{
			uint32_t n = 0;
			for (uint32_t i = 0; i < ts.count; ++i)
				if (ts.tracks[i].state == ValidityState::Valid && std::hypot(ts.tracks[i].cx - x, ts.tracks[i].cy - y) <= gate)
					++n;
			return n;
		}

		void Splat(std::vector<float>& img, int w, int h, float cx, float cy, float r, float v)
		{
			for (int y = std::max(0, static_cast<int>(cy - r - 1)); y <= std::min(h - 1, static_cast<int>(cy + r + 1)); ++y)
				for (int x = std::max(0, static_cast<int>(cx - r - 1)); x <= std::min(w - 1, static_cast<int>(cx + r + 1)); ++x)
				{
					const float dx = (x + 0.5f) - cx, dy = (y + 0.5f) - cy;
					if (dx * dx + dy * dy <= r * r)
						img[static_cast<size_t>(y) * w + x] = v;
				}
		}
	}

	TEST_CLASS(FastObjectAuditFixTests)
	{
	public:
		// H1 + M7: genuine causal input (no t+1 exists). Resolving the newest frame just before a bounce must not publish a
		// Valid vector: the extrapolation along the pre-bounce path is a ghost after the bounce. The track is Predicted
		// (labelled, opt-in), no warp uses it, and the ball is still protected from TD smearing.
		TEST_METHOD(H1CausalBounceNeverPublishesAConfidentGhost)
		{
			const SynthSequence seq = MakeCausalBounceScene();
			const Config cfg = ActiveCfg();
			FastObjectTracker tracker;
			for (int fi = 2; fi <= 6; ++fi)
				tracker.PushFrame(cfg, CausalInput(seq, fi), nullptr);

			FastObjectTrackSet ts;
			tracker.ResolveAt(cfg, 6, nullptr, ts);
			Assert::IsTrue(ts.diag.causalMode, L"genuine causal resolve must say so");
			Assert::IsTrue(ts.count >= 1u, L"the ball must be tracked (as a hypothesis) in causal mode");
			uint32_t predicted = 0;
			const GroundTruthBall& truthNow = seq.frames[6].gtBalls[0];
			const GroundTruthBall& truthNext = seq.frames[7].gtBalls[0];
			for (uint32_t i = 0; i < ts.count; ++i)
			{
				const FastObjectTrack& trk = ts.tracks[i];
				Assert::AreNotEqual(static_cast<int>(ValidityState::Valid), static_cast<int>(trk.state),
					L"H1: a causal (no look-ahead) track must never be Valid");
				if (trk.state != ValidityState::Predicted)
					continue;
				++predicted;
				// The prediction continues the pre-bounce path: its endpoint is far from where the ball really is at t+1.
				const float ex = trk.cx + trk.vx - truthNext.cx, ey = trk.cy + trk.vy - truthNext.cy;
				Assert::IsTrue(std::sqrt(ex * ex + ey * ey) > 2.0f * trk.radiusPx,
					L"the extrapolated endpoint is a ghost position after the bounce (why it must not be Valid)");
				// No consumer warps along it.
				float tpx, tpy, tnx, tny;
				bool disocc = false;
				float mx = 0, my = 0;
				EvaluateTrackPosition(trk, 0.5f, mx, my);
				Assert::IsFalse(SampleObjectWarp(ts, mx, my, 0.5f, tpx, tpy, tnx, tny, disocc),
					L"H1: SampleObjectWarp must ignore Predicted tracks (no ghost ball drawn)");
				std::vector<CameraModel::SearchHints::Roi> rois;
				BuildTinyMoverRois(ts, 80, 45, 16.0, rois);
				Assert::IsTrue(rois.empty(), L"H1: no search ROI from a prediction");
			}
			Assert::IsTrue(predicted >= 1u, L"the causal ball hypothesis is reported as Predicted");
			Assert::IsTrue(IsProtectedForTemporalDetail(ts, truthNow.cx, truthNow.cy),
				L"M2: the ball at t stays protected from TD smearing while its vector is only predicted");
			Assert::IsTrue(ts.diag.predictedTracks >= 1u);
			const std::string status = ts.FormatStatus();
			Assert::IsTrue(status.find("predicted") != std::string::npos, L"the status line names predicted tracks");
		}

		// L5 + H1: ProcessFrame resolves one frame behind (its t+1 observation is in the ring), so look-ahead vectors are
		// measured and may be Valid; the measured backward vector t-1 -> t is published and matches the truth.
		TEST_METHOD(L5ProcessFrameResolvesWithLookAheadAndPublishesMeasuredBackVector)
		{
			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 11);
			const Config cfg = ActiveCfg();
			FastObjectTracker tracker;
			uint32_t valid = 0, backChecked = 0;
			for (int fi = 1; fi + 1 < static_cast<int>(seq.frames.size()); ++fi)
			{
				const TrackerFrameInput in = BuildTrackerFrameInput(seq, fi, true);
				FastObjectTrackSet ts;
				const bool ok = tracker.ProcessFrame(cfg, in, nullptr, ts);
				if (fi == 1)
				{
					Assert::IsFalse(ok, L"the first frame has nothing to resolve yet");
					Assert::IsTrue((ts.abstainReason & AbstainReason::CausalNoLookAhead) != 0u);
					continue;
				}
				Assert::IsTrue(ts.hasFrame);
				Assert::AreEqual(in.frameIndex - 1u, ts.frameIndex, L"L5: ProcessFrame resolves the previous frame");
				for (uint32_t i = 0; i < ts.count; ++i)
				{
					const FastObjectTrack& trk = ts.tracks[i];
					if (trk.state != ValidityState::Valid)
						continue;
					++valid;
					Assert::IsTrue(IsMeasuredValid(trk));
					Assert::IsTrue(trk.positionMeasured);
					if (trk.hasBackVector && !seq.frames[static_cast<size_t>(ts.frameIndex + 1)].gtBalls.empty() &&
						!seq.frames[static_cast<size_t>(ts.frameIndex)].gtBalls.empty())
					{
						// Tracker frame k = synthetic frame k + 1.
						const GroundTruthBall& g1 = seq.frames[static_cast<size_t>(ts.frameIndex + 1)].gtBalls[0];
						const GroundTruthBall& g0 = seq.frames[static_cast<size_t>(ts.frameIndex)].gtBalls[0];
						Assert::AreEqual(g1.cx - g0.cx, trk.backVx, 2.0f, L"measured backward vector x");
						Assert::AreEqual(g1.cy - g0.cy, trk.backVy, 2.0f, L"measured backward vector y");
						++backChecked;
					}
				}
			}
			Assert::IsTrue(valid >= 3u, L"look-ahead resolves must produce Valid (measured) tracks");
			Assert::IsTrue(backChecked >= 2u, L"Valid tracks carry the measured backward vector");
		}

		// H2: the shared camera's "unusable" stands. Default config: no private camera search; the frame abstains visibly and
		// the FallbackCatalog decision is engaged. The stand-in exists only behind the evaluation switch, flagged when on.
		TEST_METHOD(H2SharedCameraUnusableAbstainsVisiblyAndStandInIsEvaluationOnly)
		{
			Config def;
			Assert::IsFalse(def.evaluationCameraStandIn, L"H2: the camera stand-in is OFF by default (evaluation only)");

			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 8);
			Config cfg = ActiveCfg();
			FastObjectTracker tracker;
			TrackerFrameInput in = BuildTrackerFrameInput(seq, 2, true);
			in.residual.camPrevUsable = false;   // the shared camera said "unusable" for (t-1, t)
			in.residual.camNextUsable = false;
			ResidualOutput stageA;
			Assert::IsFalse(tracker.PushFrame(cfg, in, &stageA), L"H2: no camera -> Stage A abstains (no private search)");
			Assert::IsTrue((stageA.abstainReason & AbstainReason::NoUsableCamera) != 0u);
			Assert::IsFalse(stageA.usedCameraFallback);
			FastObjectTrackSet ts;
			Assert::IsFalse(tracker.ResolveAt(cfg, in.frameIndex, nullptr, ts));
			Assert::IsTrue(ts.diag.sharedCameraUnusable);
			Assert::IsTrue(ts.FormatStatus().find("shared camera unusable") != std::string::npos, L"visible status");
			const auto decisions = FallbackDecisions(cfg, ts);
			Assert::AreEqual(std::string("fast objects camera"), decisions[0].id);
			Assert::IsTrue(decisions[0].engaged, L"M5: the camera fallback is a catalog decision, not log-only");
			Assert::IsFalse(decisions[2].engaged, L"the evaluation camera decision is released when the stand-in is off");

			Config evalCfg = cfg;
			evalCfg.evaluationCameraStandIn = true;
			FastObjectTrackSet evalTs;
			evalTs.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
			const auto evalDecisions = FallbackDecisions(evalCfg, evalTs);
			Assert::IsTrue(evalDecisions[2].engaged, L"the evaluation stand-in is visible whenever it is on");
			for (const auto& d : evalDecisions)
				Assert::IsTrue(std::string(FallbackSentence(d.id)).size() > 0u, L"every id has its plain sentence");
		}

		// Review MEDIUM-2 (OD 11-28 ~11:00, U1): without the shared grain product a frame abstains VISIBLY (status + catalog id
		// "fast objects noise"); the evaluation-only MAD noise stand-in is labelled whenever it sets a frame's noise (status +
		// catalog id "fast objects evaluation noise"), and is never used when a shared noise value is given.
		TEST_METHOD(ReviewM2NoSharedNoiseAbstainsVisiblyAndNoiseStandInIsLabelled)
		{
			Config def;
			Assert::IsFalse(def.evaluationNoiseStandIn, L"the noise stand-in is OFF by default (evaluation only)");
			auto find = [](const std::vector<FallbackCatalog::Decision>& ds, const char* id) -> const FallbackCatalog::Decision* {
				for (const auto& d : ds)
					if (d.id == id)
						return &d;
				return nullptr;
			};

			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 8);
			const Config cfg = ActiveCfg();
			{
				FastObjectTracker tracker;
				TrackerFrameInput in = BuildTrackerFrameInput(seq, 2, false);
				in.residual.uniformGrainSigma = -1.0;   // no shared grain product at all
				ResidualOutput stageA;
				Assert::IsFalse(tracker.PushFrame(cfg, in, &stageA), L"U1: no shared noise -> Stage A abstains (no private MAD floor)");
				Assert::IsTrue((stageA.abstainReason & AbstainReason::NoSharedNoise) != 0u, L"the abstain names the missing noise product");
				Assert::IsFalse(stageA.usedNoiseStandIn);
				FastObjectTrackSet ts;
				Assert::IsFalse(tracker.ResolveAt(cfg, in.frameIndex, nullptr, ts));
				Assert::IsTrue(ts.FormatStatus().find("no shared grain") != std::string::npos, L"visible status");
				const auto ds = FallbackDecisions(cfg, ts);
				const FallbackCatalog::Decision* noise = find(ds, kFallbackNoiseId);
				Assert::IsNotNull(noise, L"a catalog id for the missing shared noise");
				Assert::IsTrue(noise->engaged, L"the no-shared-noise pause is a catalog decision, not log-only");
				const FallbackCatalog::Decision* evalNoise = find(ds, kFallbackEvaluationNoiseId);
				Assert::IsNotNull(evalNoise, L"a catalog id for the evaluation noise stand-in");
				Assert::IsFalse(evalNoise->engaged, L"released while the stand-in is off");
			}

			Config evalCfg = cfg;
			evalCfg.evaluationNoiseStandIn = true;
			{
				FastObjectTracker tracker;
				FastObjectTrackSet ts;
				bool resolved = false;
				for (int fi = 1; fi + 1 < static_cast<int>(seq.frames.size()); ++fi)
				{
					TrackerFrameInput in = BuildTrackerFrameInput(seq, fi, false);
					in.residual.uniformGrainSigma = -1.0;
					FastObjectTrackSet out;
					if (tracker.ProcessFrame(evalCfg, in, nullptr, out))
					{
						ts = out;
						resolved = true;
					}
				}
				Assert::IsTrue(resolved, L"the stand-in lets frames resolve");
				Assert::IsTrue(ts.diag.usedNoiseStandIn, L"the frame's noise came from the evaluation MAD floor: flagged");
				Assert::IsTrue(ts.FormatStatus().find("EVALUATION noise stand-in") != std::string::npos, L"labelled in the status");
				const auto ds = FallbackDecisions(evalCfg, ts);
				Assert::IsTrue(find(ds, kFallbackEvaluationNoiseId) != nullptr && find(ds, kFallbackEvaluationNoiseId)->engaged,
					L"the evaluation noise decision is engaged whenever the stand-in is on");
				Assert::IsFalse(find(ds, kFallbackNoiseId)->engaged, L"no pause while the stand-in supplies the noise");
				for (const auto& d : ds)
					Assert::IsTrue(std::string(FallbackSentence(d.id)).size() > 0u, L"every id has its plain sentence");
			}
			{
				// A shared scalar noise value wins over the stand-in: not flagged.
				FastObjectTracker tracker;
				FastObjectTrackSet ts;
				bool resolved = false;
				for (int fi = 1; fi + 1 < static_cast<int>(seq.frames.size()); ++fi)
				{
					TrackerFrameInput in = BuildTrackerFrameInput(seq, fi, false);
					in.residual.uniformGrainSigma = 0.004;
					FastObjectTrackSet out;
					if (tracker.ProcessFrame(evalCfg, in, nullptr, out))
					{
						ts = out;
						resolved = true;
					}
				}
				Assert::IsTrue(resolved);
				Assert::IsFalse(ts.diag.usedNoiseStandIn, L"shared noise given: the stand-in never sets it");
				Assert::IsTrue(ts.FormatStatus().find("EVALUATION noise") == std::string::npos);
			}
		}

		// Work lane 11-28 (the stage that failed on real footage): a ball displaced by LESS than its own footprint per frame
		// (8 px/f, r_est 5) gives a 3-frame residual made of the lenses NOT covered by either neighbour, which lie ACROSS the
		// motion: elongated perpendicular to the path, with a minor radius and flux that change with the uncovered fraction.
		// Stage B must lock it Valid with look-ahead (it used to refuse the pair as a "misaligned blur streak" and on the
		// radius / flux appearance gates). 60p, static camera.
		TEST_METHOD(WorkResidualLensBallBelowFootprintLocksValid)
		{
			const Config cfg = ActiveCfg();
			const double dt = 1.0 / 60.0;
			TrajectoryTracker tr;
			const float kPerp = 1.5707963f;   // axis across the motion (motion along +x)
			const float radii[8] = { 2.5f, 6.0f, 3.0f, 6.5f, 2.6f, 6.2f, 3.1f, 6.0f };
			const float fluxes[8] = { 9.0f, 18.0f, 10.0f, 20.0f, 8.5f, 19.0f, 10.5f, 18.5f };
			for (int f = 0; f < 8; ++f)
			{
				const BlobCandidate b = ResidualBlob(400.0f + 8.0f * f, 300.0f, radii[f], 11.0f, kPerp, fluxes[f], 24.0f, 40.0f, 0.3f);
				tr.PushFrame(cfg, StaticCameraObs(static_cast<uint64_t>(f), dt, &b, 1));
			}
			uint32_t validFrames = 0;
			for (int f = 2; f <= 6; ++f)
			{
				FastObjectTrackSet ts;
				ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				tr.ResolveAt(cfg, static_cast<uint64_t>(f), ts);
				validFrames += ValidNear(ts, 400.0f + 8.0f * f, 300.0f, 15.0f) > 0u ? 1u : 0u;
			}
			Assert::AreEqual(5u, validFrames, L"the residual-lens ball below one footprint per frame is Valid on every look-ahead frame");
		}

		// Work lane 11-28: a ball moving FASTER than its footprint (20 px/f, r 6) crosses from a dark background (0.20) to a
		// bright one (0.75): the 3-frame residual flux follows (object - background), so it drops ~4.7x although the object is
		// unchanged. The flux gate must allow the change the measured background shift explains; the track keeps its lock.
		TEST_METHOD(WorkResidualFluxFollowsBackgroundContrastTrackKeepsLock)
		{
			const Config cfg = ActiveCfg();
			const double dt = 1.0 / 60.0;
			TrajectoryTracker tr;
			const float ballLuma = 0.9f, area = 30.0f;
			for (int f = 0; f < 9; ++f)
			{
				const float bg = f < 4 ? 0.20f : 0.75f;
				const BlobCandidate b = ResidualBlob(300.0f + 20.0f * f, 500.0f, 6.0f, 0.0f, 0.0f, (ballLuma - bg) * area, area, 60.0f, bg);
				tr.PushFrame(cfg, StaticCameraObs(static_cast<uint64_t>(f), dt, &b, 1));
			}
			uint32_t validFrames = 0;
			for (int f = 3; f <= 7; ++f)
			{
				FastObjectTrackSet ts;
				ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				tr.ResolveAt(cfg, static_cast<uint64_t>(f), ts);
				validFrames += ValidNear(ts, 300.0f + 20.0f * f, 500.0f, 18.0f) > 0u ? 1u : 0u;
			}
			Assert::AreEqual(5u, validFrames, L"the ball stays Valid across the background change (no coast, no re-birth)");
		}

		// H2: ApplySharedCamera is the one production camera input: CameraLink::Usable decides, stale records are refused,
		// the dynamic-texture verdict and the registration sigma are carried.
		TEST_METHOD(H2ApplySharedCameraHonoursTheSharedVerdict)
		{
			ResidualInput in;
			const CameraModel::CameraMotion okPrev = Record(4, 5, 0.9, CameraModel::Reason::Ok, 3.0);
			const CameraModel::CameraMotion lowNext = Record(5, 6, 0.3, CameraModel::Reason::LowConfidence, 3.0);
			SharedCameraVerdict v = ApplySharedCamera(&okPrev, 4, 5, &lowNext, 5, 6, in);
			Assert::IsTrue(v.prevUsable && in.camPrevUsable);
			Assert::AreEqual(3.0, in.camPrevToCur.h[2], 1e-12);
			Assert::IsFalse(v.nextUsable || in.camNextUsable, L"a low-confidence record is not used");
			Assert::IsNotNull(v.nextWhy);
			Assert::AreEqual(0.25, in.camSigmaPx, 1e-12, L"sigma = absThresholdPx / 3");

			const CameraModel::CameraMotion stale = Record(3, 4, 0.9, CameraModel::Reason::Ok);
			v = ApplySharedCamera(&stale, 4, 5, nullptr, 5, 6, in);
			Assert::IsTrue(v.prevMissing && !in.camPrevUsable, L"a record of another pair is never borrowed");
			Assert::IsTrue(v.nextMissing && !in.camNextUsable);

			CameraModel::CameraMotion water = Record(4, 5, 0.3, CameraModel::Reason::Ambiguous);
			water.verdictFlags = CameraModel::kVerdictDynamicTexture;
			v = ApplySharedCamera(&water, 4, 5, &okPrev, 5, 6, in);
			Assert::IsTrue(in.dynamicTextureVeto && v.dynamicTexture, L"the dynamic-texture verdict is carried");
		}

		// H2 + M7: a REAL CameraModel::Fitter (the shared camera fitter, production config) fits the pair fields; its records
		// drive the tracker through ApplySharedCamera. The ball is tracked as with the synthetic camera.
		TEST_METHOD(H2RealSharedFitterDrivesTheTracker)
		{
			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 11);
			const Config cfg = ActiveCfg();
			CameraModel::Config fitCfg;   // production defaults (CameraExtension: only cpuLabels differs)
			CameraModel::Fitter fitter(fitCfg);
			const double blockSize = 16.0;
			std::vector<CameraModel::CameraMotion> recs(seq.frames.size());
			int usable = 0;
			for (int fi = 1; fi < static_cast<int>(seq.frames.size()); ++fi)
			{
				const SynthField f = FieldFor(seq, fi, blockSize);
				CameraModel::PairInput pin;
				pin.gridW = f.gridW;
				pin.gridH = f.gridH;
				pin.blockSize = blockSize;
				pin.picture = seq.frames[static_cast<size_t>(fi)].picture;
				pin.fwdX = f.fx.data();
				pin.fwdY = f.fy.data();
				pin.fwdTrust = f.trust.data();
				pin.seq = static_cast<uint64_t>(fi);
				pin.pairFrom = static_cast<uint64_t>(fi - 1);
				pin.pairTo = static_cast<uint64_t>(fi);
				pin.pairSeconds = seq.frames[static_cast<size_t>(fi)].dtFromPrevSec;
				pin.resyncGeneration = 1;
				recs[static_cast<size_t>(fi)] = fitter.Fit(pin);
				if (CameraLink::Usable(recs[static_cast<size_t>(fi)]))
				{
					++usable;
					Assert::AreEqual(seq.frames[static_cast<size_t>(fi)].camPrevToCur.h[2], recs[static_cast<size_t>(fi)].params.h[2], 0.25,
						L"the shared fit recovers the pan");
				}
			}
			Assert::IsTrue(usable >= static_cast<int>(seq.frames.size()) - 3, L"a clean pan is usable to the shared fitter");

			FastObjectTracker tracker;
			uint32_t valid = 0, abstainedNoCamera = 0;
			for (int fi = 1; fi + 1 < static_cast<int>(seq.frames.size()); ++fi)
			{
				TrackerFrameInput in = BuildTrackerFrameInput(seq, fi, true);
				ApplySharedCamera(&recs[static_cast<size_t>(fi)], static_cast<uint64_t>(fi - 1), static_cast<uint64_t>(fi),
					&recs[static_cast<size_t>(fi + 1)], static_cast<uint64_t>(fi), static_cast<uint64_t>(fi + 1), in.residual);
				FastObjectTrackSet ts;
				tracker.ProcessFrame(cfg, in, nullptr, ts);
				if ((ts.abstainReason & AbstainReason::NoUsableCamera) != 0u)
					++abstainedNoCamera;
				valid += ts.diag.validTracks;
			}
			Assert::IsTrue(valid >= 3u, L"the ball is tracked Valid on the shared fitter's camera");
			Assert::IsTrue(abstainedNoCamera <= 3u);
		}

		// M1: an invalid pair (drop / drift correction / renderer reset) and an explicit cadence repeat invalidate, whatever dt.
		TEST_METHOD(M1PerPairVectorsValidAndRepeatFlagsInvalidate)
		{
			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 11);
			const Config cfg = ActiveCfg();
			FastObjectTracker tracker;
			for (int fi = 1; fi <= 5; ++fi)
				tracker.PushFrame(cfg, BuildTrackerFrameInput(seq, fi, true), nullptr);
			FastObjectTrackSet before;
			tracker.ResolveAt(cfg, 3, nullptr, before);
			Assert::IsTrue(before.count >= 1u, L"the ball is tracked before the invalid pair");

			TrackerFrameInput bad = BuildTrackerFrameInput(seq, 6, true);
			bad.pairVectorsValid = false;   // dt is normal: only the vectors-valid state says the chain broke
			Assert::IsFalse(tracker.PushFrame(cfg, bad, nullptr));
			FastObjectTrackSet atBad;
			Assert::IsFalse(tracker.ResolveAt(cfg, bad.frameIndex, nullptr, atBad));
			Assert::IsTrue((atBad.abstainReason & AbstainReason::VectorsInvalid) != 0u);
			Assert::IsTrue(atBad.FormatStatus().find("vectors invalid") != std::string::npos);
			FastObjectTrackSet old;
			Assert::IsFalse(tracker.ResolveAt(cfg, 3, nullptr, old), L"the chain before the invalid pair is gone");

			// Explicit repeat with a NONZERO dt (cadence repeat delivered as its own frame).
			FastObjectTracker rep;
			for (int fi = 1; fi <= 4; ++fi)
				rep.PushFrame(cfg, BuildTrackerFrameInput(seq, fi, true), nullptr);
			TrackerFrameInput again = BuildTrackerFrameInput(seq, 4, true);
			again.frameIndex = 4;
			again.timestampSec += again.dtFromPrevSec;
			again.repeatOfPrevious = true;
			Assert::IsTrue(rep.PushFrame(cfg, again, nullptr));
			FastObjectTrackSet atRep;
			Assert::IsFalse(rep.ResolveAt(cfg, 4, nullptr, atRep));
			Assert::IsTrue((atRep.abstainReason & AbstainReason::RepeatFrame) != 0u);
			Assert::AreEqual(0u, atRep.count);
		}

		// M2: the TD mask covers Valid, Predicted, Uncertain and Coasting tracks (never Clutter), and its dilation grows with
		// the track's position sigma. Checked on a rasterised mask.
		TEST_METHOD(M2TdMaskProtectsDoubtfulBallsWithCovarianceDilation)
		{
			FastObjectTrackSet set;
			set.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
			set.count = 3;
			FastObjectTrack& unc = set.tracks[0];
			unc.id = 1; unc.type = TrajectoryType::Ballistic; unc.state = ValidityState::Uncertain;
			unc.cx = 50.0f; unc.cy = 50.0f; unc.radiusPx = 5.0f; unc.posSigmaPx = 1.0f;
			FastObjectTrack& coast = set.tracks[1];
			coast.id = 2; coast.type = TrajectoryType::LinearGlide; coast.state = ValidityState::Coasting;
			coast.cx = 150.0f; coast.cy = 50.0f; coast.radiusPx = 5.0f; coast.posSigmaPx = 4.0f;
			FastObjectTrack& clutter = set.tracks[2];
			clutter.id = 3; clutter.type = TrajectoryType::Clutter; clutter.state = ValidityState::Uncertain;
			clutter.cx = 50.0f; clutter.cy = 150.0f; clutter.radiusPx = 5.0f;

			auto maskedRadius = [&](float cx, float cy) {
				float r = 0.0f;
				for (float d = 0.0f; d < 40.0f; d += 0.25f)
					if (IsProtectedForTemporalDetail(set, cx + d, cy, 2.0f))
						r = d;
				return r;
			};
			const float rUnc = maskedRadius(50.0f, 50.0f);
			const float rCoast = maskedRadius(150.0f, 50.0f);
			Assert::AreEqual(5.0f + 2.0f + 3.0f * 1.0f, rUnc, 0.3f, L"Uncertain: r + dilate + 3 sigma");
			Assert::AreEqual(5.0f + 2.0f + 3.0f * 4.0f, rCoast, 0.3f, L"Coasting: dilation grows with sigma");
			Assert::IsFalse(IsProtectedForTemporalDetail(set, 50.0f, 150.0f, 2.0f), L"Clutter is never protected");
		}

		// M3 at PICTURE level: a ball moves 80 px between t and t+1 over a textured static background. The interpolated
		// picture at phase 0.5 is built from SampleObjectWarp (object layer) and its fill side (trail pixels). Against the
		// true mid frame there is no ghost ball at p0 or p1; filling the trail from the WRONG side copies the ball back (ghost).
		TEST_METHOD(M3DisocclusionFillSideAtPictureLevel)
		{
			const int w = 200, h = 200;
			std::vector<float> bg(static_cast<size_t>(w) * h);
			uint64_t s = 12345;
			for (auto& v : bg) { s = s * 6364136223846793005ull + 1442695040888963407ull; v = 0.2f + 0.3f * static_cast<float>((s >> 40) & 0xFFFF) / 65535.0f; }
			const float r = 8.0f, p0x = 60.0f, p1x = 140.0f, py = 100.0f;
			std::vector<float> f0 = bg, f1 = bg, mid = bg;
			Splat(f0, w, h, p0x, py, r, 1.0f);
			Splat(f1, w, h, p1x, py, r, 1.0f);
			Splat(mid, w, h, 0.5f * (p0x + p1x), py, r, 1.0f);

			FastObjectTrackSet set;
			set.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
			set.count = 1;
			FastObjectTrack& trk = set.tracks[0];
			trk.id = 1; trk.type = TrajectoryType::LinearGlide; trk.state = ValidityState::Valid; trk.confidence = 0.9f;
			trk.cx = p0x; trk.cy = py; trk.vx = p1x - p0x; trk.vy = 0.0f; trk.radiusPx = r; trk.pairSeconds = 1.0f / 60.0f;
			trk.disocclusionCapsule.x0 = p0x; trk.disocclusionCapsule.y0 = py;
			trk.disocclusionCapsule.x1 = p1x; trk.disocclusionCapsule.y1 = py; trk.disocclusionCapsule.radiusPx = r;

			auto at = [&](const std::vector<float>& img, float x, float y) {
				const int ix = std::min(std::max(static_cast<int>(std::floor(x)), 0), w - 1);
				const int iy = std::min(std::max(static_cast<int>(std::floor(y)), 0), h - 1);
				return img[static_cast<size_t>(iy) * w + ix];
			};
			auto render = [&](bool wrongSide) {
				int bad = 0, neither = 0;
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const float fx = x + 0.5f, fy = y + 0.5f;
						float tpx, tpy, tnx, tny;
						bool disocc = false;
						DisocclusionFill fill = DisocclusionFill::None;
						float v;
						if (SampleObjectWarp(set, fx, fy, 0.5f, tpx, tpy, tnx, tny, disocc, nullptr, &fill))
							v = at(f0, fx + tpx, fy + tpy);   // the ball, taken from frame t along the object warp
						else if (fill == DisocclusionFill::FromPrev)
							v = at(wrongSide ? f1 : f0, fx, fy);
						else if (fill == DisocclusionFill::FromNext)
							v = at(wrongSide ? f0 : f1, fx, fy);
						else
						{
							if (fill == DisocclusionFill::Neither) ++neither;
							v = at(f0, fx, fy);   // static background
						}
						if (std::fabs(v - at(mid, fx, fy)) > 0.25f)
							++bad;
					}
				Assert::AreEqual(0, neither, L"an 80 px move leaves no pixel under the ball in both frames");
				return bad;
			};
			const int good = render(false);
			const int ghost = render(true);
			Assert::AreEqual(0, good, L"M3: phase-correct fill: the interpolated picture has no ghost ball");
			Assert::IsTrue(ghost > 100, L"M3: the wrong side copies the ball back in (the ghost this answer prevents)");
		}

		// M4: no assumed frame rate. Unknown dt -> abstain; the windows follow the measured duration.
		TEST_METHOD(M4WindowsFollowTheMeasuredDurationAndUnknownDtAbstains)
		{
			Config cfg = ActiveCfg();
			Assert::AreEqual(6u, FastObjectTracker::DormantIdleFramesFor(cfg, 1.0 / 60.0));
			Assert::AreEqual(3u, FastObjectTracker::DormantIdleFramesFor(cfg, 1.0 / 30.0));
			Assert::AreEqual(12u, FastObjectTracker::DormantIdleFramesFor(cfg, 1.0 / 120.0));
			Assert::AreEqual(0u, FastObjectTracker::DormantIdleFramesFor(cfg, 0.0), L"unknown dt: never assumed");
			Assert::AreEqual(4u, FramesForSeconds(kOcclusionCoastSec, 1.0 / 60.0, 1u, 6u));
			Assert::AreEqual(2u, FramesForSeconds(kOcclusionCoastSec, 1.0 / 30.0, 1u, 6u));
			Assert::AreEqual(6u, FramesForSeconds(kWindowBackSec, 1.0 / 24.0, 2u, 6u));

			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 8);
			FastObjectTracker tracker;
			tracker.PushFrame(cfg, BuildTrackerFrameInput(seq, 1, true), nullptr);
			TrackerFrameInput noDt = BuildTrackerFrameInput(seq, 2, true);
			noDt.dtFromPrevSec = 0.0;
			Assert::IsFalse(tracker.PushFrame(cfg, noDt, nullptr));
			FastObjectTrackSet ts;
			Assert::IsFalse(tracker.ResolveAt(cfg, noDt.frameIndex, nullptr, ts));
			Assert::IsTrue((ts.abstainReason & AbstainReason::UnknownPairDuration) != 0u, L"M4: unknown duration abstains visibly");

			// The trajectory itself never assumes 1/60 s: a ring whose only pair has no duration resolves to an abstain.
			TrajectoryTracker traj;
			FrameObservation o;
			o.frameIndex = 0; o.timestampSec = 0.0; o.dtFromPrevSec = 0.0; o.camPrevToCur = IdentityHomography(); o.camPrevUsable = true;
			o.picture.right = 640; o.picture.bottom = 360; o.valid = true;
			traj.PushFrame(cfg, o);
			FastObjectTrackSet out;
			out.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
			Assert::IsFalse(traj.ResolveAt(cfg, 0, out));
			Assert::IsTrue((out.abstainReason & AbstainReason::UnknownPairDuration) != 0u);
		}

		// L2: a frame with no Stage A record of its own abstains with NoStageADiag; it never inherits another frame's verdict.
		TEST_METHOD(L2NoBorrowedStageARecord)
		{
			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 8);
			const Config cfg = ActiveCfg();
			FastObjectTracker tracker;
			tracker.PushFrame(cfg, BuildTrackerFrameInput(seq, 1, true), nullptr);   // frame 0: pushed and recorded
			// Fill the record ring with abstaining frames (shared camera unusable) so frame 0's record is evicted while frame 0
			// stays in the trajectory ring (abstained frames never enter it).
			for (int k = 1; k <= kWindowRingCapacity + 1; ++k)
			{
				TrackerFrameInput in = BuildTrackerFrameInput(seq, 2, true);
				in.frameIndex = static_cast<uint64_t>(k);
				in.timestampSec = k / 60.0;
				in.residual.camPrevUsable = false;
				tracker.PushFrame(cfg, in, nullptr);
			}
			FastObjectTrackSet ts;
			Assert::IsFalse(tracker.ResolveAt(cfg, 0, nullptr, ts));
			Assert::IsTrue((ts.abstainReason & AbstainReason::NoStageADiag) != 0u, L"L2: no record -> NoStageADiag");
			Assert::IsTrue((ts.abstainReason & AbstainReason::NoUsableCamera) == 0u, L"L2: never another frame's abstain reason");
		}

		// L3: after the quiet period the idle Dormant scan still runs on EVERY frame, so a ball is seen on the first frame it
		// appears. Alternate-frame skipping happens only under budget-forced Dormant, and a skipped frame is a bridge, not a miss.
		TEST_METHOD(L3IdleDormantScansEveryFrameAndBudgetSkipsAreUnobserved)
		{
			Config cfg;
			cfg.enabled = true;
			cfg.enableMaskedRefine = false;
			SceneRecipe quiet;
			quiet.srcW = 960; quiet.srcH = 540; quiet.numFrames = 14; quiet.fps = 60.0;
			quiet.surface = SurfaceKind::SoccerGrass; quiet.camPanVxPxFrame = 6.0; quiet.grainSigma = 0.003;
			const SynthSequence q = RenderSequence(quiet);
			FastObjectTracker idle;
			int skipped = 0;
			bool reachedDormant = false;
			for (int fi = 1; fi + 1 < static_cast<int>(q.frames.size()); ++fi)
			{
				ResidualOutput a;
				idle.PushFrame(cfg, BuildTrackerFrameInput(q, fi, true), &a);
				FastObjectTrackSet ts;
				idle.ResolveAt(cfg, static_cast<uint64_t>(fi - 1), nullptr, ts);
				if (ts.diag.scanSkippedDormant) ++skipped;
				if (idle.CurrentMode() == SchedulerMode::Dormant) reachedDormant = true;
			}
			Assert::IsTrue(reachedDormant, L"quiet frames reach Dormant");
			Assert::AreEqual(0, skipped, L"L3: idle Dormant skips no frame (first sightings are never lost)");

			FastObjectTracker shed;
			shed.SetBudgetTier(SchedulerMode::Dormant);
			int shedSkipped = 0;
			for (int fi = 1; fi + 1 < static_cast<int>(q.frames.size()); ++fi)
			{
				shed.PushFrame(cfg, BuildTrackerFrameInput(q, fi, true), nullptr);
				FastObjectTrackSet ts;
				shed.ResolveAt(cfg, static_cast<uint64_t>(fi - 1), nullptr, ts);
				if (ts.diag.scanSkippedDormant) ++shedSkipped;
			}
			Assert::IsTrue(shedSkipped >= 4, L"budget-forced Dormant skips alternate frames");
		}

		// L1 + H3 (CPU part): cells of another frame are refused; matching empty cells are ingested by the shared back half.
		TEST_METHOD(L1ReadbackEntryRefusesStaleCells)
		{
			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 8);
			const Config cfg = ActiveCfg();
			FastObjectTracker tracker;
			const TrackerFrameInput in = BuildTrackerFrameInput(seq, 2, true);
			std::unique_ptr<GpuReadbackResult> cells(new GpuReadbackResult());
			cells->Clear();
			cells->frameIndex = in.frameIndex - 1;   // the ring returned an older frame's cells
			Assert::IsFalse(tracker.PushFrameFromGpu(cfg, in, *cells, in.frameIndex + kGpuReadbackLatencyFrames, nullptr));
			FastObjectTrackSet ts;
			tracker.ResolveAt(cfg, in.frameIndex, nullptr, ts);
			Assert::IsTrue((ts.abstainReason & AbstainReason::StaleDetection) != 0u, L"L1: stale cells are refused visibly");
			Assert::AreEqual(kGpuReadbackLatencyFrames, ts.diag.detectionLagFrames);

			const TrackerFrameInput in2 = BuildTrackerFrameInput(seq, 3, true);
			cells->frameIndex = in2.frameIndex;
			Assert::IsTrue(tracker.PushFrameFromGpu(cfg, in2, *cells, in2.frameIndex, nullptr), L"own (empty) cells are ingested");
		}

		// H3: the composed GPU path (FastObjectGpuUploader -> FastObjectGpu -> PushFrameFromGpu -> ResolveAt) gives the
		// same tracks as the CPU reference path on WARP.
		BEGIN_TEST_METHOD_ATTRIBUTE(H3GpuFedTrackerMatchesCpuPathOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(H3GpuFedTrackerMatchesCpuPathOnWarp)
		{
			Microsoft::WRL::ComPtr<ID3D11Device> device;
			Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
			const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
			Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1, D3D11_SDK_VERSION,
				&device, nullptr, &context)), L"WARP device");

			const SynthSequence seq = MakeSoccerParabolicLobScene(60.0, 11);
			Config cfg = ActiveCfg();
			cfg.evaluationNoiseStandIn = true;   // the MAD floor on both paths (no P10g here): CPU and GPU compute the same floor
			FastObjectGpu gpu;
			FastObjectGpuUploader uploader;
			std::string why;
			Assert::IsTrue(gpu.Init(device.Get(), &why));
			Assert::IsTrue(uploader.Init(device.Get(), &why));

			FastObjectTracker cpuTracker, gpuTracker;
			std::unique_ptr<GpuReadbackResult> rb(new GpuReadbackResult());
			uint32_t cpuValid = 0, gpuValid = 0;
			for (int fi = 1; fi + 1 < static_cast<int>(seq.frames.size()); ++fi)
			{
				const TrackerFrameInput in = BuildTrackerFrameInput(seq, fi, false);
				FastObjectTrackSet cpuTs, gpuTs;
				cpuTracker.ProcessFrame(cfg, in, nullptr, cpuTs);

				GpuResidualInput gin;
				Assert::IsTrue(uploader.Upload(context.Get(), cfg, in.residual, gin, &why));
				gin.dtFromPrevSec = in.dtFromPrevSec;
				Assert::IsTrue(gpu.RunSync(context.Get(), cfg, gin, *rb, in.frameIndex));
				gpuTracker.PushFrameFromGpu(cfg, in, *rb, in.frameIndex, nullptr);
				if (fi == 1)
					continue;
				gpuTracker.ResolveAt(cfg, in.frameIndex - 1u, nullptr, gpuTs);
				cpuValid += cpuTs.diag.validTracks;
				gpuValid += gpuTs.diag.validTracks;
				if (cpuTs.diag.validTracks == 1u && gpuTs.diag.validTracks == 1u)
				{
					Assert::AreEqual(cpuTs.tracks[0].cx, gpuTs.tracks[0].cx, 1.0f, L"GPU-fed position x");
					Assert::AreEqual(cpuTs.tracks[0].cy, gpuTs.tracks[0].cy, 1.0f, L"GPU-fed position y");
				}
			}
			Assert::IsTrue(gpuValid >= 3u, L"H3: the GPU-fed tracker tracks the ball");
			Assert::IsTrue(gpuValid + 1u >= cpuValid && cpuValid + 1u >= gpuValid, L"H3: GPU-fed and CPU paths agree");
		}
	};
}
