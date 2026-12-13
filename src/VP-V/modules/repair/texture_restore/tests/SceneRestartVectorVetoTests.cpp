// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Pure-CPU unit tests for VpDetailRestore::SceneRestartOf vector-veto and P2 global-sigma cell-agreement share
// (pure-moved out of GpuHardware D8SceneJudgeAgreementTests per RP-03 / B3 so they run in default CPU CI).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/P2PairRecord.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/repair/texture_restore/DetailPulse.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <algorithm>
#include <cstdint>
#include <limits>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(SceneRestartVectorVetoTests)
	{
	public:
		// W23-B3 M2#12 (B6-D8-VECTOR-VETO): large-histogram pan cut is vetoed when DP/TR vector-veto is ON with
		// trusted P7 (or P2 fallback) vectors, stays UNVETOED on default U7 (VectorVeto default off), and fails closed
		// on P7 Reason::Cut (even with trusted P2), low/NaN trust, absent memo/vectors, missing scene, and fadeWithoutKeep.
		TEST_METHOD(LargeHistogramPanTrustedVectorsVetoedOnDpTrUnvetoedOnDefaultU7)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			using namespace VpUnit::CutFadeJudge;
			using namespace VpDetailRestore;

			// 1. Verify contract defaults (W23-IR-H2 0fd081fdb, SceneRestart.h:7, 115:1435): U7 VectorVeto and DP/TR Params::vectorVeto all default OFF.
			Assert::IsFalse(VectorVeto().enabled, L"default U7 VectorVeto must stay OFF");
			Assert::IsFalse(DetailPulse::Params().vectorVeto, L"W23-IR-H2: DetailPulse::Params::vectorVeto defaults OFF");
			Assert::IsFalse(TextureRestore::Params().vectorVeto, L"W23-IR-H2: TextureRestore::Params::vectorVeto defaults OFF");

			// 2. Synthesize a large-histogram pan pair (different luma spread, not an unchanged-spread flash) that triggers U7 CutFadeJudge::ClassifyEvents cut == true.
			VpUnit::SourceStats::Record prevRec{}, curRec{};
			prevRec.pixelCount = 10000u; prevRec.mean = 16000u; prevRec.p01 = 8000u; prevRec.p50 = 16000u; prevRec.p99 = 24000u;
			curRec.pixelCount = 10000u; curRec.mean = 40000u; curRec.p01 = 16000u; curRec.p50 = 40000u; curRec.p99 = 60000u;
			for (uint32_t i = 0; i < 100u; ++i)
			{
				prevRec.hist[200u + i] = 100u;
				curRec.hist[600u + i] = 100u;
			}
			const EventSignals ev = ClassifyEvents(prevRec, curRec, false, false);
			Assert::IsTrue(ev.cut, L"non-vacuous: large-histogram pan triggers U7 cut == true");

			static constexpr uint64_t kSeq = 42u;
			static bool g_cutFlag = true;
			g_cutFlag = ev.cut;
			auto panCutReader = [](uint64_t seq, FrameAnalysis::Scene& sc) -> bool {
				if (seq != kSeq) return false;
				sc = FrameAnalysis::Scene();
				sc.cut = g_cutFlag;
				sc.confirmed = true;
				sc.cutStrength = 1.0f;
				return true;
			};
			auto missingReader = [](uint64_t, FrameAnalysis::Scene&) -> bool { return false; };
			auto fadeNoKeepReader = [](uint64_t seq, FrameAnalysis::Scene& sc) -> bool {
				if (seq != kSeq) return false;
				sc = FrameAnalysis::Scene();
				sc.cut = false;
				sc.fade = true;
				sc.fadeKeep = -1.0f;
				sc.confirmed = true;
				return true;
			};
			auto nanTrustReader = [](uint64_t, double* trustOut) -> bool {
				if (trustOut) *trustOut = std::numeric_limits<double>::quiet_NaN();
				return true;
			};

			auto registerP7 = [&](VpSkeleton::SkeletonMemo& memo, bool valid, CameraModel::Reason reason, double conf) {
				CameraModel::CameraMotion m;
				m.seq = kSeq; m.pairFrom = kSeq - 1u; m.pairTo = kSeq;
				m.pairSeconds = 1.0 / 24.0;
				m.valid = valid;
				m.reason = reason;
				m.confidence = conf;
				m.params.type = CameraModel::ModelType::Translation;
				m.params.h[2] = 12.0; m.params.h[5] = 0.0;
				m.picture.left = 0; m.picture.top = 0; m.picture.right = 1920; m.picture.bottom = 1080;
				VpSkeleton::OwnerFill f;
				f.renderThreadOnly = false;
				f.fill = [m](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.seq != kSeq) return false;
					uint8_t buf[CameraLink::kRecordPodMaxBytes]{};
					const size_t n = CameraLink::EncodeRecordPod(m, buf, sizeof(buf));
					if (n == 0) return false;
					out.bytes.assign(buf, buf + n);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP7CameraFit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP7CameraFit), std::move(f)) == Reg::Registered);
			};

			auto registerP2 = [&](VpSkeleton::SkeletonMemo& memo, float bwdWeight) {
				const float global[2][4] = { { 4.0f, 0.0f, 0.1f, 0.85f }, { -4.0f, 0.0f, 0.1f, bwdWeight } };
				const float second[2][4] = {};
				const VpMotion::P2PairRecord rec = VpMotion::MakeP2PairRecord(kSeq - 1u, kSeq, 1u, global, second, true, false);
				Assert::IsTrue(OpticalFlowTrust::GlobalUsable(rec.global[0]));
				Assert::AreEqual(bwdWeight > 0.5f, OpticalFlowTrust::GlobalUsable(rec.global[1]));
				VpSkeleton::OwnerFill f;
				f.renderThreadOnly = false;
				f.fill = [rec](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.seq != kSeq) return false;
					uint8_t buf[VpMotion::kP2PairRecordBytes]{};
					const size_t n = VpMotion::EncodeP2PairRecord(rec, buf, sizeof(buf));
					if (n != VpMotion::kP2PairRecordBytes) return false;
					out.bytes.assign(buf, buf + n);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP2VectorPair, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP2VectorPair), std::move(f)) == Reg::Registered);
			};
			auto registerTrustedP2 = [&](VpSkeleton::SkeletonMemo& memo) {
				registerP2(memo, 0.85f);
			};

			// 3. Trusted P7 pan (Reason::Ok, confidence = 0.85 >= 0.5):
			VpSkeleton::SkeletonMemo memoP7;
			registerP7(memoP7, true, CameraModel::Reason::Ok, 0.85);

			// Default U7 (negative control: vectorVeto OFF): cut stays UNVETOED.
			{
				VectorVeto vDefault;
				vDefault.trusted = true;
				vDefault.trust = 0.85;
				bool vetoed = true;
				Assert::IsTrue(ApplyVectorVeto(ev.cut, vDefault, &vetoed), L"default VectorVeto keeps U7 cut");
				Assert::IsFalse(vetoed, L"default VectorVeto reports vetoed == false");

				const SceneRestartAnswer aDef = SceneRestartOf(kSeq, panCutReader, false, false, nullptr, &memoP7);
				Assert::IsTrue(aDef.fromRecord && aDef.restart && !aDef.vectorVetoed, L"default U7 SceneRestartOf stays unvetoed");
				Assert::AreEqual(0.0f, aDef.historyKeep, 1e-6f);
			}

			// DP/TR vector-veto ON: pan cut IS VETOED (restart == false, vectorVetoed == true, historyKeep == 1.0f).
			{
				const SceneRestartAnswer aVeto = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, &memoP7);
				Assert::IsTrue(aVeto.fromRecord, L"scene record read");
				Assert::IsFalse(aVeto.restart, L"DP/TR vector-veto suppresses false pan cut");
				Assert::IsTrue(aVeto.vectorVetoed, L"vectorVetoed is visibly reported");
				Assert::AreEqual(1.0f, aVeto.historyKeep, 1e-6f, L"vetoed pan keeps full history");
			}

			// 4. P2 fallback when P7 is absent: trusted forward+backward P2 vetoes pan cut on DP/TR, unvetoed on default U7;
			//    negative control (M3 bwdOk): when backward global flow fails trust (w <= 0.5f), pan cut is NOT vetoed.
			{
				VpSkeleton::SkeletonMemo memoP2;
				registerTrustedP2(memoP2);
				const SceneRestartAnswer aDefP2 = SceneRestartOf(kSeq, panCutReader, false, false, nullptr, &memoP2);
				const SceneRestartAnswer aVetoP2 = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, &memoP2);
				Assert::IsTrue(aDefP2.restart && !aDefP2.vectorVetoed, L"default U7 unvetoed with P2");
				Assert::IsFalse(aVetoP2.restart, L"DP/TR vector-veto uses P2 fallback when P7 absent");
				Assert::IsTrue(aVetoP2.vectorVetoed);
				Assert::AreEqual(1.0f, aVetoP2.historyKeep, 1e-6f);

				for (float badBwdWeight : { 0.0f, 0.25f, 0.5f })
				{
					VpSkeleton::SkeletonMemo memoP2BadBwd;
					registerP2(memoP2BadBwd, badBwdWeight);
					const SceneRestartAnswer aBadBwd = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, &memoP2BadBwd);
					Assert::IsTrue(aBadBwd.restart && !aBadBwd.vectorVetoed,
						L"negative control (M3): P2 backward global flow failing trust (w <= 0.5) must NOT veto cut");
					Assert::AreEqual(0.0f, aBadBwd.historyKeep, 1e-6f);
				}
			}

			// 5. Negative control (a): P7 Reason::Cut fails closed EVEN IF P2 is trusted (real cut still restarts!).
			{
				VpSkeleton::SkeletonMemo memoP7Cut;
				registerP7(memoP7Cut, true, CameraModel::Reason::Cut, 0.95);
				registerTrustedP2(memoP7Cut);
				const SceneRestartAnswer aRealCut = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, &memoP7Cut);
				Assert::IsTrue(aRealCut.restart && !aRealCut.vectorVetoed,
					L"negative control: P7 Reason::Cut fails closed even when P2 is trusted");
				Assert::AreEqual(0.0f, aRealCut.historyKeep, 1e-6f);
			}

			// 6. Negative control (b): low trust (0.2 < 0.5), NaN trust, and absent memo/P7/P2 all fail closed.
			{
				VpSkeleton::SkeletonMemo memoLow, memoEmpty;
				registerP7(memoLow, true, CameraModel::Reason::Ok, 0.20);
				const SceneRestartAnswer aLow = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, &memoLow);
				const SceneRestartAnswer aNan = SceneRestartOf(kSeq, panCutReader, false, true, nanTrustReader, &memoP7);
				const SceneRestartAnswer aNull = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, nullptr);
				const SceneRestartAnswer aEmpty = SceneRestartOf(kSeq, panCutReader, false, true, nullptr, &memoEmpty);
				Assert::IsTrue(aLow.restart && !aLow.vectorVetoed, L"low trust < 0.5 fails closed");
				Assert::IsTrue(aNan.restart && !aNan.vectorVetoed, L"NaN trust fails closed");
				Assert::IsTrue(aNull.restart && !aNull.vectorVetoed, L"absent memo fails closed");
				Assert::IsTrue(aEmpty.restart && !aEmpty.vectorVetoed, L"empty memo (no P7/P2) fails closed");
			}

			// 7. Negative control (c): missing scene (!fromRecord) and fadeWithoutKeep are NEVER vetoed even with trusted P7.
			{
				const SceneRestartAnswer aMiss = SceneRestartOf(kSeq, missingReader, false, true, nullptr, &memoP7);
				Assert::IsFalse(aMiss.fromRecord, L"missing scene has !fromRecord");
				Assert::IsTrue(aMiss.restart && !aMiss.vectorVetoed, L"missing scene is never vetoed");

				const SceneRestartAnswer aFadeNoKeep = SceneRestartOf(kSeq, fadeNoKeepReader, false, true, nullptr, &memoP7);
				Assert::IsTrue(aFadeNoKeep.fromRecord && aFadeNoKeep.fadeWithoutKeep, L"fadeWithoutKeep detected");
				Assert::IsTrue(aFadeNoKeep.restart && !aFadeNoKeep.vectorVetoed, L"fadeWithoutKeep is never vetoed");
			}
		}

		// W23-C2-S2-H1 (bff541a87): FlowGlobal encodes binary validity (1.0f) in rec.global[d][3] and cell-agreement
		// share in rec.global[d][2] = clamp(1.05f - 1.5f * share, 0.05f, 1.0f). ReadMemoVectorTrust must invert
		// bidirectional rec.global[0/1][2] instead of reading binary [3], so low-agreement cuts (share = 0.25 < 0.50,
		// sigma = 0.675 < 0.90, [3] = 1.0f) are NEVER falsely vetoed, while high bidirectional agreement (share >= 0.55)
		// vetoes pan cuts; same-input negative control reading rec.global[0][3] falsely vetoes every usable P2 cut.
		TEST_METHOD(P2VectorTrustDerivesCellAgreementShareFromGlobalSigmaInsteadOfBinaryValidityFlag)
		{
			using Reg = VpSkeleton::SkeletonMemo::Registration;
			using namespace VpDetailRestore;

			static constexpr uint64_t kSeq = 77u;
			auto cutReader = [](uint64_t seq, FrameAnalysis::Scene& sc) -> bool {
				if (seq != kSeq) return false;
				sc = FrameAnalysis::Scene();
				sc.cut = true;
				sc.confirmed = true;
				sc.cutStrength = 1.0f;
				return true;
			};

			auto sigmaFromShare = [](float share) -> float {
				const float raw = 1.05f - 1.5f * share;
				return (std::max)(0.05f, (std::min)(1.0f, raw));
			};
			auto registerFlowGlobalP2 = [&](VpSkeleton::SkeletonMemo& memo, float fwdShare, float bwdShare) -> VpMotion::P2PairRecord {
				const float global[2][4] = {
					{ 6.0f, 0.0f, sigmaFromShare(fwdShare), 1.0f },
					{ -6.0f, 0.0f, sigmaFromShare(bwdShare), 1.0f }
				};
				const float second[2][4] = {};
				const VpMotion::P2PairRecord rec = VpMotion::MakeP2PairRecord(kSeq - 1u, kSeq, 1u, global, second, true, false);
				VpSkeleton::OwnerFill f;
				f.renderThreadOnly = false;
				f.fill = [rec](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.seq != kSeq) return false;
					uint8_t buf[VpMotion::kP2PairRecordBytes]{};
					const size_t n = VpMotion::EncodeP2PairRecord(rec, buf, sizeof(buf));
					if (n != VpMotion::kP2PairRecordBytes) return false;
					out.bytes.assign(buf, buf + n);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP2VectorPair, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP2VectorPair), std::move(f)) == Reg::Registered);
				return rec;
			};

			// Case A: Real cut with usable global vectors (sigma = 0.675 < 0.90, [3] = 1.0f) but low cell agreement (share = 0.25 < 0.50).
			{
				VpSkeleton::SkeletonMemo memoLowShare;
				const VpMotion::P2PairRecord rec = registerFlowGlobalP2(memoLowShare, 0.25f, 0.25f);
				Assert::IsTrue(OpticalFlowTrust::GlobalUsable(rec.global[0]) && OpticalFlowTrust::GlobalUsable(rec.global[1]),
					L"precondition: both global[0] and global[1] pass GlobalUsable (sigma=0.675 < 0.90, [3]=1.0f)");

				// Same-input negative control: pre-fix bug read rec.global[0][3] == 1.0 >= 0.50 and falsely vetoed the real cut!
				const double brokenBinaryTrust = static_cast<double>(rec.global[0][3]);
				Assert::IsTrue(brokenBinaryTrust >= VpUnit::CutFadeJudge::kVectorVetoMinTrust,
					L"negative control: naive rec.global[0][3] reads binary validity 1.0 >= 0.50 on a 25%-agreement cut");

				const SceneRestartAnswer ans = SceneRestartOf(kSeq, cutReader, false, true, nullptr, &memoLowShare);
				Assert::IsTrue(ans.fromRecord && ans.restart && !ans.vectorVetoed,
					L"S2-H1: 25% cell-agreement share (< 0.50) must NOT veto a real scene cut despite [3] == 1.0f");
				Assert::AreEqual(0.0f, ans.historyKeep, 1e-6f);
			}

			// Case B: Asymmetric agreement (fwd share = 0.65 >= 0.50, bwd share = 0.30 < 0.50) -> min(fwd, bwd) = 0.30 < 0.50 fails closed.
			{
				VpSkeleton::SkeletonMemo memoAsym;
				const VpMotion::P2PairRecord rec = registerFlowGlobalP2(memoAsym, 0.65f, 0.30f);
				Assert::IsTrue(OpticalFlowTrust::GlobalUsable(rec.global[0]) && OpticalFlowTrust::GlobalUsable(rec.global[1]));
				const SceneRestartAnswer ans = SceneRestartOf(kSeq, cutReader, false, true, nullptr, &memoAsym);
				Assert::IsTrue(ans.restart && !ans.vectorVetoed,
					L"S2-H1: asymmetric P2 share (bwd 0.30 < 0.50) must NOT veto scene cut");
			}

			// Case C: High bidirectional cell agreement (fwd = 0.60, bwd = 0.58 -> both >= 0.50) vetoes pan cut cleanly.
			{
				VpSkeleton::SkeletonMemo memoHighShare;
				registerFlowGlobalP2(memoHighShare, 0.60f, 0.58f);
				const SceneRestartAnswer ans = SceneRestartOf(kSeq, cutReader, false, true, nullptr, &memoHighShare);
				Assert::IsTrue(ans.fromRecord && !ans.restart && ans.vectorVetoed,
					L"S2-H1: bidirectional cell-agreement share >= 0.50 vetoes pan cut");
				Assert::AreEqual(1.0f, ans.historyKeep, 1e-6f);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DetailPulseMathGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DetailPulseMathGuards)
		{
			using namespace DetailPulse;
			const double qn = std::numeric_limits<double>::quiet_NaN(), pi = std::numeric_limits<double>::infinity(), ni = -pi;
			Assert::IsTrue(ClampCap(qn) == kCapMin && ClampCap(ni) == kCapMin && ClampCap(pi) == kCapMax && ClampCap(1.35) == 1.35);
			double g1 = 0.0, g2 = 0.0;
			for (double b : { qn, pi, ni, 0.0, -24.0 })
			{
				BandGains(b, b, b, b, b, 1.0, g1, g2);
				Assert::IsTrue(RateHz(b) == kReferenceHz && WindowFrames(b) == 4 && Gain(b, 2.0, 1.35) == 1.0 && Gain(4.0, b, 1.35) == 1.0 && g1 == 1.0 && g2 == 1.0);
			}
			Assert::IsTrue(RateHz(50.0) == 50.0 && WindowFrames(1e-9) == 1 && WindowFrames(1e20) == kRingSlots - 2 && Gain(4.0, 2.0, 1.5) > 1.35);
			Assert::IsTrue(EightBitStep(-8) == 1.0 && EightBitStep(10) == 4.0 && EightBitStep(1000) == 256.0);
			BandGains(4.0, 6.0, 2.0, 2.0, 1.35, 1.0, g1, g2);
			Assert::IsTrue(g1 > 1.05 && g2 > 1.05);
			BandGains(qn, 6.0, 2.0, 2.0, pi, 1.0, g1, g2);
			Assert::IsTrue(g1 == 1.0 && std::isfinite(g2) && g2 > 1.1 && g2 <= kCapMax);
		}
	};
}
