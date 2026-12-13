// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "CameraLinkTestSupport.h"
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefine.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefineGpu.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricVerdict.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		CameraModel::Params MakeTransParams(double dx, double dy)
		{
			CameraModel::Params p = CameraModel::IdentityParams(CameraModel::ModelType::Translation);
			p.h[2] = dx;
			p.h[5] = dy;
			return p;
		}

		CameraModel::CameraMotion MakeRecord(uint64_t seq, const CameraModel::Params& p, const CameraModel::Rect& pic,
			double dt = 1.0 / 24.0, double absThrPx = 0.75)
		{
			CameraModel::CameraMotion m;
			m.seq = seq;
			m.pairFrom = seq > 0 ? seq - 1 : 0;
			m.pairTo = seq;
			m.resyncGeneration = 1;
			m.rebaseGeneration = 1;
			m.valid = true;
			m.reason = CameraModel::Reason::Ok;
			m.confidence = 0.95;
			m.pairSeconds = dt;
			m.picture = pic;
			m.params = p;
			m.absThresholdPx = absThrPx;
			CameraModel::ToSimilarity(p, pic, dt, m.rates);
			return m;
		}

		double MaxPointErrorPx(const CameraModel::Params& a, const CameraModel::Params& b, const CameraModel::Rect& pic)
		{
			const double hw = 0.5 * pic.Width(), hh = 0.5 * pic.Height();
			const double xs[5] = { -hw, hw, -hw, hw, 0.0 };
			const double ys[5] = { -hh, -hh, hh, hh, 0.0 };
			double best = 0.0;
			for (int i = 0; i < 5; ++i)
			{
				double ax = 0.0, ay = 0.0, bx = 0.0, by = 0.0;
				CameraModel::Displacement(a, xs[i], ys[i], &ax, &ay);
				CameraModel::Displacement(b, xs[i], ys[i], &bx, &by);
				best = (std::max)(best, std::hypot(ax - bx, ay - by));
			}
			return best;
		}

		double SampleSmoothSynth(double x, double y)
		{
			return 115.0 + 42.0 * std::sin(0.085 * x + 0.031 * y) + 33.0 * std::cos(0.047 * x - 0.079 * y);
		}

		struct StubCameraLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return nullptr; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override { return nullptr; }
			bool FitEntryOf(uint64_t, std::shared_ptr<const CameraModel::CameraMotion>& rec) const override { rec.reset(); return false; }
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView&) override { return false; }
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }
		};

		struct StubLabelDevice : CameraLink::ILabelDevice
		{
			int produced = 0;
			bool Produce(const CameraModel::CameraMotion&, const CameraLink::FieldCopy*, CameraLink::LabelTarget) override
			{
				++produced;
				return true;
			}
			pl_tex TextureOf(CameraLink::LabelTarget t) const override
			{
				return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000 + (t.live ? 0x100 : 0) + t.index));
			}
		};
	}

	TEST_CLASS(GroupACameraGlobalModelAuditFixTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(M201_Rotation3DCompositionInvertScaleAndSingularityGuard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M201_Rotation3DCompositionInvertScaleAndSingularityGuard)
		{
			using namespace CameraModel;
			const Rect pic{ 0, 0, 1920, 1080 };
			const double diag = std::hypot(1920.0, 1080.0);

			// Enum ordinals must remain unchanged for CRD4 wire compatibility.
			Assert::AreEqual(0, static_cast<int>(ModelType::None));
			Assert::AreEqual(1, static_cast<int>(ModelType::Translation));
			Assert::AreEqual(2, static_cast<int>(ModelType::Rotation3D));
			Assert::AreEqual(3, static_cast<int>(ModelType::Similarity));
			Assert::AreEqual(4, static_cast<int>(ModelType::Affine));
			Assert::AreEqual(5, static_cast<int>(ModelType::Homography));

			Assert::AreEqual(static_cast<int>(ModelType::Rotation3D), static_cast<int>(PromoteComposedModelType(ModelType::None, ModelType::Rotation3D)));
			Assert::AreEqual(static_cast<int>(ModelType::Rotation3D), static_cast<int>(PromoteComposedModelType(ModelType::Rotation3D, ModelType::Rotation3D)));
			Assert::AreEqual(static_cast<int>(ModelType::Homography), static_cast<int>(PromoteComposedModelType(ModelType::Rotation3D, ModelType::Translation)));
			Assert::AreEqual(static_cast<int>(ModelType::Homography), static_cast<int>(PromoteComposedModelType(ModelType::Similarity, ModelType::Rotation3D)));
			Assert::AreEqual(static_cast<int>(ModelType::Homography), static_cast<int>(PromoteComposedModelType(ModelType::Rotation3D, ModelType::Affine)));
			Assert::AreEqual(static_cast<int>(ModelType::Similarity), static_cast<int>(PromoteComposedModelType(ModelType::Translation, ModelType::Similarity)));

			bool rotOk = false;
			const Params rot = ComposeRotation3D(0.015, -0.025, 0.01, diag, &rotOk);
			Assert::IsTrue(rotOk, L"forward-hemisphere Rotation3D valid");
			const Params sim = FromSimilarity({ 0.02 * 24.0, -0.01 * 24.0, 6.0 * 24.0, -3.0 * 24.0 }, 1.0 / 24.0);
			bool compOk = false;
			const Params comp = Compose(sim, rot, &compOk);
			Assert::IsTrue(compOk);
			Assert::AreEqual(static_cast<int>(ModelType::Homography), static_cast<int>(comp.type));
			Assert::IsTrue(std::fabs(comp.h[6]) > 1e-9 || std::fabs(comp.h[7]) > 1e-9, L"composed matrix carries projective bottom row");

			// Invert() normalizes h[8] == 1 whenever projective bottom-row terms exist, regardless of p.type.
			Params taggedSimWithPersp = comp;
			taggedSimWithPersp.type = ModelType::Similarity;
			bool invOk = false;
			const Params inv = Invert(taggedSimWithPersp, &invOk);
			Assert::IsTrue(invOk);
			Assert::AreEqual(1.0, inv.h[8], 1e-12, L"Invert normalizes projective h[8]");
			const Params roundTrip = Compose(taggedSimWithPersp, inv);
			Assert::IsTrue(MaxPointErrorPx(roundTrip, IdentityParams(ModelType::Homography), pic) < 1e-7, L"Invert round-trip identity");

			// ScaleMotion / TimeScale and ToSimilarity evaluate projective displacements rather than reading affine h[0], h[3] blindly.
			const Params halfScaled = TimeScale(taggedSimWithPersp, 0.5, pic);
			double fullDx = 0.0, fullDy = 0.0, halfDx = 0.0, halfDy = 0.0;
			Displacement(taggedSimWithPersp, 640.0, -360.0, &fullDx, &fullDy);
			Displacement(halfScaled, 640.0, -360.0, &halfDx, &halfDy);
			Assert::AreEqual(0.5 * fullDx, halfDx, 0.35);
			Assert::AreEqual(0.5 * fullDy, halfDy, 0.35);

			Params unnormSim = sim;
			for (int k = 0; k < 9; ++k) unnormSim.h[k] *= 2.5;
			const Params halfUnnorm = TimeScale(unnormSim, 0.5, pic);
			const Params halfClean = TimeScale(sim, 0.5, pic);
			Assert::IsTrue(MaxPointErrorPx(halfUnnorm, halfClean, pic) < 1e-6, L"unnormalized h[8]!=1 Similarity scaled without false zoom");

			SimilarityRates rotRates{}, cleanSimRates{}, unnormSimRates{};
			Assert::IsTrue(ToSimilarity(rot, pic, 1.0, rotRates));
			double sumDx = 0.0, sumDy = 0.0;
			const double px5[5] = { -960.0, 960.0, -960.0, 960.0, 0.0 }, py5[5] = { -540.0, -540.0, 540.0, 540.0, 0.0 };
			for (int i = 0; i < 5; ++i) { double dx = 0.0, dy = 0.0; Displacement(rot, px5[i], py5[i], &dx, &dy); sumDx += dx; sumDy += dy; }
			Assert::AreEqual(sumDx / 5.0, rotRates.tx, 0.5, L"ToSimilarity tracks projective mean pan X");
			Assert::AreEqual(sumDy / 5.0, rotRates.ty, 0.5, L"ToSimilarity tracks projective mean pan Y");
			Assert::IsTrue(ToSimilarity(sim, pic, 1.0 / 24.0, cleanSimRates) && ToSimilarity(unnormSim, pic, 1.0 / 24.0, unnormSimRates));
			Assert::AreEqual(cleanSimRates.logScale, unnormSimRates.logScale, 1e-9, L"ToSimilarity normalizes h[8]!=1 without false zoom");
			Assert::AreEqual(cleanSimRates.tx, unnormSimRates.tx, 1e-9);

			// Forward-hemisphere R[8] > 0.2 singularity guard in ComposeRotation3D and FitRotation3DWeighted.
			bool badOk = true;
			const Params flip = ComposeRotation3D(0.0, kPi, 0.0, diag, &badOk);
			Assert::IsFalse(badOk, L"180-deg flip rejected by ComposeRotation3D");
			Assert::IsTrue(MaxPointErrorPx(flip, IdentityParams(ModelType::Rotation3D), pic) < 1e-12);

			Sample goodSmp[4], badSmp[4];
			const double cx[4] = { -600.0, 600.0, -600.0, 600.0 }, cy[4] = { -340.0, -340.0, 340.0, 340.0 };
			for (int i = 0; i < 4; ++i)
			{
				double gx = 0.0, gy = 0.0;
				Displacement(rot, cx[i], cy[i], &gx, &gy);
				goodSmp[i] = { cx[i], cy[i], gx, gy, 1.0 };
				badSmp[i] = { cx[i], cy[i], 25000.0, 0.0, 1.0 };
			}
			Params fitGood, fitBad;
			Assert::IsTrue(FitRotation3DWeighted(goodSmp, 4, diag, 0.25, 1920.0, 1080.0, fitGood, nullptr));
			Assert::IsFalse(FitRotation3DWeighted(badSmp, 4, diag, 0.25, 1920.0, 1080.0, fitBad, nullptr));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M202_HardPanStopNotFlaggedAsLooSpikeBilateralHoldAndSmoothedRates)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M202_HardPanStopNotFlaggedAsLooSpikeBilateralHoldAndSmoothedRates)
		{
			using namespace CameraModel;
			using namespace CameraLink;
			const Rect pic{ 0, 0, 1920, 1080 };
			const double dt = 1.0 / 24.0;

			// 1. Hard pan stop {24, 24, 24, 0, 0, 0}: step boundary frames agree with one side and must NEVER be flagged as 1-frame LOO spikes.
			{
				CameraSmoother sm(2);
				const double dxs[6] = { 24.0, 24.0, 24.0, 0.0, 0.0, 0.0 };
				for (int i = 0; i < 6; ++i)
					sm.Push(std::make_shared<const CameraMotion>(MakeRecord(static_cast<uint64_t>(i + 1), MakeTransParams(dxs[i], 0.0), pic, dt, 0.75)));
				SmoothQueryResult q3, q4;
				Assert::IsTrue(sm.Query(3, q3) && sm.Query(4, q4));
				Assert::IsFalse(q3.looSpikeFlagged, L"last pan frame before hard stop is not an isolated spike");
				Assert::IsFalse(q4.looSpikeFlagged, L"first static frame after hard stop is not an isolated spike");
			}

			// In-test positive control: genuine two-sided 1-frame spike {24, 24, 64, 24, 24} MUST be flagged and replaced, with updated rates.
			{
				CameraSmoother sm(2);
				const double dxs[5] = { 24.0, 24.0, 64.0, 24.0, 24.0 };
				for (int i = 0; i < 5; ++i)
					sm.Push(std::make_shared<const CameraMotion>(MakeRecord(static_cast<uint64_t>(i + 1), MakeTransParams(dxs[i], 0.0), pic, dt, 0.75)));
				SmoothQueryResult qSpike;
				Assert::IsTrue(sm.Query(3, qSpike));
				Assert::IsTrue(qSpike.looSpikeFlagged, L"isolated two-sided spike is flagged");
				Assert::IsTrue(std::fabs(qSpike.record->smoothedParams.h[2] - 24.0) < 0.5, L"spike replaced by LOO prediction");
				Assert::AreEqual(qSpike.record->smoothedParams.h[2] / dt, qSpike.record->rates.tx, 1e-6, L"Query updates rates to match smoothedParams");
			}

			// 2. FixedLagSmoother bilateral step weighting holds static frame after hard pan stop while preserving smooth linear-phase pan.
			{
				FixedLagSmoother fls(2);
				const double stopDxs[5] = { 24.0, 24.0, 0.0, 0.0, 0.0 };
				for (int i = 0; i < 5; ++i)
					fls.Push(MakeRecord(static_cast<uint64_t>(i + 1), MakeTransParams(stopDxs[i], 0.0), pic, dt, 0.75));
				Params smStop;
				Assert::IsTrue(fls.Smoothed(3, smStop));
				Assert::IsTrue(std::fabs(smStop.h[2]) < 0.35, L"bilateral weighting prevents pan momentum smear into static frame");

				FixedLagSmoother flsRamp(2);
				const double rampDxs[5] = { 10.0, 12.0, 14.0, 16.0, 18.0 };
				for (int i = 0; i < 5; ++i)
					flsRamp.Push(MakeRecord(static_cast<uint64_t>(i + 1), MakeTransParams(rampDxs[i], 0.0), pic, dt, 0.75));
				Params smRamp;
				Assert::IsTrue(flsRamp.Smoothed(3, smRamp));
				Assert::AreEqual(14.0, smRamp.h[2], 1e-9, L"smooth pan preserves exact linear-phase triangular smoothing");
			}

			// 3. MakeP9OwnerFill serializes recomputed smoothed rates in CRD3/CRD4 POD.
			{
				VpSkeleton::SkeletonMemo memo;
				std::vector<std::vector<uint8_t>> pods(4);
				const double dxs[3] = { 10.0, 12.4, 10.0 };
				for (int i = 0; i < 3; ++i)
				{
					CameraMotion cm = MakeRecord(static_cast<uint64_t>(i + 1), MakeTransParams(dxs[i], 0.0), pic, dt, 1.5);
					pods[i + 1].resize(kRecordPodMaxBytes);
					const size_t n = EncodeRecordPod(cm, pods[i + 1].data(), pods[i + 1].size());
					Assert::IsTrue(n > 0, L"EncodeRecordPod ok");
					pods[i + 1].resize(n);
				}
				VpSkeleton::OwnerFill p7Fill;
				p7Fill.renderThreadOnly = false;
				p7Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.seq < 1 || req.seq > 3) return false;
					out.bytes = pods[static_cast<size_t>(req.seq)];
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), p7Fill) == VpSkeleton::SkeletonMemo::Registration::Registered);
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
					kP9OwnerUnit, MakeP9OwnerFill(1, nullptr)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				const VpSkeleton::AcquireResult ar = memo.Acquire(VpSkeleton::kP9CameraSmoothed, 2, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(ar.Ok(), L"Acquire P9 ok");
				CameraMotion dec;
				uint8_t effLead = 0;
				Assert::IsTrue(DecodeSmoothedPod(ar.cpu, ar.cpuBytes, dec, &effLead), L"DecodeSmoothedPod ok");
				Assert::IsTrue(dec.smoothed, L"dec.smoothed true");
				Assert::IsTrue(std::fabs(dec.smoothedParams.h[2] - 12.4) > 0.5, L"centre frame was genuinely smoothed");
				Assert::AreEqual(dec.smoothedParams.h[2] / dt, dec.rates.tx, 1e-6, L"P9 POD carries recomputed smoothed rates");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M203_FourCornerWeightedRefitMixedPromotionAndWrapArcUnwrapping)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M203_FourCornerWeightedRefitMixedPromotionAndWrapArcUnwrapping)
		{
			using namespace CameraModel;
			using namespace CameraLink;
			const Rect pic{ 0, 0, 1920, 1080 };
			const double dt = 1.0 / 24.0;
			const double f0 = std::hypot(1920.0, 1080.0);
			const double fWide = 0.55 * f0;

			// 1. 4-corner FitWeighted refit preserves non-default focal length fWide across all 4 corners (vs 2-corner SolveMinimal distortion).
			const Params gtRot = ComposeRotation3D(0.022, -0.031, 0.012, fWide);
			Sample cornerSmp[4];
			const double cx[4] = { -960.0, 960.0, -960.0, 960.0 }, cy[4] = { -540.0, -540.0, 540.0, 540.0 };
			for (int c = 0; c < 4; ++c)
			{
				double dx = 0.0, dy = 0.0;
				Displacement(gtRot, cx[c], cy[c], &dx, &dy);
				cornerSmp[c] = { cx[c], cy[c], dx, dy, 1.0 };
			}
			Params minimal2;
			Assert::IsTrue(SolveMinimal(ModelType::Rotation3D, cornerSmp, 2, minimal2));
			Assert::IsTrue(MaxPointErrorPx(minimal2, gtRot, pic) > 2.0, L"negative control: 2-corner SolveMinimal resets f->f0 and distorts bottom corners");

			FixedLagSmoother fls(1);
			CameraSmoother csm(1);
			for (uint64_t seq = 1; seq <= 3; ++seq)
			{
				CameraMotion rec = MakeRecord(seq, gtRot, pic, dt, 2.0);
				fls.Push(rec);
				csm.Push(std::make_shared<const CameraMotion>(rec));
			}
			Params flsOut;
			Assert::IsTrue(fls.Smoothed(2, flsOut));
			Assert::AreEqual(static_cast<int>(ModelType::Rotation3D), static_cast<int>(flsOut.type));
			Assert::IsTrue(MaxPointErrorPx(flsOut, gtRot, pic) < 0.15, L"FixedLagSmoother 4-corner FitWeighted preserves fWide");

			SmoothQueryResult qOut;
			Assert::IsTrue(csm.Query(2, qOut) && qOut.record != nullptr);
			Assert::IsTrue(MaxPointErrorPx(qOut.record->smoothedParams, gtRot, pic) < 0.15, L"CameraSmoother 4-corner FitWeighted preserves fWide");

			// 2. Mixed Rotation3D + Similarity window promotes to Homography.
			FixedLagSmoother mixedFls(1);
			mixedFls.Push(MakeRecord(1, gtRot, pic, dt, 5.0));
			mixedFls.Push(MakeRecord(2, FromSimilarity({ 0.01 * 24.0, 0.0, 4.0 * 24.0, 0.0 }, dt), pic, dt, 5.0));
			mixedFls.Push(MakeRecord(3, gtRot, pic, dt, 5.0));
			Params mixedOut;
			Assert::IsTrue(mixedFls.Smoothed(2, mixedOut));
			Assert::AreEqual(static_cast<int>(ModelType::Homography), static_cast<int>(mixedOut.type));

			// 3. WrapArc angle unwrapping across +-pi branch cut.
			const double nearPiPos = (179.0 * kPi / 180.0) / dt;
			const double nearPiNeg = (-179.0 * kPi / 180.0) / dt;
			FixedLagSmoother wrapFls(1);
			CameraSmoother wrapCsm(1);
			const double angs[3] = { nearPiPos, nearPiNeg, nearPiPos };
			for (int i = 0; i < 3; ++i)
			{
				Params p = FromSimilarity({ 0.0, angs[i], 0.0, 0.0 }, dt);
				CameraMotion rec = MakeRecord(static_cast<uint64_t>(i + 1), p, pic, dt, 5000.0);
				wrapFls.Push(rec);
				wrapCsm.Push(std::make_shared<const CameraMotion>(rec));
			}
			Params wrapOut;
			Assert::IsTrue(wrapFls.Smoothed(2, wrapOut));
			SimilarityRates wrapRates{};
			Assert::IsTrue(ToSimilarity(wrapOut, pic, dt, wrapRates));
			Assert::IsTrue(std::fabs(wrapRates.angle * dt) > 3.10, L"FixedLagSmoother unwraps +-179 deg near +-pi instead of cancelling to 0");

			SmoothQueryResult wrapQ;
			Assert::IsTrue(wrapCsm.Query(2, wrapQ));
			Assert::IsTrue(std::fabs(wrapQ.record->rates.angle * dt) > 3.10, L"CameraSmoother unwraps +-179 deg near +-pi");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M204_NarrowHorizonCollinearCapAndFull4x4FisherConditioning)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M204_NarrowHorizonCollinearCapAndFull4x4FisherConditioning)
		{
			using namespace CameraModel;
			const int gw = 48, gh = 27, bs = 80;
			const Rect pic{ 0, 0, gw * bs, gh * bs };
			const double diag = std::hypot(static_cast<double>(pic.Width()), static_cast<double>(pic.Height()));

			// 1. Unconditional spatial-spread cap (waterBlockExclude == false): 1-row narrow horizon strip carrying projective
			// Rotation3D flow is capped to ModelType::Translation, whereas full 2D grid selects Rotation3D/Homography.
			const Params rotGt = ComposeRotation3D(0.012, -0.020, 0.0, 0.7 * diag);
			auto runGrid = [&](bool horizonOnly) {
				std::vector<float> fx(gw * gh, 0.0f), fy(gw * gh, 0.0f), tr(gw * gh, 0.0f);
				for (int by = 0; by < gh; ++by)
				{
					if (horizonOnly && by != gh / 2)
						continue;
					for (int bx = 0; bx < gw; ++bx)
					{
						const double x = (bx + 0.5) * bs - 0.5 * pic.Width();
						const double y = (by + 0.5) * bs - 0.5 * pic.Height();
						double dx = 0.0, dy = 0.0;
						Displacement(rotGt, x, y, &dx, &dy);
						const size_t idx = static_cast<size_t>(by) * gw + bx;
						fx[idx] = static_cast<float>(dx);
						fy[idx] = static_cast<float>(dy);
						tr[idx] = 1.0f;
					}
				}
				Config cfg;
				cfg.waterBlockExclude = false;
				Fitter fitter(cfg);
				PairInput in{};
				in.seq = 1;
				in.pairSeconds = 1.0 / 24.0;
				in.gridW = gw;
				in.gridH = gh;
				in.blockSize = bs;
				in.picture = pic;
				in.fwdX = fx.data();
				in.fwdY = fy.data();
				in.fwdTrust = tr.data();
				in.precisionPx = 0.20;
				return fitter.Fit(in);
			};

			const CameraMotion narrowFit = runGrid(true);
			const CameraMotion fullFit = runGrid(false);
			Assert::AreEqual(static_cast<int>(ModelType::Translation), static_cast<int>(narrowFit.params.type), L"1D horizon strip capped to Translation even with waterBlockExclude=false");
			Assert::IsTrue(static_cast<int>(fullFit.params.type) >= static_cast<int>(ModelType::Rotation3D), L"positive control: 2D full-frame grid upgrades above Translation");

			// 2. Full 4x4 Fisher information matrix in FitRotation3DWeighted penalizes narrow-strip pitch-vs-u=ln(f/f0) collinearity.
			const Params rotPitch = ComposeRotation3D(0.022, 0.002, 0.0, 0.7 * diag);
			std::vector<Sample> stripSmp, fullSmp;
			for (int i = 0; i < 24; ++i)
			{
				const double x = -900.0 + (1800.0 * i) / 23.0;
				const double yStrip = (i & 1) ? 8.0 : -8.0;
				const double yFull = -480.0 + 960.0 * ((i % 6) / 5.0);
				double dxS = 0.0, dyS = 0.0, dxF = 0.0, dyF = 0.0;
				Displacement(rotPitch, x, yStrip, &dxS, &dyS);
				Displacement(rotPitch, x, yFull, &dxF, &dyF);
				stripSmp.push_back({ x, yStrip, dxS, dyS, 1.0 });
				fullSmp.push_back({ x, yFull, dxF, dyF, 1.0 });
			}
			Params pStrip, pFull;
			double condStrip = 0.0, condFull = 0.0;
			Assert::IsTrue(FitRotation3DWeighted(stripSmp.data(), static_cast<int>(stripSmp.size()), diag, 0.25, 1920.0, 1080.0, pStrip, &condStrip));
			Assert::IsTrue(FitRotation3DWeighted(fullSmp.data(), static_cast<int>(fullSmp.size()), diag, 0.25, 1920.0, 1080.0, pFull, &condFull));
			Assert::IsTrue(condFull > 0.45 && condStrip < 0.20, L"4x4 Fisher conditioning reflects narrow-strip focal-length uncertainty");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M205_LabelsForReadsOnTimeP7FallbackWhenLagBridgeEmpty)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M205_LabelsForReadsOnTimeP7FallbackWhenLagBridgeEmpty)
		{
			using namespace CameraModel;
			using namespace CameraLink;

			CameraLinkTest::Rig bridgeRig(2, CameraLinkTest::Dims1080());
			CameraLinkTest::Rig onTimeRig(2, CameraLinkTest::Dims1080());
			StubCameraLink stubLink;
			StubLabelDevice stubDev;

			CameraLabelFill fill(*onTimeRig.table, stubLink, stubDev, onTimeRig.indicator.get());
			fill.SetFieldSource(bridgeRig.FieldSource());
			fill.SetP7Source([&]() {
				return VpSkeleton::LaneLease::Borrow(bridgeRig.table.get(), bridgeRig.bytes.get(), bridgeRig.indicator.get());
			});
			fill.SetOnTimeSources(
				[&]() { return VpSkeleton::LaneLease::Borrow(onTimeRig.table.get(), onTimeRig.bytes.get(), onTimeRig.indicator.get()); },
				onTimeRig.FieldSource());

			// Publish seq=1 inputs into both tables, but publish P7 + kCameraFitField ONLY into onTimeRig (leaving bridgeRig's P7 empty).
			bridgeRig.PublishInputs(1);
			onTimeRig.PublishInputs(1);
			const VpIndicator::Stamp onStamp = onTimeRig.indicator->StampOf(1);

			const Rect pic{ 0, 0, 1920, 1080 };
			CameraMotion rec = MakeRecord(1, MakeTransParams(4.0, -2.0), pic);
			rec.blockGridW = 16;
			rec.blockGridH = 9;
			auto blk = std::make_shared<BlockData>();
			blk->gridW = 16;
			blk->gridH = 9;
			blk->blockSize = 120.0;
			blk->absThresholdPx = 0.75f;
			blk->relThreshold = 0.05f;
			blk->label.assign(144, static_cast<uint8_t>(Label::Camera));
			blk->objectId.assign(144, 0);
			blk->resX.assign(144, 0.0f);
			blk->resY.assign(144, 0.0f);
			blk->excluded.assign(144, 0);
			rec.blocks = blk;

			VpSkeleton::SlotSet* p7On = onTimeRig.table->Find(VpSkeleton::kP7CameraFit);
			Assert::IsNotNull(p7On);
			VpSkeleton::LaneTicket tP7;
			Assert::IsTrue(p7On->Claim(1, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &tP7) == VpSkeleton::ClaimResult::Claimed);
			{
				VpAncestry::Header& h = p7On->LaneHeader(tP7);
				VpSkeleton::LaneInputs pins;
				onTimeRig.table->LaneAncestors(VpSkeleton::kP7CameraFit, 1, h, pins);
				h.honoured = onStamp;
				uint8_t* dst = onTimeRig.bytes->Ring(static_cast<size_t>(tP7.slot));
				Assert::IsTrue(EncodeRecordPod(rec, dst, onTimeRig.bytes->Bytes()) > 0);
				Assert::IsTrue(p7On->Publish(tP7) == VpSkeleton::PublishResult::Published);
				pins.Unpin();
			}

			FieldCopy fc{};
			fc.seq = 1;
			fc.pairFrom = 0;
			fc.pairTo = 1;
			fc.gridW = 16;
			fc.gridH = 9;
			fc.blockSize = 120.0;
			fc.fwdX.assign(144, 4.0f);
			fc.fwdY.assign(144, -2.0f);
			fc.fwdTrust.assign(144, 1.0f);
			std::vector<uint8_t> fpod(FitFieldPodBytes(fc.Blocks(), true));
			Assert::IsTrue(EncodeFitFieldPod(fc, fpod.data(), fpod.size()) > 0);

			VpSkeleton::SlotSet* pfOn = onTimeRig.table->Find(VpSkeleton::kCameraFitField);
			Assert::IsNotNull(pfOn);
			VpSkeleton::LaneTicket tPf;
			Assert::IsTrue(pfOn->Claim(1, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &tPf) == VpSkeleton::ClaimResult::Claimed);
			{
				VpAncestry::Header& h = pfOn->LaneHeader(tPf);
				VpSkeleton::LaneInputs pins;
				onTimeRig.table->LaneAncestors(VpSkeleton::kCameraFitField, 1, h, pins);
				h.honoured = onStamp;
				uint8_t* dst = onTimeRig.fieldBytes->Ring(static_cast<size_t>(tPf.slot));
				std::memset(dst, 0, onTimeRig.fieldBytes->Bytes());
				std::memcpy(dst, fpod.data(), fpod.size());
				Assert::IsTrue(pfOn->Publish(tPf) == VpSkeleton::PublishResult::Published);
				pins.Unpin();
			}

			// Seal onTimeRig: P7 and kCameraFitField seal as Ring slots in onTimeRig (empty in bridgeRig), and FillLive produces live P8.
			onTimeRig.table->Resolve(1, onTimeRig.indicator->Seal(1), [&](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& h, uint32_t) {
				if (n.id == VpSkeleton::kP8CameraLabels) return fill.FillLive(s, live, h);
				return n.id != VpSkeleton::kP9CameraSmoothed;
			});

			Assert::AreEqual(1ull, static_cast<unsigned long long>(fill.Counters().live.load()));
			CameraLabelsView view{};
			Assert::IsTrue(fill.LabelsFor(1, CameraConsumer::Diagnostics, view), L"LabelsFor succeeds via m_p7OnTime fallback when m_p7Source is empty");
			Assert::IsTrue(view.available && view.tex != nullptr);
			Assert::AreEqual(16, view.gridW);
			Assert::AreEqual(9, view.gridH);

			// Negative control: clearing onTime sources leaves ReadP7Record unable to find seq=1 in empty bridgeRig -> LabelsFor returns false.
			fill.SetOnTimeSources(VpSkeleton::LaneLeaseSource(), VpSkeleton::LaneLeaseSource());
			CameraLabelsView noFallback{};
			Assert::IsFalse(fill.LabelsFor(1, CameraConsumer::Diagnostics, noFallback), L"negative control: without on-time fallback, empty bridge P7 fails");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M206_FadeGainPriorDisagreementImmunityAndSpecularHighlightExclusion)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M206_FadeGainPriorDisagreementImmunityAndSpecularHighlightExclusion)
		{
			using namespace CameraModel;
			const int w = 128, h = 96;
			const Rect pic{ 0, 0, w, h };

			// 1. U7 fade prior (knownInFade, initGain, initOffset) initializes Phase-0 residuals and Gauss-Newton state cleanly.
			{
				const double trueDx = 0.45, trueDy = -0.30, trueGain = 0.52, trueOff = 18.0;
				std::vector<uint8_t> imgA(w * h), imgB(w * h);
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						const double vA = SampleSmoothSynth(x, y);
						const double vB = trueGain * SampleSmoothSynth(x - trueDx, y - trueDy) + trueOff;
						imgA[y * w + x] = static_cast<uint8_t>((std::max)(0.0, (std::min)(250.0, std::floor(vA + 0.5))));
						imgB[y * w + x] = static_cast<uint8_t>((std::max)(0.0, (std::min)(250.0, std::floor(vB + 0.5))));
					}
				LumaPairView lv{};
				lv.from = { imgA.data(), nullptr, w, h, w };
				lv.to = { imgB.data(), nullptr, w, h, w };
				lv.sourcePxPerPixel = 1.0;
				lv.codeScale = 1.0;

				RefineOptions opt;
				opt.fadeTerms = true;
				opt.minPixels = 64;
				PhotometricRefiner refiner(opt);
				refiner.SetFadePrior(true, trueGain, trueOff);
				const RefineResult res = refiner.Refine(MakeTransParams(0.0, 0.0), lv, pic, InlierMask{});
				Assert::IsTrue(res.inFade);
				Assert::AreEqual(static_cast<int>(RefineStatus::Refined), static_cast<int>(res.status));
				Assert::AreEqual(trueDx, res.model.h[2], 0.08);
				Assert::AreEqual(trueDy, res.model.h[5], 0.08);
			}

			// 2. FellBackPhotometric during active fade does NOT flag kVerdictPhotometricDisagreement, while non-fade control DOES.
			{
				const Params vecModel = MakeTransParams(3.0, -1.0);
				RefineResult fb{};
				fb.status = RefineStatus::FellBackPhotometric;
				fb.model = vecModel;
				fb.pixels = 512;

				bool disagreedFade = true;
				const RefineResult vFade = PhotometricVerdict(vecModel, fb, 0.25, &disagreedFade, /*inFade=*/true);
				Assert::IsFalse(disagreedFade, L"FellBackPhotometric during fade must not raise photometric disagreement");
				Assert::AreEqual(3.0, vFade.model.h[2], 1e-12);

				bool disagreedNormal = false;
				PhotometricVerdict(vecModel, fb, 0.25, &disagreedNormal, /*inFade=*/false);
				Assert::IsTrue(disagreedNormal, L"negative control: FellBackPhotometric outside fade raises disagreement");
			}

			// 3. Clipped specular highlight exclusion in SelectCandidates (8-bit & 10-bit ceilings + GPU HLSL parity).
			{
				Assert::AreEqual(253u, ClippedCodeCeiling(true, 1.0));
				Assert::AreEqual(1013u, ClippedCodeCeiling(false, 255.0 / 1023.0));
				const std::string hlsl = RefineHlslSourceForTest();
				Assert::IsTrue(hlsl.find("gSatRaw") != std::string::npos && hlsl.find("gSatFilt") != std::string::npos);

				auto runHighlightScene = [&](uint8_t peakCode) {
					std::vector<uint8_t> a(w * h, 40), b(w * h, 40);
					for (int y = 12; y < h - 12; ++y)
						for (int x = 12; x < w - 12; ++x)
						{
							if (((x / 6) + (y / 6)) % 2 == 0)
								a[y * w + x] = peakCode;
							if ((((x - 1) / 6) + (y / 6)) % 2 == 0)
								b[y * w + x] = peakCode;
						}
					LumaPairView lv{};
					lv.from = { a.data(), nullptr, w, h, w };
					lv.to = { b.data(), nullptr, w, h, w };
					lv.sourcePxPerPixel = 1.0;
					lv.codeScale = 1.0;
					RefineOptions opt;
					opt.minPixels = 32;
					PhotometricRefiner ref(opt);
					return ref.Refine(MakeTransParams(0.8, 0.0), lv, pic, InlierMask{});
				};

				const RefineResult clipped = runHighlightScene(255);
				const RefineResult unclipped = runHighlightScene(220);
				Assert::AreEqual(0u, clipped.candidates, L"clipped 255 sun-glitter edges excluded from candidates");
				Assert::AreEqual(static_cast<int>(RefineStatus::SkippedFewPixels), static_cast<int>(clipped.status));
				Assert::IsTrue(unclipped.candidates > 100u, L"positive control: unclipped 220 edges accepted");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(M207_AheadToSourceGridBackwardTrustEvaluatedOnTargetGrid)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M207_AheadToSourceGridBackwardTrustEvaluatedOnTargetGrid)
		{
			using namespace CameraLink;
			AheadCopy ac{};
			ac.seq = 11;
			ac.pairFrom = 10;
			ac.pairTo = 11;
			ac.gridW = 12;
			ac.gridH = 8;
			ac.cellEnginePx = 16;
			ac.engineW = 192;
			ac.engineH = 128;
			ac.unitsPerEnginePx = 4.0;
			ac.enginePxToSource = 1.0;
			ac.trustToleranceEnginePx = 1.5f;

			const size_t cells = ac.Cells();
			ac.forward.resize(cells * 2);
			ac.backward.resize(cells * 2);
			ac.forwardCost.assign(cells, 0);
			ac.trust.assign(cells, 1.0f);

			// Uniform +32 px rightward pan (2 cells right; 32 * 4 = 128 quarter-pel units):
			// frame N-1 -> N has fwd = (+32, 0), frame N -> N-1 has bwd = (-32, 0).
			for (size_t i = 0; i < cells; ++i)
			{
				ac.forward[i * 2] = 128;
				ac.forward[i * 2 + 1] = 0;
				ac.backward[i * 2] = -128;
				ac.backward[i * 2 + 1] = 0;
			}
			// Corrupt frame-(N-1) cell (6, 4) (occluded in forward direction -> trust 0), while cell (4, 4) is clean;
			// and corrupt frame-(N-1) cell (1, 4) so frame-N cell (3, 4) landing on (1, 4) sees untrusted source.
			const size_t idx64 = 4u * 12u + 6u;
			const size_t idx14 = 4u * 12u + 1u;
			const size_t idx34 = 4u * 12u + 3u;
			ac.forward[idx64 * 2] = -360;
			ac.trust[idx64] = 0.0f;
			ac.forward[idx14 * 2] = 380;
			ac.trust[idx14] = 0.0f;

			FieldCopy out{};
			AheadConvertInfo info{};
			Assert::IsTrue(AheadToSourceGrid(ac, ac.gridW, ac.gridH, out, &info));

			// Left border (bx = 0) on frame N has bwdX = -32 leaving frame N-1 -> bwdTrust == 0 (whereas fwdTrust at bx=0 is 1).
			Assert::AreEqual(1.0f, out.fwdTrust[4u * 12u + 0u], 1e-5f);
			Assert::AreEqual(0.0f, out.bwdTrust[4u * 12u + 0u], 1e-5f, L"newly uncovered border cell on frame N has 0 backward trust");

			// Frame-N cell (6, 4) points back (-32, 0) to clean frame-(N-1) cell (4, 4): bwdTrust == 1 even though fwdTrust(6, 4) == 0!
			Assert::AreEqual(0.0f, out.fwdTrust[idx64], 1e-5f, L"frame-(N-1) cell (6,4) forward trust is 0");
			Assert::AreEqual(1.0f, out.bwdTrust[idx64], 1e-5f, L"frame-N cell (6,4) lands on clean cell (4,4) with full cycle consistency");

			// Negative control: frame-N cell (3, 4) points back (-32, 0) to corrupted frame-(N-1) cell (1, 4) -> bwdTrust == 0 even though fwdTrust(3, 4) == 1!
			Assert::AreEqual(1.0f, out.fwdTrust[idx34], 1e-5f);
			Assert::AreEqual(0.0f, out.bwdTrust[idx34], 1e-5f, L"frame-N cell landing on corrupted frame-(N-1) cell has 0 backward trust");
		}
	};
}
