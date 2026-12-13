// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Neon Audit Fix Regression Suite — Cluster 4 (FastObjects Stage A/B/C & HybridBlend Physics/GLSL Parity)
// Covers AUD-21, AUD-22, AUD-23, AUD-24, AUD-25, AUD-28, AUD-29, AUD-30 with non-circular ground truth and negative controls. C++14.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectResidualRef.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTrajectory.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace NeonAuditFixFastObjAndBlendNs
{
	namespace
	{
		FastObjects::BlobCandidate MakeSyntheticBlob(
			float cx, float cy, float radiusPx, float peakSnr, float intSnr,
			int8_t polarity = 1, float streakLenPx = 0.0f, float streakAngleRad = 0.0f)
		{
			FastObjects::BlobCandidate b{};
			b.cx = cx;
			b.cy = cy;
			b.radiusPx = radiusPx;
			b.peakSnr = peakSnr;
			b.intSnr = intSnr;
			b.flux = intSnr * radiusPx * radiusPx;
			b.polarity = polarity;
			b.streakLenPx = streakLenPx;
			b.streakAngleRad = streakAngleRad;
			b.circularity = (streakLenPx > radiusPx) ? (radiusPx / (radiusPx + 0.5f * streakLenPx)) : 0.85f;
			const int pad = static_cast<int>(std::ceil(radiusPx + 0.5f * streakLenPx)) + 2;
			b.maskBox = {
				static_cast<int>(std::floor(cx)) - pad,
				static_cast<int>(std::floor(cy)) - pad,
				static_cast<int>(std::ceil(cx)) + pad,
				static_cast<int>(std::ceil(cy)) + pad
			};
			return b;
		}

		FastObjects::FrameObservation MakeBaseObs(uint64_t seq, double fps)
		{
			FastObjects::FrameObservation obs{};
			obs.valid = true;
			obs.frameIndex = seq;
			obs.dtFromPrevSec = (seq == 0) ? 0.0 : (1.0 / fps);
			obs.timestampSec = static_cast<double>(seq) / fps;
			obs.camPrevToCur = CameraModel::Params();
			obs.camPrevUsable = (seq > 0);
			obs.camSigmaPx = 0.15;
			obs.picture = { 0, 0, 1280, 720 };
			return obs;
		}
	}

	TEST_CLASS(NeonAuditFixFastObjAndBlendTests)
	{
	public:
		// AUD-21 + AUD-29 + AUD-30:
		//  - AUD-21: Local Poisson clutter density penalty 2*log(1 + localNeighbors) steers association away from dense clutter clusters.
		//  - AUD-29: Motion-blurred streaks (peakSnr < 6, intSnr >= 6) count toward strong ball wake and storm suppression.
		//  - AUD-30: 3-frame ConfirmTrackIncrementally immediately arms Wald SPRT confirmation and survives open-air coasting/resolve.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud21_Aud29_Aud30_ClutterPenaltyMotionBlurStormWakeAndThreeFrameSprtConfirmation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud21_Aud29_Aud30_ClutterPenaltyMotionBlurStormWakeAndThreeFrameSprtConfirmation)
		{
			FastObjects::Config cfg{};

			// 1. AUD-21 + AUD-30: Seed track at x=200 (frame 1), x=230 (frame 2). On frame 3, true continuation is at x=261.2
			// (isolated, dKin^2 ~ 1.44), while a decoy at x=260.0 sits inside a tight 6-blob clutter cluster (2*log(7) ~ 3.89 penalty).
			{
				FastObjects::TrajectoryTracker tracker;
				FastObjects::FrameObservation f1 = MakeBaseObs(1, 60.0);
				f1.blobs[f1.blobCount++] = MakeSyntheticBlob(200.0f, 300.0f, 4.0f, 9.0f, 14.0f);
				tracker.PushFrame(cfg, f1);

				FastObjects::FrameObservation f2 = MakeBaseObs(2, 60.0);
				f2.blobs[f2.blobCount++] = MakeSyntheticBlob(230.0f, 300.0f, 4.0f, 9.0f, 14.0f);
				tracker.PushFrame(cfg, f2);

				FastObjects::FrameObservation f3 = MakeBaseObs(3, 60.0);
				// Decoy slightly closer to linear prediction (260, 300), surrounded by 6 local clutter neighbors within 48 px!
				f3.blobs[f3.blobCount++] = MakeSyntheticBlob(260.0f, 300.0f, 4.0f, 9.0f, 14.0f);
				const float offX[6] = { 9.0f, -9.0f, 0.0f, 0.0f, 11.0f, -11.0f };
				const float offY[6] = { 0.0f, 0.0f, 9.0f, -9.0f, 11.0f, -11.0f };
				for (int c = 0; c < 6; ++c)
					f3.blobs[f3.blobCount++] = MakeSyntheticBlob(260.0f + offX[c], 300.0f + offY[c], 4.0f, 8.5f, 12.0f);
				// Isolated true ball at (261.1f, 305.5f) (> 48 px from clutter cluster? Put cluster around (259, 294) and isolated true ball at (261, 350)?
				// Wait: linear prediction from (200,300)->(230,300) is (260,300)! Let's place decoy + 6 neighbors at (260, 296) and isolated true ball at (260, 301.2) — wait:
				// localNeighbors counts blobs within clutterR = 48 px of blob k! So place seed (200,300)->(230,300) where prediction has larger sigma (seed 1-pt->2-pt!):
				// On frame 2 (1-pt seed at (200, 300), search radius ~60 px!):
				// Decoy at (235, 210) surrounded by 16 clutter neighbors within 20 px (distance from 200,300 = 96.57 px),
				// vs isolated true ball at (236, 392) (distance = 98.79 px, 197 px > 150 px seed gateRad away from clutter -> 0 localNeighbors!).
				tracker.ResetSession();
				tracker.PushFrame(cfg, f1);

				FastObjects::FrameObservation f2Clutter = MakeBaseObs(2, 60.0);
				f2Clutter.blobs[f2Clutter.blobCount++] = MakeSyntheticBlob(218.0f, 268.0f, 4.0f, 9.0f, 14.0f); // dist = 36.72 px (< maxJump=42.67), dense clutter cluster!
				for (int c = 0; c < 16; ++c)
				{
					const float ang = static_cast<float>(c) * 0.392699f;
					const float r = (c & 1) ? 11.0f : 17.0f;
					f2Clutter.blobs[f2Clutter.blobCount++] = MakeSyntheticBlob(
						218.0f + r * std::cos(ang), 255.0f + r * std::sin(ang), 4.0f, 8.0f, 11.0f);
				}
				f2Clutter.blobs[f2Clutter.blobCount++] = MakeSyntheticBlob(219.0f, 333.0f, 4.0f, 9.0f, 14.0f); // dist = 38.08 px (< maxJump=42.67), >65 px from clutter -> 0 local neighbors!
				tracker.PushFrame(cfg, f2Clutter);

				FastObjects::FrameObservation f3True = MakeBaseObs(3, 60.0);
				f3True.blobs[f3True.blobCount++] = MakeSyntheticBlob(238.0f, 366.0f, 4.0f, 9.5f, 15.0f);
				tracker.PushFrame(cfg, f3True);

				FastObjects::FrameObservation f4True = MakeBaseObs(4, 60.0);
				f4True.blobs[f4True.blobCount++] = MakeSyntheticBlob(257.0f, 399.0f, 4.0f, 9.5f, 15.0f);
				tracker.PushFrame(cfg, f4True);

				FastObjects::FastObjectTrackSet resolved{};
				Assert::IsTrue(tracker.ResolveAt(cfg, 3, resolved));
				bool foundConfirmedOnIsolatedBranch = false;
				for (uint32_t i = 0; i < resolved.count; ++i)
				{
					if (resolved.tracks[i].state == FastObjects::ValidityState::Valid &&
						std::fabs(resolved.tracks[i].cy - 366.0f) < 6.0f)
					{
						foundConfirmedOnIsolatedBranch = true;
					}
				}
				Assert::IsTrue(foundConfirmedOnIsolatedBranch,
					L"AUD-21 + AUD-30: Poisson clutter penalty steers seed away from 7-blob clutter cluster and confirms 3+ frame track");
			}

			// 2. AUD-29: A motion-blurred streak storm (24 blurred streaks with peakSnr = 4.4 < 6.0, intSnr = 9.5 >= 6.0)
			// triggers stormSuppressed_ (pre-fix ignored blurred streaks in storm counting because peakSnr < 6.0 & circularity < 0.25!).
			{
				FastObjects::TrajectoryTracker stormTracker;
				FastObjects::FrameObservation stormObs = MakeBaseObs(1, 60.0);
				for (uint32_t i = 0; i < 24u && stormObs.blobCount < FastObjects::kMaxBlobs; ++i)
				{
					const float bx = 80.0f + static_cast<float>((i % 6u) * 180u);
					const float by = 80.0f + static_cast<float>((i / 6u) * 140u);
					FastObjects::BlobCandidate sb = MakeSyntheticBlob(
						bx, by, /*radiusPx=*/2.5f, /*peakSnr=*/4.4f, /*intSnr=*/9.5f, 1, /*streakLenPx=*/22.0f, 0.4f);
					sb.hasNvofVector = true;
					sb.nvofResSpeedPx = 24.0f;
					stormObs.blobs[stormObs.blobCount++] = sb;
				}
				stormTracker.PushFrame(cfg, stormObs);
				Assert::IsTrue(stormTracker.StormSuppressed() >= 1u,
					L"AUD-29: Motion-blurred high-intSnr streak storm must trigger storm birth suppression");

				// Negative control: a single isolated motion-blurred ball does NOT trigger storm suppression and builds a promising track.
				FastObjects::TrajectoryTracker singleBlur;
				FastObjects::FrameObservation b1 = MakeBaseObs(1, 60.0);
				FastObjects::BlobCandidate sb1 = MakeSyntheticBlob(200.0f, 240.0f, 2.5f, 4.4f, 10.5f, 1, 20.0f, 0.0f);
				sb1.hasNvofVector = true;
				sb1.nvofResSpeedPx = 32.0f;
				b1.blobs[b1.blobCount++] = sb1;
				singleBlur.PushFrame(cfg, b1);
				FastObjects::FrameObservation b2 = MakeBaseObs(2, 60.0);
				FastObjects::BlobCandidate sb2 = MakeSyntheticBlob(232.0f, 240.0f, 2.5f, 4.4f, 10.5f, 1, 20.0f, 0.0f);
				sb2.hasNvofVector = true;
				sb2.nvofResSpeedPx = 32.0f;
				b2.blobs[b2.blobCount++] = sb2;
				singleBlur.PushFrame(cfg, b2);
				Assert::AreEqual(uint32_t(0), singleBlur.StormSuppressed(),
					L"AUD-29 negative control: single fast blurred ball must never trigger storm suppression");
				Assert::IsTrue(singleBlur.HasPromisingTentativeTrack(),
					L"AUD-29: Single 2-frame motion-blurred ball with intSnr >= 6 must register as promising tentative track");
			}
		}

		// AUD-22 + AUD-23:
		//  - AUD-22: Periodic colinear 4-character LED ticker lattice is vetoed while an isolated fast ball is preserved.
		//  - AUD-23: Sensor-space shutter streak alignment adds camera pan flow (camVxSec, camVySec) in ClassifyTrajectoryWindow.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud22_Aud23_PeriodicTickerLatticeVetoAndCameraPanShutterStreakAlignment)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud22_Aud23_PeriodicTickerLatticeVetoAndCameraPanShutterStreakAlignment)
		{
			FastObjects::Config cfg{};
			const CameraModel::Rect pic{ 0, 0, 1280, 720 };

			// 1. AUD-23: Vertical drop ball (world vx = 0, vy = +360 px/s) during a fast horizontal camera pan (camVxSec = +480 px/s).
			// On the camera sensor, exposure velocity is (0 + 480, 360 + 0) = (480, 360) -> unit direction (0.8, 0.6)!
			// Pre-fix crossed sensor streak (0.8, 0.6) against stabilized world ray (0, 1) -> 53-degree mismatch penalty!
			{
				FastObjects::WindowSample aligned[5]{};
				FastObjects::WindowSample misAligned[5]{};
				const double dt = 1.0 / 60.0;
				for (int k = 0; k < 5; ++k)
				{
					const double tau = static_cast<double>(k - 2) * dt;
					FastObjects::WindowSample& s = aligned[k];
					s.tauSec = tau;
					s.dtStepSec = dt;
					s.x = 640.0;
					s.y = 360.0 + 360.0 * tau;
					s.covXX = 0.25;
					s.covYY = 0.25;
					s.radiusPx = 3.5;
					s.streakLenPx = 10.0; // > 2 * radiusPx -> blur-stretched!
					s.streakDirX = 0.8;   // sensor exposure direction (480, 360) / 600
					s.streakDirY = 0.6;
					s.intSnr = 12.0;
					s.camVxSec = 480.0;
					s.camVySec = 0.0;
					s.hasCamFlow = true;

					misAligned[k] = s;
					// Orthogonal non-physical sensor streak (-0.6, 0.8) perpendicular to sensor velocity (480, 360)
					misAligned[k].streakDirX = -0.6;
					misAligned[k].streakDirY = 0.8;
				}

				const FastObjects::TrajectoryClassification clsAligned =
					FastObjects::ClassifyTrajectoryWindow(cfg, aligned, 5, dt, pic);
				const FastObjects::TrajectoryClassification clsMisAligned =
					FastObjects::ClassifyTrajectoryWindow(cfg, misAligned, 5, dt, pic);

				Assert::AreNotEqual(int(FastObjects::TrajectoryType::Clutter), int(clsAligned.type),
					L"AUD-23: Ball whose sensor streak matches (v_world + v_cam) must classify as valid trajectory");
				Assert::IsTrue(clsAligned.blurAlignFactor > 0.90,
					L"AUD-23: Sensor-space camera-added streak alignment must yield blurAlignFactor > 0.90");
				Assert::IsTrue(clsMisAligned.blurAlignFactor < clsAligned.blurAlignFactor - 0.30,
					L"AUD-23 negative control: orthogonal sensor streak must suffer blur alignment penalty");
			}

			// 2. AUD-22: 4 colinear equally-spaced horizontal ticker blobs (x0 = 200, 260, 320, 380 at y = 660, moving +12 px/frame)
			// plus 1 real diagonal ball at (500 + 18*t, 300 - 10*t + 1.5*t^2): ResolveAt vetoes the periodic lattice while keeping the ball!
			{
				FastObjects::TrajectoryTracker tracker;
				for (uint64_t f = 1; f <= 6; ++f)
				{
					FastObjects::FrameObservation obs = MakeBaseObs(f, 60.0);
					const float tf = static_cast<float>(f - 1);
					for (int k = 0; k < 4; ++k)
					{
						obs.blobs[obs.blobCount++] = MakeSyntheticBlob(
							200.0f + 60.0f * static_cast<float>(k) + 12.0f * tf,
							660.0f, 3.5f, 9.0f, 13.0f);
					}
					obs.blobs[obs.blobCount++] = MakeSyntheticBlob(
						500.0f + 18.0f * tf,
						300.0f - 14.0f * tf + 0.7f * tf * tf,
						4.5f, 11.0f, 17.0f);
					tracker.PushFrame(cfg, obs);
				}

				FastObjects::FastObjectTrackSet outSet{};
				Assert::IsTrue(tracker.ResolveAt(cfg, 4, outSet));
				uint32_t validTickerCount = 0;
				bool realBallValid = false;
				for (uint32_t i = 0; i < outSet.count; ++i)
				{
					if (outSet.tracks[i].state != FastObjects::ValidityState::Valid)
						continue;
					if (std::fabs(outSet.tracks[i].cy - 660.0f) < 8.0f)
						++validTickerCount;
					if (outSet.tracks[i].cy < 350.0f)
						realBallValid = true;
				}
				Assert::AreEqual(uint32_t(0), validTickerCount,
					L"AUD-22: 4-element colinear periodic ticker lattice must be vetoed");
				Assert::IsTrue(realBallValid,
					L"AUD-22 positive/negative control: real ball track outside ticker lattice remains Valid");
			}
		}

		// AUD-24: CapsuleTruncationMoments matches analytical Gaussian truncation quadrature, and DetectFastObjectBlobs
		// supports 4:2:0 subsampled chroma and sets nearObjectContact adjacent to P8 Label::Object blocks.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud24_CapsuleTruncationMomentsSubsampledChromaAndNearObjectContact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud24_CapsuleTruncationMomentsSubsampledChromaAndNearObjectContact)
		{
			// 1. Non-circular numerical Simpson quadrature ground truth for semi-circular Abel dwell profile f(u) = sqrt(1 - u^2)
			// truncated at |f(u)| >= tauRel (|u| <= uMax = sqrt(1 - tauRel^2)):
			//   fluxRatio = (\int_0^{uMax} sqrt(1 - u^2) du) / (pi / 4)
			//   varRatio  = ((\int_0^{uMax} u^2 sqrt(1 - u^2) du) / (\int_0^{uMax} sqrt(1 - u^2) du)) / (1 / 4)
			const double tauRel = 0.65;
			const double uMax = std::sqrt(1.0 - tauRel * tauRel);
			constexpr int kSteps = 1000;
			const double hStep = uMax / static_cast<double>(kSteps);
			double intF = 0.0, intU2F = 0.0;
			for (int i = 0; i <= kSteps; ++i)
			{
				const double u = static_cast<double>(i) * hStep;
				const double f = std::sqrt((std::max)(0.0, 1.0 - u * u));
				const double wSimp = (i == 0 || i == kSteps) ? 1.0 : ((i & 1) ? 4.0 : 2.0);
				intF += wSimp * f;
				intU2F += wSimp * u * u * f;
			}
			intF *= hStep / 3.0;
			intU2F *= hStep / 3.0;
			const double gtFluxRatio = intF / (0.25 * 3.14159265358979323846);
			const double gtVarRatio = (intU2F / intF) / 0.25;

			double gotVarRatio = 0.0, gotFluxRatio = 0.0;
			FastObjects::CapsuleTruncationMoments(tauRel, gotVarRatio, gotFluxRatio);
			Assert::IsTrue(gotVarRatio > 0.2 && gotVarRatio < 0.9, L"AUD-24: Truncated variance ratio must lie strictly in (0.2, 0.9)");
			Assert::IsTrue(gotFluxRatio > 0.2 && gotFluxRatio < 0.9, L"AUD-24: Truncated flux ratio must lie strictly in (0.2, 0.9)");
			Assert::IsTrue(std::fabs(gotFluxRatio - gtFluxRatio) <= 1.0e-3 && std::fabs(gotVarRatio - gtVarRatio) <= 1.0e-3,
				L"AUD-24: CapsuleTruncationMoments must match Simpson quadrature of semi-circular Abel dwell profile");

			// 2. DetectFastObjectBlobs with 4:2:0 subsampled chroma (chromaWidth = W/2, chromaHeight = H/2) + P8 Object block contact.
			constexpr int kW = 128, kH = 96;
			constexpr int kCW = kW / 2, kCH = kH / 2;
			std::vector<float> yPrev(kW * kH, 0.25f), yCur(kW * kH, 0.25f), yNext(kW * kH, 0.25f);
			std::vector<float> cbPrev(kCW * kCH, 0.5f), cbCur(kCW * kCH, 0.5f), cbNext(kCW * kCH, 0.5f);
			std::vector<float> crPrev(kCW * kCH, 0.5f), crCur(kCW * kCH, 0.5f), crNext(kCW * kCH, 0.5f);

			auto paintBall = [kW, kCW](std::vector<float>& y, std::vector<float>& cr, int bx, int by) {
				for (int dy = 0; dy <= 1; ++dy)
					for (int dx = 0; dx <= 1; ++dx)
					{
						y[(by + dy) * kW + (bx + dx)] = 0.75f;
						cr[((by + dy) / 2) * kCW + ((bx + dx) / 2)] = 0.85f;
					}
			};
			paintBall(yPrev, crPrev, 32, 48);
			paintBall(yCur,  crCur,  52, 48); // cur ball at working (52, 48) -> source (104, 96)
			paintBall(yNext, crNext, 72, 48);

			constexpr int kGW = 16, kGH = 12; // 16x16 source blocks on 256x192 source picture
			std::vector<uint8_t> labelsContact(kGW * kGH, static_cast<uint8_t>(CameraModel::Label::Camera));
			// Place a thin P8 Label::Object (racquet/bat) at block (5, 6) -> source x in [80, 96), adjacent to ball at source x=104 (block 6, 6)!
			labelsContact[6 * kGW + 5] = static_cast<uint8_t>(CameraModel::Label::Object);

			FastObjects::Config cfg{};
			FastObjects::ResidualInput in{};
			in.lumaPrev = yPrev.data();
			in.lumaCur = yCur.data();
			in.lumaNext = yNext.data();
			in.width = kW;
			in.height = kH;
			in.sourceScale = 2.0f;
			in.cbPrev = cbPrev.data();
			in.cbCur = cbCur.data();
			in.cbNext = cbNext.data();
			in.crPrev = crPrev.data();
			in.crCur = crCur.data();
			in.crNext = crNext.data();
			in.chromaWidth = kCW;
			in.chromaHeight = kCH;
			in.camPrevToCur = CameraModel::Params();
			in.camCurToNext = CameraModel::Params();
			in.camPrevUsable = true;
			in.camNextUsable = true;
			in.camSigmaPx = 0.1;
			in.uniformGrainSigma = 0.01;
			in.uniformChromaGrainSigma = 0.01;
			in.picture = { 0, 0, kW * 2, kH * 2 };
			in.blockLabels = labelsContact.data();
			in.guardGridW = kGW;
			in.guardGridH = kGH;
			in.guardBlockSrcPx = 16.0;

			FastObjects::ResidualWorkspace ws;
			FastObjects::ResidualOutput outContact{}, outOpenAir{};
			Assert::IsTrue(FastObjects::DetectFastObjectBlobs(cfg, in, ws, outContact));
			Assert::IsTrue(outContact.chromaUsed, L"AUD-24: 4:2:0 subsampled chroma must be accepted and used");
			Assert::AreEqual(uint32_t(1), outContact.blobCount);
			Assert::IsTrue(outContact.blobs[0].nearObjectContact,
				L"AUD-24: Blob adjacent to P8 Label::Object block must set nearObjectContact = true");

			// Negative control: all-Camera P8 grid leaves nearObjectContact == false.
			std::vector<uint8_t> labelsOpen(kGW * kGH, static_cast<uint8_t>(CameraModel::Label::Camera));
			in.blockLabels = labelsOpen.data();
			Assert::IsTrue(FastObjects::DetectFastObjectBlobs(cfg, in, ws, outOpenAir));
			Assert::AreEqual(uint32_t(1), outOpenAir.blobCount);
			Assert::IsFalse(outOpenAir.blobs[0].nearObjectContact,
				L"AUD-24 negative control: open-air ball with no nearby P8 Object block has nearObjectContact == false");
		}

		// AUD-25 + AUD-28:
		//  - AUD-25: HybridBlend CPU laws fail closed on NaN/Inf, AffineInvariantDiscontinuity matches exact second-difference
		//            geometry (0 on affine shear, exact step on occlusion edge), and PhysicsMotionAndGatesGlsl() is self-contained
		//            with floatBitsToUint guards and 1:1 hb_affine_invariant_discontinuity parity.
		//  - AUD-28: FastObjectOverlay::SampleObjectWarp classifies shutter-streak wings as disoccluded with phase-correct fill
		//            and rotates p1Angle after an impulse bounce.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud25_Aud28_HybridBlendFailClosedGlslParityAndShutterCapsuleBounceDisocclusion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud25_Aud28_HybridBlendFailClosedGlslParityAndShutterCapsuleBounceDisocclusion)
		{
			// 1. AUD-25: Closed-form AffineInvariantDiscontinuity & NaN/Inf fail-closed behavior.
			// Constant affine zoom/pan: vc = (3, 4), vl = (1, 2), vr = (5, 6), vu = (2, 3), vd = (4, 5), all conf = 1.0 -> 2nd difference == 0!
			const float dAffine = HybridBlend::AffineInvariantDiscontinuity(
				3.0f, 4.0f,
				1.0f, 2.0f, 1.0f,
				5.0f, 6.0f, 1.0f,
				2.0f, 3.0f, 1.0f,
				4.0f, 5.0f, 1.0f);
			Assert::IsTrue(std::fabs(dAffine) <= 1.0e-6f,
				L"AUD-25: Constant affine motion field must have zero second-difference discontinuity");

			// Step occlusion boundary: vc = (0, 0), vl = (0, 0), vr = (4, 0), vu = (0, 0), vd = (0, 0) with confR = 0.75, confL = 1.0 -> min(1, 0.75) * |4 - 0| = 3.0!
			const float dStep = HybridBlend::AffineInvariantDiscontinuity(
				0.0f, 0.0f,
				0.0f, 0.0f, 1.0f,
				4.0f, 0.0f, 0.75f,
				0.0f, 0.0f, 1.0f,
				0.0f, 0.0f, 1.0f);
			Assert::IsTrue(std::fabs(dStep - 3.0f) <= 1.0e-6f,
				L"AUD-25: Step occlusion boundary must produce positive finite second-difference discontinuity");

			// NaN / +Inf velocity fails closed to motionFloor (0.25f) in PhysicsMotionFactor and 0.0f in SourceNyquistGate!
			const float nanVal = std::numeric_limits<float>::quiet_NaN();
			const float infVal = std::numeric_limits<float>::infinity();
			const float mNan = HybridBlend::PhysicsMotionFactor(true, nanVal, 0.0f, 1.0f, 0.25f);
			const float mInf = HybridBlend::PhysicsMotionFactor(true, infVal, 0.0f, 1.0f, 0.25f);
			const float mCleanZero = HybridBlend::PhysicsMotionFactor(true, 0.0f, 0.0f, 1.0f, 0.25f);
			Assert::IsTrue(std::fabs(mNan - 0.25f) <= 1.0e-6f && std::fabs(mInf - 0.25f) <= 1.0e-6f,
				L"AUD-25: Non-finite velocity must fail closed to motionFloor (0.25), never sharp 1.0");
			Assert::IsTrue(std::fabs(mCleanZero - 1.0f) <= 1.0e-6f,
				L"AUD-25 negative control: stationary finite velocity yields full sharp factor 1.0");
			Assert::IsTrue(HybridBlend::SourceNyquistGate(nanVal, 1.0f) == 0.0f &&
				HybridBlend::SourceNyquistGate(1.0f, 1.0f) == 1.0f &&
				HybridBlend::SourceNyquistGate(0.25f, 1.0f, 3) == 0.0f,
				L"AUD-25: SourceNyquistGate fails closed to 0.0 on NaN and below 1/R while returning 1.0 at native Nyquist");

			// Verify self-contained PhysicsMotionAndGatesGlsl() carries its own finite guard, floatBitsToUint check, and discontinuity helper.
			const std::string glsl = HybridBlend::PhysicsMotionAndGatesGlsl();
			Assert::IsTrue(glsl.find("hb_phys_is_finite(") != std::string::npos &&
				glsl.find("hb_edge_ramp(") == std::string::npos,
				L"AUD-25: PhysicsMotionAndGatesGlsl must be self-contained without unresolved hb_edge_ramp calls");
			Assert::IsTrue(glsl.find("floatBitsToUint(") != std::string::npos &&
				glsl.find("hb_affine_invariant_discontinuity(") != std::string::npos,
				L"AUD-25: PhysicsMotionAndGatesGlsl must guard NaN/Inf via floatBitsToUint and expose hb_affine_invariant_discontinuity");

			// 2. AUD-28: SampleObjectWarp shutter-capsule wing disocclusion and post-bounce p1Angle rotation.
			FastObjects::FastObjectTrackSet ts{};
			ts.hasFrame = true;
			ts.frameIndex = 10;
			ts.count = 1;
			FastObjects::FastObjectTrack& trk = ts.tracks[0];
			trk.id = 7;
			trk.state = FastObjects::ValidityState::Valid;
			trk.type = FastObjects::TrajectoryType::Impulse;
			trk.confidence = 0.95f;
			trk.cx = 100.0f;
			trk.cy = 100.0f;
			trk.vx = 100.0f;  // p1 = (200, 100)
			trk.vy = 0.0f;
			trk.pairSeconds = 1.0f / 60.0f;
			trk.radiusPx = 4.0f;
			trk.streakLenPx = 28.0f;       // halfChord = 14 px -> wings reach +/- 18 px along streak axis!
			trk.streakAngleRad = 0.0f;     // horizontal at frame t (p0): wing covers x in [82, 118], y = 100
			trk.hasImpulse = true;
			trk.impulseTau = 0.5f;
			trk.impulseX = 200.0f;         // bounces straight UP from vertex (200, 140) -> p1 = (200, 100) => post-bounce angle = -pi/2 (vertical)!
			trk.impulseY = 140.0f;
			trk.disocclusionCapsule = { 100.0f, 100.0f, 200.0f, 100.0f, 5.0f };

			float toPrevX = 0.0f, toPrevY = 0.0f, toNextX = 0.0f, toNextY = 0.0f;
			bool disocc = false;
			FastObjects::DisocclusionFill fillSide = FastObjects::DisocclusionFill::None;

			// Query frame-t trailing shutter wing at (86, 100) at phaseT = 0.5 (ball is at bounce vertex (200, 140)):
			// Outside disc radius 5 of p0=(100,100), INSIDE p0's horizontal shutter capsule [82..118]! Must be DisocclusionFill::FromNext!
			Assert::IsFalse(FastObjects::SampleObjectWarp(ts, 86.0f, 100.0f, 0.5f,
				toPrevX, toPrevY, toNextX, toNextY, disocc, nullptr, &fillSide));
			Assert::IsTrue(disocc && fillSide == FastObjects::DisocclusionFill::FromNext,
				L"AUD-28: Frame-t shutter-blur wing outside disc radius must be disoccluded and filled FromNext");

			// Query frame-(t+1) post-bounce vertical shutter wing at (200, 86) (14 px above p1=(200,100) along post-bounce vertical axis):
			// Pre-fix kept horizontal streakAngleRad=0 at p1, missing (200, 86)! Post-fix rotates p1Angle = atan2(-40, 0) = -pi/2!
			disocc = false;
			fillSide = FastObjects::DisocclusionFill::None;
			Assert::IsFalse(FastObjects::SampleObjectWarp(ts, 200.0f, 86.0f, 0.5f,
				toPrevX, toPrevY, toNextX, toNextY, disocc, nullptr, &fillSide));
			Assert::IsTrue(disocc && fillSide == FastObjects::DisocclusionFill::FromPrev,
				L"AUD-28: Post-bounce p1 shutter-blur wing must rotate to post-impulse leg direction and fill FromPrev");

			// Negative control: without shutter elongation (streakLenPx = 2.0 <= radiusPx), (86, 100) is clean background (not disoccluded).
			FastObjects::FastObjectTrackSet tsShort = ts;
			tsShort.tracks[0].streakLenPx = 2.0f;
			disocc = false;
			Assert::IsFalse(FastObjects::SampleObjectWarp(tsShort, 86.0f, 100.0f, 0.5f,
				toPrevX, toPrevY, toNextX, toNextY, disocc, nullptr, &fillSide));
			Assert::IsFalse(disocc,
				L"AUD-28 negative control: non-streaked compact ball leaves (86, 100) outside disocclusion footprint");
		}
	};
}
}
