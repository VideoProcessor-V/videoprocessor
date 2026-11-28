// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-OPT-2: GPU per-cell diagnostic export for the 4K Step-0 harness (optimisation-track brief
// C:\dev\gemini-handoff\reviews\2026-11-28_td-opt-track-brief.md item 2). The GPU engine, asked through the same
// FrameProcessInput::exportCellDiagnostics flag as the CPU engine, returns per [band][ref slot][cell] the final blind c handed
// to the solver and the own-cell C_kk with the CPU's names, layout and NaN convention (NaN = band not solved in that cell or
// ref slot k >= K; c = 0 on an inactive reference). Off = no export binding, no readback, outputs bit-identical.
// Runs on D3D11 WARP (software adapter).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2GpuCellDiagExportNs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	// FP32 GPU vs FP64 CPU statistics: relative 2e-3 of the value plus 1e-4 code^2 absolute.
	constexpr double kRelTol = 2e-3;
	constexpr double kAbsTol = 1e-4;

	struct WarpCtx
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;

		WarpCtx()
		{
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed");
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.force_software = true;
			dp.allow_software = true;
			d3d11 = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d11, L"pl_d3d11_create (WARP) failed");
			gpu = d3d11->gpu;
			Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
			dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
		}

		~WarpCtx()
		{
			if (dispatch != nullptr)
				pl_dispatch_destroy(&dispatch);
			if (d3d11 != nullptr)
				pl_d3d11_destroy(&d3d11);
			if (log != nullptr)
				pl_log_destroy(&log);
		}

		WarpCtx(const WarpCtx&) = delete;
		WarpCtx& operator=(const WarpCtx&) = delete;
	};

	struct LumaGpuGuard
	{
		pl_gpu gpu = nullptr;
		TdV2GpuEngine engine;
		LumaGpuGuard(pl_gpu g, const Config& cfg) : gpu(g), engine(cfg) {}
		~LumaGpuGuard() { engine.Release(gpu); }
		LumaGpuGuard(const LumaGpuGuard&) = delete;
		LumaGpuGuard& operator=(const LumaGpuGuard&) = delete;
	};

	static std::wstring Msg(const char* fmt, ...)
	{
		char buf[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, ap);
		va_end(ap);
		const std::string s(buf);
		return std::wstring(s.begin(), s.end());
	}

	// Two-reference deficit scene (64x64, 4x4 cells): textured master, current = coarse + 40% / 20% of the master detail
	// bands, peaks = master + independent sigma-0.6 noise; cell 5 sees an occluded next peak (motion invalid) so the export
	// carries an inactive reference (c = 0, not NaN) next to the active one.
	struct Scene
	{
		TdV2Plane master, cur, prev, next;
		CellMotionField stillPrev, stillNext;
	};

	static void BuildScene(Scene& s, uint32_t seed)
	{
		const int w = 64, h = 64;
		s.master = TdV2Plane(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const double fx = static_cast<double>(x), fy = static_cast<double>(y);
				const double checker = (((x + y) & 1) != 0) ? -4.0 : 4.0;
				s.master.at(x, y) = 470.0 + 18.0 * std::sin(2.0 * kPi * fx / 8.0) + 14.0 * std::sin(2.0 * kPi * fy / 5.0) +
				                    9.0 * std::sin(2.0 * kPi * (fx + fy) / 16.0) + checker;
			}
		const ThreeBandPlanes mb = DecomposeActiveBands(s.master, ActiveRect::Full(w, h));
		s.cur = TdV2Plane(w, h, 0.0);
		for (size_t i = 0; i < s.cur.v.size(); ++i)
			s.cur.v[i] = mb.L.v[i] + 0.4 * mb.M.v[i] + 0.2 * mb.H.v[i];
		std::mt19937 rP(seed), rN(seed + 3u);
		std::normal_distribution<double> nd(0.0, 0.6);
		s.prev = s.master;
		s.next = s.master;
		for (size_t i = 0; i < s.prev.v.size(); ++i)
		{
			s.prev.v[i] += nd(rP);
			s.next.v[i] += nd(rN);
		}
		s.stillPrev = CellMotionField::Uniform(4, 4, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
		s.stillNext = s.stillPrev;
		s.stillNext.valid[5] = 0u;
	}

	static FrameProcessInput MakeInput(const Scene& s, uint64_t seq, bool exportDiag)
	{
		FrameProcessInput in;
		in.seq = seq;
		in.receivedY = s.cur;
		in.hasCleanSplit = true;
		in.cleanY = s.cur;
		in.prevPeak.cleanPlane = &s.prev;
		in.prevPeak.motion = &s.stillPrev;
		in.nextPeak.cleanPlane = &s.next;
		in.nextPeak.motion = &s.stillNext;
		in.exportCellDiagnostics = exportDiag;
		return in;
	}

	static Config BaseConfig(bool fable)
	{
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableLongAnchor = false;
		if (fable)
		{
			cfg.blindEstimatorMode = BlindEstimatorMode::FableEnergy;
			cfg.fableForm = FableForm::Antisymmetric;
		}
		return cfg;
	}

	struct ExportCompare
	{
		size_t nanMismatch = 0;
		size_t valueMismatch = 0;
		size_t finite = 0;
		size_t positiveC = 0;
		size_t zeroCInactive = 0;
		double worstRel = 0.0;
		std::string first;
	};

	static ExportCompare CompareExport(
		const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& cpu,
		const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& gpu, size_t numCells, bool isC)
	{
		ExportCompare r;
		for (int b = 0; b < 3; ++b)
			for (int k = 0; k < kMaxBlendRefs; ++k)
			{
				if (cpu[b][k].size() != numCells || gpu[b][k].size() != numCells)
				{
					++r.nanMismatch;
					if (r.first.empty())
						r.first = "size mismatch b=" + std::to_string(b) + " k=" + std::to_string(k) + " cpu=" +
						          std::to_string(cpu[b][k].size()) + " gpu=" + std::to_string(gpu[b][k].size());
					continue;
				}
				for (size_t ci = 0; ci < numCells; ++ci)
				{
					const double c = cpu[b][k][ci], g = gpu[b][k][ci];
					if (std::isnan(c) != std::isnan(g))
					{
						++r.nanMismatch;
						if (r.first.empty())
						{
							char buf[160];
							std::snprintf(buf, sizeof(buf), "NaN pattern b=%d k=%d cell=%zu cpu=%g gpu=%g", b, k, ci, c, g);
							r.first = buf;
						}
						continue;
					}
					if (std::isnan(c))
						continue;
					++r.finite;
					if (isC && c > 0.0)
						++r.positiveC;
					if (isC && k == 1 && ci == 5 && c == 0.0)
						++r.zeroCInactive;
					const double tol = kAbsTol + kRelTol * std::fabs(c);
					const double d = std::fabs(c - g);
					r.worstRel = (std::max)(r.worstRel, d / (std::fabs(c) + kAbsTol));
					if (!(d <= tol))
					{
						++r.valueMismatch;
						if (r.first.empty())
						{
							char buf[160];
							std::snprintf(buf, sizeof(buf), "value b=%d k=%d cell=%zu cpu=%.6f gpu=%.6f", b, k, ci, c, g);
							r.first = buf;
						}
					}
				}
			}
		return r;
	}

	TEST_CLASS(TdV2GpuCellDiagExportTests)
	{
	public:
		// =====================================================================================
		// The GPU export matches the CPU export (names, layout, NaN convention, values) under the Current and the Fable
		// estimators, including an inactive reference (c = 0) and empty ref slots k >= K (NaN).
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCellDiagExportMatchesCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCellDiagExportMatchesCpu)
		{
			WarpCtx ctx;
			Scene s;
			BuildScene(s, 1201u);
			const size_t numCells = 16u;
			for (bool fable : { false, true })
			{
				const Config cfg = BaseConfig(fable);
				const FrameProcessInput in = MakeInput(s, 1201, true);
				TdV2ReferenceEngine cpuEng(cfg);
				const FrameProcessResult cpu = cpuEng.ProcessFrame(in, nullptr);
				LumaGpuGuard g(ctx.gpu, cfg);
				const GpuProcessResult gpu = g.engine.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
				Assert::IsTrue(gpu.succeeded, Msg("%s: GPU run failed: %s", fable ? "fable" : "current", gpu.lastError.c_str()).c_str());

				const ExportCompare cc = CompareExport(cpu.diagCellC, gpu.diagCellC, numCells, true);
				const ExportCompare ck = CompareExport(cpu.diagOwnCkk, gpu.diagOwnCkk, numCells, false);
				Assert::IsTrue(cc.nanMismatch == 0 && ck.nanMismatch == 0,
					Msg("%s: export layout / NaN convention must match the CPU (c: %zu, C_kk: %zu mismatches; first: %s%s)",
					    fable ? "fable" : "current", cc.nanMismatch, ck.nanMismatch, cc.first.c_str(), ck.first.c_str()).c_str());
				Assert::IsTrue(cc.valueMismatch == 0 && ck.valueMismatch == 0,
					Msg("%s: export values must match the CPU (c: %zu, C_kk: %zu mismatches, worst rel %.2e / %.2e; first: %s%s)",
					    fable ? "fable" : "current", cc.valueMismatch, ck.valueMismatch, cc.worstRel, ck.worstRel, cc.first.c_str(), ck.first.c_str()).c_str());
				// Non-vacuity: solved cells exist, some c > 0, the occluded reference is exported as c = 0, slots k >= 2 are NaN.
				Assert::IsTrue(cc.finite >= 48u && cc.positiveC >= 8u && cc.zeroCInactive >= 1u,
					Msg("%s: export must carry solved cells (%zu finite, %zu positive c, %zu inactive-ref zeros)",
					    fable ? "fable" : "current", cc.finite, cc.positiveC, cc.zeroCInactive).c_str());
				for (int b = 0; b < 3; ++b)
					for (int k = 2; k < kMaxBlendRefs; ++k)
						for (size_t ci = 0; ci < numCells; ++ci)
							Assert::IsTrue(std::isnan(gpu.diagCellC[b][k][ci]) && std::isnan(gpu.diagOwnCkk[b][k][ci]),
								L"ref slots k >= K must be NaN on the GPU export");
			}
		}

		// =====================================================================================
		// Off by default: no export, outputs bit-identical with and without the export, same dispatch count.
		// =====================================================================================
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCellDiagExportOffIsInertAndFree)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCellDiagExportOffIsInertAndFree)
		{
			WarpCtx ctx;
			Scene s;
			BuildScene(s, 1301u);
			const Config cfg = BaseConfig(false);
			LumaGpuGuard gOff(ctx.gpu, cfg);
			LumaGpuGuard gOn(ctx.gpu, cfg);
			const GpuProcessResult off = gOff.engine.ProcessFrame(ctx.gpu, ctx.dispatch, MakeInput(s, 1301, false), nullptr, nullptr);
			const GpuProcessResult on = gOn.engine.ProcessFrame(ctx.gpu, ctx.dispatch, MakeInput(s, 1301, true), nullptr, nullptr);
			Assert::IsTrue(off.succeeded && on.succeeded, Msg("GPU runs failed: off='%s' on='%s'", off.lastError.c_str(), on.lastError.c_str()).c_str());
			for (int b = 0; b < 3; ++b)
				for (int k = 0; k < kMaxBlendRefs; ++k)
					Assert::IsTrue(off.diagCellC[b][k].empty() && off.diagOwnCkk[b][k].empty(), L"export off must leave the diagnostics empty");
			Assert::IsFalse(on.diagCellC[1][0].empty(), L"export on must fill the diagnostics");
			Assert::IsTrue(off.outputY.v == on.outputY.v && off.outputClean.v == on.outputClean.v,
				L"the export must not change the picture (bit-identical outputs)");
			Assert::IsTrue(off.dispatchCount == on.dispatchCount,
				Msg("the export must add no dispatch (off %d, on %d)", off.dispatchCount, on.dispatchCount).c_str());
		}
	};
}
}
