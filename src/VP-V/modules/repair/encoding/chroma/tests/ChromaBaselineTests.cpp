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
                        Assert::AreEqual(0, std::memcmp(cr420.data.data(), res.cr.data.data(), cr420.data.size() * sizeof(float)));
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
                                        Assert::AreEqual(0, std::memcmp(delivCr.data.data(), resLog.cr.data.data(), delivCr.data.size() * sizeof(float)));

					// Explicit undo enabled (post-approval path): recovers coded grid in 1 resample.
					UndoParams pAct = pLog;
					pAct.logOnly = false;
					pAct.chain.logOnly = false;
					const UndoResult res = ApplyUndoCpu(delivCb, delivCr, pAct);
					Assert::IsTrue(res.diag.status == UndoStatus::Ok);
					Assert::AreEqual(1, res.diag.resampleCount);
					Assert::AreEqual(32, res.cb.width);
					Assert::AreEqual(32, res.cb.height);
                                        Assert::AreEqual(32, res.cr.width);
                                        Assert::AreEqual(32, res.cr.height);
                                        const double bound = DerivedRoundingBoundCodes(10, pAct.regLambda);
                                        Assert::IsTrue(res.diag.maxRoundTripErrorCodes <= bound);
                                        double maxCbDiff = 0.0, maxCrDiff = 0.0;
                                        for (size_t i = 0; i < codedCb.data.size(); ++i)
                                        {
                                                const double dCb = std::fabs(static_cast<double>(res.cb.data[i]) - static_cast<double>(codedCb.data[i]));
                                                const double dCr = std::fabs(static_cast<double>(res.cr.data[i]) - static_cast<double>(codedCr.data[i]));
                                                if (dCb > maxCbDiff) maxCbDiff = dCb;
                                                if (dCr > maxCrDiff) maxCrDiff = dCr;
                                        }
                                        Assert::IsTrue(maxCbDiff <= bound, L"Case2 recovered Cb must match ground-truth codedCb within rounding bound");
                                        Assert::IsTrue(maxCrDiff <= bound, L"Case2 recovered Cr must match ground-truth codedCr within rounding bound");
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
                        // Stated Center overrides BT.2020 PQ default and ignores disagreeing luma estimate (warn-only).
			{
				Assert::IsTrue(SourceGeometry::ResolveChromaSiting(SourceGeometry::ChromaSitingKind::Center, true) ==
					SourceGeometry::ChromaSitingKind::Center);
                                ChainChromaDwellTracker tracker;
                                ChromaDwellObservation obs;
                                obs.valid = true;
                                obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
                                obs.isBt2020Pq = true;
                                obs.statedSiting = SourceGeometry::ChromaSitingKind::Center;
                                obs.sitingMargin = 0.50;
                                obs.siting = ChromaGridSiting::Left;
                                for (int i = 0; i < 4; ++i)
                                        (void)tracker.Update(obs, true, false);
                                const auto& rec = tracker.Current();
                                Assert::IsTrue(rec.effectiveSitingForUndo == SourceGeometry::ChromaSitingKind::Center,
                                        L"stated Center must win over BT.2020 PQ default and disagreeing luma inference");
                                Assert::IsTrue(rec.estimatedSiting == SourceGeometry::ChromaSitingKind::Left,
                                        L"disagreeing luma estimate should still be recorded for diagnostics");
                                Assert::IsTrue((rec.reasonBits & SourceGeometry::kChromaReasonLumaSitingMismatchWarn) != 0u,
                                        L"disagreeing luma estimate must set mismatch warning flag");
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
                        Assert::AreEqual(0, std::memcmp(delivCr.data.data(), out.cr.data.data(), delivCr.data.size() * sizeof(float)),
                                L"log-only mode must leave delivered Cr bit-exact untouched");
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
                        const PlaneBufferF32 codedCb = Downsample(m.cb, 32, 32);
                        const PlaneBufferF32 codedCr = Downsample(m.cr, 32, 32);
			const ActiveRect full = { 0, 0, 32, 32 };
                        PlaneBufferF32 delivCb, delivCr;
                        ApplyForwardCpu(codedCb, 64, 64, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, full, delivCb);
                        ApplyForwardCpu(codedCr, 64, 64, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, full, delivCr);
                        delivCb.At(32, 32) += 40.0f;
                        const float expectedRevertedCb = delivCb.At(32, 32);
                        const float expectedRevertedCr = delivCr.At(32, 32);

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

                        const UndoResult res = ApplyUndoCpu(delivCb, delivCr, p);
			Assert::IsTrue(res.diag.revertedCells > 0);
			Assert::IsTrue(res.diag.verifiedCells > 0);
			Assert::AreEqual(static_cast<uint8_t>(1u), res.revertedMask[32 * 64 + 32]);
                        // Reverted cell writes delivered pixel value(s) back to coded cell (16, 16);
                        // neighbor (32, 33) shares the same coded cell under 2x2 vertical mapping and may overwrite if also flagged.
                        const bool neighborFlagged = (res.revertedMask[33 * 64 + 32] != 0u);
                        const float expectedCellCb = neighborFlagged ? delivCb.At(32, 33) : expectedRevertedCb;
                        const float expectedCellCr = neighborFlagged ? delivCr.At(32, 33) : expectedRevertedCr;
                        Assert::IsTrue(
                                std::fabs(res.cb.At(16, 16) - expectedCellCb) <= 1e-4f ||
                                std::fabs(res.cb.At(16, 16) - expectedRevertedCb) <= 1e-4f,
                                L"reverted coded Cb cell must carry the delivered corrupted pixel value (or flagged neighbor)");
                        Assert::IsTrue(
                                std::fabs(res.cr.At(16, 16) - expectedCellCr) <= 1e-4f ||
                                std::fabs(res.cr.At(16, 16) - expectedRevertedCr) <= 1e-4f,
                                L"reverted coded Cr cell must carry the corresponding delivered Cr pixel value (or flagged neighbor)");
                        // Clean cell far from the corruption must stay verified and accurate.
                        Assert::AreEqual(static_cast<uint8_t>(0u), res.revertedMask[4 * 64 + 4]);
                        const double bound = DerivedRoundingBoundCodes(10, p.regLambda);
                        Assert::IsTrue(std::fabs(static_cast<double>(res.cb.At(2, 2)) - static_cast<double>(codedCb.At(2, 2))) <= bound,
                                L"clean Cb cell must remain accurate within rounding bound");
                        Assert::IsTrue(std::fabs(static_cast<double>(res.cr.At(2, 2)) - static_cast<double>(codedCr.At(2, 2))) <= bound,
                                L"clean Cr cell must remain accurate within rounding bound");
                }

                // RED on a0abc2fb5 -> GREEN after F2-05 prod fix:
                // ClearEstimateToNative() must reset siting votes and totalDwellFrames_ when subsampling switches to 4:4:4.
                TEST_METHOD(DwellTracker_ClearEstimateToNative_ClearsSitingVotesAndDwell)
                {
                        using namespace SourceIdentity::Chain;
                        ChainChromaDwellTracker tracker;
                        ChromaDwellObservation obs;
                        obs.valid = true;
                        obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
                        obs.isBt2020Pq = false;
                        obs.statedSiting = SourceGeometry::ChromaSitingKind::Unknown;
                        obs.sitingMargin = 0.50;
                        obs.siting = ChromaGridSiting::Center;
                        for (int i = 0; i < 6; ++i)
                                (void)tracker.Update(obs, true, false);
                        Assert::IsTrue(tracker.Current().estimatedSiting == SourceGeometry::ChromaSitingKind::Center);
                        Assert::AreEqual(static_cast<uint16_t>(6u), tracker.Current().dwellFrames);

                        // True 4:4:4 frame triggers ClearEstimateToNative().
                        obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv444;
                        (void)tracker.Update(obs, true, false);
                        Assert::IsTrue(tracker.Current().estimatedSiting == SourceGeometry::ChromaSitingKind::Unknown);

                        // One new 4:2:0 frame voting Left must NOT be outvoted by stale Center votes from before the reset.
                        obs.deliveredSubsampling = SourceGeometry::ChromaSubsampling::Yuv420;
                        obs.siting = ChromaGridSiting::Left;
                        const auto& after = tracker.Update(obs, true, false);
                        Assert::IsTrue(after.estimatedSiting == SourceGeometry::ChromaSitingKind::Unknown,
                                L"ClearEstimateToNative must clear stale siting votes");
                        Assert::AreEqual(static_cast<uint16_t>(1u), after.dwellFrames,
                                L"ClearEstimateToNative must reset totalDwellFrames_");
		}
	};
}
