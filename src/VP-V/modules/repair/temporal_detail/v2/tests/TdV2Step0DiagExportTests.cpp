// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 - Step-0 harness per-cell diagnostic export (r2/td a4fcf5af5):
//   FrameProcessInput::exportCellDiagnostics makes the CPU reference engine write, per [band][ref slot][cell], the final
//   blind c handed to the solver and the own-cell (1x1) C_kk into FrameProcessResult::diagCellC / diagOwnCkk.
//   Contract: write-only (the output is BIT-IDENTICAL with the flag on or off), empty when off, sized and finite where a
//   cell/band/ref was solved, NaN where it was not, and the own-cell C_kk equals the mean squared reference difference of
//   the cell's own pixels (what the harness recomputes for its equality self-check).
// RED: these tests do not compile on a4fcf5af5^ (the flag and fields do not exist there); GREEN on a4fcf5af5 and later.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2Step0DiagExportNs
{
	using namespace TdV2;
	constexpr double kPi = 3.14159265358979323846;

	struct Scene
	{
		int w = 192;
		int h = 128;
		TdV2Plane clean, received, prevClean, nextClean;
		CellMotionField still;
	};

	// Smooth L/M structure in the current clean frame; both references carry an extra fine checkerboard (H band) plus
	// independent noise; the received frame = clean + white grain. Zero motion (exact alignment) so own-cell C_kk can be
	// recomputed directly from the clean bands.
	static void BuildScene(Scene& s)
	{
		s.clean = TdV2Plane(s.w, s.h, 64.0);
		s.received = TdV2Plane(s.w, s.h, 64.0);
		s.prevClean = TdV2Plane(s.w, s.h, 64.0);
		s.nextClean = TdV2Plane(s.w, s.h, 64.0);
		std::mt19937 rP(311u), rN(313u), rG(317u);
		std::normal_distribution<double> refNoise(0.0, 0.7), grain(0.0, 1.5);
		for (int y = 0; y < s.h; ++y)
			for (int x = 0; x < s.w; ++x)
			{
				const double fx = x, fy = y;
				const double base = 500.0 + 35.0 * std::sin(2.0 * kPi * fx / 31.0) * std::cos(2.0 * kPi * fy / 19.0)
				                  + 12.0 * std::sin(2.0 * kPi * (fx / 8.0 + fy / 13.0));
				const double detail = (((x + y) & 1) != 0) ? -6.0 : 6.0;
				s.clean.at(x, y) = base;
				s.prevClean.at(x, y) = base + detail + refNoise(rP);
				s.nextClean.at(x, y) = base + detail + refNoise(rN);
				s.received.at(x, y) = base + grain(rG);
			}
		s.still = CellMotionField::Uniform(s.w / kCanonicalBlockPx, s.h / kCanonicalBlockPx, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
	}

	static FrameProcessInput MakeInput(const Scene& s, bool exportDiag)
	{
		FrameProcessInput in;
		in.seq = 7;
		in.receivedY = s.received;
		in.hasCleanSplit = true;
		in.cleanY = s.clean;
		in.prevPeak.cleanPlane = &s.prevClean;
		in.prevPeak.motion = &s.still;
		in.prevPeak.frameSpan = 2;
		in.nextPeak.cleanPlane = &s.nextClean;
		in.nextPeak.motion = &s.still;
		in.nextPeak.frameSpan = 2;
		in.exportCellDiagnostics = exportDiag;
		return in;
	}

	static Config Cfg()
	{
		Config c = MakePreset(Preset::Reference, Mode::On);
		c.sourceBits = 10;
		c.pixelBoundKappa = 2.0;
		return c;
	}
} // namespace TdV2Step0DiagExportNs

TEST_CLASS(TdV2Step0DiagExportTests)
{
public:
	TEST_METHOD(Step0DiagExportIsWriteOnlyAndEmptyWhenOff)
	{
		using namespace TdV2Step0DiagExportNs;
		Scene s;
		BuildScene(s);
		TdV2ReferenceEngine engOff(Cfg()), engOn(Cfg());
		const FrameProcessResult off = engOff.ProcessFrame(MakeInput(s, false));
		const FrameProcessResult on = engOn.ProcessFrame(MakeInput(s, true));
		Assert::IsTrue(off.activeRefCount >= 2u, L"fixture must fuse two references");
		for (int b = 0; b < 3; ++b)
			for (int k = 0; k < kMaxBlendRefs; ++k)
			{
				Assert::IsTrue(off.diagCellC[b][k].empty() && off.diagOwnCkk[b][k].empty(), L"export off must leave the diagnostics empty");
				Assert::AreEqual(static_cast<size_t>(on.cellsW) * on.cellsH, on.diagCellC[b][k].size(), L"export on must size every slot");
				Assert::AreEqual(static_cast<size_t>(on.cellsW) * on.cellsH, on.diagOwnCkk[b][k].size(), L"export on must size every slot");
			}
		Assert::AreEqual(off.outputY.v.size(), on.outputY.v.size());
		Assert::IsTrue(std::memcmp(off.outputY.v.data(), on.outputY.v.data(), off.outputY.v.size() * sizeof(double)) == 0,
		               L"the diagnostic export must leave the output bit-identical");
		Assert::IsTrue(std::memcmp(off.outputClean.v.data(), on.outputClean.v.data(), off.outputClean.v.size() * sizeof(double)) == 0,
		               L"the diagnostic export must leave outputClean bit-identical");
	}

	TEST_METHOD(Step0DiagExportReportsSolvedCellsAndOwnCellCkk)
	{
		using namespace TdV2Step0DiagExportNs;
		Scene s;
		BuildScene(s);
		TdV2ReferenceEngine eng(Cfg());
		const FrameProcessResult r = eng.ProcessFrame(MakeInput(s, true));
		const ActiveRect full = ActiveRect::Full(s.w, s.h);
		const ThreeBandPlanes cb = DecomposeActiveBands(s.clean, full, nullptr);
		size_t finite = 0, checked = 0;
		for (int k = 0; k < 2; ++k)
		{
			const TdV2Plane& ref = (r.lumaRefRoles[k] == RefRole::NextPeak) ? s.nextClean : s.prevClean;
			const ThreeBandPlanes rb = DecomposeActiveBands(ref, full, nullptr);
			for (int b = 0; b < 3; ++b)
			{
				const TdV2Plane& xb = (b == 0) ? cb.L : (b == 1 ? cb.M : cb.H);
				const TdV2Plane& yb = (b == 0) ? rb.L : (b == 1 ? rb.M : rb.H);
				// interior cells only (the frame-border ring uses border-aware warping)
				for (int cy = 1; cy + 1 < r.cellsH; ++cy)
					for (int cx = 1; cx + 1 < r.cellsW; ++cx)
					{
						const size_t ci = static_cast<size_t>(cy) * r.cellsW + cx;
						const double c = r.diagCellC[b][k][ci], ckk = r.diagOwnCkk[b][k][ci];
						if (!std::isfinite(c) || !std::isfinite(ckk))
							continue;
						++finite;
						Assert::IsTrue(c >= 0.0, L"a blind c handed to the solver is never negative");
						double sum = 0.0;
						int n = 0;
						for (int y = cy * kCanonicalBlockPx; y < (cy + 1) * kCanonicalBlockPx; ++y)
							for (int x = cx * kCanonicalBlockPx; x < (cx + 1) * kCanonicalBlockPx; ++x)
							{
								const double d = xb.at(x, y) - yb.at(x, y);
								sum += d * d;
								++n;
							}
						const double want = sum / n;
						if (ckk > 0.0)
						{
							++checked;
							Assert::IsTrue(std::fabs(ckk - want) <= 1e-9 * (std::max)(1.0, want),
							               L"own-cell C_kk must equal the mean squared band difference of the cell's own pixels");
						}
					}
			}
		}
		Assert::IsTrue(finite > 0u, L"solved cells must export finite diagnostics");
		Assert::IsTrue(checked > 0u, L"the C_kk identity must be checked on at least one cell");
	}
};

} // namespace Tests
