// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E1 (= TR-1) red tests (prepair-spec.md E1, RULINGS Q1, API CONTRACT): texture restore was switched off whenever
// deband or detail pulse ran. Source products (P11 / P10) are computed on the unprocessed source plane and keyed by sequence;
// deband in split mode passes the high band, so after deband TR must restore with the source products. After detail pulse TR
// yields that frame with an honest non-fallback status (ruling Q1).
//   R-E1-a  the real VpDebander (split mode) ran on the B frame; TR on the debanded plane (upstreamProcessed, not rebased) applies
//           gain (output != input) and its added detail equals, within 1 code, the detail TR adds to the undebanded plane with
//           the same history and products. Negative control: the c9a7edae8 early exit (output == input) fails that bar.
//   R-E1-b  P11 and P10 unavailable + upstreamProcessed on a cropped plane: output == input, a visible reason, P11EnergyFallbacks
//           counted, LocalSplitRuns() == 0 (no re-estimate on a processed plane). Control: the same frame unprocessed runs the
//           local split (LocalSplitRuns() == 1), so the counter is live.
//   R-E1-c  pulse ran: output == input, LastYieldedToPulse(), PulseYields() == 1, no fallback (P11EnergyFallbacks unchanged,
//           no reason), kPulseYieldStatus text. Control: the same frame without pulseRan applies gain.
// RED at c9a7edae8 by construction (Params::pulseRan, LocalSplitRuns, PulseYields, LastYieldedToPulse, kPulseYieldStatus).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/PRepairTextureFixtures.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace TextureRestorePRepairTestsNs
{
	using namespace PRepairTexture;
	using VpvTestSupport::P11MemoRig;

	constexpr int kW = 256;
	constexpr int kH = 128;
	constexpr int kMargin = 16;
	constexpr uint64_t kSeqI = 701u;
	constexpr uint64_t kSeqB = 702u;

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard()
		{
			if (gpu && tex)
				pl_tex_destroy(gpu, &tex);
		}
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
	};

	template <class Module>
	struct ModuleReleaseGuard
	{
		pl_gpu gpu = nullptr;
		Module mod;
		explicit ModuleReleaseGuard(pl_gpu g) : gpu(g) {}
		~ModuleReleaseGuard() { mod.Release(gpu); }
		ModuleReleaseGuard(const ModuleReleaseGuard&) = delete;
		ModuleReleaseGuard& operator=(const ModuleReleaseGuard&) = delete;
	};

	Image DownloadChecked(pl_gpu gpu, pl_tex tex)
	{
		Assert::IsNotNull(gpu, L"DownloadChecked: gpu must not be null");
		Assert::IsNotNull(tex, L"DownloadChecked: texture must not be null");
		Assert::IsNotNull(tex->params.format, L"DownloadChecked: texture format must not be null");
		pl_tex_params rp{};
		rp.w = tex->params.w; rp.h = tex->params.h; rp.format = tex->params.format; rp.host_readable = true; rp.blit_dst = true;
		TexGuard readable(gpu, pl_tex_create(gpu, &rp));
		Assert::IsNotNull(readable.tex, L"DownloadChecked: readable texture creation failed");
		pl_tex_blit_params bp{}; bp.src = tex; bp.dst = readable.tex;
		Assert::IsTrue(tex->params.blit_src && readable.tex->params.blit_dst, L"DownloadChecked: pl_tex_blit requires blit_src/blit_dst");
		pl_tex_blit(gpu, &bp);
		const int nc = tex->params.format->num_components;
		std::vector<uint16_t> raw(static_cast<size_t>(rp.w) * rp.h * nc, 0u);
		pl_tex_transfer_params d{}; d.tex = readable.tex; d.ptr = raw.data();
		Assert::IsTrue(pl_tex_download(gpu, &d), L"DownloadChecked: pl_tex_download failed");
		Image out(rp.w, rp.h);
		for (size_t i = 0; i < out.v.size(); ++i) out.v[i] = raw[i * static_cast<size_t>(nc)] / 64.0;
		return out;
	}

	// The coded I -> B pair of TextureRestoreGpuDeclinesP11OnUpstreamModifiedAndCroppedActivePicture (seed 709): a finely coded I
	// frame then a coarsely coded B frame of the same scene, so TR genuinely restores detail on B (g > 1) with no cut.
	struct CodedPair
	{
		Image sharp, coarse;
		CodedPair()
		{
			std::mt19937 rng(709u);
			const Image scene = Scene(kW, kH, rng, 18.0);
			sharp = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 4.0));
			coarse = Quantised(Dctq(Sum(scene, Grain(kW, kH, 1.5 * kCode8, false, rng)), 24.0));
		}
	};

	// One TR module fed the I frame (references) with the memo's source products.
	void PrimeWithI(TextureRestore::Module& tr, pl_gpu gpu, pl_dispatch dispatch, pl_tex sharpTex, P11MemoRig& rig)
	{
		TextureRestore::Params p = Frame(kSeqI);
		p.memo = &rig.memo;
		pl_frame out{};
		Assert::IsTrue(tr.Apply(gpu, dispatch, LumaFrame(sharpTex), p, out), Wide(tr.LastError()).c_str());
	}
}

namespace TextureRestorePRepairTestsNs
{
	TEST_CLASS(TextureRestorePRepairTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreAfterDebandRestoresWithTheSourceProducts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreAfterDebandRestoresWithTheSourceProducts)
		{
			// R-E1-a.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const CodedPair pair;
			TexGuard sharpTex(gpu, UploadLuma(gpu, pair.sharp));
			TexGuard coarseTex(gpu, UploadLuma(gpu, pair.coarse));
			Assert::IsTrue(sharpTex.tex != nullptr && coarseTex.tex != nullptr, L"source uploads");
			P11MemoRig rig(gpu);
			rig.Offer(kSeqI, pair.sharp);
			rig.Offer(kSeqB, pair.coarse);   // the SOURCE products of B (computed before any deband)

			// CF-D A: the split runs on the shared products only: B's kBandMemo low band and P11 tensor (the production owners).
			std::vector<int> coarseCodes(pair.coarse.v.size());
			for (size_t i = 0; i < coarseCodes.size(); ++i)
				coarseCodes[i] = static_cast<int>(pair.coarse.v[i]);
			VpvTestSupport::DebandSharedProducts debandProducts(gpu, VpvTestSupport::DebandSharedProducts::kBandMemo
				| VpvTestSupport::DebandSharedProducts::kP11, kW, kH);
			debandProducts.Offer(kSeqB, LumaFrame(coarseTex.tex), &coarseCodes);

			// The real debander, split mode (deband_vp_grain_guard: the high band passes), on B.
			ModuleReleaseGuard<VpDebander::Module> deband(gpu);
			VpDebander::Params dp;
			dp.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
			dp.colorDepth = 10;
			dp.radiusScale = 1.0;
			dp.grainGuard = true;
			dp.grainSplit = true;
			dp.memo = debandProducts.Memo();
			dp.sequence = kSeqB;
			pl_frame debanded{};
			Assert::IsTrue(deband.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), dp, debanded), Wide(deband.mod.LastError()).c_str());
			Assert::IsTrue(VpvTestSupport::PauseReason(deband.mod).empty(), Wide("setup: the split was served: " + VpvTestSupport::PauseReason(deband.mod)).c_str());
			const Image deb = DownloadChecked(gpu, debanded.planes[0].texture);
			double debWorst = 0.0, debRms = 0.0;
			Compare(deb, pair.coarse, kMargin, debWorst, debRms);
			Assert::IsTrue(debWorst >= 1.0, L"setup: the deband changed B (the case under test is 'deband ran')");

			ModuleReleaseGuard<TextureRestore::Module> plain(gpu), afterDeband(gpu);
			PrimeWithI(plain.mod, gpu, dev.dispatch, sharpTex.tex, rig);
			PrimeWithI(afterDeband.mod, gpu, dev.dispatch, sharpTex.tex, rig);
			TextureRestore::Params pb = Frame(kSeqB);
			pb.memo = &rig.memo;
			pl_frame outPlain{};
			Assert::IsTrue(plain.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), pb, outPlain), Wide(plain.mod.LastError()).c_str());
			TextureRestore::Params pd = pb;
			pd.upstreamProcessed = true;   // deband ran (pixels processed)
			pl_frame outDeb{};
			Assert::IsTrue(afterDeband.mod.Apply(gpu, dev.dispatch, debanded, pd, outDeb, false), Wide(afterDeband.mod.LastError()).c_str());

			const Image restoredPlain = DownloadChecked(gpu, outPlain.planes[0].texture);
			const Image restoredDeb = DownloadChecked(gpu, outDeb.planes[0].texture);
			const Image addedPlain = Diff(restoredPlain, pair.coarse);
			const Image addedDeb = Diff(restoredDeb, deb);
			const Image zero(kW, kH, 0.0);
			double plainWorst = 0.0, plainRms = 0.0, debAddWorst = 0.0, debAddRms = 0.0, gapWorst = 0.0, gapRms = 0.0;
			Compare(addedPlain, zero, kMargin, plainWorst, plainRms);
			Compare(addedDeb, zero, kMargin, debAddWorst, debAddRms);
			Compare(addedDeb, addedPlain, kMargin, gapWorst, gapRms);
			char text[240];
			snprintf(text, sizeof(text), "deband moved B: worst %.2f; TR added (plain): worst %.2f rms %.3f; after deband: worst %.2f rms %.3f; gap worst %.3f rms %.3f",
				debWorst, plainWorst, plainRms, debAddWorst, debAddRms, gapWorst, gapRms);
			Logger::WriteMessage(text);
			const std::wstring wtext = Wide(text);
			Assert::IsTrue(plainWorst >= 1.0, (L"setup: TR restores B without deband; " + wtext).c_str());
			Assert::IsTrue(debAddWorst >= 1.0, (L"after deband TR applies gain (output != input); " + wtext).c_str());
			Assert::IsTrue(gapWorst <= 1.0, (L"after deband TR adds the same detail as on the undebanded plane (1 code); " + wtext).c_str());
			Assert::AreEqual(0ull, afterDeband.mod.P11EnergyFallbacks(), (L"the source P11 was used: no fallback; " + wtext).c_str());

			// Negative control: the c9a7edae8 early exit (result = source) adds nothing, which fails the 1-code bar.
			double ctlWorst = 0.0, ctlRms = 0.0;
			Compare(zero, addedPlain, kMargin, ctlWorst, ctlRms);
			Assert::IsTrue(ctlWorst > 1.0, (L"control: output == input fails the bar; " + wtext).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ProcessedPlaneWithoutSharedProductsDeclinesWithoutALocalSplit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProcessedPlaneWithoutSharedProductsDeclinesWithoutALocalSplit)
		{
			// R-E1-b.
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const CodedPair pair;
			TexGuard coarseTex(gpu, UploadLuma(gpu, pair.coarse));
			TexGuard otherTex(gpu, UploadLuma(gpu, pair.sharp));
			Assert::IsTrue(coarseTex.tex != nullptr && otherTex.tex != nullptr, L"source uploads");
			P11MemoRig rig(gpu);
			// The memo has a P10 producer (so a local split would be the visible fallback on a cropped unprocessed plane) but no P11 or
			// P10 for this frame: P10 is published for another frame only.
			rig.OfferP10(dev.dispatch, 9001u, otherTex.tex, 64.0 / 65535.0);
			constexpr uint64_t kSeq = 950u;
			TextureRestore::Params p = Frame(kSeq);
			p.memo = &rig.memo;
			p.picture = { 0.0f, 16.0f / kH, 1.0f, (kH - 16.0f) / kH };   // letterbox: 16-row bars
			p.upstreamProcessed = true;

			ModuleReleaseGuard<TextureRestore::Module> processed(gpu);
			pl_frame out{};
			Assert::IsTrue(processed.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), p, out, false), Wide(processed.mod.LastError()).c_str());
			double worst = 0.0, rms = 0.0;
			Compare(DownloadChecked(gpu, out.planes[0].texture), pair.coarse, 0, worst, rms);
			Assert::AreEqual(0.0, worst, L"output == input (neutral gain)");
			Assert::IsFalse(processed.mod.LastP11EnergyFallback().empty(), L"a visible reason");
			Assert::IsTrue(processed.mod.P11EnergyFallbacks() >= 1, L"the decline is counted");
			Assert::AreEqual(0ull, processed.mod.LocalSplitRuns(), L"no local split on a processed plane (no grain re-estimate)");
			Assert::IsFalse(processed.mod.LastYieldedToPulse(), L"not a pulse yield");

			// Control: the same frame, unprocessed, takes the visible local-split fallback (the counter counts).
			ModuleReleaseGuard<TextureRestore::Module> unprocessed(gpu);
			TextureRestore::Params q = p;
			q.upstreamProcessed = false;
			pl_frame outQ{};
			Assert::IsTrue(unprocessed.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), q, outQ, false), Wide(unprocessed.mod.LastError()).c_str());
			Assert::AreEqual(1ull, unprocessed.mod.LocalSplitRuns(), L"control: the unprocessed cropped plane runs the local split once");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreYieldsToDetailPulseWithAnHonestStatus)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreYieldsToDetailPulseWithAnHonestStatus)
		{
			// R-E1-c (ruling Q1: yield, non-fallback status).
			Assert::AreEqual(std::string("Texture restore: yields to detail pulse (same bands)"), std::string(TextureRestore::kPulseYieldStatus),
				L"the status text of the yield");
			GpuDevice dev;
			Assert::IsTrue(dev.Create(), L"WARP libplacebo test device");
			pl_gpu gpu = dev.Gpu();
			const CodedPair pair;
			TexGuard sharpTex(gpu, UploadLuma(gpu, pair.sharp));
			TexGuard coarseTex(gpu, UploadLuma(gpu, pair.coarse));
			Assert::IsTrue(sharpTex.tex != nullptr && coarseTex.tex != nullptr, L"source uploads");
			P11MemoRig rig(gpu);
			rig.Offer(kSeqI, pair.sharp);
			rig.Offer(kSeqB, pair.coarse);

			ModuleReleaseGuard<TextureRestore::Module> yielding(gpu), control(gpu);
			PrimeWithI(yielding.mod, gpu, dev.dispatch, sharpTex.tex, rig);
			PrimeWithI(control.mod, gpu, dev.dispatch, sharpTex.tex, rig);
			const unsigned long long fallbacksBefore = yielding.mod.P11EnergyFallbacks();
			TextureRestore::Params pb = Frame(kSeqB);
			pb.memo = &rig.memo;
			TextureRestore::Params pulse = pb;
			pulse.pulseRan = true;
			pl_frame out{};
			Assert::IsTrue(yielding.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), pulse, out, false), Wide(yielding.mod.LastError()).c_str());
			double worst = 0.0, rms = 0.0;
			Compare(DownloadChecked(gpu, out.planes[0].texture), pair.coarse, 0, worst, rms);
			Assert::AreEqual(0.0, worst, L"pulse ran: output == input");
			Assert::IsTrue(yielding.mod.LastYieldedToPulse(), L"LastYieldedToPulse()");
			Assert::AreEqual(1ull, yielding.mod.PulseYields(), L"PulseYields() counts the yield");
			Assert::AreEqual(fallbacksBefore, yielding.mod.P11EnergyFallbacks(), L"no fallback counted: the yield is by design");
			Assert::IsTrue(yielding.mod.LastP11EnergyFallback().empty(), L"no fallback reason");
			Assert::AreEqual(0ull, yielding.mod.Failures(), L"not a failure");

			// Control: the same history and frame without pulse applies gain.
			pl_frame outC{};
			Assert::IsTrue(control.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), pb, outC, false), Wide(control.mod.LastError()).c_str());
			double ctlWorst = 0.0, ctlRms = 0.0;
			Compare(DownloadChecked(gpu, outC.planes[0].texture), pair.coarse, kMargin, ctlWorst, ctlRms);
			Assert::IsTrue(ctlWorst >= 1.0, L"control: without pulse TR restores this frame (the yield is observable)");
			Assert::IsFalse(control.mod.LastYieldedToPulse(), L"control: no yield");
			Assert::AreEqual(0ull, control.mod.PulseYields(), L"control: no yield counted");

			// The next frame without pulse is not a yield.
			TextureRestore::Params next = Frame(kSeqB + 1);
			next.memo = &rig.memo;
			pl_frame outN{};
			Assert::IsTrue(yielding.mod.Apply(gpu, dev.dispatch, LumaFrame(coarseTex.tex), next, outN, false), Wide(yielding.mod.LastError()).c_str());
			Assert::IsFalse(yielding.mod.LastYieldedToPulse(), L"a frame without pulse clears LastYieldedToPulse()");
			Assert::AreEqual(1ull, yielding.mod.PulseYields(), L"PulseYields() is a lifetime count");
		}
	};
}
