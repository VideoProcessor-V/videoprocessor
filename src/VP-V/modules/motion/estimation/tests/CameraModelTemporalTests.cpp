// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelObjects.h>
#include <VP-V/modules/motion/estimation/global_model/PixelResidualReference.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include "SyntheticCameraFields.h"
#include "CppUnitTest.h"

#include <cmath>
#include <map>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	using namespace CameraModel;

	namespace
	{
		SimilarityRates Rates(double logScale, double angle, double tx, double ty)
		{
			SimilarityRates r;
			r.logScale = logScale; r.angle = angle; r.tx = tx; r.ty = ty;
			return r;
		}

		CameraMotion SimRecord(uint64_t seq, const SimilarityRates& rates, double sec,
			Reason reason = Reason::Ok, int w = 1920, int h = 1080)
		{
			CameraMotion m;
			m.seq = seq; m.pairFrom = seq - 1; m.pairTo = seq;
			m.pairSeconds = sec;
			m.valid = true;
			m.reason = reason;
			m.rates = rates;
			m.params = FromSimilarity(rates, sec);
			m.params.type = ModelType::Similarity;
			m.picture.left = 0; m.picture.top = 0; m.picture.right = w; m.picture.bottom = h;
			return m;
		}

		CameraMotion TransRecord(uint64_t seq, double tx, double ty, double sec)
		{
			CameraMotion m = SimRecord(seq, Rates(0, 0, tx, ty), sec);
			m.params = Params();
			m.params.type = ModelType::Translation;
			m.params.h[2] = tx * sec; m.params.h[5] = ty * sec;
			return m;
		}

		// Zoom + pan with per-second displacement independent of the pair duration.
		CameraMotion AffRecord(uint64_t seq, double zoomPerSec, double txs, double tys, double sec)
		{
			CameraMotion m = SimRecord(seq, Rates(0, 0, txs, tys), sec);
			m.params = Params();
			m.params.type = ModelType::Affine;
			const double s = 1.0 + zoomPerSec * sec;
			m.params.h[0] = s; m.params.h[4] = s;
			m.params.h[2] = txs * sec; m.params.h[5] = tys * sec;
			return m;
		}

		double RelErr(double a, double b)
		{
			return std::fabs(a - b) / (std::fabs(b) + 1e-12);
		}

		double Diagonal(const Rect& r)
		{
			return std::sqrt(static_cast<double>(r.Width()) * r.Width() + static_cast<double>(r.Height()) * r.Height());
		}

		double MaxHDiff(const Params& a, const Params& b)
		{
			double d = 0;
			for (int i = 0; i < 9; ++i) d = std::fmax(d, std::fabs(a.h[i] - b.h[i]));
			return d;
		}
	}

	TEST_CLASS(CameraTemporalTests)
	{
	public:
		TEST_METHOD(ConstantPanConverges)
		{
			TemporalFilter f;
			const double dt = 1.0 / 24.0;
			const SimilarityRates m = Rates(0.01, 0.02, 120.0, -30.0);
			for (int i = 0; i < 10; ++i) f.Update(dt, m);
			SimilarityRates p;
			Assert::IsTrue(f.Predict(dt, p), L"predict has state");
			Assert::IsTrue(RelErr(p.tx, m.tx) < 0.01, L"tx within 1%");
			Assert::IsTrue(RelErr(p.ty, m.ty) < 0.01, L"ty within 1%");
			Assert::IsTrue(RelErr(p.logScale, m.logScale) < 0.01, L"scale within 1%");
			Assert::IsTrue(RelErr(p.angle, m.angle) < 0.01, L"angle within 1%");
			Assert::IsTrue(f.Consistency(dt, m) > 0.9, L"consistent pan");
		}

		TEST_METHOD(SuddenSpeedChangeIsInconsistentThenFollows)
		{
			TemporalFilter f;
			const double dt = 1.0 / 24.0;
			for (int i = 0; i < 10; ++i) f.Update(dt, Rates(0, 0, 120.0, 0));
			Assert::IsTrue(f.Consistency(dt, Rates(0, 0, 1200.0, 0)) < 0.2, L"10x change flagged");
			for (int i = 0; i < 10; ++i) f.Update(dt, Rates(0, 0, 1200.0, 0));
			SimilarityRates p;
			Assert::IsTrue(f.Predict(dt, p), L"state");
			Assert::IsTrue(RelErr(p.tx, 1200.0) < 0.02, L"follows the new speed");
			Assert::IsTrue(f.Consistency(dt, Rates(0, 0, 1200.0, 0)) > 0.8, L"consistent again");
		}

		TEST_METHOD(NoStateIsNeutral)
		{
			TemporalFilter f;
			SimilarityRates p;
			Assert::IsFalse(f.Predict(0.04, p), L"no state");
			Assert::AreEqual(0.5, f.Consistency(0.04, Rates(0, 0, 10, 10)), 1e-12, L"neutral");
			Assert::IsFalse(f.Valid(), L"invalid");
		}

		TEST_METHOD(VariableDtGivesSamePrediction)
		{
			TemporalFilter a, b;
			const SimilarityRates m = Rates(0.005, -0.01, 80.0, 25.0);
			for (int i = 0; i < 12; ++i)
			{
				a.Update(1.0 / 24.0, m);
				b.Update((i & 1) ? 2.5 / 24.0 : 1.0 / 24.0, m);
			}
			SimilarityRates pa, pb;
			Assert::IsTrue(a.Predict(1.0 / 24.0, pa) && b.Predict(2.5 / 24.0, pb), L"state");
			Assert::IsTrue(RelErr(pa.tx, pb.tx) < 1e-6, L"tx same");
			Assert::IsTrue(RelErr(pa.ty, pb.ty) < 1e-6, L"ty same");
			Assert::IsTrue(RelErr(pa.angle, pb.angle) < 1e-6, L"angle same");
			Assert::IsTrue(RelErr(pb.tx, m.tx) < 1e-6, L"matches the per-second motion");
		}

		TEST_METHOD(ZeroDtBlends)
		{
			TemporalFilter f;
			f.Update(0.0, Rates(0, 0, 100, 0));
			f.Update(0.0, Rates(0, 0, 100, 0));
			SimilarityRates p;
			Assert::IsTrue(f.Predict(-1.0, p), L"state");
			Assert::AreEqual(100.0, p.tx, 1e-9, L"blend keeps the value");
		}

		TEST_METHOD(ResetClears)
		{
			TemporalFilter f;
			f.Update(0.04, Rates(0, 0, 5, 5));
			Assert::IsTrue(f.Valid(), L"valid");
			f.Reset();
			SimilarityRates p;
			Assert::IsFalse(f.Valid(), L"reset");
			Assert::IsFalse(f.Predict(0.04, p), L"no state after reset");
			Assert::AreEqual(0.5, f.Consistency(0.04, Rates(0, 0, 5, 5)), 1e-12, L"neutral after reset");
		}

		TEST_METHOD(SmootherLagZeroReturnsRecord)
		{
			FixedLagSmoother s(0);
			CameraMotion m = SimRecord(5, Rates(0.01, 0.02, 50, -10), 1.0 / 24.0);
			s.Push(m);
			Params out;
			Assert::IsTrue(s.Smoothed(5, out), L"known");
			Assert::AreEqual(0.0, MaxHDiff(out, m.params), 0.0, L"identical");
			Assert::IsFalse(s.Smoothed(6, out), L"unknown seq");
		}

		TEST_METHOD(SmootherConstantVelocityEqualsRecord)
		{
			FixedLagSmoother s(2);
			const SimilarityRates r = Rates(0.03, 0.02, 60, -25);
			for (uint64_t q = 10; q <= 20; ++q) s.Push(SimRecord(q, r, 1.0 / 24.0));
			Params out;
			Assert::IsTrue(s.Smoothed(15, out), L"smoothed");
			Assert::AreEqual(0.0, MaxHDiff(out, FromSimilarity(r, 1.0 / 24.0)), 1e-9, L"equals centre");
		}

		TEST_METHOD(SmootherReducesNoisyFrame)
		{
			FixedLagSmoother s(2);
			const double sec = 1.0 / 24.0;
			for (uint64_t q = 10; q <= 20; ++q)
				s.Push(SimRecord(q, Rates(0, 0, q == 15 ? 200.0 : 100.0, 0), sec));
			Params out;
			Assert::IsTrue(s.Smoothed(15, out), L"smoothed");
			const double rawDev = std::fabs(200.0 * sec - 100.0 * sec);
			const double dev = std::fabs(out.h[2] - 100.0 * sec);
			Assert::IsTrue(dev < 0.5 * rawDev, L"deviation reduced");
			Params nb;
			Assert::IsTrue(s.Smoothed(16, nb), L"neighbour smoothed");
			// Triangular weights bound the outlier's influence at a neighbour (weight 2 of 9).
			Assert::IsTrue(std::fabs(nb.h[2] - 100.0 * sec) <= rawDev * 2.0 / 9.0 + 1e-12, L"bounded influence");
		}

		TEST_METHOD(SmootherCutBreaksWindow)
		{
			FixedLagSmoother s(2);
			const double sec = 1.0 / 24.0;
			for (uint64_t q = 10; q <= 20; ++q)
			{
				if (q == 15) s.Push(SimRecord(q, Rates(0, 0, 900, 0), sec, Reason::Cut));
				else s.Push(SimRecord(q, Rates(0, 0, q < 15 ? 100.0 : 300.0, 0), sec));
			}
			Params out;
			Assert::IsTrue(s.Smoothed(17, out), L"post-cut");
			Assert::AreEqual(300.0 * sec, out.h[2], 1e-9, L"post-cut pan uncontaminated");
			Assert::IsTrue(s.Smoothed(16, out), L"first post-cut");
			Assert::AreEqual(300.0 * sec, out.h[2], 1e-9, L"first post-cut uncontaminated");
			Assert::IsTrue(s.Smoothed(14, out), L"pre-cut");
			Assert::AreEqual(100.0 * sec, out.h[2], 1e-9, L"pre-cut uncontaminated");
		}

		TEST_METHOD(SmootherFlashNeverContributes)
		{
			FixedLagSmoother s(2);
			const double sec = 1.0 / 24.0;
			for (uint64_t q = 10; q <= 20; ++q)
				s.Push(SimRecord(q, Rates(0, 0, q == 15 ? 900.0 : 100.0, 0), sec, q == 15 ? Reason::Flash : Reason::Ok));
			Params out;
			for (uint64_t q = 14; q <= 17; ++q)
			{
				if (q == 15) continue;
				Assert::IsTrue(s.Smoothed(q, out), L"smoothed");
				Assert::AreEqual(100.0 * sec, out.h[2], 1e-9, L"flash excluded");
			}
		}

		TEST_METHOD(SmootherFutureNotYetPushed)
		{
			FixedLagSmoother s(2);
			for (uint64_t q = 10; q <= 15; ++q) s.Push(SimRecord(q, Rates(0, 0, 100, 0), 1.0 / 24.0));
			Params out;
			Assert::IsFalse(s.Smoothed(15, out), L"no future");
			Assert::IsFalse(s.Smoothed(14, out), L"one future missing");
			Assert::IsTrue(s.Smoothed(13, out), L"complete window");
			s.Push(SimRecord(16, Rates(0, 0, 100, 0), 1.0 / 24.0));
			s.Push(SimRecord(17, Rates(0, 0, 100, 0), 1.0 / 24.0));
			Assert::IsTrue(s.Smoothed(15, out), L"now available");
		}

		TEST_METHOD(SmootherGenerationChangeBreaksWindow)
		{
			FixedLagSmoother s(2);
			const double sec = 1.0 / 24.0;
			for (uint64_t q = 10; q <= 20; ++q)
			{
				CameraMotion m = SimRecord(q, Rates(0, 0, q < 16 ? 100.0 : 300.0, 0), sec);
				if (q >= 16) m.resyncGeneration = 1;
				s.Push(m);
			}
			Params out;
			Assert::IsTrue(s.Smoothed(17, out), L"new generation");
			Assert::AreEqual(300.0 * sec, out.h[2], 1e-9, L"no old-generation contamination");
			Assert::IsTrue(s.Smoothed(14, out), L"old generation");
			Assert::AreEqual(100.0 * sec, out.h[2], 1e-9, L"no new-generation contamination");
			// Rebase generation too.
			FixedLagSmoother t(2);
			for (uint64_t q = 10; q <= 20; ++q)
			{
				CameraMotion m = SimRecord(q, Rates(0, 0, q < 16 ? 100.0 : 300.0, 0), sec);
				if (q >= 16) m.rebaseGeneration = 1;
				t.Push(m);
			}
			Assert::IsTrue(t.Smoothed(16, out), L"rebase");
			Assert::AreEqual(300.0 * sec, out.h[2], 1e-9, L"rebase breaks");
		}

		TEST_METHOD(SmootherDifferentPairSecondsSameMotion)
		{
			FixedLagSmoother s(2);
			const SimilarityRates r = Rates(0.02, -0.015, 70, 35);
			const double secs[] = { 1.0 / 24.0, 2.5 / 24.0, 1.0 / 24.0, 1.5 / 24.0, 1.0 / 24.0, 2.0 / 24.0, 1.0 / 24.0, 1.0 / 24.0 };
			for (uint64_t i = 0; i < 8; ++i) s.Push(SimRecord(20 + i, r, secs[i]));
			Params out;
			for (uint64_t i = 2; i <= 5; ++i)
			{
				Assert::IsTrue(s.Smoothed(20 + i, out), L"smoothed");
				Assert::AreEqual(0.0, MaxHDiff(out, FromSimilarity(r, secs[i])), 1e-9, L"centre's own params");
			}
		}

		TEST_METHOD(SmootherTranslationOnly)
		{
			FixedLagSmoother s(2);
			for (uint64_t q = 1; q <= 9; ++q) s.Push(TransRecord(q, 40, -8, q % 2 ? 1.0 / 24.0 : 2.0 / 24.0));
			Params out;
			Assert::IsTrue(s.Smoothed(5, out), L"smoothed");
			Assert::IsTrue(out.type == ModelType::Translation, L"stays translation");
			Assert::AreEqual(40.0 * 1.0 / 24.0, out.h[2], 1e-9, L"tx");
			Assert::AreEqual(-8.0 / 24.0, out.h[5], 1e-9, L"ty");
		}

		TEST_METHOD(SmootherSeqGapsUseSeqMembership)
		{
			FixedLagSmoother s(2);
			const SimilarityRates r = Rates(0, 0, 50, 0), odd = Rates(0, 0, 500, 0);
			// seq 10, 11, 12 (centre), 14 present; 13 missing; 15 present (odd) beyond lag? 12+2=14 only.
			s.Push(SimRecord(10, r, 0.04));
			s.Push(SimRecord(11, r, 0.04));
			s.Push(SimRecord(12, r, 0.04));
			s.Push(SimRecord(14, r, 0.04));
			s.Push(SimRecord(15, odd, 0.04));
			Params out;
			Assert::IsTrue(s.Smoothed(12, out), L"gap tolerated");
			Assert::AreEqual(50.0 * 0.04, out.h[2], 1e-9, L"seq 15 is outside the window");
		}

		TEST_METHOD(SmootherAffineCornerMethod)
		{
			FixedLagSmoother s(2);
			const double secs[] = { 1.0 / 24.0, 2.0 / 24.0, 1.0 / 24.0, 1.5 / 24.0, 1.0 / 24.0, 1.0 / 24.0, 2.5 / 24.0, 1.0 / 24.0 };
			for (uint64_t i = 0; i < 8; ++i) s.Push(AffRecord(30 + i, 0.3, 50.0, -20.0, secs[i]));
			Params out;
			for (uint64_t i = 2; i <= 5; ++i)
			{
				Assert::IsTrue(s.Smoothed(30 + i, out), L"smoothed");
				Assert::IsTrue(out.type == ModelType::Affine, L"affine");
				Assert::AreEqual(0.0, MaxHDiff(out, AffRecord(30 + i, 0.3, 50.0, -20.0, secs[i]).params), 1e-9, L"centre params");
			}
		}

		TEST_METHOD(SmootherMixedTypesUseHighest)
		{
			FixedLagSmoother s(1);
			const double sec = 1.0 / 24.0;
			s.Push(SimRecord(1, Rates(0, 0, 50, -20), sec));
			s.Push(AffRecord(2, 0.0, 50.0, -20.0, sec));
			s.Push(SimRecord(3, Rates(0, 0, 50, -20), sec));
			Params out;
			Assert::IsTrue(s.Smoothed(2, out), L"smoothed");
			Assert::IsTrue(out.type == ModelType::Affine, L"highest type");
			Assert::AreEqual(50.0 * sec, out.h[2], 1e-9, L"tx");
			Assert::AreEqual(1.0, out.h[0], 1e-9, L"unit scale");
		}

		// ---- temporal noise floor (robustness fix 2) ----
		// A slow steady pan (0.5, 0.1 px per pair) whose per-pair measurement carries ~0.1 px of translation noise and ~1e-5 of
		// scale / angle noise. Relative-only noise (phase 1) calls the near-zero components "inconsistent".
		static int ConsistentPairs(bool floorOn, int pairs, double* meanOut)
		{
			const double dt = 1.0 / 24.0;
			const CameraSynth::GridSpec g = CameraSynth::Grid4K();
			CameraSynth::Field f(g);
			Config cfg;
			cfg.temporalNoiseFloor = floorOn;
			Fitter fitter(cfg);
			SplitMix64 rng(77);
			int good = 0, counted = 0;
			double sum = 0;
			for (int i = 0; i < pairs; ++i)
			{
				const double n0 = (rng.Unit() - 0.5) * 2, n1 = (rng.Unit() - 0.5) * 2, n2 = (rng.Unit() - 0.5) * 2, n3 = (rng.Unit() - 0.5) * 2;
				f.FromModel(CameraSynth::SimilarityModel(1.0 + 1e-5 * n0, 1e-5 * n1, 0.5 + 0.1 * n2, 0.1 + 0.1 * n3));
				const CameraMotion r = fitter.Fit(f.Input(dt, 10 + i));
				if (i == 0) continue;   // the filter has no state on the first pair (neutral 0.5)
				++counted; sum += r.signals.temporal;
				if (r.signals.temporal > 0.5) ++good;
			}
			*meanOut = counted ? sum / counted : 0;
			return good;
		}

		TEST_METHOD(SlowPanWithMeasurementNoiseIsConsistentWithTheFloor)
		{
			double meanOn = 0, meanOff = 0;
			const int on = ConsistentPairs(true, 13, &meanOn);
			const int off = ConsistentPairs(false, 13, &meanOff);
			char b[200];
			snprintf(b, sizeof(b), "consistent pairs of 12: floor %d (mean %.3f), phase-1 %d (mean %.3f)", on, meanOn, off, meanOff);
			Logger::WriteMessage(b);
			Assert::IsTrue(on >= 10, L"with the floor most pairs are temporally consistent");
			Assert::IsTrue(meanOff < 0.2, L"phase-1 relative-only noise: the signal is near 0 (documents the bug)");
		}

		TEST_METHOD(FilterWithFloorToleratesNoiseOnNearZeroComponents)
		{
			TemporalFilter withFloor, without;
			const double dt = 1.0 / 24.0, prec = 0.25, r = 0.25 * std::sqrt(1920.0 * 1920.0 + 1080.0 * 1080.0);
			const double fl[4] = { prec / r / dt, prec / r / dt, prec / dt, prec / dt };
			SplitMix64 rng(78);
			auto noisy = [&]() { return Rates(1e-5 * (rng.Unit() - 0.5) * 2 / dt, 1e-5 * (rng.Unit() - 0.5) * 2 / dt,
				(0.5 + 0.1 * (rng.Unit() - 0.5) * 2) / dt, (0.1 + 0.1 * (rng.Unit() - 0.5) * 2) / dt); };
			for (int i = 0; i < 8; ++i) { const SimilarityRates m = noisy(); withFloor.Update(dt, m, fl); without.Update(dt, m); }
			const SimilarityRates probe = noisy();
			Assert::IsTrue(withFloor.Consistency(dt, probe, fl) > 0.5, L"floor: consistent");
			Assert::IsTrue(without.Consistency(dt, probe) < withFloor.Consistency(dt, probe, fl), L"floor never makes it worse");
			// A real 40x speed change is still flagged with the floor.
			Assert::IsTrue(withFloor.Consistency(dt, Rates(0, 0, 20.0 / dt, 4.0 / dt), fl) < 0.2, L"a 40x change is still flagged");
		}

		// W23-B3 M2#11 (L-B4-P9-FILL): kP9CameraSmoothed CPU owner fill matches independent FixedLagSmoother(2),
		// materially smooths noisy P7 pan records (negative control vs raw P7), visibly declines absent P7, falls back
		// causally on short windows and laneLead == 0, and honours Reason::Cut segment boundaries.
		TEST_METHOD(P9OwnerFillMatchesFixedLagSmootherAndDeclinesAbsentP7)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			const double dt = 1.0 / 24.0;

			auto registerP7Map = [](VpSkeleton::SkeletonMemo& memo, const std::map<uint64_t, CameraMotion>& records) {
				VpSkeleton::OwnerFill p7Fill;
				p7Fill.renderThreadOnly = false;
				p7Fill.fill = [records](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					const auto it = records.find(req.seq);
					if (it == records.end())
					{
						out.declineReason = "no P7 record for seq";
						return false;
					}
					uint8_t buf[CameraLink::kRecordPodMaxBytes]{};
					const size_t n = CameraLink::EncodeRecordPod(it->second, buf, sizeof(buf));
					if (n == 0) return false;
					out.bytes.assign(buf, buf + n);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill)) == Reg::Registered);
			};

			// 5-frame noisy pan sequence (seq = 10..14): centre seq = 12 carries a +96 px/s (+4 px) jitter spike.
			// HIGH-3: MakeP9OwnerFill applies CE-WATER-C2 LOO spike filtering in exact parity with CameraSmoother::Query.
			std::map<uint64_t, CameraMotion> p7;
			const double txList[5] = { 240.0, 232.0, 336.0, 248.0, 240.0 };
			const double tyList[5] = { -48.0, -44.0, -96.0, -52.0, -48.0 };
			CameraLink::CameraSmoother refSmoother(2);
			for (int i = 0; i < 5; ++i)
			{
				const uint64_t seq = 10u + static_cast<uint64_t>(i);
				CameraMotion m = TransRecord(seq, txList[i], tyList[i], dt);
				m.confidence = 0.9;
				p7[seq] = m;
				refSmoother.Push(std::make_shared<CameraMotion>(m));
			}
			CameraLink::SmoothQueryResult refQuery;
			Assert::IsTrue(refSmoother.Query(12u, refQuery) && refQuery.smoothed && refQuery.looSpikeFlagged,
				L"independent CameraSmoother(2) smooths seq=12 with CE-WATER-C2 LOO spike filter");
			const Params& refParams = refQuery.record->smoothedParams;

			VpSkeleton::SkeletonMemo memo;
			registerP7Map(memo, p7);
			CameraLink::P9OwnerCounters counters;
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
				CameraLink::kP9OwnerUnit, CameraLink::MakeP9OwnerFill(2, &counters)) == Reg::Registered);

			// 1. Centre frame seq = 12: smoothed == true, effectiveLead == 2, matches CameraSmoother(2) (incl. LOO) to <= 1e-6.
			const VpSkeleton::AcquireResult res12 = memo.Acquire(VpSkeleton::kP9CameraSmoothed, 12u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(res12.Ok() && res12.cpu != nullptr && res12.cpuBytes > 0, L"P9 acquire seq=12 ok");
			CameraMotion dec12;
			uint8_t lead12 = 0;
			Assert::IsTrue(CameraLink::DecodeSmoothedPod(res12.cpu, res12.cpuBytes, dec12, &lead12), L"DecodeSmoothedPod seq=12");
			Assert::IsTrue(dec12.smoothed, L"seq=12 is smoothed");
			Assert::AreEqual(2, int(lead12), L"effectiveLead == 2");
			Assert::IsTrue(dec12.smoothedParams.type == refParams.type, L"smoothed model type matches");
			for (int i = 0; i < 9; ++i)
				Assert::AreEqual(refParams.h[i], dec12.smoothedParams.h[i], 1e-6, L"smoothedParams matches CameraSmoother(2) LOO parity");
			Assert::AreEqual(uint64_t(1), counters.fills.load());
			Assert::AreEqual(uint64_t(1), counters.smoothed.load());

			// Negative control (a): raw unsmoothed P7 at seq = 12 diverges materially from smoothed P9 (proving real smoothing).
			Assert::IsTrue(std::fabs(p7[12u].params.h[2] - dec12.smoothedParams.h[2]) > 1.5,
				L"negative control: raw P7 tx at seq=12 diverges materially from smoothed P9");
			Assert::IsTrue(std::fabs(p7[12u].params.h[5] - dec12.smoothedParams.h[5]) > 0.5,
				L"negative control: raw P7 ty at seq=12 diverges materially from smoothed P9");

			// Negative control (b): absent centre P7 (seq = 99) visibly declines with OwnerDeclined, non-empty LastCause, declines >= 1.
			const VpSkeleton::AcquireResult resMissing = memo.Acquire(VpSkeleton::kP9CameraSmoothed, 99u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsFalse(resMissing.Ok(), L"absent centre P7 cannot produce P9");
			Assert::IsTrue(resMissing.cause == VpSkeleton::AcquireCause::OwnerDeclined, L"absent P7 causes OwnerDeclined");
			Assert::IsFalse(memo.LastCause(VpSkeleton::kP9CameraSmoothed).empty(), L"visible LastCause on absent P7");
			Assert::IsTrue(counters.declines.load() >= 1u, L"decline counter incremented");

			// Negative control (c1): window-short (seq = 14, future 15..16 absent) returns causal P7 with smoothed == false.
			const VpSkeleton::AcquireResult res14 = memo.Acquire(VpSkeleton::kP9CameraSmoothed, 14u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(res14.Ok() && res14.cpu != nullptr && res14.cpuBytes > 0, L"window-short seq=14 serves causal P7");
			CameraMotion dec14;
			uint8_t lead14 = 99;
			Assert::IsTrue(CameraLink::DecodeSmoothedPod(res14.cpu, res14.cpuBytes, dec14, &lead14));
			Assert::IsFalse(dec14.smoothed, L"window-short seq=14 is causal (not smoothed)");
			Assert::AreEqual(0, int(lead14), L"causal fallback records lead == 0");
			Assert::AreEqual(p7[14u].params.h[2], dec14.params.h[2], 1e-9, L"causal fallback preserves raw P7 h[2]");
			Assert::AreEqual(uint64_t(1), counters.causalFallback.load(), L"causalFallback counter incremented");

			// Negative control (c2): laneLead == 0 returns causal P7 even when full window 10..14 exists.
			{
				VpSkeleton::SkeletonMemo memoZero;
				registerP7Map(memoZero, p7);
				CameraLink::P9OwnerCounters zeroCounters;
				Assert::IsTrue(memoZero.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
					CameraLink::kP9OwnerUnit, CameraLink::MakeP9OwnerFill(0, &zeroCounters)) == Reg::Registered);
				const VpSkeleton::AcquireResult r0 = memoZero.Acquire(VpSkeleton::kP9CameraSmoothed, 12u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(r0.Ok());
				CameraMotion dec0;
				uint8_t lead0 = 99;
				Assert::IsTrue(CameraLink::DecodeSmoothedPod(r0.cpu, r0.cpuBytes, dec0, &lead0));
				Assert::IsFalse(dec0.smoothed, L"laneLead == 0 never smooths");
				Assert::AreEqual(0, int(lead0));
				Assert::AreEqual(p7[12u].params.h[2], dec0.params.h[2], 1e-9);
				Assert::AreEqual(uint64_t(1), zeroCounters.causalFallback.load());
				Assert::AreEqual(uint64_t(0), zeroCounters.smoothed.load());
			}

			// Negative control (d): cut boundary at seq = 13 (Reason::Cut) stops smoothing cleanly matching FixedLagSmoother.
			{
				std::map<uint64_t, CameraMotion> p7Cut = p7;
				std::map<uint64_t, CameraMotion> p7NoCut = p7;
				p7Cut[13u].reason = Reason::Cut;
				p7Cut[13u].valid = false;
				p7Cut[14u] = TransRecord(14u, -720.0, 240.0, dt);
				p7NoCut[13u] = TransRecord(13u, -720.0, 240.0, dt);
				p7NoCut[14u] = TransRecord(14u, -720.0, 240.0, dt);

				FixedLagSmoother cutRefSmoother(2), noCutRefSmoother(2);
				for (uint64_t s = 10u; s <= 14u; ++s)
				{
					cutRefSmoother.Push(p7Cut[s]);
					noCutRefSmoother.Push(p7NoCut[s]);
				}
				Params cutRef, noCutRef;
				Assert::IsTrue(cutRefSmoother.Smoothed(12u, cutRef), L"cut-bounded window still smooths past side");
				Assert::IsTrue(noCutRefSmoother.Smoothed(12u, noCutRef));

				VpSkeleton::SkeletonMemo memoCut;
				registerP7Map(memoCut, p7Cut);
				Assert::IsTrue(memoCut.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
					CameraLink::kP9OwnerUnit, CameraLink::MakeP9OwnerFill(2, nullptr)) == Reg::Registered);
				const VpSkeleton::AcquireResult rc = memoCut.Acquire(VpSkeleton::kP9CameraSmoothed, 12u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(rc.Ok());
				CameraMotion decCut;
				Assert::IsTrue(CameraLink::DecodeSmoothedPod(rc.cpu, rc.cpuBytes, decCut, nullptr));
				Assert::IsTrue(decCut.smoothed, L"seq=12 smoothed across past neighbours up to cut at seq=13");
				for (int i = 0; i < 9; ++i)
					Assert::AreEqual(cutRef.h[i], decCut.smoothedParams.h[i], 1e-6, L"cut-bounded P9 matches FixedLagSmoother");
				Assert::IsTrue(std::fabs(decCut.smoothedParams.h[2] - noCutRef.h[2]) > 5.0,
					L"negative control: cut at seq=13 blocks post-cut motion from leaking into seq=12");
			}
		}

		// W23-Audit-Fix1 HIGH-3:
		//  1. LOO spike parity: MakeP9OwnerFill eliminates a +4 px centre spike (matching CameraSmoother::Query),
		//     while the naive FixedLagSmoother negative control leaks > 1.0 px of spike error.
		//  2. Short-queue zero pollution: on a queue with ahead == 0, MakeP9OwnerFill(kMaxCameraLead) serves causal P7
		//     without calling Acquire on out-of-range [seq-4..seq+4] and leaves memo.LastCause(kP7CameraFit) empty.
		//  3. Original pathway isolation: P9OwnerModule::OnStatus emits zero lines on OriginalPathway(host).
		TEST_METHOD(P9OwnerFillLooSpikeParityShortQueueZeroPollutionAndOriginalIsolation)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			const double dt = 1.0 / 24.0;

			// 1. LOO spike parity + naive FixedLagSmoother negative control.
			{
				std::map<uint64_t, CameraMotion> p7;
				const double txList[5] = { 240.0, 240.0, 336.0, 240.0, 240.0 };
				FixedLagSmoother naiveSmoother(2);
				CameraLink::CameraSmoother looSmoother(2);
				for (int i = 0; i < 5; ++i)
				{
					const uint64_t s = 10u + static_cast<uint64_t>(i);
					CameraMotion m = TransRecord(s, txList[i], 0.0, dt);
					m.confidence = 0.9;
					p7[s] = m;
					naiveSmoother.Push(m);
					looSmoother.Push(std::make_shared<CameraMotion>(m));
				}
				Params naiveOut;
				Assert::IsTrue(naiveSmoother.Smoothed(12u, naiveOut));
				CameraLink::SmoothQueryResult looOut;
				Assert::IsTrue(looSmoother.Query(12u, looOut) && looOut.smoothed && looOut.looSpikeFlagged);

				VpSkeleton::SkeletonMemo memo;
				VpSkeleton::OwnerFill p7Fill;
				p7Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					const auto it = p7.find(req.seq);
					if (it == p7.end()) return false;
					uint8_t buf[CameraLink::kRecordPodMaxBytes]{};
					const size_t n = CameraLink::EncodeRecordPod(it->second, buf, sizeof(buf));
					if (n == 0) return false;
					out.bytes.assign(buf, buf + n);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill)) == Reg::Registered);
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
					CameraLink::kP9OwnerUnit, CameraLink::MakeP9OwnerFill(2, nullptr)) == Reg::Registered);

				const VpSkeleton::AcquireResult r = memo.Acquire(VpSkeleton::kP9CameraSmoothed, 12u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(r.Ok());
				CameraMotion dec;
				Assert::IsTrue(CameraLink::DecodeSmoothedPod(r.cpu, r.cpuBytes, dec, nullptr));
				Assert::IsTrue(dec.smoothed);
				Assert::AreEqual(looOut.record->smoothedParams.h[2], dec.smoothedParams.h[2], 1e-6,
					L"HIGH-3: MakeP9OwnerFill matches CameraSmoother::Query LOO spike removal");
				Assert::IsTrue(std::fabs(naiveOut.h[2] - 10.0) > 1.0,
					L"negative control: naive FixedLagSmoother leaks > 1.0 px of the +4 px centre spike");
			}

			// 2. Short queue (ahead == 0): zero out-of-range P7 Acquire calls, zero LastCause(kP7CameraFit) pollution.
			{
				VpSkeleton::SkeletonMemo memo;
				int p7Calls = 0;
				VpSkeleton::OwnerFill p7Fill;
				p7Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					++p7Calls;
					if (req.seq != 10u) return false;
					CameraMotion m = TransRecord(10u, 240.0, 0.0, dt);
					uint8_t buf[CameraLink::kRecordPodMaxBytes]{};
					const size_t n = CameraLink::EncodeRecordPod(m, buf, sizeof(buf));
					out.bytes.assign(buf, buf + n);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(p7Fill)) == Reg::Registered);
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP9CameraSmoothed, VpSkeleton::AcquireForm::Cpu,
					CameraLink::kP9OwnerUnit, CameraLink::MakeP9OwnerFill(int(VpSkeleton::kMaxCameraLead), nullptr)) == Reg::Registered);
				VpSkeleton::QueueWindow w;
				w.wired = VpSkeleton::QueueWindowTerms::kRenderAhead;
				w.current = 10u;
				w.ahead = 0u;
				w.aheadCompute = 0u;
				w.back = 0u;
				memo.SetWindow(w);
				memo.OnSeal(10u);

				const VpSkeleton::AcquireResult r = memo.Acquire(VpSkeleton::kP9CameraSmoothed, 10u, VpSkeleton::AcquireForm::Cpu);
				Assert::IsTrue(r.Ok(), L"short-queue P9 succeeds causally");
				Assert::AreEqual(1, p7Calls, L"short-queue P9 must NOT poll out-of-range [seq-4..seq+4] P7 neighbours");
				Assert::IsTrue(memo.LastCause(VpSkeleton::kP7CameraFit).empty(),
					L"HIGH-3: short-queue P9 must leave SkeletonMemo::LastCause(kP7CameraFit) completely empty");
			}

			// 3. P9OwnerModule::OnStatus Original pathway guard + ResetModulesForTesting re-registration + RAII teardown.
			{
				struct HubAndHostsGuard
				{
					const void* hostA = nullptr;
					const void* hostB = nullptr;
					HubAndHostsGuard(const void* a, const void* b) : hostA(a), hostB(b)
					{
						Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					}
					~HubAndHostsGuard()
					{
						for (const void* h : { hostA, hostB })
						{
							if (!h)
								continue;
							RendererExtension::LifecycleFacts lf;
							lf.host = h;
							lf.kind = RendererExtension::Lifecycle::Shutdown;
							Vpv::Hub::ExtensionHub::Instance().OnLifecycle(lf);
						}
						Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					}
					HubAndHostsGuard(const HubAndHostsGuard&) = delete;
					HubAndHostsGuard& operator=(const HubAndHostsGuard&) = delete;
				};

				int vpvHost = 0;
				int origHost = 0;
				HubAndHostsGuard guard(&vpvHost, &origHost);

				// Verify RegisterP9OwnerModule() survives ResetModulesForTesting() (no latch-once static bool bricking).
				CameraLink::RegisterP9OwnerModule();
				Assert::AreEqual<size_t>(1u, Vpv::Hub::ExtensionHub::Instance().ModuleCount(), L"P9OwnerModule added");
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				Assert::AreEqual<size_t>(0u, Vpv::Hub::ExtensionHub::Instance().ModuleCount(), L"hub cleared");
				CameraLink::RegisterP9OwnerModule();
				Assert::AreEqual<size_t>(1u, Vpv::Hub::ExtensionHub::Instance().ModuleCount(),
					L"RegisterP9OwnerModule must re-register cleanly after ResetModulesForTesting()");

				auto applyPathway = [](const void* h, int code) {
					RendererExtension::LifecycleFacts lf;
					lf.host = h;
					lf.kind = RendererExtension::Lifecycle::SettingsApplied;
					lf.code = code;
					Vpv::Hub::ExtensionHub::Instance().OnLifecycle(lf);
				};
				auto driveEntranceFrame = [](const void* h, int64_t seq) {
					RendererExtension::FrameContext fc;
					fc.host = h;
					fc.phase = RendererExtension::FramePhase::Entrance;
					fc.seq = seq;
					(void)Vpv::Hub::ExtensionHub::Instance().OnFrame(fc);
				};
				auto hasP9Line = [](const std::vector<std::string>& lines) {
					for (const std::string& line : lines)
						if (line.find("p9_camera_smoothed") != std::string::npos)
							return true;
					return false;
				};

				// (a) Positive contrast (lf.code = 0, VP-V active): Entrance frame with no skeleton module records
				// unregistered problem and emits "p9_camera_smoothed_unregistered" in Fallbacks status.
				applyPathway(&vpvHost, 0);
				driveEntranceFrame(&vpvHost, 1);
				RendererExtension::Context vpvCtx;
				vpvCtx.host = &vpvHost;
				std::vector<std::string> vpvLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(vpvCtx, RendererExtension::StatusKind::Fallbacks, vpvLines, nullptr, nullptr);
				Assert::IsTrue(hasP9Line(vpvLines),
					L"positive contrast (lf.code=0): P9OwnerModule::OnStatus MUST emit p9_camera_smoothed fallback line");

				// (b) Same-host switch to Original (lf.code = 1) while m_hostProblems[&vpvHost] is populated:
				// OnStatus must emit zero p9_camera_smoothed lines.
				applyPathway(&vpvHost, 1);
				std::vector<std::string> switchedOrigLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(vpvCtx, RendererExtension::StatusKind::Fallbacks, switchedOrigLines, nullptr, nullptr);
				Assert::IsFalse(hasP9Line(switchedOrigLines),
					L"HIGH-3: switching host to Original (lf.code=1) suppresses P9OwnerModule::OnStatus even with recorded state");

				// (c) Dedicated Original host (lf.code = 1 from start): OnFrame + OnStatus both stay completely inert.
				applyPathway(&origHost, 1);
				driveEntranceFrame(&origHost, 1);
				RendererExtension::Context origCtx;
				origCtx.host = &origHost;
				std::vector<std::string> origLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(origCtx, RendererExtension::StatusKind::Fallbacks, origLines, nullptr, nullptr);
				Assert::IsFalse(hasP9Line(origLines),
					L"HIGH-3: P9OwnerModule::OnStatus must emit zero lines on OriginalPathway(host)");
				// Switching origHost to lf.code = 0 without another OnFrame confirms OnFrame also skipped Original.
				applyPathway(&origHost, 0);
				std::vector<std::string> afterOrigLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(origCtx, RendererExtension::StatusKind::Fallbacks, afterOrigLines, nullptr, nullptr);
				Assert::IsFalse(hasP9Line(afterOrigLines),
					L"P9OwnerModule::OnFrame must record zero state while host is on OriginalPathway");
			}
		}
	};

	namespace
	{
		struct Grid
		{
			int gw, gh;
			double bs;
			Rect pic;
			std::vector<float> fx, fy, trust;
			std::vector<uint8_t> label;

			Grid(int w, int h, double blockSize)
				: gw(w), gh(h), bs(blockSize), fx(static_cast<size_t>(w) * h, 0.f), fy(static_cast<size_t>(w) * h, 0.f),
				trust(static_cast<size_t>(w) * h, 1.f), label(static_cast<size_t>(w) * h, 0)
			{
				pic.left = 0; pic.top = 0;
				pic.right = static_cast<int>(w * blockSize);
				pic.bottom = static_cast<int>(h * blockSize);
			}

			void Patch(int x0, int y0, int w, int h, float dx, float dy)
			{
				for (int y = y0; y < y0 + h; ++y)
					for (int x = x0; x < x0 + w; ++x)
					{
						const size_t i = static_cast<size_t>(y) * gw + x;
						label[i] = 2; fx[i] = dx; fy[i] = dy;
					}
			}

			ObjectInput Input(uint64_t seed = 1234) const
			{
				ObjectInput in;
				in.gridW = gw; in.gridH = gh; in.blockSize = bs; in.picture = pic;
				in.fwdX = fx.data(); in.fwdY = fy.data(); in.trust = trust.data(); in.label = label.data();
				in.precisionPx = 1.0; in.seed = seed;
				return in;
			}
		};

		int CountNonZero(const std::vector<uint8_t>& v)
		{
			int n = 0;
			for (size_t i = 0; i < v.size(); ++i) if (v[i]) ++n;
			return n;
		}
	}

	TEST_CLASS(CameraObjectsTests)
	{
	public:
		TEST_METHOD(SinglePatchTranslation)
		{
			Grid g(48, 27, 16.0);
			g.Patch(10, 5, 5, 4, 12.f, -3.f);
			ObjectTracker t;
			std::vector<uint8_t> ids;
			const std::vector<ObjectModel> objs = t.Update(g.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(1), objs.size(), L"one object");
			Assert::IsTrue(objs[0].type == ModelType::Translation, L"translation");
			Assert::AreEqual(12.0, objs[0].h[2], 0.1, L"tx");
			Assert::AreEqual(-3.0, objs[0].h[5], 0.1, L"ty");
			Assert::AreEqual(20u, objs[0].blocks, L"blocks");
			Assert::AreEqual(size_t(48 * 27), ids.size(), L"id grid size");
			Assert::AreEqual(20, CountNonZero(ids), L"exactly the patch");
			for (int y = 5; y < 9; ++y)
				for (int x = 10; x < 15; ++x)
					Assert::AreEqual(int(objs[0].id), int(ids[y * 48 + x]), L"patch block id");
			// centroid: block centres (x+0.5)*16 - 384 over x=10..14 -> 12.5*16-384 = -184
			Assert::AreEqual(12.5 * 16.0 - 384.0, objs[0].cx, 1e-6, L"cx");
			Assert::AreEqual(7.0 * 16.0 - 216.0, objs[0].cy, 1e-6, L"cy");
		}

		TEST_METHOD(TwoPatchesTwoIdsPersistent)
		{
			Grid g(48, 27, 16.0);
			g.Patch(8, 4, 5, 4, 12.f, -3.f);
			g.Patch(30, 15, 5, 4, -20.f, 6.f);
			ObjectTracker t;
			std::vector<uint8_t> ids;
			std::vector<ObjectModel> objs = t.Update(g.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(2), objs.size(), L"two objects");
			bool have1 = false, have2 = false;
			uint8_t idA = 0, idB = 0;
			for (size_t i = 0; i < objs.size(); ++i)
			{
				if (objs[i].id == 1) have1 = true;
				if (objs[i].id == 2) have2 = true;
				if (std::fabs(objs[i].h[2] - 12.0) < 0.5) idA = objs[i].id; else idB = objs[i].id;
			}
			Assert::IsTrue(have1 && have2, L"ids 1 and 2");

			// Next call: patches moved by (about) their motion, one block over.
			Grid g2(48, 27, 16.0);
			g2.Patch(9, 4, 5, 4, 12.f, -3.f);
			g2.Patch(29, 15, 5, 4, -20.f, 6.f);
			objs = t.Update(g2.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(2), objs.size(), L"two objects again");
			for (size_t i = 0; i < objs.size(); ++i)
			{
				const uint8_t expect = (std::fabs(objs[i].h[2] - 12.0) < 0.5) ? idA : idB;
				Assert::AreEqual(int(expect), int(objs[i].id), L"id persists");
			}
			Assert::AreEqual(40, CountNonZero(ids), L"both patches labelled");
		}

		TEST_METHOD(IsolatedBlockBelowMinSupport)
		{
			Grid g(48, 27, 16.0);
			g.Patch(20, 10, 1, 1, 9.f, 9.f);
			ObjectTracker t;
			std::vector<uint8_t> ids;
			const std::vector<ObjectModel> objs = t.Update(g.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(0), objs.size(), L"none");
			Assert::AreEqual(0, CountNonZero(ids), L"no ids");
		}

		TEST_METHOD(ScatteredSetRejected)
		{
			Grid g(48, 27, 16.0);
			for (int j = 0; j < 4; ++j)
				for (int i = 0; i < 5; ++i)
					g.Patch(2 + i * 9, 2 + j * 6, 1, 1, 12.f, -3.f);
			ObjectTracker t;
			std::vector<uint8_t> ids;
			const std::vector<ObjectModel> objs = t.Update(g.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(0), objs.size(), L"non-compact rejected");
			Assert::AreEqual(0, CountNonZero(ids), L"no ids");
		}

		TEST_METHOD(MaxObjectsLimits)
		{
			Grid g(48, 27, 16.0);
			g.Patch(8, 4, 5, 4, 12.f, -3.f);
			g.Patch(30, 15, 5, 4, -20.f, 6.f);
			ObjectConfig cfg;
			cfg.maxObjects = 1;
			ObjectTracker t;
			std::vector<uint8_t> ids;
			const std::vector<ObjectModel> objs = t.Update(g.Input(), cfg, ids);
			Assert::AreEqual(size_t(1), objs.size(), L"limited");
			Assert::AreEqual(20, CountNonZero(ids), L"one patch only");
		}

		TEST_METHOD(UntrustedAndOutsideBlocksIgnored)
		{
			Grid g(48, 27, 16.0);
			g.Patch(10, 5, 5, 4, 12.f, -3.f);
			for (int y = 5; y < 9; ++y)
				for (int x = 10; x < 15; ++x)
					g.trust[y * 48 + x] = 0.f;
			ObjectTracker t;
			std::vector<uint8_t> ids;
			Assert::AreEqual(size_t(0), t.Update(g.Input(), ObjectConfig(), ids).size(), L"zero trust ignored");
		}

		TEST_METHOD(Deterministic)
		{
			Grid g(48, 27, 16.0);
			g.Patch(8, 4, 5, 4, 12.f, -3.f);
			g.Patch(30, 15, 6, 5, -20.f, 6.f);
			ObjectTracker a, b;
			std::vector<uint8_t> ia, ib;
			const std::vector<ObjectModel> oa = a.Update(g.Input(77), ObjectConfig(), ia);
			const std::vector<ObjectModel> ob = b.Update(g.Input(77), ObjectConfig(), ib);
			Assert::IsTrue(ia == ib, L"same ids");
			Assert::AreEqual(oa.size(), ob.size(), L"same count");
			for (size_t i = 0; i < oa.size(); ++i)
			{
				Assert::AreEqual(int(oa[i].id), int(ob[i].id), L"same id");
				Assert::AreEqual(oa[i].h[2], ob[i].h[2], 0.0, L"same tx");
				Assert::AreEqual(oa[i].h[5], ob[i].h[5], 0.0, L"same ty");
			}
		}

		TEST_METHOD(LargerGridWorks)
		{
			Grid g(480, 270, 16.0);
			Assert::AreEqual(7680, g.pic.Width(), L"picture width");
			g.Patch(100, 60, 40, 35, 12.f, -3.f);   // 1400 blocks > min support (1296)
			ObjectTracker t;
			std::vector<uint8_t> ids;
			const std::vector<ObjectModel> objs = t.Update(g.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(1), objs.size(), L"one object");
			Assert::AreEqual(12.0, objs[0].h[2], 0.1, L"tx");
			Assert::AreEqual(1400u, objs[0].blocks, L"blocks");
			Assert::AreEqual(1400, CountNonZero(ids), L"ids");
			// An 800-block patch is below the share-derived minimum for this grid.
			Grid g2(480, 270, 16.0);
			g2.Patch(100, 60, 40, 20, 12.f, -3.f);
			ObjectTracker t2;
			Assert::AreEqual(size_t(0), t2.Update(g2.Input(), ObjectConfig(), ids).size(), L"below share");
		}

		TEST_METHOD(AffineObjectDetected)
		{
			Grid g(48, 27, 16.0);
			// Expanding object: displacement grows with distance from the patch centre.
			for (int y = 5; y < 15; ++y)
				for (int x = 10; x < 20; ++x)
				{
					const size_t i = static_cast<size_t>(y) * 48 + x;
					g.label[i] = 2;
					g.fx[i] = static_cast<float>((x - 14.5) * 3.0);
					g.fy[i] = static_cast<float>((y - 9.5) * 3.0);
				}
			ObjectConfig cfg;
			cfg.relThreshold = 1.0;   // let the translation hypothesis accept the whole patch
			ObjectTracker t;
			std::vector<uint8_t> ids;
			const std::vector<ObjectModel> objs = t.Update(g.Input(), cfg, ids);
			Assert::AreEqual(size_t(1), objs.size(), L"one object");
			Assert::IsTrue(objs[0].type == ModelType::Affine, L"affine chosen");
		}

		TEST_METHOD(ResetRestartsIds)
		{
			Grid g(48, 27, 16.0);
			g.Patch(8, 4, 5, 4, 12.f, -3.f);
			ObjectTracker t;
			std::vector<uint8_t> ids;
			t.Update(g.Input(), ObjectConfig(), ids);
			t.Reset();
			const std::vector<ObjectModel> objs = t.Update(g.Input(), ObjectConfig(), ids);
			Assert::AreEqual(size_t(1), objs.size(), L"object");
			Assert::AreEqual(1, int(objs[0].id), L"ids restart at 1");
		}
	};

	namespace
	{
		float Tex(int x, int y)
		{
			uint32_t h = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u + 1442695041u;
			h = (h ^ (h >> 13)) * 1274126177u;
			h ^= h >> 16;
			h *= 2246822519u;
			h ^= h >> 13;
			return static_cast<float>(h & 0xFFFFu) * (255.0f / 65536.0f);
		}

		struct ImagePair
		{
			int w, h;
			std::vector<float> prev, cur;
			explicit ImagePair(int width = 640, int height = 360, int sx = 7, int sy = -3)
				: w(width), h(height), prev(static_cast<size_t>(width) * height), cur(static_cast<size_t>(width) * height)
			{
				for (int y = 0; y < h; ++y)
					for (int x = 0; x < w; ++x)
					{
						prev[static_cast<size_t>(y) * w + x] = Tex(x, y);
						cur[static_cast<size_t>(y) * w + x] = Tex(x - sx, y - sy);
					}
			}
			Rect Picture() const
			{
				Rect r; r.left = 0; r.top = 0; r.right = w; r.bottom = h;
				return r;
			}
			void Fill(std::vector<float>& img, int x0, int y0, int n, float v)
			{
				for (int y = y0; y < y0 + n; ++y)
					for (int x = x0; x < x0 + n; ++x)
						img[static_cast<size_t>(y) * w + x] = v;
			}
		};

		Params Translate(double tx, double ty)
		{
			Params p;
			p.type = ModelType::Translation;
			p.h[2] = tx; p.h[5] = ty;
			return p;
		}
	}

	TEST_CLASS(CameraResidualTests)
	{
	public:
		TEST_METHOD(PureTranslationHasNoResidualInside)
		{
			ImagePair im;
			std::vector<float> share;
			const int gw = 40, gh = 23;
			Assert::IsTrue(PixelResidualReference(im.prev.data(), im.cur.data(), im.w, im.h, Translate(7, -3),
				im.Picture(), gw, gh, 16.0, 3.0, 1.0, share), L"ok");
			Assert::AreEqual(size_t(gw * gh), share.size(), L"size");
			for (int by = 0; by < gh - 1; ++by)
				for (int bx = 1; bx < gw; ++bx)
					Assert::IsTrue(share[by * gw + bx] < 0.02f, L"interior block clean");
		}

		TEST_METHOD(TinyFastMoverIsFlagged)
		{
			ImagePair im;
			im.Fill(im.prev, 304, 176, 6, 1000.f);
			im.Fill(im.cur, 306, 178, 6, 1000.f);
			std::vector<float> share;
			const int gw = 40, gh = 23;
			Assert::IsTrue(PixelResidualReference(im.prev.data(), im.cur.data(), im.w, im.h, Translate(7, -3),
				im.Picture(), gw, gh, 16.0, 3.0, 1.0, share), L"ok");
			Assert::IsTrue(share[11 * gw + 19] >= 0.1f, L"patch block flagged");
			Assert::IsTrue(share[5 * gw + 5] < 0.02f, L"far block clean");
			Assert::IsTrue(share[17 * gw + 30] < 0.02f, L"another far block clean");
		}

		TEST_METHOD(WrongCameraGivesLargeShares)
		{
			ImagePair im;
			std::vector<float> share;
			const int gw = 40, gh = 23;
			Assert::IsTrue(PixelResidualReference(im.prev.data(), im.cur.data(), im.w, im.h, Translate(0, 0),
				im.Picture(), gw, gh, 16.0, 3.0, 1.0, share), L"ok");
			int big = 0;
			for (size_t i = 0; i < share.size(); ++i) if (share[i] > 0.5f) ++big;
			Assert::IsTrue(big > static_cast<int>(share.size()) * 9 / 10, L"most blocks differ");
		}

		TEST_METHOD(HugeThresholdGivesZeros)
		{
			ImagePair im;
			std::vector<float> share;
			Assert::IsTrue(PixelResidualReference(im.prev.data(), im.cur.data(), im.w, im.h, Translate(0, 0),
				im.Picture(), 40, 23, 16.0, 1e9, 1.0, share), L"ok");
			for (size_t i = 0; i < share.size(); ++i) Assert::AreEqual(0.0f, share[i], 0.0f, L"zero");
		}

		TEST_METHOD(SingularCameraFails)
		{
			ImagePair im;
			Params bad;
			for (int i = 0; i < 9; ++i) bad.h[i] = 0.0;
			std::vector<float> share(5, 1.0f);
			Assert::IsFalse(PixelResidualReference(im.prev.data(), im.cur.data(), im.w, im.h, bad,
				im.Picture(), 40, 23, 16.0, 3.0, 1.0, share), L"fails");
			Assert::AreEqual(size_t(40 * 23), share.size(), L"sized");
			for (size_t i = 0; i < share.size(); ++i) Assert::AreEqual(0.0f, share[i], 0.0f, L"zero");
		}

		TEST_METHOD(NonIntegerBlockSizeAndPartialBlocks)
		{
			ImagePair im;
			std::vector<float> share;
			const double bs = 20.5;
			const int gw = static_cast<int>(std::ceil(640 / bs)), gh = static_cast<int>(std::ceil(360 / bs));
			Assert::IsTrue(PixelResidualReference(im.prev.data(), im.cur.data(), im.w, im.h, Translate(7, -3),
				im.Picture(), gw, gh, bs, 3.0, 1.0, share), L"ok");
			Assert::IsTrue(share[5 * gw + 5] < 0.02f, L"interior clean");
			for (size_t i = 0; i < share.size(); ++i) Assert::IsTrue(share[i] >= 0.0f && share[i] <= 1.0f, L"in range");
		}

		// GAP-16 (Batch 3):
		// (a) Step-change in Rotation3D angular motion at 1920x1080 vs 3840x2160 produces non-zero smoother lag
		//     whose normalized angular/corner response agrees within <= 5% (GlobalModelGeometry.cpp:382, 655 sigmaV scaling).
		// (b) Both FixedLagSmoother (GlobalModelTemporal.cpp:321-331) and CameraSmoother (CameraSmoother.cpp:157-169)
		//     demote a projective homography with corner w <= 0.05 to ModelType::Affine (h[6] == 0, h[7] == 0).
		BEGIN_TEST_METHOD_ATTRIBUTE(Rotation3DStepChangeHighResSigmaVParityAndSmootherCornerWDemotesToAffine)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Rotation3DStepChangeHighResSigmaVParityAndSmootherCornerWDemotesToAffine)
		{
			const double dt = 1.0 / 24.0;
			const Rect pic1080{ 0, 0, 1920, 1080 };
			const Rect pic4K{ 0, 0, 3840, 2160 };

			// (a) Non-anchored convex accelerating Rotation3D sequence {1, 2, 3, 6, 10} * (0.002, -0.003, 0.001):
			//     both adjacent jumps diff(2, 3) and diff(3, 4) exceed 2 * thrPx (anchored == false at seq = 3),
			//     yielding > 2.0 px corner lag at 1080p while testing sigmaV 1080p-vs-4K <= 5% parity.
			static const double kAccelMult[5] = { 1.0, 2.0, 3.0, 6.0, 10.0 };
			const Params rawSeq3_1080 = ComposeRotation3D(
				kAccelMult[2] * 0.002, kAccelMult[2] * -0.003, kAccelMult[2] * 0.001, 1200.0);

			FixedLagSmoother sm1080(2), sm4K(2);
			for (uint64_t s = 1; s <= 5; ++s)
			{
				const double m = kAccelMult[s - 1];
				CameraMotion m1080, m4K;
				m1080.seq = m4K.seq = s;
				m1080.pairFrom = m4K.pairFrom = s - 1;
				m1080.pairTo = m4K.pairTo = s;
				m1080.pairSeconds = m4K.pairSeconds = dt;
				m1080.valid = m4K.valid = true;
				m1080.reason = m4K.reason = Reason::Ok;
				m1080.confidence = m4K.confidence = 0.9;
				m1080.picture = pic1080; m1080.params = ComposeRotation3D(m * 0.002, m * -0.003, m * 0.001, 1200.0);
				m4K.picture = pic4K; m4K.params = ComposeRotation3D(m * 0.002, m * -0.003, m * 0.001, 2400.0);
				sm1080.Push(m1080);
				sm4K.Push(m4K);
			}

			Params out1080, out4K;
			Assert::IsTrue(sm1080.Smoothed(3, out1080), L"1080p step-change Rotation3D smooths at seq=3");
			Assert::IsTrue(sm4K.Smoothed(3, out4K), L"4K step-change Rotation3D smooths at seq=3");
			Assert::AreEqual(int(ModelType::Rotation3D), int(out1080.type));
			Assert::AreEqual(int(ModelType::Rotation3D), int(out4K.type));

			double rawDx1080 = 0, rawDy1080 = 0, smDx1080 = 0, smDy1080 = 0, smDx4K = 0, smDy4K = 0;
			Displacement(rawSeq3_1080, 960.0, 540.0, &rawDx1080, &rawDy1080);
			Displacement(out1080, 960.0, 540.0, &smDx1080, &smDy1080);
			Displacement(out4K, 1920.0, 1080.0, &smDx4K, &smDy4K);
			Assert::IsTrue(std::hypot(rawDx1080 - smDx1080, rawDy1080 - smDy1080) > 2.0,
				L"step change must produce non-zero temporal smoother lag (> 2 px at 1080p corner)");

			const double norm1080 = std::hypot(smDx1080, smDy1080) / Diagonal(pic1080);
			const double norm4K = std::hypot(smDx4K, smDy4K) / Diagonal(pic4K);
			Assert::IsTrue(norm1080 > 1e-3);
			const double relDelta = std::fabs(norm4K - norm1080) / norm1080;
			Assert::IsTrue(relDelta <= 0.05,
				L"1080p vs 4K normalized Rotation3D step-response lag must agree within <= 5%");

			// (b) Projective homography with TL corner w = 0.048 <= 0.05 (degenerate projective warp, valid least-squares Affine):
			//     Verify BOTH FixedLagSmoother and CameraSmoother demote smoothed output to ModelType::Affine (h[6]==0, h[7]==0).
			Params degProj;
			degProj.type = ModelType::Homography;
			degProj.h[0] = 1.0; degProj.h[1] = 0.0; degProj.h[2] = 0.0;
			degProj.h[3] = 0.0; degProj.h[4] = 1.0; degProj.h[5] = 0.0;
			degProj.h[6] = 0.476 / 960.0;
			degProj.h[7] = 0.476 / 540.0;
			degProj.h[8] = 1.0;   // at TL (-960, -540), w = 1.0 - 0.476 - 0.476 = 0.048 <= 0.05
			const double wTl = degProj.h[6] * (-960.0) + degProj.h[7] * (-540.0) + degProj.h[8];
			Assert::IsTrue(wTl > 0.0 && wTl <= 0.05, L"fixture: TL corner w in (0, 0.05]");
			Assert::IsTrue(IsDegenerate(degProj, pic1080), L"fixture: projective homography with w=0.048 is degenerate");

			FixedLagSmoother degTemporal(1);
			CameraLink::CameraSmoother degLink(1);
			for (uint64_t s = 1; s <= 3; ++s)
			{
				auto rec = std::make_shared<CameraMotion>();
				rec->seq = s;
				rec->pairFrom = s - 1;
				rec->pairTo = s;
				rec->pairSeconds = dt;
				rec->valid = true;
				rec->reason = Reason::Ok;
				rec->confidence = 0.9;
				rec->picture = pic1080;
				rec->params = degProj;
				degTemporal.Push(*rec);
				degLink.Push(rec);
			}

			Params temporalDemoted;
			Assert::IsTrue(degTemporal.Smoothed(2, temporalDemoted),
				L"FixedLagSmoother must succeed via Affine fallback on w<=0.05 projective window");
			Assert::AreEqual(int(ModelType::Affine), int(temporalDemoted.type),
				L"FixedLagSmoother must demote degenerate projective window to ModelType::Affine");
			Assert::AreEqual(0.0, temporalDemoted.h[6], 0.0);
			Assert::AreEqual(0.0, temporalDemoted.h[7], 0.0);
			Assert::IsFalse(IsDegenerate(temporalDemoted, pic1080));

			CameraLink::SmoothQueryResult linkDemoted;
			Assert::IsTrue(degLink.Query(2, linkDemoted) && linkDemoted.smoothed && linkDemoted.record != nullptr,
				L"CameraSmoother must succeed via Affine fallback on w<=0.05 projective window");
			Assert::AreEqual(int(ModelType::Affine), int(linkDemoted.record->smoothedParams.type),
				L"CameraSmoother must demote degenerate projective window to ModelType::Affine");
			Assert::AreEqual(0.0, linkDemoted.record->smoothedParams.h[6], 0.0);
			Assert::AreEqual(0.0, linkDemoted.record->smoothedParams.h[7], 0.0);
			Assert::IsFalse(IsDegenerate(linkDemoted.record->smoothedParams, pic1080));
		}
	};
}
