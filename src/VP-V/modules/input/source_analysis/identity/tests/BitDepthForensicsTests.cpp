// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/identity/SourceIdPipeline.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainLines.h>
#include <VP-V/modules/input/source_analysis/identity/shared/BitDepthForensics.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace BitDepthForensicsTestNs
{
	using namespace SourceIdentity::Forensics;

	struct DetRng
	{
		uint32_t state;
		explicit DetRng(uint32_t seed) : state(seed) {}
		double Uniform()
		{
			state = state * 1664525u + 1013904223u;
			return static_cast<double>(state >> 8) / 16777216.0;
		}
		int Int(int lo, int hiInclusive)
		{
			return lo + static_cast<int>(Uniform() * static_cast<double>(hiInclusive - lo + 1)) % (hiInclusive - lo + 1);
		}
		double Normal()
		{
			const double u1 = (std::max)(1e-12, Uniform());
			return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * kPi * Uniform());
		}
	};

	static std::vector<double> MakeField(int w, int h, uint32_t seed)
	{
		DetRng rng(seed);
		std::vector<double> img(static_cast<size_t>(w) * static_cast<size_t>(h));
		for (int y = 0; y < h; ++y)
		{
			const double ny = static_cast<double>(y) / static_cast<double>(h);
			for (int x = 0; x < w; ++x)
			{
				const double nx = static_cast<double>(x) / static_cast<double>(w);
				double v = 0.08 + 0.78 * (0.65 * nx + 0.35 * ny) +
					0.06 * std::sin(2.0 * kPi * 3.0 * nx) * std::cos(2.0 * kPi * 2.0 * ny);
				if (x > w / 2 && y > h / 2)
					v += 0.03 * std::sin(2.0 * kPi * 21.0 * nx + 17.0 * ny) + 0.002 * rng.Normal();
				img[static_cast<size_t>(y) * w + x] = (std::max)(0.0, (std::min)(1.0, v));
			}
		}
		return img;
	}

	static void AccumulatePlane(const std::vector<uint16_t>& p, int w, int h, uint32_t (&hist)[1024], SmoothLatticeInput& lat)
	{
		std::memset(hist, 0, sizeof(hist));
		lat = SmoothLatticeInput{};
		for (int y = 1; y + 1 < h; ++y)
		{
			const size_t row = static_cast<size_t>(y) * w;
			for (int x = 1; x + 1 < w; ++x)
			{
				const int c = p[row + x];
				if (c >= 0 && c < 1024)
				{
					++hist[c];
					if (c != 0 && c != 16 && c != 64 && c != 940 && c != 1023)
						++lat.msbLsbTable[(c >> 8) & 3][c & 3];
				}
				const int d1x = std::abs(static_cast<int>(p[row + x + 1]) - c);
				const int gy0 = std::abs(static_cast<int>(p[row + w + x]) - static_cast<int>(p[row - w + x]));
				const int gy1 = std::abs(static_cast<int>(p[row + w + x + 1]) - static_cast<int>(p[row - w + x + 1]));
				if (d1x >= 1 && d1x <= 8 && gy0 <= 4 && gy1 <= 4)
					++lat.d1Counts[d1x - 1];
			}
		}
	}

	static SourceIdentity::Chain::LineSnapshot MakeQ6SnapshotFromPlane(const std::vector<uint16_t>& q6Plane, int w, int h)
	{
		const SourceIdentity::Chain::LineRect active{ 0, 0, w, h };
		const SourceIdentity::Chain::LinePlan plan = SourceIdentity::Chain::LineSampler::Plan(active, 1u);
		SourceIdentity::Chain::LineSnapshot snap;
		const bool ok = SourceIdentity::Chain::CaptureLines(
			plan, q6Plane.data(), static_cast<std::ptrdiff_t>(w), 1.0, snap, SourceIdentity::Chain::kSnapshotFracBits);
		Assert::IsTrue(ok, L"CaptureLines Q6 snapshot");
		return snap;
	}

	TEST_CLASS(BitDepthForensicsTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(PositivePathways_And_500SeedNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PositivePathways_And_500SeedNegativeControls)
		{
			const int W = 640, H = 360;
			const auto base = MakeField(W, H, 1001u);
			uint32_t hist[1024];
			SmoothLatticeInput lat;

			std::vector<uint16_t> pZero(base.size()), pMsb(base.size()), pUnorm(base.size()), pGrain10(base.size());
			DetRng rng(909u);
			for (size_t i = 0; i < base.size(); ++i)
			{
				pZero[i] = static_cast<uint16_t>((16 + static_cast<int>(std::lround(base[i] * 219.0))) << 2);
				const uint32_t x8 = static_cast<uint32_t>(std::lround(base[i] * 255.0));
				pMsb[i] = static_cast<uint16_t>((x8 << 2) | (x8 >> 6));
				pUnorm[i] = static_cast<uint16_t>((x8 * 1023u + 127u) / 255u);
				pGrain10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(64.0 + base[i] * 876.0 + 8.0 * rng.Normal())))));
			}
			pZero[12345] = 501u;
			AccumulatePlane(pZero, W, H, hist, lat);
			Assert::IsTrue(EvaluateCombBank(hist).detected);
			Assert::IsTrue(EvaluateSmoothStepLattice(lat, 64.0).stepDetected, L"8-bit step depletion detected on smooth regions");

			AccumulatePlane(pMsb, W, H, hist, lat);
			const auto cbMsb = EvaluateCombBank(hist);
			Assert::IsTrue(cbMsb.detected && cbMsb.origin == BitDepthOrigin::EightBitMsbRep);
			Assert::IsTrue(EvaluateSmoothStepLattice(lat, cbMsb.effectiveRungs).msbRepDetected);

			AccumulatePlane(pUnorm, W, H, hist, lat);
			const auto cbU = EvaluateCombBank(hist);
			Assert::IsTrue(cbU.detected && std::fabs(cbU.quantStepCodes - (1023.0 / 255.0)) < 0.01);

			for (uint32_t seed = 1; seed <= 500; ++seed)
			{
				DetRng cgRng(seed * 7919u);
				uint32_t cgHist[1024] = {};
				for (int k = 0; k < 20; ++k)
					cgHist[cgRng.Int(65, 939)] += static_cast<uint32_t>(500000.0 / (k + 1.0));
				Assert::IsFalse(EvaluateCombBank(cgHist).detected);
			}

			AccumulatePlane(pGrain10, W, H, hist, lat);
			const auto cbG = EvaluateCombBank(hist);
			const auto slG = EvaluateSmoothStepLattice(lat, cbG.effectiveRungs);
			Assert::IsFalse(cbG.detected || slG.stepDetected || slG.msbRepDetected);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Q6SnapshotCombAvoidsStructuralZeroCollapseAndPreserves12Bit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Q6SnapshotCombAvoidsStructuralZeroCollapseAndPreserves12Bit)
		{
			const int W = 640, H = 360;
			const auto base = MakeField(W, H, 2026u);
			DetRng rng(4242u);

			std::vector<uint16_t> q6Clean8In10(base.size());
			std::vector<uint16_t> q6Noisy8In10(base.size());
			std::vector<uint16_t> q6Native10(base.size());
			std::vector<uint16_t> q6Native12(base.size());
			std::vector<uint16_t> q6EightIn12(base.size());

			for (size_t i = 0; i < base.size(); ++i)
			{
				const int c8 = 16 + static_cast<int>(std::lround(base[i] * 219.0));
				const int c10Clean = c8 << 2;
				const int c10Noisy = (std::max)(64, (std::min)(940, static_cast<int>(std::lround(static_cast<double>(c10Clean) + 0.8 * rng.Normal()))));
				const int c10Native = (std::max)(64, (std::min)(940, static_cast<int>(std::lround(64.0 + base[i] * 876.0 + 3.5 * rng.Normal()))));
				const int c12Native = (std::max)(256, (std::min)(3760, static_cast<int>(std::lround(256.0 + base[i] * 3504.0 + 14.0 * rng.Normal()))));
				const int c12From8 = (std::max)(256, (std::min)(3760, static_cast<int>(std::lround(static_cast<double>(c8 << 4) + 2.4 * rng.Normal()))));

				q6Clean8In10[i] = static_cast<uint16_t>(c10Clean << 6);
				q6Noisy8In10[i] = static_cast<uint16_t>(c10Noisy << 6);
				q6Native10[i] = static_cast<uint16_t>(c10Native << 6);
				q6Native12[i] = static_cast<uint16_t>(c12Native << 4);
				q6EightIn12[i] = static_cast<uint16_t>(c12From8 << 4);
			}

			const auto cbClean8 = SourceIdentity::Chain::EvaluateSnapshotComb(MakeQ6SnapshotFromPlane(q6Clean8In10, W, H));
			Assert::IsTrue(cbClean8.detected, L"Clean 8-in-10 Q6 comb detected");
			Assert::AreEqual(4.0, cbClean8.quantStepCodes, 1e-6, L"Clean 8-in-10 Q6 quantStepCodes == 4.0");

			const auto cbNoisy8 = SourceIdentity::Chain::EvaluateSnapshotComb(MakeQ6SnapshotFromPlane(q6Noisy8In10, W, H));
			Assert::IsTrue(cbNoisy8.detected, L"Noisy sigma10=0.8 8-in-10 Q6 comb must NOT suffer 4x structural-zero SNR collapse");
			Assert::AreEqual(4.0, cbNoisy8.quantStepCodes, 1e-6, L"Noisy 8-in-10 Q6 quantStepCodes == 4.0");
			Assert::IsTrue(cbNoisy8.origin == BitDepthOrigin::EightBitReencoded || cbNoisy8.origin == BitDepthOrigin::EightBitZeroPad);

			const auto cbNat10 = SourceIdentity::Chain::EvaluateSnapshotComb(MakeQ6SnapshotFromPlane(q6Native10, W, H));
			Assert::IsFalse(cbNat10.detected, L"Negative control: genuine 10-bit + grain Q6 must not trigger 8-bit comb");
			Assert::AreEqual(1.0, cbNat10.quantStepCodes, 1e-6, L"Genuine 10-bit Q6 reports quantStepCodes == 1.0 (never 0.25)");

			const auto cbNat12 = SourceIdentity::Chain::EvaluateSnapshotComb(MakeQ6SnapshotFromPlane(q6Native12, W, H));
			Assert::IsFalse(cbNat12.detected, L"Negative control: genuine 12-bit + grain Q6 must not trigger 8-bit comb");
			Assert::AreEqual(0.25, cbNat12.quantStepCodes, 1e-6, L"Genuine 12-bit Q6 preserves 4096-bin quantStepCodes == 0.25");

			const auto cb8In12 = SourceIdentity::Chain::EvaluateSnapshotComb(MakeQ6SnapshotFromPlane(q6EightIn12, W, H));
			Assert::IsTrue(cb8In12.detected, L"Noisy 8-bit in 12-bit Q6 with sub-10-bit noise detected on 4096-bin comb");
			Assert::AreEqual(4.0, cb8In12.quantStepCodes, 1e-6);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(QualityViewPreservesMeasuredEffectiveBitsWhenForensicOriginUnlatched)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QualityViewPreservesMeasuredEffectiveBitsWhenForensicOriginUnlatched)
		{
			SourceIdentity::Record unlatchedRec;
			unlatchedRec.unitVersion = SourceIdentity::kUnitVersion;
			unlatchedRec.timeUs = 100000;
			unlatchedRec.maxAgeUs = 500000;
			unlatchedRec.tier = 2;
			unlatchedRec.level = 0.90f;
			unlatchedRec.latched = static_cast<uint8_t>(1u << static_cast<unsigned>(SourceIdentity::Field::Quality));
			Assert::AreEqual<uint8_t>(0u, unlatchedRec.bitDepthOrigin);

			SourceIdentity::ClassicalQuality snap8;
			snap8.reading = true;
			snap8.bitrateQuality = 0.85;
			snap8.effectiveBits = 8.0;
			const SourceIdentity::QualityView view8 = SourceIdentity::View(&unlatchedRec, snap8, true, 100000);
			Assert::IsTrue(view8.origin == SourceIdentity::QualityOrigin::Consensus);
			Assert::AreEqual(8.0, view8.effectiveBits, 1e-6, L"Unlatched forensic origin preserves measured 8.0 effectiveBits");
			Assert::AreEqual(4.0, view8.quantStepCodes, 1e-6, L"Unlatched forensic origin preserves 2^(10-8) == 4.0 quantStepCodes");
			Assert::AreEqual<uint8_t>(0u, view8.bitDepthOrigin);

			SourceIdentity::ClassicalQuality snap12;
			snap12.reading = true;
			snap12.bitrateQuality = 0.95;
			snap12.effectiveBits = 12.0;
			const SourceIdentity::QualityView view12 = SourceIdentity::View(&unlatchedRec, snap12, true, 100000);
			Assert::AreEqual(12.0, view12.effectiveBits, 1e-6, L"Unlatched forensic origin preserves measured 12.0 DV effectiveBits");
			Assert::AreEqual(0.25, view12.quantStepCodes, 1e-6, L"Unlatched forensic origin preserves 0.25 DV quantStepCodes");

			SourceIdentity::Record latchedRec = unlatchedRec;
			latchedRec.bitDepthOrigin = static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep);
			latchedRec.quantStepCodes = 4.0f;
			latchedRec.effectiveBits = 8.0f;
			SourceIdentity::ClassicalQuality snapContainer10;
			snapContainer10.reading = true;
			snapContainer10.bitrateQuality = 0.90;
			snapContainer10.effectiveBits = 10.0;
			const SourceIdentity::QualityView viewLatched = SourceIdentity::View(&latchedRec, snapContainer10, true, 100000);
			Assert::AreEqual(8.0, viewLatched.effectiveBits, 1e-6);
			Assert::AreEqual(4.0, viewLatched.quantStepCodes, 1e-6);
			Assert::AreEqual<uint8_t>(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), viewLatched.bitDepthOrigin);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InverseGreenCombAndSprtAccumulatorFadeFreezeAndCutSplice)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InverseGreenCombAndSprtAccumulatorFadeFreezeAndCutSplice)
		{
			const size_t N = 16384;
			std::vector<uint16_t> yFrom8(N), cbFrom8(N), crFrom8(N);
			std::vector<uint16_t> yNat10(N), cbNat10(N), crNat10(N);
			for (size_t i = 0; i < N; ++i)
			{
				const size_t pairIdx = i / 4;
				const int r8 = static_cast<int>((pairIdx * 5 + 17) % 256);
				const int g8 = static_cast<int>((pairIdx * 3 + 9) % 256);
				const int b8 = static_cast<int>((pairIdx * 7 + 31) % 256);
				const double rn = static_cast<double>(r8) / 255.0;
				const double gn = static_cast<double>(g8) / 255.0;
				const double bn = static_cast<double>(b8) / 255.0;
				const double y709 = 0.2126 * rn + 0.7152 * gn + 0.0722 * bn;
				const double cb709 = (bn - y709) / 1.8556;
				const double cr709 = (rn - y709) / 1.5748;
				yFrom8[i] = static_cast<uint16_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(64.0 + y709 * 876.0)))));
				cbFrom8[i] = static_cast<uint16_t>((std::max)(64, (std::min)(960, static_cast<int>(std::lround(512.0 + cb709 * 896.0)))));
				crFrom8[i] = static_cast<uint16_t>((std::max)(64, (std::min)(960, static_cast<int>(std::lround(512.0 + cr709 * 896.0)))));

				const double rn10 = static_cast<double>((pairIdx * 19 + (i & 3)) % 1024) / 1023.0;
				const double gn10 = static_cast<double>((pairIdx * 11 + (i & 3)) % 1024) / 1023.0;
				const double bn10 = static_cast<double>((pairIdx * 23 + (i & 3)) % 1024) / 1023.0;
				const double yn10 = 0.2126 * rn10 + 0.7152 * gn10 + 0.0722 * bn10;
				const double cbn10 = (bn10 - yn10) / 1.8556;
				const double crn10 = (rn10 - yn10) / 1.5748;
				yNat10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(64.0 + yn10 * 876.0)))));
				cbNat10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(960, static_cast<int>(std::lround(512.0 + cbn10 * 896.0)))));
				crNat10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(960, static_cast<int>(std::lround(512.0 + crn10 * 896.0)))));
			}

			const CombBankResult ig8 = EvaluateInverseGreenComb(yFrom8.data(), cbFrom8.data(), crFrom8.data(), N, false);
			Assert::IsTrue(ig8.detected && ig8.origin == BitDepthOrigin::EightBitRgbMatrixed,
				L"8-bit RGB matrixed into 10-bit BT.709 YCbCr detected via inverse-green comb");
			const CombBankResult ig10 = EvaluateInverseGreenComb(yNat10.data(), cbNat10.data(), crNat10.data(), N, false);
			Assert::IsFalse(ig10.detected, L"Negative control: genuine 10-bit RGB->YCbCr must not trigger inverse-green comb");

			const int W = 320, H = 180;
			const auto base = MakeField(W, H, 777u);
			DetRng rng(888u);
			uint32_t hist8[1024], hist10[1024];
			SmoothLatticeInput lat8, lat10;
			std::vector<uint16_t> plane8(base.size()), plane10(base.size());
			for (size_t i = 0; i < base.size(); ++i)
			{
				plane8[i] = static_cast<uint16_t>((16 + static_cast<int>(std::lround(base[i] * 219.0))) << 2);
				plane10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(940, static_cast<int>(std::lround(64.0 + base[i] * 876.0 + 5.0 * rng.Normal())))));
			}
			AccumulatePlane(plane8, W, H, hist8, lat8);
			AccumulatePlane(plane10, W, H, hist10, lat10);
			const CombBankResult comb8 = EvaluateCombBank(hist8);
			const SmoothLatticeResult sl8 = EvaluateSmoothStepLattice(lat8, comb8.effectiveRungs);
			const CombBankResult comb10 = EvaluateCombBank(hist10);
			const SmoothLatticeResult sl10 = EvaluateSmoothStepLattice(lat10, comb10.effectiveRungs);

			BitDepthSprtAccumulator sprt;
			BitDepthSprtAccumulator::FrameUpdateInput in8;
			in8.containerBits = 10;
			in8.dtSeconds = 0.5;
			in8.histL1DiffFromAnchor = 0.60;
			in8.primaryComb = comb8;
			in8.lattice = sl8;
			BitDepthSprtAccumulator::StateView sv;
			for (int k = 0; k < 3; ++k)
				sv = sprt.Step(in8);
			Assert::IsTrue(sv.latchedEightBit && !sv.latchedNative && sv.quantStepCodes == 4.0 && sv.effectiveBits == 8.0,
				L"SPRT latches 8-bit in 10-bit");
			const double frozenLogOdds = sv.logOdds;

			BitDepthSprtAccumulator::FrameUpdateInput fadeIn;
			fadeIn.containerBits = 10;
			fadeIn.dtSeconds = 0.5;
			fadeIn.u7FadeOrFlash = true;
			fadeIn.histL1DiffFromAnchor = 1.0;
			fadeIn.primaryComb = comb10;
			fadeIn.lattice = sl10;
			for (int k = 0; k < 10; ++k)
				sv = sprt.Step(fadeIn);
			Assert::AreEqual(frozenLogOdds, sv.logOdds, 1e-12, L"U7 fade freezes SPRT logOdds strictly");
			Assert::IsTrue(sv.latchedEightBit && sv.quantStepCodes == 4.0);

			BitDepthSprtAccumulator::FrameUpdateInput cutTo10;
			cutTo10.containerBits = 10;
			cutTo10.dtSeconds = 0.5;
			cutTo10.histL1DiffFromAnchor = 0.60;
			cutTo10.primaryComb = comb10;
			cutTo10.lattice = sl10;
			for (int k = 0; k < 12; ++k)
			{
				cutTo10.u7Cut = (k == 0);
				sv = sprt.Step(cutTo10);
			}
			Assert::IsTrue(sv.latchedNative && !sv.latchedEightBit && sv.quantStepCodes == 1.0 && sv.effectiveBits == 10.0,
				L"SPRT recovers to native 10-bit after U7 cut splice");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ChainEstimatorShadowMatchesOffByteForByteAndLivePublishesForensicOrigin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChainEstimatorShadowMatchesOffByteForByteAndLivePublishesForensicOrigin)
		{
			const int W = 640, H = 360;
			const auto base = MakeField(W, H, 31337u);
			std::vector<uint16_t> q6Eight(base.size()), q6Ten(base.size());
			DetRng rng(777111u);
			for (size_t i = 0; i < base.size(); ++i)
			{
				const int c8 = 16 + static_cast<int>(std::lround(base[i] * 219.0));
				const int c10Msb = (c8 << 2) | (c8 >> 6);
				q6Eight[i] = static_cast<uint16_t>(c10Msb << 6);
				const double v10 = (std::max)(64.0, (std::min)(940.0, 64.0 + base[i] * 876.0 + 3.5 * rng.Normal()));
				q6Ten[i] = static_cast<uint16_t>((std::max)(0, (std::min)(65535, static_cast<int>(std::lround(v10 * 64.0)))));
			}
			SourceIdentity::Chain::LineSnapshot snap8 = MakeQ6SnapshotFromPlane(q6Eight, W, H);
			snap8.seq = 1;
			snap8.timeUs = 100000;
			snap8.rasterW = W;
			snap8.rasterH = H;

			auto runEst = [&](const SourceIdentity::Chain::LineSnapshot& snap,
			                  SourceIdentity::Chain::EmpiricalFloorMode mode, bool eightBitPromo)
			{
				SourceIdentity::Chain::EstimatorSettings cfg;
				cfg.empiricalFloorMode = mode;
				cfg.eightBitPromotion = eightBitPromo;
				SourceIdentity::Chain::ChainEstimator est(cfg, []() { return 1000.0; });
				est.SetSynchronous(true);
				est.SetMode(SourceIdentity::Chain::EstimatorMode::On);
				Assert::IsTrue(est.SubmitLines(snap));
				SourceIdentity::Geometry::Record rec;
				Assert::IsTrue(est.Held().ReadLatest(snap.seq, rec));
				return rec;
			};

			const auto rOff = runEst(snap8, SourceIdentity::Chain::EmpiricalFloorMode::Off, false);
			const auto rSh = runEst(snap8, SourceIdentity::Chain::EmpiricalFloorMode::Shadow, false);
			const auto rLive = runEst(snap8, SourceIdentity::Chain::EmpiricalFloorMode::Live, true);

			const auto pOff = SourceIdentity::Geometry::Pack(rOff);
			const auto pSh = SourceIdentity::Geometry::Pack(rSh);
			SourceIdentity::Geometry::Header hOff{}, hSh{};
			Assert::IsTrue(SourceIdentity::Geometry::ReadHeader(pOff.bytes, sizeof(pOff.bytes), &hOff) == SourceIdentity::Geometry::HeaderStatus::Ok);
			Assert::IsTrue(SourceIdentity::Geometry::ReadHeader(pSh.bytes, sizeof(pSh.bytes), &hSh) == SourceIdentity::Geometry::HeaderStatus::Ok);
			Assert::AreEqual(hOff.lengthBytes, hSh.lengthBytes);
			Assert::AreEqual(0, std::memcmp(pOff.bytes, pSh.bytes, hOff.lengthBytes),
				L"EmpiricalFloorMode::Shadow wire bytes must match EmpiricalFloorMode::Off on 8-bit MSB-rep input");
			Assert::AreEqual<uint8_t>(0u, rOff.bitDepthOrigin);
			Assert::AreEqual<uint8_t>(0u, rSh.bitDepthOrigin);

			Assert::AreEqual<uint8_t>(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), rLive.bitDepthOrigin);
			Assert::IsTrue(std::fabs(rLive.quantStepCodes - 4.0f) < 0.05f);
			Assert::IsTrue(std::fabs(rLive.effectiveBits - 8.0f) < 0.05f);

			SourceIdentity::Record sidRec;
			sidRec.unitVersion = SourceIdentity::kUnitVersion;
			sidRec.timeUs = 100000;
			sidRec.maxAgeUs = 500000;
			sidRec.tier = 2;
			sidRec.level = 0.90f;
			sidRec.latched = static_cast<uint8_t>(1u << static_cast<unsigned>(SourceIdentity::Field::Quality));
			sidRec.quantStepCodes = rLive.quantStepCodes;
			sidRec.effectiveBits = rLive.effectiveBits;
			sidRec.bitDepthOrigin = rLive.bitDepthOrigin;

			SourceIdentity::ClassicalQuality monitorSnap{};
			monitorSnap.reading = true;
			monitorSnap.effectiveBits = 10.0;
			monitorSnap.bitrateQuality = 0.9;
			const SourceIdentity::QualityView liveView = SourceIdentity::View(&sidRec, monitorSnap, true, 100000);
			Assert::AreEqual<uint8_t>(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), liveView.bitDepthOrigin);
			Assert::AreEqual(static_cast<double>(rLive.effectiveBits), liveView.effectiveBits, 1e-5);
			Assert::AreEqual(static_cast<double>(rLive.quantStepCodes), liveView.quantStepCodes, 1e-5);

			SourceIdentity::Chain::LineSnapshot snap10 = MakeQ6SnapshotFromPlane(q6Ten, W, H);
			snap10.seq = 2;
			snap10.timeUs = 200000;
			snap10.rasterW = W;
			snap10.rasterH = H;
			const auto rLive10 = runEst(snap10, SourceIdentity::Chain::EmpiricalFloorMode::Live, true);
			Assert::AreEqual<uint8_t>(static_cast<uint8_t>(BitDepthOrigin::NativeContainer), rLive10.bitDepthOrigin,
				L"Negative control: genuine 10-bit Q6 must classify as NativeContainer (1) and never latch 8-bit origin");
			Assert::AreEqual(1.0f, rLive10.quantStepCodes, 1e-5f);
			Assert::AreEqual(10.0f, rLive10.effectiveBits, 1e-5f);
		}
	};

	TEST_CLASS(BitDepthSeam15ViewAndPipelinePropagationTests)
	{
	public:
		// SEAM-15: SourceIdentity::View never clobbers live classical snap.effectiveBits (8.0 -> q_eff 4.0,
		// 12.0 -> q_eff 0.25) when record->bitDepthOrigin == 0, and honors populated records (bitDepthOrigin != 0).
		TEST_METHOD(QualityViewPreservesClassicalEffectiveBitsWhenRecordOriginUnpopulated)
		{
			SourceIdentity::Record unpopulated;
			unpopulated.seq = 10u;
			unpopulated.timeUs = 1000000;
			unpopulated.maxAgeUs = 5000000;
			unpopulated.tier = 2;
			unpopulated.level = 0.85f;
			unpopulated.latched = static_cast<uint8_t>(SourceIdentity::FieldBit(SourceIdentity::Field::Quality));
			// Default unpopulated fields: effectiveBits = 10.0f, quantStepCodes = 1.0f, bitDepthOrigin = 0.
			Assert::AreEqual(uint8_t(0), unpopulated.bitDepthOrigin);

			SourceIdentity::ClassicalQuality snap8;
			snap8.reading = true;
			snap8.bitrateQuality = 0.80;
			snap8.effectiveBits = 8.0;
			const SourceIdentity::QualityView v8 = SourceIdentity::View(&unpopulated, snap8, true, 1000000);
			Assert::IsTrue(v8.origin == SourceIdentity::QualityOrigin::Consensus);
			Assert::AreEqual(8.0, v8.effectiveBits, 1e-6, L"unpopulated bitDepthOrigin==0 must NOT clobber 8.0-bit snap with 10.0");
			Assert::AreEqual(4.0, v8.quantStepCodes, 1e-6, L"8.0-bit q_eff = 2^(10 - 8) = 4.0 preserved under consensus");
			Assert::AreEqual(uint8_t(0), v8.bitDepthOrigin);

			SourceIdentity::ClassicalQuality snap12;
			snap12.reading = true;
			snap12.bitrateQuality = 0.95;
			snap12.effectiveBits = 12.0;
			const SourceIdentity::QualityView v12 = SourceIdentity::View(&unpopulated, snap12, true, 1000000);
			Assert::IsTrue(v12.origin == SourceIdentity::QualityOrigin::Consensus);
			Assert::AreEqual(12.0, v12.effectiveBits, 1e-6, L"unpopulated bitDepthOrigin==0 must NOT clobber 12.0-bit DV snap with 10.0");
			Assert::AreEqual(0.25, v12.quantStepCodes, 1e-6, L"12.0-bit q_eff = 2^(10 - 12) = 0.25 preserved under consensus");

			// Positive control: populated forensic record (bitDepthOrigin != 0) overrides 10-bit container snap with 8-bit MSB-rep q_eff.
			SourceIdentity::Record forensic = unpopulated;
			forensic.quantStepCodes = 4.0f;
			forensic.effectiveBits = 8.0f;
			forensic.bitDepthOrigin = static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep);
			SourceIdentity::ClassicalQuality snapContainer10;
			snapContainer10.reading = true;
			snapContainer10.bitrateQuality = 0.80;
			snapContainer10.effectiveBits = 10.0;
			const SourceIdentity::QualityView vForensic = SourceIdentity::View(&forensic, snapContainer10, true, 1000000);
			Assert::AreEqual(8.0, vForensic.effectiveBits, 1e-6);
			Assert::AreEqual(4.0, vForensic.quantStepCodes, 1e-6);
			Assert::AreEqual(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), vForensic.bitDepthOrigin);
		}

		// SEAM-15 end-to-end: ChainEstimator -> Geometry::Record -> SourceIdentity::Pipeline -> SourceIdentity::View
		// propagates classical effectiveBits (bitDepthOrigin == 1) and forensic comb verdicts (bitDepthOrigin >= 2).
		TEST_METHOD(ChainEstimatorAndPipelinePropagateClassicalAndForensicCombEffectiveBits)
		{
			using namespace SourceIdentity;
			using namespace SourceIdentity::Chain;

			// 1. Classical depth propagation through Pipeline::Push when FrameInput::effectiveBits is supplied.
			Pipeline pipeClassical;
			pipeClassical.SetConsensusOn(true);
			Record lastClassical;
			for (int i = 1; i <= 8; ++i)
			{
				FrameInput fin;
				fin.seq = static_cast<uint64_t>(i);
				fin.timeUs = static_cast<int64_t>(i) * 500000;
				fin.streamKey = 1u;
				fin.classical.reading = true;
				fin.classical.bitrateQuality = 0.85;
				fin.effectiveBits = 12.0;
				const double q = 0.85;
				lastClassical = pipeClassical.Push(fin, &q);
			}
			Assert::AreEqual(uint8_t(1), lastClassical.bitDepthOrigin, L"classical reading stamps bitDepthOrigin = 1");
			Assert::AreEqual(12.0f, lastClassical.effectiveBits, 1e-5f);
			Assert::AreEqual(0.25f, lastClassical.quantStepCodes, 1e-5f);

			// 2. Real ChainEstimator synchronous evaluation on an 8-bit MSB-replicated plane in a 10-bit container,
			// paired with a same-scene clean 10-bit negative control.
			const int W = 640, H = 360;
			const std::vector<double> base = MakeField(W, H, 2026u);
			std::vector<uint16_t> planeMsb8In10(base.size()), planeTrue10(base.size());
			DetRng rng(4242u);
			for (size_t i = 0; i < base.size(); ++i)
			{
				const uint32_t x8 = static_cast<uint32_t>(std::lround(base[i] * 255.0));
				planeMsb8In10[i] = static_cast<uint16_t>((x8 << 2) | (x8 >> 6));
				const int c10 = static_cast<int>(std::lround(64.0 + base[i] * 876.0 + 4.0 * rng.Normal()));
				planeTrue10[i] = static_cast<uint16_t>((std::max)(64, (std::min)(940, c10)));
			}

			const Geometry::Record recMsb = RunSynchronousChainEval(planeMsb8In10, W, H, 10);
			Assert::IsTrue(recMsb.bitDepthOrigin >= 2u,
				L"forensic comb verdict on 8-in-10 MSB-rep stamps bitDepthOrigin >= 2 in Geometry::Record");
			Assert::AreEqual(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), recMsb.bitDepthOrigin);
			Assert::AreEqual(4.0f, recMsb.quantStepCodes, 0.05f);
			Assert::AreEqual(8.0f, recMsb.effectiveBits, 0.05f);

			// Same-scene 10-bit negative control: comb does NOT fire; stamps NativeContainer (1), 10.0 bits, q_eff = 1.0.
			const Geometry::Record rec10 = RunSynchronousChainEval(planeTrue10, W, H, 10);
			Assert::AreEqual(static_cast<uint8_t>(BitDepthOrigin::NativeContainer), rec10.bitDepthOrigin,
				L"negative control: true 10-bit plane classifies as NativeContainer (1), never 8-bit comb");
			Assert::AreEqual(1.0f, rec10.quantStepCodes, 1e-5f);
			Assert::AreEqual(10.0f, rec10.effectiveBits, 1e-5f);

			// Wire ChainEstimator HeldState into SourceIdentity::Pipeline with container effectiveBits = 10.0 ->
			// forensic comb verdict (bitDepthOrigin >= 2) overrides naive 10-bit container depth end-to-end into View()!
			Geometry::HeldState geoHeld;
			geoHeld.Publish(recMsb);
			Pipeline pipeForensic;
			pipeForensic.SetConsensusOn(true);
			pipeForensic.SetGeometrySource(&geoHeld);
			Record published;
			for (int i = 1; i <= 8; ++i)
			{
				FrameInput fin;
				fin.seq = 10u + static_cast<uint64_t>(i);
				fin.timeUs = 1000000 + static_cast<int64_t>(i) * 500000;
				fin.streamKey = recMsb.streamKey;
				fin.classical.reading = true;
				fin.classical.bitrateQuality = 0.80;
				fin.effectiveBits = 10.0;   // naive 10-bit HDMI container depth
				const double q = 0.80;
				published = pipeForensic.Push(fin, &q);
			}
			Assert::AreEqual(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), published.bitDepthOrigin);
			ClassicalQuality viewSnap;
			viewSnap.reading = true;
			viewSnap.bitrateQuality = 0.80;
			viewSnap.effectiveBits = 10.0;
			const QualityView finalView = View(&published, viewSnap, true, published.timeUs);
			Assert::IsTrue(finalView.origin == QualityOrigin::Consensus);
			Assert::AreEqual(4.0, finalView.quantStepCodes, 0.05, L"View() receives forensic q_eff = 4.0 over 10-bit container");
			Assert::AreEqual(8.0, finalView.effectiveBits, 0.05, L"View() receives forensic effectiveBits = 8.0");
			Assert::AreEqual(static_cast<uint8_t>(BitDepthOrigin::EightBitMsbRep), finalView.bitDepthOrigin);
		}

	private:
		static SourceIdentity::Geometry::Record RunSynchronousChainEval(
			const std::vector<uint16_t>& plane10, int w, int h, int outputBits)
		{
			using namespace SourceIdentity::Chain;
			LineRect active;
			active.x = 0;
			active.y = 0;
			active.w = w;
			active.h = h;
			const LinePlan plan = LineSampler::Plan(active, 10u);
			LineSnapshot snap;
			Assert::IsTrue(CaptureLines(plan, plane10.data(), static_cast<std::ptrdiff_t>(w), 1.0, snap, 0u));
			snap.seq = 10u;
			snap.timeUs = 5000000;
			snap.streamKey = 7u;
			snap.rasterW = w;
			snap.rasterH = h;

			ChainEstimator est;
			est.SetSynchronous(true);
			est.SetDiagnosticDepths(outputBits, outputBits);
			est.SetStreamKey(7u);
			est.SetMode(EstimatorMode::On);
			Assert::IsTrue(est.SubmitLines(snap));

			SourceIdentity::Geometry::Record rec;
			Assert::IsTrue(est.Held().ReadLatest(0, rec));
			est.Stop();
			return rec;
		}
	};
} // namespace BitDepthForensicsTestNs
} // namespace Tests
