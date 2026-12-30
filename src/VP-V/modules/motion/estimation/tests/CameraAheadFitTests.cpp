// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

// Camera AHEAD FIT (owner decision, reset 1): the fit reads the ahead NVOF pair (IVectorEngine::FlowOf) and publishes P7 on time when it
// finished before the frame's seal, else through the lag bridge. CPU only: the copy and the layout checks, the conversion onto the 16-px
// source grid (half- and quarter-size cells, deterministic), the ONE engine trust (OpticalFlowTrust::CellTrust = MV5's formula), F2
// provenance (Ahead accepted, Live still refused), the worker's park / on-time / bridge decisions, the resync re-check at the seal and at
// use, the deterministic path (the bridge) and "off is inert".
#include "CameraLinkTestSupport.h"
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/OpticalFlowTrust.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <type_traits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CameraAheadFitTestsNs
{
	// Provenance by type: the ahead input is made only from a FlowView (the producer's unguided pair), never from the guided field or
	// the seed, and it is not either of them.
	static_assert(!std::is_constructible<CameraLink::AheadCopy, const VpMotion::VerifiedField&>::value, "ahead from the guided field");
	static_assert(!std::is_constructible<CameraLink::AheadCopy, const VpMotion::SeedField&>::value, "ahead from the seed");
	static_assert(!std::is_base_of<VpMotion::VerifiedField, CameraLink::AheadCopy>::value, "ahead is not a verified field");
	static_assert(!std::is_assignable<CameraLink::AheadCopy&, const VpMotion::VerifiedField&>::value, "verified field assigns to ahead");

	// A synthetic engine pair: S10.5 vectors per 4 x 4 cell of an engineW x engineH luma.
	struct Pair : public VpMotion::IFlowTrustMemo
	{
		int engineW = 0, engineH = 0, gridW = 0, gridH = 0;
		double toSource = 2.0;   // source px per engine px
		std::vector<int16_t> fwd, bwd;
		std::vector<uint8_t> cost;
		Pair(int w, int h, double scale) : engineW(w), engineH(h), gridW((w + 3) / 4), gridH((h + 3) / 4), toSource(scale)
		{
			fwd.assign(static_cast<size_t>(gridW) * gridH * 2, 0);
			bwd.assign(fwd.size(), 0);
			cost.assign(static_cast<size_t>(gridW) * gridH, 10);
		}
		// A uniform motion of (sx, sy) SOURCE px (consistent backward).
		void Uniform(double sx, double sy)
		{
			for (size_t i = 0; i < cost.size(); ++i)
			{
				fwd[i * 2] = static_cast<int16_t>(std::lround(sx / toSource * 32.0));
				fwd[i * 2 + 1] = static_cast<int16_t>(std::lround(sy / toSource * 32.0));
				bwd[i * 2] = static_cast<int16_t>(-fwd[i * 2]);
				bwd[i * 2 + 1] = static_cast<int16_t>(-fwd[i * 2 + 1]);
			}
		}
		// The engine memo's stand-in (FlowView::CellTrust): OpticalFlowTrust::CellTrust of this pair's own arrays, one plane per tolerance
		// (a real engine's lease does the same; its bit-equality is pinned by FlowOfTests, TheEngineMemoTrustEqualsTheRetiredPrivateRecompute).
		const float* CellTrust(float tol) const override
		{
			uint32_t bits;
			std::memcpy(&bits, &tol, sizeof(bits));
			auto it = memo.find(bits);
			if (it != memo.end())
				return it->second.empty() ? nullptr : it->second.data();
			std::vector<float> blockCost, cellError, trust;
			const int blockPx = MotionAhead::Flow::kBlockPx;
			const int blocksX = (engineW + blockPx - 1) / blockPx, blocksY = (engineH + blockPx - 1) / blockPx;
			const bool ok = OpticalFlowTrust::CostWeights(cost, gridW, gridH, NvOpticalFlow::Engine::Grid, blockPx, blocksX, blocksY, blockCost) &&
				OpticalFlowTrust::FbError(fwd, bwd, gridW, gridH, NvOpticalFlow::Engine::Grid, cellError) &&
				OpticalFlowTrust::CellTrust(blockCost, blocksX, blocksY, cellError, gridW, gridH, NvOpticalFlow::Engine::Grid, blockPx, tol, trust);
			auto& slot = memo[bits];
			if (ok)
				slot = std::move(trust);
			return slot.empty() ? nullptr : slot.data();
		}
		mutable std::map<uint32_t, std::vector<float>> memo;
		VpMotion::FlowView View(uint64_t seq) const
		{
			VpMotion::FlowView v;
			v.trustMemo = this;
			v.from = seq - 1;
			v.to = seq;
			v.gridW = gridW;
			v.gridH = gridH;
			v.blockSize = 4.0 * toSource;
			v.rawForward = fwd.data();
			v.rawBackward = bwd.data();
			v.forwardCost = cost.data();
			v.backwardCost = cost.data();
			v.rawUnitsPerEnginePx = 32.0;
			v.enginePxToSource = toSource;
			v.cellEnginePx = 4;
			v.engineW = engineW;
			v.engineH = engineH;
			return v;
		}
	};

	// MV5's per-cell trust exactly as SK-MV wrote it inline (SharedMotionSource::Take, forward): the reference CellTrust must equal.
	std::vector<float> Mv5Trust(const CameraLink::AheadCopy& a, float consistencyPx)
	{
		std::vector<float> cellError, blockCost;
		OpticalFlowTrust::FbError(a.forward, a.backward, a.gridW, a.gridH, NvOpticalFlow::Engine::Grid, cellError);
		const int blocksX = (a.engineW + MotionAhead::Flow::kBlockPx - 1) / MotionAhead::Flow::kBlockPx;
		const int blocksY = (a.engineH + MotionAhead::Flow::kBlockPx - 1) / MotionAhead::Flow::kBlockPx;
		OpticalFlowTrust::CostWeights(a.forwardCost, a.gridW, a.gridH, NvOpticalFlow::Engine::Grid, MotionAhead::Flow::kBlockPx, blocksX, blocksY, blockCost);
		const int perBlock = OpticalFlowTrust::CellsPerBlock(NvOpticalFlow::Engine::Grid, MotionAhead::Flow::kBlockPx);
		std::vector<float> t(a.Cells());
		for (size_t i = 0; i < t.size(); ++i)
		{
			const int cx = static_cast<int>(i % static_cast<size_t>(a.gridW)), cy = static_cast<int>(i / static_cast<size_t>(a.gridW));
			const size_t block = static_cast<size_t>((std::min)(cy / perBlock, blocksY - 1)) * blocksX + (std::min)(cx / perBlock, blocksX - 1);
			t[i] = blockCost[block] * OpticalFlowTrust::FallOff(consistencyPx, 2.0f * consistencyPx, cellError[i]);
		}
		return t;
	}

	// W1-C3: the producer's flow for a synthetic pair (its worker's FlowGlobals + FlowExtras) and the view FlowOf serves for it (the
	// engine fills the extras exactly so: VectorEngine.cpp FlowOf).
	MotionAhead::Flow FlowOfPair(const Pair& p, bool general)
	{
		MotionAhead::Flow f;
		f.halfW = p.engineW;
		f.halfH = p.engineH;
		f.gridW = p.gridW;
		f.gridH = p.gridH;
		f.forward = p.fwd;
		f.backward = p.bwd;
		f.forwardCost = p.cost;
		f.backwardCost = p.cost;
		MotionAhead::FlowGlobals(f, general);
		MotionAhead::FlowExtras(f);
		return f;
	}
	VpMotion::FlowView ViewWithExtras(const Pair& p, const MotionAhead::Flow& f, uint64_t seq)
	{
		VpMotion::FlowView v = p.View(seq);
		v.haveGlobal = f.globalSet;
		v.globalGeneral = f.globalGeneral;
		for (int d = 0; d < 2; ++d)
			for (int k = 0; k < 4; ++k)
			{
				v.global[d][k] = f.global[d][k];
				v.second[d][k] = f.second[d][k];
			}
		v.costWeight = f.costWeight.data();
		v.blocksX = f.blocksX;
		v.blocksY = f.blocksY;
		v.fbError = f.fbError.data();
		v.extrasBlockPx = MotionAhead::Flow::kBlockPx;
		v.extrasCellPx = NvOpticalFlow::Engine::Grid;
		v.extrasUnitsPerEnginePx = 32.0;
		return v;
	}
	void Randomise(Pair& p, uint32_t seed)
	{
		uint32_t r = seed;
		auto rnd = [&r]() { r = r * 1664525u + 1013904223u; return r >> 8; };
		for (size_t i = 0; i < p.cost.size(); ++i)
		{
			p.fwd[i * 2] = static_cast<int16_t>(static_cast<int>(rnd() % 200) - 100 + 150);
			p.fwd[i * 2 + 1] = static_cast<int16_t>(static_cast<int>(rnd() % 200) - 100 - 60);
			p.bwd[i * 2] = static_cast<int16_t>(-p.fwd[i * 2] + static_cast<int>(rnd() % 64) - 32);
			p.bwd[i * 2 + 1] = static_cast<int16_t>(-p.fwd[i * 2 + 1] + static_cast<int>(rnd() % 64) - 32);
			p.cost[i] = static_cast<uint8_t>(rnd() % 60);
		}
	}

	// A second rig whose P7 is sealed AT its frame (the on-time target: what the skeleton lane would be).
	VpSkeleton::LaneLeaseSource SourceOf(VideoProcessorTest::CameraLinkTest::Rig& r)
	{
		VpSkeleton::SlotTable* t = r.table.get();
		VpSkeleton::CpuBuffers* b = r.bytes.get();
		VpIndicator::Indicator* i = r.indicator.get();
		return [t, b, i]() { return VpSkeleton::LaneLease::Borrow(t, b, i); };
	}

	// The skeleton's seal of frame seq in the on-time rig: Resolve with the frame's stamp; a product published outside is never live-filled.
	void SealAt(VideoProcessorTest::CameraLinkTest::Rig& r, uint64_t seq)
	{
		r.table->Resolve(seq, r.indicator->StampOf(seq), [](const VpSkeleton::Node&, uint64_t, int, VpAncestry::Header&, uint32_t) { return false; });
	}

	std::shared_ptr<CameraLink::FieldCopy> AheadField(uint64_t seq, double tx)
	{
		auto f = VideoProcessorTest::CameraLinkTest::PanJob(seq, tx).field;
		auto c = std::make_shared<CameraLink::FieldCopy>(*f);
		c->origin = CameraLink::FieldOrigin::Ahead;
		return c;
	}

	bool Has(const std::vector<std::string>& lines, const std::string& needle)
	{
		for (const std::string& l : lines)
			if (l.find(needle) != std::string::npos)
				return true;
		return false;
	}
}

namespace VideoProcessorTest
{
	using namespace CameraAheadFitTestsNs;

	TEST_CLASS(CameraAheadFitTests)
	{
	public:
		TEST_METHOD(TheCopyReadsTheLayoutFromTheViewAndOwnsItsArrays)
		{
			Pair p(960, 540, 2.0);
			p.Uniform(3.0, -1.0);
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(p.View(7), 7, 2.0f, a) == CameraLink::AheadRefusal::None);
			Assert::AreEqual(240, a.gridW);
			Assert::AreEqual(135, a.gridH);
			Assert::AreEqual(8.0, a.CellSourcePx(), 1e-12, L"4 engine px x 2 source px per engine px");
			const int16_t before = a.forward[0];
			p.fwd[0] = 999;   // the engine's lease is replaced by the next FlowOf: the copy must not see it
			Assert::AreEqual(before, a.forward[0], L"copied at once, never pointing into the view");
			// Never guessed: wrong frame, no backward, inconsistent grid.
			Assert::IsTrue(CameraLink::CopyAhead(p.View(7), 8, 2.0f, a) == CameraLink::AheadRefusal::NoPair);
			VpMotion::FlowView v = p.View(7);
			v.rawBackward = nullptr;
			Assert::IsTrue(CameraLink::CopyAhead(v, 7, 2.0f, a) == CameraLink::AheadRefusal::Incomplete);
			v = p.View(7);
			v.gridW += 1;
			Assert::IsTrue(CameraLink::CopyAhead(v, 7, 2.0f, a) == CameraLink::AheadRefusal::Layout);
			v = p.View(7);
			v.cellEnginePx = 8;   // the cell size is read, not assumed: an 8-px cell does not fit this grid
			Assert::IsTrue(CameraLink::CopyAhead(v, 7, 2.0f, a) == CameraLink::AheadRefusal::Layout);
		}

		// R3 wiring (0dc594f86, audit4 D): the copy takes the pair's engine-size luma only when both planes are exactly engineW x engineH,
		// and shares them (no copy of the planes); otherwise the copy carries no luma (the fit then counts it as no luma).
		TEST_METHOD(TheCopyTakesTheLumaPairOnlyAtTheEngineSize)
		{
			Pair p(960, 540, 2.0);
			p.Uniform(3.0, -1.0);
			VpMotion::FlowView v = p.View(7);
			Assert::IsTrue(v.engineW > 0 && v.engineH > 0, L"premise: the view names its engine size");
			const size_t cells = static_cast<size_t>(v.engineW) * static_cast<size_t>(v.engineH);
			auto from = std::make_shared<const std::vector<uint8_t>>(cells, uint8_t(10));
			auto to = std::make_shared<const std::vector<uint8_t>>(cells, uint8_t(20));
			v.lumaFrom = from;
			v.lumaTo = to;
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(v, 7, 2.0f, a) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(a.lumaFrom == from && a.lumaTo == to, L"the exact-size pair is taken, shared");
			auto shortPlane = std::make_shared<const std::vector<uint8_t>>(cells - 1, uint8_t(20));
			v.lumaTo = shortPlane;
			CameraLink::AheadCopy b;
			Assert::IsTrue(CameraLink::CopyAhead(v, 7, 2.0f, b) == CameraLink::AheadRefusal::None, L"the vectors are still copied");
			Assert::IsTrue(b.lumaFrom == nullptr && b.lumaTo == nullptr, L"a plane of another size: no luma at all");
			v.lumaTo = to;
			v.lumaFrom = nullptr;
			CameraLink::AheadCopy c;
			Assert::IsTrue(CameraLink::CopyAhead(v, 7, 2.0f, c) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(c.lumaFrom == nullptr && c.lumaTo == nullptr, L"one plane missing: no luma");
		}

		TEST_METHOD(AHalfSizePairIsTheNativeCellGridAtFullSubPelDeterministically)
		{
			// 1080p: half-size 960 x 540 engine luma, 8-px cells: each 16-px block holds 2 x 2 cell centres.
			Pair p(960, 540, 2.0);
			p.Uniform(3.25, -0.5);
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(p.View(5), 5, 2.0f, a) == CameraLink::AheadRefusal::None);
			CameraLink::FieldCopy f1, f2;
			CameraLink::AheadConvertInfo info;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(a, 120, 68, f1, &info));
			Assert::IsTrue(CameraLink::AheadToSourceGrid(a, 120, 68, f2));
			Assert::IsTrue(f1.origin == CameraLink::FieldOrigin::Ahead);
			Assert::AreEqual(1, info.maxCellsPerBlock, L"native: one sample per cell, nothing pooled");
			Assert::AreEqual(8.0, f1.blockSize, L"the native cell: 4 engine px x 2 source px");
			Assert::IsTrue(f1.Valid() && f1.Blocks() == 240u * 135u, L"the native grid, not the 16-px grid");
			for (size_t i = 0; i < f1.Blocks(); ++i)
			{
				Assert::AreEqual(3.25f, f1.fwdX[i], 1e-6f);
				Assert::AreEqual(-0.5f, f1.fwdY[i], 1e-6f);
				Assert::AreEqual(1.0f, f1.fwdTrust[i], 1e-6f, L"a clean pan: fully trusted");
			}
			Assert::IsTrue(f1.fwdX == f2.fwdX && f1.fwdY == f2.fwdY && f1.fwdTrust == f2.fwdTrust, L"deterministic");
			// A grid the pair does not cover is refused (never stretched).
			Assert::IsFalse(CameraLink::AheadToSourceGrid(a, 240, 135, f1));
		}

		TEST_METHOD(AQuarterSizePairGivesOneCellPerSourceBlock)
		{
			// lowRes 4K: quarter-size 960 x 540 engine luma for a 3840 x 2160 source: 16-px cells, one per block.
			Pair p(960, 540, 4.0);
			for (int cy = 0; cy < p.gridH; ++cy)
				for (int cx = 0; cx < p.gridW; ++cx)
				{
					const size_t i = static_cast<size_t>(cy) * p.gridW + cx;
					p.fwd[i * 2] = static_cast<int16_t>(cx % 7);   // a distinct vector per cell (units of 1/32 engine px)
					p.bwd[i * 2] = static_cast<int16_t>(-(cx % 7));
				}
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(p.View(5), 5, 2.0f, a) == CameraLink::AheadRefusal::None);
			CameraLink::FieldCopy f;
			CameraLink::AheadConvertInfo info;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(a, 240, 135, f, &info));
			Assert::AreEqual(1, info.maxCellsPerBlock);
			Assert::AreEqual(16.0, f.blockSize);
			for (int tx = 0; tx < 240; ++tx)
				Assert::AreEqual(static_cast<float>((tx % 7) / 32.0 * 4.0), f.fwdX[static_cast<size_t>(tx)], 1e-6f, L"cell t, full sub-pel (1/32 engine px)");
		}

		// L-B6 (WAIVER-B6-CELLTRUST): the camera holds NO trust arithmetic. CopyAhead copies the engine memo's CellTrust (FlowView::CellTrust)
		// and the field's trust IS that copy, cell for cell; monotonic in inconsistency and in cost (the memo is the engine's definition).
		TEST_METHOD(TheTrustIsTheEngineMemoCopiedAndIsMonotonic)
		{
			Pair p(320, 180, 2.0);
			Randomise(p, 99u);
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(p.View(3), 3, 1.5f, a) == CameraLink::AheadRefusal::None);
			Assert::AreEqual(1.5f, a.trustToleranceEnginePx, 0.0f);
			Assert::AreEqual(a.Cells(), a.trust.size());
			const float* memo = p.View(3).CellTrust(1.5f);
			Assert::IsNotNull(memo);
			for (size_t i = 0; i < a.trust.size(); ++i)
				Assert::AreEqual(memo[i], a.trust[i], 0.0f, L"the copy is the memo, bit for bit");
			const std::vector<float> ref = Mv5Trust(a, 1.5f);
			Assert::AreEqual(ref.size(), a.trust.size());
			for (size_t i = 0; i < a.trust.size(); ++i)
				Assert::AreEqual(ref[i], a.trust[i], 0.0f, L"bit-equal to MV5's costWeight x fbError");
			// A view whose memo cannot form the trust (no memo, as a fake or an older engine): Incomplete, never a guessed trust.
			VpMotion::FlowView noMemo = p.View(3);
			noMemo.trustMemo = nullptr;
			CameraLink::AheadCopy none;
			Assert::IsTrue(CameraLink::CopyAhead(noMemo, 3, 1.5f, none) == CameraLink::AheadRefusal::Incomplete);
			// A copy without a trust is not converted (never guessed).
			CameraLink::AheadCopy blank = a;
			blank.trust.clear();
			CameraLink::FieldCopy fNone;
			Assert::IsFalse(CameraLink::AheadToSourceGrid(blank, 40, 23, fNone));
			// Monotonic. (a) Inconsistency: from a consistent pair, changing the backward vectors only raises the error.
			Pair clean(320, 180, 2.0);
			for (size_t i = 0; i < clean.cost.size(); ++i)
			{
				clean.fwd[i * 2] = 37;
				clean.fwd[i * 2 + 1] = -21;
				clean.bwd[i * 2] = -37;
				clean.bwd[i * 2 + 1] = 21;
			}
			Pair inconsistent = clean;
			inconsistent.memo.clear();
			for (size_t i = 0; i < inconsistent.bwd.size(); i += 5)
				inconsistent.bwd[i] = static_cast<int16_t>(inconsistent.bwd[i] + 200);
			CameraLink::AheadCopy c0, c1, c2;
			Assert::IsTrue(CameraLink::CopyAhead(clean.View(3), 3, 1.5f, c0) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(CameraLink::CopyAhead(inconsistent.View(3), 3, 1.5f, c1) == CameraLink::AheadRefusal::None);
			size_t lower = 0;
			for (size_t i = 0; i < c0.trust.size(); ++i)
			{
				Assert::IsTrue(c1.trust[i] <= c0.trust[i] + 1e-6f, L"a higher inconsistency never gives a higher trust");
				lower += c1.trust[i] < c0.trust[i] ? 1u : 0u;
			}
			Assert::IsTrue(lower > 0, L"the inconsistent cells are trusted less");
			// (b) Cost: one cell made far less sure: its own trust never rises.
			Pair costly = clean;
			costly.memo.clear();
			const size_t c = costly.cost.size() / 2;
			costly.cost[c] = 255;
			Assert::IsTrue(CameraLink::CopyAhead(costly.View(3), 3, 1.5f, c2) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(c2.trust[c] <= c0.trust[c] + 1e-6f, L"a higher cost never gives a higher trust");
			// Native: the field's trust IS the copied cell trust, cell for cell.
			CameraLink::FieldCopy f;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(a, 40, 23, f));
			Assert::IsTrue(f.fwdTrust == a.trust, L"one trust per native cell");
		}

		// W1-C3 (doc 93 D3/D5): the camera reads the producer's whole-frame vote instead of recomputing it; the vote equals the camera's
		// own FlowGlobal (general on) bit for bit. A vote made with other arithmetic (general_rate_fixes off) is not taken.
		TEST_METHOD(TheProducerVoteIsBitEqualAndOtherArithmeticIsNotTaken)
		{
			Pair p(320, 180, 2.0);
			Randomise(p, 777u);
			const MotionAhead::Flow f = FlowOfPair(p, true);
			CameraLink::AheadCopy withExtras, without;
			Assert::IsTrue(CameraLink::CopyAhead(ViewWithExtras(p, f, 3), 3, 1.5f, withExtras) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(CameraLink::CopyAhead(p.View(3), 3, 1.5f, without) == CameraLink::AheadRefusal::None);
			Assert::IsTrue(withExtras.haveProducerGlobal);
			Assert::IsFalse(without.haveProducerGlobal);
			Assert::IsTrue(withExtras.trust == without.trust, L"the producer's extras do not change the engine trust");
			const std::vector<float> ref = Mv5Trust(without, 1.5f);
			Assert::AreEqual(without.trust.size(), withExtras.trust.size());
			bool someBelowOne = false;
			for (size_t i = 0; i < without.trust.size(); ++i)
			{
				Assert::AreEqual(without.trust[i], withExtras.trust[i], 0.0f, L"the extras path is bit-equal to the recompute path");
				Assert::AreEqual(ref[i], withExtras.trust[i], 0.0f);
				someBelowOne = someBelowOne || withExtras.trust[i] < 1.0f;
			}
			Assert::IsTrue(someBelowOne, L"the inputs exercise the weighting");
			float g[4] = {}, second[4] = {};
			MotionAhead::FlowGlobal(without.forward, without.forwardCost, without.gridW, without.gridH, g, second);
			for (int k = 0; k < 4; ++k)
				Assert::AreEqual(g[k], withExtras.producerGlobal[k], 0.0f, L"the producer's whole-frame vote = the camera's");
			CameraLink::FieldCopy a1, a0;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(withExtras, 40, 23, a1));
			Assert::IsTrue(CameraLink::AheadToSourceGrid(without, 40, 23, a0));
			Assert::IsTrue(a1.fwdTrust == a0.fwdTrust && a1.fwdX == a0.fwdX && a1.fwdY == a0.fwdY);
			const MotionAhead::Flow off = FlowOfPair(p, false);
			CameraLink::AheadCopy offCopy;
			Assert::IsTrue(CameraLink::CopyAhead(ViewWithExtras(p, off, 3), 3, 1.5f, offCopy) == CameraLink::AheadRefusal::None);
			Assert::IsFalse(offCopy.haveProducerGlobal, L"a vote made with general off is not taken");
			// Restored (was: other arithmetic gives the same trust): extras of another trust block / cell size / unit, or one plane missing, change
			// nothing the camera reads; the trust is still the engine memo, equal to the plain view's.
			for (int c = 0; c < 4; ++c)
			{
				VpMotion::FlowView other = ViewWithExtras(p, f, 3);
				if (c == 0) other.extrasBlockPx = 16;
				if (c == 1) other.extrasCellPx = 8;
				if (c == 2) other.extrasUnitsPerEnginePx = 16.0;
				if (c == 3) other.fbError = nullptr;
				CameraLink::AheadCopy otherCopy;
				Assert::IsTrue(CameraLink::CopyAhead(other, 3, 1.5f, otherCopy) == CameraLink::AheadRefusal::None);
				Assert::IsTrue(otherCopy.trust == without.trust, L"other arithmetic in the extras: the trust is still the memo's");
			}
		}

		// F-29: Deterministic 1-pass parity & producer-vote reuse check stays in Cpu; 20-rep timing loop moves to Bench.
		TEST_METHOD(CameraCopyAndPriorBeforeAndAfterParity)
		{
			const int sizes[2][2] = { { 960, 540 }, { 1920, 1080 } };
			for (int s = 0; s < 2; ++s)
			{
				Pair p(sizes[s][0], sizes[s][1], 2.0);
				Randomise(p, 4242u + static_cast<uint32_t>(s));
				const MotionAhead::Flow f = FlowOfPair(p, true);
				const VpMotion::FlowView plainView = p.View(3), extrasView = ViewWithExtras(p, f, 3);
				CameraLink::AheadCopy aBefore, aAfter;
				Assert::IsTrue(CameraLink::CopyAhead(plainView, 3, 1.5f, aBefore) == CameraLink::AheadRefusal::None);
				Assert::IsTrue(CameraLink::CopyAhead(extrasView, 3, 1.5f, aAfter) == CameraLink::AheadRefusal::None);
				Assert::IsFalse(aBefore.trust.empty() || aAfter.trust.empty());
				Assert::IsFalse(aBefore.haveProducerGlobal, L"plain view has no producer vote (before)");
				Assert::IsTrue(aAfter.haveProducerGlobal, L"extras view carries producer vote (after)");
				float gBefore[4] = {}, second[4] = {};
				MotionAhead::FlowGlobal(aBefore.forward, aBefore.forwardCost, aBefore.gridW, aBefore.gridH, gBefore, second);
				for (int k = 0; k < 4; ++k)
					Assert::AreEqual(gBefore[k], aAfter.producerGlobal[k], 1e-6f, L"recomputed vote equals producer vote");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CostLineCameraCopyAndPriorBeforeAndAfter)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CostLineCameraCopyAndPriorBeforeAndAfter)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "CostLineCameraCopyAndPriorBeforeAndAfter",
				HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1 to run camera copy/prior timing benchmark"))
				return;
			const int sizes[2][2] = { { 960, 540 }, { 1920, 1080 } };
			for (int s = 0; s < 2; ++s)
			{
				Pair p(sizes[s][0], sizes[s][1], 2.0);
				Randomise(p, 4242u + static_cast<uint32_t>(s));
				const MotionAhead::Flow f = FlowOfPair(p, true);
				const VpMotion::FlowView plainView = p.View(3), extrasView = ViewWithExtras(p, f, 3);
				const int reps = 20;
				float g[4] = {}, second[4] = {}, gBefore[4] = {}, gAfter[4] = {};
				bool beforeHadGlobal = false, afterHadGlobal = true, trustPresent = true;
				bool taken = true;
				double sink = 0;
				const auto t0 = std::chrono::steady_clock::now();
				for (int r = 0; r < reps; ++r)
				{
					CameraLink::AheadCopy a;
					taken = taken && CameraLink::CopyAhead(plainView, 3, 1.5f, a) == CameraLink::AheadRefusal::None;
					trustPresent = trustPresent && !a.trust.empty();
					beforeHadGlobal = beforeHadGlobal || a.haveProducerGlobal;
					MotionAhead::FlowGlobal(a.forward, a.forwardCost, a.gridW, a.gridH, g, second);
					for (int k = 0; k < 4; ++k) gBefore[k] = g[k];
					sink += a.trust.empty() ? 0.0 : a.trust[0] + g[0];
				}
				const auto t1 = std::chrono::steady_clock::now();
				for (int r = 0; r < reps; ++r)
				{
					CameraLink::AheadCopy a;
					taken = taken && CameraLink::CopyAhead(extrasView, 3, 1.5f, a) == CameraLink::AheadRefusal::None;
					trustPresent = trustPresent && !a.trust.empty();
					afterHadGlobal = afterHadGlobal && a.haveProducerGlobal;
					for (int k = 0; k < 4; ++k) g[k] = a.producerGlobal[k];
					for (int k = 0; k < 4; ++k) gAfter[k] = g[k];
					sink += a.trust.empty() ? 0.0 : a.trust[0] + g[0];
				}
				const auto t2 = std::chrono::steady_clock::now();
				const double before = std::chrono::duration<double, std::milli>(t1 - t0).count() / reps;
				const double after = std::chrono::duration<double, std::milli>(t2 - t1).count() / reps;
				char line[256];
				std::snprintf(line, sizeof(line), "W1C3_COST camera grid=%dx%d copy+global before_ms=%.3f after_ms=%.3f (sink %.1f)",
					p.gridW, p.gridH, before, after, sink);
				Logger::WriteMessage(line);
				Assert::IsTrue(before > 0.0 && after > 0.0);
				Assert::IsTrue(taken, L"every CopyAhead of the cost line returned AheadRefusal::None");
				Assert::IsTrue(trustPresent, L"every copy carries the engine's cell trust");
				Assert::IsFalse(beforeHadGlobal, L"the plain view has no producer vote: the vote is recomputed (before)");
				Assert::IsTrue(afterHadGlobal, L"the extras view carries the producer vote (after)");
				for (int k = 0; k < 4; ++k)
					Assert::AreEqual(gBefore[k], gAfter[k], 1e-6f, L"the recomputed vote equals the producer's");
			}
		}

		TEST_METHOD(TheRecordOutputsAreReGriddedToTheConsumerGridAndTheParamsKept)
		{
			auto rec = std::make_shared<CameraModel::CameraMotion>();
			rec->params.h[2] = 3.0;   // a pure translation of (3, -1) source px
			rec->params.h[5] = -1.0;
			rec->picture.right = 1920;
			rec->picture.bottom = 1080;
			auto b = std::make_shared<CameraModel::BlockData>();
			b->gridW = 240;
			b->gridH = 135;
			b->blockSize = 8.0;
			b->absThresholdPx = 0.5f;
			const size_t n = 240u * 135u;
			b->label.assign(n, 0);
			b->resX.assign(n, 0.0f);
			b->resY.assign(n, 0.0f);
			b->modelX.assign(n, 3.0f);
			b->modelY.assign(n, -1.0f);
			b->excluded.assign(n, 0);
			for (int cy = 0; cy < 135; ++cy)
				for (int cx = 0; cx < 240; ++cx)
					b->label[static_cast<size_t>(cy) * 240 + cx] = static_cast<uint8_t>((cx + cy) % 3);
			rec->blocks = b;
			const auto out = CameraLink::RegridToConsumerGrid(rec, 120, 68, 16.0);
			Assert::IsTrue(out != rec && out->blocks->gridW == 120 && out->blocks->gridH == 68 && out->blocks->blockSize == 16.0);
			Assert::AreEqual(size_t(120u * 68u), out->blocks->label.size());
			// Block (tx, ty) centre (16 tx + 8, 16 ty + 8) lies in native cell (2 tx + 1, 2 ty + 1).
			for (int ty = 0; ty < 67; ++ty)
				for (int tx = 0; tx < 120; ++tx)
					Assert::AreEqual(int(((2 * tx + 1) + (2 * ty + 1)) % 3), int(out->blocks->label[static_cast<size_t>(ty) * 120 + tx]));
			Assert::AreEqual(3.0f, out->blocks->modelX[5], 1e-6f, L"the model at the block's own centre");
			Assert::AreEqual(0.5f, out->blocks->absThresholdPx);
			Assert::IsTrue(out->params.h[2] == 3.0 && out->params.h[5] == -1.0, L"the fit's params are untouched");
			Assert::IsTrue(CameraLink::RegridToConsumerGrid(out, 120, 68, 16.0) == out, L"already on the grid: as is");
		}

		// Audit F4: the ahead field's native 8-px cells would halve the Fitter's default precision (0.25 x blockSize / 16); the ahead field
		// keeps the 16-px path's 0.25 px explicitly, and the seed path keeps the default (precisionPx 0).
		TEST_METHOD(TheAheadFieldKeepsTheSixteenPixelPrecision)
		{
			Pair p(960, 540, 2.0);
			p.Uniform(2.0, 0.0);
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(p.View(5), 5, 2.0f, a) == CameraLink::AheadRefusal::None);
			CameraLink::FieldCopy f;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(a, 120, 68, f));
			CameraLink::PairFacts facts;
			facts.pairSeconds = 1.0 / 24;
			CameraModel::PairInput in;
			Assert::IsTrue(CameraLink::AssemblePair(f, facts, VpIndicator::Stamp(), in) == CameraLink::AssembleStatus::Ready);
			Assert::AreEqual(8.0, in.blockSize);
			Assert::AreEqual(0.25, in.precisionPx, L"the 16-px path's threshold, not 0.125");
			CameraLink::FieldCopy seed = f;
			seed.origin = CameraLink::FieldOrigin::Seed;
			CameraModel::PairInput sin;
			Assert::IsTrue(CameraLink::AssemblePair(seed, facts, VpIndicator::Stamp(), sin) == CameraLink::AssembleStatus::Ready);
			Assert::AreEqual(0.0, sin.precisionPx, L"the seed path unchanged (the default)");
		}

		// Owner (full resolution): the ahead fit's FINAL refine runs over every native inlier cell (far more than the ~1296 sampled), and
		// the seed path keeps its sampled final refine (finalRefineCells 0, the record unchanged).
		TEST_METHOD(TheFinalRefineSeesEveryNativeInlierCell)
		{
			Pair p(960, 540, 2.0);
			p.Uniform(3.0, -1.0);
			CameraLink::AheadCopy a;
			Assert::IsTrue(CameraLink::CopyAhead(p.View(5), 5, 2.0f, a) == CameraLink::AheadRefusal::None);
			CameraLink::FieldCopy f;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(a, 120, 68, f));
			CameraLink::PairFacts facts;
			facts.pairSeconds = 1.0 / 24;
			CameraModel::PairInput in;
			Assert::IsTrue(CameraLink::AssemblePair(f, facts, VpIndicator::Stamp(), in) == CameraLink::AssembleStatus::Ready);
			Assert::IsTrue(in.fullFinalRefine);
			CameraModel::Fitter fitter{ CameraModel::Config() };
			const CameraModel::CameraMotion rec = fitter.Fit(in);
			Assert::IsTrue(rec.valid);
			Assert::AreEqual(uint32_t(240u * 135u), rec.finalRefineCells, L"every cell of a clean pan is an inlier of the final refine");
			double dx = 0, dy = 0;
			CameraModel::Displacement(rec.params, 0.0, 0.0, &dx, &dy);
			Assert::AreEqual(3.0, dx, 1e-3);
			Assert::AreEqual(-1.0, dy, 1e-3);
			CameraLink::FieldCopy seed = f;
			seed.origin = CameraLink::FieldOrigin::Seed;
			CameraModel::PairInput sin;
			Assert::IsTrue(CameraLink::AssemblePair(seed, facts, VpIndicator::Stamp(), sin) == CameraLink::AssembleStatus::Ready);
			Assert::IsFalse(sin.fullFinalRefine);
			CameraModel::Fitter seedFitter{ CameraModel::Config() };
			Assert::AreEqual(uint32_t(0), seedFitter.Fit(sin).finalRefineCells, L"the seed path keeps its sampled final refine");
		}

		TEST_METHOD(AheadIsAcceptedTheGuidedFieldIsStillRefused)
		{
			CameraLinkTest::Rig rig;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			s.deterministic = true;   // no thread: the queue is inspected
			core.OnSettings(s);
			core.AttachGraph(rig.table.get(), rig.bytes.get(), rig.indicator.get());
			auto live = AheadField(3, 2.0);
			live->origin = CameraLink::FieldOrigin::Live;
			CameraLink::FramePhaseFacts f;
			Assert::IsFalse(core.SubmitField(live, f), L"the guided live field is never fitted");
			Assert::AreEqual(uint64_t(1), core.Counters().guidedRefused.load());
			Assert::IsFalse(core.SubmitAheadField(live), L"the ahead entry takes only an Ahead field");
			auto seed = AheadField(3, 2.0);
			seed->origin = CameraLink::FieldOrigin::Seed;
			Assert::IsFalse(core.SubmitAheadField(seed));
			Assert::IsTrue(core.SubmitField(seed, f), L"the seed path is unchanged");
			Assert::IsTrue(core.SubmitAheadField(AheadField(4, 2.0)), L"the ahead field is accepted");
			Assert::AreEqual(size_t(2), core.Worker()->Pending());
		}

		TEST_METHOD(AnAheadFitPublishesOnTimeWhenItsFrameIsNotSealedYet)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims()), onTime(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::FitCounters counters;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitEnv env = bridge.Env(&pool, &counters);
			env.slotBytes = nullptr;   // each lease writes its own table's bytes
			env.stampOf = nullptr;
			env.aheadMode = true;
			env.onTimeSource = SourceOf(onTime);
			std::vector<CameraLink::PublishOutcome> ends;
			env.onResult = [&ends](const CameraLink::CameraFitJob&, const CameraLink::CameraFitResult&, CameraLink::PublishOutcome o) { ends.push_back(o); };
			CameraLink::CameraFitWorker worker(producer, env);
			worker.Tick(1);   // frame 1 is rendering
			// Frame 2: the on-time target's inputs exist (fed after frame 1's render): published before frame 2's seal.
			onTime.PublishInputs(1);
			onTime.Retire(1);
			onTime.PublishInputs(2);
			CameraLink::CameraFitJob j = CameraLinkTest::PanJob(2, 4.0);
			j.ahead = true;
			Assert::IsTrue(worker.Submit(j));
			worker.ProcessQueued();
			Assert::AreEqual(size_t(1), ends.size());
			Assert::IsTrue(ends[0] == CameraLink::PublishOutcome::PublishedOnTime);
			Assert::AreEqual(uint64_t(1), counters.aheadOnTime.load());
			SealAt(onTime, 2);
			Assert::IsTrue(onTime.table->Find(VpSkeleton::kP7CameraFit)->StateOf(2) == VpSkeleton::SlotState::Sealed, L"sealed with its frame");
			Assert::IsTrue(bridge.table->Find(VpSkeleton::kP7CameraFit)->StateOf(2) == VpSkeleton::SlotState::Empty, L"the bridge is retired for it");
		}

		TEST_METHOD(AnAheadFitWaitsForTheTargetsInputsThenBridgesWhenItsFrameWasSealed)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims()), onTime(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::FitCounters counters;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitEnv env = bridge.Env(&pool, &counters);
			env.slotBytes = nullptr;
			env.stampOf = nullptr;
			env.aheadMode = true;
			env.onTimeSource = SourceOf(onTime);
			std::vector<CameraLink::PublishOutcome> ends;
			env.onResult = [&ends](const CameraLink::CameraFitJob&, const CameraLink::CameraFitResult&, CameraLink::PublishOutcome o) { ends.push_back(o); };
			CameraLink::CameraFitWorker worker(producer, env);
			worker.Tick(1);
			// Frames 2 and 3 fitted ahead; the target has no inputs for them yet: both parked (nothing lost, nothing late yet).
			for (uint64_t seq = 2; seq <= 3; ++seq)
			{
				CameraLink::CameraFitJob j = CameraLinkTest::PanJob(seq, 4.0);
				j.ahead = true;
				worker.Submit(j);
			}
			worker.ProcessQueued();
			Assert::AreEqual(size_t(0), ends.size());
			Assert::AreEqual(size_t(2), worker.Parked());
			// Frame 2's inputs arrive (after frame 1's render): frame 2 goes on time; frame 3 still waits.
			onTime.PublishInputs(1);
			onTime.Retire(1);
			onTime.PublishInputs(2);
			worker.Tick(1);
			worker.RetryParked();
			Assert::AreEqual(size_t(1), ends.size());
			Assert::IsTrue(ends[0] == CameraLink::PublishOutcome::PublishedOnTime);
			// Frame 3's seal ran before its inputs reached the target (the fit missed the lead): it is bridged, once the bridge has
			// frame 3's markers (frame 3 began).
			bridge.PublishInputs(1);
			bridge.Retire(1);
			bridge.PublishInputs(2);
			bridge.Retire(2);
			bridge.PublishInputs(3);
			worker.Tick(3);
			worker.RetryParked();
			Assert::AreEqual(size_t(2), ends.size());
			Assert::IsTrue(ends[1] == CameraLink::PublishOutcome::Published, L"bridged: published into the lag bridge");
			Assert::AreEqual(uint64_t(1), counters.aheadOnTime.load());
			Assert::AreEqual(uint64_t(1), counters.aheadBridged.load());
			Assert::AreEqual(size_t(0), worker.Parked());
			Assert::AreEqual(uint64_t(0), counters.late.load(), L"no on-time attempt counts as late");
		}

		TEST_METHOD(WithoutAnOnTimeTargetEveryAheadFitIsBridgedAtItsFrame)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::FitCounters counters;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitEnv env = bridge.Env(&pool, &counters);
			env.aheadMode = true;
			std::vector<CameraLink::PublishOutcome> ends;
			env.onResult = [&ends](const CameraLink::CameraFitJob&, const CameraLink::CameraFitResult&, CameraLink::PublishOutcome o) { ends.push_back(o); };
			CameraLink::CameraFitWorker worker(producer, env);
			worker.Tick(1);
			CameraLink::CameraFitJob j = CameraLinkTest::PanJob(2, 4.0);
			j.ahead = true;
			worker.Submit(j);
			worker.ProcessQueued();
			Assert::AreEqual(size_t(1), worker.Parked(), L"its markers do not exist before frame 2 begins");
			bridge.PublishInputs(1);
			bridge.Retire(1);
			bridge.PublishInputs(2);
			worker.Tick(2);
			worker.RetryParked();
			Assert::AreEqual(size_t(1), ends.size());
			Assert::IsTrue(ends[0] == CameraLink::PublishOutcome::Published);
			Assert::AreEqual(uint64_t(1), counters.aheadBridged.load());
		}

		// Audit F5: a Tick that arrives with a job (the loop takes the job and clears the tick) still reaches the parked results, also
		// when that job publishes at once.
		TEST_METHOD(AnImmediatePublishAlsoRetriesTheParkedResults)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::FitCounters counters;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitEnv env = bridge.Env(&pool, &counters);
			env.aheadMode = true;
			CameraLink::CameraFitWorker worker(producer, env);
			worker.Tick(1);
			CameraLink::CameraFitJob j2 = CameraLinkTest::PanJob(2, 4.0);
			j2.ahead = true;
			worker.Submit(j2);
			worker.ProcessQueued();
			Assert::AreEqual(size_t(1), worker.Parked(), L"frame 2 waits for its markers");
			bridge.PublishInputs(1);
			bridge.Retire(1);
			bridge.PublishInputs(2);
			bridge.PublishInputs(3);
			worker.Tick(3);   // no RetryParked here: the next job carries the tick
			CameraLink::CameraFitJob j3 = CameraLinkTest::PanJob(3, 4.0);
			j3.ahead = true;
			worker.Submit(j3);
			worker.ProcessQueued();
			Assert::AreEqual(size_t(0), worker.Parked(), L"frame 2 published with frame 3");
			Assert::AreEqual(uint64_t(2), counters.aheadBridged.load());
		}

		TEST_METHOD(SeedJobsPublishAsBeforeInAheadMode)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			CameraLink::FitCounters counters;
			CameraLink::CameraRecordPool pool(32);
			CameraLink::CameraFitProducer producer(CameraModel::Config(), &counters);
			CameraLink::CameraFitEnv env = bridge.Env(&pool, &counters);
			env.aheadMode = true;
			CameraLink::CameraFitWorker worker(producer, env);
			bridge.PublishInputs(1);
			worker.Submit(CameraLinkTest::PanJob(1, 4.0));   // not ahead: the bridge path, at once
			worker.ProcessQueued();
			Assert::AreEqual(uint64_t(1), counters.published.load());
			Assert::AreEqual(size_t(0), worker.Parked());
			Assert::AreEqual(uint64_t(0), counters.aheadBridged.load() + counters.aheadOnTime.load());
		}

		TEST_METHOD(TheOnTimeSealAcceptsRetiresTheBridgeAndAResyncIsRejectedAtTheSealAndAtUse)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims()), onTime(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			FrameAnalysis::Store store;
			for (uint64_t seq = 1; seq <= 3; ++seq)
			{
				FrameAnalysis::Identity id;
				id.seq = seq;
				id.width = 64;
				id.height = 36;
				store.Begin(id, FrameAnalysis::kCamera);   // the frames the seal hands to the frame-analysis store
			}
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; }, CameraLink::PairFactsProvider());
			core.AttachOnTime(SourceOf(onTime), "test lane");
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			Assert::IsTrue(core.AheadActive() && core.HasThread());
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 1;
			core.OnFrameStart(f);   // frame 1 renders
			onTime.PublishInputs(1);
			onTime.Retire(1);
			onTime.PublishInputs(2);
			// Frame 2: fitted ahead, published on time, sealed at 2.
			Assert::IsTrue(core.SubmitAheadField(AheadField(2, 4.0)));
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(1), core.Counters().aheadOnTime.load());
			SealAt(onTime, 2);
			f.seq = f.renderSeq = 2;
			core.OnFrameStart(f);
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(1), core.Counters().onTimeSealed.load());
			Assert::IsTrue(core.SealedRecord(2) != nullptr, L"served from its own frame on");
			// Frame 3: published on time, then a resync reaches frame 3 before its seal: the seal rejects it, nothing is served.
			onTime.PublishInputs(3);
			Assert::IsTrue(core.SubmitAheadField(AheadField(3, 4.0)));
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(2), core.Counters().aheadOnTime.load());
			onTime.indicator->Advance(VpIndicator::kContinuity, VpResync::Cause::MissedFrames, 3);
			SealAt(onTime, 3);
			Assert::IsFalse(onTime.table->Find(VpSkeleton::kP7CameraFit)->StateOf(3) == VpSkeleton::SlotState::Sealed);
			CameraLink::FramePhaseFacts f3;
			f3.seq = f3.renderSeq = 3;
			core.OnFrameStart(f3);
			Assert::AreEqual(uint64_t(1), core.Counters().onTimeRejected.load());
			Assert::IsTrue(core.SealedRecord(3) == nullptr && core.CausalRecord(3) == nullptr, L"a rejected record is never served");
			// The lag bridge later seals frames 2 and 3 without a P7 of its own: not a second verdict, not late.
			const uint64_t lateBefore = core.Counters().sealedLate.load();
			for (uint64_t seq = 2; seq <= 3; ++seq)
			{
				CameraLink::FramePhaseFacts lag;
				lag.seq = seq;
				lag.renderSeq = seq + 6;
				lag.p7SealedPublished = false;
				core.OnFrameStart(lag);
			}
			Assert::AreEqual(lateBefore, core.Counters().sealedLate.load(), L"the bridge is retired for the frames the on-time seal decided");
			Assert::IsTrue(core.SealedRecord(2) != nullptr, L"still served");
			// At use: an event that reaches frame 2 after its seal (in the on-time lane's Indicator) refuses the record.
			onTime.indicator->Advance(VpIndicator::kContinuity, VpResync::Cause::MissedFrames, 2);
			Assert::IsTrue(core.SealedRecord(2) == nullptr, L"re-checked at consumption");
			Assert::AreEqual(uint64_t(1), core.Counters().staleAtUse.load());
			// G-A2: with a usable target, a late frame is informational (a line), never an engaged entry.
			Assert::IsTrue(core.OnTimeUsable());
			for (const FallbackCatalog::Decision& d : core.CollectDecisions())
				Assert::IsFalse(d.id == CameraLink::kIdAheadNoTarget && d.engaged, L"no defect while the target exists");
			std::vector<std::string> lines;
			core.CollectStatus(lines);
			Assert::IsTrue(Has(lines, "frames late (bridged)"), L"the informational late line");
			Assert::IsTrue(Has(lines, "on-time target: test lane"));
		}

		// G-A3: P7's P2 provenance is the FlowOf pair + the vectors-valid epoch it was served under; another epoch at the claim, at the
		// on-time seal or at a consumer read refuses the record, counted and shown. P3 / P2 are no lane ancestors of P7.
		TEST_METHOD(TheP2ProvenanceIsCheckedAtClaimSealAndUse)
		{
			const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts();
			const VpSkeleton::ProductDecl& p7 = reg.Get(VpSkeleton::kP7CameraFit);
			Assert::AreEqual(1, int(p7.inputCount), L"P4 only");
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims()), onTime(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			FrameAnalysis::Store store;
			for (uint64_t seq = 1; seq <= 4; ++seq)
			{
				FrameAnalysis::Identity id;
				id.seq = seq;
				id.width = 64;
				id.height = 36;
				store.Begin(id, FrameAnalysis::kCamera);
			}
			std::atomic<uint64_t> epoch{ 5 };
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; }, CameraLink::PairFactsProvider());
			core.SetP2EpochSource([&epoch]() { return epoch.load(); });
			core.AttachOnTime(SourceOf(onTime), "test lane");
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			struct CoreDetachGuard { CameraLink::CameraLinkCore& c; ~CoreDetachGuard() { c.DetachGraph(); } } detachCore{ core };
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 1;
			core.OnFrameStart(f);
			onTime.PublishInputs(1);
			onTime.Retire(1);
			onTime.PublishInputs(2);
			onTime.PublishInputs(3);
			auto field = [](uint64_t seq, uint64_t ep) {
				auto c = AheadField(seq, 4.0);
				c->haveP2 = true;
				c->p2Epoch = ep;
				return c;
			};
			// At the claim: served under epoch 4, the engine is at 5: refused, never published anywhere.
			Assert::IsTrue(core.SubmitAheadField(field(2, 4)));
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(1), core.Counters().p2RefusedClaim.load());
			Assert::AreEqual(uint64_t(0), core.Counters().aheadOnTime.load());
			// Frame 3 under the current epoch: on time; then the epoch moves before its seal: rejected at the seal.
			Assert::IsTrue(core.SubmitAheadField(field(3, 5)));
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(1), core.Counters().aheadOnTime.load());
			SealAt(onTime, 2);
			SealAt(onTime, 3);
			epoch.store(6);
			f.seq = f.renderSeq = 3;
			core.OnFrameStart(f);
			Assert::AreEqual(uint64_t(1), core.Counters().p2RefusedSeal.load());
			Assert::IsTrue(core.SealedRecord(3) == nullptr);
			std::vector<std::string> lines;
			core.CollectStatus(lines);
			Assert::IsTrue(Has(lines, "P2 provenance refused at copy / claim / seal / use 0 / 1 / 1 / 0"), L"shown");
		}

		// Audit F1: a source that saw the epoch move around FlowOf refuses the pair (EpochMoved), counted once per frame, never submitted.
		TEST_METHOD(AnEpochThatMovesAroundFlowOfRefusesThePair)
		{
			CameraLinkTest::Rig bridge;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::EpochMoved; }, CameraLink::PairFactsProvider());
			core.SetAheadGrid(120, 68);
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 9;
			core.OnFrameStart(f);
			core.OnPostSubmitGap();
			Assert::AreEqual(uint64_t(1), core.Counters().aheadEpochRace.load(), L"counted once for the frame");
			Assert::AreEqual(uint64_t(0), core.Counters().aheadSubmitted.load());
		}

		TEST_METHOD(TheP2ProvenanceIsCheckedAtAConsumerRead)
		{
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims()), onTime(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			FrameAnalysis::Store store;
			for (uint64_t seq = 1; seq <= 3; ++seq)
			{
				FrameAnalysis::Identity id;
				id.seq = seq;
				id.width = 64;
				id.height = 36;
				store.Begin(id, FrameAnalysis::kCamera);
			}
			std::atomic<uint64_t> epoch{ 5 };
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; }, CameraLink::PairFactsProvider());
			core.SetP2EpochSource([&epoch]() { return epoch.load(); });
			core.AttachOnTime(SourceOf(onTime), "test lane");
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			struct CoreDetachGuard { CameraLink::CameraLinkCore& c; ~CoreDetachGuard() { c.DetachGraph(); } } detachCore{ core };
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 1;
			core.OnFrameStart(f);
			onTime.PublishInputs(1);
			onTime.Retire(1);
			onTime.PublishInputs(2);
			auto c = AheadField(2, 4.0);
			c->haveP2 = true;
			c->p2Epoch = 5;
			Assert::IsTrue(core.SubmitAheadField(c));
			core.Worker()->WaitIdle();
			SealAt(onTime, 2);
			f.seq = f.renderSeq = 2;
			core.OnFrameStart(f);
			Assert::IsTrue(core.SealedRecord(2) != nullptr, L"sealed on time under the current epoch");
			epoch.store(6);
			Assert::IsTrue(core.SealedRecord(2) == nullptr, L"refused at use once the epoch moved");
			Assert::AreEqual(uint64_t(1), core.Counters().p2RefusedUse.load());
		}

		TEST_METHOD(TheAheadPollTakesPairsInOrderAndStopsAtTheFirstMissing)
		{
			CameraLinkTest::Rig bridge;
			FrameAnalysis::Store store;
			Pair p(960, 540, 2.0);
			p.Uniform(2.0, 0.0);
			std::vector<uint64_t> asked;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([&p, &asked](uint64_t seq, float tol, CameraLink::AheadCopy& out) {
				asked.push_back(seq);
				return seq <= 12 ? CameraLink::CopyAhead(p.View(seq), seq, tol, out) : CameraLink::AheadRefusal::NoPair;
			}, CameraLink::PairFactsProvider());
			core.SetAheadGrid(120, 68);
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			struct CoreDetachGuard { CameraLink::CameraLinkCore& c; ~CoreDetachGuard() { c.DetachGraph(); } } detachCore{ core };
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 9;
			core.OnFrameStart(f);
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(3), core.Counters().aheadSubmitted.load(), L"10, 11, 12: computed ahead");
			Assert::AreEqual(uint64_t(13), core.AheadNext());
			Assert::AreEqual(uint64_t(10), asked.front());
			Assert::AreEqual(uint64_t(13), asked.back(), L"stops at the first frame without a pair");
			std::vector<std::string> lines;
			core.CollectStatus(lines);
			Assert::IsTrue(Has(lines, "camera ahead fit:"), L"the counters are shown");
			Assert::IsTrue(Has(lines, "on-time target: none"), L"no on-time target is said so");
			bool engaged = false;
			for (const FallbackCatalog::Decision& d : core.CollectDecisions())
				engaged = engaged || (d.id == CameraLink::kIdAheadNoTarget && d.engaged);
			Assert::IsTrue(engaged, L"bridging is a visible fallback");
		}

		TEST_METHOD(DeterministicModeTakesTheBridgePathOnly)
		{
			CameraLinkTest::Rig bridge;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			s.deterministic = true;
			core.OnSettings(s);
			int calls = 0;
			core.SetAheadSource([&calls](uint64_t, float, CameraLink::AheadCopy&) { ++calls; return CameraLink::AheadRefusal::NoPair; },
				CameraLink::PairFactsProvider());
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			Assert::IsFalse(core.AheadActive());
			Assert::IsFalse(core.HasThread());
			CameraLink::FramePhaseFacts f;
			for (uint64_t seq = 1; seq <= 5; ++seq)
			{
				f.seq = f.renderSeq = seq;
				core.OnFrameStart(f);
				core.OnPostSubmitGap();
			}
			Assert::AreEqual(0, calls, L"the ahead pair is never asked for");
			std::vector<std::string> lines;
			core.CollectStatus(lines);
			Assert::IsTrue(Has(lines, CameraLink::kAheadDeterministicText));
			for (const FallbackCatalog::Decision& d : core.CollectDecisions())
				Assert::IsFalse(d.id == CameraLink::kIdAheadNoTarget);
		}

		TEST_METHOD(OffIsInert)
		{
			CameraLinkTest::Rig bridge;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;   // camera on, ahead fit off
			core.OnSettings(s);
			int calls = 0;
			core.SetAheadSource([&calls](uint64_t, float, CameraLink::AheadCopy&) { ++calls; return CameraLink::AheadRefusal::NoPair; },
				CameraLink::PairFactsProvider());
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			Assert::IsFalse(core.AheadActive());
			CameraLink::FramePhaseFacts f;
			for (uint64_t seq = 1; seq <= 5; ++seq)
			{
				f.seq = seq;
				core.OnFrameStart(f);
				core.OnPostSubmitGap();
			}
			Assert::AreEqual(0, calls);
			// The camera's seven plus the three R3/R-M1 photometric decisions (camera.photometric.not_running / .gpu_failed / .gpu_late),
			// all released here: nothing was fitted, so nothing was skipped, failed, or late.
			const std::vector<FallbackCatalog::Decision> decisions = core.CollectDecisions();
			Assert::AreEqual(size_t(10), decisions.size(), L"the decisions are exactly the camera's seven and the three photometric ones");
			int photometric = 0;
			for (const FallbackCatalog::Decision& d : decisions)
				if (d.id == CameraLink::kIdPhotometricNotRunning || d.id == CameraLink::kIdPhotometricGpuFailed ||
					d.id == CameraLink::kIdPhotometricGpuLate)
				{
					++photometric;
					Assert::IsFalse(d.engaged, L"a photometric decision is released while nothing ran");
				}
			Assert::AreEqual(3, photometric, L"all three photometric decisions are collected");
			std::vector<std::string> lines;
			core.CollectStatus(lines);
			// Match the exact ahead-fit status markers pinned by TheAheadPollTakesPairsInOrderAndStopsAtTheFirstMissing
			// and DeterministicModeTakesTheBridgePathOnly (avoiding bare "ahead" collision with GEM-127's epoch-reset
			// wording "ahead marks and render position reset" in CameraFitStatus.h:245).
			Assert::IsFalse(Has(lines, "camera ahead fit:"), L"no ahead-fit counter line while ahead fit is off");
			Assert::IsFalse(Has(lines, "on-time target:"), L"no ahead-fit on-time target line while ahead fit is off");
			Assert::IsFalse(Has(lines, "frames late (bridged)"), L"no ahead-fit late-bridge line while ahead fit is off");
			Assert::IsFalse(Has(lines, CameraLink::kAheadDeterministicText), L"no ahead-fit deterministic notice while ahead fit is off");
			Assert::IsTrue(core.Pool()->Ring() < 32, L"the pool is not enlarged (only the ahead fit needs the longer record life)");
		}

		// MUST 1 (audit): the d = 0 rule on the REAL CameraLinkCore::OnTimeRecord / OnTimeSealVerdict. Cause a (never asked), the record
		// before its seal, cause d (a resync after the publish: Full refuses, PublishOnly still returns it; after the rejecting seal the
		// verdict is Rejected = R), and the accepted verdict.
		TEST_METHOD(OnTheRealCoreTheOnTimeRecordIsNOnlyBeforeItsSealAndTheSealVerdictIsRead)
		{
			using CameraLink::OnTimeCheck;
			using CameraLink::OnTimeMiss;
			using CameraLink::SealVerdict;
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims()), onTime(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			FrameAnalysis::Store store;
			for (uint64_t seq = 1; seq <= 3; ++seq)
			{
				FrameAnalysis::Identity id;
				id.seq = seq;
				id.width = 64;
				id.height = 36;
				store.Begin(id, FrameAnalysis::kCamera);
			}
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; }, CameraLink::PairFactsProvider());
			core.AttachOnTime(SourceOf(onTime), "test lane");
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 1;
			core.OnFrameStart(f);
			OnTimeMiss why = OnTimeMiss::None;
			Assert::IsTrue(core.OnTimeRecord(2, OnTimeCheck::Full, why) == nullptr && why == OnTimeMiss::NoAheadPair, L"a: never asked");
			onTime.PublishInputs(1);
			onTime.Retire(1);
			onTime.PublishInputs(2);
			Assert::IsTrue(core.SubmitAheadField(AheadField(2, 4.0)));
			core.Worker()->WaitIdle();
			Assert::IsTrue(core.OnTimeRecord(2, OnTimeCheck::Full, why) != nullptr && why == OnTimeMiss::None, L"camera(2) on time, before its seal");
			Assert::IsTrue(core.OnTimeSealVerdict(2) == SealVerdict::Pending);
			SealAt(onTime, 2);
			f.seq = f.renderSeq = 2;
			core.OnFrameStart(f);
			core.Worker()->WaitIdle();
			Assert::IsTrue(core.OnTimeSealVerdict(2) == SealVerdict::Accepted);
			// Frame 3: on time, then a resync reaches it before its seal.
			onTime.PublishInputs(3);
			Assert::IsTrue(core.SubmitAheadField(AheadField(3, 4.0)));
			core.Worker()->WaitIdle();
			Assert::IsTrue(core.OnTimeRecord(3, OnTimeCheck::Full, why) != nullptr);
			onTime.indicator->Advance(VpIndicator::kContinuity, VpResync::Cause::MissedFrames, 3);
			Assert::IsTrue(core.OnTimeRecord(3, OnTimeCheck::Full, why) == nullptr && why == OnTimeMiss::Stale, L"d: the stamp moved after the publish");
			Assert::IsTrue(core.OnTimeRecord(3, OnTimeCheck::PublishOnly, why) != nullptr, L"the lane's publish-only read keeps it");
			SealAt(onTime, 3);
			CameraLink::FramePhaseFacts f3;
			f3.seq = f3.renderSeq = 3;
			core.OnFrameStart(f3);
			Assert::IsTrue(core.OnTimeSealVerdict(3) == SealVerdict::Rejected, L"R: a guide that used camera(3) is counted");
			Assert::IsTrue(core.OnTimeRecord(3, OnTimeCheck::Full, why) == nullptr && why == OnTimeMiss::Stale, L"d: erased by the rejecting seal");
			Assert::IsTrue(core.OnTimeSealVerdict(4) == SealVerdict::Pending, L"another frame's verdict is not read");
		}

		// MUST 1: cause b on the real core - the ahead copy of N was asked for (the poll submitted it) but nothing was published on time
		// (the target has no inputs for it yet: parked); the first frame the source has no pair for is cause a.
		TEST_METHOD(OnTheRealCoreAnAskedButUnpublishedPairIsNotPublishedAndAnUnaskedOneIsNoAheadPair)
		{
			using CameraLink::OnTimeCheck;
			using CameraLink::OnTimeMiss;
			CameraLinkTest::Rig bridge, onTime;
			FrameAnalysis::Store store;
			Pair p(960, 540, 2.0);
			p.Uniform(2.0, 0.0);
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([&p](uint64_t seq, float tol, CameraLink::AheadCopy& out) {
				return seq <= 10 ? CameraLink::CopyAhead(p.View(seq), seq, tol, out) : CameraLink::AheadRefusal::NoPair;
			}, CameraLink::PairFactsProvider());
			core.SetAheadGrid(120, 68);
			core.AttachOnTime(SourceOf(onTime), "test lane");
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			struct CoreDetachGuard { CameraLink::CameraLinkCore& c; ~CoreDetachGuard() { c.DetachGraph(); } } detachCore{ core };
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 9;
			core.OnFrameStart(f);
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(1), core.Counters().aheadSubmitted.load(), L"10 asked and submitted");
			OnTimeMiss why = OnTimeMiss::None;
			Assert::IsTrue(core.OnTimeRecord(10, OnTimeCheck::Full, why) == nullptr && why == OnTimeMiss::NotPublished,
				L"b: asked, not published on time");
			Assert::IsTrue(core.OnTimeRecord(11, OnTimeCheck::Full, why) == nullptr && why == OnTimeMiss::NoAheadPair, L"a: no ahead pair");
		}

		// MUST 1: cause c on the real core - without an on-time target the ahead fit goes through the lag bridge: committed, not on time.
		TEST_METHOD(OnTheRealCoreABridgedAheadFitIsBridged)
		{
			using CameraLink::OnTimeCheck;
			using CameraLink::OnTimeMiss;
			CameraLinkTest::Rig bridge(2, CameraLinkTest::SynthDims());   // Addendum 2: sized for the Grid4K fit's blocks in P7
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core(store);
			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.aheadFit = true;
			core.OnSettings(s);
			core.SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; }, CameraLink::PairFactsProvider());
			core.AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			CameraLink::FramePhaseFacts f;
			f.seq = f.renderSeq = 1;
			core.OnFrameStart(f);
			Assert::IsTrue(core.SubmitAheadField(AheadField(2, 4.0)));
			core.Worker()->WaitIdle();
			bridge.PublishInputs(1);
			bridge.Retire(1);
			bridge.PublishInputs(2);
			f.seq = f.renderSeq = 2;
			core.OnFrameStart(f);
			core.Worker()->WaitIdle();
			Assert::AreEqual(uint64_t(1), core.Counters().aheadBridged.load(), L"published through the bridge");
			OnTimeMiss why = OnTimeMiss::None;
			Assert::IsTrue(core.OnTimeRecord(2, OnTimeCheck::Full, why) == nullptr && why == OnTimeMiss::Bridged, L"c: bridged");
		}

		TEST_METHOD(TheAheadKeyNeedsTheModelAndTheOriginalPathwayForcesItOff)
		{
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string path = std::string(dir) + "vp-camera-ahead-" + std::to_string(GetCurrentProcessId()) + ".cfg";
			{
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				out << "[vpv.camera]\ncamera_ahead_fit: on\n";
			}
			Vpv::Camera::CameraSettings c = Vpv::Camera::Load([path](ConfigFile& f) { return f.Load(path, ConfigFile::ReadPolicy::Fresh); });
			std::remove(path.c_str());
			Assert::IsTrue(c.aheadFit && c.problems.empty() && c.unknownKeys.empty());
			Assert::IsFalse(c.AheadFit(), L"inert while camera_model is off");
			Assert::IsTrue(c.AnySet() && c.Wanted(), L"shown as set");
			c.model = true;
			Assert::IsTrue(c.ModelWanted() && c.aheadFit, L"raw aheadFit preserved while camera_model is on");
			Assert::IsFalse(c.AheadFit(), L"Entry #40 Must-Fix 1: retired camera_ahead_fit always reads OFF at runtime");
			c.originalPathway = true;
			Assert::IsFalse(c.Effective().AheadFit() || c.Effective().aheadFit);
			Assert::IsTrue(Vpv::Camera::Validate("camera_ahead_fit", "maybe") == Vpv::Camera::Verdict::Invalid);
			Assert::IsTrue(Vpv::Camera::Validate("camera_ahead_fit", "off") == Vpv::Camera::Verdict::Valid);
			Vpv::Camera::CameraSettings d;
			Assert::IsFalse(d.aheadFit, L"default off");
			Assert::IsFalse(c == d);
		}

		// GAP-13 (Batch 3): AheadToFieldCopy scales Y vectors and cell geometry by enginePxToSourceY (distinct from
		// horizontal enginePxToSource), and RegridToConsumerGrid scales objectLayer.blocks & objects[i].blocks by areaDiv.
		BEGIN_TEST_METHOD_ATTRIBUTE(AheadToFieldCopyAnisotropicYScaleAndRegridAreaDivObjectBlocks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AheadToFieldCopyAnisotropicYScaleAndRegridAreaDivObjectBlocks)
		{
			// Part A: Anisotropic X/Y scale (enginePxToSource = 2.0, enginePxToSourceY = 3.0) with diagonal engine flow (4, 4).
			Pair p(480, 200, 2.0);
			p.Uniform(8.0, 8.0);   // engine vector = (4.0, 4.0) engine px
			VpMotion::FlowView v = p.View(5);
			v.enginePxToSource = 2.0;
			v.enginePxToSourceY = 3.0;
			v.blockSize = 8.0;
			v.blockSizeY = 12.0;

			CameraLink::AheadCopy copy;
			Assert::IsTrue(CameraLink::CopyAhead(v, 5, 1.5f, copy) == CameraLink::AheadRefusal::None, L"CopyAhead succeeds");
			Assert::AreEqual(2.0, copy.enginePxToSource, 1e-9);
			Assert::AreEqual(3.0, copy.enginePxToSourceY, 1e-9);
			Assert::AreEqual(8.0, copy.CellSourcePx(), 1e-9);
			Assert::AreEqual(12.0, copy.CellSourcePxY(), 1e-9);

			CameraLink::FieldCopy fc;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(copy, 60, 38, fc), L"AheadToSourceGrid succeeds with anisotropic Y");
			Assert::AreEqual(8.0f, fc.fwdX[0], 1e-4f, L"fwdX = 4.0 * 2.0 = 8.0 source px");
			Assert::AreEqual(12.0f, fc.fwdY[0], 1e-4f, L"fwdY = 4.0 * 3.0 = 12.0 source px (anisotropic Y)");
			Assert::AreEqual(-8.0f, fc.bwdX[0], 1e-4f);
			Assert::AreEqual(-12.0f, fc.bwdY[0], 1e-4f);

			// Same-input negative control: enginePxToSourceY = 0 falls back to isotropic enginePxToSource (2.0) -> vy = 8.0.
			CameraLink::AheadCopy copyIso = copy;
			copyIso.enginePxToSourceY = 0.0;
			CameraLink::FieldCopy fcIso;
			Assert::IsTrue(CameraLink::AheadToSourceGrid(copyIso, 60, 25, fcIso));
			Assert::AreEqual(8.0f, fcIso.fwdY[0], 1e-4f, L"negative control: isotropic fallback yields 8.0 instead of 12.0");

			// Part B: RegridToConsumerGrid scales objectLayer.blocks and objects[i].blocks by areaDiv = 4 (240x136 -> 120x68).
			auto rec = std::make_shared<CameraModel::CameraMotion>();
			rec->valid = true;
			rec->reason = CameraModel::Reason::Ok;
			rec->picture = { 0, 0, 1920, 1088 };
			rec->blockGridW = 240;
			rec->blockGridH = 136;
			rec->haveObjectLayer = true;
			rec->objectLayer.id = 1;
			rec->objectLayer.blocks = 64;
			CameraModel::ObjectModel o0, o1;
			o0.id = 1; o0.blocks = 32;
			o1.id = 2; o1.blocks = 12;
			rec->objects.push_back(o0);
			rec->objects.push_back(o1);
			auto bd = std::make_shared<CameraModel::BlockData>();
			bd->gridW = 240; bd->gridH = 136; bd->blockSize = 8.0;
			const size_t n8 = static_cast<size_t>(240) * 136;
			bd->label.assign(n8, static_cast<uint8_t>(CameraModel::Label::Camera));
			bd->excluded.assign(n8, 0);
			bd->modelX.assign(n8, 4.0f);
			bd->modelY.assign(n8, -2.0f);
			bd->resX.assign(n8, 0.0f);
			bd->resY.assign(n8, 0.0f);
			bd->objectId.assign(n8, 0);
			bd->tinyMover.assign(n8, 0);
			rec->blocks = bd;

			const auto regridded = CameraLink::RegridToConsumerGrid(rec, 120, 68, 16.0);
			Assert::IsTrue(regridded != nullptr && regridded->blocks != nullptr);
			Assert::AreEqual(120, regridded->blocks->gridW);
			Assert::AreEqual(68, regridded->blocks->gridH);
			Assert::AreEqual<uint32_t>(16u, regridded->objectLayer.blocks, L"objectLayer.blocks scaled by areaDiv=4 (64 -> 16)");
			Assert::AreEqual<size_t>(2u, regridded->objects.size());
			Assert::AreEqual<uint32_t>(8u, regridded->objects[0].blocks, L"objects[0].blocks scaled by areaDiv=4 (32 -> 8)");
			Assert::AreEqual<uint32_t>(3u, regridded->objects[1].blocks, L"objects[1].blocks scaled by areaDiv=4 (12 -> 3)");
		}
	};
}
