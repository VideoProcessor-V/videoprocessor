// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Pass 3 Cross-Model Adversarial Red-Team Test Suite (Carbon High, Rule 8 TEST-ONLY):
// Covers Pass 3A (TD-GPU-OPT-3), Pass 3B (TD-GOP-PEAK-V2), Pass 3C (TD-DPB-CARRY-V2), and s3.5 Continuity Contract
// with mandatory same-input negative controls, zero invented constants, and zero wall-clock flake gates.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <VP-V/tests/support/SharedTestPlCache.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Chroma.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2Pass3RedNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kRefParityTol = 1e-3;
	constexpr double kRtSelfParityTol = 2e-3;

	static bool IsLibplaceboSlowTimingNote(std::string line)
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			line.pop_back();
		static const std::string kSlow = "(slow!)";
		return line.compare(0, 6, "Spent ") == 0
			&& line.find(" ms ") != std::string::npos
			&& line.size() >= kSlow.size()
			&& line.compare(line.size() - kSlow.size(), kSlow.size(), kSlow) == 0;
	}

	struct WarpContext
	{
		std::string capturedLog;
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
		{
			if (priv != nullptr && msg != nullptr && level <= PL_LOG_WARN)
			{
				auto* self = static_cast<WarpContext*>(priv);
				if (self->capturedLog.size() < 65536u)
				{
					self->capturedLog += msg;
					self->capturedLog += "\n";
				}
			}
		}

		WarpContext()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_WARN;
			lp.log_cb = &WarpContext::OnPlLog;
			lp.log_priv = this;
			log = pl_log_create(PL_API_VER, &lp);
			if (log == nullptr)
				return;

			const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (d3d11 == nullptr)
				return;

			gpu = d3d11->gpu;
			if (gpu == nullptr)
				return;

			dispatch = pl_dispatch_create(log, gpu);
		}

		~WarpContext()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (log) pl_log_destroy(&log);
		}

		void AssertReady() const
		{
			Assert::IsNotNull(log, L"pl_log_create failed on WARP");
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
		}

		void AssertCleanLog(const char* context = nullptr) const
		{
			std::string remaining;
			size_t pos = 0;
			while (pos < capturedLog.size())
			{
				size_t nl = capturedLog.find('\n', pos);
				if (nl == std::string::npos)
					nl = capturedLog.size();
				std::string line = capturedLog.substr(pos, nl - pos);
				pos = (nl < capturedLog.size()) ? (nl + 1) : nl;
				if (!line.empty() && !IsLibplaceboSlowTimingNote(line))
				{
					remaining += line;
					remaining += "\n";
				}
			}
			if (!remaining.empty())
			{
				const std::string msg = (context != nullptr ? (std::string(context) + ": ") : std::string())
					+ "libplacebo logged warning/error:\n" + remaining;
				Assert::Fail(std::wstring(msg.begin(), msg.end()).c_str());
			}
		}

		WarpContext(const WarpContext&) = delete;
		WarpContext& operator=(const WarpContext&) = delete;
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu;
		TdV2GpuEngine eng;
		LumaGpuGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
		~LumaGpuGuard() { eng.Release(gpu); }
	};

	struct ChromaGpuGuard
	{
		pl_gpu gpu;
		TdV2ChromaGpuEngine eng;
		ChromaGpuGuard(pl_gpu g, const Config& c) : gpu(g), eng(c) {}
		~ChromaGpuGuard() { eng.Release(gpu); }
	};

	struct LateCarryGuard
	{
		pl_gpu gpu;
		TdV2GpuLateCarryController lc;
		explicit LateCarryGuard(pl_gpu g) : gpu(g) {}
		~LateCarryGuard() { lc.Reset(gpu); }
		LateCarryGuard(const LateCarryGuard&) = delete;
		LateCarryGuard& operator=(const LateCarryGuard&) = delete;
	};

	struct ParamSsboPoolGuard
	{
		pl_gpu gpu;
		VpvGpu::ParamSsboPool pool;
		explicit ParamSsboPoolGuard(pl_gpu g) : gpu(g) {}
		~ParamSsboPoolGuard() { pool.Destroy(gpu); }
		ParamSsboPoolGuard(const ParamSsboPoolGuard&) = delete;
		ParamSsboPoolGuard& operator=(const ParamSsboPoolGuard&) = delete;
	};

	struct ArenaGuard
	{
		VpSkeleton::PlTexBackend backend;
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena;
		explicit ArenaGuard(pl_gpu g) : backend(g), arena(backend) {}
		~ArenaGuard() { arena.Release(); }
	};

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard() = default;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
		TexGuard(TexGuard&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.tex = nullptr; }
		TexGuard& operator=(TexGuard&& o) noexcept
		{
			if (this != &o)
			{
				if (tex && gpu) pl_tex_destroy(gpu, &tex);
				gpu = o.gpu;
				tex = o.tex;
				o.tex = nullptr;
			}
			return *this;
		}
		~TexGuard()
		{
			if (tex && gpu) pl_tex_destroy(gpu, &tex);
		}
	};

	static std::wstring WMsg(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c);
		std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	static double MaxAbsPlaneDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		Assert::IsTrue(a.w == b.w && a.h == b.h && a.v.size() == b.v.size(), L"Plane dimension mismatch");
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	static double RmsPlaneDiff(const TdV2Plane& a, const TdV2Plane& b, int x0, int y0, int x1, int y1)
	{
		double sumSq = 0.0;
		size_t cnt = 0;
		for (int y = y0; y < y1; ++y)
		{
			for (int x = x0; x < x1; ++x)
			{
				const double d = a.at(x, y) - b.at(x, y);
				sumSq += d * d;
				++cnt;
			}
		}
		return cnt > 0 ? std::sqrt(sumSq / static_cast<double>(cnt)) : 0.0;
	}

	static TexGuard UploadR32Tex(pl_gpu gpu, const TdV2Plane& p, bool storable = false, bool readable = true)
	{
		pl_tex_params tp{};
		tp.w = p.w;
		tp.h = p.h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
		tp.sampleable = true;
		tp.storable = storable;
		tp.host_writable = true;
		tp.host_readable = readable;
		TexGuard g(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(g.tex, L"UploadR32Tex create failed");
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i)
			buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params x{};
		x.tex = g.tex;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadR32Tex upload failed");
		return g;
	}

	static void OverwriteR32Tex(pl_gpu gpu, pl_tex t, const TdV2Plane& p)
	{
		Assert::IsTrue(t != nullptr && t->params.w == p.w && t->params.h == p.h);
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i)
			buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"OverwriteR32Tex failed");
	}

	static TexGuard CreateStorableTex(pl_gpu gpu, int w, int h, VpSkeleton::TexFormat fmt, bool readable = true)
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, fmt);
		tp.sampleable = true;
		tp.storable = true;
		tp.host_writable = false;
		tp.host_readable = readable;
		TexGuard g(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(g.tex, L"CreateStorableTex failed");
		return g;
	}

	static TexGuard UploadUvPairTex(pl_gpu gpu, const TdV2Plane& cb, const TdV2Plane& cr)
	{
		Assert::IsTrue(cb.w == cr.w && cb.h == cr.h);
		pl_tex_params tp{};
		tp.w = cb.w;
		tp.h = cb.h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG32F);
		tp.sampleable = true;
		tp.storable = false;
		tp.host_writable = true;
		tp.host_readable = false;
		TexGuard g(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(g.tex, L"UploadUvPairTex create failed");
		std::vector<float> buf(cb.v.size() * 2u);
		for (size_t i = 0; i < cb.v.size(); ++i)
		{
			buf[i * 2u + 0u] = static_cast<float>(cb.v[i]);
			buf[i * 2u + 1u] = static_cast<float>(cr.v[i]);
		}
		pl_tex_transfer_params x{};
		x.tex = g.tex;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadUvPairTex upload failed");
		return g;
	}

	// Upload CPU lumaCellWeights [3][4][cw*ch] into a 3*cw x ch RGBA32F texture matching TdV2GpuEngine's layout.
	static TexGuard UploadLumaCellWeightsTex(
		pl_gpu gpu, int cw, int ch,
		const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& lWeights)
	{
		pl_tex_params tp{};
		tp.w = 3 * cw;
		tp.h = ch;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		tp.sampleable = true;
		tp.storable = false;
		tp.host_writable = true;
		tp.host_readable = false;
		TexGuard g(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(g.tex, L"UploadLumaCellWeightsTex create failed");
		std::vector<float> buf(static_cast<size_t>(3 * cw * ch) * 4u, 0.0f);
		for (int b = 0; b < 3; ++b)
		{
			for (int cy = 0; cy < ch; ++cy)
			{
				for (int cx = 0; cx < cw; ++cx)
				{
					const size_t ci = static_cast<size_t>(cy * cw + cx);
					const size_t dst = static_cast<size_t>(cy * (3 * cw) + b * cw + cx) * 4u;
					buf[dst + 0u] = (ci < lWeights[b][0].size()) ? static_cast<float>(lWeights[b][0][ci]) : 0.0f;
					buf[dst + 1u] = (ci < lWeights[b][1].size()) ? static_cast<float>(lWeights[b][1][ci]) : 0.0f;
					buf[dst + 2u] = (ci < lWeights[b][2].size()) ? static_cast<float>(lWeights[b][2][ci]) : 0.0f;
					buf[dst + 3u] = 0.0f;
				}
			}
		}
		pl_tex_transfer_params x{};
		x.tex = g.tex;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadLumaCellWeightsTex upload failed");
		return g;
	}

	static TdV2Plane DownloadR32Tex(pl_gpu gpu, pl_tex t)
	{
		TdV2Plane p(t->params.w, t->params.h, 0.0);
		std::vector<float> buf(p.v.size(), 0.0f);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_download(gpu, &x), L"DownloadR32Tex failed");
		for (size_t i = 0; i < p.v.size(); ++i)
			p.v[i] = static_cast<double>(buf[i]);
		return p;
	}

	static void DownloadUvRgbaTex(pl_gpu gpu, pl_tex t, TdV2Plane& outCb, TdV2Plane& outCr)
	{
		outCb = TdV2Plane(t->params.w, t->params.h, 0.0);
		outCr = TdV2Plane(t->params.w, t->params.h, 0.0);
		std::vector<float> buf(outCb.v.size() * 4u, 0.0f);
		pl_tex_transfer_params x{};
		x.tex = t;
		x.ptr = buf.data();
		Assert::IsTrue(pl_tex_download(gpu, &x), L"DownloadUvRgbaTex failed");
		for (size_t i = 0; i < outCb.v.size(); ++i)
		{
			outCb.v[i] = static_cast<double>(buf[i * 4u + 0u]);
			outCr.v[i] = static_cast<double>(buf[i * 4u + 1u]);
		}
	}

	static double EvalMasterAt(double X, double Y, int w)
	{
		const double base = 320.0 + 2.4 * X + 1.1 * Y + 70.0 / (1.0 + std::exp(-(X - 0.5 * w) * 0.55));
		const double mid = 34.0 * std::sin(0.42 * X + 0.19 * Y) + 21.0 * std::cos(0.37 * Y - 0.28 * X);
		const double fine = 18.0 * std::sin(1.45 * X - 0.85 * Y) + 14.0 * std::cos(1.62 * Y + 0.73 * X);
		return (std::max)(64.0, (std::min)(960.0, base + mid + fine));
	}

	static TdV2Plane SampleMasterGrid(int w, int h, double shiftX, double shiftY)
	{
		TdV2Plane p(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				p.at(x, y) = EvalMasterAt(static_cast<double>(x) + shiftX, static_cast<double>(y) + shiftY, w);
		return p;
	}

	static TdV2Plane AddUniformDither(const TdV2Plane& src, double step, uint32_t seed)
	{
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> uni(-0.5 * step, 0.5 * step);
		TdV2Plane p = src;
		for (double& v : p.v)
			v = (std::max)(64.0, (std::min)(960.0, v + uni(rng)));
		return p;
	}

	static TdV2Plane DegradeValley(const TdV2Plane& master, double quantStep, uint32_t seed)
	{
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> uni(-0.5 * quantStep, 0.5 * quantStep);
		TdV2Plane p(master.w, master.h, 0.0);
		for (int y = 0; y < master.h; ++y)
		{
			const int ym = (std::max)(0, y - 1);
			const int yp = (std::min)(master.h - 1, y + 1);
			for (int x = 0; x < master.w; ++x)
			{
				const int xm = (std::max)(0, x - 1);
				const int xp = (std::min)(master.w - 1, x + 1);
				const double box = 0.5 * master.at(x, y) +
					0.125 * (master.at(xm, y) + master.at(xp, y) + master.at(x, ym) + master.at(x, yp));
				p.at(x, y) = (std::max)(64.0, (std::min)(960.0, box + uni(rng)));
			}
		}
		return p;
	}

	static void DirectOrthonormalDct8_1D(const double in[8], double out[8])
	{
		const double pi = std::acos(-1.0);
		for (int k = 0; k < 8; ++k)
		{
			const double alpha = (k == 0) ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0);
			double acc = 0.0;
			for (int n = 0; n < 8; ++n)
				acc += in[n] * std::cos(pi * (static_cast<double>(n) + 0.5) * static_cast<double>(k) / 8.0);
			out[k] = alpha * acc;
		}
	}
} // namespace TdV2Pass3RedNs

TEST_CLASS(TdV2Pass3RedTeamTests)
{
public:
	// =========================================================================
	// 1. Pass 3A (TD-GPU-OPT-3): 3-Frame Band Ring Cache — Preset::Reference
	//    Smooth MV 16x16 Step Boundary, 4x4 Catmull-Rom Cubic Half-Pel Parity,
	//    cleanSeq = UINT64_MAX Recycled-Texture Sentinel, Border/MV Flags & LOW-1
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_BandRing_ReferenceCubic_CleanSeqSentinel_BorderAndMvFlagsParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_BandRing_ReferenceCubic_CleanSeqSentinel_BorderAndMvFlagsParity)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		// (A) Smooth MV 16x16 step boundary in Preset::Reference (full-res L/M/H/D3):
		CellMotionField stepMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Object);
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy * cw + cx);
				stepMv.vx[ci] = (cx >= 2) ? 1.5 : 0.0;
				stepMv.vy[ci] = 0.25;
			}
		}

		const TdV2Plane refPeakA = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane refPeakB = SampleMasterGrid(w, h, -0.5, 0.0);
		TdV2Plane alignedMaster(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double gx = (static_cast<double>(x) + 0.5) / static_cast<double>(cellPx) - 0.5;
				const int x0 = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(gx))));
				const int x1 = (std::min)(cw - 1, x0 + 1);
				const double tx = (std::max)(0.0, (std::min)(1.0, gx - static_cast<double>(x0)));
				const double smvX = (1.0 - tx) * stepMv.vx[static_cast<size_t>(x0)] + tx * stepMv.vx[static_cast<size_t>(x1)];
				alignedMaster.at(x, y) = EvalMasterAt(static_cast<double>(x) + smvX, static_cast<double>(y) + 0.25, w);
			}
		}
		const TdV2Plane curValley = DegradeValley(alignedMaster, 10.0, 101u);

		CellMotionField mvNext = stepMv;
		for (size_t i = 0; i < mvNext.vx.size(); ++i)
			mvNext.vx[i] += 0.5;

		Config cfgRefUncached = MakePreset(Preset::Reference, Mode::On);
		cfgRefUncached.enableSmoothWarpVectors = true;
		cfgRefUncached.enableBandRingCache = false;
		Config cfgRefCached = cfgRefUncached;
		cfgRefCached.enableBandRingCache = true;
		Config cfgRefHardStep = cfgRefUncached;
		cfgRefHardStep.enableSmoothWarpVectors = false; // In-test negative control: hard-stepped 16x16 MV seam!

		ArenaGuard agRef(ctx.gpu);
		Assert::IsTrue(agRef.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgRefCached), VpSkeleton::Tier::T2)));

		TexGuard tRefA = UploadR32Tex(ctx.gpu, refPeakA);
		TexGuard tRefB = UploadR32Tex(ctx.gpu, refPeakB);
		TexGuard tCur = UploadR32Tex(ctx.gpu, curValley);
		TexGuard tOutUncached = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutCached = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutHard = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		LumaGpuGuard gUncached(ctx.gpu, cfgRefUncached);
		LumaGpuGuard gCached(ctx.gpu, cfgRefCached);
		LumaGpuGuard gHard(ctx.gpu, cfgRefHardStep);

		auto makeGpuIn = [&](uint64_t seqId) -> GpuFrameInput
		{
			GpuFrameInput gi{};
			gi.seq = seqId;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = tCur.tex;
			gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 10.0;
			gi.prevPeak.cleanTex = tRefA.tex;
			gi.prevPeak.cleanSeq = 10u;
			gi.prevPeak.motion = &stepMv;
			gi.nextPeak.cleanTex = tRefB.tex;
			gi.nextPeak.cleanSeq = 11u;
			gi.nextPeak.motion = &mvNext;
			return gi;
		};

		for (uint64_t seqId = 1u; seqId <= 2u; ++seqId)
		{
			GpuFrameInput gi = makeGpuIn(seqId);
			GpuFrameOutput goU{}, goC{}, goH{};
			goU.outputYTex = tOutUncached.tex;
			goU.readbackCellDiagnostics = true;
			goC.outputYTex = tOutCached.tex;
			goC.readbackCellDiagnostics = true;
			goH.outputYTex = tOutHard.tex;
			goH.readbackCellDiagnostics = true;

			agRef.arena.BeginFrame();
			Assert::IsTrue(gUncached.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goU, &agRef.arena));
			agRef.arena.BeginFrame();
			Assert::IsTrue(gCached.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goC, &agRef.arena));
			agRef.arena.BeginFrame();
			Assert::IsTrue(gHard.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goH, &agRef.arena));

			if (seqId == 2u)
			{
				// C22: Non-zero moving references MUST bypass pre-warp bandRing_ and route through exact warp->decompose!
				Assert::IsTrue(goC.bandRingWarpFallbackRefs >= 2u && goC.bandRingServedRefs == 0u,
					L"C22: Non-zero moving references must route through exact warp->decompose fallback");
				Assert::AreEqual(goU.borderBilinearPixels, goC.borderBilinearPixels, L"Border bilinear flag count must match uncached");
				Assert::AreEqual(static_cast<size_t>(0), goC.guardViolationCells, L"Zero-grain clean-split must have 0 guard violations");
			}
		}

		const TdV2Plane pUncached = DownloadR32Tex(ctx.gpu, tOutUncached.tex);
		const TdV2Plane pCached = DownloadR32Tex(ctx.gpu, tOutCached.tex);
		const TdV2Plane pHard = DownloadR32Tex(ctx.gpu, tOutHard.tex);
		const double seamDiffHardVsSmooth = RmsPlaneDiff(pHard, pUncached, 26, 8, 38, 40);
		Assert::IsTrue(seamDiffHardVsSmooth > 0.25,
			WMsg("Negative control failed: hard-stepped MV seam RMS diff=%.5f too small", seamDiffHardVsSmooth).c_str());
		const double seamRmsCachedVsUncached = RmsPlaneDiff(pCached, pUncached, 26, 8, 38, 40);
		Assert::IsTrue(seamRmsCachedVsUncached <= kRefParityTol,
			WMsg("Pass 3A Reference C22 bandRing smooth MV seam RMS diff=%.6f vs uncached (> 1e-3)", seamRmsCachedVsUncached).c_str());

		// (B) Preset::Reference 4x4 Catmull-Rom cubic parity on half-pel (0.5, 0.5) shift + negative control vs RealTime 2x2 bilinear:
		const CellMotionField halfPelMv = CellMotionField::Uniform(cw, ch, 0.5, 0.5, 0.5, 0.5, RegionMotionClass::Camera);
		const TdV2Plane curHalfMaster = SampleMasterGrid(w, h, 0.5, 0.5);
		const TdV2Plane curHalfVal = DegradeValley(curHalfMaster, 12.0, 202u);
		const TdV2Plane refHalfNext = SampleMasterGrid(w, h, 1.0, 1.0);
		const CellMotionField negHalfMv = CellMotionField::Uniform(cw, ch, -0.5, -0.5, -0.5, -0.5, RegionMotionClass::Camera);

		TexGuard tCurH = UploadR32Tex(ctx.gpu, curHalfVal);
		TexGuard tRefH0 = UploadR32Tex(ctx.gpu, refPeakA);
		TexGuard tRefH1 = UploadR32Tex(ctx.gpu, refHalfNext);
		TexGuard tRefOutU = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tRefOutC = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tBilinOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		Config cfgRefU = MakePreset(Preset::Reference, Mode::On);
		Config cfgRefC = cfgRefU;
		cfgRefC.enableBandRingCache = true;
		Config cfgBilin = MakePreset(Preset::RealTime, Mode::On);
		cfgBilin.enableBandRingCache = false;
		cfgBilin.enableBilinearHardwareWarp = true; // Negative control: RealTime 2x2 bilinear attenuates half-pel H band!

		ArenaGuard agRtBilin(ctx.gpu);
		Assert::IsTrue(agRtBilin.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgBilin), VpSkeleton::Tier::T2)));

		TdV2ReferenceEngine cpuRef(cfgRefU);
		FrameProcessInput cpuIn{};
		cpuIn.seq = 1;
		cpuIn.receivedY = curHalfVal;
		cpuIn.cleanY = curHalfVal;
		cpuIn.hasCleanSplit = true;
		cpuIn.hasStepPrior = true;
		cpuIn.estimatedStepDelta = 12.0;
		cpuIn.prevPeak.cleanPlane = &refPeakA;
		cpuIn.prevPeak.motion = &halfPelMv;
		cpuIn.nextPeak.cleanPlane = &refHalfNext;
		cpuIn.nextPeak.motion = &negHalfMv;
		const FrameProcessResult cpuHalfRes = cpuRef.ProcessFrame(cpuIn);

		LumaGpuGuard gRefU(ctx.gpu, cfgRefU);
		LumaGpuGuard gRefC(ctx.gpu, cfgRefC);
		LumaGpuGuard gBilin(ctx.gpu, cfgBilin);

		GpuFrameInput giH{};
		giH.seq = 1;
		giH.w = w;
		giH.h = h;
		giH.receivedYTex = tCurH.tex;
		giH.cleanYTex = tCurH.tex;
		giH.hasCleanSplit = true;
		giH.hasStepPrior = true;
		giH.estimatedStepDelta = 12.0;
		giH.prevPeak.cleanTex = tRefH0.tex;
		giH.prevPeak.cleanSeq = 20u;
		giH.prevPeak.motion = &halfPelMv;
		giH.nextPeak.cleanTex = tRefH1.tex;
		giH.nextPeak.cleanSeq = 21u;
		giH.nextPeak.motion = &negHalfMv;

		GpuFrameOutput goRU{}, goRC{}, goBL{};
		goRU.outputYTex = tRefOutU.tex;
		goRC.outputYTex = tRefOutC.tex;
		goBL.outputYTex = tBilinOut.tex;

		agRef.arena.BeginFrame();
		Assert::IsTrue(gRefU.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giH, goRU, &agRef.arena));
		agRef.arena.BeginFrame();
		Assert::IsTrue(gRefC.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giH, goRC, &agRef.arena));
		giH.seq = 2;
		agRef.arena.BeginFrame();
		Assert::IsTrue(gRefC.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giH, goRC, &agRef.arena));
		Assert::IsTrue(goRC.bandRingWarpFallbackRefs >= 2u && goRC.bandRingServedRefs == 0u,
			L"C22: Subpixel half-pel references must route through exact warp->decompose");

		agRtBilin.arena.BeginFrame();
		giH.seq = 1;
		Assert::IsTrue(gBilin.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giH, goBL, &agRtBilin.arena));

		const TdV2Plane pRefU = DownloadR32Tex(ctx.gpu, tRefOutU.tex);
		const TdV2Plane pRefC = DownloadR32Tex(ctx.gpu, tRefOutC.tex);
		const TdV2Plane pBilin = DownloadR32Tex(ctx.gpu, tBilinOut.tex);
		const double errCubic = RmsPlaneDiff(pRefC, curHalfMaster, 8, 8, w - 8, h - 8);
		const double errBilin = RmsPlaneDiff(pBilin, curHalfMaster, 8, 8, w - 8, h - 8);
		Assert::IsTrue(errBilin > errCubic + 0.15,
			WMsg("Negative control: 2x2 bilinear err=%.4f should exceed 4x4 Catmull-Rom err=%.4f on half-pel H-band", errBilin, errCubic).c_str());
		const double refRingVsCpuRms = RmsPlaneDiff(pRefC, cpuHalfRes.outputY, 8, 8, w - 8, h - 8);
		Assert::IsTrue(refRingVsCpuRms <= kRefParityTol,
			WMsg("Preset::Reference C22 bandRing Catmull-Rom RMS diff vs CPU=%.6f (> 1e-3)", refRingVsCpuRms).c_str());
		Assert::IsTrue(MaxAbsPlaneDiff(pRefU, cpuHalfRes.outputY) <= kRefParityTol, L"Uncached Reference GPU vs CPU exceeded 1e-3");

		// (C) cleanSeq == kInvalidBandRingSeq (UINT64_MAX) prevents stale aliasing on recycled seq==0 pl_tex!
		LumaGpuGuard gRecycle(ctx.gpu, cfgRefC);
		const TdV2Plane staleShiftedRef = SampleMasterGrid(w, h, 3.0, 2.0);
		TexGuard tPoolSlot = UploadR32Tex(ctx.gpu, staleShiftedRef);
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		{
			// Cache (tPoolSlot.tex, cleanSeq = 0) as a REFERENCE in bandRing_[0]!
			GpuFrameInput gi0{};
			gi0.seq = 10;
			gi0.w = w;
			gi0.h = h;
			gi0.receivedYTex = tRefH0.tex;
			gi0.cleanYTex = tRefH0.tex;
			gi0.hasCleanSplit = true;
			gi0.hasStepPrior = true;
			gi0.estimatedStepDelta = 12.0;
			gi0.prevPeak.cleanTex = tPoolSlot.tex;
			gi0.prevPeak.cleanSeq = 0u; // Cached at seq == 0!
			gi0.prevPeak.motion = &zeroMv;
			GpuFrameOutput go0{};
			go0.outputYTex = tRefOutC.tex;
			agRef.arena.BeginFrame();
			Assert::IsTrue(gRecycle.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi0, go0, &agRef.arena));
			Assert::IsTrue(go0.bandRingMisses >= 1u);
		}
		// Recycle tPoolSlot in-place with unshifted refPeakA (0, 0), and pass default GpuReferenceInput (cleanSeq == UINT64_MAX)!
		OverwriteR32Tex(ctx.gpu, tPoolSlot.tex, refPeakA);
		const TdV2Plane curZeroVal = DegradeValley(refPeakA, 18.0, 303u);
		const TdV2Plane refZeroPartner = AddUniformDither(refPeakA, 2.0, 304u);
		TexGuard tCurZ = UploadR32Tex(ctx.gpu, curZeroVal);
		TexGuard tRefPartner = UploadR32Tex(ctx.gpu, refZeroPartner);
		{
			GpuFrameInput giDefaultSeq{};
			giDefaultSeq.seq = 11;
			giDefaultSeq.w = w;
			giDefaultSeq.h = h;
			giDefaultSeq.receivedYTex = tCurZ.tex;
			giDefaultSeq.cleanYTex = tCurZ.tex;
			giDefaultSeq.hasCleanSplit = true;
			giDefaultSeq.hasStepPrior = true;
			giDefaultSeq.estimatedStepDelta = 18.0;
			giDefaultSeq.prevPeak.cleanTex = tPoolSlot.tex; // Default cleanSeq == kInvalidBandRingSeq!
			giDefaultSeq.prevPeak.motion = &zeroMv;
			giDefaultSeq.nextPeak.cleanTex = tRefPartner.tex; // Also default kInvalidBandRingSeq -> 0 ring evictions!
			giDefaultSeq.nextPeak.motion = &zeroMv;
			Assert::AreEqual(kInvalidBandRingSeq, giDefaultSeq.prevPeak.cleanSeq);

			GpuFrameOutput goDef{}, goFresh{};
			goDef.outputYTex = tRefOutC.tex;
			goFresh.outputYTex = tRefOutU.tex;
			agRef.arena.BeginFrame();
			Assert::IsTrue(gRecycle.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giDefaultSeq, goDef, &agRef.arena));
			agRef.arena.BeginFrame();
			Assert::IsTrue(gRefU.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giDefaultSeq, goFresh, &agRef.arena));

			const TdV2Plane pDef = DownloadR32Tex(ctx.gpu, tRefOutC.tex);
			const TdV2Plane pFresh = DownloadR32Tex(ctx.gpu, tRefOutU.tex);
			Assert::IsTrue(MaxAbsPlaneDiff(pDef, pFresh) <= kRefParityTol,
				L"Default cleanSeq=UINT64_MAX aliased stale seq=0 bandRing_ slot!");

			// Negative control: if cleanSeq WERE 0 on the recycled texture (advancing seq=12 == lastSeq_+1 so ResetCarry
			// does not flush bandRing_; curClean evicts oldest slot 0 [tick=1] leaving slot 1 [tPoolSlot, seq=0, tick=2] intact!),
			// stale shifted (3, 2) bands in bandRing_[1] corrupt output!
			GpuFrameInput giBugAlias = giDefaultSeq;
			giBugAlias.seq = 12;
			giBugAlias.prevPeak.cleanSeq = 0u;
			TexGuard tAliasOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
			GpuFrameOutput goAlias{};
			goAlias.outputYTex = tAliasOut.tex;
			agRef.arena.BeginFrame();
			Assert::IsTrue(gRecycle.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giBugAlias, goAlias, &agRef.arena));
			Assert::IsTrue(goAlias.bandRingHits >= 1u, L"Expected bandRing hit on stale prevPeak (seq=0)");
			const TdV2Plane pAlias = DownloadR32Tex(ctx.gpu, tAliasOut.tex);
			const double aliasMaxDiff = MaxAbsPlaneDiff(pAlias, pFresh);
			Assert::IsTrue(aliasMaxDiff > 2.0,
				WMsg("Negative control: stale cleanSeq=0 reuse maxDiff=%.4f should diverge from fresh reference", aliasMaxDiff).c_str());
		}

		// (D) Non-finite cell MV flag parity:
		CellMotionField nanMv = zeroMv;
		nanMv.vx[5] = std::numeric_limits<double>::quiet_NaN();
		{
			GpuFrameInput giNan{};
			giNan.seq = 5;
			giNan.w = w;
			giNan.h = h;
			giNan.receivedYTex = tCurZ.tex;
			giNan.cleanYTex = tCurZ.tex;
			giNan.hasCleanSplit = true;
			giNan.hasStepPrior = true;
			giNan.estimatedStepDelta = 14.0;
			giNan.prevPeak.cleanTex = tRefH0.tex;
			giNan.prevPeak.cleanSeq = 100u;
			giNan.prevPeak.motion = &nanMv;
			GpuFrameOutput goNanU{}, goNanC{};
			goNanU.outputYTex = tRefOutU.tex;
			goNanU.readbackCellDiagnostics = true;
			goNanC.outputYTex = tRefOutC.tex;
			goNanC.readbackCellDiagnostics = true;
			agRef.arena.BeginFrame();
			Assert::IsTrue(gRefU.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giNan, goNanU, &agRef.arena));
			agRef.arena.BeginFrame();
			Assert::IsTrue(gRefC.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giNan, goNanC, &agRef.arena));
			Assert::IsTrue(goNanC.nonFiniteCells >= 1u && goNanC.nonFiniteCells == goNanU.nonFiniteCells,
				L"Non-finite MV cell count mismatch between bandRing and uncached warp");
		}
		ctx.AssertCleanLog("Pass3A_BandRing_ReferenceCubic_CleanSeqSentinel_BorderAndMvFlagsParity");
	}

	// =========================================================================
	// 2. Pass 3A RED-TEAM BUG PROOF #1 (BLOCKER-A / Reopened BLOCKER-1(a)):
	//    Preset::RealTime Compact Band Ring (kPass1WarpBands + kPass1WarpHalfLD3)
	//    With Smooth MVs Across a 16x16 MV Step Boundary MUST Compile Cleanly
	//    (TD_HALF_W / TD_HALF_H) and Produce Zero M-Band Seam Ghosting!
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_BandRing_RealTimeHalfLD3_SmoothMvStepBoundary_ZeroMBandGhosting)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_BandRing_RealTimeHalfLD3_SmoothMvStepBoundary_ZeroMBandGhosting)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		CellMotionField stepMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Object);
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				const size_t ci = static_cast<size_t>(cy * cw + cx);
				stepMv.vx[ci] = (cx >= 2) ? 1.5 : 0.0;
				stepMv.vy[ci] = 0.25;
			}
		}

		const TdV2Plane refPeakA = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane refPeakB = SampleMasterGrid(w, h, -0.5, 0.0);
		TdV2Plane alignedMaster(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double gx = (static_cast<double>(x) + 0.5) / static_cast<double>(cellPx) - 0.5;
				const int x0 = (std::max)(0, (std::min)(cw - 1, static_cast<int>(std::floor(gx))));
				const int x1 = (std::min)(cw - 1, x0 + 1);
				const double tx = (std::max)(0.0, (std::min)(1.0, gx - static_cast<double>(x0)));
				const double smvX = (1.0 - tx) * stepMv.vx[static_cast<size_t>(x0)] + tx * stepMv.vx[static_cast<size_t>(x1)];
				alignedMaster.at(x, y) = EvalMasterAt(static_cast<double>(x) + smvX, static_cast<double>(y) + 0.25, w);
			}
		}
		const TdV2Plane curValley = DegradeValley(alignedMaster, 10.0, 151u);

		CellMotionField mvNext = stepMv;
		for (size_t i = 0; i < mvNext.vx.size(); ++i)
			mvNext.vx[i] += 0.5;

		ArenaGuard agRt(ctx.gpu);
		Config cfgRtUncached = MakePreset(Preset::RealTime, Mode::On);
		cfgRtUncached.enableSmoothWarpVectors = true;
		cfgRtUncached.enableBandRingCache = false;
		Config cfgRtCached = cfgRtUncached;
		cfgRtCached.enableBandRingCache = true;
		Config cfgRtHardStep = cfgRtUncached;
		cfgRtHardStep.enableSmoothWarpVectors = false;

		Assert::IsTrue(agRt.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgRtCached), VpSkeleton::Tier::T2)));

		TexGuard tRefA = UploadR32Tex(ctx.gpu, refPeakA);
		TexGuard tRefB = UploadR32Tex(ctx.gpu, refPeakB);
		TexGuard tCur = UploadR32Tex(ctx.gpu, curValley);
		TexGuard tOutUncached = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutCached = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutHard = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		LumaGpuGuard gUncached(ctx.gpu, cfgRtUncached);
		LumaGpuGuard gCached(ctx.gpu, cfgRtCached);
		LumaGpuGuard gHard(ctx.gpu, cfgRtHardStep);

		for (uint64_t seqId = 1u; seqId <= 2u; ++seqId)
		{
			GpuFrameInput gi{};
			gi.seq = seqId;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = tCur.tex;
			gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 10.0;
			gi.prevPeak.cleanTex = tRefA.tex;
			gi.prevPeak.cleanSeq = 10u;
			gi.prevPeak.motion = &stepMv;
			gi.nextPeak.cleanTex = tRefB.tex;
			gi.nextPeak.cleanSeq = 11u;
			gi.nextPeak.motion = &mvNext;

			GpuFrameOutput goU{}, goC{}, goH{};
			goU.outputYTex = tOutUncached.tex;
			goC.outputYTex = tOutCached.tex;
			goH.outputYTex = tOutHard.tex;

			agRt.arena.BeginFrame();
			Assert::IsTrue(gUncached.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goU, &agRt.arena),
				L"Uncached RealTime ProcessFrameGpu failed");
			agRt.arena.BeginFrame();
			const bool cachedOk = gCached.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goC, &agRt.arena);
			if (!cachedOk)
			{
				const std::string err = "BLOCKER-A (TdV2Shaders.h:7455 kPass1WarpHalfLD3): RealTime bandRing ProcessFrameGpu failed (" +
					goC.lastError + ")";
				Assert::Fail(std::wstring(err.begin(), err.end()).c_str());
			}
			agRt.arena.BeginFrame();
			Assert::IsTrue(gHard.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goH, &agRt.arena));

			if (seqId == 2u)
			{
				Assert::IsTrue(goC.bandRingWarpFallbackRefs >= 2u && goC.bandRingServedRefs == 0u,
					L"C22: Non-zero moving RealTime refs must route through exact warp->decompose");
			}
		}

		const TdV2Plane pUncached = DownloadR32Tex(ctx.gpu, tOutUncached.tex);
		const TdV2Plane pCached = DownloadR32Tex(ctx.gpu, tOutCached.tex);
		const TdV2Plane pHard = DownloadR32Tex(ctx.gpu, tOutHard.tex);
		const double seamDiffHardVsSmooth = RmsPlaneDiff(pHard, pUncached, 26, 8, 38, 40);
		Assert::IsTrue(seamDiffHardVsSmooth > 0.25,
			WMsg("Negative control failed: RealTime hard-stepped MV seam RMS diff=%.5f too small", seamDiffHardVsSmooth).c_str());
		const double seamRmsCachedVsUncached = RmsPlaneDiff(pCached, pUncached, 26, 8, 38, 40);
		Assert::IsTrue(seamRmsCachedVsUncached <= kRefParityTol,
			WMsg("Pass 3A RealTime C22 bandRing smooth MV seam RMS=%.6f vs uncached (> 1e-3)", seamRmsCachedVsUncached).c_str());
		ctx.AssertCleanLog("Pass3A_BandRing_RealTimeHalfLD3_SmoothMvStepBoundary_ZeroMBandGhosting");
	}

	// =========================================================================
	// 3. Pass 3A RED-TEAM BUG PROOF #2 (BLOCKER-B / Rule 4 Swallowed Shader Fail):
	//    TdV2GpuEngine Export Passes (td_v2_p1_copy_motion_gate, td_v2_p2_copy_weights,
	//    td_v2_p2_copy_diagc) MUST Bind Matching Descriptor Names (src_weights /
	//    dst_weights), Never Swallow Failed Dispatches, and Drive Non-Zero GPU
	//    Chroma Recovery in Preset::RealTime (chromaReuseLumaWeights + Lean Reuse)!
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_LumaToChromaGpuExport_WeightsDiagCMotionGate_NonZeroAndUnSwallowed)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_LumaToChromaGpuExport_WeightsDiagCMotionGate_NonZeroAndUnSwallowed)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const int cW = w / 2, cH = h / 2;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane masterY = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane valY = DegradeValley(masterY, 18.0, 251u);
		const TdV2Plane masterCb = SampleMasterGrid(cW, cH, 0.0, 0.0);
		const TdV2Plane masterCr = SampleMasterGrid(cW, cH, 3.0, 2.0);
		const TdV2Plane valCb = DegradeValley(masterCb, 18.0, 252u);
		const TdV2Plane valCr = DegradeValley(masterCr, 18.0, 253u);

		// Enable BOTH chromaReuseLumaWeights AND Pass 3A enableLeanChromaLumaReuse to exercise all 3 export copy passes!
		Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
		cfgRt.enableBandRingCache = false; // Isolate BLOCKER-B from BLOCKER-A
		cfgRt.chromaReuseLumaWeights = true;
		cfgRt.enableLeanChromaLumaReuse = true;

		Config cfgChStandalone = cfgRt;
		cfgChStandalone.chromaReuseLumaWeights = false;
		cfgChStandalone.enableLeanChromaLumaReuse = false;

		ArenaGuard agL(ctx.gpu), agC(ctx.gpu);
		Assert::IsTrue(agL.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgRt), VpSkeleton::Tier::T2)));
		Assert::IsTrue(agC.arena.Reserve(VpSkeleton::PlanArena(
			TdV2ChromaGpuEngine::ArenaRequestsForConfig(
				ctx.gpu, w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgChStandalone),
			VpSkeleton::Tier::T2)));

		TexGuard tRefY0 = UploadR32Tex(ctx.gpu, AddUniformDither(masterY, 1.0, 260u));
		TexGuard tRefY1 = UploadR32Tex(ctx.gpu, AddUniformDither(masterY, 1.0, 261u));
		TexGuard tCurY = UploadR32Tex(ctx.gpu, valY);
		TexGuard tOutY = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		TexGuard tRefUv0 = UploadUvPairTex(ctx.gpu, AddUniformDither(masterCb, 1.0, 262u), AddUniformDither(masterCr, 1.0, 263u));
		TexGuard tRefUv1 = UploadUvPairTex(ctx.gpu, AddUniformDither(masterCb, 1.0, 264u), AddUniformDither(masterCr, 1.0, 265u));
		TexGuard tCurUv = UploadUvPairTex(ctx.gpu, valCb, valCr);
		TexGuard tCD = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RG32F);
		TexGuard tOutUvReuse = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RGBA32F);
		TexGuard tOutUvStand = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RGBA32F);

		LumaGpuGuard gL(ctx.gpu, cfgRt);
		ChromaGpuGuard gChReuse(ctx.gpu, cfgRt);
		ChromaGpuGuard gChStand(ctx.gpu, cfgChStandalone);

		ctx.capturedLog.clear();
		GpuFrameInput gi{};
		gi.seq = 1;
		gi.w = w;
		gi.h = h;
		gi.receivedYTex = tCurY.tex;
		gi.cleanYTex = tCurY.tex;
		gi.hasCleanSplit = true;
		gi.hasStepPrior = true;
		gi.estimatedStepDelta = 18.0;
		gi.prevPeak.cleanTex = tRefY0.tex;
		gi.prevPeak.motion = &zeroMv;
		gi.nextPeak.cleanTex = tRefY1.tex;
		gi.nextPeak.motion = &zeroMv;

		GpuFrameOutput go{};
		go.outputYTex = tOutY.tex;
		agL.arena.BeginFrame();
		Assert::IsTrue(gL.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &agL.arena));

		// Rule 4 check: Luma ProcessFrameGpu MUST NOT emit any PL_LOG_ERR shader compile errors while returning true!
		ctx.AssertCleanLog("Pass3A_LumaToChromaGpuExport_Luma");

		const RefRole roles[3] = { RefRole::PrevPeak, RefRole::NextPeak, RefRole::PrevPeak2 };
		ChromaGpuInput cgi{};
		cgi.seq = 1;
		cgi.lumaW = w;
		cgi.lumaH = h;
		cgi.receivedTex = tCurUv.tex;
		cgi.cleanUvTex = tCurUv.tex;
		cgi.hasCleanSplit = true;
		cgi.hasStepPrior = true;
		cgi.estimatedStepDelta = 18.0;
		cgi.prevPeak.cleanUvTex = tRefUv0.tex;
		cgi.prevPeak.lumaMotion = &zeroMv;
		cgi.nextPeak.cleanUvTex = tRefUv1.tex;
		cgi.nextPeak.lumaMotion = &zeroMv;

		// Standalone GPU Chroma baseline proves strong chroma recovery on the exact same input:
		ChromaGpuOutput coStand{};
		coStand.outCodedDeltaTex = tCD.tex;
		coStand.outDeliveredUvTex = tOutUvStand.tex;
		agC.arena.BeginFrame();
		Assert::IsTrue(gChStand.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, cgi, coStand, &agC.arena));

		// Now wire Luma's exported GPU textures (the default RealTime production path!):
		cgi.lumaCellWeightsTex = go.lumaCellWeightsTex;
		cgi.lumaCellDiagCTex = go.lumaCellDiagCTex;
		cgi.lumaMotionGateTex = go.lumaMotionGateTex;
		cgi.lumaRefRoles = roles;
		cgi.lumaActiveRefCount = 2;

		ChromaGpuOutput coReuse{};
		coReuse.outCodedDeltaTex = tCD.tex;
		coReuse.outDeliveredUvTex = tOutUvReuse.tex;
		agC.arena.BeginFrame();
		Assert::IsTrue(gChReuse.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, cgi, coReuse, &agC.arena));
		Assert::IsTrue(coReuse.usedLeanLumaReuse && coReuse.reusedLumaMotionGate);

		TdV2Plane standCb, standCr, reuseCb, reuseCr;
		DownloadUvRgbaTex(ctx.gpu, tOutUvStand.tex, standCb, standCr);
		DownloadUvRgbaTex(ctx.gpu, tOutUvReuse.tex, reuseCb, reuseCr);
		const double standDeltaRms = RmsPlaneDiff(standCb, valCb, 2, 2, cW - 2, cH - 2);
		const double reuseDeltaRms = RmsPlaneDiff(reuseCb, valCb, 2, 2, cW - 2, cH - 2);
		Assert::IsTrue(standDeltaRms > 1.0, L"Standalone GPU Chroma baseline must recover > 1.0 RMS");
		Assert::IsTrue(reuseDeltaRms > 0.5 * standDeltaRms,
			WMsg("BLOCKER-B: RealTime GPU Chroma lean reuse output is dead (reuseDeltaRms=%.4f vs standalone=%.4f) because Luma copy shaders failed!",
				reuseDeltaRms, standDeltaRms).c_str());
		ctx.AssertCleanLog("Pass3A_LumaToChromaGpuExport_WeightsDiagCMotionGate_NonZeroAndUnSwallowed");
	}

	// =========================================================================
	// 4. Pass 3A RED-TEAM BUG PROOF #3 (HIGH-A / Reopened BLOCKER-1(c), Rule 4):
	//    Non-Finite (NaN/Inf) Reference Texel in Pre-Warp bandRing_ MUST Set
	//    ref_flags Bit 2/9, Report nonFiniteCells >= 1, Engage NonFiniteClosure,
	//    and Reject Black-Hole Corruption Identically to Uncached Warp!
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_BandRing_NonFiniteRefTexel_MatchesUncachedFlagsAndRejectsCorruption)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_BandRing_NonFiniteRefTexel_MatchesUncachedFlagsAndRejectsCorruption)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		const TdV2Plane master = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane curVal = DegradeValley(master, 16.0, 404u);
		TdV2Plane nanRef = master;
		nanRef.at(24, 24) = std::numeric_limits<double>::quiet_NaN();
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		for (Preset preset : { Preset::Reference, Preset::RealTime })
		{
			Config cfgUncached = MakePreset(preset, Mode::On);
			cfgUncached.enableBandRingCache = false;
			Config cfgCached = cfgUncached;
			cfgCached.enableBandRingCache = true;

			ArenaGuard ag(ctx.gpu);
			Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgCached), VpSkeleton::Tier::T2)));

			TexGuard tCur = UploadR32Tex(ctx.gpu, curVal);
			TexGuard tBadRef = UploadR32Tex(ctx.gpu, nanRef);
			TexGuard tGoodNext = UploadR32Tex(ctx.gpu, master);
			TexGuard tOutU = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
			TexGuard tOutC = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

			LumaGpuGuard gU(ctx.gpu, cfgUncached);
			LumaGpuGuard gC(ctx.gpu, cfgCached);

			GpuFrameInput gi{};
			gi.seq = 1;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = tCur.tex;
			gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 16.0;
			gi.prevPeak.cleanTex = tBadRef.tex;
			gi.prevPeak.cleanSeq = 50u;
			gi.prevPeak.motion = &zeroMv;
			gi.nextPeak.cleanTex = tGoodNext.tex;
			gi.nextPeak.cleanSeq = 51u;
			gi.nextPeak.motion = &zeroMv;

			StandInRegistry regU, regC;
			GpuFrameOutput goU{}, goC{};
			goU.outputYTex = tOutU.tex;
			goU.readbackCellDiagnostics = true;
			goC.outputYTex = tOutC.tex;
			goC.readbackCellDiagnostics = true;

			ag.arena.BeginFrame();
			Assert::IsTrue(gU.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goU, &ag.arena, &regU));
			ag.arena.BeginFrame();
			Assert::IsTrue(gC.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goC, &ag.arena, &regC));

			Assert::IsTrue(goU.nonFiniteCells >= 1u, L"Uncached warp must detect NaN reference texel");
			Assert::IsTrue(regU.IsActive(StandInKind::NonFiniteClosure), L"Uncached warp must engage NonFiniteClosure");

			const TdV2Plane outU = DownloadR32Tex(ctx.gpu, tOutU.tex);
			const TdV2Plane outC = DownloadR32Tex(ctx.gpu, tOutC.tex);
			const double maxDiff = MaxAbsPlaneDiff(outC, outU);

			Assert::IsTrue(goC.nonFiniteCells >= 1u,
				WMsg("HIGH-A BUG (BLOCKER-1c): bandRing_ swallowed NaN ref texel (nonFiniteCells=%0.f vs uncached=%0.f, maxDiff=%.3f)",
					static_cast<double>(goC.nonFiniteCells), static_cast<double>(goU.nonFiniteCells), maxDiff).c_str());
			Assert::IsTrue(regC.IsActive(StandInKind::NonFiniteClosure),
				L"HIGH-A BUG (BLOCKER-1c): bandRing_ failed to engage StandInKind::NonFiniteClosure on NaN ref texel");
			Assert::IsTrue(goC.bandRingServedRefs >= 2u,
				L"Static identity zeroMv refs must still be served directly by bandRing_");
			Assert::IsTrue(maxDiff <= kRefParityTol,
				WMsg("HIGH-A BUG (BLOCKER-1c): bandRing_ diverged from uncached on NaN ref texel (maxDiff=%.6f > 1e-3)", maxDiff).c_str());
		}
		ctx.AssertCleanLog("Pass3A_BandRing_NonFiniteRefTexel_MatchesUncachedFlagsAndRejectsCorruption");
	}

	// =========================================================================
	// 5. Pass 3A (TD-GPU-OPT-3): GPU A2ePriorHistory — Role-Isolated Cap,
	//    Post-Cap Recording, ResetCarry(nullptr), and > 2.0s Fade History Freeze
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_GpuA2ePriorHistory_RoleIsolation_PostCapWrite_ResetCarryNullGpu_AndLongFadeFreeze)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_GpuA2ePriorHistory_RoleIsolation_PostCapWrite_ResetCarryNullGpu_AndLongFadeFreeze)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane master = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane ref0 = DegradeValley(master, 1.0, 500u);
		const TdV2Plane ref1 = DegradeValley(master, 1.0, 501u);
		const TdV2Plane mildPeakCur = DegradeValley(master, 2.0, 502u);
		const TdV2Plane deepValleyCur = DegradeValley(master, 22.0, 503u);

		Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
		cfgRt.sourceHz = 24.0;
		cfgRt.enableA2eEmpiricalPrior = true;
		cfgRt.enableGpuCounterSummary = true;

		ArenaGuard ag(ctx.gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgRt), VpSkeleton::Tier::T2)));

		TexGuard tRef0 = UploadR32Tex(ctx.gpu, ref0);
		TexGuard tRef1 = UploadR32Tex(ctx.gpu, ref1);
		TexGuard tMild = UploadR32Tex(ctx.gpu, mildPeakCur);
		TexGuard tDeep = UploadR32Tex(ctx.gpu, deepValleyCur);
		TexGuard tOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutNeg = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		auto runZeroCopyFrame = [&](TdV2GpuEngine& eng, uint64_t seq, pl_tex curT, QualityPattern::FrameRole role,
		                            bool twoSided, double fadeKeep, pl_tex outT)
		{
			GpuFrameInput gi{};
			gi.seq = seq;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = curT;
			gi.cleanYTex = curT;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = false;
			gi.frameRole = role;
			gi.fadeKeep = fadeKeep;
			gi.prevPeak.cleanTex = tRef0.tex;
			gi.prevPeak.motion = &zeroMv;
			if (twoSided)
			{
				gi.nextPeak.cleanTex = tRef1.tex;
				gi.nextPeak.motion = &zeroMv;
			}
			GpuFrameOutput go{};
			go.outputYTex = outT;
			go.readbackCellDiagnostics = false;
			ag.arena.BeginFrame();
			Assert::IsTrue(eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));
		};

		LumaGpuGuard gRoleIso(ctx.gpu, cfgRt);
		LumaGpuGuard gSameRoleNeg(ctx.gpu, cfgRt);
		TdV2ReferenceEngine cpuRoleIso(cfgRt);

		for (uint64_t s = 1; s <= 4; ++s)
		{
			runZeroCopyFrame(gRoleIso.eng, s, tMild.tex, QualityPattern::FrameRole::Peak, true, 1.0, tOut.tex);
			runZeroCopyFrame(gSameRoleNeg.eng, s, tMild.tex, QualityPattern::FrameRole::Peak, true, 1.0, tOutNeg.tex);
			FrameProcessInput ci{};
			ci.seq = s;
			ci.receivedY = mildPeakCur;
			ci.cleanY = mildPeakCur;
			ci.hasCleanSplit = true;
			ci.hasStepPrior = false;
			ci.frameRole = QualityPattern::FrameRole::Peak;
			ci.prevPeak.cleanPlane = &ref0;
			ci.prevPeak.motion = &zeroMv;
			ci.nextPeak.cleanPlane = &ref1;
			ci.nextPeak.motion = &zeroMv;
			(void)cpuRoleIso.ProcessFrame(ci);
		}

		runZeroCopyFrame(gRoleIso.eng, 5, tDeep.tex, QualityPattern::FrameRole::NonReference, true, 1.0, tOut.tex);
		runZeroCopyFrame(gSameRoleNeg.eng, 5, tDeep.tex, QualityPattern::FrameRole::Peak, true, 1.0, tOutNeg.tex);
		FrameProcessInput ciVal{};
		ciVal.seq = 5;
		ciVal.receivedY = deepValleyCur;
		ciVal.cleanY = deepValleyCur;
		ciVal.hasCleanSplit = true;
		ciVal.hasStepPrior = false;
		ciVal.frameRole = QualityPattern::FrameRole::NonReference;
		ciVal.prevPeak.cleanPlane = &ref0;
		ciVal.prevPeak.motion = &zeroMv;
		ciVal.nextPeak.cleanPlane = &ref1;
		ciVal.nextPeak.motion = &zeroMv;
		const FrameProcessResult cpuValRes = cpuRoleIso.ProcessFrame(ciVal);

		const TdV2Plane pRoleIso = DownloadR32Tex(ctx.gpu, tOut.tex);
		const TdV2Plane pRoleClampedNeg = DownloadR32Tex(ctx.gpu, tOutNeg.tex);
		const double gainIso = RmsPlaneDiff(deepValleyCur, master, 8, 8, w - 8, h - 8) - RmsPlaneDiff(pRoleIso, master, 8, 8, w - 8, h - 8);
		const double gainClampedNeg = RmsPlaneDiff(deepValleyCur, master, 8, 8, w - 8, h - 8) - RmsPlaneDiff(pRoleClampedNeg, master, 8, 8, w - 8, h - 8);
		Assert::IsTrue(gainIso > gainClampedNeg + 0.5,
			WMsg("Role isolation failed: NonReference valley gain=%.4f vs Peak-clamped negative control=%.4f", gainIso, gainClampedNeg).c_str());
		Assert::IsTrue(RmsPlaneDiff(pRoleIso, cpuValRes.outputY, 8, 8, w - 8, h - 8) <= kRefParityTol,
			WMsg("RealTime GPU role-isolated valley diverged from CPU (SC-05 parity): rms=%.6f",
				RmsPlaneDiff(pRoleIso, cpuValRes.outputY, 8, 8, w - 8, h - 8)).c_str());

		LumaGpuGuard gPostCap(ctx.gpu, cfgRt);
		LumaGpuGuard gUncappedRef(ctx.gpu, cfgRt);
		for (uint64_t s = 1; s <= 4; ++s)
			runZeroCopyFrame(gPostCap.eng, s, tMild.tex, QualityPattern::FrameRole::NonReference, true, 1.0, tOut.tex);
		for (uint64_t s = 5; s <= 7; ++s)
			runZeroCopyFrame(gPostCap.eng, s, tDeep.tex, QualityPattern::FrameRole::NonReference, true, 1.0, tOut.tex);
		runZeroCopyFrame(gUncappedRef.eng, 1, tDeep.tex, QualityPattern::FrameRole::NonReference, true, 1.0, tOutNeg.tex);
		const TdV2Plane pCapped3 = DownloadR32Tex(ctx.gpu, tOut.tex);
		const TdV2Plane pUncapped = DownloadR32Tex(ctx.gpu, tOutNeg.tex);
		const double deltaRmsCapped3 = RmsPlaneDiff(pCapped3, deepValleyCur, 8, 8, w - 8, h - 8);
		const double deltaRmsUncapped = RmsPlaneDiff(pUncapped, deepValleyCur, 8, 8, w - 8, h - 8);
		Assert::IsTrue(deltaRmsCapped3 < 0.75 * deltaRmsUncapped,
			WMsg("Post-cap recording failed: 3rd spike deltaRms=%.4f was not capped vs uncapped=%.4f", deltaRmsCapped3, deltaRmsUncapped).c_str());

		gPostCap.eng.ResetCarry(nullptr);
		runZeroCopyFrame(gPostCap.eng, 1, tDeep.tex, QualityPattern::FrameRole::NonReference, true, 1.0, tOut.tex);
		const TdV2Plane pAfterNullReset = DownloadR32Tex(ctx.gpu, tOut.tex);
		Assert::IsTrue(MaxAbsPlaneDiff(pAfterNullReset, pUncapped) <= kRtSelfParityTol,
			L"ResetCarry(nullptr) left stale mild A2e history clamping post-reset frame!");

		LumaGpuGuard gLongFade(ctx.gpu, cfgRt);
		for (uint64_t s = 1; s <= 4; ++s)
			runZeroCopyFrame(gLongFade.eng, s, tDeep.tex, QualityPattern::FrameRole::NonReference, true, 1.0, tOut.tex);
		for (uint64_t s = 5; s <= 64; ++s)
			runZeroCopyFrame(gLongFade.eng, s, tDeep.tex, QualityPattern::FrameRole::NonReference, false, 0.6, tOut.tex);
		LumaGpuGuard gColdOneSided(ctx.gpu, cfgRt);
		runZeroCopyFrame(gColdOneSided.eng, 1, tDeep.tex, QualityPattern::FrameRole::NonReference, false, 0.6, tOutNeg.tex);
		const TdV2Plane pFadeHeld = DownloadR32Tex(ctx.gpu, tOut.tex);
		const TdV2Plane pCold1Lsb = DownloadR32Tex(ctx.gpu, tOutNeg.tex);
		const double deltaHeld = RmsPlaneDiff(pFadeHeld, deepValleyCur, 8, 8, w - 8, h - 8);
		const double deltaCold = RmsPlaneDiff(pCold1Lsb, deepValleyCur, 8, 8, w - 8, h - 8);
		Assert::IsTrue(deltaHeld > deltaCold + 0.5,
			WMsg("Long >2.0s fade expired GPU A2e history: held delta=%.4f vs cold 1-LSB=%.4f", deltaHeld, deltaCold).c_str());
		ctx.AssertCleanLog("Pass3A_GpuA2ePriorHistory_RoleIsolation_PostCapWrite_ResetCarryNullGpu_AndLongFadeFreeze");
	}

	// =========================================================================
	// 6. Pass 3A RED-TEAM BUG PROOF #4 (HIGH-B / Reopened BLOCKER-2(c)):
	//    First Active Frame After Cold Start or Hard Cut MUST Record Into GPU
	//    A2ePriorHistory on Luma & Chroma (1:1 CPU Parity on Frame-2 Hold & Cap)!
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_GpuA2ePriorHistory_FirstPostStartAndPostCutFrameRecorded_1to1CpuParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_GpuA2ePriorHistory_FirstPostStartAndPostCutFrameRecorded_1to1CpuParity)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane master = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane ref0 = DegradeValley(master, 1.0, 600u);
		const TdV2Plane ref1 = DegradeValley(master, 1.0, 601u);
		const TdV2Plane mildVal = DegradeValley(master, 2.0, 602u);
		const TdV2Plane deepVal = DegradeValley(master, 22.0, 603u);

		Config cfgRt = MakePreset(Preset::RealTime, Mode::On);
		cfgRt.sourceHz = 24.0;
		cfgRt.enableA2eEmpiricalPrior = true;

		ArenaGuard ag(ctx.gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgRt), VpSkeleton::Tier::T2)));

		TexGuard tRef0 = UploadR32Tex(ctx.gpu, ref0);
		TexGuard tRef1 = UploadR32Tex(ctx.gpu, ref1);
		TexGuard tMild = UploadR32Tex(ctx.gpu, mildVal);
		TexGuard tDeep = UploadR32Tex(ctx.gpu, deepVal);
		TexGuard tOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		TdV2ReferenceEngine cpuHold(cfgRt);
		LumaGpuGuard gpuHold(ctx.gpu, cfgRt);
		for (int f = 1; f <= 2; ++f)
		{
			const bool twoSided = (f == 1);
			FrameProcessInput ci{};
			ci.seq = static_cast<uint64_t>(f);
			ci.receivedY = deepVal;
			ci.cleanY = deepVal;
			ci.hasCleanSplit = true;
			ci.hasStepPrior = false;
			ci.frameRole = QualityPattern::FrameRole::NonReference;
			ci.prevPeak.cleanPlane = &ref0;
			ci.prevPeak.motion = &zeroMv;
			if (twoSided)
			{
				ci.nextPeak.cleanPlane = &ref1;
				ci.nextPeak.motion = &zeroMv;
			}
			const FrameProcessResult cpuRes = cpuHold.ProcessFrame(ci);

			GpuFrameInput gi{};
			gi.seq = static_cast<uint64_t>(f);
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = tDeep.tex;
			gi.cleanYTex = tDeep.tex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = false;
			gi.frameRole = QualityPattern::FrameRole::NonReference;
			gi.prevPeak.cleanTex = tRef0.tex;
			gi.prevPeak.motion = &zeroMv;
			if (twoSided)
			{
				gi.nextPeak.cleanTex = tRef1.tex;
				gi.nextPeak.motion = &zeroMv;
			}
			GpuFrameOutput go{};
			go.outputYTex = tOut.tex;
			go.readbackCellDiagnostics = false;
			ag.arena.BeginFrame();
			Assert::IsTrue(gpuHold.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));

			if (f == 2)
			{
				const TdV2Plane gpuOut2 = DownloadR32Tex(ctx.gpu, tOut.tex);
				const double cpuDeltaRms = RmsPlaneDiff(cpuRes.outputY, deepVal, 8, 8, w - 8, h - 8);
				const double gpuDeltaRms = RmsPlaneDiff(gpuOut2, deepVal, 8, 8, w - 8, h - 8);
				Assert::IsTrue(cpuRes.empiricalOwnError.heldFromHistory, L"CPU Frame 2 must hold Frame 1 A2e prior");
				Assert::IsTrue(std::fabs(cpuDeltaRms - gpuDeltaRms) <= kRefParityTol,
					WMsg("HIGH-B BUG (BLOCKER-2c): GPU dropped Frame 1 A2e prior or diverged from CPU! Frame-2 K=1 gpuDeltaRms=%.6f vs cpuDeltaRms=%.6f",
						gpuDeltaRms, cpuDeltaRms).c_str());
			}
		}

		TdV2ReferenceEngine cpuCap3(cfgRt);
		LumaGpuGuard gpuCap3(ctx.gpu, cfgRt);
		for (int f = 1; f <= 3; ++f)
		{
			const TdV2Plane& curP = (f < 3) ? mildVal : deepVal;
			pl_tex curT = (f < 3) ? tMild.tex : tDeep.tex;

			FrameProcessInput ci{};
			ci.seq = static_cast<uint64_t>(f);
			ci.receivedY = curP;
			ci.cleanY = curP;
			ci.hasCleanSplit = true;
			ci.hasStepPrior = false;
			ci.frameRole = QualityPattern::FrameRole::NonReference;
			ci.prevPeak.cleanPlane = &ref0;
			ci.prevPeak.motion = &zeroMv;
			ci.nextPeak.cleanPlane = &ref1;
			ci.nextPeak.motion = &zeroMv;
			const FrameProcessResult cpuRes = cpuCap3.ProcessFrame(ci);

			GpuFrameInput gi{};
			gi.seq = static_cast<uint64_t>(f);
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = curT;
			gi.cleanYTex = curT;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = false;
			gi.frameRole = QualityPattern::FrameRole::NonReference;
			gi.prevPeak.cleanTex = tRef0.tex;
			gi.prevPeak.motion = &zeroMv;
			gi.nextPeak.cleanTex = tRef1.tex;
			gi.nextPeak.motion = &zeroMv;
			GpuFrameOutput go{};
			go.outputYTex = tOut.tex;
			go.readbackCellDiagnostics = false;
			ag.arena.BeginFrame();
			Assert::IsTrue(gpuCap3.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));

			if (f == 3)
			{
				const TdV2Plane gpuOut3 = DownloadR32Tex(ctx.gpu, tOut.tex);
				const double rmsVsCpu = RmsPlaneDiff(gpuOut3, cpuRes.outputY, 8, 8, w - 8, h - 8);
				Assert::IsTrue(cpuRes.empiricalOwnError.cappedByHistory, L"CPU Frame 3 must be capped by 2-sample history");
				Assert::IsTrue(rmsVsCpu <= kRefParityTol,
					WMsg("HIGH-B BUG (BLOCKER-2c): GPU Frame 3 uncapped or diverged from CPU! rmsVsCpu=%.6f", rmsVsCpu).c_str());
			}
		}
		ctx.AssertCleanLog("Pass3A_GpuA2ePriorHistory_FirstPostStartAndPostCutFrameRecorded_1to1CpuParity");
	}

	// =========================================================================
	// 7. Pass 3A (TD-GPU-OPT-3): Coverage-Adaptive K (Camera Pan Keeps Coverage
	//    High vs Moving Foreground Object Drops Coverage) + Exact Persistent
	//    VRAM Accounting Parity (MakeVramUserForConfig & Chroma Estimated == Allocated)
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_CoverageAdaptiveK_CameraRelativeObjectSpeed_AndVramAccountingParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_CoverageAdaptiveK_CameraRelativeObjectSpeed_AndVramAccountingParity)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 64, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		const TdV2Plane master = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane curVal = DegradeValley(master, 10.0, 700u);

		Config cfgCov = MakePreset(Preset::RealTime, Mode::On);
		cfgCov.enableCoverageAdaptiveK = true;

		ArenaGuard ag(ctx.gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgCov), VpSkeleton::Tier::T2)));

		CellMotionField camPanMf = CellMotionField::Uniform(cw, ch, 3.5, 0.0, 3.5, 0.0, RegionMotionClass::Camera);
		for (size_t ci = 0; ci < 8u; ++ci)
			camPanMf.cls[ci] = RegionMotionClass::Object;

		CellMotionField fastObjMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		for (size_t ci = 0; ci < 8u; ++ci)
		{
			fastObjMf.cls[ci] = RegionMotionClass::Object;
			fastObjMf.vx[ci] = 3.5;
		}

		TdV2ReferenceEngine cpuCov(cfgCov);
		LumaGpuGuard gpuCov(ctx.gpu, cfgCov);

		FrameProcessInput inPan{};
		inPan.seq = 1;
		inPan.receivedY = curVal;
		inPan.cleanY = curVal;
		inPan.hasCleanSplit = true;
		inPan.hasStepPrior = true;
		inPan.estimatedStepDelta = 10.0;
		inPan.prevPeak.cleanPlane = &master;
		inPan.prevPeak.motion = &camPanMf;
		inPan.nextPeak.cleanPlane = &master;
		inPan.nextPeak.motion = &camPanMf;

		const FrameProcessResult cpuPan = cpuCov.ProcessFrame(inPan);
		ag.arena.BeginFrame();
		const GpuProcessResult gpuPan = gpuCov.eng.ProcessFrame(ctx.gpu, ctx.dispatch, inPan, &ag.arena);
		Assert::IsTrue(gpuPan.succeeded);
		Assert::AreEqual(1.0, cpuPan.activeTileFraction, 1e-9, L"Camera pan must NOT drop activeTileFraction on CPU");
		Assert::AreEqual(1.0, gpuPan.activeTileFraction, 1e-9, L"Camera pan must NOT drop activeTileFraction on GPU");
		Assert::IsTrue(cpuPan.coverageAdaptiveKCapped && gpuPan.coverageAdaptiveKCapped, L"Coverage K=1 cap must engage at 1.0");
		Assert::AreEqual(1, cpuPan.effectiveKCap);
		Assert::AreEqual(1, gpuPan.effectiveKCap);
		Assert::AreEqual(static_cast<size_t>(1), gpuPan.activeRefCount);

		FrameProcessInput inObj = inPan;
		inObj.seq = 2;
		inObj.prevPeak.motion = &fastObjMf;
		inObj.nextPeak.motion = &fastObjMf;
		const FrameProcessResult cpuObj = cpuCov.ProcessFrame(inObj);
		ag.arena.BeginFrame();
		const GpuProcessResult gpuObj = gpuCov.eng.ProcessFrame(ctx.gpu, ctx.dispatch, inObj, &ag.arena);
		Assert::IsTrue(gpuObj.succeeded);
		Assert::AreEqual(0.5, cpuObj.activeTileFraction, 1e-9, L"Fast foreground object must reduce activeTileFraction to 0.50 on CPU");
		Assert::AreEqual(0.5, gpuObj.activeTileFraction, 1e-9, L"Fast foreground object must reduce activeTileFraction to 0.50 on GPU");
		Assert::IsFalse(cpuObj.coverageAdaptiveKCapped || gpuObj.coverageAdaptiveKCapped, L"Hysteresis must exit cap at 0.50 <= 0.625");
		Assert::AreEqual(static_cast<size_t>(2), gpuObj.activeRefCount, L"Both prevPeak and nextPeak must be active when uncapped");

		// Persistent VRAM Accounting Parity:
		// 1) Luma RealTime MakeVramUserForConfig vs AllocatedPersistentLumaVramBytes() (all persistent pools warmed!)
		Config cfgVram = MakePreset(Preset::RealTime, Mode::On);
		cfgVram.enableBandRingCache = false;
		cfgVram.enableAnchoredCarry = true;
		cfgVram.enableDpbDetailBankV2 = true;
		cfgVram.chromaReuseLumaWeights = true;
		cfgVram.enableLeanChromaLumaReuse = true;
		cfgVram.enableTwoFrameSameRoleStatsPool = true;
		cfgVram.enableGpuCounterSummary = true;
		cfgVram.enablePhaseATileEarlyOut = false;

		ArenaGuard agV(ctx.gpu);
		Assert::IsTrue(agV.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgVram), VpSkeleton::Tier::T2)));
		LumaGpuGuard gVram(ctx.gpu, cfgVram);

		TexGuard tSeedAnc = UploadR32Tex(ctx.gpu, AddUniformDither(master, 0.5, 702u));
		TexGuard tF0 = UploadR32Tex(ctx.gpu, master);
		TexGuard tF1 = UploadR32Tex(ctx.gpu, curVal);
		TexGuard tF2 = UploadR32Tex(ctx.gpu, DegradeValley(master, 8.0, 701u));
		TexGuard tOutY = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F, false);
		TexGuard tOutCl = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F, false);
		TexGuard tOutDl = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::RG32F, false);
		const CellMotionField stillMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		std::vector<uint8_t> faceMask(static_cast<size_t>(cw * ch), 0u);
		faceMask[0] = 1u;

		const QualityPattern::FrameRole kRoles[3] = {
			QualityPattern::FrameRole::Peak,
			QualityPattern::FrameRole::Reference,
			QualityPattern::FrameRole::NonReference
		};
		for (int step = 0; step < 5; ++step)
		{
			GpuFrameInput gi{};
			gi.seq = static_cast<uint64_t>(step + 1);
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = (step == 0) ? tSeedAnc.tex : ((step % 2 == 1) ? tF1.tex : tF2.tex);
			gi.cleanYTex = gi.receivedYTex;
			gi.hasCleanSplit = true;
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 8.0;
			gi.frameRole = kRoles[step % 3];
			gi.isConfirmedPeak = (step == 0 || step == 4);
			if (step >= 1)
			{
				gi.prevPeak.cleanTex = tF0.tex;
				gi.prevPeak.motion = &stillMf;
				if (step != 2)
				{
					gi.nextPeak.cleanTex = tF2.tex;
					gi.nextPeak.motion = &stillMf;
				}
				gi.hasAnchorComposedMotion = true;
				gi.anchorComposedMotion = stillMf;
				gi.hasDirectPeakToPeakMotion = true;
				gi.directPeakToPeakMotion = stillMf;
			}
			if (step == 1)
				gi.faceMask = &faceMask;

			GpuFrameOutput go{};
			go.outputYTex = tOutY.tex;
			go.outputCleanTex = tOutCl.tex;
			go.tdDeltaTex = tOutDl.tex;
			go.readbackCellDiagnostics = (step == 1);
			agV.arena.BeginFrame();
			const bool stepOk = gVram.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &agV.arena);
			if (!stepOk)
			{
				const std::string msg = "gVram step failed: " + go.lastError;
				Assert::Fail(std::wstring(msg.begin(), msg.end()).c_str());
			}
		}

		const VpSkeleton::VramUser vUser = TdV2GpuEngine::MakeVramUserForConfig(
			w, h, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, gVram.eng.GetConfig(), false, false);
		Assert::IsTrue(vUser.levels.size() >= 2u, L"MakeVramUserForConfig must expose luma+chroma and luma-only levels");
		const uint64_t estLumaOnly = vUser.levels[1];
		const uint64_t allocLuma = gVram.eng.AllocatedPersistentLumaVramBytes();
		// Allocated persistent luma VRAM must NEVER exceed MakeVramUserForConfig's declared budget;
		// only unused dummySampledTex_ slots (<= 64 B) + async counterSummaryTex_[1] (48 B) stay unallocated when Phase A is off.
		Assert::IsTrue(allocLuma <= estLumaOnly && (estLumaOnly - allocLuma) <= 128u,
			WMsg("Luma persistent VRAM mismatch: alloc=%.0f vs MakeVramUserForConfig=%.0f",
				static_cast<double>(allocLuma), static_cast<double>(estLumaOnly)).c_str());

		// Verify MakeVramUserForConfig accounts for BOTH FP32 (RG32F) and Norm16 (RG16) RealTime kBandRingSlots bandRing_ byte deltas:
		Config cfgRtNoRing = MakePreset(Preset::RealTime, Mode::On);
		cfgRtNoRing.enableBandRingCache = false;
		Config cfgRtFp32Ring = cfgRtNoRing;
		cfgRtFp32Ring.enableBandRingCache = true;
		cfgRtFp32Ring.enableNorm16RealTimeBands = false;
		Config cfgRtNorm16Ring = cfgRtFp32Ring;
		cfgRtNorm16Ring.enableNorm16RealTimeBands = true;
		cfgRtNorm16Ring.sourceBits = 10;

		const uint64_t rtBytesNoRing = TdV2GpuEngine::MakeVramUserForConfig(
			w, h, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, cfgRtNoRing, false, false).levels[1];
		const uint64_t rtBytesFp32Ring = TdV2GpuEngine::MakeVramUserForConfig(
			w, h, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, cfgRtFp32Ring, false, false).levels[1];
		const uint64_t rtBytesNorm16Ring = TdV2GpuEngine::MakeVramUserForConfig(
			w, h, DeliveredChromaFormat::Yuv420, ChromaSubsampling::Yuv420, cfgRtNorm16Ring, false, false).levels[1];

		const uint64_t ringTexels = static_cast<uint64_t>(TdV2GpuEngine::kBandRingSlots) * static_cast<uint64_t>(w * h + (w / 2) * (h / 2));
		Assert::AreEqual(ringTexels * VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG32F),
			rtBytesFp32Ring - rtBytesNoRing,
			L"MakeVramUserForConfig RealTime FP32 bandRing_ byte delta mismatch");
		Assert::AreEqual(ringTexels * VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RG16),
			rtBytesNorm16Ring - rtBytesNoRing,
			L"MakeVramUserForConfig RealTime norm16 bandRing_ byte delta mismatch");

		// 2) Chroma TdV2ChromaGpuEngine::EstimatedPersistentVramBytes == AllocatedPersistentVramBytes() 1:1!
		Config cfgChVram = MakePreset(Preset::RealTime, Mode::On);
		cfgChVram.enableAnchoredCarry = true;
		cfgChVram.enableDpbDetailBankV2 = true;
		cfgChVram.enableNorm16RealTimeBands = true;
		cfgChVram.sourceBits = 10;

		ArenaGuard agCh(ctx.gpu);
		Assert::IsTrue(agCh.arena.Reserve(VpSkeleton::PlanArena(
			TdV2ChromaGpuEngine::ArenaRequestsForConfig(
				ctx.gpu, w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgChVram),
			VpSkeleton::Tier::T2)));
		ChromaGpuGuard gChVram(ctx.gpu, cfgChVram);

		const int cW = w / 2, cH = h / 2;
		const TdV2Plane uvMasterCb = SampleMasterGrid(cW, cH, 0.0, 0.0);
		const TdV2Plane uvMasterCr = SampleMasterGrid(cW, cH, 3.0, 2.0);
		TexGuard tUv0 = UploadUvPairTex(ctx.gpu, uvMasterCb, uvMasterCr);
		TexGuard tUv1 = UploadUvPairTex(ctx.gpu, DegradeValley(uvMasterCb, 8.0, 710u), DegradeValley(uvMasterCr, 8.0, 711u));
		TexGuard tChDelta = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RG32F, false);
		TexGuard tChDelivDelta = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RG32F, false);
		TexGuard tChOutUv = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RGBA32F, false);

		for (int s = 0; s < 2; ++s)
		{
			ChromaGpuInput cgi{};
			cgi.seq = static_cast<uint64_t>(s);
			cgi.lumaW = w;
			cgi.lumaH = h;
			cgi.deliveredFormat = DeliveredChromaFormat::Yuv420;
			cgi.codedSubsampling = ChromaSubsampling::Yuv420;
			cgi.receivedTex = (s == 0) ? tUv0.tex : tUv1.tex;
			cgi.cleanUvTex = cgi.receivedTex;
			cgi.hasCleanSplit = true;
			cgi.hasStepPrior = true;
			cgi.estimatedStepDelta = 8.0;
			cgi.isAnchorFrame = (s == 0);
			if (s == 1)
			{
				cgi.prevPeak.cleanUvTex = tUv0.tex;
				cgi.prevPeak.lumaMotion = &stillMf;
				cgi.nextPeak.cleanUvTex = tUv0.tex;
				cgi.nextPeak.lumaMotion = &stillMf;
			}
			ChromaGpuOutput cgo{};
			cgo.outCodedDeltaTex = tChDelta.tex;
			cgo.outDeliveredDeltaTex = tChDelivDelta.tex;
			cgo.outDeliveredUvTex = tChOutUv.tex;
			cgo.readbackCellDiagnostics = false;
			agCh.arena.BeginFrame();
			Assert::IsTrue(gChVram.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, cgi, cgo, &agCh.arena));
			if (s == 1)
			{
				// SC-06 honest telemetry: ScratchArena now supports TexFormat::RGBA16 UNORM for Chroma MH bands as well as RG16 for L!
				Assert::IsTrue(cgo.usedNorm16ChromaL, L"RealTime Chroma with norm16 must report usedNorm16ChromaL == true");
				Assert::IsTrue(cgo.usedNorm16ChromaMH, L"Arena-backed Chroma with RGBA16 support must report usedNorm16ChromaMH == true");
			}
		}

		const uint64_t estChCore = TdV2ChromaGpuEngine::EstimatedPersistentVramBytes(
			w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgChVram, false, false);
		const uint64_t stagingMotionPrior =
			(3ULL * cw * ch) * (2ULL * VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F)) +
			(1ULL * cw * ch) * VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA32F);
		const uint64_t allocCh = gChVram.eng.AllocatedPersistentVramBytes();
		Assert::AreEqual(estChCore + stagingMotionPrior, allocCh,
			WMsg("Chroma VRAM mismatch: expected=%.0f actual=%.0f",
				static_cast<double>(estChCore + stagingMotionPrior), static_cast<double>(allocCh)).c_str());

		// Also verify private-scratch path (arena == nullptr) genuinely allocates RGBA16 UNORM MH and reports usedNorm16ChromaMH == true:
		{
			ChromaGpuInput cgiPriv{};
			cgiPriv.seq = 2;
			cgiPriv.lumaW = w;
			cgiPriv.lumaH = h;
			cgiPriv.deliveredFormat = DeliveredChromaFormat::Yuv420;
			cgiPriv.codedSubsampling = ChromaSubsampling::Yuv420;
			cgiPriv.receivedTex = tUv1.tex;
			cgiPriv.cleanUvTex = tUv1.tex;
			cgiPriv.hasCleanSplit = true;
			cgiPriv.hasStepPrior = true;
			cgiPriv.estimatedStepDelta = 8.0;
			cgiPriv.prevPeak.cleanUvTex = tUv0.tex;
			cgiPriv.prevPeak.lumaMotion = &stillMf;
			cgiPriv.nextPeak.cleanUvTex = tUv0.tex;
			cgiPriv.nextPeak.lumaMotion = &stillMf;
			ChromaGpuOutput cgoPriv{};
			cgoPriv.outCodedDeltaTex = tChDelta.tex;
			cgoPriv.outDeliveredDeltaTex = tChDelivDelta.tex;
			cgoPriv.outDeliveredUvTex = tChOutUv.tex;
			Assert::IsTrue(gChVram.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, cgiPriv, cgoPriv, nullptr));
			Assert::IsTrue(cgoPriv.usedNorm16ChromaMH, L"Private-scratch RealTime Chroma must report usedNorm16ChromaMH == true");
		}
		ctx.AssertCleanLog("Pass3A_CoverageAdaptiveK_CameraRelativeObjectSpeed_AndVramAccountingParity");
	}

	// =========================================================================
	// 8. Pass 3A RED-TEAM BUG PROOF #5 (BLOCKER-C / FXC X3663 Barrier Reject):
	//    Pass 3A Speedup #4 (enablePhaseATileEarlyOut == true) MUST Compile
	//    td_v2_p2a_cell_stats Cleanly Under FXC cs_5_0 Without Varying-Flow
	//    Return Before barrier() and Match Phase-A-Off Output Within 1e-3!
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_PhaseATileEarlyOut_CompilesCleanlyAndMatchesBaseline)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_PhaseATileEarlyOut_CompilesCleanlyAndMatchesBaseline)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		const TdV2Plane master = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane curVal = DegradeValley(master, 14.0, 750u);
		CellMotionField mixedMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		// Include fast-rejected object cells (earlyNoGate) + active letterbox bar + faceMask cell:
		mixedMf.cls[0] = RegionMotionClass::Object;
		mixedMf.vx[0] = 4.0;
		std::vector<uint8_t> faceMask(static_cast<size_t>(cw * ch), 0u);
		faceMask[1] = 1u;

		Config cfgBase = MakePreset(Preset::RealTime, Mode::On);
		cfgBase.enablePhaseATileEarlyOut = false;
		Config cfgPhaseA = cfgBase;
		cfgPhaseA.enablePhaseATileEarlyOut = true;

		ArenaGuard ag(ctx.gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgPhaseA), VpSkeleton::Tier::T2)));

		TexGuard tCur = UploadR32Tex(ctx.gpu, curVal);
		TexGuard tRef0 = UploadR32Tex(ctx.gpu, AddUniformDither(master, 1.0, 751u));
		TexGuard tRef1 = UploadR32Tex(ctx.gpu, AddUniformDither(master, 1.0, 752u));
		TexGuard tOutBase = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutPhaseA = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		LumaGpuGuard gBase(ctx.gpu, cfgBase);
		LumaGpuGuard gPhaseA(ctx.gpu, cfgPhaseA);

		GpuFrameInput gi{};
		gi.seq = 1;
		gi.w = w;
		gi.h = h;
		gi.activeRect = { 0, 8, w, h - 8 };
		gi.receivedYTex = tCur.tex;
		gi.cleanYTex = tCur.tex;
		gi.hasCleanSplit = true;
		gi.hasStepPrior = true;
		gi.estimatedStepDelta = 14.0;
		gi.faceMask = &faceMask;
		gi.prevPeak.cleanTex = tRef0.tex;
		gi.prevPeak.motion = &mixedMf;
		gi.nextPeak.cleanTex = tRef1.tex;
		gi.nextPeak.motion = &mixedMf;

		GpuFrameOutput goB{}, goA{};
		goB.outputYTex = tOutBase.tex;
		goA.outputYTex = tOutPhaseA.tex;

		ag.arena.BeginFrame();
		Assert::IsTrue(gBase.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goB, &ag.arena));
		ag.arena.BeginFrame();
		const bool phaseAOk = gPhaseA.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, goA, &ag.arena);
		if (!phaseAOk)
		{
			const std::string err = "BLOCKER-C (TdV2Shaders.h:1859-1905 FXC X3663): enablePhaseATileEarlyOut failed (" +
				goA.lastError + ")";
			Assert::Fail(std::wstring(err.begin(), err.end()).c_str());
		}

		const TdV2Plane outB = DownloadR32Tex(ctx.gpu, tOutBase.tex);
		const TdV2Plane outA = DownloadR32Tex(ctx.gpu, tOutPhaseA.tex);
		Assert::IsTrue(MaxAbsPlaneDiff(outA, outB) <= kRtSelfParityTol,
			L"enablePhaseATileEarlyOut must be zero-loss vs baseline RealTime");
		ctx.AssertCleanLog("Pass3A_PhaseATileEarlyOut_CompilesCleanlyAndMatchesBaseline");
	}

	// =========================================================================
	// 8. Pass 3B (TD-GOP-PEAK-V2): 8-pt Loeffler Butterfly DCT Exact Parity vs
	//    Direct Orthonormal DCT-II, 4K Strided Sampling + P10-D6 32px Grain
	//    Grid Mapping, and 10-Bit vs 12-Bit Cadence Lock Invariance
	// =========================================================================
	TEST_METHOD(Pass3B_LoefflerDct8Exactness_4kStridedSampling_And10vs12BitCadenceInvariance)
	{
		using namespace TdV2Pass3RedNs;

		double basisD[8][8] = {};
		for (int i = 0; i < 8; ++i)
		{
			double e[8] = {};
			e[i] = 1.0;
			double fastOut[8] = {}, refOut[8] = {};
			FastOrthonormalDct8_1D(e, fastOut);
			DirectOrthonormalDct8_1D(e, refOut);
			for (int k = 0; k < 8; ++k)
			{
				Assert::AreEqual(refOut[k], fastOut[k], 1e-13, L"Basis impulse DCT-II mismatch");
				basisD[k][i] = fastOut[k];
			}
		}
		for (int r0 = 0; r0 < 8; ++r0)
		{
			for (int r1 = 0; r1 < 8; ++r1)
			{
				double dot = 0.0;
				for (int c = 0; c < 8; ++c)
					dot += basisD[r0][c] * basisD[r1][c];
				Assert::AreEqual(r0 == r1 ? 1.0 : 0.0, dot, 1e-13, L"Loeffler DCT-II rows not orthonormal");
			}
		}

		std::mt19937_64 rng(0x5A17BEEFULL);
		std::normal_distribution<double> norm(0.0, 250.0);
		for (int trial = 0; trial < 256; ++trial)
		{
			double x[8] = {}, yFast[8] = {}, yRef[8] = {};
			double energyTime = 0.0, energyFreq = 0.0;
			for (int i = 0; i < 8; ++i)
			{
				x[i] = norm(rng);
				energyTime += x[i] * x[i];
			}
			FastOrthonormalDct8_1D(x, yFast);
			DirectOrthonormalDct8_1D(x, yRef);
			for (int k = 0; k < 8; ++k)
			{
				Assert::AreEqual(yRef[k], yFast[k], 1e-11, L"Random vector Loeffler vs Direct DCT-II mismatch");
				energyFreq += yFast[k] * yFast[k];
			}
			Assert::AreEqual(energyTime, energyFreq, 1e-9, L"Parseval energy conservation violated");
		}

		constexpr int tileW = 128, tileH = 128;
		std::vector<double> tileCleanCur(tileW * tileH), tileCleanPrev(tileW * tileH), tileCleanNext(tileW * tileH);
		std::vector<double> tileRawCur(tileW * tileH), tileRawPrev(tileW * tileH);
		std::mt19937 gRng1(9001u), gRng2(9002u);
		const double sigmaG = 3.0;
		std::normal_distribution<double> grainDist(0.0, sigmaG);
		for (int y = 0; y < tileH; ++y)
		{
			for (int x = 0; x < tileW; ++x)
			{
				const size_t idx = static_cast<size_t>(y * tileW + x);
				const double cleanPeak = EvalMasterAt(x & 63, y & 63, 64);
				const double cleanVal = 320.0 + 2.4 * (x & 63) + 1.1 * (y & 63) + 12.0 * std::sin(0.42 * x + 0.19 * y);
				tileCleanPrev[idx] = cleanPeak;
				tileCleanNext[idx] = cleanPeak + 4.0;
				tileCleanCur[idx] = cleanVal;
				const double gPrev = grainDist(gRng1);
				const double gFresh = grainDist(gRng2);
				tileRawPrev[idx] = cleanPeak + gPrev;
				tileRawCur[idx] = (y < 64) ? tileRawPrev[idx] : (cleanPeak + gFresh);
			}
		}

		auto tileReplication = [&](int W, int H, std::vector<double>& cCur, std::vector<double>& cPrv,
		                           std::vector<double>& cNxt, std::vector<double>& rCur, std::vector<double>& rPrv)
		{
			const size_t N = static_cast<size_t>(W) * static_cast<size_t>(H);
			cCur.resize(N); cPrv.resize(N); cNxt.resize(N); rCur.resize(N); rPrv.resize(N);
			for (int y = 0; y < H; ++y)
			{
				const int ty = y & (tileH - 1);
				for (int x = 0; x < W; ++x)
				{
					const int tx = x & (tileW - 1);
					const size_t s = static_cast<size_t>(ty * tileW + tx);
					const size_t d = static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x);
					cCur[d] = tileCleanCur[s];
					cPrv[d] = tileCleanPrev[s];
					cNxt[d] = tileCleanNext[s];
					rCur[d] = tileRawCur[s];
					rPrv[d] = tileRawPrev[s];
				}
			}
		};

		std::vector<double> hdCC, hdCP, hdCN, hdRC, hdRP;
		tileReplication(256, 256, hdCC, hdCP, hdCN, hdRC, hdRP);
		std::vector<double> uhdCC, uhdCP, uhdCN, uhdRC, uhdRP;
		tileReplication(3840, 2160, uhdCC, uhdCP, uhdCN, uhdRC, uhdRP);

		ForensicPeakV2Config fCfg;
		fCfg.enableForensicGopPeakV2 = true;
		const int gW4k = (3840 + 31) / 32, gH4k = (2160 + 31) / 32;
		const std::vector<double> p10g32Grid(static_cast<size_t>(gW4k * gH4k), sigmaG * sigmaG);
		StandInRegistry reg4k;

		const ForensicFrameSignals sigHd = ComputeForensicFrameSignals(
			fCfg, hdRC.data(), hdRP.data(), hdCC.data(), hdCP.data(), hdCN.data(),
			256, 256, nullptr, sigmaG * sigmaG, 16, 10);
		const ForensicFrameSignals sig4k = ComputeForensicFrameSignals(
			fCfg, uhdRC.data(), uhdRP.data(), uhdCC.data(), uhdCP.data(), uhdCN.data(),
			3840, 2160, p10g32Grid.data(), sigmaG * sigmaG, 16, 10, nullptr, nullptr, 32, p10g32Grid.size(), &reg4k);

		Assert::IsTrue(sigHd.valid && sig4k.valid, L"Both HD and 4K strided forensic signals must be valid");
		Assert::IsFalse(reg4k.IsActive(StandInKind::GrainPriorOutOfRange), L"32px P10-D6 grain grid at 4K must NOT trigger OOB");
		Assert::AreEqual(0.5, sigHd.skipGrainFreezeFrac, 0.02, L"Expected ~50% grain-frozen cells on HD");
		Assert::AreEqual(sigHd.skipGrainFreezeFrac, sig4k.skipGrainFreezeFrac, 0.05, L"4K strided SKIP freeze fraction drifted from HD");
		Assert::AreEqual(sigHd.acSparsityPi0, sig4k.acSparsityPi0, 0.02, L"4K strided AC sparsity pi_0 drifted from HD");
		Assert::AreEqual(sigHd.compositePeakScore, sig4k.compositePeakScore, 0.03, L"4K strided composite score drifted from HD");

		ForensicGopCadenceLock lock10, lock12;
		lock10.OnHardCut();
		lock12.OnHardCut();
		for (int i = 0; i < 24; ++i)
		{
			const double sc = ((i % 8) == 0) ? 0.5045 : (0.5000 + 0.0001 * static_cast<double>(i % 3));
			bool seed10 = false, seed12 = false;
			lock10.PushUniqueFrame(sc, 10, seed10);
			lock12.PushUniqueFrame(sc, 12, seed12);
			Assert::AreEqual(seed10, seed12, L"Post-cut seed mismatch between 10-bit and 12-bit");
			Assert::AreEqual(lock10.IsLocked(), lock12.IsLocked(), L"Cadence lock state diverged between 10-bit and 12-bit!");
			Assert::AreEqual(lock10.LockedPeriod(), lock12.LockedPeriod(), L"Locked period diverged between 10-bit and 12-bit!");
			Assert::AreEqual(lock10.LockedPhase(), lock12.LockedPhase(), L"Locked phase diverged between 10-bit and 12-bit!");
			Assert::AreEqual(lock10.LockSeparationZ(), lock12.LockSeparationZ(), 1e-12, L"Lock z-score diverged between 10-bit and 12-bit!");
		}
		Assert::IsTrue(lock10.IsLocked() && lock10.LockedPeriod() == 8 && lock10.LockedPhase() == 0,
			L"Expected clean period-8 phase-0 lock on subtle dimensionless scores");
	}

	// =========================================================================
	// 9. Pass 3B (TD-GOP-PEAK-V2): Forensic Blind Peak Detector End-to-End on
	//    Deblocked Grainy Synthetic GOP Stream (4/8/16 Cadence, U7 Cut Seed,
	//    Flash Phase Preservation, Resync Non-Seed) + Naive Negative Control
	// =========================================================================
	TEST_METHOD(Pass3B_ForensicBlindPeakDetector_SyntheticGopStream_WithNaiveNegativeControl)
	{
		using namespace TdV2Pass3RedNs;
		constexpr int w = 96, h = 64, cellPx = kCanonicalBlockPx;
		constexpr int N = 21; // 5 complete mini-GOP intervals of period 4: 6 peaks at 0, 4, 8, 12, 16, 20
		const double sigmaG = 1.2;

		std::vector<TdV2Plane> cleanFrames(N, TdV2Plane(w, h, 0.0));
		std::vector<TdV2Plane> rawFrames(N, TdV2Plane(w, h, 0.0));

		// Synthesize deblocked grainy HEVC stream (the exact Blind_A4_1 failure mode from the Pass 3B design doc):
		//   - Period-16 piecewise-linear triangle wave deblocked across BOTH x%8==0 and y%8==0 boundaries:
		//     g(u) has |g(u)-g(u-1)| == 16.0 on all 7 interior steps and == 2.0 on both 8-px boundaries (u=0, u=8),
		//     so bx << ix and by << iy in 100% of 16x16 cells across ALL 21 frames -> legacy P16 stepMean == 0.0,
		//     pictureScore == 1.0, LowRhythmContrast abstention (0/6 peaks!).
		//   - Inside each aligned 8x8 DCT block, g(x%16) + g(y%16) is separable linear -> 55/63 (87.3%) exact zero AC
		//     coefficients on dead-zoned B-valleys vs dense 2D diagonal fine AC detail on I/P peaks!
		auto deblockedWave16 = [](int c) -> double
		{
			const int u = ((c % 16) + 16) % 16;
			return (u < 8) ? (16.0 * static_cast<double>(u)) : (110.0 - 16.0 * static_cast<double>(u - 8));
		};
		auto evalDeblockedScene = [&](int x, int y, double ph, bool includeFineAc) -> double
		{
			const double deblockedMacro = 260.0 + deblockedWave16(x) + deblockedWave16(y);
			const double fine = includeFineAc
				? (4.5 * std::sin(1.73 * (x + ph) - 1.31 * y) + 3.5 * std::cos(2.07 * y + 1.49 * (x + ph)))
				: 0.0;
			return deblockedMacro + fine;
		};

		for (int pIdx = 0; pIdx < N; pIdx += 4)
		{
			TdV2Plane cp(w, h, 0.0);
			const double phaseShift = 0.35 * static_cast<double>(pIdx);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					cp.at(x, y) = evalDeblockedScene(x, y, phaseShift, /*includeFineAc=*/true);
			cleanFrames[pIdx] = cp;
			std::mt19937 gr(10000u + static_cast<uint32_t>(pIdx));
			std::normal_distribution<double> gd(0.0, sigmaG);
			for (size_t i = 0; i < cp.v.size(); ++i)
				rawFrames[pIdx].v[i] = cp.v[i] + gd(gr);
		}

		for (int t = 0; t < N; ++t)
		{
			if ((t % 4) == 0)
				continue;
			const double phaseShift = 0.35 * static_cast<double>(t);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					cleanFrames[t].at(x, y) = evalDeblockedScene(x, y, phaseShift, /*includeFineAc=*/false);

			std::mt19937 gr(20000u + static_cast<uint32_t>(t));
			std::normal_distribution<double> gd(0.0, sigmaG);
			for (int y = 0; y < h; ++y)
			{
				const bool skipFrozenRow = (y < 48); // Exact 3/4 (48 of 64 = 75%) SKIP-frozen, aligned to 16-px cell boundary!
				for (int x = 0; x < w; ++x)
				{
					rawFrames[t].at(x, y) = skipFrozenRow
						? rawFrames[t - 1].at(x, y)
						: (cleanFrames[t].at(x, y) + gd(gr));
				}
			}
		}

		ForensicPeakV2Config fCfgOn;
		fCfgOn.enableForensicGopPeakV2 = true;
		ForensicPeakV2Config fCfgOff;
		fCfgOff.enableForensicGopPeakV2 = false;

		QualityPattern::FrameRoleDetector detForensic(/*leadFrames=*/2, fCfgOn);
		QualityPattern::FrameRoleDetector detNaiveLegacy(/*leadFrames=*/2, fCfgOff);

		std::vector<FrameRoleDecision> decForensic, decNaive;
		for (int t = 0; t < N; ++t)
		{
			// On hard-cut Frame 0, there is no pre-cut predecessor (prevRaw/prevClean == nullptr), preventing self-diff skip=1.0!
			const double* prevRawPtr = (t > 0) ? rawFrames[t - 1].v.data() : nullptr;
			const double* prevCleanPtr = (t > 0) ? cleanFrames[t - 1].v.data() : nullptr;
			const double* nextCleanPtr = (t + 1 < N) ? cleanFrames[t + 1].v.data() : nullptr;

			const ForensicFrameSignals fSig = ComputeForensicFrameSignals(
				fCfgOn, rawFrames[t].v.data(), prevRawPtr,
				cleanFrames[t].v.data(), prevCleanPtr, nextCleanPtr,
				w, h, nullptr, sigmaG * sigmaG, cellPx, 10);
			Assert::IsTrue(fSig.valid, L"Forensic signals must be valid on grainy stream");

			const TdV2CodingGridStandIn legacyStandIn;
			const CodingGridSummary legacyGrid = legacyStandIn.Measure(
				rawFrames[t].v.data(),
				(t > 0) ? rawFrames[t - 1].v.data() : nullptr,
				(t > 1) ? rawFrames[t - 2].v.data() : nullptr,
				w, h, 10, nullptr);
			FrameRoleEvidence evNaive = EvidenceFromCodingGrid(
				static_cast<uint64_t>(t), legacyGrid, /*cutFlag=*/(t == 0), /*fadeFlag=*/false, 10);

			FrameRoleEvidence evFor = evNaive;
			evFor.forensicPeakScore = fSig.compositePeakScore;
			evFor.hasForensicScore = true;

			const FrameRoleDecision dF = detForensic.PushAndClassify(evFor);
			for (const auto& fl : dF.flushedBeforeCut) if (fl.produced) decForensic.push_back(fl);
			if (dF.produced) decForensic.push_back(dF);

			const FrameRoleDecision dN = detNaiveLegacy.PushAndClassify(evNaive);
			for (const auto& fl : dN.flushedBeforeCut) if (fl.produced) decNaive.push_back(fl);
			if (dN.produced) decNaive.push_back(dN);
		}
		for (const auto& fl : detForensic.FlushEndOfStream()) if (fl.produced) decForensic.push_back(fl);
		for (const auto& fl : detNaiveLegacy.FlushEndOfStream()) if (fl.produced) decNaive.push_back(fl);

		Assert::AreEqual(static_cast<size_t>(N), decForensic.size());
		Assert::AreEqual(static_cast<size_t>(N), decNaive.size());

		int forensicTruePeaks = 0, forensicFalsePeaks = 0;
		int naiveTruePeaks = 0;
		for (int t = 0; t < N; ++t)
		{
			const bool isTruePeak = ((t % 4) == 0);
			const bool fPeak = (decForensic[t].record.role == static_cast<uint8_t>(QualityPattern::FrameRole::Peak));
			const bool nPeak = (decNaive[t].record.role == static_cast<uint8_t>(QualityPattern::FrameRole::Peak));
			if (isTruePeak && fPeak) ++forensicTruePeaks;
			if (!isTruePeak && fPeak) ++forensicFalsePeaks;
			if (isTruePeak && nPeak) ++naiveTruePeaks;
		}
		Assert::AreEqual(0, naiveTruePeaks, L"Negative control: naive 8px detector must find 0/6 peaks on deblocked HEVC");
		Assert::IsTrue(decForensic[0].postCutIFrameSeeded, L"Frame 0 post-cut must be seeded as I-frame Peak");
		Assert::AreEqual(6, forensicTruePeaks, L"Forensic Pass 3B must recall all 6/6 peaks");
		Assert::AreEqual(0, forensicFalsePeaks, L"Forensic Pass 3B must have 0 false valley->Peak promotions");
		Assert::IsTrue(detForensic.CadenceLock().IsLocked() && detForensic.CadenceLock().LockedPeriod() == 4,
			L"Forensic cadence lock must lock onto Mini-GOP period 4");

		ForensicGopCadenceLock lock16;
		lock16.OnHardCut();
		// Push 33 unique frame slots (32 non-flash samples == 2 * P=16 + 1 flash at i=19) so 2*P minimum sample gate is met!
		for (int i = 0; i < 33; ++i)
		{
			if (i == 19)
			{
				lock16.OnFlash();
				continue;
			}
			bool wasSeed = false;
			lock16.PushUniqueFrame(((i % 16) == 0) ? 0.92 : 0.35, 10, wasSeed);
			if (i == 0) Assert::IsTrue(wasSeed);
		}
		Assert::IsTrue(lock16.IsLocked() && lock16.LockedPeriod() == 16 && lock16.LockedPhase() == 0,
			L"Period-16 Mini-GOP cadence lock failed or lost phase across P4 flash");
		Assert::AreEqual(static_cast<uint64_t>(1), lock16.FlashSkipCount());

		lock16.OnResync();
		Assert::IsFalse(lock16.IsLocked(), L"s3.5 OnResync must wipe cadence lock immediately");
		bool resyncSeed = true;
		lock16.PushUniqueFrame(0.40, 10, resyncSeed);
		Assert::IsFalse(resyncSeed, L"s3.5 OnResync MUST NOT blindly seed frame 0 as an I-frame!");
	}

	// =========================================================================
	// 10. Pass 3C (TD-DPB-CARRY-V2): 3-Layer DPB Detail Bank — Layer-1 Coarse
	//     2-vs-1 Voter Outvotes Stale Carry, and Layer-3 Salvi 3x3 Envelope
	//     Clamp Applies Strictly to Carried Ref (Never Clamping Local Peaks!)
	//     Scaled by pixelBoundKappa
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3C_DpbVoter2vs1_AndSalvi3x3EnvelopeClamp_StrictlyCarriedRef_KappaScaling)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3C_DpbVoter2vs1_AndSalvi3x3EnvelopeClamp_StrictlyCarriedRef_KappaScaling)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const double pi = std::acos(-1.0);
		TdV2Plane masterB(w, h, 0.0), masterA(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const double sharedMH = 480.0 + 28.0 * std::sin(0.75 * x + 0.65 * y) + 16.0 * std::cos(1.50 * x - 1.10 * y);
				const double zeroMeanCellWaveL = 65.0 * std::sin(2.0 * pi * (static_cast<double>(x % cellPx) + 0.5) / static_cast<double>(cellPx));
				masterB.at(x, y) = sharedMH;
				masterA.at(x, y) = sharedMH + zeroMeanCellWaveL;
			}
		}
		const TdV2Plane curBVal = DegradeValley(masterB, 8.0, 801u);

		Config cfgVoterOn = MakePreset(Preset::Reference, Mode::On);
		cfgVoterOn.enableAnchoredCarry = true;
		cfgVoterOn.enableDpbDetailBankV2 = true;
		cfgVoterOn.enableDpbAgreementVoter = true;
		cfgVoterOn.enableDpbNeighborhoodEnvelopeClamp = false;
		cfgVoterOn.enablePerCornerHuber = false;
		cfgVoterOn.pixelBoundKappa = 3.0;

		Config cfgVoterOff = cfgVoterOn;
		cfgVoterOff.enableDpbAgreementVoter = false;

		ArenaGuard ag(ctx.gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgVoterOn), VpSkeleton::Tier::T2)));

		auto runDpbSeq = [&](const Config& cfg, FrameProcessResult& outCpu3, GpuProcessResult& outGpu3, StandInRegistry& regCpu)
		{
			TdV2ReferenceEngine cpu(cfg);
			LumaGpuGuard gpu(ctx.gpu, cfg);

			FrameProcessInput f0{};
			f0.seq = 0;
			f0.receivedY = masterA;
			f0.cleanY = masterA;
			f0.hasCleanSplit = true;
			f0.isConfirmedPeak = true;
			(void)cpu.ProcessFrame(f0);
			ag.arena.BeginFrame();
			Assert::IsTrue(gpu.eng.ProcessFrame(ctx.gpu, ctx.dispatch, f0, &ag.arena).succeeded);

			FrameProcessInput f1{};
			f1.seq = 1;
			f1.receivedY = curBVal;
			f1.cleanY = curBVal;
			f1.hasCleanSplit = true;
			f1.hasStepPrior = true;
			f1.estimatedStepDelta = 8.0;
			f1.prevPeak.cleanPlane = &masterB;
			f1.prevPeak.motion = &zeroMv;
			f1.nextPeak.cleanPlane = &masterB;
			f1.nextPeak.motion = &zeroMv;
			(void)cpu.ProcessFrame(f1);
			ag.arena.BeginFrame();
			Assert::IsTrue(gpu.eng.ProcessFrame(ctx.gpu, ctx.dispatch, f1, &ag.arena).succeeded);

			FrameProcessInput f2 = f1;
			f2.seq = 2;
			f2.hasAnchorComposedMotion = true;
			f2.anchorComposedMotion = zeroMv;
			outCpu3 = cpu.ProcessFrame(f2, &regCpu);
			ag.arena.BeginFrame();
			outGpu3 = gpu.eng.ProcessFrame(ctx.gpu, ctx.dispatch, f2, &ag.arena);
			Assert::IsTrue(outGpu3.succeeded);
		};

		FrameProcessResult cpuVoteOn{}, cpuVoteOff{};
		GpuProcessResult gpuVoteOn{}, gpuVoteOff{};
		StandInRegistry regVoteOn, regVoteOff;
		runDpbSeq(cfgVoterOn, cpuVoteOn, gpuVoteOn, regVoteOn);
		runDpbSeq(cfgVoterOff, cpuVoteOff, gpuVoteOff, regVoteOff);

		Assert::IsTrue(cpuVoteOn.anchoredCarryUsed && gpuVoteOn.anchoredCarryUsed, L"DPB anchor must enter refSpecs");
		Assert::IsTrue(cpuVoteOn.voterCarryVetoCells > 0u && gpuVoteOn.voterCarryVetoCells > 0u,
			L"Layer-1 2-vs-1 voter must veto stale DPB carry cells on both CPU and GPU");
		Assert::IsTrue(regVoteOn.IsActive(StandInKind::VoterCarryVetoed), L"VoterCarryVetoed stand-in telemetry must engage");
		Assert::AreEqual(static_cast<size_t>(0), cpuVoteOff.voterCarryVetoCells, L"Negative control must have 0 voter veto cells");
		Assert::IsTrue(MaxAbsPlaneDiff(cpuVoteOn.outputY, gpuVoteOn.outputY) <= kRefParityTol,
			L"Pass 3C Layer-1 voter CPU vs GPU parity exceeded 1e-3");

		Assert::AreEqual(1.0, ComputeCoarse2vs1VoterGate(1.0, 1.0, 2.0), 1e-12);
		Assert::AreEqual(0.0, ComputeCoarse2vs1VoterGate(90.0, 1.0, 2.0), 1e-12);

		// (B) Layer-3 Salvi 3x3 Envelope Clamp Strictly on Carried Ref (NEVER Clamping Local Peaks!) + Kappa Scaling:
		const TdV2Plane flatVal(w, h, 420.0);
		TdV2Plane sharpLocalBase(w, h, 420.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				sharpLocalBase.at(x, y) = 420.0 + 18.0 * (((x + y) & 1) ? 1.0 : -1.0);
		// Independent 1-LSB rounding dither on prevPeak and nextPeak so they are genuinely non-collinear (hasIndependentPartner == true)!
		const TdV2Plane sharpLocalPeak0 = AddUniformDither(sharpLocalBase, 1.0, 820u);
		const TdV2Plane sharpLocalPeak1 = AddUniformDither(sharpLocalBase, 1.0, 821u);

		Config cfgSalviOff = MakePreset(Preset::Reference, Mode::On);
		cfgSalviOff.enableDpbDetailBankV2 = true;
		cfgSalviOff.enableDpbNeighborhoodEnvelopeClamp = false;
		cfgSalviOff.enablePerCornerHuber = false;
		cfgSalviOff.pixelBoundKappa = 3.0;
		Config cfgSalviOn = cfgSalviOff;
		cfgSalviOn.enableDpbNeighborhoodEnvelopeClamp = true;

		FrameProcessInput inLocalOnly{};
		inLocalOnly.seq = 1;
		inLocalOnly.receivedY = flatVal;
		inLocalOnly.cleanY = flatVal;
		inLocalOnly.hasCleanSplit = true;
		inLocalOnly.hasStepPrior = true;
		inLocalOnly.estimatedStepDelta = 36.0; // Matches 36-code peak-to-peak quantization loss of +/-18 H-band checkerboard!
		inLocalOnly.prevPeak.cleanPlane = &sharpLocalPeak0;
		inLocalOnly.prevPeak.motion = &zeroMv;
		inLocalOnly.nextPeak.cleanPlane = &sharpLocalPeak1;
		inLocalOnly.nextPeak.motion = &zeroMv;

		TdV2ReferenceEngine cpuLocalOff(cfgSalviOff), cpuLocalOn(cfgSalviOn);
		LumaGpuGuard gpuLocalOn(ctx.gpu, cfgSalviOn);
		const FrameProcessResult resLocalOff = cpuLocalOff.ProcessFrame(inLocalOnly);
		const FrameProcessResult resLocalOn = cpuLocalOn.ProcessFrame(inLocalOnly);
		ag.arena.BeginFrame();
		const GpuProcessResult resLocalGpuOn = gpuLocalOn.eng.ProcessFrame(ctx.gpu, ctx.dispatch, inLocalOnly, &ag.arena);
		Assert::IsTrue(resLocalGpuOn.succeeded);
		const double localTransferRms = RmsPlaneDiff(resLocalOn.outputY, flatVal, 8, 8, w - 8, h - 8);
		Assert::IsTrue(localTransferRms > 5.0,
			WMsg("Local peaks must transfer strong H-band detail into flat valley (rms=%.4f)", localTransferRms).c_str());
		Assert::IsTrue(MaxAbsPlaneDiff(resLocalOff.outputY, resLocalOn.outputY) <= 1e-12,
			L"Salvi 3x3 envelope clamp MUST NEVER clamp local prevPeak/nextPeak!");
		Assert::IsTrue(MaxAbsPlaneDiff(resLocalOn.outputY, resLocalGpuOn.outputY) <= kRefParityTol,
			L"GPU Salvi 3x3 local-peak non-clamping parity failed");

		// Sub-cell localized 2x2 disocclusion spike (+90 codes at (24..25, 24..25)) inside an otherwise well-matched DPB anchor:
		// Cell-pooled C_kk stays tiny (so cellW[anc] > 0.4), making Layer-3 Salvi 3x3 envelope clamp the sole pixel-level defense!
		const TdV2Plane noisyFlat1 = AddUniformDither(flatVal, 4.0, 810u);
		const TdV2Plane noisyFlat2 = AddUniformDither(flatVal, 4.0, 811u);
		TdV2Plane rogueAnchor = AddUniformDither(flatVal, 1.0, 812u);
		for (int dy = 0; dy < 2; ++dy)
			for (int dx = 0; dx < 2; ++dx)
				rogueAnchor.at(24 + dx, 24 + dy) = 510.0; // +90-code sub-cell disocclusion ghost!

		auto runRogueCarry = [&](bool envClamp, double kappa, FrameProcessResult& cOut, GpuProcessResult& gOut)
		{
			Config c = MakePreset(Preset::Reference, Mode::On);
			c.enableAnchoredCarry = true;
			c.enableDpbDetailBankV2 = true;
			c.enableDpbNeighborhoodEnvelopeClamp = envClamp;
			c.enablePerCornerHuber = false;
			c.enableJointCrossBandBound = false;
			c.pixelBoundKappa = kappa;

			TdV2ReferenceEngine ce(c);
			LumaGpuGuard ge(ctx.gpu, c);

			FrameProcessInput s0{};
			s0.seq = 0;
			s0.receivedY = rogueAnchor;
			s0.cleanY = rogueAnchor;
			s0.hasCleanSplit = true;
			s0.isConfirmedPeak = true;
			(void)ce.ProcessFrame(s0);
			ag.arena.BeginFrame();
			Assert::IsTrue(ge.eng.ProcessFrame(ctx.gpu, ctx.dispatch, s0, &ag.arena).succeeded);

			for (uint64_t seq = 1; seq <= 2; ++seq)
			{
				FrameProcessInput sf{};
				sf.seq = seq;
				sf.receivedY = noisyFlat1;
				sf.cleanY = noisyFlat1;
				sf.hasCleanSplit = true;
				sf.hasStepPrior = true;
				sf.estimatedStepDelta = 6.0;
				sf.prevPeak.cleanPlane = &noisyFlat2;
				sf.prevPeak.motion = &zeroMv;
				if (seq == 2)
				{
					sf.hasAnchorComposedMotion = true;
					sf.anchorComposedMotion = zeroMv;
				}
				cOut = ce.ProcessFrame(sf);
				ag.arena.BeginFrame();
				gOut = ge.eng.ProcessFrame(ctx.gpu, ctx.dispatch, sf, &ag.arena);
				Assert::IsTrue(gOut.succeeded);
			}
		};

		const double q1 = 1.0 * 1.5;
		const double q2 = 2.0 * 1.5;
		const double salviK1 = ClampToSalvi3x3Envelope(465.0, 419.0, 421.0, 420.0, 0.5, q1);
		const double salviK2 = ClampToSalvi3x3Envelope(465.0, 419.0, 421.0, 420.0, 0.5, q2);
		Assert::AreEqual(421.0 + q1, salviK1, 1e-12);
		Assert::IsTrue(salviK2 > salviK1 + 1.0, L"Widening kappa must scale Salvi envelope qFloor proportionally");

		FrameProcessResult cRogueOff{}, cRogueK1{}, cRogueK2{};
		GpuProcessResult gRogueOff{}, gRogueK1{}, gRogueK2{};
		runRogueCarry(false, 2.0, cRogueOff, gRogueOff);
		runRogueCarry(true, 1.0, cRogueK1, gRogueK1);
		runRogueCarry(true, 2.0, cRogueK2, gRogueK2);

		Assert::IsTrue(MaxAbsPlaneDiff(cRogueK1.outputY, gRogueK1.outputY) <= kRefParityTol,
			L"Salvi 3x3 kappa=1.0 CPU vs GPU parity failed");
		Assert::IsTrue(MaxAbsPlaneDiff(cRogueK2.outputY, gRogueK2.outputY) <= kRefParityTol,
			L"Salvi 3x3 kappa=2.0 CPU vs GPU parity failed");
		const double ghostRmsUnclamped = RmsPlaneDiff(cRogueOff.outputY, flatVal, 22, 22, 28, 28);
		const double ghostRmsK1 = RmsPlaneDiff(cRogueK1.outputY, flatVal, 22, 22, 28, 28);
		const double ghostRmsK2 = RmsPlaneDiff(cRogueK2.outputY, flatVal, 22, 22, 28, 28);
		Assert::IsTrue(ghostRmsK1 < ghostRmsUnclamped,
			WMsg("Salvi 3x3 clamp failed to reduce carried rogue H ghost (k1=%.4f vs off=%.4f)", ghostRmsK1, ghostRmsUnclamped).c_str());
		Assert::IsTrue(ghostRmsK2 > ghostRmsK1,
			WMsg("Salvi 3x3 kappa=2.0 (%.4f) must admit wider bound than kappa=1.0 (%.4f)", ghostRmsK2, ghostRmsK1).c_str());
		ctx.AssertCleanLog("Pass3C_DpbVoter2vs1_AndSalvi3x3EnvelopeClamp_StrictlyCarriedRef_KappaScaling");
	}

	// =========================================================================
	// 11. Pass 3C & s3.5 Contract: Post-Cut Frame 0 I-Frame Seeding on BOTH Luma
	//     AND GPU Chroma (Both Coded cW x cH AND Delivered dW x dH cleanUvTex!)
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3C_Section35_PostCutFrame0Seeding_LumaAndGpuChroma_BothCodedAndDeliveredCleanUv)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3C_Section35_PostCutFrame0Seeding_LumaAndGpuChroma_BothCodedAndDeliveredCleanUv)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const int cW = w / 2, cH = h / 2;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane shotAY(w, h, 200.0);
		const TdV2Plane shotBY = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane shotBSoftPeak = DegradeValley(shotBY, 16.0, 900u);
		const TdV2Plane shotBVal = DegradeValley(shotBY, 18.0, 901u);

		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableAnchoredCarry = true;
		cfg.enableDpbDetailBankV2 = true;

		ArenaGuard agLuma(ctx.gpu);
		Assert::IsTrue(agLuma.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));

		TdV2ReferenceEngine cpuLuma(cfg);
		LumaGpuGuard gpuLuma(ctx.gpu, cfg);

		{
			FrameProcessInput f0{};
			f0.seq = 0;
			f0.receivedY = shotAY;
			f0.cleanY = shotAY;
			f0.hasCleanSplit = true;
			f0.isConfirmedPeak = true;
			(void)cpuLuma.ProcessFrame(f0);
			agLuma.arena.BeginFrame();
			Assert::IsTrue(gpuLuma.eng.ProcessFrame(ctx.gpu, ctx.dispatch, f0, &agLuma.arena).succeeded);
		}
		{
			FrameProcessInput fCutSeed{};
			fCutSeed.seq = 1;
			fCutSeed.receivedY = shotBY;
			fCutSeed.cleanY = shotBY;
			fCutSeed.hasCleanSplit = true;
			fCutSeed.isCutOrSpanInvalid = true;
			fCutSeed.isConfirmedPeak = true;
			fCutSeed.prevPeak.cleanPlane = &shotAY;
			fCutSeed.prevPeak.motion = &zeroMv;

			const FrameProcessResult cCut = cpuLuma.ProcessFrame(fCutSeed);
			agLuma.arena.BeginFrame();
			const GpuProcessResult gCut = gpuLuma.eng.ProcessFrame(ctx.gpu, ctx.dispatch, fCutSeed, &agLuma.arena);
			Assert::IsTrue(gCut.succeeded);
			Assert::IsTrue(cCut.carryReset && gCut.carryReset, L"Hard cut must flush Shot A bank");
			Assert::AreEqual(static_cast<size_t>(0), cCut.activeRefCount, L"Zero cross-cut reference reach on cut frame");
			Assert::IsTrue(cpuLuma.HasAnchor() && cpuLuma.AnchorAgeFrames() == 1,
				L"Post-cut Frame 0 I-frame MUST seed Luma DPB bank immediately!");
			Assert::IsTrue(MaxAbsPlaneDiff(cCut.outputY, shotBY) == 0.0 && MaxAbsPlaneDiff(gCut.outputY, shotBY) == 0.0,
				L"Cut frame output must be exact Shot B I-frame with zero Shot A bleed");
		}
		for (uint64_t s = 2; s <= 3; ++s)
		{
			FrameProcessInput fs{};
			fs.seq = s;
			fs.receivedY = shotBVal;
			fs.cleanY = shotBVal;
			fs.hasCleanSplit = true;
			fs.hasStepPrior = true;
			fs.estimatedStepDelta = 18.0;
			fs.prevPeak.cleanPlane = &shotBSoftPeak;
			fs.prevPeak.motion = &zeroMv;
			fs.nextPeak.cleanPlane = &shotBSoftPeak;
			fs.nextPeak.motion = &zeroMv;
			if (s == 3)
			{
				fs.hasAnchorComposedMotion = true;
				fs.anchorComposedMotion = zeroMv;
			}
			const FrameProcessResult cRes = cpuLuma.ProcessFrame(fs);
			agLuma.arena.BeginFrame();
			const GpuProcessResult gRes = gpuLuma.eng.ProcessFrame(ctx.gpu, ctx.dispatch, fs, &agLuma.arena);
			Assert::IsTrue(gRes.succeeded);
			if (s == 3)
			{
				Assert::IsTrue(cRes.anchoredCarryUsed && gRes.anchoredCarryUsed,
					L"Post-cut seeded Luma DPB anchor was NOT available on Shot B valley!");
				Assert::IsTrue(MaxAbsPlaneDiff(cRes.outputY, gRes.outputY) <= kRefParityTol,
					L"Post-cut seeded Luma DPB CPU vs GPU parity failed");
			}
		}

		const TdV2Plane shotACbCoded(cW, cH, 400.0), shotACrCoded(cW, cH, 600.0);
		const TdV2Plane shotBCbDeliv = SampleMasterGrid(w, h, 2.0, 1.0);
		const TdV2Plane shotBCrDeliv = SampleMasterGrid(w, h, 5.0, 3.0);
		const TdV2Plane shotBCbCoded = ReduceToCodedGrid(
			shotBCbDeliv, w, h, DeliveredChromaFormat::Yuv444, ChromaSubsampling::Yuv420, SitingSpec::Left(), ActiveRect::Full(w, h));
		const TdV2Plane shotBCrCoded = ReduceToCodedGrid(
			shotBCrDeliv, w, h, DeliveredChromaFormat::Yuv444, ChromaSubsampling::Yuv420, SitingSpec::Left(), ActiveRect::Full(w, h));
		const TdV2Plane shotBValCbDeliv = DegradeValley(shotBCbDeliv, 14.0, 910u);
		const TdV2Plane shotBValCrDeliv = DegradeValley(shotBCrDeliv, 14.0, 911u);
		const TdV2Plane shotBSoftCbDeliv = DegradeValley(shotBCbDeliv, 12.0, 912u);
		const TdV2Plane shotBSoftCrDeliv = DegradeValley(shotBCrDeliv, 12.0, 913u);

		for (bool useDeliveredDimCleanUv : { false, true })
		{
			ArenaGuard agCh(ctx.gpu);
			Assert::IsTrue(agCh.arena.Reserve(VpSkeleton::PlanArena(
				TdV2ChromaGpuEngine::ArenaRequestsForConfig(
					ctx.gpu, w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv444, cfg),
				VpSkeleton::Tier::T2)));
			ChromaGpuGuard gpuCh(ctx.gpu, cfg);

			TexGuard tShotADeliv = UploadUvPairTex(ctx.gpu, TdV2Plane(w, h, 400.0), TdV2Plane(w, h, 600.0));
			TexGuard tShotACoded = UploadUvPairTex(ctx.gpu, shotACbCoded, shotACrCoded);
			TexGuard tShotBDeliv = UploadUvPairTex(ctx.gpu, shotBCbDeliv, shotBCrDeliv);
			TexGuard tShotBCoded = UploadUvPairTex(ctx.gpu, shotBCbCoded, shotBCrCoded);
			TexGuard tShotBSoft = UploadUvPairTex(ctx.gpu, shotBSoftCbDeliv, shotBSoftCrDeliv);
			TexGuard tShotBVal = UploadUvPairTex(ctx.gpu, shotBValCbDeliv, shotBValCrDeliv);
			TexGuard tCodedDelta = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RG32F);
			TexGuard tDelivOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::RGBA32F);

			{
				ChromaGpuInput ci0{};
				ci0.seq = 0;
				ci0.lumaW = w;
				ci0.lumaH = h;
				ci0.deliveredFormat = DeliveredChromaFormat::Yuv444;
				ci0.codedSubsampling = ChromaSubsampling::Yuv420;
				ci0.receivedTex = tShotADeliv.tex;
				ci0.cleanUvTex = useDeliveredDimCleanUv ? tShotADeliv.tex : tShotACoded.tex;
				ci0.hasCleanSplit = true;
				ci0.isAnchorFrame = true;
				ChromaGpuOutput co0{};
				co0.outCodedDeltaTex = tCodedDelta.tex;
				co0.outDeliveredUvTex = tDelivOut.tex;
				agCh.arena.BeginFrame();
				Assert::IsTrue(gpuCh.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, ci0, co0, &agCh.arena));
				Assert::IsTrue(gpuCh.eng.HasChromaAnchor());
			}
			{
				ChromaGpuInput ciCut{};
				ciCut.seq = 1;
				ciCut.lumaW = w;
				ciCut.lumaH = h;
				ciCut.deliveredFormat = DeliveredChromaFormat::Yuv444;
				ciCut.codedSubsampling = ChromaSubsampling::Yuv420;
				ciCut.receivedTex = tShotBDeliv.tex;
				ciCut.cleanUvTex = useDeliveredDimCleanUv ? tShotBDeliv.tex : tShotBCoded.tex;
				ciCut.hasCleanSplit = true;
				ciCut.isCutOrSpanInvalid = true;
				ciCut.isAnchorFrame = true;
				ChromaGpuOutput coCut{};
				coCut.outCodedDeltaTex = tCodedDelta.tex;
				coCut.outDeliveredUvTex = tDelivOut.tex;
				agCh.arena.BeginFrame();
				Assert::IsTrue(gpuCh.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, ciCut, coCut, &agCh.arena));
				Assert::IsTrue(coCut.anchorReset, L"GPU Chroma cut must report anchorReset");
				Assert::IsTrue(gpuCh.eng.HasChromaAnchor() && gpuCh.eng.ChromaAnchorAge() == 1,
					useDeliveredDimCleanUv
						? L"HIGH-2: GPU Chroma failed to seed post-cut Frame 0 with dW x dH delivered cleanUvTex!"
						: L"HIGH-2: GPU Chroma failed to seed post-cut Frame 0 with cW x cH coded cleanUvTex!");
			}

			ChromaGpuInput ci2{};
			ci2.seq = 2;
			ci2.lumaW = w;
			ci2.lumaH = h;
			ci2.deliveredFormat = DeliveredChromaFormat::Yuv444;
			ci2.codedSubsampling = ChromaSubsampling::Yuv420;
			ci2.receivedTex = tShotBVal.tex;
			ci2.cleanUvTex = useDeliveredDimCleanUv ? tShotBVal.tex : nullptr;
			ci2.hasCleanSplit = useDeliveredDimCleanUv;
			ci2.hasStepPrior = true;
			ci2.estimatedStepDelta = 14.0;
			ci2.prevPeak.cleanUvTex = tShotBSoft.tex;
			ci2.prevPeak.lumaMotion = &zeroMv;
			ci2.nextPeak.cleanUvTex = tShotBSoft.tex;
			ci2.nextPeak.lumaMotion = &zeroMv;
			ci2.hasAnchorMotion = true;
			ci2.anchorLumaMotion = &zeroMv;

			ChromaGpuOutput co2{};
			co2.outCodedDeltaTex = tCodedDelta.tex;
			co2.outDeliveredUvTex = tDelivOut.tex;
			agCh.arena.BeginFrame();
			Assert::IsTrue(gpuCh.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, ci2, co2, &agCh.arena));
			Assert::AreEqual(static_cast<size_t>(3), co2.activeRefCount,
				L"Post-cut seeded GPU chroma anchor must participate as 3rd reference on Shot B valley!");

			TdV2Plane outCb, outCr;
			DownloadUvRgbaTex(ctx.gpu, tDelivOut.tex, outCb, outCr);
			const double errBefore = RmsPlaneDiff(shotBValCbDeliv, shotBCbDeliv, 8, 8, w - 8, h - 8);
			const double errAfter = RmsPlaneDiff(outCb, shotBCbDeliv, 8, 8, w - 8, h - 8);
			Assert::IsTrue(errAfter < errBefore,
				WMsg("Post-cut GPU Chroma anchor failed to improve Shot B Cb (after=%.4f vs before=%.4f)", errAfter, errBefore).c_str());
		}
		ctx.AssertCleanLog("Pass3C_Section35_PostCutFrame0Seeding_LumaAndGpuChroma_BothCodedAndDeliveredCleanUv");
	}

	// =========================================================================
	// 12. Pass 3C & s3.5 Contract: fadeKeep Post-Normalizer Leaves Local Peaks
	//     & Layer-4 Grain Add-Back Untouched, Tapers Luma/GPU-Chroma Carry
	//     Linearly (Zero fadeKeep^2 on GPU), and 3:2 Pulldown Repeat Protects Carry
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3C_Section35_FadeKeepPostNormalizer_NoLayer4GrainCorruption_AndPulldownRepeat)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3C_Section35_FadeKeepPostNormalizer_NoLayer4GrainCorruption_AndPulldownRepeat)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const int cW = w / 2, cH = h / 2;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane masterCb = SampleMasterGrid(cW, cH, 0.0, 0.0);
		const TdV2Plane masterCr = SampleMasterGrid(cW, cH, 4.0, 2.0);
		const TdV2Plane cleanValCb = DegradeValley(masterCb, 18.0, 1001u);
		const TdV2Plane cleanValCr = DegradeValley(masterCr, 18.0, 1002u);

		TdV2Plane recValCb = cleanValCb, recValCr = cleanValCr;
		TdV2Plane leakyCleanCb = cleanValCb, leakyCleanCr = cleanValCr;
		std::mt19937 gRng(1003u);
		std::normal_distribution<double> gDist(0.0, 4.5);
		for (size_t i = 0; i < recValCb.v.size(); ++i)
		{
			const double gCb = gDist(gRng);
			const double gCr = gDist(gRng);
			recValCb.v[i] = cleanValCb.v[i] + gCb;
			recValCr.v[i] = cleanValCr.v[i] + gCr;
			leakyCleanCb.v[i] = cleanValCb.v[i] + 0.55 * gCb;
			leakyCleanCr.v[i] = cleanValCr.v[i] + 0.55 * gCr;
		}

		// (A) HIGH-1 s3.5 Chroma Fade Contract (chromaReuseLumaWeights == false, enableDpbDetailBankV2 == true):
		Config cfgDpbCh = MakePreset(Preset::Reference, Mode::On);
		cfgDpbCh.enableDpbDetailBankV2 = true;
		cfgDpbCh.chromaReuseLumaWeights = false;
		Config cfgLegacyFadeNeg = cfgDpbCh;
		cfgLegacyFadeNeg.enableDpbDetailBankV2 = false;

		ArenaGuard agCh(ctx.gpu);
		Assert::IsTrue(agCh.arena.Reserve(VpSkeleton::PlanArena(
			TdV2ChromaGpuEngine::ArenaRequestsForConfig(
				ctx.gpu, w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfgDpbCh),
			VpSkeleton::Tier::T2)));

		auto makeLocalChIn = [&](double fk) -> ChromaProcessInput
		{
			ChromaProcessInput ci{};
			ci.seq = 1;
			ci.lumaW = w;
			ci.lumaH = h;
			ci.deliveredFormat = DeliveredChromaFormat::Yuv420;
			ci.codedSubsampling = ChromaSubsampling::Yuv420;
			ci.receivedCb = recValCb;
			ci.receivedCr = recValCr;
			ci.cleanCb = leakyCleanCb;
			ci.cleanCr = leakyCleanCr;
			ci.hasCleanSplit = true;
			ci.retainedGrainVarCb.assign(static_cast<size_t>(cw * ch), 6.0);
			ci.retainedGrainVarCr.assign(static_cast<size_t>(cw * ch), 6.0);
			ci.hasStepPrior = true;
			ci.estimatedStepDelta = 18.0;
			ci.fadeKeep = fk;
			ci.prevPeak.cleanCb = &masterCb;
			ci.prevPeak.cleanCr = &masterCr;
			ci.prevPeak.lumaMotion = &zeroMv;
			ci.nextPeak.cleanCb = &masterCb;
			ci.nextPeak.cleanCr = &masterCr;
			ci.nextPeak.lumaMotion = &zeroMv;
			return ci;
		};

		TdV2ChromaEngine cpuCh10(cfgDpbCh), cpuCh025(cfgDpbCh), cpuChLegacy025(cfgLegacyFadeNeg);
		ChromaGpuGuard gpuCh10(ctx.gpu, cfgDpbCh), gpuCh025(ctx.gpu, cfgDpbCh);

		const ChromaProcessResult cRes10 = cpuCh10.ProcessFrame(makeLocalChIn(1.0));
		const ChromaProcessResult cRes025 = cpuCh025.ProcessFrame(makeLocalChIn(0.25));
		const ChromaProcessResult cResLegNeg = cpuChLegacy025.ProcessFrame(makeLocalChIn(0.25));

		agCh.arena.BeginFrame();
		const ChromaGpuProcessResult gRes10 = gpuCh10.eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, makeLocalChIn(1.0), &agCh.arena);
		agCh.arena.BeginFrame();
		const ChromaGpuProcessResult gRes025 = gpuCh025.eng.ProcessChromaPlanes(ctx.gpu, ctx.dispatch, makeLocalChIn(0.25), &agCh.arena);
		Assert::IsTrue(gRes10.succeeded && gRes025.succeeded);

		const double legDeltaRms = RmsPlaneDiff(cResLegNeg.outputCb, recValCb, 2, 2, cW - 2, cH - 2);
		const double dpbDeltaRms10 = RmsPlaneDiff(cRes10.outputCb, recValCb, 2, 2, cW - 2, cH - 2);
		const double dpbDeltaRms025 = RmsPlaneDiff(cRes025.outputCb, recValCb, 2, 2, cW - 2, cH - 2);
		Assert::IsTrue(legDeltaRms < 0.35 * dpbDeltaRms10, L"Negative control: legacy post-guard fadeKeep must scale local delta by 0.25");
		Assert::IsTrue(MaxAbsPlaneDiff(cRes10.outputCb, cRes025.outputCb) <= 1e-12,
			L"HIGH-1: s3.5 fadeKeep must NOT attenuate local chroma peaks or Layer-4 grain add-back on CPU!");
		Assert::IsTrue(MaxAbsPlaneDiff(gRes10.outputCb, gRes025.outputCb) <= kRefParityTol,
			L"HIGH-1: s3.5 fadeKeep must NOT attenuate local chroma peaks or Layer-4 grain add-back on GPU!");
		Assert::IsTrue(MaxAbsPlaneDiff(cRes025.outputCb, gRes025.outputCb) <= 2e-3,
			L"HIGH-1: CPU vs GPU Chroma parity failed under s3.5 fadeKeep=0.25");
		Assert::AreEqual(dpbDeltaRms10, dpbDeltaRms025, 1e-12);

		// (B) Post-normalizer linear fadeKeep taper on DPB anchoredCarry (Luma + GPU Chroma reuse-luma via uploaded weights):
		const TdV2Plane masterY = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane valY = DegradeValley(masterY, 22.0, 1004u);
		Config cfgAncFade = MakePreset(Preset::Reference, Mode::On);
		cfgAncFade.enableAnchoredCarry = true;
		cfgAncFade.enableDpbDetailBankV2 = true;
		cfgAncFade.enableDpbNeighborhoodEnvelopeClamp = false;
		cfgAncFade.enablePerCornerHuber = false;
		cfgAncFade.enableJointCrossBandBound = false;
		cfgAncFade.chromaReuseLumaWeights = true;
		cfgAncFade.pixelBoundKappa = 4.0;

		ArenaGuard agL(ctx.gpu);
		Assert::IsTrue(agL.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfgAncFade), VpSkeleton::Tier::T2)));

		auto runGpuAncFade = [&](double fk, double& outLumaRms, double& outGpuChReuseRms)
		{
			TdV2ReferenceEngine cL(cfgAncFade);
			ChromaGpuGuard gC(ctx.gpu, cfgAncFade);

			TexGuard tAnchorUv = UploadUvPairTex(ctx.gpu, masterCb, masterCr);
			TexGuard tValUv = UploadUvPairTex(ctx.gpu, cleanValCb, cleanValCr);
			TexGuard tCD = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RG32F);
			TexGuard tDUv = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RGBA32F);

			{
				FrameProcessInput f0{};
				f0.seq = 0; f0.receivedY = masterY; f0.cleanY = masterY;
				f0.hasCleanSplit = true; f0.isConfirmedPeak = true;
				(void)cL.ProcessFrame(f0);

				ChromaGpuInput s0{};
				s0.seq = 0; s0.lumaW = w; s0.lumaH = h;
				s0.receivedTex = tAnchorUv.tex; s0.cleanUvTex = tAnchorUv.tex;
				s0.hasCleanSplit = true; s0.isAnchorFrame = true;
				ChromaGpuOutput o0{}; o0.outCodedDeltaTex = tCD.tex; o0.outDeliveredUvTex = tDUv.tex;
				agCh.arena.BeginFrame();
				Assert::IsTrue(gC.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, s0, o0, &agCh.arena));
			}
			{
				FrameProcessInput f1{};
				f1.seq = 1; f1.receivedY = valY; f1.cleanY = valY; f1.hasCleanSplit = true;
				(void)cL.ProcessFrame(f1);

				ChromaGpuInput s1{};
				s1.seq = 1; s1.lumaW = w; s1.lumaH = h;
				s1.receivedTex = tValUv.tex; s1.cleanUvTex = tValUv.tex;
				s1.hasCleanSplit = true;
				ChromaGpuOutput o1{}; o1.outCodedDeltaTex = tCD.tex; o1.outDeliveredUvTex = tDUv.tex;
				agCh.arena.BeginFrame();
				Assert::IsTrue(gC.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, s1, o1, &agCh.arena));
			}

			FrameProcessInput f2{};
			f2.seq = 2; f2.receivedY = valY; f2.cleanY = valY;
			f2.hasCleanSplit = true; f2.hasStepPrior = true; f2.estimatedStepDelta = 22.0;
			f2.fadeKeep = fk; f2.hasAnchorComposedMotion = true; f2.anchorComposedMotion = zeroMv;
			const FrameProcessResult lRes = cL.ProcessFrame(f2);
			outLumaRms = RmsPlaneDiff(lRes.outputY, valY, 8, 8, w - 8, h - 8);

			TexGuard tLw = UploadLumaCellWeightsTex(ctx.gpu, cw, ch, lRes.lumaCellWeights);
			RefRole roles[4] = { RefRole::PrevPeak2, RefRole::NextPeak, RefRole::PrevPeak, RefRole::Carry };
			ChromaGpuInput s2{};
			s2.seq = 2; s2.lumaW = w; s2.lumaH = h;
			s2.receivedTex = tValUv.tex; s2.cleanUvTex = tValUv.tex;
			s2.hasCleanSplit = true; s2.hasStepPrior = true; s2.estimatedStepDelta = 22.0;
			s2.fadeKeep = fk; s2.hasAnchorMotion = true; s2.anchorLumaMotion = &zeroMv;
			s2.lumaCellWeightsTex = tLw.tex;
			s2.lumaRefRoles = roles; s2.lumaActiveRefCount = 1;
			ChromaGpuOutput o2{}; o2.outCodedDeltaTex = tCD.tex; o2.outDeliveredUvTex = tDUv.tex;
			agCh.arena.BeginFrame();
			Assert::IsTrue(gC.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, s2, o2, &agCh.arena));

			TdV2Plane gCb, gCr;
			DownloadUvRgbaTex(ctx.gpu, tDUv.tex, gCb, gCr);
			outGpuChReuseRms = RmsPlaneDiff(gCb, cleanValCb, 2, 2, cW - 2, cH - 2);
		};

		double luma10 = 0.0, chGpu10 = 0.0;
		double luma04 = 0.0, chGpu04 = 0.0;
		runGpuAncFade(1.0, luma10, chGpu10);
		runGpuAncFade(0.4, luma04, chGpu04);
		Assert::IsTrue(luma10 > 0.5 && chGpu10 > 0.2,
			WMsg("Baseline fk=1.0 DPB carry delta too small: luma10=%.4f chGpu10=%.4f", luma10, chGpu10).c_str());
		Assert::AreEqual(0.4, luma04 / luma10, 0.04, L"Luma DPB carry fadeKeep post-normalizer ratio must be 0.40");
		Assert::AreEqual(0.4, chGpu04 / chGpu10, 0.04, L"GPU Chroma reuse-luma fadeKeep ratio must be 0.40 (not 0.16 fk^2!)");

		// (C) MEDIUM-1 & s3.5 3:2 Pulldown Repeat:
		Config cfgPd = MakePreset(Preset::Reference, Mode::On);
		cfgPd.enableCarryForward = true;
		cfgPd.enableAnchoredCarry = true;
		cfgPd.enableDpbDetailBankV2 = true;
		cfgPd.sourceHz = 24.0;

		TdV2ReferenceEngine cpuPd(cfgPd), cpuPdNeg(cfgPd);
		LumaGpuGuard gpuPd(ctx.gpu, cfgPd);

		FrameProcessInput pd0{};
		pd0.seq = 0;
		pd0.receivedY = masterY;
		pd0.cleanY = masterY;
		pd0.hasCleanSplit = true;
		pd0.isConfirmedPeak = true;
		(void)cpuPd.ProcessFrame(pd0);
		(void)cpuPdNeg.ProcessFrame(pd0);
		agL.arena.BeginFrame();
		Assert::IsTrue(gpuPd.eng.ProcessFrame(ctx.gpu, ctx.dispatch, pd0, &agL.arena).succeeded);
		Assert::AreEqual(1, cpuPd.AnchorAgeFrames());

		const TdV2Plane corruptRepeat(w, h, 350.0);
		FrameProcessInput pd1{};
		pd1.seq = 1;
		pd1.receivedY = corruptRepeat;
		pd1.cleanY = corruptRepeat;
		pd1.hasCleanSplit = true;
		pd1.isPulldownRepeat = true;
		const FrameProcessResult cPd1 = cpuPd.ProcessFrame(pd1);
		agL.arena.BeginFrame();
		const GpuProcessResult gPd1 = gpuPd.eng.ProcessFrame(ctx.gpu, ctx.dispatch, pd1, &agL.arena);
		Assert::IsTrue(cPd1.pulldownRepeatSkipped && gPd1.pulldownRepeatSkipped);
		Assert::AreEqual(1, cpuPd.AnchorAgeFrames(), L"3:2 pulldown repeat must NOT increment AnchorAgeFrames!");

		FrameProcessInput pd1Neg = pd1;
		pd1Neg.isPulldownRepeat = false;
		(void)cpuPdNeg.ProcessFrame(pd1Neg);

		Config cfgCarryOnly = cfgPd;
		cfgCarryOnly.enableAnchoredCarry = false;
		cpuPd.SetConfig(cfgCarryOnly);
		cpuPdNeg.SetConfig(cfgCarryOnly);
		gpuPd.eng.SetConfig(cfgCarryOnly);

		FrameProcessInput pd2{};
		pd2.seq = 2;
		pd2.receivedY = valY;
		pd2.cleanY = valY;
		pd2.hasCleanSplit = true;
		pd2.hasStepPrior = true;
		pd2.estimatedStepDelta = 22.0;
		pd2.hasCarryMotion = true;
		pd2.carryMotion = zeroMv;
		const FrameProcessResult cPd2 = cpuPd.ProcessFrame(pd2);
		const FrameProcessResult cPd2Neg = cpuPdNeg.ProcessFrame(pd2);
		agL.arena.BeginFrame();
		const GpuProcessResult gPd2 = gpuPd.eng.ProcessFrame(ctx.gpu, ctx.dispatch, pd2, &agL.arena);
		Assert::IsTrue(gPd2.succeeded && cPd2.carryUsed && gPd2.carryUsed);

		const double errProt = RmsPlaneDiff(cPd2.outputY, masterY, 8, 8, w - 8, h - 8);
		const double errNeg = RmsPlaneDiff(cPd2Neg.outputY, masterY, 8, 8, w - 8, h - 8);
		Assert::IsTrue(errNeg > errProt + 1.0,
			WMsg("Negative control: non-repeat zero-ref overwrite should degrade carry (errNeg=%.4f vs errProt=%.4f)", errNeg, errProt).c_str());
		Assert::IsTrue(MaxAbsPlaneDiff(cPd2.outputY, gPd2.outputY) <= kRefParityTol,
			L"MEDIUM-1: GPU carryCleanTex_ was overwritten on zero-ref pulldown repeat or lost CPU parity!");

		A2ePriorHistory histPd;
		EmpiricalOwnErrorPrior cand{};
		cand.valid = true;
		for (int b = 0; b < 3; ++b)
			for (int c = 0; c < 2; ++c) { cand.U[b][c] = 12.0; cand.cellCount[b][c] = 8u; }
		(void)histPd.ApplyCapAndRecord(cand, QualityPattern::FrameRole::NonReference, 24.0, false, false, false);
		(void)histPd.ApplyCapAndRecord(cand, QualityPattern::FrameRole::NonReference, 24.0, false, false, false);
		Assert::AreEqual(static_cast<size_t>(2), histPd.Size());
		for (int r = 0; r < 60; ++r)
			(void)histPd.ApplyCapAndRecord(cand, QualityPattern::FrameRole::NonReference, 24.0, true, false, /*freezeClock=*/true);
		Assert::AreEqual(static_cast<size_t>(2), histPd.Size(), L"Pulldown repeat freezeClock failed: A2e history expired!");
		ctx.AssertCleanLog("Pass3C_Section35_FadeKeepPostNormalizer_NoLayer4GrainCorruption_AndPulldownRepeat");
	}

	// =========================================================================
	// 13. Pass 3C RED-TEAM BUG PROOF #5 (HIGH-C / Reopened HIGH-1 in TdV2Chroma.h):
	//     CPU TdV2ChromaEngine With chromaReuseLumaWeights == true MUST NOT
	//     Multiply Already-Tapered Luma Carry/Anchor Weights by fadeKeep a
	//     Second Time (fadeKeep^2 = 0.16 Bug vs GPU Chroma 0.40 & Luma 0.40)!
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3C_Section35_CpuChromaReuseLumaWeights_NoFadeKeepSquared)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3C_Section35_CpuChromaReuseLumaWeights_NoFadeKeepSquared)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const int cW = w / 2, cH = h / 2;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane masterY = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane valY = DegradeValley(masterY, 22.0, 1201u);
		const TdV2Plane masterCb = SampleMasterGrid(cW, cH, 0.0, 0.0);
		const TdV2Plane masterCr = SampleMasterGrid(cW, cH, 4.0, 2.0);
		const TdV2Plane valCb = DegradeValley(masterCb, 22.0, 1202u);
		const TdV2Plane valCr = DegradeValley(masterCr, 22.0, 1203u);

		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableAnchoredCarry = true;
		cfg.enableDpbDetailBankV2 = true;
		cfg.enableDpbNeighborhoodEnvelopeClamp = false;
		cfg.enablePerCornerHuber = false;
		cfg.enableJointCrossBandBound = false;
		cfg.chromaReuseLumaWeights = true;
		cfg.pixelBoundKappa = 4.0;

		ArenaGuard agC(ctx.gpu);
		Assert::IsTrue(agC.arena.Reserve(VpSkeleton::PlanArena(
			TdV2ChromaGpuEngine::ArenaRequestsForConfig(
				ctx.gpu, w, h, ChromaSubsampling::Yuv420, DeliveredChromaFormat::Yuv420, cfg),
			VpSkeleton::Tier::T2)));

		auto runCpuAndGpuReuse = [&](double fk, double& outCpuRms, double& outGpuRms)
		{
			TdV2ReferenceEngine cL(cfg);
			TdV2ChromaEngine cC(cfg);
			ChromaGpuGuard gC(ctx.gpu, cfg);

			TexGuard tAnchorUv = UploadUvPairTex(ctx.gpu, masterCb, masterCr);
			TexGuard tValUv = UploadUvPairTex(ctx.gpu, valCb, valCr);
			TexGuard tCD = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RG32F);
			TexGuard tDUv = CreateStorableTex(ctx.gpu, cW, cH, VpSkeleton::TexFormat::RGBA32F);

			// Frame 0: seed DPB anchor on CPU Luma & CPU/GPU Chroma
			{
				FrameProcessInput f0{};
				f0.seq = 0; f0.receivedY = masterY; f0.cleanY = masterY;
				f0.hasCleanSplit = true; f0.isConfirmedPeak = true;
				(void)cL.ProcessFrame(f0);

				ChromaProcessInput ch0{};
				ch0.seq = 0; ch0.lumaW = w; ch0.lumaH = h;
				ch0.deliveredFormat = DeliveredChromaFormat::Yuv420;
				ch0.codedSubsampling = ChromaSubsampling::Yuv420;
				ch0.receivedCb = masterCb; ch0.receivedCr = masterCr;
				ch0.cleanCb = masterCb; ch0.cleanCr = masterCr;
				ch0.hasCleanSplit = true; ch0.isAnchorFrame = true; ch0.anchorCleanY = masterY;
				(void)cC.ProcessFrame(ch0);

				ChromaGpuInput s0{};
				s0.seq = 0; s0.lumaW = w; s0.lumaH = h;
				s0.receivedTex = tAnchorUv.tex; s0.cleanUvTex = tAnchorUv.tex;
				s0.hasCleanSplit = true; s0.isAnchorFrame = true;
				ChromaGpuOutput o0{}; o0.outCodedDeltaTex = tCD.tex; o0.outDeliveredUvTex = tDUv.tex;
				agC.arena.BeginFrame();
				Assert::IsTrue(gC.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, s0, o0, &agC.arena));
			}

			// Frame 1: advance anchorAgeFrames_ to 2 (keep chroma seq continuous)
			{
				FrameProcessInput f1{};
				f1.seq = 1; f1.receivedY = valY; f1.cleanY = valY; f1.hasCleanSplit = true;
				(void)cL.ProcessFrame(f1);

				ChromaProcessInput ch1{};
				ch1.seq = 1; ch1.lumaW = w; ch1.lumaH = h;
				ch1.deliveredFormat = DeliveredChromaFormat::Yuv420;
				ch1.codedSubsampling = ChromaSubsampling::Yuv420;
				ch1.receivedCb = valCb; ch1.receivedCr = valCr;
				ch1.cleanCb = valCb; ch1.cleanCr = valCr;
				ch1.hasCleanSplit = true; ch1.enableAnchorCanvasRef = true; ch1.enableCarriedCfl = false;
				(void)cC.ProcessFrame(ch1);

				ChromaGpuInput s1{};
				s1.seq = 1; s1.lumaW = w; s1.lumaH = h;
				s1.receivedTex = tValUv.tex; s1.cleanUvTex = tValUv.tex;
				s1.hasCleanSplit = true;
				ChromaGpuOutput o1{}; o1.outCodedDeltaTex = tCD.tex; o1.outDeliveredUvTex = tDUv.tex;
				agC.arena.BeginFrame();
				Assert::IsTrue(gC.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, s1, o1, &agC.arena));
			}

			// Frame 2: Luma exports fadeKeep-tapered lumaCellWeights for RefRole::PrevPeak2; feed IDENTICAL weights to CPU & GPU Chroma!
			FrameProcessInput f2{};
			f2.seq = 2; f2.receivedY = valY; f2.cleanY = valY;
			f2.hasCleanSplit = true; f2.hasStepPrior = true; f2.estimatedStepDelta = 22.0;
			f2.fadeKeep = fk; f2.hasAnchorComposedMotion = true; f2.anchorComposedMotion = zeroMv;
			const FrameProcessResult lRes = cL.ProcessFrame(f2);

			RefRole roles[4] = { RefRole::PrevPeak2, RefRole::NextPeak, RefRole::PrevPeak, RefRole::Carry };
			auto lWeights = lRes.lumaCellWeights;
			ChromaProcessInput ch2{};
			ch2.seq = 2; ch2.lumaW = w; ch2.lumaH = h;
			ch2.deliveredFormat = DeliveredChromaFormat::Yuv420;
			ch2.codedSubsampling = ChromaSubsampling::Yuv420;
			ch2.receivedCb = valCb; ch2.receivedCr = valCr;
			ch2.cleanCb = valCb; ch2.cleanCr = valCr;
			ch2.hasCleanSplit = true; ch2.hasStepPrior = true; ch2.estimatedStepDelta = 22.0;
			ch2.fadeKeep = fk; ch2.enableAnchorCanvasRef = true; ch2.enableCarriedCfl = false;
			ch2.hasAnchorReadMotion = true; ch2.anchorReadMotion = zeroMv;
			ch2.lumaCellWeights = &lWeights; ch2.lumaRefRoles = roles; ch2.lumaActiveRefCount = 1;
			const ChromaProcessResult cChRes = cC.ProcessFrame(ch2);
			outCpuRms = RmsPlaneDiff(cChRes.outputCb, valCb, 2, 2, cW - 2, cH - 2);

			TexGuard tLw = UploadLumaCellWeightsTex(ctx.gpu, cw, ch, lWeights);
			ChromaGpuInput s2{};
			s2.seq = 2; s2.lumaW = w; s2.lumaH = h;
			s2.receivedTex = tValUv.tex; s2.cleanUvTex = tValUv.tex;
			s2.hasCleanSplit = true; s2.hasStepPrior = true; s2.estimatedStepDelta = 22.0;
			s2.fadeKeep = fk; s2.hasAnchorMotion = true; s2.anchorLumaMotion = &zeroMv;
			s2.lumaCellWeightsTex = tLw.tex;
			s2.lumaRefRoles = roles; s2.lumaActiveRefCount = 1;
			ChromaGpuOutput o2{}; o2.outCodedDeltaTex = tCD.tex; o2.outDeliveredUvTex = tDUv.tex;
			agC.arena.BeginFrame();
			Assert::IsTrue(gC.eng.ProcessChromaGpu(ctx.gpu, ctx.dispatch, s2, o2, &agC.arena));

			TdV2Plane gCb, gCr;
			DownloadUvRgbaTex(ctx.gpu, tDUv.tex, gCb, gCr);
			outGpuRms = RmsPlaneDiff(gCb, valCb, 2, 2, cW - 2, cH - 2);
		};

		double cpu10 = 0.0, gpu10 = 0.0, cpu04 = 0.0, gpu04 = 0.0;
		runCpuAndGpuReuse(1.0, cpu10, gpu10);
		runCpuAndGpuReuse(0.4, cpu04, gpu04);
		Assert::IsTrue(cpu10 > 0.2 && gpu10 > 0.2,
			WMsg("Baseline fk=1.0 chroma reuse delta too small: cpu10=%.4f gpu10=%.4f", cpu10, gpu10).c_str());

		const double cpuRatio = cpu04 / cpu10;
		const double gpuRatio = gpu04 / gpu10;
		Assert::AreEqual(0.4, gpuRatio, 0.04, L"GPU Chroma reuse-luma fadeKeep ratio must be 0.40");
		Assert::IsTrue(std::fabs(cpuRatio - 0.4) <= 0.04,
			WMsg("HIGH-C BUG (TdV2Chroma.h:4174 missing !reuseLumaW): CPU Chroma double-tapered by fadeKeep^2! cpuRatio=%.4f (0.4^2=0.16) vs gpuRatio=%.4f",
				cpuRatio, gpuRatio).c_str());
		ctx.AssertCleanLog("Pass3C_Section35_CpuChromaReuseLumaWeights_NoFadeKeepSquared");
	}

	// =========================================================================
	// 12. PROD-9.3 / #7: MakeRealTime4k60Preset CPU-vs-GPU WARP Parity,
	//     C22 bandRing_ Static-Serve vs Moving/Homography/Invalid-Cell Fallback,
	//     Phase A F4/F6 tdMaps Preservation, and SC-05 Negative Control
	// =========================================================================
	BEGIN_TEST_METHOD_ATTRIBUTE(Pass3A_RealTime4k60_C22BandRing_Sc05Parity_PhaseAF4F6_AndInvalidMotionFallback)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Pass3A_RealTime4k60_C22BandRing_Sc05Parity_PhaseAF4F6_AndInvalidMotionFallback)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 64, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		const TdV2Plane master = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane curVal = DegradeValley(master, 14.0, 9101u);
		const TdV2Plane refA = AddUniformDither(master, 1.0, 9102u);
		const TdV2Plane refB = AddUniformDither(master, 1.0, 9103u);
		const TdV2Plane refMoveA = SampleMasterGrid(w, h, -1.25, 0.75);
		const TdV2Plane refMoveB = SampleMasterGrid(w, h, 1.25, -0.75);

		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		const CellMotionField moveMvA = CellMotionField::Uniform(cw, ch, 1.25, -0.75, 1.25, -0.75, RegionMotionClass::Camera);
		const CellMotionField moveMvB = CellMotionField::Uniform(cw, ch, -1.25, 0.75, -1.25, 0.75, RegionMotionClass::Camera);
		CellMotionField invalidCellMv = zeroMv;
		invalidCellMv.valid[0] = 0u; // Negative control: zero MV but invalid cell MUST NOT use pre-warp bandRing_!

		// Derived norm16 band quantization ceiling for 10-bit signed M/H (2 * 1023 / 65535 = 0.03122/LSB, 4-LSB envelope = 0.125).
		const double kNorm16ParityBound = 4.0 * (2.0 * PeakCodeForBits(10) / 65535.0);

		TexGuard tCur = UploadR32Tex(ctx.gpu, curVal);
		TexGuard tRefA = UploadR32Tex(ctx.gpu, refA);
		TexGuard tRefB = UploadR32Tex(ctx.gpu, refB);
		TexGuard tMoveA = UploadR32Tex(ctx.gpu, refMoveA);
		TexGuard tMoveB = UploadR32Tex(ctx.gpu, refMoveB);
		TexGuard tOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tMaps = CreateStorableTex(ctx.gpu, cw, 3 * ch, kTdMapsTexFormat);

		auto makeInputs = [&](uint64_t seq, const TdV2Plane& rA, const TdV2Plane& rB,
		                      pl_tex trA, pl_tex trB, uint64_t seqA, uint64_t seqB,
		                      const CellMotionField& mA, const CellMotionField& mB,
		                      const Homography3x3& hA, const Homography3x3& hB,
		                      FrameProcessInput& outCpu, GpuFrameInput& outGpu)
		{
			outCpu = FrameProcessInput{};
			outCpu.seq = seq;
			outCpu.receivedY = curVal;
			outCpu.cleanY = curVal;
			outCpu.hasCleanSplit = true;
			outCpu.hasStepPrior = true;
			outCpu.estimatedStepDelta = 14.0;
			outCpu.frameRole = QualityPattern::FrameRole::NonReference;
			outCpu.prevPeak = { &rA, &mA, false, hA };
			outCpu.nextPeak = { &rB, &mB, false, hB };

			outGpu = GpuFrameInput{};
			outGpu.seq = seq;
			outGpu.w = w;
			outGpu.h = h;
			outGpu.receivedYTex = tCur.tex;
			outGpu.cleanYTex = tCur.tex;
			outGpu.hasCleanSplit = true;
			outGpu.hasStepPrior = true;
			outGpu.estimatedStepDelta = 14.0;
			outGpu.frameRole = QualityPattern::FrameRole::NonReference;
			outGpu.prevPeak.cleanTex = trA;
			outGpu.prevPeak.cleanSeq = seqA;
			outGpu.prevPeak.motion = &mA;
			outGpu.prevPeak.cameraHomography = hA;
			outGpu.nextPeak.cleanTex = trB;
			outGpu.nextPeak.cleanSeq = seqB;
			outGpu.nextPeak.motion = &mB;
			outGpu.nextPeak.cameraHomography = hB;
		};

		// (1) Shipping MakeRealTime4k60Preset (norm16 bands + bandRing + Phase A early-out + bilinear warp):
		{
			Config cfg4k = MakeRealTime4k60Preset(Mode::On);
			cfg4k.enableCarryForward = false;
			ArenaGuard ag(ctx.gpu);
			Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg4k), VpSkeleton::Tier::T2)));
			TdV2ReferenceEngine cpu4k(cfg4k);
			LumaGpuGuard gpu4k(ctx.gpu, cfg4k);

			const Homography3x3 noH{};
			// (1a) Static identity refs: bandRing_ serves directly and hits on frame 2; Phase A preserves F4/F6 tdMaps!
			for (uint64_t s = 1; s <= 2; ++s)
			{
				FrameProcessInput ci; GpuFrameInput gi;
				makeInputs(s, refA, refB, tRefA.tex, tRefB.tex, 100u, 101u, zeroMv, zeroMv, noH, noH, ci, gi);
				const FrameProcessResult cRes = cpu4k.ProcessFrame(ci);
				GpuFrameOutput go{};
				go.outputYTex = tOut.tex;
				go.tdMapsTex = tMaps.tex;
				go.readbackCellDiagnostics = true;
				ag.arena.BeginFrame();
				Assert::IsTrue(gpu4k.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));
				Assert::AreEqual(static_cast<uint64_t>(2u), go.bandRingServedRefs,
					L"4K60 static identity refs must be served from bandRing_");
				Assert::AreEqual(static_cast<uint64_t>(0u), go.bandRingWarpFallbackRefs,
					L"4K60 static identity refs must not trigger warp fallback");
				if (s == 2u)
				{
					Assert::IsTrue(go.bandRingHits >= 2u, L"4K60 static refs must hit bandRing_ on frame 2");
					const TdV2Plane gPlane = DownloadR32Tex(ctx.gpu, tOut.tex);
					const double maxDiff = MaxAbsPlaneDiff(cRes.outputY, gPlane);
					Assert::IsTrue(maxDiff <= kNorm16ParityBound,
						WMsg("4K60 static CPU vs GPU parity exceeded norm16 bound: maxDiff=%.5f > %.5f",
							maxDiff, kNorm16ParityBound).c_str());

					// Phase A F4/F6 tdMaps preservation check: active cells have non-zero kBandMask and finite kStability!
					std::vector<float> mapsRaw(static_cast<size_t>(cw) * static_cast<size_t>(3 * ch) * 4u, 0.0f);
					Assert::IsTrue(Detail::DownloadTdMapsFloats(ctx.gpu, tMaps.tex, mapsRaw.data()),
						L"DownloadTdMapsFloats failed on 4K60 RGBA16F tdMaps");
					Assert::AreEqual(static_cast<size_t>(cw * ch), go.tdMaps.size(),
						L"4K60 readbackCellDiagnostics must unpack all cw*ch tdMaps cells");
					int activeMaskCells = 0;
					for (int ciIdx = 0; ciIdx < cw * ch; ++ciIdx)
					{
						const float mVal = go.tdMaps[static_cast<size_t>(ciIdx)].f[TdMapsView::kBandMask];
						const float sVal = go.tdMaps[static_cast<size_t>(ciIdx)].f[TdMapsView::kStability];
						Assert::IsTrue(std::isfinite(mVal) && std::isfinite(sVal), L"4K60 tdMaps must be finite");
						if (static_cast<uint32_t>(std::lround(mVal)) != 0u)
							++activeMaskCells;
					}
					Assert::IsTrue(activeMaskCells > 0, L"4K60 Phase A must populate non-zero tdMaps kBandMask on active cells");
				}
			}

			// (1b) Moving refs: C22 routes to exact warp->decompose fallback with zero 3.54-code divergence!
			{
				FrameProcessInput ci; GpuFrameInput gi;
				makeInputs(3, refMoveA, refMoveB, tMoveA.tex, tMoveB.tex, 200u, 201u, moveMvA, moveMvB, noH, noH, ci, gi);
				const FrameProcessResult cRes = cpu4k.ProcessFrame(ci);
				GpuFrameOutput go{}; go.outputYTex = tOut.tex;
				ag.arena.BeginFrame();
				Assert::IsTrue(gpu4k.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));
				Assert::AreEqual(static_cast<uint64_t>(0u), go.bandRingServedRefs);
				Assert::AreEqual(static_cast<uint64_t>(2u), go.bandRingWarpFallbackRefs,
					L"4K60 moving refs must trigger C22 warp->decompose fallback");
				const TdV2Plane gPlane = DownloadR32Tex(ctx.gpu, tOut.tex);
				const double maxDiff = MaxAbsPlaneDiff(cRes.outputY, gPlane);
				Assert::IsTrue(maxDiff <= kNorm16ParityBound,
					WMsg("4K60 moving CPU vs GPU parity exceeded norm16 bound: maxDiff=%.5f", maxDiff).c_str());
			}

			// (1c) Invalid-motion cell (valid[0] == 0u with vx=vy=0): negative control proving RingWarpIsIdentity rejects it!
			{
				FrameProcessInput ci; GpuFrameInput gi;
				makeInputs(4, refA, refB, tRefA.tex, tRefB.tex, 100u, 101u, invalidCellMv, invalidCellMv, noH, noH, ci, gi);
				GpuFrameOutput go{}; go.outputYTex = tOut.tex;
				ag.arena.BeginFrame();
				Assert::IsTrue(gpu4k.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));
				Assert::AreEqual(static_cast<uint64_t>(0u), go.bandRingServedRefs,
					L"Negative control: valid[0]==0u must NOT be treated as identity for bandRing_");
				Assert::AreEqual(static_cast<uint64_t>(2u), go.bandRingWarpFallbackRefs,
					L"Negative control: valid[0]==0u must route through warp->decompose fallback");
			}

			// (1d) Vertical shear across horizontal cell boundary (dy > 1.0 px on even-pel vy=2.0 for cy >= 2): must route through warp->decompose!
			{
				CellMotionField vShearMv = zeroMv;
				for (int cy = 2; cy < ch; ++cy)
					for (int cx = 0; cx < cw; ++cx)
						vShearMv.vy[static_cast<size_t>(cy * cw + cx)] = 2.0;
				FrameProcessInput ci; GpuFrameInput gi;
				makeInputs(5, refA, refB, tRefA.tex, tRefB.tex, 100u, 101u, vShearMv, vShearMv, noH, noH, ci, gi);
				GpuFrameOutput go{}; go.outputYTex = tOut.tex;
				ag.arena.BeginFrame();
				Assert::IsTrue(gpu4k.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, &ag.arena));
				Assert::AreEqual(static_cast<uint64_t>(0u), go.bandRingServedRefs,
					L"Negative control: vertical cell-boundary shear > 1.0 px must NOT use pre-warp bandRing_");
				Assert::AreEqual(static_cast<uint64_t>(2u), go.bandRingWarpFallbackRefs,
					L"Negative control: vertical cell-boundary shear must route through warp->decompose fallback");
			}
		}

		// (2) 4K60 with FP32 bands (enableNorm16RealTimeBands = false): exact <= 1e-3 CPU/GPU parity on static, moving & homography,
		//     plus SC-05 negative control proving disabling CPU HalfResLowBandSplit breaks parity (> 0.05 codes)!
		{
			Config cfg4kFp32 = MakeRealTime4k60Preset(Mode::On);
			cfg4kFp32.enableNorm16RealTimeBands = false;
			cfg4kFp32.enableCarryForward = false;
			ArenaGuard ag(ctx.gpu);
			Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
				TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg4kFp32), VpSkeleton::Tier::T2)));
			TdV2ReferenceEngine cpuFp32(cfg4kFp32);
			LumaGpuGuard gpuFp32(ctx.gpu, cfg4kFp32);

			// Homography frame (small camera translation/scale): MUST fallback and match CPU <= 1e-3!
			Homography3x3 hCam{};
			hCam.valid = true;
			const double hCamVals[9] = { 1.005, 0.0, 0.6, 0.0, 1.005, -0.4, 0.0, 0.0, 1.0 };
			for (int i = 0; i < 9; ++i) hCam.h[i] = hCamVals[i];
			FrameProcessInput ciH; GpuFrameInput giH;
			makeInputs(10, refA, refB, tRefA.tex, tRefB.tex, 300u, 301u, zeroMv, zeroMv, hCam, hCam, ciH, giH);
			const FrameProcessResult cResH = cpuFp32.ProcessFrame(ciH);
			GpuFrameOutput goH{}; goH.outputYTex = tOut.tex;
			ag.arena.BeginFrame();
			Assert::IsTrue(gpuFp32.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giH, goH, &ag.arena));
			Assert::AreEqual(static_cast<uint64_t>(0u), goH.bandRingServedRefs);
			Assert::AreEqual(static_cast<uint64_t>(2u), goH.bandRingWarpFallbackRefs,
				L"Homography refs must route through exact warp->decompose fallback");
			const TdV2Plane gPlaneH = DownloadR32Tex(ctx.gpu, tOut.tex);
			Assert::IsTrue(MaxAbsPlaneDiff(cResH.outputY, gPlaneH) <= kRefParityTol,
				WMsg("4K60 FP32 homography CPU vs GPU parity > 1e-3: maxDiff=%.6f",
					MaxAbsPlaneDiff(cResH.outputY, gPlaneH)).c_str());

			// SC-05 negative control: disabling enableHalfResLowBandSplit on CPU MUST diverge (> 0.05 codes) from RealTime GPU!
			Config cfgCpuNoSc05 = cfg4kFp32;
			cfgCpuNoSc05.enableHalfResLowBandSplit = false;
			TdV2ReferenceEngine cpuNoSc05(cfgCpuNoSc05);
			const Homography3x3 noH{};
			FrameProcessInput ciS; GpuFrameInput giS;
			makeInputs(11, refA, refB, tRefA.tex, tRefB.tex, 100u, 101u, zeroMv, zeroMv, noH, noH, ciS, giS);
			const FrameProcessResult cNoSc05 = cpuNoSc05.ProcessFrame(ciS);
			const FrameProcessResult cWithSc05 = cpuFp32.ProcessFrame(ciS);
			GpuFrameOutput goS{}; goS.outputYTex = tOut.tex;
			ag.arena.BeginFrame();
			Assert::IsTrue(gpuFp32.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giS, goS, &ag.arena));
			const TdV2Plane gPlaneS = DownloadR32Tex(ctx.gpu, tOut.tex);
			Assert::IsTrue(MaxAbsPlaneDiff(cWithSc05.outputY, gPlaneS) <= kRefParityTol,
				WMsg("4K60 FP32 SC-05 CPU vs GPU parity > 1e-3: maxDiff=%.6f",
					MaxAbsPlaneDiff(cWithSc05.outputY, gPlaneS)).c_str());
			Assert::IsTrue(MaxAbsPlaneDiff(cNoSc05.outputY, gPlaneS) > 0.05,
				WMsg("SC-05 negative control: full-res CPU vs half-res RealTime GPU diff=%.6f should exceed 0.05",
					MaxAbsPlaneDiff(cNoSc05.outputY, gPlaneS)).c_str());
		}
		ctx.AssertCleanLog("Pass3A_RealTime4k60_C22BandRing_Sc05Parity_PhaseAF4F6_AndInvalidMotionFallback");
	}
};


TEST_CLASS(TdV2SeamAuditRegressionTests)
{
private:
	static TdV2Pass3RedNs::TexGuard UploadRgba32Tex(pl_gpu gpu, int w, int h, const std::vector<float>& vals)
	{
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
		tp.sampleable = true;
		tp.storable = false;
		tp.host_writable = true;
		tp.host_readable = false;
		TdV2Pass3RedNs::TexGuard g(gpu, pl_tex_create(gpu, &tp));
		Assert::IsNotNull(g.tex, L"UploadRgba32Tex create failed");
		pl_tex_transfer_params x{};
		x.tex = g.tex;
		x.ptr = const_cast<float*>(vals.data());
		Assert::IsTrue(pl_tex_upload(gpu, &x), L"UploadRgba32Tex upload failed");
		return g;
	}

public:
	BEGIN_TEST_METHOD_ATTRIBUTE(Seam03_LateCarryAcceptsThreeTileMotionAtlasSlot2AndMatchesSingleTile)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Seam03_LateCarryAcceptsThreeTileMotionAtlasSlot2AndMatchesSingleTile)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;

		TdV2Plane prevClean(w, h, 0.0), prevDelta(w, h, 0.0), curClean(w, h, 0.0);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				prevClean.at(x, y) = 400.0 + 30.0 * std::sin(0.25 * static_cast<double>(x)) + 20.0 * std::cos(0.20 * static_cast<double>(y));
				prevDelta.at(x, y) = 6.0 * std::sin(0.35 * static_cast<double>(x) + 0.15 * static_cast<double>(y));
			}
		}
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				const int sx = (std::max)(0, (std::min)(w - 1, x - 2));
				// Model a late frame missing the previous frame's repair delta so desiredDir = wClean - curC = +prevDelta(sx, y)
				// has genuine positive alignment under TdV2GpuLateCarry's convex-hull clamp.
				curClean.at(x, y) = prevClean.at(sx, y) - prevDelta.at(sx, y);
			}
		}

		TexGuard tPrevClean = UploadR32Tex(ctx.gpu, prevClean);
		TexGuard tPrevDelta = UploadR32Tex(ctx.gpu, prevDelta);
		TexGuard tCurClean = UploadR32Tex(ctx.gpu, curClean);
		TexGuard tOut1 = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOut3 = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);
		TexGuard tOutBad = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		std::vector<float> mv1(static_cast<size_t>(cw * ch) * 4u, 0.0f);
		std::vector<float> mm1(static_cast<size_t>(cw * ch) * 4u, 0.0f);
		for (int i = 0; i < cw * ch; ++i)
		{
			mv1[static_cast<size_t>(i) * 4u + 0u] = -2.0f;
			mv1[static_cast<size_t>(i) * 4u + 1u] = 0.0f;
			mm1[static_cast<size_t>(i) * 4u + 0u] = static_cast<float>(static_cast<int>(RegionMotionClass::Camera));
			mm1[static_cast<size_t>(i) * 4u + 1u] = 1.0f;
		}
		TexGuard tMv1 = UploadRgba32Tex(ctx.gpu, cw, ch, mv1);
		TexGuard tMm1 = UploadRgba32Tex(ctx.gpu, cw, ch, mm1);

		const int atlasW = 3 * cw;
		std::vector<float> mv3(static_cast<size_t>(atlasW * ch) * 4u, 0.0f);
		std::vector<float> mm3(static_cast<size_t>(atlasW * ch) * 4u, 0.0f);
		for (int cy = 0; cy < ch; ++cy)
		{
			for (int cx = 0; cx < cw; ++cx)
			{
				for (int badTile = 0; badTile < 2; ++badTile)
				{
					const size_t bi = (static_cast<size_t>(cy) * static_cast<size_t>(atlasW) + static_cast<size_t>(badTile * cw + cx)) * 4u;
					mv3[bi + 0u] = 28.0f;
					mv3[bi + 1u] = -24.0f;
					mm3[bi + 0u] = 0.0f;
					mm3[bi + 1u] = 0.0f;
				}
				const size_t si = (static_cast<size_t>(cy) * static_cast<size_t>(atlasW) + static_cast<size_t>(2 * cw + cx)) * 4u;
				mv3[si + 0u] = -2.0f;
				mv3[si + 1u] = 0.0f;
				mm3[si + 0u] = static_cast<float>(static_cast<int>(RegionMotionClass::Camera));
				mm3[si + 1u] = 1.0f;
			}
		}
		TexGuard tMv3 = UploadRgba32Tex(ctx.gpu, atlasW, ch, mv3);
		TexGuard tMm3 = UploadRgba32Tex(ctx.gpu, atlasW, ch, mm3);

		std::vector<float> mv2(static_cast<size_t>(2 * cw * ch) * 4u, 0.0f);
		TexGuard tMv2 = UploadRgba32Tex(ctx.gpu, 2 * cw, ch, mv2);
		TexGuard tMm2 = UploadRgba32Tex(ctx.gpu, 2 * cw, ch, mv2);

		LateCarryGuard lc1Guard(ctx.gpu), lc3Guard(ctx.gpu), lcBadGuard(ctx.gpu);
		TdV2GpuLateCarryController& lc1 = lc1Guard.lc;
		TdV2GpuLateCarryController& lc3 = lc3Guard.lc;
		TdV2GpuLateCarryController& lcBad = lcBadGuard.lc;
		Assert::IsTrue(lc1.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 1u, tPrevDelta.tex, tPrevClean.tex));
		Assert::IsTrue(lc3.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 1u, tPrevDelta.tex, tPrevClean.tex));
		Assert::IsTrue(lcBad.OnOnTimeFrameGpu(ctx.gpu, ctx.dispatch, 1u, tPrevDelta.tex, tPrevClean.tex));

		GpuLateCarryInput in1{};
		in1.seq = 2u;
		in1.curCleanTex = tCurClean.tex;
		in1.motionVecTex = tMv1.tex;
		in1.motionMetaTex = tMm1.tex;
		in1.stepTotalVar = 64.0;
		in1.cellPx = cellPx;
		const GpuLateCarryDecision d1 = lc1.OnLateFrameGpu(ctx.gpu, ctx.dispatch, in1, tOut1.tex);
		Assert::IsTrue(d1.carried && !d1.expired, L"Single-tile late carry baseline must carry");

		GpuLateCarryInput in3 = in1;
		in3.motionVecTex = tMv3.tex;
		in3.motionMetaTex = tMm3.tex;
		const GpuLateCarryDecision d3 = lc3.OnLateFrameGpu(ctx.gpu, ctx.dispatch, in3, tOut3.tex);
		Assert::IsTrue(d3.carried && !d3.expired, L"SEAM-03: 3-tile motion atlas must be accepted for late carry");

		const TdV2Plane outP1 = DownloadR32Tex(ctx.gpu, tOut1.tex);
		const TdV2Plane outP3 = DownloadR32Tex(ctx.gpu, tOut3.tex);
		Assert::IsTrue(RmsPlaneDiff(outP3, TdV2Plane(w, h, 0.0), 8, 8, w - 8, h - 8) > 0.5,
			L"SEAM-03: carried delta from slot 2 must be non-zero");
		Assert::IsTrue(MaxAbsPlaneDiff(outP1, outP3) <= 1e-5,
			L"SEAM-03: 3-tile atlas carry slot 2 must match 1-tile bit-for-bit without reading poisoned tile 0");

		GpuLateCarryInput inBad = in1;
		inBad.motionVecTex = tMv2.tex;
		inBad.motionMetaTex = tMm2.tex;
		const GpuLateCarryDecision dBad = lcBad.OnLateFrameGpu(ctx.gpu, ctx.dispatch, inBad, tOutBad.tex);
		Assert::IsFalse(dBad.carried, L"negative control: 2*cw mismatched motion atlas width must fail closed");
		Assert::IsTrue(dBad.expired);

		lc1.Reset(ctx.gpu);
		lc3.Reset(ctx.gpu);
		lcBad.Reset(ctx.gpu);
		ctx.AssertCleanLog("Seam03_LateCarryAcceptsThreeTileMotionAtlasSlot2AndMatchesSingleTile");
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(Seam10_RingWarpCommutatorRejectsPrepackedGpuMotionAndSubpixelCamera)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Seam10_RingWarpCommutatorRejectsPrepackedGpuMotionAndSubpixelCamera)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		constexpr int w = 64, h = 48, cellPx = kCanonicalBlockPx;
		const int cw = w / cellPx, ch = h / cellPx;
		const CellMotionField zeroMv = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);

		const TdV2Plane refA = SampleMasterGrid(w, h, 0.0, 0.0);
		const TdV2Plane refB = AddUniformDither(refA, 1.0, 7001u);
		const TdV2Plane curVal = DegradeValley(refA, 12.0, 7002u);

		TexGuard tRefA = UploadR32Tex(ctx.gpu, refA);
		TexGuard tRefB = UploadR32Tex(ctx.gpu, refB);
		TexGuard tCur = UploadR32Tex(ctx.gpu, curVal);
		TexGuard tOut = CreateStorableTex(ctx.gpu, w, h, VpSkeleton::TexFormat::R32F);

		std::vector<float> zeroAtlasVec(static_cast<size_t>(3 * cw * ch) * 4u, 0.0f);
		std::vector<float> validAtlasMeta(static_cast<size_t>(3 * cw * ch) * 4u, 0.0f);
		for (int i = 0; i < 3 * cw * ch; ++i)
			validAtlasMeta[static_cast<size_t>(i) * 4u + 1u] = 1.0f;
		TexGuard tPrepackedVec = UploadRgba32Tex(ctx.gpu, 3 * cw, ch, zeroAtlasVec);
		TexGuard tPrepackedMeta = UploadRgba32Tex(ctx.gpu, 3 * cw, ch, validAtlasMeta);

		Config cfg = MakePreset(Preset::RealTime, Mode::On);
		cfg.enableBandRingCache = true;
		cfg.enableNorm16RealTimeBands = false;
		cfg.enableCarryForward = false;

		ArenaGuard ag(ctx.gpu);
		Assert::IsTrue(ag.arena.Reserve(VpSkeleton::PlanArena(
			TdV2GpuEngine::ArenaRequestsForConfig(ctx.gpu, w, h, cfg), VpSkeleton::Tier::T2)));
		LumaGpuGuard gEng(ctx.gpu, cfg);

		Assert::IsTrue(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 500u, tRefA.tex, ActiveRect::Full(w, h), 10, &ag.arena));
		Assert::IsTrue(gEng.eng.PrecomputeBandRingFrame(ctx.gpu, ctx.dispatch, 501u, tRefB.tex, ActiveRect::Full(w, h), 10, &ag.arena));

		auto buildBaseInput = [&](uint64_t seq) -> GpuFrameInput {
			GpuFrameInput gi{};
			gi.seq = seq;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = tCur.tex;
			gi.cleanYTex = tCur.tex;
			gi.hasCleanSplit = true;
			gi.activeRect = ActiveRect::Full(w, h);
			gi.hasStepPrior = true;
			gi.estimatedStepDelta = 12.0;
			gi.prevPeak.cleanTex = tRefA.tex;
			gi.prevPeak.cleanSeq = 500u;
			gi.prevPeak.motion = &zeroMv;
			gi.nextPeak.cleanTex = tRefB.tex;
			gi.nextPeak.cleanSeq = 501u;
			gi.nextPeak.motion = &zeroMv;
			return gi;
		};

		{
			GpuFrameInput giId = buildBaseInput(1u);
			const double idVals[9] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
			giId.prevPeak.SetCameraHomography(idVals, true);
			giId.nextPeak.SetCameraHomography(idVals, true);
			GpuFrameOutput goId{};
			goId.outputYTex = tOut.tex;
			ag.arena.BeginFrame();
			Assert::IsTrue(gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giId, goId, &ag.arena));
			Assert::AreEqual(static_cast<uint64_t>(2u), goId.bandRingServedRefs,
				L"Exact zero-shift identity camera + CPU zero motion must be served from bandRing_");
			Assert::AreEqual(static_cast<uint64_t>(0u), goId.bandRingWarpFallbackRefs);
		}

		{
			GpuFrameInput giPrepacked = buildBaseInput(2u);
			giPrepacked.motionVecTex = tPrepackedVec.tex;
			giPrepacked.motionMetaTex = tPrepackedMeta.tex;
			GpuFrameOutput goPrepacked{};
			goPrepacked.outputYTex = tOut.tex;
			ag.arena.BeginFrame();
			Assert::IsTrue(gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giPrepacked, goPrepacked, &ag.arena));
			Assert::AreEqual(static_cast<uint64_t>(0u), goPrepacked.bandRingServedRefs,
				L"SEAM-10: prepacked GPU motionVecTex/motionMetaTex must NEVER bypass warp via bandRing_");
			Assert::AreEqual(static_cast<uint64_t>(2u), goPrepacked.bandRingWarpFallbackRefs);
		}

		{
			GpuFrameInput giSubpx = buildBaseInput(3u);
			const double subpxVals[9] = { 1.0, 0.0, 0.25, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
			giSubpx.prevPeak.SetCameraHomography(subpxVals, true);
			const double projVals[9] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 1e-4, 0.0, 1.0 };
			giSubpx.nextPeak.SetCameraHomography(projVals, true);
			GpuFrameOutput goSubpx{};
			goSubpx.outputYTex = tOut.tex;
			ag.arena.BeginFrame();
			Assert::IsTrue(gEng.eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, giSubpx, goSubpx, &ag.arena));
			Assert::AreEqual(static_cast<uint64_t>(0u), goSubpx.bandRingServedRefs,
				L"SEAM-10: subpixel translation h[2] and projective h[6] must route through warp->decompose");
			Assert::AreEqual(static_cast<uint64_t>(2u), goSubpx.bandRingWarpFallbackRefs);
		}
		ctx.AssertCleanLog("Seam10_RingWarpCommutatorRejectsPrepackedGpuMotionAndSubpixelCamera");
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(Seam13_ParamSsboPoolBeginRenderFramePreservesThreeFrameRingAcrossRepeatedCalls)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Seam13_ParamSsboPoolBeginRenderFramePreservesThreeFrameRingAcrossRepeatedCalls)
	{
		using namespace TdV2Pass3RedNs;
		WarpContext ctx;
		ctx.AssertReady();
		ParamSsboPoolGuard poolGuard(ctx.gpu);
		VpvGpu::ParamSsboPool& pool = poolGuard.pool;

		pool.BeginRenderFrame(10u);
		const pl_buf b0 = pool.Acquire(ctx.gpu, 256u);
		Assert::IsNotNull(b0);

		for (int subPass = 0; subPass < 5; ++subPass)
			pool.BeginRenderFrame(10u);
		const pl_buf b1 = pool.Acquire(ctx.gpu, 256u);
		Assert::IsNotNull(b1);
		Assert::AreNotEqual(reinterpret_cast<uintptr_t>(b0), reinterpret_cast<uintptr_t>(b1),
			L"SEAM-13: repeated BeginRenderFrame with identical renderKey must not advance frameGen_ or recycle b0");

		pool.BeginRenderFrame(11u);
		const pl_buf b2 = pool.Acquire(ctx.gpu, 256u);
		Assert::AreNotEqual(reinterpret_cast<uintptr_t>(b0), reinterpret_cast<uintptr_t>(b2),
			L"SEAM-13: 1 frame later (gen delta < 3), b0 remains protected");

		pool.BeginRenderFrame(12u);
		const pl_buf b3 = pool.Acquire(ctx.gpu, 256u);
		Assert::AreNotEqual(reinterpret_cast<uintptr_t>(b0), reinterpret_cast<uintptr_t>(b3),
			L"SEAM-13: 2 frames later (gen delta < 3), b0 remains protected");

		pool.BeginRenderFrame(13u);
		const pl_buf bReuse = pool.Acquire(ctx.gpu, 256u);
		Assert::IsNotNull(bReuse);
		Assert::AreEqual(reinterpret_cast<uintptr_t>(b0), reinterpret_cast<uintptr_t>(bReuse),
			L"negative control: after 3 distinct renderKey frames (10 -> 13), b0 is eligible for reuse");

		pool.Destroy(ctx.gpu);
		ctx.AssertCleanLog("Seam13_ParamSsboPoolBeginRenderFramePreservesThreeFrameRingAcrossRepeatedCalls");
	}
};
} // namespace Tests
