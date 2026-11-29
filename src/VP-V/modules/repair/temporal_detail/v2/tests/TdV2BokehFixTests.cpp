// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 package J (2026-11-29): fixes for the package B opus audit, GPU and duplication part.
//   (a) M2: chroma takes the luma's GRADED bokeh H law (ChromaProcessInput / ChromaGpuInput::lumaBokehFocusConf[Tex]):
//       H weights scaled by the luma's per-cell bokeh confidence on transition cells (0 < conf < 1), H vetoed on full-bokeh
//       cells; the luma's "!enableRegionTailoring" condition mirrored. A GPU-only pipeline (ProcessFrameGpu luma, readback
//       off -> GPU chroma on the luma's texture) matches the CPU pair (luma CPU -> chroma CPU on the luma's vector).
//   (c) M5: with the focus stand-in feed ON and a caller focus texture holding derived (< 0) cells, the GPU engages the
//       stand-in and its count equals the CPU's (readback and zero-copy); with every cell supplied nothing engages.
//   (e) L6: chroma LowBandCellOnly skips the Layer-4 add-back on explicit-bokeh cells under the L+M rule (as the luma does),
//       and still runs it with the rule off; both engines.
// Synthetic fixtures only (same-input negative controls on every positive claim). WARP only.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2BokehFixNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kParityTol = 1e-3; // TD v2 CPU/GPU parity tolerance (1e-3 of a 10-bit code, plan s3.2 TD-S5)

	static std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	static std::wstring Msg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		return W(buf);
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h)
			return 1e30;
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	static double MaxAbsDiffRect(const TdV2Plane& a, const TdV2Plane& b, const ActiveRect& r)
	{
		double m = 0.0;
		for (int y = r.y0; y < r.y1; ++y)
			for (int x = r.x0; x < r.x1; ++x)
				m = (std::max)(m, std::fabs(a.at(x, y) - b.at(x, y)));
		return m;
	}

	static bool BitIdentical(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h)
			return false;
		for (size_t i = 0; i < a.v.size(); ++i)
			if (!(a.v[i] == b.v[i]))
				return false;
		return true;
	}

	static TdV2Plane AddUniformNoise(const TdV2Plane& p, double halfWidth, uint32_t seed)
	{
		TdV2Plane o = p;
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> d(-halfWidth, halfWidth);
		for (double& v : o.v)
			v += d(rng);
		return o;
	}

	static TdV2Plane GaussianBlur(const TdV2Plane& p, double sigma)
	{
		const int r = static_cast<int>(std::ceil(3.5 * sigma));
		std::vector<double> k(static_cast<size_t>(2 * r + 1));
		double ks = 0.0;
		for (int i = -r; i <= r; ++i)
		{
			k[static_cast<size_t>(i + r)] = std::exp(-0.5 * (i * i) / (sigma * sigma));
			ks += k[static_cast<size_t>(i + r)];
		}
		for (double& v : k)
			v /= ks;
		TdV2Plane t(p.w, p.h, 0.0), o(p.w, p.h, 0.0);
		for (int y = 0; y < p.h; ++y)
			for (int x = 0; x < p.w; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i)
					a += k[static_cast<size_t>(i + r)] * p.at((std::max)(0, (std::min)(p.w - 1, x + i)), y);
				t.at(x, y) = a;
			}
		for (int y = 0; y < p.h; ++y)
			for (int x = 0; x < p.w; ++x)
			{
				double a = 0.0;
				for (int i = -r; i <= r; ++i)
					a += k[static_cast<size_t>(i + r)] * t.at(x, (std::max)(0, (std::min)(p.h - 1, y + i)));
				o.at(x, y) = a;
			}
		return o;
	}

	// ---- Luma fixture on the chroma fixture's grid (128x64, 16-px cells, 8x4): sharp checkerboard + fine texture, left
	// half optically defocused (Gaussian sigma 3.5), step-8 valley noise (TdV2BokehCompletionTests FeedFixture scene). ----
	struct LumaFixture
	{
		int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane scene, prev, next, valley;
		CellMotionField still;
		FrameProcessInput in;
		LumaFixture()
		{
			TdV2Plane sharp(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const int qx = ((x + 8) / 16) & 1;
					const int qy = ((y + 8) / 16) & 1;
					const double chk = (qx ^ qy) ? 200.0 : -200.0;
					const double fine = 18.0 * std::sin(1.48 * x - 0.82 * y) + 14.0 * std::cos(1.64 * y + 0.71 * x);
					sharp.at(x, y) = 512.0 + chk + fine;
				}
			const TdV2Plane blurred = GaussianBlur(sharp, 3.5);
			scene = sharp;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w / 2; ++x)
					scene.at(x, y) = blurred.at(x, y);
			prev = AddUniformNoise(scene, 1.5, 8101u);
			next = AddUniformNoise(scene, 1.5, 8102u);
			valley = AddUniformNoise(scene, 4.0, 8103u);
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			in.seq = 1u;
			in.receivedY = valley;
			in.hasCleanSplit = true;
			in.cleanY = valley;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 8.0;
			in.prevPeak.cleanPlane = &prev;
			in.prevPeak.motion = &still;
			in.nextPeak.cleanPlane = &next;
			in.nextPeak.motion = &still;
		}
		LumaFixture(const LumaFixture&) = delete;
		LumaFixture& operator=(const LumaFixture&) = delete;
		size_t Cells() const { return static_cast<size_t>(cw * ch); }
	};

	// P11 per cell column: cx 0..1 deep bokeh (0.05 -> conf 0), cx 2..3 transition (0.2 -> SmoothstepC1(0.15, 0.25) = 0.5),
	// cx 4..7 in focus (1.0 -> conf 1).
	enum class CellClass { Bokeh, Transition, Sharp };
	static CellClass ClassOf(int cx) { return cx < 2 ? CellClass::Bokeh : (cx < 4 ? CellClass::Transition : CellClass::Sharp); }
	static std::vector<double> GradedP11(int cw, int ch)
	{
		std::vector<double> v(static_cast<size_t>(cw * ch), 1.0);
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
				v[static_cast<size_t>(cy * cw + cx)] = ClassOf(cx) == CellClass::Bokeh ? 0.05 : (ClassOf(cx) == CellClass::Transition ? 0.2 : 1.0);
		return v;
	}

	// ---- Chroma fixture (TdV2BokehCompletionTests ChromaFixture scene), coded 4:2:0 64x32, delivered format selectable ----
	struct ChromaFixture
	{
		int lumaW = 128, lumaH = 64, cw = 8, ch = 4, cW = 64, cH = 32;
		TdV2Plane masterCb, masterCr, curCb, curCr, prevCb, prevCr, nextCb, nextCr;
		CellMotionField still;
		std::vector<uint8_t> bokehMask;
		ChromaProcessInput in;
		DeliveredChromaFormat deliv;
		const ActiveRect bokehInterior{ 28, 12, 36, 20 };   // coded, cells cx 3..4, cy 1..2, >= 4 px from sharp neighbours

		explicit ChromaFixture(DeliveredChromaFormat d = DeliveredChromaFormat::Yuv422) : deliv(d)
		{
			masterCb = TdV2Plane(cW, cH, 512.0);
			masterCr = TdV2Plane(cW, cH, 512.0);
			for (int y = 0; y < cH; ++y)
				for (int x = 0; x < cW; ++x)
				{
					const double l = 28.0 * std::sin(2.0 * kPi * x / 28.0 + 0.3) * std::cos(2.0 * kPi * y / 22.0);
					const double m = 18.0 * std::sin(2.0 * kPi * (x / 5.5 + y / 6.5) + 0.8);
					const double hh = 15.0 * std::cos(2.0 * kPi * (x / 2.4 - y / 2.7) + 1.2);
					masterCb.at(x, y) = 512.0 + l + m + hh;
					masterCr.at(x, y) = 512.0 - 0.85 * l + 0.9 * m - hh;
				}
			const ThreeBandPlanes bCb = DecomposeActiveBands(masterCb, ActiveRect::Full(cW, cH));
			const ThreeBandPlanes bCr = DecomposeActiveBands(masterCr, ActiveRect::Full(cW, cH));
			curCb = TdV2Plane(cW, cH, 512.0);
			curCr = TdV2Plane(cW, cH, 512.0);
			for (size_t i = 0; i < masterCb.v.size(); ++i)
			{
				curCb.v[i] = 512.0 + 0.25 * (bCb.L.v[i] - 512.0) + 0.15 * bCb.M.v[i] + 0.10 * bCb.H.v[i];
				curCr.v[i] = 512.0 + 0.25 * (bCr.L.v[i] - 512.0) + 0.15 * bCr.M.v[i] + 0.10 * bCr.H.v[i];
			}
			prevCb = masterCb; prevCr = masterCr; nextCb = masterCb; nextCr = masterCr;
			{
				std::mt19937 r1(7031u), r2(7032u);
				std::normal_distribution<double> nd(0.0, 0.35);
				for (size_t i = 0; i < prevCb.v.size(); ++i)
				{
					prevCb.v[i] += nd(r1); prevCr.v[i] += nd(r1);
					nextCb.v[i] += nd(r2); nextCr.v[i] += nd(r2);
				}
			}
			still = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			bokehMask.assign(static_cast<size_t>(cw * ch), 0u);
			for (int cy = 1; cy <= 2; ++cy)
				for (int cx = 3; cx <= 4; ++cx)
					bokehMask[static_cast<size_t>(cy * cw + cx)] = 1u;
			const ActiveRect lumaFull = ActiveRect::Full(lumaW, lumaH);
			const SitingSpec siting = SitingSpec::Left();
			in = ChromaProcessInput{};
			in.seq = 50;
			in.lumaW = lumaW;
			in.lumaH = lumaH;
			in.gridStatus = ChromaGridStatus::Identified;
			in.codedSubsampling = ChromaSubsampling::Yuv420;
			in.deliveredFormat = deliv;
			in.siting = siting;
			in.activeRect = lumaFull;
			in.receivedCb = UpsampleDeltaToDelivered(curCb, lumaW, lumaH, ChromaSubsampling::Yuv420, deliv, siting, lumaFull, nullptr);
			in.receivedCr = UpsampleDeltaToDelivered(curCr, lumaW, lumaH, ChromaSubsampling::Yuv420, deliv, siting, lumaFull, nullptr);
			in.hasCleanSplit = true;
			in.cleanCb = curCb;
			in.cleanCr = curCr;
			in.prevPeak.cleanCb = &prevCb;
			in.prevPeak.cleanCr = &prevCr;
			in.prevPeak.lumaMotion = &still;
			in.nextPeak.cleanCb = &nextCb;
			in.nextPeak.cleanCr = &nextCr;
			in.nextPeak.lumaMotion = &still;
			in.hasStepPrior = true;
			in.estimatedStepDelta = 40.0;
			in.deadZonePhi = kDeadZonePhiInter;
			in.zeroCoeffFraction = 0.35;
		}
		ChromaFixture(const ChromaFixture&) = delete;
		ChromaFixture& operator=(const ChromaFixture&) = delete;
		size_t Cells() const { return static_cast<size_t>(cw * ch); }
	};

	static Config ChromaCfg(BokehMode mode)
	{
		Config c = MakePreset(Preset::Reference, Mode::On);
		c.estimator = VarianceEstimator::A1_ThreeCorneredHat;
		c.pixelBoundKappa = 3.0;
		c.enableEmpiricalBayesShrinkage = false;
		c.bokehMode = mode;
		return c;
	}

	// ---- WARP helpers ----
	struct WarpContext
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log);
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch);
		}
		~WarpContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		WarpContext(const WarpContext&) = delete;
		WarpContext& operator=(const WarpContext&) = delete;
	};

	static pl_tex MakeTex(pl_gpu gpu, int w, int h, VpSkeleton::TexFormat fmt, const std::vector<float>& data, bool storable)
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, fmt);
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_writable = true;
		tp.host_readable = true;
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"J: pl_tex_create failed");
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = const_cast<float*>(data.data());
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"J: pl_tex_upload failed");
		return t;
	}

	static pl_tex PlaneTex(pl_gpu gpu, const TdV2Plane& p, bool storable)
	{
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i) buf[i] = static_cast<float>(p.v[i]);
		return MakeTex(gpu, p.w, p.h, VpSkeleton::TexFormat::R32F, buf, storable);
	}

	// Caller P11 focus texture (cw x ch RGBA32F: cur, ref0, ref1, ref2; < 0 = derive): the cur value per cell, refs derived.
	static pl_tex FocusTex(pl_gpu gpu, int cw, int ch, const std::vector<double>& cur)
	{
		std::vector<float> buf(static_cast<size_t>(cw * ch) * 4u, -1.0f);
		for (size_t i = 0; i < cur.size(); ++i)
			buf[i * 4u] = static_cast<float>(cur[i]);
		return MakeTex(gpu, cw, ch, VpSkeleton::TexFormat::RGBA32F, buf, false);
	}

	// The GPU-only luma path (ProcessFrameGpu; readback off = the production zero-copy path, or on = cell diagnostics). The
	// engine stays alive so its hand-off textures can feed the chroma engine on the same GPU.
	struct LumaGpuRun
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine eng;
		pl_tex rec = nullptr, prev = nullptr, next = nullptr, outY = nullptr, focus = nullptr;
		GpuFrameOutput out;
		TdV2Plane outputY;
		bool ok = false;
		LumaGpuRun(WarpContext& ctx, const Config& cfg, const FrameProcessInput& fin, const std::vector<double>* p11Tex,
		           bool readback, StandInRegistry* st = nullptr)
			: gpu(ctx.gpu), eng(cfg)
		{
			const int w = fin.cleanY.w, h = fin.cleanY.h;
			const int cw = (w + 15) / 16, ch = (h + 15) / 16;
			rec = PlaneTex(gpu, fin.cleanY, false);
			prev = PlaneTex(gpu, *fin.prevPeak.cleanPlane, false);
			next = PlaneTex(gpu, *fin.nextPeak.cleanPlane, false);
			outY = PlaneTex(gpu, TdV2Plane(w, h, 0.0), true);
			if (p11Tex != nullptr)
				focus = FocusTex(gpu, cw, ch, *p11Tex);
			GpuFrameInput gIn;
			gIn.seq = fin.seq;
			gIn.w = w;
			gIn.h = h;
			gIn.receivedYTex = rec;
			gIn.cleanYTex = rec;
			gIn.hasCleanSplit = true;
			gIn.hasStepPrior = fin.hasStepPrior;
			gIn.estimatedStepDelta = fin.estimatedStepDelta;
			gIn.prevPeak.cleanTex = prev;
			gIn.prevPeak.motion = fin.prevPeak.motion;
			gIn.nextPeak.cleanTex = next;
			gIn.nextPeak.motion = fin.nextPeak.motion;
			gIn.regionFocusTex = focus;
			out = GpuFrameOutput{};
			out.outputYTex = outY;
			out.readbackCellDiagnostics = readback;
			ok = eng.ProcessFrameGpu(gpu, ctx.dispatch, gIn, out, nullptr, st) && out.succeeded;
			if (ok)
				ok = Detail::DownloadPlaneR32F(gpu, outY, w, h, outputY);
		}
		~LumaGpuRun()
		{
			eng.Release(gpu);
			for (pl_tex* t : { &rec, &prev, &next, &outY, &focus })
				if (*t != nullptr) pl_tex_destroy(gpu, t);
		}
		LumaGpuRun(const LumaGpuRun&) = delete;
		LumaGpuRun& operator=(const LumaGpuRun&) = delete;
	};

	static ChromaGpuProcessResult RunChromaGpu(WarpContext& ctx, const Config& cfg, const ChromaProcessInput& in,
	                                         StandInRegistry* st, const TdV2ChromaGpuEngine::LumaHandOffTextures* lt)
	{
		TdV2ChromaGpuEngine eng(cfg);
		ChromaGpuProcessResult gr = eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, in, nullptr, st, lt);
		eng.Release(ctx.gpu);
		Assert::IsTrue(gr.succeeded, L"J: GPU chroma failed");
		return gr;
	}

	// The conf texture's .w at (cw + cx, cy) (GpuFrameOutput::lumaBokehFocusConfTex layout) as a cw * ch vector.
	static std::vector<double> ReadConfTex(pl_gpu gpu, pl_tex t, int cw, int ch)
	{
		std::vector<float> buf(static_cast<size_t>(2 * cw * ch) * 4u, 0.0f);
		Assert::IsTrue(Detail::DownloadFloats(gpu, t, buf.data()), L"J: conf texture download failed");
		std::vector<double> v(static_cast<size_t>(cw * ch), 0.0);
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
				v[static_cast<size_t>(cy * cw + cx)] = buf[(static_cast<size_t>(cy) * (2u * cw) + static_cast<size_t>(cw + cx)) * 4u + 3u];
		return v;
	}
}

TEST_CLASS(TdV2BokehFixTests)
{
public:
	// (a) M2, CPU: chroma takes the luma's graded bokeh H law: transition-cell H weights scaled by the luma's conf, full-bokeh
	// cells H 0, in-focus cells unchanged; region tailoring keeps only the binary end (the luma's own condition); a wrong-size
	// conf is visible and ignored.
	TEST_METHOD(BokehJ_Chroma_GradedLawFollowsLuma)
	{
		using namespace TdV2BokehFixNs;
		LumaFixture lf;
		const std::vector<double> p11 = GradedP11(lf.cw, lf.ch);
		FrameProcessInput lin = lf.in;
		lin.p11FocusConfidence = &p11;
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		const FrameProcessResult lr = TdV2ReferenceEngine(lc).ProcessFrame(lin);
		Assert::AreEqual(lf.Cells(), lr.bokehFocusConf.size());
		for (int cx = 0; cx < lf.cw; ++cx)
		{
			const double c = lr.bokehFocusConf[static_cast<size_t>(cx)];
			const CellClass k = ClassOf(cx);
			Assert::IsTrue(k == CellClass::Bokeh ? c == 0.0 : (k == CellClass::Sharp ? c == 1.0 : (c > 0.3 && c < 0.7)),
				Msg("luma conf at cx %.0f = %.4f (fixture classes)", cx, c).c_str());
		}

		for (BokehMode mode : { BokehMode::LowBandCellOnly, BokehMode::LowMidCellOnly })
		{
			ChromaFixture f;
			const Config cc = ChromaCfg(mode);
			ChromaProcessInput ctrlIn = f.in;
			ctrlIn.exportHWeightSums = true;
			const ChromaProcessResult ctrl = TdV2ChromaEngine(cc).ProcessFrame(ctrlIn, nullptr);
			ChromaProcessInput gin = ctrlIn;
			gin.lumaBokehFocusConf = &lr.bokehFocusConf;
			const ChromaProcessResult gr = TdV2ChromaEngine(cc).ProcessFrame(gin, nullptr);
			// The binary end alone (transition cells at conf 1, bokeh cells at 0): the reference for the graded part. The H
			// veto on the bokeh cells also removes them from the neighbouring cells' pooled H statistics (vetoed cells leave
			// every pool, 1:1 with the luma), so a transition cell next to bokeh is solved against that binary-law pool; the
			// graded gain then multiplies its solved H weights exactly (no post-gain step re-caps H on this fixture: no
			// retained-grain prior, no DPB fade). Derivation: W_H(graded) = conf * W_H(binary only), to rounding.
			std::vector<double> binOnly = lr.bokehFocusConf;
			for (size_t c = 0; c < binOnly.size(); ++c)
				if (ClassOf(static_cast<int>(c) % f.cw) == CellClass::Transition)
					binOnly[c] = 1.0;
			ChromaProcessInput bin = ctrlIn;
			bin.lumaBokehFocusConf = &binOnly;
			const ChromaProcessResult br0 = TdV2ChromaEngine(cc).ProcessFrame(bin, nullptr);
			Assert::AreEqual(f.Cells(), gr.hWeightSumCb.size(), L"exportHWeightSums must fill hWeightSumCb");
			size_t transitionChecked = 0;
			for (size_t c = 0; c < f.Cells(); ++c)
			{
				const int cx = static_cast<int>(c) % f.cw;
				const double w0 = ctrl.hWeightSumCb[c], w1 = gr.hWeightSumCb[c];
				const double r0 = ctrl.hWeightSumCr[c], r1 = gr.hWeightSumCr[c];
				Assert::IsTrue(w0 > 0.05 && r0 > 0.05, Msg("control: cell %.0f has positive chroma W_H (Cb %.4f Cr %.4f)", static_cast<double>(c), w0, r0).c_str());
				switch (ClassOf(cx))
				{
				case CellClass::Bokeh:
					Assert::IsTrue(w1 == 0.0 && r1 == 0.0, Msg("full-bokeh cell %.0f: chroma W_H exactly 0 (Cb %.6f Cr %.6f)", static_cast<double>(c), w1, r1).c_str());
					break;
				case CellClass::Sharp:
					Assert::IsTrue(w1 == w0 && r1 == r0, Msg("in-focus cell %.0f: chroma W_H unchanged", static_cast<double>(c)).c_str());
					break;
				case CellClass::Transition:
				{
					const double g = lr.bokehFocusConf[c];
					const double b0 = br0.hWeightSumCb[c], bc0 = br0.hWeightSumCr[c];
					Assert::IsTrue(b0 > 0.05 && bc0 > 0.05, L"binary-only reference keeps W_H on transition cells");
					Assert::IsTrue(std::fabs(w1 - g * b0) <= 1e-12 * b0 && std::fabs(r1 - g * bc0) <= 1e-12 * bc0,
						Msg("transition cell %.0f: chroma W_H = luma gain %.4f x binary-law W_H (Cb %.9f vs %.9f)", static_cast<double>(c), g, w1, g * b0).c_str());
					Assert::IsTrue(g > 0.3 && g < 0.7 && w1 < 0.75 * w0, L"the graded gain lowers the transition W_H (non-vacuous)");
					++transitionChecked;
					break;
				}
				}
			}
			Assert::IsTrue(transitionChecked == 2u * static_cast<size_t>(f.ch), L"every transition cell checked");
			Assert::IsTrue(MaxAbsDiff(ctrl.outputCb, gr.outputCb) > 0.05, L"the graded law changes the chroma output (non-vacuous)");

			// Region tailoring on: the luma applies no graded gain then (regionBandGain instead); chroma mirrors it and keeps
			// only the binary end (full-bokeh H 0, transition unchanged).
			Config ct = cc;
			ct.enableRegionTailoring = true;
			const ChromaProcessResult tc = TdV2ChromaEngine(ct).ProcessFrame(ctrlIn, nullptr);
			const ChromaProcessResult tg = TdV2ChromaEngine(ct).ProcessFrame(gin, nullptr);
			for (size_t c = 0; c < f.Cells(); ++c)
			{
				const CellClass k = ClassOf(static_cast<int>(c) % f.cw);
				if (k == CellClass::Bokeh)
					Assert::AreEqual(0.0, tg.hWeightSumCb[c], 0.0, L"region tailoring: full-bokeh chroma W_H still 0");
				else
					Assert::AreEqual(tc.hWeightSumCb[c], tg.hWeightSumCb[c], 0.0, L"region tailoring: no graded chroma H gain (luma condition)");
			}

			// Wrong size: visible, and the chroma output equals the no-conf output.
			const std::vector<double> shortConf(3, 0.0);
			ChromaProcessInput bad = ctrlIn;
			bad.lumaBokehFocusConf = &shortConf;
			StandInRegistry si;
			const ChromaProcessResult br = TdV2ChromaEngine(cc).ProcessFrame(bad, &si);
			Assert::IsTrue(si.IsActive(StandInKind::ChromaBokehConfInvalid), L"wrong-size luma conf must engage ChromaBokehConfInvalid");
			Assert::IsTrue(BitIdentical(br.outputCb, ctrl.outputCb) && BitIdentical(br.outputCr, ctrl.outputCr), L"wrong-size conf is ignored");
		}

		// Without the L+M rule the conf is ignored (bit-identical), as the luma ignores it.
		ChromaFixture f;
		Config noRule = ChromaCfg(BokehMode::Untouched);
		noRule.skipFineBandInBokeh = false;
		ChromaProcessInput a = f.in;
		ChromaProcessInput b = f.in;
		b.lumaBokehFocusConf = &lr.bokehFocusConf;
		const ChromaProcessResult ra = TdV2ChromaEngine(noRule).ProcessFrame(a, nullptr);
		const ChromaProcessResult rb = TdV2ChromaEngine(noRule).ProcessFrame(b, nullptr);
		Assert::IsTrue(BitIdentical(ra.outputCb, rb.outputCb) && BitIdentical(ra.outputCr, rb.outputCr), L"no L+M rule: conf ignored");
	}

	// (a) M2, GPU-only pipeline: ProcessFrameGpu luma (readback off) -> GPU chroma on the luma's conf texture equals the CPU
	// pair (luma CPU -> chroma CPU on the luma's conf vector), LowBand and LowMid, 4:2:0 -> 4:2:2 and -> 4:4:4. The readback
	// path exports the same conf as a vector.
	BEGIN_TEST_METHOD_ATTRIBUTE(BokehJ_Warp_GpuOnlyLumaToChromaMatchesCpuPair)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BokehJ_Warp_GpuOnlyLumaToChromaMatchesCpuPair)
	{
		using namespace TdV2BokehFixNs;
		WarpContext ctx;
		LumaFixture lf;
		const std::vector<double> p11 = GradedP11(lf.cw, lf.ch);
		FrameProcessInput lin = lf.in;
		lin.p11FocusConfidence = &p11;
		const Config lc = MakePreset(Preset::Reference, Mode::On);
		const FrameProcessResult lcpu = TdV2ReferenceEngine(lc).ProcessFrame(lin);

		LumaGpuRun zc(ctx, lc, lf.in, &p11, false);
		Assert::IsTrue(zc.ok, L"zero-copy luma ProcessFrameGpu failed");
		Assert::IsTrue(MaxAbsDiff(lcpu.outputY, zc.outputY) <= kParityTol, Msg("luma outputY |GPU-CPU| %.6f", MaxAbsDiff(lcpu.outputY, zc.outputY)).c_str());
		Assert::IsNotNull(zc.out.lumaBokehFocusConfTex, L"zero-copy luma must export lumaBokehFocusConfTex (no readback hand-off)");
		Assert::AreEqual(2 * lf.cw, zc.out.lumaBokehFocusConfTex->params.w, L"lumaBokehFocusConfTex width = 2 * cellsW");
		Assert::AreEqual(lf.ch, zc.out.lumaBokehFocusConfTex->params.h, L"lumaBokehFocusConfTex height = cellsH");
		const std::vector<double> gConf = ReadConfTex(ctx.gpu, zc.out.lumaBokehFocusConfTex, lf.cw, lf.ch);
		for (size_t c = 0; c < lf.Cells(); ++c)
			Assert::AreEqual(lcpu.bokehFocusConf[c], gConf[c], 1e-6, Msg("luma conf CPU/GPU at cell %.0f", static_cast<double>(c)).c_str());

		LumaGpuRun rb(ctx, lc, lf.in, &p11, true);
		Assert::IsTrue(rb.ok, L"readback luma ProcessFrameGpu failed");
		{
			// CPU-staged readback ProcessFrame (GpuProcessResult): the conf vector.
			TdV2GpuEngine eng(lc);
			const GpuProcessResult gr = eng.ProcessFrame(ctx.gpu, ctx.dispatch, lin, nullptr, nullptr);
			eng.Release(ctx.gpu);
			Assert::IsTrue(gr.succeeded);
			Assert::AreEqual(lf.Cells(), gr.bokehFocusConf.size(), L"GpuProcessResult::bokehFocusConf filled on the readback path");
			for (size_t c = 0; c < lf.Cells(); ++c)
				Assert::AreEqual(lcpu.bokehFocusConf[c], gr.bokehFocusConf[c], 1e-6, L"GpuProcessResult::bokehFocusConf = CPU");
		}

		for (DeliveredChromaFormat d : { DeliveredChromaFormat::Yuv422, DeliveredChromaFormat::Yuv444 })
			for (BokehMode mode : { BokehMode::LowBandCellOnly, BokehMode::LowMidCellOnly })
			{
				const std::string tag = std::string(d == DeliveredChromaFormat::Yuv422 ? "422" : "444") +
					(mode == BokehMode::LowBandCellOnly ? " LowBand" : " LowMid");
				ChromaFixture f(d);
				const Config cc = ChromaCfg(mode);
				ChromaProcessInput cin = f.in;
				cin.lumaBokehFocusConf = &lcpu.bokehFocusConf;
				const ChromaProcessResult cpu = TdV2ChromaEngine(cc).ProcessFrame(cin, nullptr);
				const ChromaProcessResult cpuNo = TdV2ChromaEngine(cc).ProcessFrame(f.in, nullptr);
				TdV2ChromaGpuEngine::LumaHandOffTextures lt;
				lt.bokehFocusConf = zc.out.lumaBokehFocusConfTex;
				const ChromaGpuProcessResult gz = RunChromaGpu(ctx, cc, f.in, nullptr, &lt);
				const double cCb = MaxAbsDiff(cpu.codedDeltaCb, gz.codedDeltaCb), cCr = MaxAbsDiff(cpu.codedDeltaCr, gz.codedDeltaCr);
				const double dCb = MaxAbsDiff(cpu.outputCb, gz.outputCb), dCr = MaxAbsDiff(cpu.outputCr, gz.outputCr);
				Logger::WriteMessage((tag + ": coded |GPU-CPU| " + std::to_string(cCb) + "/" + std::to_string(cCr) + " delivered " +
					std::to_string(dCb) + "/" + std::to_string(dCr) + ", graded-law effect " + std::to_string(MaxAbsDiff(cpu.outputCb, cpuNo.outputCb))).c_str());
				Assert::IsTrue(cCb <= kParityTol && cCr <= kParityTol, (W(tag) + Msg(": coded |GPU-CPU| Cb %.6f Cr %.6f", cCb, cCr)).c_str());
				Assert::IsTrue(dCb <= kParityTol && dCr <= kParityTol, (W(tag) + Msg(": delivered |GPU-CPU| Cb %.6f Cr %.6f", dCb, dCr)).c_str());
				Assert::IsTrue(MaxAbsDiff(cpu.outputCb, cpuNo.outputCb) > 0.05, (W(tag) + L": the graded law is non-vacuous on this fixture").c_str());
				Assert::AreEqual(cpu.guardViolationCells, gz.guardViolationCells, (W(tag) + L": guardViolationCells CPU/GPU").c_str());
				// The CPU vector path on the GPU (uploaded) gives the same result as the zero-copy texture.
				ChromaProcessInput vin = f.in;
				vin.lumaBokehFocusConf = &lcpu.bokehFocusConf;
				const ChromaGpuProcessResult gv = RunChromaGpu(ctx, cc, vin, nullptr, nullptr);
				Assert::IsTrue(MaxAbsDiff(gv.codedDeltaCb, gz.codedDeltaCb) <= 1e-6 && MaxAbsDiff(gv.outputCr, gz.outputCr) <= 1e-6,
					(W(tag) + L": vector and texture hand-offs agree on the GPU").c_str());
			}
	}

	// (c) M5: the focus stand-in feed with a caller focus texture. Derived (< 0) cells: the GPU engages FocusStandInFeed and
	// counts what the CPU counts (readback and zero-copy summary); every cell supplied: nothing engages, count 0.
	BEGIN_TEST_METHOD_ATTRIBUTE(BokehJ_Warp_FeedCountedWithCallerFocusTexture)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BokehJ_Warp_FeedCountedWithCallerFocusTexture)
	{
		using namespace TdV2BokehFixNs;
		WarpContext ctx;
		LumaFixture lf;
		Config on = MakePreset(Preset::Reference, Mode::On);
		on.enableFocusStandInFeed = true;
		// Top row derived (< 0: the feed supplies it), the rest supplied in focus.
		std::vector<double> partial(lf.Cells(), 1.0);
		for (int cx = 0; cx < lf.cw; ++cx)
			partial[static_cast<size_t>(cx)] = -1.0;
		const std::vector<double> all(lf.Cells(), 1.0);

		const std::vector<double>* p11Cases[] = { &partial, &all };
		for (const std::vector<double>* p11 : p11Cases)
		{
			const bool derived = (p11 == &partial);
			FrameProcessInput lin = lf.in;
			lin.p11FocusConfidence = p11;
			StandInRegistry cpuSi;
			const FrameProcessResult cpu = TdV2ReferenceEngine(on).ProcessFrame(lin, &cpuSi);
			Assert::AreEqual(derived, cpuSi.IsActive(StandInKind::FocusStandInFeed), L"CPU engage (fixture control)");
			if (derived)
				Assert::IsTrue(cpu.focusStandInFeedCells > 0, L"CPU: the feed lowers defocused derived cells (fixture control)");
			for (bool readback : { true, false })
			{
				const std::string tag = std::string(derived ? "derived" : "all-supplied") + (readback ? " readback" : " zero-copy");
				StandInRegistry si;
				LumaGpuRun g(ctx, on, lf.in, p11, readback, &si);
				Assert::IsTrue(g.ok, (W(tag) + L": ProcessFrameGpu failed").c_str());
				Assert::IsTrue(MaxAbsDiff(cpu.outputY, g.outputY) <= kParityTol, (W(tag) + Msg(": outputY |GPU-CPU| %.6f", MaxAbsDiff(cpu.outputY, g.outputY))).c_str());
				Assert::AreEqual(derived, si.IsActive(StandInKind::FocusStandInFeed), (W(tag) + L": GPU FocusStandInFeed engaged iff derived cells").c_str());
				Assert::AreEqual(cpu.focusStandInFeedCells, g.out.focusStandInFeedCells, (W(tag) + L": GPU focusStandInFeedCells = CPU").c_str());
				Assert::AreEqual(derived ? static_cast<size_t>(lf.cw) : static_cast<size_t>(0), g.out.focusStandInFeedUsedCells,
					(W(tag) + L": GPU feed-used cells = the derived cells").c_str());
			}
		}
	}

	// (e) L6: chroma LowBandCellOnly on explicit bokeh skips the Layer-4 add-back under the L+M rule (the luma does), runs it
	// with the rule off; CPU and GPU agree. Fixture: the peaks lack the current frame's H detail and a retained-grain prior
	// sets the guard target, so the add-back acts on the sharp cells; the smooth Layer-4 guard (default on) spreads it into
	// the neighbouring bokeh pixels unless the bokeh cells are skipped. (The bokeh cells' own H is held as received under
	// LowBandCellOnly, so their own guard does not fire: the spill is the observable add-back into bokeh.)
	BEGIN_TEST_METHOD_ATTRIBUTE(BokehJ_Warp_LowBandSkipsLayer4OnExplicitBokeh)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(BokehJ_Warp_LowBandSkipsLayer4OnExplicitBokeh)
	{
		using namespace TdV2BokehFixNs;
		WarpContext ctx;
		ChromaFixture f;
		{
			const ThreeBandPlanes bCb = DecomposeActiveBands(f.masterCb, ActiveRect::Full(f.cW, f.cH));
			const ThreeBandPlanes bCr = DecomposeActiveBands(f.masterCr, ActiveRect::Full(f.cW, f.cH));
			for (size_t i = 0; i < f.prevCb.v.size(); ++i)
			{
				f.prevCb.v[i] -= bCb.H.v[i]; f.nextCb.v[i] -= bCb.H.v[i];
				f.prevCr.v[i] -= bCr.H.v[i]; f.nextCr.v[i] -= bCr.H.v[i];
			}
		}
		ChromaProcessInput in = f.in;
		in.explicitDefocusedCells = &f.bokehMask;
		in.retainedGrainVarCb.assign(f.Cells(), 60.0);
		in.retainedGrainVarCr.assign(f.Cells(), 60.0);
		Config rule = ChromaCfg(BokehMode::LowBandCellOnly);       // skipFineBandInBokeh true (default): the L+M rule
		rule.enableSmoothLayer4Guard = true;
		Config noRule = rule;
		noRule.skipFineBandInBokeh = false;
		const ChromaProcessResult cR = TdV2ChromaEngine(rule).ProcessFrame(in, nullptr);
		const ChromaProcessResult cN = TdV2ChromaEngine(noRule).ProcessFrame(in, nullptr);
		const ActiveRect delivBokeh{ 24, 16, 40, 48 };   // 4:2:2 delivered pixels of cells cx 3..4, cy 1..2
		const double inBokeh = (std::max)(MaxAbsDiffRect(cR.outputCb, cN.outputCb, delivBokeh), MaxAbsDiffRect(cR.outputCr, cN.outputCr, delivBokeh));
		Logger::WriteMessage(("L6: bokeh |rule on - rule off| " + std::to_string(inBokeh) + ", guard cells on/off " +
			std::to_string(cR.guardViolationCells) + "/" + std::to_string(cN.guardViolationCells)).c_str());
		Assert::IsTrue(cN.guardViolationCells > 0, L"fixture control: the Layer-4 add-back acts (sharp cells)");
		Assert::IsTrue(inBokeh > 0.05,
			Msg("rule on: the bokeh pixels get no add-back, rule off they do (max |difference| %.4f codes)", inBokeh).c_str());
		// LowMidCellOnly (always skips) and LowBandCellOnly under the rule treat the bokeh pixels' add-back alike.
		Config lm = rule;
		lm.bokehMode = BokehMode::LowMidCellOnly;
		const ChromaProcessResult cLm = TdV2ChromaEngine(lm).ProcessFrame(in, nullptr);
		Logger::WriteMessage(("L6: LowMid guard cells " + std::to_string(cLm.guardViolationCells)).c_str());
		for (const Config* c : { &rule, &noRule })
		{
			const ChromaProcessResult& cpu = (c == &rule) ? cR : cN;
			const ChromaGpuProcessResult g = RunChromaGpu(ctx, *c, in, nullptr, nullptr);
			const std::string tag = (c == &rule) ? "rule on" : "rule off";
			Assert::AreEqual(cpu.guardViolationCells, g.guardViolationCells, (W(tag) + L": guardViolationCells CPU/GPU").c_str());
			const double dc = (std::max)(MaxAbsDiff(cpu.codedDeltaCb, g.codedDeltaCb), MaxAbsDiff(cpu.codedDeltaCr, g.codedDeltaCr));
			const double dd = (std::max)(MaxAbsDiffRect(cpu.outputCb, g.outputCb, delivBokeh), MaxAbsDiffRect(cpu.outputCr, g.outputCr, delivBokeh));
			Assert::IsTrue(dc <= kParityTol && dd <= kParityTol, (W(tag) + Msg(": |GPU-CPU| coded %.6f, delivered in bokeh %.6f", dc, dd)).c_str());
		}
	}
};
}
