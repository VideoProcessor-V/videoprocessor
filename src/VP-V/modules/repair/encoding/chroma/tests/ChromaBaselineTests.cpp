// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// ChromaBaselineTests.cpp (2026-12-26 RELEASE)
// Pure C++14 synthetic CPU unit tests with mandatory in-test negative controls.
// Covers log-only default undo, uniqueness gate, 8-bit separate logging,
// new siting policy (stated wins; SDR left / BT.2020 PQ top-left; luma warn-only),
// CR-2 empty bit-exact pass-through, BTB/WTW, and round-trip truth check.

#include "pch.h"
#include "CppUnitTest.h"
#include "ChromaTestFixtures.h"

#include <cmath>
#include <cstring>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Vpv::Chroma;
using namespace Vpv::Chroma::TestFixtures;

namespace Tests
{
	TEST_CLASS(ChromaBaselineTests)
	{
	public:
		TEST_METHOD(Case1_Delivered420StaysNative)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 101ULL);
			const PlaneBufferF32 cb420 = Downsample(m.cb, 32, 32);
			const PlaneBufferF32 cr420 = Downsample(m.cr, 32, 32);

			UndoParams p;
			p.enabled = true;
			p.lumaWidth = 64;
			p.lumaHeight = 64;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
			p.chain.gridState = SourceGeometry::ChromaGridState::Native;

			const UndoResult res = ApplyUndoCpu(cb420, cr420, p);
			Assert::IsTrue(res.diag.status == UndoStatus::PassThroughNative);
			Assert::AreEqual(0, res.diag.resampleCount);
			Assert::AreEqual(0, std::memcmp(cb420.data.data(), res.cb.data.data(), cb420.data.size() * sizeof(float)));
		}

		TEST_METHOD(Case2_Delivered422AllFiltersBothSitings_LogOnlyDefaultAndExplicitUndo)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 202ULL);
			const PlaneBufferF32 codedCb = Downsample(m.cb, 32, 32);
			const PlaneBufferF32 codedCr = Downsample(m.cr, 32, 32);
			const ActiveRect fullCoded = { 0, 0, 32, 32 };

			const SourceGeometry::PlayerChromaFilter filters[] = {
				SourceGeometry::PlayerChromaFilter::NearestRepeat,
				SourceGeometry::PlayerChromaFilter::Bilinear,
				SourceGeometry::PlayerChromaFilter::CubicCatmullRom
			};
			const SourceGeometry::ChromaSitingKind sitings[] = {
				SourceGeometry::ChromaSitingKind::Left,
				SourceGeometry::ChromaSitingKind::Center
			};

			for (auto f : filters)
			{
				for (auto s : sitings)
				{
					PlaneBufferF32 delivCb, delivCr;
					ApplyForwardCpu(codedCb, 32, 64, f, s, fullCoded, delivCb);
					ApplyForwardCpu(codedCr, 32, 64, f, s, fullCoded, delivCr);

					// Default: logOnly = true -> delivered planes stay bit-exact untouched.
					UndoParams pLog;
					pLog.enabled = true;
					pLog.lumaWidth = 64;
					pLog.lumaHeight = 64;
					pLog.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv422;
					pLog.chain.deliveredBitDepth = 10;
					pLog.chain.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;
					pLog.chain.estimatedPlayerFilter = f;
					pLog.chain.statedSiting = s;
					const UndoResult resLog = ApplyUndoCpu(delivCb, delivCr, pLog);
					Assert::IsTrue(resLog.diag.status == UndoStatus::LogOnlyObserved);
					Assert::AreEqual(0, resLog.diag.resampleCount);
					Assert::AreEqual(0, std::memcmp(delivCb.data.data(), resLog.cb.data.data(), delivCb.data.size() * sizeof(float)));

					// Explicit undo enabled (post-approval path): recovers coded grid in 1 resample.
					UndoParams pAct = pLog;
					pAct.logOnly = false;
					pAct.chain.logOnly = false;
					const UndoResult res = ApplyUndoCpu(delivCb, delivCr, pAct);
					Assert::IsTrue(res.diag.status == UndoStatus::Ok);
					Assert::AreEqual(1, res.diag.resampleCount);
					Assert::AreEqual(32, res.cb.width);
					Assert::AreEqual(32, res.cb.height);
					Assert::IsTrue(res.diag.maxRoundTripErrorCodes <= DerivedRoundingBoundCodes(10, pAct.regLambda));
				}
			}
		}

		TEST_METHOD(Case3_BitDepthAndRangeScalingExact)
		{
			const uint8_t depths[] = { 8, 10, 12 };
			for (uint8_t b : depths)
			{
				const double fullMax = static_cast<double>((1u << b) - 1u);
				const double limMax = 240.0 * static_cast<double>(1u << (b - 8u));
				const double limMin = 16.0 * static_cast<double>(1u << (b - 8u));
				const double toFull = ScaleCodeForBitDepthAndRange(limMax, b, b, false, true);
				const double backLim = ScaleCodeForBitDepthAndRange(toFull, b, b, true, false);
				Assert::IsTrue(std::fabs(toFull - fullMax) < 1e-6);
				Assert::IsTrue(std::fabs(backLim - limMax) < 1e-6);
				Assert::IsTrue(std::fabs(ScaleCodeForBitDepthAndRange(limMin, b, b, false, true)) < 1e-6);
			}
		}

		TEST_METHOD(Case4_True422And444NeverCalledPlayerEnlarged)
		{
			using namespace SourceIdentity::Chain;
			ChainChromaDwellTracker tracker;
			ChromaDwellObservation obs;
			obs.valid = true;
			obs.upsampledCandidate = true;
			obs.dipScore = -0.50;
			obs.lineGateRatio = 3.0;
			obs.kernelMargin = 0.25;
			obs.sitingMargin = 0.20;
			obs.upsamplerFamily = ChromaUpsamplerFamily::Bilinear;

			obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv422;
			for (int i = 0; i < 6; ++i)
			{
				const auto& rec = tracker.Update(obs, true, false);
				Assert::IsTrue(rec.gridState == SourceGeometry::ChromaGridState::Native);
				Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonTrue422Untouched) != 0u);
			}

			obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
			for (int i = 0; i < 6; ++i)
			{
				const auto& rec = tracker.Update(obs, true, false);
				Assert::IsTrue(rec.gridState == SourceGeometry::ChromaGridState::Native);
				Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonTrue444Untouched) != 0u);
			}
		}

		TEST_METHOD(Case5_UnknownFilterAndToneCurveSafeFallback)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 505ULL);
			const PlaneBufferF32 coded = Downsample(m.cb, 32, 32);
			const PlaneBufferF32 unk = ApplySyntheticUnknownFilter(coded, 64, 64);

			UndoParams p;
			p.enabled = true;
			p.lumaWidth = 64;
			p.lumaHeight = 64;
			p.chain.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;
			p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Unknown;
			UndoResult r1 = ApplyUndoCpu(unk, unk, p);
			Assert::IsTrue(r1.diag.status == UndoStatus::FallbackUnknownFilter);

			p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Bilinear;
			p.hasPostEnlargeToneCurve = true;
			UndoResult r2 = ApplyUndoCpu(unk, unk, p);
			Assert::IsTrue(r2.diag.status == UndoStatus::FallbackToneCurve);
		}

		// 2026-12-26 RELEASE siting rule: stated wins; else Left (SDR) / TopLeft (BT.2020 PQ).
		// Luma inference may ONLY warn, NEVER switch!
		TEST_METHOD(SitingPolicy_StatedWins_SdrLeft_PqTopLeft_LumaWarnOnlyNeverSwitches)
		{
			using namespace SourceIdentity::Chain;
			// SDR, no stated siting, luma insists Center -> effective stays Left with mismatch warning!
			{
				ChainChromaDwellTracker tracker;
				ChromaDwellObservation obs;
				obs.valid = true;
				obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
				obs.isBt2020Pq = false;
				obs.statedSiting = SourceGeometry::ChromaSitingKind::Unknown;
				obs.sitingMargin = 0.50;
				obs.siting = ChromaGridSiting::Center;
				for (int i = 0; i < 4; ++i)
					(void)tracker.Update(obs, true, false);
				const auto& rec = tracker.Current();
				Assert::IsTrue(rec.effectiveSitingForUndo == SourceGeometry::ChromaSitingKind::Left);
				Assert::IsTrue(rec.estimatedSiting == SourceGeometry::ChromaSitingKind::Center);
				Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonDefaultSitingLeftSdr) != 0u);
				Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonLumaSitingMismatchWarn) != 0u);
			}
			// BT.2020 PQ, no stated siting, luma insists Left -> effective stays TopLeft with mismatch warning!
			{
				ChainChromaDwellTracker tracker;
				ChromaDwellObservation obs;
				obs.valid = true;
				obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
				obs.isBt2020Pq = true;
				obs.statedSiting = SourceGeometry::ChromaSitingKind::Unknown;
				obs.sitingMargin = 0.50;
				obs.siting = ChromaGridSiting::Left;
				for (int i = 0; i < 4; ++i)
					(void)tracker.Update(obs, true, false);
				const auto& rec = tracker.Current();
				Assert::IsTrue(rec.effectiveSitingForUndo == SourceGeometry::ChromaSitingKind::TopLeft);
				Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonDefaultSitingTopLeftPq) != 0u);
				Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonLumaSitingMismatchWarn) != 0u);
			}
			// Stated Center overrides BT.2020 PQ default and ignores disagreeing luma estimate.
			{
				Assert::IsTrue(SourceGeometry::ResolveChromaSiting(SourceGeometry::ChromaSitingKind::Center, true) ==
					SourceGeometry::ChromaSitingKind::Center);
			}
		}

		// Paired positive + negative controls:
		//  - Flat chroma matches MULTIPLE filters -> MUST be rejected (uniqueMatch == false).
		//  - Non-flat single-filter enlarged chroma -> MUST return matchCount == 1 && uniqueMatch == true.
		TEST_METHOD(UniquenessGate_AmbiguousFlatPatchRejected_AndUniqueNonFlatAccepted)
		{
			const PlaneBufferF32 flatCb = MakePlane(64, 64, 512.0f);
			const PlaneBufferF32 flatCr = MakePlane(64, 64, 512.0f);
			UndoParams pFlat;
			pFlat.enabled = true;
			pFlat.lumaWidth = 64;
			pFlat.lumaHeight = 64;
			pFlat.chain.deliveredBitDepth = 10;
			pFlat.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
			pFlat.chain.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;

			const UndoUniquenessReport repFlat = EvaluateUndoCandidatesCpu(flatCb, flatCr, pFlat);
			Assert::IsTrue(repFlat.matchCount > 1, L"negative control: flat patch matches multiple candidate filters");
			Assert::IsFalse(repFlat.uniqueMatch, L"ambiguous multi-filter match must NOT trigger undo");

			// Positive control: structured 4:2:0 master enlarged strictly by NearestRepeat + Left.
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 1201ULL);
			const PlaneBufferF32 codedCb = Downsample(m.cb, 32, 32);
			const PlaneBufferF32 codedCr = Downsample(m.cr, 32, 32);
			const ActiveRect fullCoded = { 0, 0, 32, 32 };
			PlaneBufferF32 delivCb, delivCr;
			ApplyForwardCpu(codedCb, 64, 64, SourceGeometry::PlayerChromaFilter::NearestRepeat, SourceGeometry::ChromaSitingKind::Left, fullCoded, delivCb);
			ApplyForwardCpu(codedCr, 64, 64, SourceGeometry::PlayerChromaFilter::NearestRepeat, SourceGeometry::ChromaSitingKind::Left, fullCoded, delivCr);

			UndoParams pUniq = pFlat;
			pUniq.chain.statedSiting = SourceGeometry::ChromaSitingKind::Left;
			const UndoUniquenessReport repUniq = EvaluateUndoCandidatesCpu(delivCb, delivCr, pUniq);
			Assert::AreEqual(1, repUniq.matchCount, L"positive control: exactly one (filter, siting) matches non-flat NearestRepeat/Left");
			Assert::IsTrue(repUniq.uniqueMatch, L"unique single-filter match must be accepted");
			Assert::IsTrue(repUniq.bestFilter == SourceGeometry::PlayerChromaFilter::NearestRepeat);
			Assert::IsTrue(repUniq.bestSiting == SourceGeometry::ChromaSitingKind::Left);
		}

		TEST_METHOD(EightBitUndo_LoggedSeparatelyWithCaution)
		{
			const MasterFrame444 m = GenerateMaster444(32, 32, 8, false, 0, 818ULL);
			const PlaneBufferF32 codedCb = Downsample(m.cb, 16, 16);
			const PlaneBufferF32 codedCr = Downsample(m.cr, 16, 16);
			const ActiveRect fullCoded = { 0, 0, 16, 16 };
			PlaneBufferF32 delivCb, delivCr;
			ApplyForwardCpu(codedCb, 32, 32, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, fullCoded, delivCb);
			ApplyForwardCpu(codedCr, 32, 32, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, fullCoded, delivCr);

			UndoParams p;
			p.enabled = true;
			p.logOnly = true;
			p.lumaWidth = 32;
			p.lumaHeight = 32;
			p.chain.deliveredBitDepth = 8;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
			p.chain.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;
			p.chain.logOnly = true;

			ChromaRepairModule mod;
			const ChromaRepairSettings settings = ParseChromaRepairSettings("baseline", "steady", false);
			const ChromaRepairOutput out = mod.ProcessFrame(delivCb, delivCr, m.y, nullptr, 0.0f, p, settings);

			Assert::IsTrue(out.status.isEightBit, L"8-bit input must be flagged separately");
			Assert::IsTrue(out.uniqueness.isEightBit, L"uniqueness report must flag 8-bit separately");
			Assert::IsTrue(out.undoLogLine.find("8bit-SEPARATE") != std::string::npos, L"log line must isolate 8-bit bucket");
			Assert::IsTrue(out.undoLogLine.find("logOnly=yes") != std::string::npos, L"log line must stay log-only");
			Assert::AreEqual(0, std::memcmp(delivCb.data.data(), out.cb.data.data(), delivCb.data.size() * sizeof(float)),
				L"log-only mode must leave delivered Cb bit-exact untouched");
		}

		TEST_METHOD(Cr2PassThrough_BitExactAndZeroDelta)
		{
			const MasterFrame444 m = GenerateMaster444(32, 32, 10, false, 0, 808ULL);
			NullPassThroughLaw law;
			PlaneBufferF32 outCb, outCr;
			std::vector<float> delta;
			law.Apply(m.cb, m.cr, m.y, nullptr, 1.0f, outCb, outCr, delta);

			Assert::AreEqual(std::string("passthrough-empty"), std::string(law.Name()));
			Assert::AreEqual(0, std::memcmp(m.cb.data.data(), outCb.data.data(), m.cb.data.size() * sizeof(float)));
			Assert::AreEqual(0, std::memcmp(m.cr.data.data(), outCr.data.data(), m.cr.data.size() * sizeof(float)));
			for (float d : delta)
				Assert::AreEqual(0.0f, d);
		}

		TEST_METHOD(RoundTripTruthCheck_CorruptedCellRevertedCleanCellVerified)
		{
			const MasterFrame444 m = GenerateMaster444(64, 64, 10, false, 0, 909ULL);
			const PlaneBufferF32 coded = Downsample(m.cb, 32, 32);
			const ActiveRect full = { 0, 0, 32, 32 };
			PlaneBufferF32 deliv;
			ApplyForwardCpu(coded, 64, 64, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, full, deliv);
			deliv.At(32, 32) += 40.0f;

			UndoParams p;
			p.enabled = true;
			p.logOnly = false;
			p.lumaWidth = 64;
			p.lumaHeight = 64;
			p.chain.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
			p.chain.deliveredBitDepth = 10;
			p.chain.gridState = SourceGeometry::ChromaGridState::PlayerEnlarged;
			p.chain.estimatedPlayerFilter = SourceGeometry::PlayerChromaFilter::Bilinear;
			p.chain.statedSiting = SourceGeometry::ChromaSitingKind::Left;
			p.chain.logOnly = false;

			const UndoResult res = ApplyUndoCpu(deliv, deliv, p);
			Assert::IsTrue(res.diag.revertedCells > 0);
			Assert::IsTrue(res.diag.verifiedCells > 0);
			Assert::AreEqual(static_cast<uint8_t>(1u), res.revertedMask[32 * 64 + 32]);
		}
	};
}
