// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera link K1-2: PairInput assembly and the stamp -> generation mapping (F3). CPU only.
#include "CameraLinkTestSupport.h"
#include <VP-V/modules/motion/estimation/global_model/link/PairAssembly.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/modules/motion/estimation/global_model/link/FieldCopy.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	TEST_CLASS(PairAssemblyTests)
	{
	public:
		static VpIndicator::Stamp Base()
		{
			VpIndicator::Stamp s;
			s.era = 7;
			for (size_t i = 0; i < size_t(VpIndicator::kCounterCount); ++i)
				s.v[i] = static_cast<uint32_t>(3 + i);
			return s;
		}

		TEST_METHOD(GenerationChangesOnlyOnFullContinuityAndMotionSettings)
		{
			using namespace VpIndicator;
			const Stamp base = Base();
			const uint64_t g0 = CameraLink::GenerationsOf(base);
			Assert::AreEqual(g0, CameraLink::GenerationsOf(base), L"deterministic");
			const Counter moves[] = { kFull, kContinuity, kSettingsMotion };
			for (Counter c : moves)
			{
				Stamp s = base;
				s.v[c] += 1;
				Assert::IsTrue(CameraLink::GenerationsOf(s) != g0, L"must change");
			}
			Stamp era = base;
			era.era += 1;
			Assert::IsTrue(CameraLink::GenerationsOf(era) != g0, L"a new era is a new generation");
			const Counter quiet[] = { kTiming, kRebaseH, kRebaseV, kGraph, kSettingsRebase, kSettingsAnalysis, kSettingsOutput };
			for (Counter c : quiet)
			{
				Stamp s = base;
				s.v[c] += 5;
				Assert::AreEqual(g0, CameraLink::GenerationsOf(s), L"must NOT change (re-base is Ignore, timing relatches)");
			}
		}

		TEST_METHOD(AncientAndSlipAreNotFitted)
		{
			CameraSynth::Field f(CameraSynth::Grid4K());
			f.FromModel(CameraSynth::PanModel(10, 0));
			auto copy = CameraLinkTest::CopyOf(f, 4);
			CameraLink::PairFacts facts;
			facts.pairSeconds = 1.0 / 24;
			CameraModel::PairInput in;
			VpIndicator::Stamp ancient = Base();
			ancient.ancient = true;
			Assert::IsTrue(CameraLink::AssemblePair(*copy, facts, ancient, in) == CameraLink::AssembleStatus::NotFittedAncient);
			facts.spansSlip = true;
			Assert::IsTrue(CameraLink::AssemblePair(*copy, facts, Base(), in) == CameraLink::AssembleStatus::NotFittedSlip);
			facts.spansSlip = false;
			CameraLink::FieldCopy empty;
			Assert::IsTrue(CameraLink::AssemblePair(empty, facts, Base(), in) == CameraLink::AssembleStatus::NoField);
			const CameraModel::CameraMotion nf = CameraLink::NotFittedRecord(4, 3, 4);
			Assert::IsFalse(nf.valid);
			Assert::IsTrue(nf.reason == CameraModel::Reason::GenerationReset);
		}

		TEST_METHOD(RectFlagsEngineGlobalAndPointersMapThrough)
		{
			CameraSynth::Field f(CameraSynth::Grid4K());
			f.FromModel(CameraSynth::PanModel(10, 2), true);
			auto copy = CameraLinkTest::CopyOf(f, 9);
			CameraLink::PairFacts facts;
			facts.pairSeconds = 0.05;
			facts.picture.left = 0; facts.picture.top = 120; facts.picture.right = 3840; facts.picture.bottom = 2040;
			facts.cut = true; facts.fade = true; facts.flash = true;
			facts.fadeGain = 0.5; facts.fadeOffset = 0.1;
			facts.haveEngineGlobal = true; facts.engineGx = 3; facts.engineGy = -4;
			facts.deadlineMicros = 12345;
			CameraModel::PairInput in;
			CameraLink::AssembleInfo info;
			const VpIndicator::Stamp st = Base();
			Assert::IsTrue(CameraLink::AssemblePair(*copy, facts, st, in, &info) == CameraLink::AssembleStatus::Ready);
			Assert::IsFalse(info.pictureWasEmpty);
			Assert::IsFalse(info.noBackward);
			Assert::IsTrue(in.picture == facts.picture);
			Assert::IsTrue(in.cut && in.fade && in.flash);
			Assert::AreEqual(0.5, in.fadeGain);
			Assert::IsTrue(in.haveEngineGlobal && in.engineGx == 3 && in.engineGy == -4);
			Assert::AreEqual(int64_t(12345), in.deadlineMicros);
			Assert::AreEqual(uint64_t(9), in.seq);
			Assert::AreEqual(uint64_t(8), in.pairFrom);
			Assert::AreEqual(uint64_t(9), in.pairTo);
			Assert::AreEqual(0.05, in.pairSeconds);
			Assert::AreEqual(uint64_t(0), in.rebaseGeneration, L"re-base generation is always 0");
			Assert::AreEqual(CameraLink::GenerationsOf(st), in.resyncGeneration);
			Assert::IsTrue(in.fwdX == copy->fwdX.data() && in.bwdY == copy->bwdY.data(), L"points into the copy, no second copy");
			Assert::IsTrue(in.textGuard == nullptr && in.texture == nullptr && in.pixelResidual == nullptr);
		}

		TEST_METHOD(EmptyPictureMeansFullFrameAndNoBackwardIsNeutral)
		{
			CameraSynth::Field f(CameraSynth::Grid4K());
			f.FromModel(CameraSynth::PanModel(10, 0), false);
			auto copy = CameraLinkTest::CopyOf(f, 3);
			CameraLink::PairFacts facts;
			facts.pairSeconds = 1.0 / 24;
			CameraModel::PairInput in;
			CameraLink::AssembleInfo info;
			Assert::IsTrue(CameraLink::AssemblePair(*copy, facts, Base(), in, &info) == CameraLink::AssembleStatus::Ready);
			Assert::IsTrue(info.pictureWasEmpty && info.noBackward);
			Assert::AreEqual(int(f.gridW * f.blockSize), in.picture.right);
			Assert::AreEqual(int(f.gridH * f.blockSize), in.picture.bottom);
			Assert::IsTrue(in.bwdX == nullptr && in.bwdY == nullptr);
			// The assembled pair fits: a pan over the full frame is Ok.
			CameraModel::Fitter fitter;
			const CameraModel::CameraMotion r = fitter.Fit(in);
			Assert::IsTrue(r.valid && r.reason == CameraModel::Reason::Ok);
		}
	};

	TEST_CLASS(PairBackwardTrustSeam21Tests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SeedToSourceGridEnforcesBackwardToForwardCycleConsistency)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SeedToSourceGridEnforcesBackwardToForwardCycleConsistency)
		{
			CameraLink::SeedLayout layout;
			layout.gridW = 6;
			layout.gridH = 2;
			layout.per = 1;
			layout.sourceGridW = 6;
			layout.sourceGridH = 2;
			layout.scaleToSourcePx = 2.0f;
			layout.sadTrustMax = 0.08f;
			layout.consistencyPx = 1.0f;
			layout.weightPenalty = 0.04f;

			const size_t cells = static_cast<size_t>(layout.gridW) * static_cast<size_t>(layout.gridH);
			std::vector<float> fwd(cells * 4u, 0.0f);
			std::vector<float> bwd(cells * 4u, 0.0f);
			for (size_t i = 0; i < cells; ++i)
			{
				// Uniform background pan: +8 seed px (1 cell right) forward, -8 seed px (1 cell left) backward, low SAD.
				fwd[i * 4u + 0u] = 8.0f;
				fwd[i * 4u + 1u] = 0.0f;
				fwd[i * 4u + 2u] = 0.01f;
				fwd[i * 4u + 3u] = 1.0f;

				bwd[i * 4u + 0u] = -8.0f;
				bwd[i * 4u + 1u] = 0.0f;
				bwd[i * 4u + 2u] = 0.01f;
				bwd[i * 4u + 3u] = 1.0f;
			}

			// Asymmetric occluded backward vector at cell (4, 0): forward vector (+8 -> cell 5 where bwd = -8) is consistent,
			// while backward vector (-16 -> cell 2 where fwd = +8) has low SAD (0.01) but fails cycle consistency (|-16 + 8| = 8 > 1).
			const size_t occludedCell = 4u;
			bwd[occludedCell * 4u + 0u] = -16.0f;
			bwd[occludedCell * 4u + 1u] = 0.0f;
			bwd[occludedCell * 4u + 2u] = 0.01f;
			bwd[occludedCell * 4u + 3u] = 1.0f;

			// Negative control: SAD-only backward check falsely trusts the occluded backward vector because SAD 0.01 <= 0.08.
			const float bw = 1.0f;
			const bool sadOnlyBackwardTrust =
				(bwd[occludedCell * 4u + 2u] + (1.0f - bw) * layout.weightPenalty) <= layout.sadTrustMax;
			Assert::IsTrue(sadOnlyBackwardTrust, L"negative control: SAD-only rule falsely accepts occluded backward vector");

			CameraLink::FieldCopy fc;
			Assert::IsTrue(CameraLink::SeedToSourceGrid(fwd.data(), bwd.data(), layout, fc));

			// Background cell (1, 0): both forward and backward cycle-consistent -> both trusted.
			Assert::AreEqual(1.0f, fc.fwdTrust[1], 1e-6f);
			Assert::AreEqual(1.0f, fc.bwdTrust[1], 1e-6f);
			Assert::AreEqual(-16.0f, fc.bwdX[1], 1e-6f);

			// Occluded cell (4, 0): forward remains trusted, backward vector value is preserved, backward trust is 0.
			Assert::AreEqual(1.0f, fc.fwdTrust[occludedCell], 1e-6f);
			Assert::AreEqual(-32.0f, fc.bwdX[occludedCell], 1e-6f);
			Assert::AreEqual(0.0f, fc.bwdTrust[occludedCell], 1e-6f,
				L"SeedToSourceGrid must reject backward vector failing backward->forward cycle consistency");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CopyAheadAndAheadToSourceGridUseBackwardCellTrustInsteadOfForwardTrust)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CopyAheadAndAheadToSourceGridUseBackwardCellTrustInsteadOfForwardTrust)
		{
			const int gridW = 8, gridH = 4, cellPx = 4;
			const size_t cells = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
			std::vector<int16_t> rawFwd(cells * 2u, 0);
			std::vector<int16_t> rawBwd(cells * 2u, 0);
			std::vector<uint8_t> fwdCost(cells, 2u);
			std::vector<uint8_t> bwdCost(cells, 2u);

			for (size_t i = 0; i < cells; ++i)
			{
				// Background pan: +4 engine px (+128 S10.5) forward, -4 engine px (-128 S10.5) backward.
				rawFwd[i * 2u + 0u] = 128;
				rawBwd[i * 2u + 0u] = -128;
			}

			// Cell (5, 1) (block (2, 0)) on frame N: forward is consistent (+4 -> cell (6, 1) where bwd = -4 -> err = 0),
			// while backward is occluded (+4 -> cell (6, 1) where fwd = +4 -> err = 8 engine px, high bwdCost = 96).
			const size_t bwdOccluded = static_cast<size_t>(1) * gridW + 5u;
			rawBwd[bwdOccluded * 2u + 0u] = 128;
			bwdCost[bwdOccluded] = 96u;

			// Cell (2, 1) (block (1, 0)): forward is disoccluded (+8 -> cell (4, 1) where bwd = -4 -> err = 4 engine px, high fwdCost = 96),
			// while backward is consistent (-4 -> cell (1, 1) in clean block (0, 0) where fwd = +4, ft = 1 -> err = 0, low bwdCost = 2).
			const size_t fwdDisoccluded = static_cast<size_t>(1) * gridW + 2u;
			rawFwd[fwdDisoccluded * 2u + 0u] = 256;
			fwdCost[fwdDisoccluded] = 96u;

			const float tolEngine = 1.5f;
			MemoFixture memo(rawFwd, rawBwd, fwdCost, bwdCost, gridW, gridH, cellPx, /*exposeBackward=*/true);
			VpMotion::FlowView view = MakeView(rawFwd, rawBwd, fwdCost, bwdCost, gridW, gridH, cellPx, &memo);

			CameraLink::AheadCopy ahead;
			Assert::IsTrue(CameraLink::CopyAhead(view, 10u, tolEngine, ahead) == CameraLink::AheadRefusal::None);
			Assert::AreEqual(cells, ahead.trust.size());
			Assert::AreEqual(cells, ahead.bwdTrust.size());

			CameraLink::FieldCopy fc;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(ahead, 4, 2, fc));

			// Negative control: copying forward trust into bwdTrust gets BOTH asymmetric occlusion cells backwards!
			Assert::IsTrue(fc.fwdTrust[bwdOccluded] > 0.9f, L"cell (5, 1) forward vector is consistent and high-trust");
			Assert::AreEqual(0.0f, fc.bwdTrust[bwdOccluded], 1e-6f,
				L"cell (5, 1) occluded backward vector must carry 0 backward trust, not frame N-1 forward trust");

			Assert::AreEqual(0.0f, fc.fwdTrust[fwdDisoccluded], 1e-6f,
				L"cell (2, 1) disoccluded forward vector has 0 forward trust");
			Assert::IsTrue(fc.bwdTrust[fwdDisoccluded] > 0.9f,
				L"cell (2, 1) consistent backward vector must retain high backward trust");

			// Cycle-consistency contract: when an older/fake memo returns nullptr for CellTrustBackward,
			// AheadToSourceGrid derives backward trust from forward/backward cycle consistency (not copying fwdTrust).
			MemoFixture legacyMemo(rawFwd, rawBwd, fwdCost, bwdCost, gridW, gridH, cellPx, /*exposeBackward=*/false);
			VpMotion::FlowView legacyView = MakeView(rawFwd, rawBwd, fwdCost, bwdCost, gridW, gridH, cellPx, &legacyMemo);
			CameraLink::AheadCopy legacyAhead;
			Assert::IsTrue(CameraLink::CopyAhead(legacyView, 10u, tolEngine, legacyAhead) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(legacyAhead.bwdTrust.empty());
			CameraLink::FieldCopy legacyFc;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(legacyAhead, 4, 2, legacyFc));
			Assert::AreEqual(0.0f, legacyFc.bwdTrust[bwdOccluded], 1e-6f);
			Assert::IsTrue(legacyFc.bwdTrust[fwdDisoccluded] > 0.9f);
		}

	private:
		class MemoFixture final : public VpMotion::IFlowTrustMemo
		{
		public:
			MemoFixture(const std::vector<int16_t>& fwd, const std::vector<int16_t>& bwd,
				const std::vector<uint8_t>& fwdCost, const std::vector<uint8_t>& bwdCost,
				int gridW, int gridH, int cellPx, bool exposeBackward)
				: m_fwd(fwd), m_bwd(bwd), m_fwdCost(fwdCost), m_bwdCost(bwdCost),
				m_gridW(gridW), m_gridH(gridH), m_cellPx(cellPx), m_exposeBackward(exposeBackward)
			{
			}

			const float* CellTrust(float tol) const override
			{
				ComputeDirection(m_fwd, m_bwd, m_fwdCost, tol, m_cachedFwd);
				return m_cachedFwd.empty() ? nullptr : m_cachedFwd.data();
			}

			const float* CellTrustBackward(float tol) const override
			{
				if (!m_exposeBackward)
					return nullptr;
				ComputeDirection(m_bwd, m_fwd, m_bwdCost, tol, m_cachedBwd);
				return m_cachedBwd.empty() ? nullptr : m_cachedBwd.data();
			}

		private:
			void ComputeDirection(const std::vector<int16_t>& primary, const std::vector<int16_t>& opposite,
				const std::vector<uint8_t>& costs, float tol, std::vector<float>& out) const
			{
				const int blockPx = 8;
				const int per = OpticalFlowTrust::CellsPerBlock(m_cellPx, blockPx);
				const int bx = (m_gridW + per - 1) / per;
				const int by = (m_gridH + per - 1) / per;
				std::vector<float> blockCost, fbErr;
				if (!OpticalFlowTrust::CostWeights(costs, m_gridW, m_gridH, m_cellPx, blockPx, bx, by, blockCost) ||
					!OpticalFlowTrust::FbError(primary, opposite, m_gridW, m_gridH, m_cellPx, fbErr))
				{
					out.clear();
					return;
				}
				OpticalFlowTrust::CellTrust(blockCost, bx, by, fbErr, m_gridW, m_gridH, m_cellPx, blockPx, tol, out);
			}

			std::vector<int16_t> m_fwd, m_bwd;
			std::vector<uint8_t> m_fwdCost, m_bwdCost;
			int m_gridW = 0, m_gridH = 0, m_cellPx = 4;
			bool m_exposeBackward = true;
			mutable std::vector<float> m_cachedFwd;
			mutable std::vector<float> m_cachedBwd;
		};

		static VpMotion::FlowView MakeView(const std::vector<int16_t>& rawFwd, const std::vector<int16_t>& rawBwd,
			const std::vector<uint8_t>& fwdCost, const std::vector<uint8_t>& bwdCost,
			int gridW, int gridH, int cellPx, const VpMotion::IFlowTrustMemo* memo)
		{
			VpMotion::FlowView v;
			v.from = 9u;
			v.to = 10u;
			v.gridW = gridW;
			v.gridH = gridH;
			v.cellEnginePx = cellPx;
			v.engineW = gridW * cellPx;
			v.engineH = gridH * cellPx;
			v.rawUnitsPerEnginePx = 32.0;
			v.enginePxToSource = 2.0;
			v.enginePxToSourceY = 2.0;
			v.blockSize = cellPx * 2.0;
			v.blockSizeY = cellPx * 2.0;
			v.rawForward = rawFwd.data();
			v.rawBackward = rawBwd.data();
			v.forwardCost = fwdCost.data();
			v.backwardCost = bwdCost.data();
			v.trustMemo = memo;
			return v;
		}
	};
}
