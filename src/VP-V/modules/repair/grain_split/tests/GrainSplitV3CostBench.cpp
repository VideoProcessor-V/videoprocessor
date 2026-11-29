// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split v3 cost bench (P10 v3, refs/116 s7): the lane kernel's seven passes (HALF+across, DOWN, STATS, REDUCE, LEVEL, NMIN, APPLY; unit 5, WAIVER-P10V5-01: 6 -> 7; unit 4, WAIVER-P10V4-01: the pass count pin 5 -> 6 is an intended change)
// timed per pass with one pl_timer per pass on the hardware GPU, on R16 planes of 1080p and 2160p, Compact and Full, with the
// lane kernel law (B = RegionEvidence::BlockSizeFor(h), scale B / 16): 20 warm-up and 120 timed frames. Also the dispatcher's
// live form (tap upload + extend + seven passes + finish) wall time. LOGS ONLY: no timing assertion (a measurement, not a gate).
// Category GpuHardware: without VP_TEST_GPU=hardware it returns at once with a log line.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/core/ProductGraph.h>
#include <VP-V/modules/control/skeleton/gpu/SkeletonGpuDispatcher.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <vprenderer/GrainPreserve.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainSplitV3CostBenchNs
{
	using namespace VpSkeleton;
	using Vpv::Skeleton::SkeletonGpuDispatcher;
	using GrainSplit::Storage;

	constexpr int kWarm = 20;
	constexpr int kTimed = 120;
	constexpr int kPasses = 7;   // WAIVER-P10V4-01: unit 4 adds the LEVEL pass (was 5); WAIVER-P10V5-01: unit 5 adds REDUCE (was 6)

	void LogLine(const std::string& s) { Logger::WriteMessage(s.c_str()); }

	std::string Fmt(const char* fmt, double a = 0, double b = 0, double c = 0, double d = 0, double e = 0, double f = 0)
	{
		char line[512];
		std::snprintf(line, sizeof line, fmt, a, b, c, d, e, f);
		return std::string(line);
	}

	pl_tex MakeTex(pl_gpu gpu, TexFormat f, int w, int h, bool hostWritable)
	{
		pl_tex_params tp{};
		tp.w = w; tp.h = h;
		tp.format = PlTexBackend::FindFormat(gpu, f);
		tp.sampleable = true; tp.storable = true; tp.host_writable = hostWritable; tp.host_readable = false;
		Assert::IsNotNull(tp.format, L"no texture format");
		pl_tex t = pl_tex_create(gpu, &tp);
		Assert::IsNotNull(t, L"cannot create the texture");
		return t;
	}

	// 10-bit codes in the high bits of a 16-bit sample (msbShift 6): a ramp with noise.
	std::vector<uint16_t> MakeCodes(int w, int h, uint32_t seed)
	{
		std::vector<uint16_t> v(static_cast<size_t>(w) * h);
		for (size_t i = 0; i < v.size(); ++i)
		{
			seed = seed * 1664525u + 1013904223u;
			const int x = static_cast<int>(i % static_cast<size_t>(w));
			v[i] = static_cast<uint16_t>(200 + (x * 600) / w + static_cast<int>((seed >> 8) % 41u) - 20);
		}
		return v;
	}

	SourceFrameView View(const std::vector<uint16_t>& codes, int w, int h, uint64_t seq)
	{
		SourceFrameView v;
		v.seq = seq; v.luma = codes.data(); v.width = static_cast<uint32_t>(w); v.height = static_cast<uint32_t>(h);
		v.strideSamples = static_cast<uint32_t>(w); v.msbShift = 6;
		return v;
	}

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	double Ms(std::chrono::steady_clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }

	struct Stat { double mean = 0, p95 = 0, peak = 0; };
	Stat StatOf(std::vector<double> v)
	{
		Stat s;
		if (v.empty()) return s;
		std::sort(v.begin(), v.end());
		double sum = 0;
		for (double x : v) sum += x;
		s.mean = sum / static_cast<double>(v.size());
		s.peak = v.back();
		s.p95 = v[(std::min)(v.size() - 1, static_cast<size_t>(static_cast<double>(v.size()) * 0.95))];
		return s;
	}
}

TEST_CLASS(GrainSplitV3CostBench)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(V3PassCosts)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V3PassCosts)
	{
		using namespace GrainSplitV3CostBenchNs;
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "V3PassCosts",
			ExtendedRangeGpuProbe::OnHardwareGpu(), "needs VP_TEST_GPU=hardware"))
			return;
		TargetLutGpuFixture fixture;
		Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = fixture.Gpu();
		pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
		Assert::IsNotNull(dispatch, L"dispatch");

		const int sizes[2][2] = { { 1920, 1080 }, { 3840, 2160 } };
		for (const auto& sz : sizes)
		{
			const int w = sz[0], h = sz[1];
			const Dims dims{ static_cast<uint32_t>(w), static_cast<uint32_t>(h) };
			const int B = RegionEvidence::BlockSizeFor(h);
			const std::vector<uint16_t> codes = MakeCodes(w, h, 7u);
			pl_tex plane = MakeTex(gpu, TexFormat::R16, w, h, true);
			std::vector<uint16_t> scratch;
			Assert::IsTrue(VpLaneProducts::UploadTapRows(gpu, plane, View(codes, w, h, 1), 0, static_cast<uint32_t>(h), scratch), L"tap upload");

			for (Storage storage : { Storage::Compact, Storage::Full })
			{
				VpLaneProducts::GrainSplitKernel kernel(storage);
				Assert::AreEqual(static_cast<uint32_t>(kPasses), static_cast<uint32_t>(kernel.Steps(dims)), L"seven steps");
				const ProductTexLayout layout = kernel.Layout(dims);
				std::vector<pl_tex> outs;
				for (const TexTerm& t : layout.terms)
				{
					const uint32_t tw = t.absW ? t.absW : (dims.width + (1u << t.shift) - 1u) >> t.shift;
					const uint32_t th = t.absH ? t.absH : (dims.height + (1u << t.shift) - 1u) >> t.shift;
					outs.push_back(MakeTex(gpu, t.fmt, static_cast<int>(tw), static_cast<int>(th), false));
				}
				pl_timer timers[kPasses] = {};
				for (int s = 0; s < kPasses; ++s) timers[s] = pl_timer_create(gpu);

				VpLaneProducts::KernelContext c;
				c.gpu = gpu; c.dispatch = dispatch; c.id = kP10GrainSplit; c.dims = dims; c.extended = plane; c.tap = plane;
				for (size_t i = 0; i < outs.size(); ++i) c.out[i] = outs[i];
				c.outCount = outs.size();

				std::vector<double> perPass[kPasses], total, wall;
				for (int f = -kWarm; f < kTimed; ++f)
				{
					c.seq = static_cast<uint64_t>(f + kWarm + 10);
					const auto t0 = std::chrono::steady_clock::now();
					for (uint32_t s = 0; s < static_cast<uint32_t>(kPasses); ++s)
					{
						c.timer = timers[s];
						Assert::IsTrue(kernel.Step(c, s), L"kernel step");
					}
					pl_gpu_finish(gpu);
					const double wms = Ms(std::chrono::steady_clock::now() - t0);
					double sumMs = 0;
					double passMs[kPasses] = {};
					for (int s = 0; s < kPasses; ++s)
					{
						uint64_t ns, sum = 0;
						while ((ns = pl_timer_query(gpu, timers[s])) != 0) sum += ns;
						passMs[s] = static_cast<double>(sum) / 1.0e6;
						sumMs += passMs[s];
					}
					if (f >= 0)
					{
						for (int s = 0; s < kPasses; ++s) perPass[s].push_back(passMs[s]);
						total.push_back(sumMs);
						wall.push_back(wms);
					}
				}
				const char* name = storage == Storage::Full ? "Full" : "Compact";
				static const char* kPassName[kPasses] = { "HALF+across", "DOWN", "STATS", "REDUCE", "LEVEL", "NMIN", "APPLY" };
				for (int s = 0; s < kPasses; ++s)
				{
					const Stat st = StatOf(perPass[s]);
					LogLine(Fmt("V3 cost %.0fx%.0f B %.0f ", w, h, B) + name + " pass " + std::to_string(s) + " " + kPassName[s] +
						Fmt(": gpu ms mean %.4f p95 %.4f max %.4f", st.mean, st.p95, st.peak));
				}
				const Stat tt = StatOf(total), ww = StatOf(wall);
				Assert::IsTrue(std::isfinite(tt.mean) && tt.mean > 0.0, L"GPU total mean ms must be finite and positive");
				Assert::IsTrue(std::isfinite(ww.mean) && ww.mean > 0.0, L"wall total mean ms must be finite and positive");
				LogLine(Fmt("V3 cost %.0fx%.0f B %.0f ", w, h, B) + name + Fmt(" TOTAL (%.0f frames): gpu ms mean %.4f p95 %.4f max %.4f", kTimed, tt.mean, tt.p95, tt.peak) +
					Fmt("; wall ms (7 passes + finish) mean %.4f p95 %.4f max %.4f", ww.mean, ww.p95, ww.peak));

				for (int s = 0; s < kPasses; ++s) pl_timer_destroy(gpu, &timers[s]);
				for (pl_tex& t : outs) pl_tex_destroy(gpu, &t);
				kernel.Release(gpu);
			}

			// The dispatcher's live form: tap upload + extend + seven passes + finish, wall time per frame (Compact: the default).
			{
				SkeletonGpuDispatcher disp(gpu, false);
				disp.AddKernel(std::unique_ptr<VpLaneProducts::IProductKernel>(new VpLaneProducts::GrainSplitKernel(Storage::Compact)));
				Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts(true));
				ConsumerDecl cd;
				cd.id = 1;
				AddConsume(cd, kP10GrainSplit);
				GraphSettings gs;
				gs.dims = dims; gs.queueDepth = 4; gs.laneLead = 1;
				Graph graph = BuildGraph(reg, std::vector<ConsumerDecl>{ cd }, gs);
				TierPlan plan;
				TierEntry e;
				e.id = kP10GrainSplit; e.backend = Backend::GpuCompute; e.grant = Grant::Lane;
				plan.entries.push_back(e);
				const bool configured = disp.Configure(graph, reg, plan, dims);
				if (!configured) LogLine(std::string("V3 cost dispatcher configure failed: ") + disp.LastError());
				Assert::IsTrue(configured, L"dispatcher configure (live form)");
				if (configured)
				{
					const Node* node = nullptr;
					for (const Node& n : graph.nodes)
						if (n.id == kP10GrainSplit) node = &n;
					Assert::IsNotNull(node, L"graph node");
					disp.SetLiveSourceForTesting([&codes, w, h](uint64_t seq, SourceFrameView* o) { *o = View(codes, w, h, seq); return true; });
					std::vector<double> wall;
					for (int f = -kWarm; f < kTimed; ++f)
					{
						const auto t0 = std::chrono::steady_clock::now();
						const bool ok = disp.DispatchLive(*node, static_cast<uint64_t>(f + kWarm + 20), 0, Header(), 0u);
						pl_gpu_finish(gpu);
						const double wms = Ms(std::chrono::steady_clock::now() - t0);
						Assert::IsTrue(ok, L"DispatchLive");
						if (f >= 0) wall.push_back(wms);
					}
					const Stat st = StatOf(wall);
					LogLine(Fmt("V3 cost %.0fx%.0f B %.0f ", w, h, B) + "Compact live form (tap upload + extend + 7 passes + finish): wall ms" +
						Fmt(" mean %.4f p95 %.4f max %.4f; dispatcher LastPassMs %.4f", st.mean, st.p95, st.peak, disp.LastPassMs(kP10GrainSplit)));
				}
				disp.Release();
			}
			pl_tex_destroy(gpu, &plane);
		}
		pl_dispatch_destroy(&dispatch);
	}

	// B12 step 1 (W6 fix, 11-29; LOGS ONLY, no assertion on time): the cost of the grain split made by the VARIANT OWNER at the
	// debander's key (GrainSplitVariantOwner.h Fill; VpDebander.cpp splitScale = GrainPreserve::GrainScale(plane lines), which is
	// 1.0 up to 2160 lines, so B = BlockFor(1.0) = 16), Full storage, per pass with one pl_timer per Splitter step, for the luma
	// plane and the two v210 4:2:2 chroma components (one RG16 plane, components 0 and 1, isChroma). At 4K the lane slot runs the
	// split at B 32 / scale 2.0 (V3PassCosts above), so this cost comes ON TOP of the lane's when both run (A5 11-29, B7 M-5).
	// Also the context entry (Splitter::Compute(OwnerGpuContext&): every texture allocated per fill, as production) wall per fill.
	// Steady clocks: VP_P10_WARMUP_S seconds of warm-up per arm (default 20), VP_P10_FRAMES timed frames (default 120).
	BEGIN_TEST_METHOD_ATTRIBUTE(B12OwnerFillCosts)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(B12OwnerFillCosts)
	{
		using namespace GrainSplitV3CostBenchNs;
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, "B12OwnerFillCosts",
			ExtendedRangeGpuProbe::OnHardwareGpu(), "needs VP_TEST_GPU=hardware"))
			return;
		auto envNum = [](const char* name, double def) {
			char* v = nullptr; size_t n = 0;
			double r = def;
			if (_dupenv_s(&v, &n, name) == 0 && v != nullptr) { if (*v) r = std::atof(v); std::free(v); }
			return r;
		};
		const double warmS = envNum("VP_P10_WARMUP_S", 20.0);
		const int timed = (std::max)(1, static_cast<int>(envNum("VP_P10_FRAMES", kTimed)));
		TargetLutGpuFixture fixture;
		Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = fixture.Gpu();
		pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
		Assert::IsNotNull(dispatch, L"dispatch");
		const GrainSplit::Params law = GrainSplit::DefaultParams();   // sourceBits 10: the bench planes are 10-bit codes
		const double scale = GrainPreserve::GrainScale(2160.0);       // the debander's scale at <= 2160 lines
		const int B = GrainSplit::Gpu::BlockFor(scale);
		constexpr int kSteps = static_cast<int>(GrainSplit::Gpu::Splitter::StepCount());
		static const char* kPassName[kSteps] = { "HALF+across", "DOWN", "STATS", "REDUCE", "LEVEL", "NMIN", "APPLY" };
		LogLine(Fmt("B12 owner fill law: scale %.3f B %.0f, warm-up %.0f s, %.0f timed frames", scale, B, warmS, timed));

		struct Arm { int w, h; bool chroma; int component; const char* name; };
		const Arm arms[] = {
			{ 3840, 2160, false, 0, "4K luma" }, { 1920, 2160, true, 0, "4K Cb (4:2:2)" }, { 1920, 2160, true, 1, "4K Cr (4:2:2)" },
			{ 1920, 1080, false, 0, "1080p luma" }, { 960, 1080, true, 0, "1080p Cb (4:2:2)" }, { 960, 1080, true, 1, "1080p Cr (4:2:2)" } };
		for (const Arm& a : arms)
		{
			const std::vector<uint16_t> codes = MakeCodes(a.w * (a.chroma ? 2 : 1), a.h, 11u + static_cast<uint32_t>(a.component));
			pl_tex plane = MakeTex(gpu, a.chroma ? TexFormat::RG16 : TexFormat::R16, a.w, a.h, true);
			std::vector<uint16_t> shifted(codes.size());
			for (size_t i = 0; i < codes.size(); ++i) shifted[i] = static_cast<uint16_t>(codes[i] << 6);   // 10-bit in 16 (msbShift 6)
			pl_tex_transfer_params tr{};
			tr.tex = plane; tr.ptr = shifted.data(); tr.row_pitch = static_cast<size_t>(a.w) * (a.chroma ? 4u : 2u);
			Assert::IsTrue(pl_tex_upload(gpu, &tr), L"plane upload");
			pl_gpu_finish(gpu);
			const double cu = 64.0 / 65535.0;   // one 10-bit code in a 16-bit unorm sample with msbShift 6
			GrainSplit::Gpu::Options o;
			o.storage = Storage::Full;
			o.isChroma = a.chroma;
			pl_timer timers[kSteps] = {};
			for (int s = 0; s < kSteps; ++s) timers[s] = pl_timer_create(gpu);
			GrainSplit::Gpu::Splitter splitter;
			std::vector<double> perPass[kSteps], total, wall;
			const auto warmStart = std::chrono::steady_clock::now();
			for (uint64_t f = 0;; ++f)
			{
				const bool warming = std::chrono::duration<double>(std::chrono::steady_clock::now() - warmStart).count() < warmS;
				if (!warming && static_cast<int>(total.size()) >= timed) break;
				o.seq = f + 1;
				const auto t0 = std::chrono::steady_clock::now();
				for (int s = 0; s < kSteps; ++s)
				{
					o.timer = timers[s];
					Assert::IsTrue(splitter.Step(gpu, dispatch, plane, a.component, cu, scale, B, law, o, static_cast<uint32_t>(s)),
						Wide(splitter.LastError()).c_str());
				}
				pl_gpu_finish(gpu);
				const double wms = Ms(std::chrono::steady_clock::now() - t0);
				double passMs[kSteps] = {}, sumMs = 0;
				for (int s = 0; s < kSteps; ++s)
				{
					uint64_t ns, sum = 0;
					while ((ns = pl_timer_query(gpu, timers[s])) != 0) sum += ns;
					passMs[s] = static_cast<double>(sum) / 1.0e6;
					sumMs += passMs[s];
				}
				if (!warming)
				{
					for (int s = 0; s < kSteps; ++s) perPass[s].push_back(passMs[s]);
					total.push_back(sumMs);
					wall.push_back(wms);
				}
			}
			const std::string tag = std::string("B12 owner fill ") + a.name + Fmt(" %.0fx%.0f B %.0f Full", a.w, a.h, B);
			for (int s = 0; s < kSteps; ++s)
			{
				const Stat st = StatOf(perPass[s]);
				LogLine(tag + " pass " + std::to_string(s) + " " + kPassName[s] + Fmt(": gpu ms mean %.4f p95 %.4f max %.4f", st.mean, st.p95, st.peak));
			}
			const Stat tt = StatOf(total), ww = StatOf(wall);
			Assert::IsTrue(std::isfinite(tt.mean) && tt.mean > 0.0, L"GPU total mean ms must be finite and positive");
			LogLine(tag + Fmt(" TOTAL (%.0f frames): gpu ms mean %.4f p95 %.4f max %.4f", timed, tt.mean, tt.p95, tt.peak) +
				Fmt("; wall ms (7 steps + finish) mean %.4f p95 %.4f max %.4f", ww.mean, ww.p95, ww.peak));
			for (int s = 0; s < kSteps; ++s) pl_timer_destroy(gpu, &timers[s]);
			splitter.Release(gpu);

			// The production entry: Compute through a fill's GPU context (seven textures allocated per fill), wall per fill.
			{
				Vpv::Skeleton::OwnerGpuDevice device(gpu);
				const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(a.w, a.h, B, law);
				std::vector<double> ctxWall;
				for (int f = -kWarm; f < timed; ++f)
				{
					const auto t0 = std::chrono::steady_clock::now();
					{
						VpSkeleton::OwnerGpuContext ctx(&device, shapes.Bytes());
						GrainSplit::Gpu::Splitter cs;
						GrainSplit::Gpu::ContextHold hold;
						Assert::IsTrue(cs.Compute(ctx, plane, a.component, cu, scale, B, law, static_cast<uint64_t>(f + kWarm + 1), hold,
							0, 0, 0, 0, a.chroma), Wide(cs.LastError()).c_str());
						pl_gpu_finish(gpu);
					}
					device.FlushReleases();
					if (f >= 0) ctxWall.push_back(Ms(std::chrono::steady_clock::now() - t0));
				}
				const Stat cw = StatOf(ctxWall);
				LogLine(tag + Fmt(" context entry (allocate + 7 passes + finish): wall ms mean %.4f p95 %.4f max %.4f", cw.mean, cw.p95, cw.peak));
				device.Release();
			}
			pl_tex_destroy(gpu, &plane);
		}
		pl_dispatch_destroy(&dispatch);
	}
};
