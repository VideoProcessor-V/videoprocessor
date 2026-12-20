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
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>

#include <d3d11.h>
#include <wrl/client.h>

#pragma comment(lib, "d3d11.lib")

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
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
		// motion: elongated (L_est 11 > r_est) perpendicular to the path. Stage B refused every such pair as a "misaligned blur
		// streak" (seed pairing |cos| >= 0.5) and its g_blur collapsed the confidence; below one footprint per frame the
		// orientation carries no path information, so the ball locks Valid with look-ahead. 60p, static camera.
		TEST_METHOD(WorkResidualLensBallBelowFootprintLocksValid)
		{
			const Config cfg = ActiveCfg();
			const double dt = 1.0 / 60.0;
			TrajectoryTracker tr;
			const float kPerp = 1.5707963f;   // axis across the motion (motion along +x)
			for (int f = 0; f < 8; ++f)
			{
				const BlobCandidate b = ResidualBlob(400.0f + 8.0f * f, 300.0f, 5.0f, 11.0f, kPerp, 18.0f, 24.0f, 40.0f, 0.3f);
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

		// The same blobs moving 30 px/f (beyond the footprint): the elongation is then a blur streak and must lie along the path;
		// a streak ACROSS the path stays refused (the orientation test still guards the blur regime).
		TEST_METHOD(WorkCrossPathStreakBeyondFootprintStaysRefused)
		{
			const Config cfg = ActiveCfg();
			const double dt = 1.0 / 60.0;
			TrajectoryTracker tr;
			const float kPerp = 1.5707963f;
			for (int f = 0; f < 8; ++f)
			{
				const BlobCandidate b = ResidualBlob(400.0f + 30.0f * f, 300.0f, 5.0f, 11.0f, kPerp, 18.0f, 24.0f, 40.0f, 0.3f);
				tr.PushFrame(cfg, StaticCameraObs(static_cast<uint64_t>(f), dt, &b, 1));
			}
			uint32_t validFrames = 0;
			for (int f = 2; f <= 6; ++f)
			{
				FastObjectTrackSet ts;
				ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				tr.ResolveAt(cfg, static_cast<uint64_t>(f), ts);
				validFrames += ValidNear(ts, 400.0f + 30.0f * f, 300.0f, 15.0f) > 0u ? 1u : 0u;
			}
			Assert::AreEqual(0u, validFrames, L"a blur streak across the path beyond one footprint per frame is never a Valid track");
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
			std::string devName;
			Assert::IsTrue(SUCCEEDED(ExtendedRangeGpuProbe::CreateTestD3d11Device(0, &level, 1,
				&device, nullptr, &context, &devName)), L"D3D11 device");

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

		// =========================================================================
		// M9 Deliverable 2 + 4(b): Hybrid Dormant Scout (0 ms P7 + Q4 Luma Heartbeat)
		// & Clutter-Proof Hysteresis with Same-Input Negative Controls.
		// =========================================================================
		TEST_METHOD(M9HybridDormantScoutClutterProofSleepP7WakeAndTinyPuckQ4Heartbeat)
		{
			const double kStepDt = 1.0 / 60.0;

			// -----------------------------------------------------------------
			// A. Clutter-Proof Dormant Sleep, Multi-Frame Camera-Pan Static Clutter
			//    (H2), and Budget-Dormant Exit (M1) — All With Real Negative Controls
			// -----------------------------------------------------------------
			{
				const int hw = 240;
				const int hh = 135;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const std::vector<float> bg(n, 0.30f);

				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.quantizationStepOverride = 1e-6;

				Config cfgNoDormant = cfg;
				cfgNoDormant.enableDormantScheduler = false;

				auto trackerPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& tracker = *trackerPtr;
				auto activeOnlyTrackerPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& activeOnlyTracker = *activeOnlyTrackerPtr;
				int dormantFramesUnderClutter = 0;
				int activeFramesWithoutDormant = 0;
				uint32_t falseValidLocks = 0u;
				uint32_t seed = 91001u;
				auto nextRand = [&]() -> uint32_t
				{
					seed = seed * 1664525u + 1013904223u;
					return seed;
				};

				// 16 frames of 6 disjoint weak 4.6-sigma stray crowd clutter specks every single frame.
				const float weakDelta = static_cast<float>(4.6 * kSqrt2 * 0.01);
				for (int fi = 0; fi < 16; ++fi)
				{
					std::vector<float> cur = bg;
					for (int c = 0; c < 6; ++c)
					{
						const int bx = 12 + c * 36 + static_cast<int>(nextRand() % 14u);
						const int by = 12 + static_cast<int>(nextRand() % static_cast<uint32_t>(hh - 24));
						for (int dy = 0; dy < 2; ++dy)
							for (int dx = 0; dx < 2; ++dx)
								cur[static_cast<size_t>(by + dy) * static_cast<size_t>(hw) + static_cast<size_t>(bx + dx)] = 0.30f + weakDelta;
					}

					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(fi);
					tfi.timestampSec = static_cast<double>(fi) * kStepDt;
					tfi.dtFromPrevSec = kStepDt;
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
					tfi.residual.uniformGrainSigma = 0.01;

					ResidualOutput stageA;
					Assert::IsTrue(tracker.PushFrame(cfg, tfi, &stageA));
					Assert::IsTrue(stageA.activeCells >= 6u, L"Clutter scene must activate >= 6 cells per frame");
					Assert::IsTrue(activeOnlyTracker.PushFrame(cfgNoDormant, tfi, nullptr));

					if (fi >= 6 && tracker.CurrentMode() == SchedulerMode::Dormant)
						++dormantFramesUnderClutter;
					if (activeOnlyTracker.CurrentMode() == SchedulerMode::ActiveT1)
						++activeFramesWithoutDormant;
					if (fi >= 1)
					{
						FastObjectTrackSet ts;
						if (tracker.ResolveAt(cfg, static_cast<uint64_t>(fi - 1), nullptr, ts))
							falseValidLocks += ts.diag.validTracks;
					}
				}

				Assert::AreEqual(16, activeFramesWithoutDormant,
					L"Control: disabling Dormant scheduler keeps tracker ActiveT1 on all 16 frames");
				Assert::AreEqual(10, dormantFramesUnderClutter,
					L"M9 clutter-proof hysteresis must enter Dormant after idleFrames and stay asleep on all 10 cluttered frames");
				Assert::AreEqual(0u, falseValidLocks, L"Sustained crowd clutter must yield 0 valid tracks");

				// Positive control: a single isolated >= 6-sigma ball on frame 16 immediately wakes Dormant!
				std::vector<float> wakeCur = bg;
				for (int dy = 0; dy < 3; ++dy)
					for (int dx = 0; dx < 3; ++dx)
						wakeCur[static_cast<size_t>(60 + dy) * static_cast<size_t>(hw) + static_cast<size_t>(100 + dx)] = 0.85f;
				TrackerFrameInput wakeTfi;
				wakeTfi.frameIndex = 16u;
				wakeTfi.timestampSec = 16.0 * kStepDt;
				wakeTfi.dtFromPrevSec = kStepDt;
				wakeTfi.residual.lumaPrev = bg.data();
				wakeTfi.residual.lumaCur = wakeCur.data();
				wakeTfi.residual.lumaNext = bg.data();
				wakeTfi.residual.width = hw;
				wakeTfi.residual.height = hh;
				wakeTfi.residual.sourceScale = 2.0f;
				wakeTfi.residual.camPrevToCur = IdentityHomography();
				wakeTfi.residual.camCurToNext = IdentityHomography();
				wakeTfi.residual.camPrevUsable = true;
				wakeTfi.residual.camNextUsable = true;
				wakeTfi.residual.uniformGrainSigma = 0.01;
				Assert::IsTrue(tracker.PushFrame(cfg, wakeTfi, nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(tracker.CurrentMode()),
					L"Isolated >= 6-sigma ball must wake Dormant immediately");

				// M1 regression check: budget-forced Dormant with enableDormantScheduler=false exits immediately when budget restores!
				activeOnlyTracker.SetBudgetTier(SchedulerMode::Dormant);
				TrackerFrameInput bTfi = wakeTfi;
				bTfi.frameIndex = 17u;
				bTfi.timestampSec = 17.0 * kStepDt;
				bTfi.residual.lumaCur = bg.data();
				Assert::IsTrue(activeOnlyTracker.PushFrame(cfgNoDormant, bTfi, nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(activeOnlyTracker.CurrentMode()));
				activeOnlyTracker.SetBudgetTier(SchedulerMode::ActiveT1);
				bTfi.frameIndex = 18u;
				bTfi.timestampSec = 18.0 * kStepDt;
				Assert::IsTrue(activeOnlyTracker.PushFrame(cfgNoDormant, bTfi, nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(activeOnlyTracker.CurrentMode()),
					L"M1: restoring budget tier with enableDormantScheduler=false must exit Dormant immediately");

				// H2 multi-frame camera-pan static-clutter test across K=4 Q4 heartbeat frames!
				const int pw = 480;
				const int ph = 270;
				const size_t pn = static_cast<size_t>(pw) * static_cast<size_t>(ph);
				const int p7W = 60;
				const int p7H = 34;
				const std::vector<float> panBg(pn, 0.30f);
				const std::vector<float> zeroP7(static_cast<size_t>(p7W) * static_cast<size_t>(p7H), 0.0f);
				CameraModel::Params panCam = IdentityHomography();
				panCam.h[2] = -10.0; // -10 src px/step camera pan

				Config panCfg;
				panCfg.enabled = true;
				panCfg.enableMaskedRefine = false;
				panCfg.enableChromaResidual = false;
				panCfg.enableDormantScheduler = true;
				panCfg.enableDormantP7Scout = true;
				panCfg.dormantIdleFrames = 3u;
				panCfg.dormantHeartbeatFrames = 4u;
				panCfg.quantizationStepOverride = 1e-6;

				// World-static weak 4.8-sigma (at Q4) blinking clutter light flashing ONLY on Q4 heartbeats (frames 6 and 10):
				// image pos = (600, 260) on frame 6 and (560, 260) on frame 10 (exact 4 * -10 = -40 px camera pan!).
				const float q4WeakDelta = static_cast<float>(4.8 * kSqrt2 * 0.005);
				auto stampWorldBlink = [&](int srcX0, int srcY0) -> std::vector<float>
				{
					std::vector<float> img = panBg;
					const int hx0 = srcX0 / 2;
					const int hy0 = srcY0 / 2;
					for (int dy = 0; dy < 4; ++dy)
						for (int dx = 0; dx < 4; ++dx)
							img[static_cast<size_t>(hy0 + dy) * static_cast<size_t>(pw) + static_cast<size_t>(hx0 + dx)] = 0.30f + q4WeakDelta;
					return img;
				};
				const std::vector<float> blinkF6 = stampWorldBlink(600, 260);
				const std::vector<float> blinkF10Static = stampWorldBlink(560, 260);  // Exact 4 * (-10) = -40 px camera pan (world-static!)
				const std::vector<float> blinkF10Moving = stampWorldBlink(592, 260);  // +32 src px real world displacement across K=4!

				auto runPanScenario = [&](const std::vector<float>& f10Img, const CameraModel::Params& camUsed,
					int& outHbSeen, uint32_t& outBlobsF6, uint32_t& outBlobsF10, SchedulerMode& outModeF10)
				{
					auto trkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& trk = *trkPtr;
					outHbSeen = 0;
					outBlobsF6 = 0u;
					outBlobsF10 = 0u;
					outModeF10 = SchedulerMode::Off;
					for (int f = 0; f <= 11; ++f)
					{
						TrackerFrameInput pIn;
						pIn.frameIndex = static_cast<uint64_t>(f);
						pIn.timestampSec = static_cast<double>(f) * kStepDt;
						pIn.dtFromPrevSec = kStepDt;
						pIn.residual.lumaPrev = panBg.data();
						pIn.residual.lumaCur = (f == 6) ? blinkF6.data() : ((f == 10) ? f10Img.data() : panBg.data());
						pIn.residual.lumaNext = panBg.data();
						pIn.residual.width = pw;
						pIn.residual.height = ph;
						pIn.residual.sourceScale = 2.0f;
						pIn.residual.camPrevToCur = camUsed;
						pIn.residual.camCurToNext = camUsed;
						pIn.residual.camPrevUsable = true;
						pIn.residual.camNextUsable = true;
						pIn.residual.camSigmaPx = 0.0;
						pIn.residual.uniformGrainSigma = 0.01;
						pIn.residual.p7BlockResX = zeroP7.data();
						pIn.residual.p7BlockResY = zeroP7.data();
						pIn.residual.p7GridW = p7W;
						pIn.residual.p7GridH = p7H;
						pIn.residual.p7BlockSrcPx = 16.0;

						ResidualOutput stA;
						Assert::IsTrue(trk.PushFrame(panCfg, pIn, &stA));
						if (f == 6) outBlobsF6 = stA.blobCount;
						if (f == 10)
						{
							outBlobsF10 = stA.blobCount;
							outModeF10 = trk.CurrentMode();
						}
						FastObjectTrackSet pTs;
						if (trk.ResolveAt(panCfg, static_cast<uint64_t>(f), nullptr, pTs) && pTs.diag.dormantQ4Heartbeat)
							++outHbSeen;
					}
				};

				// 1. M9 with exact K=4 composed pan: Q4 detects BOTH 4.8-sigma blinks (blobCount==1), yet stays Dormant!
				int staticHb = 0;
				uint32_t staticB6 = 0u, staticB10 = 0u;
				SchedulerMode staticModeF10 = SchedulerMode::Off;
				runPanScenario(blinkF10Static, panCam, staticHb, staticB6, staticB10, staticModeF10);
				Assert::AreEqual(1u, staticB6, L"H2: Q4 heartbeat on frame 6 must detect the 4.8-sigma blinking clutter spot");
				Assert::AreEqual(1u, staticB10, L"H2: Q4 heartbeat on frame 10 must detect the 4.8-sigma blinking clutter spot");
				Assert::IsTrue(staticHb >= 2, L"H2: >= 2 consecutive Q4 heartbeats must execute under camera pan");
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(staticModeF10),
					L"H2: multi-frame composed pan must keep world-static 4.8-sigma clutter asleep across K=4 Q4 heartbeats");

				// 2. Real Tracker Negative Control (uncompensated pan = Identity): same pixels falsely wake to ActiveT1!
				int uncompHb = 0;
				uint32_t uncompB6 = 0u, uncompB10 = 0u;
				SchedulerMode uncompModeF10 = SchedulerMode::Off;
				runPanScenario(blinkF10Static, IdentityHomography(), uncompHb, uncompB6, uncompB10, uncompModeF10);
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(uncompModeF10),
					L"H2 negative control: without camera-pan compensation across K=4, the static blink falsely wakes Dormant");

				// 3. Real Tracker Positive Control (world-moving 4.8-sigma target under pan): wakes cleanly via HasConsistentDormantDisplacement!
				int moveHb = 0;
				uint32_t moveB6 = 0u, moveB10 = 0u;
				SchedulerMode moveModeF10 = SchedulerMode::Off;
				runPanScenario(blinkF10Moving, panCam, moveHb, moveB6, moveB10, moveModeF10);
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(moveModeF10),
					L"H2 positive control: genuinely moving 4.8-sigma target under pan must wake Dormant via K=4 composed displacement");
			}

			// -----------------------------------------------------------------
			// B. Hybrid 0 ms P7 Block-Outlier Scout Wake (1-Frame Blip Stays Asleep;
			//    2-Frame Consistent P7 Moving Ball Wakes Active)
			// -----------------------------------------------------------------
			{
				const int hw = 480;
				const int hh = 270;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const int p7W = 60;
				const int p7H = 34;
				const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
				const std::vector<float> bg(n, 0.30f);
				const std::vector<float> zeroP7(p7N, 0.0f);

				Config cfg;
				cfg.enabled = true;
				cfg.enableMaskedRefine = false;
				cfg.enableChromaResidual = false;
				cfg.enableDormantScheduler = true;
				cfg.enableDormantP7Scout = true;
				cfg.dormantIdleFrames = 3u;
				cfg.dormantHeartbeatFrames = 6u;

				auto trackerPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& tracker = *trackerPtr;
				auto makeTfi = [&](uint64_t idx, const float* curY, const float* rx, const float* ry)
				{
					TrackerFrameInput tfi;
					tfi.frameIndex = idx;
					tfi.timestampSec = static_cast<double>(idx) * kStepDt;
					tfi.dtFromPrevSec = kStepDt;
					tfi.residual.lumaPrev = bg.data();
					tfi.residual.lumaCur = curY;
					tfi.residual.lumaNext = bg.data();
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

				// 3 quiet frames -> enter Dormant.
				for (uint64_t f = 0; f < 3; ++f)
					Assert::IsTrue(tracker.PushFrame(cfg, makeTfi(f, bg.data(), zeroP7.data(), zeroP7.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(tracker.CurrentMode()));

				// Frame 3: single-frame P7 outlier blip at block (12, 10) -> stays Dormant via 0 ms P7 scout!
				std::vector<float> rx3(p7N, 0.0f), ry3(p7N, 0.0f);
				rx3[static_cast<size_t>(10 * p7W + 12)] = 16.0f;
				Assert::IsTrue(tracker.PushFrame(cfg, makeTfi(3u, bg.data(), rx3.data(), ry3.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(tracker.CurrentMode()),
					L"1-frame P7 blip must NOT prematurely wake Dormant");
				FastObjectTrackSet ts3;
				Assert::IsTrue(tracker.ResolveAt(cfg, 3u, nullptr, ts3));
				Assert::IsTrue(ts3.diag.dormantP7ScoutUsed && !ts3.diag.dormantQ4Heartbeat,
					L"Non-heartbeat Dormant frame must use 0 ms P7 scout without pixel scan");

				// Frame 4: consistent 16 px P7 displacement to block (13, 10) + visible ball in luma -> wakes Active!
				std::vector<float> rx4(p7N, 0.0f), ry4(p7N, 0.0f);
				rx4[static_cast<size_t>(10 * p7W + 13)] = 16.0f;
				std::vector<float> ball4 = bg;
				// Block (13, 10) center = (216, 168) src px -> working (108, 84)
				for (int y = 81; y <= 87; ++y)
					for (int x = 105; x <= 111; ++x)
						ball4[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.85f;
				ResidualOutput stageA4;
				Assert::IsTrue(tracker.PushFrame(cfg, makeTfi(4u, ball4.data(), rx4.data(), ry4.data()), &stageA4));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(tracker.CurrentMode()),
					L"2-frame consistent P7 moving ball must wake Dormant cleanly to ActiveT1");
				Assert::AreEqual(1u, stageA4.blobCount, L"Woken Active frame must extract the P7-detected ball");

				// H4: GPU-path Dormant P7 scout lifecycle via ConfigureGpuInput + StepDormantP7ScoutNoGpu!
				Config gpuScoutCfg = cfg;
				gpuScoutCfg.dormantHeartbeatFrames = 4u;
				auto gpuScoutTrkPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& gpuScoutTrk = *gpuScoutTrkPtr;
				for (uint64_t f = 0; f < 3; ++f)
					Assert::IsTrue(gpuScoutTrk.PushFrame(gpuScoutCfg, makeTfi(f, bg.data(), zeroP7.data(), zeroP7.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(gpuScoutTrk.CurrentMode()));

				// Quiet frames 3, 4, 5 -> ScoutP7OnlyNoGpu stepped via StepDormantP7ScoutNoGpu; frame 6 -> DormantQ4Luma heartbeat!
				for (uint64_t f = 3; f <= 5; ++f)
				{
					GpuResidualInput gin;
					gin.width = hw; gin.height = hh; gin.sourceScale = 2.0f;
					GpuDispatchPlan plan;
					const TrackerFrameInput qIn = makeTfi(f, bg.data(), zeroP7.data(), zeroP7.data());
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::ScoutP7OnlyNoGpu),
						static_cast<int>(gpuScoutTrk.ConfigureGpuInput(gpuScoutCfg, qIn, gin, plan)),
						L"H4: non-heartbeat quiet Dormant P7 frame must plan ScoutP7OnlyNoGpu");
					Assert::IsTrue(gpuScoutTrk.StepDormantP7ScoutNoGpu(gpuScoutCfg, qIn));
				}
				{
					GpuResidualInput gin;
					gin.width = hw; gin.height = hh; gin.sourceScale = 2.0f;
					GpuDispatchPlan plan;
					const TrackerFrameInput hbIn = makeTfi(6u, bg.data(), zeroP7.data(), zeroP7.data());
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::DormantQ4Luma),
						static_cast<int>(gpuScoutTrk.ConfigureGpuInput(gpuScoutCfg, hbIn, gin, plan)),
						L"H4: StepDormantP7ScoutNoGpu must advance dormantTick so Q4 heartbeat fires on cadence");
					Assert::IsTrue(plan.dormantQ4Heartbeat && gin.dormantCoarseMode && gin.forceLumaOnly);
				}
				// Now arm 1st P7 ball cluster on frame 7 via StepDormantP7ScoutNoGpu -> frame 8 wakes to ActiveTileOnly
				// AND H4-B end-to-end PushFrameFromGpu ingests a 4.8-sigma small (r <= 3.5 px) ball cleanly without discarding it!
				Assert::IsTrue(gpuScoutTrk.StepDormantP7ScoutNoGpu(gpuScoutCfg, makeTfi(7u, bg.data(), rx3.data(), ry3.data())));
				{
					std::vector<float> smallBall8 = bg;
					const float smallDelta = static_cast<float>(4.8 * kSqrt2 * 0.005);
					// 2x2 working samples inside cell (27, 21) -> r_est ~ 2.26 src px <= 3.5 px, peakSnr ~ 4.8 < 6.0!
					for (int y = 84; y <= 85; ++y)
						for (int x = 108; x <= 109; ++x)
							smallBall8[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.30f + smallDelta;
					GpuResidualInput gin;
					gin.width = hw; gin.height = hh; gin.sourceScale = 2.0f;
					GpuDispatchPlan plan;
					const TrackerFrameInput wakeIn = makeTfi(8u, smallBall8.data(), rx4.data(), ry4.data());
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::ActiveTileOnly),
						static_cast<int>(gpuScoutTrk.ConfigureGpuInput(gpuScoutCfg, wakeIn, gin, plan)),
						L"H4: StepDormantP7ScoutNoGpu must arm dormantScoutPrev so 2-frame P7 mover wakes GPU to ActiveTileOnly");
					Assert::IsTrue(plan.tileCount >= 1u && !gin.dormantCoarseMode && !gin.forceLumaOnly);

					std::unique_ptr<GpuReadbackResult> wakeRb(new GpuReadbackResult());
					wakeRb->Clear();
					wakeRb->frameIndex = 8u;
					wakeRb->dormantCoarse = false;
					wakeRb->tileOnlyActive = true;
					wakeRb->dispatchedTileCount = plan.tileCount;
					wakeRb->activeTileCap = plan.tileCap;
					wakeRb->cellW = static_cast<uint32_t>(hw / kCellSizeHalfPx);
					wakeRb->cellH = static_cast<uint32_t>(hh / kCellSizeHalfPx);
					wakeRb->totalActiveCells = 1u;
					wakeRb->cellCount = 1u;
					wakeRb->cells[0].cellXY = 27u | (21u << 16u);
					wakeRb->cells[0].maxAbsZ = 4.8f;
					wakeRb->cells[0].zCell = 4.8f;
					wakeRb->cells[0].flagsGrow = 1u | (4u << 16u);

					ResidualOutput gpuWakeA;
					Assert::IsTrue(gpuScoutTrk.PushFrameFromGpu(gpuScoutCfg, wakeIn, *wakeRb, 8u, &gpuWakeA));
					Assert::AreEqual(1u, gpuWakeA.blobCount);
					Assert::IsTrue(gpuWakeA.blobs[0].radiusPx <= 3.5f && gpuWakeA.blobs[0].peakSnr < static_cast<float>(kIsolatedWakeSigma),
						L"H4-B: test ball must be small (r <= 3.5 px) and sub-6-sigma");
					Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(gpuScoutTrk.CurrentMode()),
						L"H4-B: PushFrameFromGpu must honor P7 wake and snap cleanly to ActiveT1");
					Assert::IsTrue(gpuScoutTrk.Trajectory().HasActiveOrCoastingTracks(),
						L"H4-B: P7-woken small 4.8-sigma ball must be ingested into Stage B (never discarded as Dormant)");
				}

				// H4-A end-to-end test: budget-forced Dormant with even hbFrames=4u delivers GPU Q4 heartbeats cleanly
				// without PrePush alternate-frame skip deadlocking or wasting odd-tick GPU dispatches!
				{
					auto budgetGpuTrkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& budgetGpuTrk = *budgetGpuTrkPtr;
					budgetGpuTrk.SetBudgetTier(SchedulerMode::Dormant);
					int deliveredHeartbeats = 0;
					int skippedByPrePush = 0;
					for (uint64_t f = 0u; f < 8u; ++f)
					{
						const TrackerFrameInput bIn = makeTfi(f, bg.data(), zeroP7.data(), zeroP7.data());
						GpuResidualInput gin;
						gin.width = hw; gin.height = hh; gin.sourceScale = 2.0f;
						GpuDispatchPlan plan;
						const GpuDispatchAction act = budgetGpuTrk.ConfigureGpuInput(gpuScoutCfg, bIn, gin, plan);
						if (act == GpuDispatchAction::ScoutP7OnlyNoGpu)
						{
							Assert::IsTrue(budgetGpuTrk.StepDormantP7ScoutNoGpu(gpuScoutCfg, bIn));
						}
						else
						{
							Assert::AreEqual(static_cast<int>(GpuDispatchAction::DormantQ4Luma), static_cast<int>(act));
							std::unique_ptr<GpuReadbackResult> hbRb(new GpuReadbackResult());
							hbRb->Clear();
							hbRb->frameIndex = f;
							hbRb->dormantCoarse = true;
							hbRb->cellW = static_cast<uint32_t>(hw / (2 * kCellSizeHalfPx));
							hbRb->cellH = static_cast<uint32_t>(hh / (2 * kCellSizeHalfPx));
							Assert::IsTrue(budgetGpuTrk.PushFrameFromGpu(gpuScoutCfg, bIn, *hbRb, f, nullptr));
							FastObjectTrackSet hbTs;
							Assert::IsTrue(budgetGpuTrk.ResolveAt(gpuScoutCfg, f, nullptr, hbTs));
							Assert::IsFalse(hbTs.diag.scanSkippedDormant,
								L"H4-A: GPU Q4 heartbeat planned by ConfigureGpuInput must NEVER be discarded by PrePush");
							if (hbTs.diag.dormantQ4Heartbeat)
								++deliveredHeartbeats;
						}
						FastObjectTrackSet checkTs;
						if (!budgetGpuTrk.ResolveAt(gpuScoutCfg, f, nullptr, checkTs) && checkTs.diag.scanSkippedDormant)
							++skippedByPrePush;
					}
					Assert::AreEqual(2, deliveredHeartbeats,
						L"H4-A: budget-forced Dormant with even hbFrames=4 must deliver 2 non-discarded Q4 heartbeats across 8 frames");
					Assert::IsTrue(skippedByPrePush >= 2, L"Budget-forced Dormant still skips odd ticks via ScoutP7OnlyNoGpu");
				}
			}

			// -----------------------------------------------------------------
			// C. P2-Invisible 3 px Hockey Puck Wakes via Q4 Luma Heartbeat
			//    + Same-Input Negative Control (P7-Only Without Q4 Heartbeat)
			// -----------------------------------------------------------------
			{
				const int hw = 480;
				const int hh = 270;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const int p7W = 60;
				const int p7H = 34;
				const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
				const std::vector<float> iceBg(n, 0.82f);
				const std::vector<float> zeroP7(p7N, 0.0f); // P2/P7 completely blind to the 3 px puck!

				auto renderPuckFrame = [&](double srcCx, double srcCy) -> std::vector<float>
				{
					std::vector<float> img = iceBg;
					// 3 px diameter dark hockey puck (r = 1.5 src px) anti-aliased into 2x half-res samples:
					const double rPx = 1.5;
					const int hx0 = std::max(0, static_cast<int>(std::floor((srcCx - 3.0) / 2.0)));
					const int hx1 = std::min(hw - 1, static_cast<int>(std::ceil((srcCx + 3.0) / 2.0)));
					const int hy0 = std::max(0, static_cast<int>(std::floor((srcCy - 3.0) / 2.0)));
					const int hy1 = std::min(hh - 1, static_cast<int>(std::ceil((srcCy + 3.0) / 2.0)));
					for (int hy = hy0; hy <= hy1; ++hy)
					{
						for (int hx = hx0; hx <= hx1; ++hx)
						{
							int hits = 0;
							for (int sy = 0; sy < 4; ++sy)
							{
								for (int sx = 0; sx < 4; ++sx)
								{
									const double px = static_cast<double>(hx * 2) + (static_cast<double>(sx) + 0.5) * 0.5;
									const double py = static_cast<double>(hy * 2) + (static_cast<double>(sy) + 0.5) * 0.5;
									if (std::hypot(px - srcCx, py - srcCy) <= rPx)
										++hits;
								}
							}
							if (hits > 0)
							{
								const float cov = static_cast<float>(hits) / 16.0f;
								img[static_cast<size_t>(hy) * static_cast<size_t>(hw) + static_cast<size_t>(hx)] =
									0.82f - 0.72f * cov;
							}
						}
					}
					return img;
				};

				std::vector<std::vector<float>> frames(14);
				for (int f = 0; f < 4; ++f)
					frames[static_cast<size_t>(f)] = iceBg;
				for (int f = 4; f < 14; ++f)
					frames[static_cast<size_t>(f)] = renderPuckFrame(160.0 + 20.0 * static_cast<double>(f - 4), 240.0);

				auto runPuckSequence = [&](uint32_t hbCadence, bool& outSawHeartbeat, bool& outWoke, uint32_t& outValid)
				{
					Config cfg;
					cfg.enabled = true;
					cfg.enableMaskedRefine = false;
					cfg.enableChromaResidual = false;
					cfg.enableDormantScheduler = true;
					cfg.enableDormantP7Scout = true;
					cfg.dormantIdleFrames = 3u;
					cfg.dormantHeartbeatFrames = hbCadence;

					auto trkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& trk = *trkPtr;
					outSawHeartbeat = false;
					outWoke = false;
					outValid = 0u;
					for (int f = 1; f + 1 < 14; ++f)
					{
						TrackerFrameInput tfi;
						tfi.frameIndex = static_cast<uint64_t>(f);
						tfi.timestampSec = static_cast<double>(f) * kStepDt;
						tfi.dtFromPrevSec = kStepDt;
						tfi.residual.lumaPrev = frames[static_cast<size_t>(f - 1)].data();
						tfi.residual.lumaCur = frames[static_cast<size_t>(f)].data();
						tfi.residual.lumaNext = frames[static_cast<size_t>(f + 1)].data();
						tfi.residual.width = hw;
						tfi.residual.height = hh;
						tfi.residual.sourceScale = 2.0f;
						tfi.residual.camPrevToCur = IdentityHomography();
						tfi.residual.camCurToNext = IdentityHomography();
						tfi.residual.camPrevUsable = true;
						tfi.residual.camNextUsable = true;
						tfi.residual.uniformGrainSigma = 0.008;
						tfi.residual.p7BlockResX = zeroP7.data();
						tfi.residual.p7BlockResY = zeroP7.data();
						tfi.residual.p7GridW = p7W;
						tfi.residual.p7GridH = p7H;
						tfi.residual.p7BlockSrcPx = 16.0;
						tfi.residual.p7AbsThresholdPx = 2.0f;
						tfi.residual.p7RelThreshold = 0.10f;

						Assert::IsTrue(trk.PushFrame(cfg, tfi, nullptr));
						if (f >= 4 && trk.CurrentMode() == SchedulerMode::ActiveT1)
							outWoke = true;
						if (f >= 2)
						{
							FastObjectTrackSet ts;
							if (trk.ResolveAt(cfg, static_cast<uint64_t>(f - 1), nullptr, ts))
							{
								if (ts.diag.dormantQ4Heartbeat)
									outSawHeartbeat = true;
								outValid += ts.diag.validTracks;
							}
						}
					}
				};

				// Negative Control: P7-only without Q4 heartbeat misses the P2-invisible 3 px puck completely!
				bool negHb = false, negWoke = false;
				uint32_t negValid = 0u;
				runPuckSequence(9999u, negHb, negWoke, negValid);
				Assert::IsFalse(negWoke, L"Negative control: P7-only without Q4 heartbeat must stay blind to 3 px puck");
				Assert::AreEqual(0u, negValid);

				// M9 Hybrid Dormant Scout with Q4 luma heartbeat (every 4 frames): wakes & locks Valid on the 3 px puck!
				bool m9Hb = false, m9Woke = false;
				uint32_t m9Valid = 0u;
				runPuckSequence(4u, m9Hb, m9Woke, m9Valid);
				Assert::IsTrue(m9Hb, L"Q4 luma heartbeat must fire on cadence in Dormant");
				Assert::IsTrue(m9Woke, L"Q4 luma heartbeat must wake Dormant on P2-invisible 3 px puck");
				Assert::IsTrue(m9Valid >= 2u, L"Once woken by Q4 heartbeat, Stage A+B must track the 3 px puck as Valid");
			}
		}

		// =========================================================================
		// M9 Deliverable 3 + 4(c): P8 Player-Touching-Ball Split, Spinning Polarity
		// Flip Survival, 44 px Near Ball NVOF Gate, and Camera-Pan Epipolar Parallax
		// + Template Continuity Rejection (all with Same-Input Negative Controls).
		// =========================================================================
		TEST_METHOD(M9StageBP8SplitSpinningPolarityLargeNearBallAndEpipolarParallax)
		{
			const double kStepDt = 1.0 / 60.0;

			// -----------------------------------------------------------------
			// A. P8 Player-Touching-Ball Split (NVOF Discontinuity + Border Recovery)
			//    + Same-Input Negative Control (Swallowed Without Split)
			// -----------------------------------------------------------------
			{
				const int hw = 960;
				const int hh = 540;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const int gw = 120;
				const int gh = 68;
				const size_t gn = static_cast<size_t>(gw) * static_cast<size_t>(gh);
				const std::vector<float> bg(n, 0.30f);
				std::vector<float> cur = bg;

				// 4x4 P8 Object player (16 blocks = 4096 px^2 > 824.5 px^2) at blocks bx=30..33, by=20..23
				// moving slowly right (+2, 0), touched on right edge by 2x1 Object ball cluster (512 px^2 < 824.5 px^2)
				// at bx=34..35, by=21 moving fast (+22, -14)!
				std::vector<uint8_t> labels(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
				std::vector<float> p7Rx(gn, 0.0f);
				std::vector<float> p7Ry(gn, 0.0f);
				for (int by = 20; by <= 23; ++by)
				{
					for (int bx = 30; bx <= 33; ++bx)
					{
						const size_t gi = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
						labels[gi] = static_cast<uint8_t>(CameraModel::Label::Object);
						p7Rx[gi] = 2.0f;
						p7Ry[gi] = 0.0f;
					}
				}
				for (int bx = 34; bx <= 35; ++bx)
				{
					const size_t gi = static_cast<size_t>(21 * gw + bx);
					labels[gi] = static_cast<uint8_t>(CameraModel::Label::Object);
					p7Rx[gi] = 22.0f;
					p7Ry[gi] = -14.0f;
				}
				// Stamp bright ball at block (34, 21) center = (552, 344) src px -> working (276, 172), r = 6 src px (3 working).
				for (int y = 169; y <= 175; ++y)
				{
					for (int x = 273; x <= 279; ++x)
					{
						const float dx = static_cast<float>(x) - 276.0f;
						const float dy = static_cast<float>(y) - 172.0f;
						if (dx * dx + dy * dy <= 9.0f)
							cur[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.85f;
					}
				}

				ResidualInput rin;
				rin.lumaPrev = bg.data();
				rin.lumaCur = cur.data();
				rin.lumaNext = bg.data();
				rin.width = hw;
				rin.height = hh;
				rin.sourceScale = 2.0f;
				rin.camPrevToCur = IdentityHomography();
				rin.camCurToNext = IdentityHomography();
				rin.camPrevUsable = true;
				rin.camNextUsable = true;
				rin.uniformGrainSigma = 0.005;
				rin.blockLabels = labels.data();
				rin.guardGridW = gw;
				rin.guardGridH = gh;
				rin.guardBlockSrcPx = 16.0;
				rin.p7BlockResX = p7Rx.data();
				rin.p7BlockResY = p7Ry.data();
				rin.p7BlockLabels = labels.data();
				rin.p7GridW = gw;
				rin.p7GridH = gh;
				rin.p7BlockSrcPx = 16.0;
				rin.p7AbsThresholdPx = 2.0f;
				rin.p7RelThreshold = 0.10f;

				ResidualWorkspace ws;
				Config negCfg;
				negCfg.enabled = true;
				negCfg.enableChromaResidual = false;
				negCfg.enableP8NvofSplit = false;
				ResidualOutput negOut;
				Assert::IsTrue(DetectFastObjectBlobs(negCfg, rin, ws, negOut));
				Assert::AreEqual(0u, negOut.blobCount,
					L"Negative control: without P8 NVOF split, player-touching ball is swallowed by P8 large-object mask");

				Config m9Cfg = negCfg;
				m9Cfg.enableP8NvofSplit = true;
				ResidualOutput m9Out;
				Assert::IsTrue(DetectFastObjectBlobs(m9Cfg, rin, ws, m9Out));
				Assert::AreEqual(1u, m9Out.blobCount, L"M9 P8 NVOF split must recover the ball leaving the player");
				Assert::IsTrue(m9Out.blobs[0].recoveredFromP8Split && m9Out.p8SplitRecoveries >= 1u);
				Assert::IsTrue(std::hypot(m9Out.blobs[0].cx - 553.0, m9Out.blobs[0].cy - 345.0) < 2.0);

				// H6: 1-block high-SNR outer-border recovery on 4x4 player (NO P7 flow!):
				// recovers >= 6-sigma compact border ball while suppressing 4.8-sigma border limb AND interior body!
				std::vector<uint8_t> playerOnlyLabels(gn, static_cast<uint8_t>(CameraModel::Label::Camera));
				for (int by = 20; by <= 23; ++by)
					for (int bx = 30; bx <= 33; ++bx)
						playerOnlyLabels[static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx)] =
							static_cast<uint8_t>(CameraModel::Label::Object);
				std::vector<float> borderCur = bg;
				// High-SNR compact ball on outer border block (33, 21) -> src (536, 344) -> working (268, 172), r=3 working:
				for (int y = 169; y <= 175; ++y)
					for (int x = 265; x <= 271; ++x)
						if ((x - 268) * (x - 268) + (y - 172) * (y - 172) <= 9)
							borderCur[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.85f;
				// Weak 4.8-sigma 2x2 limb artifact on outer border block (30, 21) -> working (242..243, 170..171)
				// (4.8 / 1.5 = 3.2 < 4.0 seed AND cell matched-filter 4*3.2/4 = 3.2 < 4.0 -> suppressed by kLargeObjBorderVarMul!):
				const float limbDelta = static_cast<float>(4.8 * kSqrt2 * 0.005);
				for (int y = 170; y <= 171; ++y)
					for (int x = 242; x <= 243; ++x)
						borderCur[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.30f + limbDelta;
				// Bright spot inside interior block (31, 21) -> working (252, 172) -> stays hard-masked!
				for (int y = 170; y <= 174; ++y)
					for (int x = 250; x <= 254; ++x)
						borderCur[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.90f;
				// High-SNR compact 4x4 jersey/shoulder patch on outer border block (31, 23) directly abutting
				// hard-masked interior block (31, 22) at y=183 -> MUST be rejected as interior-truncated player body!
				for (int y = 184; y <= 187; ++y)
					for (int x = 250; x <= 253; ++x)
						borderCur[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.85f;

				ResidualInput borderIn = rin;
				borderIn.lumaCur = borderCur.data();
				borderIn.blockLabels = playerOnlyLabels.data();
				borderIn.p7BlockResX = nullptr;
				borderIn.p7BlockResY = nullptr;
				borderIn.p7BlockLabels = nullptr;
				borderIn.p7GridW = 0;
				borderIn.p7GridH = 0;
				ResidualOutput borderNegOut, borderM9Out;
				Assert::IsTrue(DetectFastObjectBlobs(negCfg, borderIn, ws, borderNegOut));
				Assert::AreEqual(0u, borderNegOut.blobCount,
					L"Negative control: without border recovery, high-SNR ball on player outer block is swallowed");
				Assert::IsTrue(DetectFastObjectBlobs(m9Cfg, borderIn, ws, borderM9Out));
				Assert::AreEqual(1u, borderM9Out.blobCount,
					L"M9 1-block border recovery must recover ONLY the >= 6-sigma outer-border ball (suppressing 4.8-sigma limb & interior)");
				Assert::IsTrue(borderM9Out.blobs[0].recoveredFromP8Split && borderM9Out.p8SplitRecoveries >= 1u);
				Assert::IsTrue(std::hypot(borderM9Out.blobs[0].cx - 537.0, borderM9Out.blobs[0].cy - 345.0) < 2.0);
			}

			// -----------------------------------------------------------------
			// B. Spinning Patterned Ball Polarity Flips (Confirmed Survives;
			//    Unconfirmed Still Vetoed; Hard-Veto Negative Control Drops Lock)
			// -----------------------------------------------------------------
			{
				const int hw = 480;
				const int hh = 270;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const std::vector<float> bg(n, 0.50f);
				// Polarity pattern across frames 0..10: + + + + + - + - + + +
				const float signs[11] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, 1.0f };
				std::vector<std::vector<float>> frames(11, bg);
				for (int f = 0; f < 11; ++f)
				{
					const float cxH = 80.0f + 10.0f * static_cast<float>(f); // 20 src px/step
					const float cyH = 135.0f;
					for (int y = 131; y <= 139; ++y)
					{
						for (int x = static_cast<int>(cxH) - 4; x <= static_cast<int>(cxH) + 4; ++x)
						{
							const float dx = static_cast<float>(x) - cxH;
							const float dy = static_cast<float>(y) - cyH;
							if (dx * dx + dy * dy <= 9.0f)
								frames[static_cast<size_t>(f)][static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] =
									0.50f + 0.35f * signs[f];
						}
					}
				}

				auto runSpinning = [&](bool allowRelax, uint32_t& outValidAcrossFlips, bool& outSameId, bool& outSawFlipFlag)
				{
					Config cfg;
					cfg.enabled = true;
					cfg.enableMaskedRefine = false;
					cfg.enableChromaResidual = false;
					cfg.enableDormantScheduler = false;
					cfg.enableConfirmedPolarityRelax = allowRelax;

					auto trkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& trk = *trkPtr;
					uint32_t lockedId = 0u;
					outValidAcrossFlips = 0u;
					outSameId = true;
					outSawFlipFlag = false;
					for (int f = 1; f + 1 < 11; ++f)
					{
						TrackerFrameInput tfi;
						tfi.frameIndex = static_cast<uint64_t>(f);
						tfi.timestampSec = static_cast<double>(f) * kStepDt;
						tfi.dtFromPrevSec = kStepDt;
						tfi.residual.lumaPrev = frames[static_cast<size_t>(f - 1)].data();
						tfi.residual.lumaCur = frames[static_cast<size_t>(f)].data();
						tfi.residual.lumaNext = frames[static_cast<size_t>(f + 1)].data();
						tfi.residual.width = hw;
						tfi.residual.height = hh;
						tfi.residual.sourceScale = 2.0f;
						tfi.residual.camPrevToCur = IdentityHomography();
						tfi.residual.camCurToNext = IdentityHomography();
						tfi.residual.camPrevUsable = true;
						tfi.residual.camNextUsable = true;
						tfi.residual.uniformGrainSigma = 0.005;
						Assert::IsTrue(trk.PushFrame(cfg, tfi, nullptr));

						if (f >= 4)
						{
							FastObjectTrackSet ts;
							if (trk.ResolveAt(cfg, static_cast<uint64_t>(f - 1), nullptr, ts) && ts.diag.validTracks == 1u)
							{
								const FastObjectTrack& t = ts.tracks[0];
								if (lockedId == 0u)
									lockedId = t.id;
								else if (t.id != lockedId)
									outSameId = false;
								if (f - 1 >= 5 && f - 1 <= 8)
									++outValidAcrossFlips;
								if ((t.flags & TrackFlags::kPolarityFlipSurvived) != 0u)
									outSawFlipFlag = true;
							}
						}
					}
				};

				uint32_t negValid = 0u, m9Valid = 0u;
				bool negSameId = false, m9SameId = false;
				bool negFlipFlag = false, m9FlipFlag = false;
				runSpinning(false, negValid, negSameId, negFlipFlag);
				runSpinning(true, m9Valid, m9SameId, m9FlipFlag);
				Assert::IsTrue(negValid < 4u,
					L"Negative control: hard same-polarity veto on confirmed tracks breaks lock on spinning polarity flips");
				Assert::AreEqual(4u, m9Valid,
					L"M9 relaxed confirmed polarity gate must keep Valid lock across every alternating panel flip");
				Assert::IsTrue(m9SameId, L"Confirmed spinning ball must keep its exact trackId across polarity flips");
				Assert::IsTrue(m9FlipFlag, L"Confirmed spinning ball must surface TrackFlags::kPolarityFlipSurvived");

				// H6 explicit guardrail: unconfirmed track flipping polarity every frame MUST remain hard-vetoed!
				{
					Config unconfCfg;
					unconfCfg.enabled = true;
					unconfCfg.enableMaskedRefine = false;
					unconfCfg.enableChromaResidual = false;
					unconfCfg.enableDormantScheduler = false;
					unconfCfg.enableConfirmedPolarityRelax = true;

					const float altSigns[6] = { 1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 1.0f };
					std::vector<std::vector<float>> altFrames(6, bg);
					for (int f = 0; f < 6; ++f)
					{
						const float cxH = 80.0f + 10.0f * static_cast<float>(f);
						for (int y = 131; y <= 139; ++y)
							for (int x = static_cast<int>(cxH) - 4; x <= static_cast<int>(cxH) + 4; ++x)
								if ((x - static_cast<int>(cxH)) * (x - static_cast<int>(cxH)) + (y - 135) * (y - 135) <= 9)
									altFrames[static_cast<size_t>(f)][static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] =
										0.50f + 0.35f * altSigns[f];
					}
					auto unconfTrkPtr = std::make_unique<FastObjectTracker>();
					FastObjectTracker& unconfTrk = *unconfTrkPtr;
					uint32_t unconfValid = 0u;
					for (int f = 1; f + 1 < 6; ++f)
					{
						TrackerFrameInput tfi;
						tfi.frameIndex = static_cast<uint64_t>(f);
						tfi.timestampSec = static_cast<double>(f) * kStepDt;
						tfi.dtFromPrevSec = kStepDt;
						tfi.residual.lumaPrev = altFrames[static_cast<size_t>(f - 1)].data();
						tfi.residual.lumaCur = altFrames[static_cast<size_t>(f)].data();
						tfi.residual.lumaNext = altFrames[static_cast<size_t>(f + 1)].data();
						tfi.residual.width = hw;
						tfi.residual.height = hh;
						tfi.residual.sourceScale = 2.0f;
						tfi.residual.camPrevToCur = IdentityHomography();
						tfi.residual.camCurToNext = IdentityHomography();
						tfi.residual.camPrevUsable = true;
						tfi.residual.camNextUsable = true;
						tfi.residual.uniformGrainSigma = 0.005;
						Assert::IsTrue(unconfTrk.PushFrame(unconfCfg, tfi, nullptr));
						if (f >= 2)
						{
							FastObjectTrackSet ts;
							if (unconfTrk.ResolveAt(unconfCfg, static_cast<uint64_t>(f - 1), nullptr, ts))
								unconfValid += ts.diag.validTracks;
						}
					}
					Assert::AreEqual(0u, unconfValid,
						L"Unconfirmed polarity flips must remain strictly vetoed even with enableConfirmedPolarityRelax=true");
				}
			}

			// -----------------------------------------------------------------
			// C. Full Size Domain: 44 px Near Ball with Circularity + P2 NVOF Gate
			//    + Same-Input Negative Controls (Gate Off, Missing NVOF, Irregular Torso)
			// -----------------------------------------------------------------
			{
				const int hw = 960;
				const int hh = 540;
				const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
				const int p7W = 120;
				const int p7H = 68;
				const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
				const std::vector<float> bg(n, 0.25f);

				auto renderNearBall = [&](float cxH, float cyH, float rxH, float ryH) -> std::vector<float>
				{
					std::vector<float> img = bg;
					const int x0 = std::max(0, static_cast<int>(std::floor(cxH - rxH - 1.0f)));
					const int x1 = std::min(hw - 1, static_cast<int>(std::ceil(cxH + rxH + 1.0f)));
					const int y0 = std::max(0, static_cast<int>(std::floor(cyH - ryH - 1.0f)));
					const int y1 = std::min(hh - 1, static_cast<int>(std::ceil(cyH + ryH + 1.0f)));
					for (int y = y0; y <= y1; ++y)
					{
						for (int x = x0; x <= x1; ++x)
						{
							const float nx = (static_cast<float>(x) - cxH) / rxH;
							const float ny = (static_cast<float>(y) - cyH) / ryH;
							if (nx * nx + ny * ny <= 1.0f)
								img[static_cast<size_t>(y) * static_cast<size_t>(hw) + static_cast<size_t>(x)] = 0.85f;
						}
					}
					return img;
				};

				// 44 src px diameter circular ball (r = 22 src px -> 11 working samples; exceeds 3% of 1080 = 32.4 px!).
				std::vector<std::vector<float>> ballFrames(7);
				for (int f = 0; f < 7; ++f)
					ballFrames[static_cast<size_t>(f)] = renderNearBall(140.0f + 26.0f * static_cast<float>(f), 270.0f, 11.0f, 11.0f);
				// Irregular 44x120 px torso shape at frame 2 for shape-gate negative control:
				const std::vector<float> torsoCur = renderNearBall(192.0f, 270.0f, 11.0f, 30.0f);

				std::vector<float> zeroP7(p7N, 0.0f);
				auto buildNvofForCenter = [&](float srcCx, float srcCy, float vxSrc) -> std::vector<float>
				{
					std::vector<float> rx(p7N, 0.0f);
					const int bx0 = std::max(0, static_cast<int>(std::floor((srcCx - 28.0f) / 16.0f)));
					const int bx1 = std::min(p7W - 1, static_cast<int>(std::ceil((srcCx + 28.0f) / 16.0f)));
					const int by0 = std::max(0, static_cast<int>(std::floor((srcCy - 28.0f) / 16.0f)));
					const int by1 = std::min(p7H - 1, static_cast<int>(std::ceil((srcCy + 28.0f) / 16.0f)));
					for (int by = by0; by <= by1; ++by)
						for (int bx = bx0; bx <= bx1; ++bx)
							rx[static_cast<size_t>(by) * static_cast<size_t>(p7W) + static_cast<size_t>(bx)] = vxSrc;
					return rx;
				};

				const std::vector<float> nvofF2 = buildNvofForCenter(384.0f, 540.0f, 52.0f);
				ResidualInput nearIn;
				nearIn.lumaPrev = ballFrames[1].data();
				nearIn.lumaCur = ballFrames[2].data();
				nearIn.lumaNext = ballFrames[3].data();
				nearIn.width = hw;
				nearIn.height = hh;
				nearIn.sourceScale = 2.0f;
				nearIn.camPrevToCur = IdentityHomography();
				nearIn.camCurToNext = IdentityHomography();
				nearIn.camPrevUsable = true;
				nearIn.camNextUsable = true;
				nearIn.uniformGrainSigma = 0.005;
				nearIn.p7BlockResX = nvofF2.data();
				nearIn.p7BlockResY = zeroP7.data();
				nearIn.p7GridW = p7W;
				nearIn.p7GridH = p7H;
				nearIn.p7BlockSrcPx = 16.0;
				nearIn.p7AbsThresholdPx = 2.0f;

				ResidualWorkspace ws;
				Config cfgOff;
				cfgOff.enabled = true;
				cfgOff.enableChromaResidual = false;
				cfgOff.enableLargeBallNvofGate = false;
				ResidualOutput outOff;
				Assert::IsTrue(DetectFastObjectBlobs(cfgOff, nearIn, ws, outOff));
				Assert::AreEqual(0u, outOff.blobCount,
					L"Negative control 1: disabling large-ball NVOF gate hard-drops the 44 px near ball");

				Config cfgOn = cfgOff;
				cfgOn.enableLargeBallNvofGate = true;
				cfgOn.enableMaskedRefine = false;
				cfgOn.enableDormantScheduler = false;

				ResidualInput noNvofIn = nearIn;
				noNvofIn.p7BlockResX = zeroP7.data();
				ResidualOutput outNoNvof;
				Assert::IsTrue(DetectFastObjectBlobs(cfgOn, noNvofIn, ws, outNoNvof));
				Assert::AreEqual(0u, outNoNvof.blobCount,
					L"Negative control 2: 44 px blob without P2 NVOF support must be rejected");

				ResidualInput torsoIn = nearIn;
				torsoIn.lumaCur = torsoCur.data();
				ResidualOutput outTorso;
				Assert::IsTrue(DetectFastObjectBlobs(cfgOn, torsoIn, ws, outTorso));
				Assert::AreEqual(0u, outTorso.blobCount,
					L"Negative control 3: irregular 44x120 px torso shape must be rejected despite NVOF support");

				// Full end-to-end Stage A + Stage B tracking of the 44 px near ball with NVOF support!
				auto nearTrackerPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& nearTracker = *nearTrackerPtr;
				uint32_t validNear = 0u;
				bool sawLargeFlag = false;
				for (int f = 1; f + 1 < 7; ++f)
				{
					const float srcCx = (140.0f + 26.0f * static_cast<float>(f)) * 2.0f;
					const std::vector<float> rxF = buildNvofForCenter(srcCx, 540.0f, 52.0f);
					TrackerFrameInput tfi;
					tfi.frameIndex = static_cast<uint64_t>(f);
					tfi.timestampSec = static_cast<double>(f) * kStepDt;
					tfi.dtFromPrevSec = kStepDt;
					tfi.residual = nearIn;
					tfi.residual.lumaPrev = ballFrames[static_cast<size_t>(f - 1)].data();
					tfi.residual.lumaCur = ballFrames[static_cast<size_t>(f)].data();
					tfi.residual.lumaNext = ballFrames[static_cast<size_t>(f + 1)].data();
					tfi.residual.p7BlockResX = rxF.data();
					ResidualOutput stA;
					Assert::IsTrue(nearTracker.PushFrame(cfgOn, tfi, &stA));
					Assert::AreEqual(1u, stA.blobCount, L"M9 circularity+NVOF gate must detect 44 px near ball");
					Assert::IsTrue(stA.blobs[0].largeNearBallGated && stA.largeBallNvofAccepted == 1u);
					if (f >= 4)
					{
						FastObjectTrackSet ts;
						if (nearTracker.ResolveAt(cfgOn, static_cast<uint64_t>(f - 1), nullptr, ts) && ts.diag.validTracks == 1u)
						{
							++validNear;
							if ((ts.tracks[0].flags & TrackFlags::kLargeNearBall) != 0u)
								sawLargeFlag = true;
						}
					}
				}
				Assert::IsTrue(validNear >= 2u, L"44 px near ball with NVOF support must lock Valid in Stage B");
				Assert::IsTrue(sawLargeFlag, L"44 px near ball must carry TrackFlags::kLargeNearBall");
			}

			// -----------------------------------------------------------------
			// D. Camera-Pan Epipolar Parallax Rejection + Template Continuity Check
			//    (Both with Same-Input Negative Controls)
			// -----------------------------------------------------------------
			{
				CameraModel::Rect pic;
				pic.left = 0; pic.top = 0; pic.right = 1920; pic.bottom = 1080;
				CameraModel::Params panCam = IdentityHomography();
				panCam.h[2] = -24.0; // Pitch plane moves -24 px/step (camera pans right at +24 px/step)

				auto runParallax = [&](bool enableFilter, uint32_t& outBallValid, uint32_t& outCrowdValid, uint32_t& outRejected)
				{
					Config cfg;
					cfg.enabled = true;
					cfg.enableEpipolarParallaxFilter = enableFilter;
					cfg.enableAssociationTemplateCheck = false;
					auto trajPtr = std::make_unique<TrajectoryTracker>();
					TrajectoryTracker& traj = *trajPtr;
					outBallValid = 0u;
					outCrowdValid = 0u;
					outRejected = 0u;

					for (int f = 0; f < 7; ++f)
					{
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = static_cast<double>(f) * kStepDt;
						obs.dtFromPrevSec = kStepDt;
						obs.camPrevToCur = panCam;
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.5;
						obs.picture = pic;
						obs.valid = true;
						obs.blobCount = 2u;

						// Blob 0: Distant crowd/hoarding behind pitch plane moving only -12 px/step in raw image
						// -> in stabilized pitch plane, drifts +12 px/step strictly along -v_cam (0.5 * |v_cam|, vPerp = 0)!
						BlobCandidate& crowd = obs.blobs[0];
						crowd.cx = static_cast<float>(900.0 - 12.0 * static_cast<double>(f));
						crowd.cy = 240.0f;
						crowd.radiusPx = 5.0f;
						crowd.areaHalfPx = 20.0f;
						crowd.flux = 6.0f;
						crowd.lumaIntSnr = 20.0f;
						crowd.peakSnr = 12.0f;
						crowd.intSnr = 20.0f;
						crowd.polarity = 1;
						crowd.samplePitchPx = 2.0f;

						// Blob 1: Real flying ball with diagonal velocity (+18, -10) stabilized -> (-6, -10) raw image!
						BlobCandidate& ball = obs.blobs[1];
						ball.cx = static_cast<float>(500.0 - 6.0 * static_cast<double>(f));
						ball.cy = static_cast<float>(720.0 - 10.0 * static_cast<double>(f));
						ball.radiusPx = 5.0f;
						ball.areaHalfPx = 20.0f;
						ball.flux = 6.0f;
						ball.lumaIntSnr = 20.0f;
						ball.peakSnr = 12.0f;
						ball.intSnr = 20.0f;
						ball.polarity = 1;
						ball.samplePitchPx = 2.0f;

						traj.PushFrame(cfg, obs);
						if (f >= 4)
						{
							FastObjectTrackSet ts;
							ts.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
							if (traj.ResolveAt(cfg, static_cast<uint64_t>(f - 1), ts))
							{
								outRejected += ts.diag.epipolarParallaxRejected;
								for (uint32_t ti = 0u; ti < ts.count; ++ti)
								{
									if (ts.tracks[ti].state != ValidityState::Valid)
										continue;
									if (ts.tracks[ti].cy < 400.0f)
										++outCrowdValid;
									else
										++outBallValid;
								}
							}
						}
					}
				};

				uint32_t negBall = 0u, negCrowd = 0u, negRej = 0u;
				uint32_t m9Ball = 0u, m9Crowd = 0u, m9Rej = 0u;
				runParallax(false, negBall, negCrowd, negRej);
				runParallax(true, m9Ball, m9Crowd, m9Rej);
				Assert::IsTrue(negCrowd >= 2u,
					L"Negative control: disabling epipolar parallax filter locks falsely on slow crowd drift along -v_cam");
				Assert::AreEqual(0u, m9Crowd,
					L"M9 epipolar parallax filter must reject slow crowd/hoarding drift along -v_cam");
				Assert::IsTrue(m9Rej > 0u, L"Epipolar parallax rejection counter must be visibly non-zero");
				Assert::IsTrue(m9Ball >= 2u, L"Real flying ball must remain Valid under camera pan");

				// Association Template Continuity Check (Same-Polarity Same-Flux Inverted Texture Impostor):
				const int tw = 960;
				const int th = 160;
				const size_t tn = static_cast<size_t>(tw) * static_cast<size_t>(th);
				auto renderStripedPatch = [&](float cx, float cy, bool topBright) -> std::vector<float>
				{
					std::vector<float> img(tn, 0.30f);
					for (int y = static_cast<int>(cy) - 7; y <= static_cast<int>(cy) + 7; ++y)
					{
						for (int x = static_cast<int>(cx) - 7; x <= static_cast<int>(cx) + 7; ++x)
						{
							if (x < 0 || x >= tw || y < 0 || y >= th)
								continue;
							const float dx = static_cast<float>(x) - cx;
							const float dy = static_cast<float>(y) - cy;
							if (dx * dx + dy * dy <= 49.0f)
							{
								const bool hi = topBright ? (dy < 0.0f) : (dy >= 0.0f);
								img[static_cast<size_t>(y) * static_cast<size_t>(tw) + static_cast<size_t>(x)] =
									hi ? 0.85f : 0.35f; // Mean +0.30 above bg -> identical +1 polarity & flux!
							}
						}
					}
					return img;
				};

				const std::vector<float> p0 = renderStripedPatch(60.0f, 60.0f, true);
				const std::vector<float> p1Mismatch = renderStripedPatch(80.0f, 60.0f, false);
				const std::vector<float> p2Mismatch = renderStripedPatch(100.0f, 60.0f, true);
				const std::vector<float> p3Mismatch = renderStripedPatch(120.0f, 60.0f, false);
				const std::vector<float> p1Match = renderStripedPatch(80.0f, 60.0f, true);
				const std::vector<float> p2Match = renderStripedPatch(100.0f, 60.0f, true);
				const std::vector<float> p3Match = renderStripedPatch(120.0f, 60.0f, true);
				CameraModel::Rect tPic;
				tPic.left = 0; tPic.top = 0; tPic.right = tw; tPic.bottom = th;

				auto makeTplObs = [&](uint64_t idx, float cx, const std::vector<float>& prevImg, const std::vector<float>& curImg)
				{
					FrameObservation o;
					o.frameIndex = idx;
					o.timestampSec = static_cast<double>(idx) * kStepDt;
					o.dtFromPrevSec = kStepDt;
					o.camPrevToCur = IdentityHomography();
					o.camPrevUsable = true;
					o.camSigmaPx = 0.2;
					o.picture = tPic;
					o.valid = true;
					o.blobCount = 1u;
					BlobCandidate& b = o.blobs[0];
					b.cx = cx; b.cy = 60.0f; b.radiusPx = 7.0f; b.areaHalfPx = 40.0f;
					b.flux = 10.0f; b.lumaIntSnr = 25.0f; b.peakSnr = 15.0f; b.intSnr = 25.0f;
					b.polarity = 1; b.samplePitchPx = 1.0f;
					o.assocLumaPrev = prevImg.data();
					o.assocLumaCur = curImg.data();
					o.assocLumaW = tw; o.assocLumaH = th; o.assocLumaScale = 1.0f;
					return o;
				};

				// Mismatched alternating-texture impostor sequence:
				// Negative control (disabled template check) falsely locks Valid; M9 rejects it cleanly to 0 Valid!
				Config tplOff;
				tplOff.enabled = true;
				tplOff.enableAssociationTemplateCheck = false;
				auto tOffPtr = std::make_unique<TrajectoryTracker>();
				TrajectoryTracker& tOff = *tOffPtr;
				tOff.PushFrame(tplOff, makeTplObs(0u, 60.0f, p0, p0));
				tOff.PushFrame(tplOff, makeTplObs(1u, 80.0f, p0, p1Mismatch));
				tOff.PushFrame(tplOff, makeTplObs(2u, 100.0f, p1Mismatch, p2Mismatch));
				tOff.PushFrame(tplOff, makeTplObs(3u, 120.0f, p2Mismatch, p3Mismatch));
				FastObjectTrackSet tsOff;
				tsOff.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(tOff.ResolveAt(tplOff, 2u, tsOff));
				Assert::AreEqual(1u, tsOff.diag.validTracks,
					L"Negative control: disabled template continuity falsely locks Valid on inverted-texture impostor");

				Config tplOn = tplOff;
				tplOn.enableAssociationTemplateCheck = true;
				auto tOnPtr = std::make_unique<TrajectoryTracker>();
				TrajectoryTracker& tOn = *tOnPtr;
				tOn.PushFrame(tplOn, makeTplObs(0u, 60.0f, p0, p0));
				tOn.PushFrame(tplOn, makeTplObs(1u, 80.0f, p0, p1Mismatch));
				const uint32_t rejOnStep1 = tOn.LastTemplateRejected();
				tOn.PushFrame(tplOn, makeTplObs(2u, 100.0f, p1Mismatch, p2Mismatch));
				tOn.PushFrame(tplOn, makeTplObs(3u, 120.0f, p2Mismatch, p3Mismatch));
				FastObjectTrackSet tsOn;
				tsOn.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				tOn.ResolveAt(tplOn, 2u, tsOn);
				Assert::IsTrue(rejOnStep1 >= 1u,
					L"M9 template continuity must reject inverted-texture clutter impostor on unconfirmed track");
				Assert::AreEqual(0u, tsOn.diag.validTracks,
					L"M9 template continuity must produce 0 Valid locks on alternating inverted-texture impostors");

				// Matching textured ball confirms cleanly with TrackFlags::kTemplateVerified!
				auto tMatchPtr = std::make_unique<TrajectoryTracker>();
				TrajectoryTracker& tMatch = *tMatchPtr;
				tMatch.PushFrame(tplOn, makeTplObs(0u, 60.0f, p0, p0));
				tMatch.PushFrame(tplOn, makeTplObs(1u, 80.0f, p0, p1Match));
				tMatch.PushFrame(tplOn, makeTplObs(2u, 100.0f, p1Match, p2Match));
				tMatch.PushFrame(tplOn, makeTplObs(3u, 120.0f, p2Match, p3Match));
				FastObjectTrackSet tsMatch;
				tsMatch.Clear(SchedulerMode::ActiveT1, AbstainReason::None);
				Assert::IsTrue(tMatch.ResolveAt(tplOn, 2u, tsMatch));
				Assert::AreEqual(1u, tsMatch.diag.validTracks, L"Matching textured ball must lock Valid");
				Assert::IsTrue((tsMatch.tracks[0].flags & TrackFlags::kTemplateVerified) != 0u,
					L"Matching textured ball must set TrackFlags::kTemplateVerified");
			}
		}

		// =========================================================================
		// M9 Deliverable 3: Off-Render-Thread Async Stage B Worker Parity & Clean RAII
		// =========================================================================
		TEST_METHOD(M9OffRenderThreadStageBAsyncWorkerParityAndNonBlockingHandoff)
		{
			const double kSeqRate = 60.0;
			const SynthSequence seq = MakeSoccerParabolicLobScene(kSeqRate, 12);
			Config cfg;
			cfg.enabled = true;
			cfg.enableMaskedRefine = false;
			cfg.enableDormantScheduler = false;

			auto syncTrackerPtr = std::make_unique<FastObjectTracker>();
			FastObjectTracker& syncTracker = *syncTrackerPtr;
			auto workerPtr = std::make_unique<FastObjectAsyncWorker>();
			FastObjectAsyncWorker& worker = *workerPtr;
			Assert::IsFalse(worker.IsRunning());
			worker.Start();
			Assert::IsTrue(worker.IsRunning());
			Assert::IsTrue(worker.WorkerThreadId() != std::this_thread::get_id(),
				L"Async Stage B worker must execute on a dedicated background thread");

			ResidualWorkspace ws;
			std::vector<FastObjectTrackSet> syncResults;
			uint64_t submitted = 0u;
			for (int fi = 1; fi + 1 < static_cast<int>(seq.frames.size()); ++fi)
			{
				const TrackerFrameInput tfi = BuildTrackerFrameInput(seq, fi, true);
				ResidualOutput stageA;
				const bool okA = DetectFastObjectBlobs(cfg, tfi.residual, ws, stageA);
				Assert::IsTrue(okA);

				// Synchronous baseline via PushPreExtractedBlobs (zero pixel pointers in Stage B!):
				TrackerFrameInput metaOnly = tfi;
				metaOnly.residual.lumaPrev = nullptr;
				metaOnly.residual.lumaCur = nullptr;
				metaOnly.residual.lumaNext = nullptr;
				metaOnly.residual.cbPrev = metaOnly.residual.cbCur = metaOnly.residual.cbNext = nullptr;
				metaOnly.residual.crPrev = metaOnly.residual.crCur = metaOnly.residual.crNext = nullptr;
				metaOnly.residual.grainVarMap = nullptr;
				metaOnly.residual.uniformGrainSigma = 0.0;
				Assert::IsTrue(syncTracker.PushPreExtractedBlobs(cfg, metaOnly, stageA, okA, 0u, nullptr));

				FastObjectTrackSet syncTs;
				if (fi >= 2)
				{
					syncTracker.ResolveAt(cfg, tfi.frameIndex - 1u, nullptr, syncTs);
					syncResults.push_back(syncTs);
				}

				AsyncStageBJob job;
				job.cfg = cfg;
				job.frameIndex = tfi.frameIndex;
				job.timestampSec = tfi.timestampSec;
				job.dtFromPrevSec = tfi.dtFromPrevSec;
				job.resyncGeneration = tfi.resyncGeneration;
				job.pairVectorsValid = tfi.pairVectorsValid;
				job.repeatOfPrevious = tfi.repeatOfPrevious;
				job.camPrevToCur = tfi.residual.camPrevToCur;
				job.camCurToNext = tfi.residual.camCurToNext;
				job.camPrevUsable = tfi.residual.camPrevUsable;
				job.camNextUsable = tfi.residual.camNextUsable;
				job.camSigmaPx = tfi.residual.camSigmaPx;
				job.picture = tfi.residual.picture;
				job.sceneDiscontinuity = tfi.residual.sceneDiscontinuity;
				job.causalTwoBack = tfi.residual.causalTwoBack;
				job.hasSharedNoise = true;
				job.stageA = stageA;
				job.stageAOk = okA;
				job.doResolve = (fi >= 2);
				job.resolveTargetFrameIndex = (fi >= 2) ? (tfi.frameIndex - 1u) : tfi.frameIndex;

				Assert::IsTrue(worker.SubmitStageBJob(job), L"Non-blocking submit must succeed under queue capacity");
				++submitted;
				// Drain periodically so queue capacity (8) is never saturated in normal streaming.
				if ((submitted % 4u) == 0u)
					worker.Flush();
			}

			worker.Flush();
			Assert::AreEqual(submitted, worker.CompletedJobs(), L"Worker must complete every submitted Stage B job");
			Assert::AreEqual(0u, worker.QueueDrops(), L"Zero queue drops under normal streaming cadence");

			uint32_t validMatches = 0u;
			for (const FastObjectTrackSet& syncTs : syncResults)
			{
				FastObjectTrackSet asyncTs;
				Assert::IsTrue(worker.TryGetResolvedTrackSet(syncTs.frameIndex, asyncTs),
					L"Resolved track set must be retrievable non-blockingly by frameIndex");
				Assert::AreEqual(syncTs.count, asyncTs.count);
				Assert::AreEqual(syncTs.diag.validTracks, asyncTs.diag.validTracks);
				if (syncTs.diag.validTracks == 1u)
				{
					Assert::AreEqual(syncTs.tracks[0].id, asyncTs.tracks[0].id);
					Assert::AreEqual(syncTs.tracks[0].cx, asyncTs.tracks[0].cx, 0.0f);
					Assert::AreEqual(syncTs.tracks[0].cy, asyncTs.tracks[0].cy, 0.0f);
					Assert::AreEqual(syncTs.tracks[0].vx, asyncTs.tracks[0].vx, 0.0f);
					Assert::AreEqual(syncTs.tracks[0].vy, asyncTs.tracks[0].vy, 0.0f);
					++validMatches;
				}
			}
			Assert::IsTrue(validMatches >= 4u, L"Async Stage B worker must match synchronous Stage B tracks bit-for-bit");

			FastObjectTrackSet latestTs;
			Assert::IsTrue(worker.TryGetLatestTrackSet(latestTs));
			Assert::AreEqual(0u, latestTs.diag.asyncQueueDrops);

			// H3 Negative Control: missing shared noise (hasSharedNoise = false) must abstain with NoSharedNoise!
			{
				worker.ResetScene();
				worker.Flush();
				AsyncStageBJob noNoiseJob;
				noNoiseJob.cfg = cfg;
				noNoiseJob.cfg.evaluationNoiseStandIn = false;
				noNoiseJob.frameIndex = 100u;
				noNoiseJob.timestampSec = 100.0 / kSeqRate;
				noNoiseJob.dtFromPrevSec = 1.0 / kSeqRate;
				noNoiseJob.camPrevToCur = IdentityHomography();
				noNoiseJob.camCurToNext = IdentityHomography();
				noNoiseJob.camPrevUsable = true;
				noNoiseJob.camNextUsable = true;
				noNoiseJob.picture.right = 1920;
				noNoiseJob.picture.bottom = 1080;
				noNoiseJob.hasSharedNoise = false;
				noNoiseJob.stageA.blobCount = 1u;
				noNoiseJob.stageA.blobs[0].cx = 400.0f;
				noNoiseJob.stageA.blobs[0].cy = 300.0f;
				noNoiseJob.stageA.blobs[0].radiusPx = 6.0f;
				noNoiseJob.stageA.blobs[0].peakSnr = 12.0f;
				noNoiseJob.stageA.blobs[0].polarity = 1;
				noNoiseJob.stageAOk = true;
				noNoiseJob.doResolve = true;
				noNoiseJob.resolveTargetFrameIndex = 100u;
				Assert::IsTrue(worker.SubmitStageBJob(noNoiseJob));
				worker.Flush();
				FastObjectTrackSet abstainTs;
				Assert::IsTrue(worker.TryGetResolvedTrackSet(100u, abstainTs));
				Assert::IsTrue((abstainTs.abstainReason & AbstainReason::NoSharedNoise) != 0u,
					L"H3: async Stage B worker must enforce U1 AbstainReason::NoSharedNoise when hasSharedNoise=false");
				Assert::AreEqual(0u, abstainTs.count);
			}

			// H6 + Rule 4 Negative Control: bounded queue saturation (kQueueCapacity = 8) visibly drops & counts
			// asyncQueueDrops without blocking, AND Stop() -> Start() discards abandoned queued jobs cleanly (M4)!
			{
				worker.ResetSession();
				worker.Flush();
				AsyncStageBJob heavyJob;
				heavyJob.cfg = cfg;
				heavyJob.dtFromPrevSec = 1.0 / kSeqRate;
				heavyJob.camPrevToCur = IdentityHomography();
				heavyJob.camCurToNext = IdentityHomography();
				heavyJob.camPrevUsable = true;
				heavyJob.camNextUsable = true;
				heavyJob.picture.right = 1920;
				heavyJob.picture.bottom = 1080;
				heavyJob.hasSharedNoise = true;
				heavyJob.stageAOk = true;
				heavyJob.doResolve = true;
				heavyJob.stageA.blobCount = kMaxBlobs;
				for (uint32_t bi = 0u; bi < kMaxBlobs; ++bi)
				{
					BlobCandidate& b = heavyJob.stageA.blobs[bi];
					b.cx = 80.0f + static_cast<float>(bi % 8u) * 200.0f;
					b.cy = 100.0f + static_cast<float>(bi / 8u) * 220.0f;
					b.radiusPx = 5.0f;
					b.areaHalfPx = 20.0f;
					b.flux = 6.0f;
					b.lumaIntSnr = 18.0f;
					b.peakSnr = 10.0f;
					b.intSnr = 18.0f;
					b.polarity = 1;
					b.samplePitchPx = 2.0f;
				}

				// Publish 1 initial job so TryGetLatestTrackSet is unconditionally populated before saturation burst.
				heavyJob.frameIndex = 199u;
				heavyJob.timestampSec = 199.0 / kSeqRate;
				heavyJob.resolveTargetFrameIndex = 199u;
				Assert::IsTrue(worker.SubmitStageBJob(heavyJob));
				worker.Flush();
				const uint64_t baselineCompleted = worker.CompletedJobs();

				bool sawQueueFullReject = false;
				for (uint64_t j = 0u; j < 256u; ++j)
				{
					heavyJob.frameIndex = 200u + j;
					heavyJob.timestampSec = static_cast<double>(200u + j) / kSeqRate;
					heavyJob.resolveTargetFrameIndex = 200u + j;
					for (uint32_t bi = 0u; bi < kMaxBlobs; ++bi)
						heavyJob.stageA.blobs[bi].cx += 3.0f;
					if (!worker.SubmitStageBJob(heavyJob))
						sawQueueFullReject = true;
				}
				// Wait for at least 1 saturated job to finish (bounded deadline), then Stop() directly under saturation load!
				const auto satDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
				while (worker.CompletedJobs() <= baselineCompleted)
				{
					Assert::IsTrue(std::chrono::steady_clock::now() < satDeadline,
						L"Timed out waiting for async Stage B worker to complete a saturated job");
					std::this_thread::yield();
				}
				worker.Stop();
				Assert::IsFalse(worker.IsRunning());
				Assert::IsTrue(sawQueueFullReject && worker.QueueDrops() > 0u,
					L"H6/Rule 4: saturating bounded 8-slot async queue must return false and visibly increment QueueDrops()");
				const uint64_t completedAtStop = worker.CompletedJobs();
				FastObjectTrackSet satTs;
				Assert::IsTrue(worker.TryGetLatestTrackSet(satTs),
					L"M-Test: published TrackSet must unconditionally expose diag.asyncQueueDrops after saturation");
				Assert::IsTrue(satTs.diag.asyncQueueDrops > 0u);
				Assert::AreEqual(worker.QueueDrops(), satTs.diag.asyncQueueDrops);

				// M4: restarting after Stop() must NOT execute abandoned pre-Stop queued jobs!
				worker.Start();
				worker.Flush();
				Assert::AreEqual(completedAtStop, worker.CompletedJobs(),
					L"M4: Stop() must clear abandoned queued jobs so Start() begins with an empty queue");
				worker.Stop();
				Assert::IsFalse(worker.IsRunning());
			}

			AsyncStageBJob afterStop;
			Assert::IsFalse(worker.SubmitStageBJob(afterStop), L"Stopped worker must refuse submissions cleanly");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Batch3AsyncWorkerPreResetForcesFullFrameAndDormantQ4P7Wake)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Batch3AsyncWorkerPreResetForcesFullFrameAndDormantQ4P7Wake)
		{
			const int hw = 480;
			const int hh = 270;
			const int p7W = (hw * 2) / 16;
			const int p7H = (hh * 2) / 16;
			const size_t n = static_cast<size_t>(hw) * static_cast<size_t>(hh);
			const size_t p7N = static_cast<size_t>(p7W) * static_cast<size_t>(p7H);
			const double dt = 1.0 / 60.0;
			const std::vector<float> bg(n, 0.30f);
			const std::vector<float> zeroP7(p7N, 0.0f);

			auto makeTfi = [&](uint64_t fIdx, const float* lumaCur, const float* rx, const float* ry, uint64_t gen = 1u) {
				TrackerFrameInput tfi;
				tfi.frameIndex = fIdx;
				tfi.timestampSec = static_cast<double>(fIdx) * dt;
				tfi.dtFromPrevSec = dt;
				tfi.resyncGeneration = gen;
				tfi.pairVectorsValid = true;
				tfi.residual.lumaPrev = bg.data();
				tfi.residual.lumaCur = lumaCur;
				tfi.residual.lumaNext = bg.data();
				tfi.residual.width = hw;
				tfi.residual.height = hh;
				tfi.residual.sourceScale = 2.0f;
				tfi.residual.camPrevToCur = IdentityHomography();
				tfi.residual.camCurToNext = IdentityHomography();
				tfi.residual.camPrevUsable = true;
				tfi.residual.camNextUsable = true;
				tfi.residual.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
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

			// Part A (HIGH-3 / FO-15): FastObjectAsyncWorker::ConfigureGpuInput must refuse ActiveTileOnly and
			// ScoutP7OnlyNoGpu whenever an un-drained queued job carries sceneDiscontinuity, !pairVectorsValid,
			// dtFromPrevSec <= 0, resyncGeneration mismatch, or ResetScene() is pending.
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableDormantScheduler = true;
				cfg.dormantIdleFrames = 2u;
				cfg.dormantHeartbeatFrames = 8u;
				cfg.enableTileOnlyActiveGpu = true;
				cfg.activeTileCap = 16u;
				cfg.enableChromaResidual = false;
				cfg.enableMaskedRefine = true;

				auto u16PlaneA = std::make_shared<std::vector<uint16_t>>(n, static_cast<uint16_t>(19660u));
				auto u16PlaneB = std::make_shared<std::vector<uint16_t>>(n, static_cast<uint16_t>(19660u));
				for (size_t i = 0; i < n; ++i)
				{
					(*u16PlaneA)[i] = static_cast<uint16_t>(19660u + ((i * 2654435761u) & 511u));
					(*u16PlaneB)[i] = (*u16PlaneA)[i];
				}

				auto makeBallJob = [&](uint64_t f, bool heavyRefine) {
					AsyncStageBJob job;
					job.cfg = cfg;
					job.frameIndex = f;
					job.timestampSec = static_cast<double>(f) * dt;
					job.dtFromPrevSec = dt;
					job.resyncGeneration = 1u;
					job.pairVectorsValid = true;
					job.camPrevToCur = IdentityHomography();
					job.camCurToNext = IdentityHomography();
					job.camPrevUsable = true;
					job.camNextUsable = true;
					job.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
					job.width = hw;
					job.height = hh;
					job.sourceScale = 2.0f;
					job.hasSharedNoise = true;
					job.stageAOk = true;
					job.stageA.blobCount = heavyRefine ? kMaxBlobs : 1u;
					BlobCandidate& b0 = job.stageA.blobs[0];
					b0.cx = 160.0f + 20.0f * static_cast<float>(f % 20u);
					b0.cy = 240.0f;
					b0.radiusPx = 6.0f;
					b0.areaHalfPx = 28.0f;
					b0.flux = 8.0f;
					b0.peakSnr = 14.0f;
					b0.intSnr = 20.0f;
					b0.lumaIntSnr = 20.0f;
					b0.polarity = 1;
					b0.samplePitchPx = 2.0f;
					b0.maskBox = CameraModel::Rect{
						static_cast<int>(b0.cx - 8.0f), static_cast<int>(b0.cy - 8.0f),
						static_cast<int>(b0.cx + 8.0f), static_cast<int>(b0.cy + 8.0f) };
					if (heavyRefine)
					{
						for (uint32_t bi = 1u; bi < kMaxBlobs; ++bi)
						{
							BlobCandidate& bk = job.stageA.blobs[bi];
							bk = b0;
							bk.cx = 40.0f + static_cast<float>((bi * 29u) % 880u);
							bk.cy = 40.0f + static_cast<float>((bi * 53u) % 460u);
						}
						job.lumaPrevSeq = (f > 0u) ? (f - 1u) : 0u;
						job.lumaPrevU16 = u16PlaneA;
						job.lumaCurU16 = u16PlaneB;
					}
					job.doResolve = (f >= 1u);
					job.resolveTargetFrameIndex = (f >= 1u) ? (f - 1u) : 0u;
					return job;
				};

				FastObjectAsyncWorker worker;
				worker.Start();

				auto lockActiveTileOnlyState = [&]() {
					worker.ResetSession();
					worker.Flush();
					for (uint64_t f = 0; f < 5; ++f)
						Assert::IsTrue(worker.SubmitStageBJob(makeBallJob(f, false)));
					worker.Flush();

					GpuResidualInput ginBase;
					ginBase.width = hw; ginBase.height = hh; ginBase.sourceScale = 2.0f;
					GpuDispatchPlan planBase;
					const TrackerFrameInput baseIn = makeTfi(5u, bg.data(), zeroP7.data(), zeroP7.data(), 1u);
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::ActiveTileOnly),
						static_cast<int>(worker.ConfigureGpuInput(cfg, baseIn, ginBase, planBase)),
						L"Baseline: locked moving ball with 0 P7 outliers must plan ActiveTileOnly");
					Assert::IsNotNull(ginBase.activeTiles);
					Assert::IsTrue(ginBase.activeTileCount > 0u);
				};

				// (a) From ActiveTileOnly: test all 4 un-drained queued-job triggers + pending ResetScene().
				for (int trig = 0; trig < 5; ++trig)
				{
					lockActiveTileOnlyState();
					const uint64_t doneBefore = worker.CompletedJobs();
					// Enqueue 5 heavy Stage B/B.5 jobs to occupy workerThread_ so triggerJob stays queued/un-drained.
					for (uint64_t b = 0; b < 5; ++b)
						Assert::IsTrue(worker.SubmitStageBJob(makeBallJob(5u + b, true)));

					if (trig < 4)
					{
						AsyncStageBJob triggerJob = makeBallJob(10u, false);
						if (trig == 0) triggerJob.sceneDiscontinuity = true;
						else if (trig == 1) triggerJob.pairVectorsValid = false;
						else if (trig == 2) triggerJob.dtFromPrevSec = 0.0;
						else if (trig == 3) triggerJob.resyncGeneration = 2u;
						Assert::IsTrue(worker.SubmitStageBJob(triggerJob));
					}
					else
					{
						worker.ResetScene();
					}

					GpuActiveTile staleTile{};
					GpuResidualInput gin;
					gin.width = hw; gin.height = hh; gin.sourceScale = 2.0f;
					gin.activeTiles = &staleTile;
					gin.activeTileCount = 1u;
					gin.activeTileCap = 8u;
					gin.totalRequestedTiles = 1u;
					GpuDispatchPlan plan;
					const TrackerFrameInput queryIn = makeTfi(11u, bg.data(), zeroP7.data(), zeroP7.data(), 1u);
					const GpuDispatchAction act = worker.ConfigureGpuInput(cfg, queryIn, gin, plan);
					if (trig < 4)
					{
						Assert::IsTrue(worker.CompletedJobs() < doneBefore + 6u,
							L"Trigger job must still be queued or executing (un-drained) when ConfigureGpuInput is tested");
					}
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::ActiveFullFrame), static_cast<int>(act),
						L"HIGH-3/FO-15: un-drained reset/discontinuity/invalid-pair/dt<=0/resync trigger must override ActiveTileOnly to ActiveFullFrame");
					Assert::IsNull(gin.activeTiles, L"ActiveFullFrame override must clear gin.activeTiles");
					Assert::AreEqual(0u, gin.activeTileCount, L"ActiveFullFrame override must clear gin.activeTileCount");
				}

				// (b) From Dormant (ScoutP7OnlyNoGpu baseline): un-drained queued reset-trigger job upgrades to ActiveFullFrame.
				worker.ResetSession();
				worker.Flush();
				for (uint64_t f = 0; f < 3; ++f)
				{
					AsyncStageBJob qJob;
					qJob.cfg = cfg;
					qJob.frameIndex = f;
					qJob.timestampSec = static_cast<double>(f) * dt;
					qJob.dtFromPrevSec = dt;
					qJob.resyncGeneration = 1u;
					qJob.pairVectorsValid = true;
					qJob.camPrevToCur = IdentityHomography();
					qJob.camCurToNext = IdentityHomography();
					qJob.camPrevUsable = true;
					qJob.camNextUsable = true;
					qJob.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
					qJob.width = hw; qJob.height = hh; qJob.sourceScale = 2.0f;
					qJob.stageAOk = true;
					qJob.doResolve = true;
					qJob.resolveTargetFrameIndex = f;
					Assert::IsTrue(worker.SubmitStageBJob(qJob));
				}
				worker.Flush();

				{
					GpuResidualInput ginDorm;
					ginDorm.width = hw; ginDorm.height = hh; ginDorm.sourceScale = 2.0f;
					GpuDispatchPlan planDorm;
					const TrackerFrameInput dormIn = makeTfi(3u, bg.data(), zeroP7.data(), zeroP7.data(), 1u);
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::ScoutP7OnlyNoGpu),
						static_cast<int>(worker.ConfigureGpuInput(cfg, dormIn, ginDorm, planDorm)),
						L"Baseline: steady Dormant frame without pending reset must plan ScoutP7OnlyNoGpu");
				}

				auto heavyP7 = std::make_shared<CameraModel::BlockData>();
				heavyP7->gridW = 240;
				heavyP7->gridH = 135;
				heavyP7->blockSize = 16.0;
				heavyP7->resX.assign(240u * 135u, 0.0f);
				heavyP7->resY.assign(240u * 135u, 0.0f);

				const uint64_t dormDoneBefore = worker.CompletedJobs();
				for (uint64_t b = 0; b < 5; ++b)
				{
					AsyncStageBJob scoutJob;
					scoutJob.cfg = cfg;
					scoutJob.frameIndex = 3u + b;
					scoutJob.timestampSec = static_cast<double>(3u + b) * dt;
					scoutJob.dtFromPrevSec = dt;
					scoutJob.resyncGeneration = 1u;
					scoutJob.pairVectorsValid = true;
					scoutJob.camPrevToCur = IdentityHomography();
					scoutJob.camCurToNext = IdentityHomography();
					scoutJob.camPrevUsable = true;
					scoutJob.camNextUsable = true;
					scoutJob.picture = CameraModel::Rect{ 0, 0, 3840, 2160 };
					scoutJob.width = 1920; scoutJob.height = 1080; scoutJob.sourceScale = 2.0f;
					scoutJob.dormantP7ScoutNoGpu = true;
					scoutJob.p7Blocks = heavyP7;
					scoutJob.doResolve = true;
					scoutJob.resolveTargetFrameIndex = 3u + b;
					Assert::IsTrue(worker.SubmitStageBJob(scoutJob));
				}
				AsyncStageBJob dormCutJob;
				dormCutJob.cfg = cfg;
				dormCutJob.frameIndex = 8u;
				dormCutJob.timestampSec = 8.0 * dt;
				dormCutJob.dtFromPrevSec = dt;
				dormCutJob.resyncGeneration = 1u;
				dormCutJob.pairVectorsValid = true;
				dormCutJob.sceneDiscontinuity = true;
				dormCutJob.picture = CameraModel::Rect{ 0, 0, hw * 2, hh * 2 };
				dormCutJob.width = hw; dormCutJob.height = hh; dormCutJob.sourceScale = 2.0f;
				Assert::IsTrue(worker.SubmitStageBJob(dormCutJob));

				{
					GpuResidualInput gin;
					gin.width = hw; gin.height = hh; gin.sourceScale = 2.0f;
					gin.dormantCoarseMode = true;
					gin.forceLumaOnly = true;
					GpuDispatchPlan plan;
					const TrackerFrameInput cutQueryIn = makeTfi(9u, bg.data(), zeroP7.data(), zeroP7.data(), 1u);
					const GpuDispatchAction act = worker.ConfigureGpuInput(cfg, cutQueryIn, gin, plan);
					Assert::IsTrue(worker.CompletedJobs() < dormDoneBefore + 6u,
						L"Dormant cut job must still be un-drained when ConfigureGpuInput runs");
					Assert::AreEqual(static_cast<int>(GpuDispatchAction::ActiveFullFrame), static_cast<int>(act),
						L"HIGH-3/FO-15: un-drained Dormant reset-trigger job must upgrade ScoutP7OnlyNoGpu -> ActiveFullFrame");
					Assert::IsFalse(gin.dormantCoarseMode, L"ActiveFullFrame override must clear dormantCoarseMode");
					Assert::IsFalse(gin.forceLumaOnly, L"ActiveFullFrame override must clear forceLumaOnly");
				}
				worker.Stop();
			}

			// Part B (FO-01 / H4-B): PushFrameFromGpu in Dormant mode with dormantCoarse=true (Q4 heartbeat)
			// must still run P7 2-frame scout wake when P7 blocks are present, while rejecting 180-deg alternating clutter.
			{
				Config cfg;
				cfg.enabled = true;
				cfg.enableDormantScheduler = true;
				cfg.dormantIdleFrames = 2u;
				cfg.dormantHeartbeatFrames = 1u;
				cfg.enableChromaResidual = false;
				cfg.enableMaskedRefine = false;

				GpuReadbackResult emptyQ4;
				emptyQ4.Clear();
				emptyQ4.dormantCoarse = true;
				emptyQ4.cellCount = 0u;
				emptyQ4.totalActiveCells = 0u;
				emptyQ4.cellW = static_cast<uint32_t>((hw + 3) / 4);
				emptyQ4.cellH = static_cast<uint32_t>((hh + 3) / 4);

				std::vector<float> rxMove1(p7N, 0.0f), ryMove1(p7N, 0.0f);
				std::vector<float> rxMove2(p7N, 0.0f), ryMove2(p7N, 0.0f);
				rxMove1[static_cast<size_t>(10 * p7W + 12)] = 16.0f;
				rxMove2[static_cast<size_t>(10 * p7W + 13)] = 16.0f;

				auto trkPosPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trkPos = *trkPosPtr;
				for (uint64_t f = 0; f < 3; ++f)
					Assert::IsTrue(trkPos.PushFrame(cfg, makeTfi(f, bg.data(), zeroP7.data(), zeroP7.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trkPos.CurrentMode()));

				emptyQ4.frameIndex = 3u;
				Assert::IsTrue(trkPos.PushFrameFromGpu(cfg, makeTfi(3u, bg.data(), rxMove1.data(), ryMove1.data()), emptyQ4, 3u, nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trkPos.CurrentMode()),
					L"Single-frame P7 cluster must not wake Dormant on frame 1");
				emptyQ4.frameIndex = 4u;
				Assert::IsTrue(trkPos.PushFrameFromGpu(cfg, makeTfi(4u, bg.data(), rxMove2.data(), ryMove2.data()), emptyQ4, 4u, nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::ActiveT1), static_cast<int>(trkPos.CurrentMode()),
					L"FO-01/H4-B: consistent 2-frame P7 cluster during Q4 heartbeat must wake Dormant -> ActiveT1");
				FastObjectTrackSet wakeTs;
				Assert::IsTrue(trkPos.ResolveAt(cfg, 4u, nullptr, wakeTs));
				Assert::IsTrue(wakeTs.diag.dormantP7ScoutUsed,
					L"FO-01/H4-B: Q4 heartbeat P7 wake must record dormantP7ScoutUsed=true");

				// Same-input negative control: 180-deg alternating P7 clutter at the same location must stay Dormant.
				std::vector<float> rxAlt2(p7N, 0.0f), ryAlt2(p7N, 0.0f);
				rxAlt2[static_cast<size_t>(10 * p7W + 12)] = -16.0f;

				auto trkNegPtr = std::make_unique<FastObjectTracker>();
				FastObjectTracker& trkNeg = *trkNegPtr;
				for (uint64_t f = 0; f < 3; ++f)
					Assert::IsTrue(trkNeg.PushFrame(cfg, makeTfi(f, bg.data(), zeroP7.data(), zeroP7.data()), nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trkNeg.CurrentMode()));

				emptyQ4.frameIndex = 3u;
				Assert::IsTrue(trkNeg.PushFrameFromGpu(cfg, makeTfi(3u, bg.data(), rxMove1.data(), ryMove1.data()), emptyQ4, 3u, nullptr));
				emptyQ4.frameIndex = 4u;
				Assert::IsTrue(trkNeg.PushFrameFromGpu(cfg, makeTfi(4u, bg.data(), rxAlt2.data(), ryAlt2.data()), emptyQ4, 4u, nullptr));
				Assert::AreEqual(static_cast<int>(SchedulerMode::Dormant), static_cast<int>(trkNeg.CurrentMode()),
					L"Negative control: 180-deg alternating P7 clutter must NOT wake Dormant");
			}
		}

	};
}
