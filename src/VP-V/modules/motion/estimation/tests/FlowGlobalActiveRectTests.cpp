// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <CppUnitTest.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>

#include <cmath>
#include <cstdint>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FlowGlobalActiveRectTestsNs
{
	void FillPillarLetterboxField(
		int gridW,
		int gridH,
		const int activeRect[4],
		int16_t activeVxRaw,
		int16_t activeVyRaw,
		std::vector<int16_t>& vectors,
		std::vector<uint8_t>& costs)
	{
		const size_t cells = static_cast<size_t>(gridW) * static_cast<size_t>(gridH);
		vectors.assign(cells * 2, 0);
		costs.assign(cells, 200);
		for (int y = 0; y < gridH; ++y)
		{
			for (int x = 0; x < gridW; ++x)
			{
				const size_t i = static_cast<size_t>(y) * static_cast<size_t>(gridW) + static_cast<size_t>(x);
				const bool inActive = x >= activeRect[0] && x < activeRect[2] && y >= activeRect[1] && y < activeRect[3];
				if (!inActive)
				{
					// Static pillarbox + letterbox black bars: 304 zero-motion cells with low cost.
					vectors[i * 2] = 0;
					vectors[i * 2 + 1] = 0;
					costs[i] = 1;
				}
				else
				{
					// Active picture cells (96 cells in 2D strided sub-rect [4, 6, 16, 14)): uniform pan.
					vectors[i * 2] = activeVxRaw;
					vectors[i * 2 + 1] = activeVyRaw;
					costs[i] = 10;
				}
			}
		}
	}

	void AssertFinite4(const float v[4], const wchar_t* msg)
	{
		for (int i = 0; i < 4; ++i)
			Assert::IsTrue(std::isfinite(v[i]), msg);
	}

	TEST_CLASS(FlowGlobalActiveRectTests)
	{
	public:
		TEST_METHOD(SkipsStaticBlackBarCellsWhenActiveRectProvided)
		{
			const int gridW = 20;
			const int gridH = 20;
			// 4-sided pillarbox + letterbox active rect so 2D row-stride indexing is exercised.
			const int activeRect[4] = { 4, 6, 16, 14 };
			std::vector<int16_t> vectors;
			std::vector<uint8_t> costs;
			// +4.0 texels X (512 raw S10.5 units / 32 / 4 = 4.0), 0.0 texels Y.
			FillPillarLetterboxField(gridW, gridH, activeRect, 512, 0, vectors, costs);

			// Negative control (unprotected baseline without activeRect): static bars dominate the vote.
			float naiveGlobal[4] = {}, naiveSecond[4] = {};
			MotionAhead::FlowGlobal(vectors, costs, gridW, gridH, naiveGlobal, naiveSecond, true, nullptr);
			Assert::IsTrue(std::fabs(naiveGlobal[0]) < 0.5f,
				L"Negative control: naive vote without activeRect should be captured by static bars.");

			// Protected call with 4-sided activeRect excluding pillarbox+letterbox bars [4, 6, 16, 14).
			float maskedGlobal[4] = {}, maskedSecond[4] = {};
			MotionAhead::FlowGlobal(vectors, costs, gridW, gridH, maskedGlobal, maskedSecond, true, activeRect);
			Assert::AreEqual(4.0f, maskedGlobal[0], 1e-6f,
				L"Protected vote + peak refinement must recover exact +4.0f active-picture X pan.");
			Assert::AreEqual(0.0f, maskedGlobal[1], 1e-6f,
				L"Protected vote + peak refinement must recover exact 0.0f active-picture Y pan.");
			Assert::IsTrue(maskedGlobal[2] < 0.25f,
				L"Peak refinement share over 4-sided activeRect must yield low ambiguity (< 0.25).");

			// Degenerate (zero-width) and out-of-bounds activeRect must safely fall back to full grid without crash or NaN.
			const int emptyRect[4] = { 10, 6, 10, 14 };
			float emptyGlobal[4] = {}, emptySecond[4] = {};
			MotionAhead::FlowGlobal(vectors, costs, gridW, gridH, emptyGlobal, emptySecond, true, emptyRect);
			AssertFinite4(emptyGlobal, L"Degenerate activeRect global must stay finite.");
			AssertFinite4(emptySecond, L"Degenerate activeRect second layer must stay finite.");
			Assert::AreEqual(naiveGlobal[0], emptyGlobal[0], 1e-6f,
				L"Degenerate zero-width activeRect must safely fall back to full-grid vote.");
			Assert::AreEqual(naiveGlobal[1], emptyGlobal[1], 1e-6f);

			const int oobRect[4] = { 0, 0, 25, 20 };
			float oobGlobal[4] = {}, oobSecond[4] = {};
			MotionAhead::FlowGlobal(vectors, costs, gridW, gridH, oobGlobal, oobSecond, true, oobRect);
			AssertFinite4(oobGlobal, L"Out-of-bounds activeRect global must stay finite.");
			AssertFinite4(oobSecond, L"Out-of-bounds activeRect second layer must stay finite.");
			Assert::AreEqual(naiveGlobal[0], oobGlobal[0], 1e-6f,
				L"Out-of-bounds activeRect must safely fall back to full-grid vote.");
			Assert::AreEqual(naiveGlobal[1], oobGlobal[1], 1e-6f);
		}

		TEST_METHOD(FlowGlobalsForwardsFlowActiveRectToBothDirections)
		{
			const int gridW = 20;
			const int gridH = 20;
			const int activeRect[4] = { 4, 6, 16, 14 };

			MotionAhead::Flow flow;
			flow.halfW = gridW * 4;
			flow.halfH = gridH * 4;
			flow.gridW = gridW;
			flow.gridH = gridH;
			// Forward: (+4.0, 0.0); Backward: (-4.0, +2.0) => (-512, +256) in raw S10.5 units.
			FillPillarLetterboxField(gridW, gridH, activeRect, 512, 0, flow.forward, flow.forwardCost);
			FillPillarLetterboxField(gridW, gridH, activeRect, -512, 256, flow.backward, flow.backwardCost);
			for (int i = 0; i < 4; ++i)
				flow.activeRect[i] = activeRect[i];

			// Negative control: hasActiveRect == false ignores activeRect and gets captured by static bars.
			flow.hasActiveRect = false;
			MotionAhead::FlowGlobals(flow, true);
			Assert::IsTrue(flow.globalSet);
			Assert::IsTrue(std::fabs(flow.global[0][0]) < 0.5f,
				L"Negative control: FlowGlobals with hasActiveRect=false must be captured by static bars (forward).");
			Assert::IsTrue(std::fabs(flow.global[1][0]) < 0.5f,
				L"Negative control: FlowGlobals with hasActiveRect=false must be captured by static bars (backward).");

			// Protected: hasActiveRect == true forwards activeRect to both forward and backward global votes.
			flow.hasActiveRect = true;
			MotionAhead::FlowGlobals(flow, true);
			Assert::IsTrue(flow.globalSet);
			Assert::AreEqual(4.0f, flow.global[0][0], 1e-6f,
				L"FlowGlobals with hasActiveRect=true must recover forward X pan (+4.0f).");
			Assert::AreEqual(0.0f, flow.global[0][1], 1e-6f,
				L"FlowGlobals with hasActiveRect=true must recover forward Y pan (0.0f).");
			Assert::IsTrue(flow.global[0][2] < 0.25f,
				L"FlowGlobals with hasActiveRect=true must yield low forward ambiguity (< 0.25).");
			Assert::AreEqual(-4.0f, flow.global[1][0], 1e-6f,
				L"FlowGlobals with hasActiveRect=true must recover backward X pan (-4.0f).");
			Assert::AreEqual(2.0f, flow.global[1][1], 1e-6f,
				L"FlowGlobals with hasActiveRect=true must recover backward Y pan (+2.0f).");
			Assert::IsTrue(flow.global[1][2] < 0.25f,
				L"FlowGlobals with hasActiveRect=true must yield low backward ambiguity (< 0.25).");
		}
	};
}
