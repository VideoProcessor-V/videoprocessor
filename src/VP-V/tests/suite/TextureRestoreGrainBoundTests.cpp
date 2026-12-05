// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR R-E1-d (prepair-spec.md E1 + RULINGS: the bound is P-TD's TextureRestore::kGrainGainBound, ptd-spec.md E4; P-REPAIR
// defines no amplitude law of its own). Un-gating texture restore after deband (E1) exposes TR's grain gain on the production
// GPU path; the owner's 12-05 bound limits it. Pure-grain plane (flat pedestal + white grain), a peak-held reference from a
// better-coded frame with 2x the grain energy (the case that yielded gG = 2.0 at baseline), then the B frame debanded by the
// real VpDebander (split mode) and restored by TR with upstreamProcessed (the E1 path):
//   grain RMS(out) / RMS(TR input) in [1 - kGrainGainBound, 1 + kGrainGainBound], and |lag-1(out) - lag-1(input)| <= the bound
//   (no smoothing, no correlated grain added). Negative control: the input grain scaled by 1 + 2 x bound fails the same check.
// Compiles once P-TD lands kGrainGainBound (committed separately on purpose).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/PRepairTextureFixtures.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <cmath>
#include <cstdio>
#include <random>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace TextureRestoreGrainBoundTestsNs
{
	using namespace PRepairTexture;
	using VpvTestSupport::P11MemoRig;

	constexpr int kW = 256;
	constexpr int kH = 128;
	constexpr int kMargin = 16;

	struct GrainVerdict
	{
		double ratio = 0.0, lagIn = 0.0, lagOut = 0.0;
		bool Within(double bound) const { return std::fabs(ratio - 1.0) <= bound && std::fabs(lagOut - lagIn) <= bound; }
	};

	GrainVerdict Measure(const Image& in, const Image& out)
	{
		GrainVerdict v;
		v.ratio = Std(out, kMargin) / Std(in, kMargin);
		v.lagIn = Lag1(in, kMargin);
		v.lagOut = Lag1(out, kMargin);
		return v;
	}

	TEST_CLASS(TextureRestoreGrainBoundTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainAfterDebandStaysWithinTheOwnerBound)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainAfterDebandStaysWithinTheOwnerBound)
		{
			const double bound = TextureRestore::kGrainGainBound;
			Assert::IsTrue(bound > 0.0 && bound < 0.5, L"the owner bound is a small deviation");
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const double sigma = 1.5 * kCode8;
			for (bool soft : { false, true })
			{
				std::mt19937 rng(soft ? 9302u : 9301u);
				const Image flat(kW, kH, 512.0);
				const Image better = Quantised(Sum(flat, Grain(kW, kH, sigma * std::sqrt(2.0), soft, rng)));   // 2x grain energy
				const Image current = Quantised(Sum(flat, Grain(kW, kH, sigma, soft, rng)));
				pl_tex betterTex = UploadLuma(gpu, better);
				pl_tex currentTex = UploadLuma(gpu, current);
				Assert::IsTrue(betterTex != nullptr && currentTex != nullptr, L"uploads");
				P11MemoRig rig(gpu);
				rig.Offer(801u, better);
				rig.Offer(802u, current);

				VpDebander::Module deband;
				VpDebander::Params dp;
				dp.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
				dp.colorDepth = 10;
				dp.radiusScale = 1.0;
				dp.grainGuard = true;
				dp.grainSplit = true;
				pl_frame debanded{};
				Assert::IsTrue(deband.Apply(gpu, dev.dispatch, LumaFrame(currentTex), dp, debanded), Wide(deband.LastError()).c_str());
				const Image trInput = Download(gpu, debanded.planes[0].texture);

				TextureRestore::Module tr;
				TextureRestore::Params pi = Frame(801u, TextureRestore::kCapMax);   // the user cap at its maximum (2.0)
				pi.memo = &rig.memo;
				pl_frame outI{};
				Assert::IsTrue(tr.Apply(gpu, dev.dispatch, LumaFrame(betterTex), pi, outI), Wide(tr.LastError()).c_str());
				TextureRestore::Params pb = Frame(802u, TextureRestore::kCapMax);
				pb.memo = &rig.memo;
				pb.upstreamProcessed = true;
				pl_frame outB{};
				Assert::IsTrue(tr.Apply(gpu, dev.dispatch, debanded, pb, outB, false), Wide(tr.LastError()).c_str());
				const Image trOutput = Download(gpu, outB.planes[0].texture);

				const GrainVerdict v = Measure(trInput, trOutput);
				char text[200];
				snprintf(text, sizeof(text), "%s grain: RMS out/in %.4f, lag-1 in %.4f out %.4f, bound %.3f", soft ? "soft" : "white", v.ratio,
					v.lagIn, v.lagOut, bound);
				Logger::WriteMessage(text);
				const std::wstring wtext = Wide(text);
				Assert::IsTrue(v.Within(bound), (L"TR grain after deband within the owner bound; " + wtext).c_str());

				// Negative control: the input grain scaled by 1 + 2 x bound (around its mean) fails the same check.
				Image scaled = trInput;
				double mean = 0.0;
				for (double s : trInput.v)
					mean += s;
				mean /= static_cast<double>(trInput.v.size());
				for (double& s : scaled.v)
					s = mean + (s - mean) * (1.0 + 2.0 * bound);
				Assert::IsFalse(Measure(trInput, scaled).Within(bound), (L"control: a 1 + 2 x bound grain gain fails; " + wtext).c_str());

				tr.Release(gpu);
				deband.Release(gpu);
				pl_tex_destroy(gpu, &betterTex);
				pl_tex_destroy(gpu, &currentTex);
			}
		}
	};
}
