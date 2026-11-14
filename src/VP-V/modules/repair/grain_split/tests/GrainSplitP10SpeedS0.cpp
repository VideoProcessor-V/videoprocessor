// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P10-SPEED S0 (design-P10-speed s4 S0; no product change). New tests only; no existing test is touched.
//   P10SpeedHardwareV5Pins   the NVIDIA hardware FNV-1a 64 of (product, blocks) of the V5ChunkedStatsEqualsUnit4 cases (same planes,
//                            same seeds, Full and Compact), recorded at r2/job1-b2 6aa5448cd. Asserted ONLY when the adapter's
//                            DXGI user-mode driver version equals kPinnedDriver; on another driver (or WARP) it logs the hashes and
//                            asserts nothing. The WARP pins stay in V5ChunkedStatsEqualsUnit4.
//   P10SpeedHalfAnomaly      GpuHardware, logs only: HALF timed twice back to back after an untimed dummy compute pass, 1080p and
//                            2160p, to separate the 4K HALF cost (1.355 ms vs 0.083 ms at 1080p, 16x the work for 16x the time) from a
//                            first-pass or clock artefact.
//   P10SpeedDownLiteralTaps  GpuHardware, logs only: the DOWN pass with today's weight-function arrays (copied text) against the same
//                            pass with generated literal taps (same %.9g literals, same order, same expression shape); ms for both
//                            (interleaved) and bit equality of the outputs. The bit equality is asserted (it is the C1 identity claim).
// No timing assertion; no pin or expectation of an existing test is changed (rules 12, 19, 28).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainSplitP10SpeedS0Ns
{
	using GrainSplit::Plane;
	using GrainSplit::Storage;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kCodeUnit = 64.0 / 65535.0;   // 10-bit codes in a 16-bit plane, 1/64-code steps (as the sibling grain split tests)

	void LogF(const char* fmt, double a = 0, double b = 0, double c = 0, double d = 0, double e = 0, double f = 0)
	{
		char line[448];
		std::snprintf(line, sizeof line, fmt, a, b, c, d, e, f);
		Logger::WriteMessage(line);
	}
	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// Luma in codes: left third a flat gradient, middle third fine texture, right third structure (a rectangle and a diagonal
	// edge); grain (sigma 2 codes) everywhere; quantised to 1/64 code like the GPU plane.
	Plane MakePlane(int w, int h, uint32_t seed)
	{
		Plane p(w, h);
		std::mt19937 g(seed);
		std::normal_distribution<double> noise(0.0, 2.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				double v;
				if (x < w / 3)
					v = 250.0 + 0.4 * x + 0.3 * y;
				else if (x < 2 * w / 3)
					v = 350.0 + 14.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.5) + 9.0 * std::sin(2.0 * kPi * (x + y) / 9.0);
				else
				{
					const double rx0 = 0.72 * w, rx1 = 0.92 * w, ry0 = 0.2 * h, ry1 = 0.8 * h;
					const double inX = 0.5 * (std::tanh((x - rx0) / 0.7) - std::tanh((x - rx1) / 0.7));
					const double inY = 0.5 * (std::tanh((y - ry0) / 0.7) - std::tanh((y - ry1) / 0.7));
					v = 300.0 + 250.0 * inX * inY + 80.0 * std::tanh((x * 0.6 + y * 0.8 - 0.70 * w) / 0.9);
				}
				v += noise(g);
				p.at(x, y) = std::round((std::min)(1023.0, (std::max)(0.0, v)) * 64.0) / 64.0;
			}
		return p;
	}

	struct GpuDevice
	{
		pl_log log = nullptr;
		pl_d3d11 d3d11 = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string name;
		~GpuDevice()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create()
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_ERR;
			lp.log_cb = [](void*, enum pl_log_level, const char* msg) { Logger::WriteMessage((std::string("libplacebo: ") + msg).c_str()); };
			log = pl_log_create(PL_API_VER, &lp);
			const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			Logger::WriteMessage(("grain split v3 GPU tests on: " + name).c_str());
			d3d11 = pl_d3d11_create(log, &params);
			if (!d3d11) return false;
			dispatch = pl_dispatch_create(log, d3d11->gpu);
			return dispatch != nullptr;
		}
		pl_gpu Gpu() const { return d3d11->gpu; }
	};

	pl_tex UploadLuma(pl_gpu gpu, const Plane& y)
	{
		std::vector<uint16_t> data(y.v.size());
		for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(y.v[i] * 64.0))));
		pl_tex_params p{};
		p.w = y.w; p.h = y.h; p.format = pl_find_named_fmt(gpu, "r16"); p.sampleable = true; p.initial_data = data.data();
		return pl_tex_create(gpu, &p);
	}

	// RG16 unorm texture: channel 0 = noise (a deterministic pattern unrelated to the plane), channel 1 = the plane.
	pl_tex UploadLumaInChannel1(pl_gpu gpu, const Plane& y)
	{
		std::vector<uint16_t> data(y.v.size() * 2);
		for (size_t i = 0; i < y.v.size(); ++i)
		{
			data[i * 2] = static_cast<uint16_t>((i * 2654435761u) >> 16);
			data[i * 2 + 1] = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(y.v[i] * 64.0))));
		}
		pl_tex_params p{};
		p.w = y.w; p.h = y.h; p.format = pl_find_named_fmt(gpu, "rg16"); p.sampleable = true; p.initial_data = data.data();
		return pl_tex_create(gpu, &p);
	}

	// Any sampleable texture as four floats per texel (unorm and half textures come back normalised / widened): a compute pass
	// copies it into a host-readable rgba32f storage texture.
	std::vector<float> DownloadRGBA(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
	{
		if (!tex) return {};
		pl_tex_params rp{};
		rp.w = tex->params.w; rp.h = tex->params.h; rp.format = VpvGpu::FloatFormat(gpu, 4); rp.host_readable = true; rp.storable = true;
		pl_tex readable = pl_tex_create(gpu, &rp);
		if (!readable) return {};
		const pl_shader_desc d[2] = { VpvGpu::Sampled("src", tex), VpvGpu::Storage("dst", readable) };
		VpvGpu::Pass(dispatch, "test copy", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y) imageStore(dst, p, texelFetch(src, p, 0));
)GLSL", d, 2, nullptr, 0, (rp.w + 15) / 16, (rp.h + 15) / 16, 0);
		std::vector<float> v(static_cast<size_t>(rp.w) * rp.h * 4);
		pl_tex_transfer_params tr{}; tr.tex = readable; tr.ptr = v.data();
		const bool ok = pl_tex_download(gpu, &tr);
		pl_tex_destroy(gpu, &readable);
		if (!ok) v.clear();
		return v;
	}

	// The product of one run, read back: Full: a = (s1, s2, f, base) per texel, b empty; Compact: a = (s1, s2, -, -),
	// b = (f, base x codeUnit, -, -). blocks = (N, e3, e1, e2) per block in Compact; Full carries (N, e3, 0, 0).
	struct Product
	{
		bool ok = false;
		std::string error;
		bool compact = false;
		int w = 0, h = 0, bw = 0, bh = 0;
		std::vector<float> a, b, blocks;
	};

	// One run on the device: Splitter::Compute, or (stepLoop) the six Step calls with the same arguments.
	Product Run(GpuDevice& dev, pl_tex tex, int B, double scale, Storage storage, bool stepLoop = false, uint32_t component = 0)
	{
		Product r;
		pl_gpu gpu = dev.Gpu();
		GrainSplit::Gpu::Splitter splitter;
		GrainSplit::Gpu::Options o;
		o.storage = storage;
		bool ok = true;
		if (stepLoop)
		{
			for (uint32_t s = 0; s < GrainSplit::Gpu::Splitter::StepCount() && ok; ++s)
				ok = splitter.Step(gpu, dev.dispatch, tex, component, kCodeUnit, scale, B, GrainSplit::Params(), o, s);
		}
		else
			ok = splitter.Compute(gpu, dev.dispatch, tex, component, kCodeUnit, scale, B, GrainSplit::Params(), o);
		r.ok = ok;
		r.error = splitter.LastError();
		if (ok)
		{
			const GrainSplit::Gpu::Frame& f = splitter.Out();
			r.compact = GrainSplit::Gpu::Compact(&f);
			r.w = f.w; r.h = f.h; r.bw = f.bw; r.bh = f.bh;
			r.a = DownloadRGBA(gpu, dev.dispatch, f.split);
			if (r.compact) r.b = DownloadRGBA(gpu, dev.dispatch, f.splitB);
			r.blocks = DownloadRGBA(gpu, dev.dispatch, f.blocks);
		}
		splitter.Release(gpu);
		return r;
	}


	bool SameBits(const std::vector<float>& x, const std::vector<float>& y)
	{
		return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size() * sizeof(float)) == 0);
	}

	// The driver the hardware pins below were recorded on: DXGI user-mode driver version of the NVIDIA adapter (WMI DriverVersion
	// 32.0.16.1060 = NVIDIA 610.60 on the laptop's RTX 3050 Ti).
	const char* const kPinnedDriver = "32.0.16.1060";

	std::string DriverVersion()
	{
		const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(nullptr);
		using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
		HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
		const auto create = dxgi ? reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
		IDXGIFactory1* factory = nullptr;
		std::string out = "unknown";
		if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
		{
			IDXGIAdapter1* adapter = nullptr;
			for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
			{
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.AdapterLuid.LowPart == params.adapter_luid.LowPart &&
					desc.AdapterLuid.HighPart == params.adapter_luid.HighPart)
				{
					LARGE_INTEGER v{};
					if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v)))
					{
						char text[64];
						std::snprintf(text, sizeof text, "%u.%u.%u.%u", static_cast<unsigned>(HIWORD(v.HighPart)), static_cast<unsigned>(LOWORD(v.HighPart)),
							static_cast<unsigned>(HIWORD(v.LowPart)), static_cast<unsigned>(LOWORD(v.LowPart)));
						out = text;
					}
					adapter->Release();
					break;
				}
				adapter->Release();
			}
			factory->Release();
		}
		return out;
	}

	double Mean(const std::vector<double>& v)
	{
		if (v.empty()) return 0;
		double s = 0;
		for (double x : v) s += x;
		return s / static_cast<double>(v.size());
	}
	double P95(std::vector<double> v)
	{
		if (v.empty()) return 0;
		std::sort(v.begin(), v.end());
		return v[(std::min)(v.size() - 1, static_cast<size_t>(static_cast<double>(v.size()) * 0.95))];
	}

	// The summed pl_timer results of one timer, in ms (0 if none ready).
	double TimerMs(pl_gpu gpu, pl_timer t)
	{
		uint64_t ns, sum = 0;
		while ((ns = pl_timer_query(gpu, t)) != 0) sum += ns;
		return static_cast<double>(sum) / 1.0e6;
	}

	// An untimed trivial compute dispatch (a "dummy first pass": pipeline / clock warm-up) into a small rgba32f texture.
	bool DummyPass(GpuDevice& dev, pl_tex dst)
	{
		const pl_shader_desc d[1] = { VpvGpu::Storage("dst", dst) };
		return VpvGpu::Pass(dev.dispatch, "P10S0 dummy", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < imageSize(dst).x && p.y < imageSize(dst).y) imageStore(dst, p, vec4(float(p.x), float(p.y), 0.0, 1.0));
)GLSL", d, 1, nullptr, 0, (dst->params.w + 15) / 16, (dst->params.h + 15) / 16, 0);
	}

	// DOWN (GrainSplitGpu.cpp DOWN_HEADER / DOWN_BODY, copied; the production text is not exported). Variant A: the weight
	// functions wb(k) / w6(k) as built by WeightsGlsl (const array + indexed return). Variant B: the same loops fully unrolled
	// with the same %.9g literals in the same order, same expression `acc += LIT * s_c[...]`.
	const char* const kDownHeader = R"GLSL(
#define TC 16
#define TR 64
#define SH (TR + 2 * RL)
shared vec2 s_c[SH * TC];
)GLSL";
	const char* const kDownBodyHead = R"GLSL(
uint li = gl_LocalInvocationIndex;
ivec2 lid = ivec2(gl_LocalInvocationID.xy);
ivec2 org = ivec2(gl_WorkGroupID.xy) * ivec2(TC, TR);
for (uint i = li; i < uint(SH * TC); i += 256u) {
    int r = int(i / uint(TC)), c = int(i % uint(TC));
    ivec2 q = ivec2(clamp(org.x + c, 0, GS_HW - 1), clamp(org.y - RL + r, 0, GS_HH - 1));
    s_c[i] = texelFetch(tmp, q, 0).xy;
}
barrier();
for (int s = 0; s < TR / 16; s++) {
    int ry = lid.y + 16 * s;
    ivec2 q = org + ivec2(lid.x, ry);
    if (q.x < GS_HW && q.y < GS_HH) {
        float ab = 0.0, a6 = 0.0;
)GLSL";
	const char* const kDownBodyTail = R"GLSL(
        imageStore(low_out, q, vec4(ab, a6, 0.0, 0.0));
    }
}
)GLSL";

	std::string WeightsFn(const char* name, const char* radiusName, int r, const std::vector<double>& w)
	{
		return VpvGpu::DefineInt(radiusName, r) + "float " + name + "(int k)\n{\n    " +
			VpvGpu::ConstArray("w", 2 * r + 1, [&](int i) { return w[static_cast<size_t>(i)]; }) + "    return w[k + " + radiusName + "];\n}\n";
	}
}

TEST_CLASS(GrainSplitP10SpeedS0)
{
public:
	// Hardware pins of the V5 cases (recorded from the 6aa5448cd hardware run, build-queue log 20261114-180611-L-B2-hw2-test.log).
	BEGIN_TEST_METHOD_ATTRIBUTE(P10SpeedHardwareV5Pins)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(P10SpeedHardwareV5Pins)
	{
		using namespace GrainSplitP10SpeedS0Ns;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const bool warp = dev.name.find("WARP") != std::string::npos || dev.name.find("Basic Render") != std::string::npos;
		if (warp)
		{
			Logger::WriteMessage("P10S hardware pins: WARP device, nothing asserted (the WARP pins live in V5ChunkedStatsEqualsUnit4)");
			return;
		}
		const std::string driver = DriverVersion();
		const bool match = driver == kPinnedDriver;
		Logger::WriteMessage(("P10S hardware pins: adapter '" + dev.name + "', driver " + driver + ", pinned driver " + kPinnedDriver +
			(match ? ": pins ASSERTED" : ": driver differs, hashes logged only")).c_str());
		struct Case { int w, h, B; uint64_t full, compact; };
		const Case cases[] = {
			{ 1280, 720, 8, 0xff619594523a3d0bull, 0x01fa7eef5ea2f2adull },
			{ 1920, 1080, 16, 0xc015fed3a0cdef4cull, 0x83335e513d9c0ed3ull },
			{ 3840, 2160, 32, 0x58afa875273b7c68ull, 0x606647a62299ca09ull },
			{ 1031, 587, 64, 0x81e7e36c3b067af3ull, 0xe96cce80a0e6215bull },
			{ 257, 143, 32, 0x3d678a2b3876e1d9ull, 0x1faa6d4f7221a477ull },
		};
		auto fnv = [](uint64_t h, const std::vector<float>& v) {
			const unsigned char* b = reinterpret_cast<const unsigned char*>(v.data());
			for (size_t i = 0; i < v.size() * sizeof(float); ++i) { h ^= b[i]; h *= 1099511628211ull; }
			return h;
		};
		bool all = true;
		for (const Case& cs : cases)
		{
			const Plane y = MakePlane(cs.w, cs.h, 401u + static_cast<uint32_t>(cs.B));
			pl_tex tex = UploadLuma(gpu, y);
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Product p = Run(dev, tex, cs.B, cs.B / 16.0, storage, false);
				Assert::IsTrue(p.ok, Wide(p.error).c_str());
				const uint64_t h = fnv(fnv(fnv(14695981039346656037ull, p.a), p.b), p.blocks);
				const uint64_t pin = st == 0 ? cs.full : cs.compact;
				char line[256];
				std::snprintf(line, sizeof line, "P10S hw pin %dx%d B %d %s: hash 0x%016llx pin 0x%016llx (%s)", cs.w, cs.h, cs.B,
					st == 0 ? "full" : "compact", static_cast<unsigned long long>(h), static_cast<unsigned long long>(pin), h == pin ? "equal" : "DIFFERENT");
				Logger::WriteMessage(line);
				if (h != pin) all = false;
			}
			pl_tex_destroy(gpu, &tex);
		}
		if (match)
			Assert::IsTrue(all, L"hardware output is bit-identical to the recorded hardware hashes on the pinned driver");
	}

	// The generated STATS taps (unit 6) against the law's own weights at the 1080p and 4K scales: the same %.9g literals, the
	// terms in k order (g1_row: one line per tap; g1_col: for each of the four output rows the literals ascend in k).
	TEST_METHOD(P10SpeedStatsTapTextIsTheLaw)
	{
		const GrainSplit::Params prm;
		for (double scale : { 1.0, 2.0 })
		{
			const double sigma = prm.sigmaFine * scale;
			const int r = GrainSplit::Gpu::GaussRadius(sigma);
			const std::string t = GrainSplit::Gpu::StatsTapsGlsl(sigma);
			std::string row = "float g1_row(int o)\n{\n    float acc = 0.0;\n";
			for (int j = 0; j <= 2 * r; ++j)
				row += "    acc += " + VpvGpu::Num(GrainSplit::Gpu::GaussWeight(j - r, sigma)) + " * s_u[o + " + std::to_string(j) + "];\n";
			row += "    return acc;\n}\n";
			Assert::IsTrue(t.compare(0, row.size(), row) == 0, L"g1_row is the literal taps of the law, in k order");
			const size_t col = t.find("vec4 g1_col(int o)");
			Assert::IsTrue(col != std::string::npos);
			const char* const comp[4] = { "x", "y", "z", "w" };
			for (int j = 0; j < 4; ++j)
			{
				std::string want;
				for (int k = -r; k <= r; ++k)
					want += std::string("    a.") + comp[j] + " += " + VpvGpu::Num(GrainSplit::Gpu::GaussWeight(k, sigma)) + " * v;\n";
				std::string got;
				const std::string key = std::string("    a.") + comp[j] + " += ";
				for (size_t at = t.find(key, col); at != std::string::npos; at = t.find(key, at + 1))
					got += t.substr(at, t.find('\n', at) - at + 1);
				Assert::AreEqual(want, got, L"g1_col: the four-row taps, each output in k order");
			}
		}
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(P10SpeedHalfAnomaly)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(P10SpeedHalfAnomaly)
	{
		using namespace GrainSplitP10SpeedS0Ns;
		if (!ExtendedRangeGpuProbe::OnHardwareGpu())
		{
			Logger::WriteMessage("P10S HALF anomaly: not on a hardware GPU (VP_TEST_GPU=hardware): no measurement");
			return;
		}
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		pl_tex_params dp{};
		dp.w = 256; dp.h = 256; dp.format = VpvGpu::FloatFormat(gpu, 4); dp.storable = true; dp.sampleable = true;
		pl_tex dummy = pl_tex_create(gpu, &dp);
		Assert::IsNotNull(dummy, L"dummy texture");
		const int sizes[2][2] = { { 1920, 1080 }, { 3840, 2160 } };
		for (const auto& sz : sizes)
		{
			const int w = sz[0], h = sz[1];
			const int B = RegionEvidence::BlockSizeFor(h);
			const Plane y = MakePlane(w, h, 401u + static_cast<uint32_t>(B));
			pl_tex tex = UploadLuma(gpu, y);
			Assert::IsNotNull(tex, L"upload");
			GrainSplit::Gpu::Splitter splitter;
			pl_timer tA = pl_timer_create(gpu), tB = pl_timer_create(gpu), tC = pl_timer_create(gpu);
			std::vector<double> a, b, c;
			// Per frame: untimed dummy pass, then HALF three times back to back (A = the first HALF after the dummy, B and C
			// the repeats). The order is fixed; the three means are compared.
			for (int f = -20; f < 120; ++f)
			{
				Assert::IsTrue(DummyPass(dev, dummy), L"dummy pass");
				GrainSplit::Gpu::Options o;
				o.storage = Storage::Compact;
				o.timer = tA;
				Assert::IsTrue(splitter.Step(gpu, dev.dispatch, tex, 0, kCodeUnit, B / 16.0, B, GrainSplit::Params(), o, 0), Wide(splitter.LastError()).c_str());
				o.timer = tB;
				Assert::IsTrue(splitter.Step(gpu, dev.dispatch, tex, 0, kCodeUnit, B / 16.0, B, GrainSplit::Params(), o, 0), Wide(splitter.LastError()).c_str());
				o.timer = tC;
				Assert::IsTrue(splitter.Step(gpu, dev.dispatch, tex, 0, kCodeUnit, B / 16.0, B, GrainSplit::Params(), o, 0), Wide(splitter.LastError()).c_str());
				pl_gpu_finish(gpu);
				const double ma = TimerMs(gpu, tA), mb = TimerMs(gpu, tB), mc = TimerMs(gpu, tC);
				if (f >= 0) { a.push_back(ma); b.push_back(mb); c.push_back(mc); }
			}
			LogF("P10S HALF %.0fx%.0f B %.0f: first after dummy mean %.4f ms p95 %.4f", w, h, B, Mean(a), P95(a));
			LogF("P10S HALF %.0fx%.0f repeat 1: mean %.4f p95 %.4f; repeat 2: mean %.4f p95 %.4f", w, h, Mean(b), P95(b), Mean(c), P95(c));
			pl_timer_destroy(gpu, &tA); pl_timer_destroy(gpu, &tB); pl_timer_destroy(gpu, &tC);
			splitter.Release(gpu);
			pl_tex_destroy(gpu, &tex);
		}
		pl_tex_destroy(gpu, &dummy);
	}

	// DOWN tap variants (diagnosis of the C1 mismatch, new test, logs only): which unrolled / contracted forms reproduce the
	// function-array loop bit for bit on this adapter, and which CPU arithmetic (separate multiply and add, or fused) the
	// reference loop equals. Variants: B literal taps; C literal taps with `precise` accumulators; D literal taps written as
	// explicit fma(); E literal taps in a loop-free form that still reads the weight function (wb(k) with constant k);
	// F the array loop with `precise` accumulators.
	BEGIN_TEST_METHOD_ATTRIBUTE(P10SpeedDownTapVariants)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(P10SpeedDownTapVariants)
	{
		using namespace GrainSplitP10SpeedS0Ns;
		if (!ExtendedRangeGpuProbe::OnHardwareGpu())
		{
			Logger::WriteMessage("P10S DOWN variants: not on a hardware GPU: no measurement");
			return;
		}
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const GrainSplit::Params params;
		const int w = 1920, h = 1080;
		const int B = RegionEvidence::BlockSizeFor(h);
		const double scale = B / 16.0;
		const int hw = (w + 1) / 2, hh = (h + 1) / 2;
		const double sb = params.sigmaBase * scale, s6 = params.sigmaLow * scale;
		const int rb = GrainSplit::V3HalfRadius(sb), r6 = GrainSplit::V3HalfRadius(s6), rl = (std::max)(rb, r6);
		std::vector<double> wbv, w6v;
		for (int k = -rb; k <= rb; ++k) wbv.push_back(GrainSplit::V3HalfWeight(k, sb));
		for (int k = -r6; k <= r6; ++k) w6v.push_back(GrainSplit::V3HalfWeight(k, s6));
		std::vector<float> data(static_cast<size_t>(hw) * hh * 2);
		std::mt19937 g(77u);
		std::normal_distribution<float> noise(0.0f, 3.0f);
		for (int yy = 0; yy < hh; ++yy)
			for (int xx = 0; xx < hw; ++xx)
			{
				const size_t i = (static_cast<size_t>(yy) * hw + xx) * 2;
				data[i] = 200.0f + 600.0f * static_cast<float>(xx) / hw + noise(g);
				data[i + 1] = 300.0f + 400.0f * static_cast<float>(yy) / hh + noise(g);
			}
		pl_tex_params tp{};
		tp.w = hw; tp.h = hh; tp.format = VpvGpu::FloatFormat(gpu, 2); tp.sampleable = true; tp.storable = true; tp.initial_data = data.data();
		pl_tex tmp = pl_tex_create(gpu, &tp);
		tp.initial_data = nullptr;
		Assert::IsNotNull(tmp, L"tmp");
		const std::string geo = VpvGpu::DefineInt("GS_HW", hw) + VpvGpu::DefineInt("GS_HH", hh);
		const std::string wlow = WeightsFn("wb", "RB", rb, wbv) + WeightsFn("w6", "R6", r6, w6v) + VpvGpu::DefineInt("RL", rl);
		const size_t shmem = 2 * sizeof(float) * size_t(16) * size_t(64 + 2 * rl);
		auto head = [&](bool precise) {
			std::string t = kDownBodyHead;
			const std::string from = "float ab = 0.0, a6 = 0.0;";
			const size_t at = t.find(from);
			Assert::IsTrue(at != std::string::npos, L"DOWN head text");
			if (precise) t.replace(at, from.size(), "precise float ab = 0.0; precise float a6 = 0.0;");
			return t;
		};
		auto tap = [&](const char* acc, const std::string& lit, int k, const char* comp) {
			return std::string("        ") + acc + " += " + lit + " * s_c[(ry + RL + (" + std::to_string(k) + ")) * TC + lid.x]." + comp + ";\n";
		};
		auto fmaTap = [&](const char* acc, const std::string& lit, int k, const char* comp) {
			return std::string("        ") + acc + " = fma(" + lit + ", s_c[(ry + RL + (" + std::to_string(k) + ")) * TC + lid.x]." + comp + ", " + acc + ");\n";
		};
		std::string litB, fmaD, fnE;
		for (int k = -rb; k <= rb; ++k) { const std::string l = VpvGpu::Num(wbv[static_cast<size_t>(k + rb)]); litB += tap("ab", l, k, "x"); fmaD += fmaTap("ab", l, k, "x"); fnE += "        ab += wb(" + std::to_string(k) + ") * s_c[(ry + RL + (" + std::to_string(k) + ")) * TC + lid.x].x;\n"; }
		for (int k = -r6; k <= r6; ++k) { const std::string l = VpvGpu::Num(w6v[static_cast<size_t>(k + r6)]); litB += tap("a6", l, k, "y"); fmaD += fmaTap("a6", l, k, "y"); fnE += "        a6 += w6(" + std::to_string(k) + ") * s_c[(ry + RL + (" + std::to_string(k) + ")) * TC + lid.x].y;\n"; }
		const std::string loop =
			"        for (int k = -RB; k <= RB; k++) ab += wb(k) * s_c[(ry + RL + k) * TC + lid.x].x;\n"
			"        for (int k = -R6; k <= R6; k++) a6 += w6(k) * s_c[(ry + RL + k) * TC + lid.x].y;\n";
		struct V { const char* name; std::string body; };
		const V vars[6] = {
			{ "A array loop", head(false) + loop + kDownBodyTail },
			{ "B literal taps", head(false) + litB + kDownBodyTail },
			{ "C literal taps precise", head(true) + litB + kDownBodyTail },
			{ "D literal fma()", head(false) + fmaD + kDownBodyTail },
			{ "E unrolled wb(const k)", head(false) + fnE + kDownBodyTail },
			{ "F array loop precise", head(true) + loop + kDownBodyTail } };
		std::vector<std::vector<float>> outs;
		for (const V& v : vars)
		{
			pl_tex out = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(out, L"out");
			const pl_shader_desc d[2] = { VpvGpu::Sampled("tmp", tmp), VpvGpu::Storage("low_out", out) };
			const bool ok = VpvGpu::Pass(dev.dispatch, "P10S0 down tap variant", geo + wlow + kDownHeader, v.body.c_str(), d, 2, nullptr, 0, (hw + 15) / 16, (hh + 63) / 64, shmem, 16, 16);
			pl_gpu_finish(gpu);
			if (!ok) { Logger::WriteMessage((std::string("P10S DOWN variant failed to build/run: ") + v.name).c_str()); outs.emplace_back(); }
			else outs.push_back(DownloadRGBA(gpu, dev.dispatch, out));
			pl_tex_destroy(gpu, &out);
		}
		// CPU references of the loop: sequential float, separate multiply/add, and with fmaf.
		std::vector<float> sep(static_cast<size_t>(hw) * hh * 4, 0.0f), fus(sep);
		for (int yy = 0; yy < hh; ++yy)
			for (int xx = 0; xx < hw; ++xx)
				for (int c = 0; c < 2; ++c)
				{
					const int r = c == 0 ? rb : r6;
					const std::vector<double>& wv = c == 0 ? wbv : w6v;
					float as = 0.0f, af = 0.0f;
					for (int k = -r; k <= r; ++k)
					{
						const int sy = (std::min)((std::max)(yy + k, 0), hh - 1);
						const float x = data[(static_cast<size_t>(sy) * hw + xx) * 2 + c];
						const float wf = static_cast<float>(wv[static_cast<size_t>(k + r)]);
						volatile float prod = wf * x;
						as = as + prod;
						af = std::fmaf(wf, x, af);
					}
					sep[(static_cast<size_t>(yy) * hw + xx) * 4 + c] = as;
					fus[(static_cast<size_t>(yy) * hw + xx) * 4 + c] = af;
				}
		auto diffs = [&](const std::vector<float>& a, const std::vector<float>& b) {
			if (a.empty() || b.empty() || a.size() != b.size()) return -1.0;
			size_t n = 0;
			for (size_t i = 0; i < a.size(); ++i) if (std::memcmp(&a[i], &b[i], 4) != 0) ++n;
			return static_cast<double>(n);
		};
		for (int i = 0; i < 6; ++i)
		{
			char line[256];
			std::snprintf(line, sizeof line, "P10S DOWN variant %-26s: differing floats vs A %.0f, vs CPU separate %.0f, vs CPU fused %.0f (-1 = not comparable)", vars[i].name,
				diffs(outs[static_cast<size_t>(i)], outs[0]), diffs(outs[static_cast<size_t>(i)], sep), diffs(outs[static_cast<size_t>(i)], fus));
			Logger::WriteMessage(line);
		}
		pl_tex_destroy(gpu, &tmp);
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(P10SpeedDownLiteralTaps)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(P10SpeedDownLiteralTaps)
	{
		using namespace GrainSplitP10SpeedS0Ns;
		if (!ExtendedRangeGpuProbe::OnHardwareGpu())
		{
			Logger::WriteMessage("P10S DOWN A/B: not on a hardware GPU (VP_TEST_GPU=hardware): no measurement");
			return;
		}
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const GrainSplit::Params params;
		const int sizes[2][2] = { { 1920, 1080 }, { 3840, 2160 } };
		for (const auto& sz : sizes)
		{
			const int w = sz[0], h = sz[1];
			const int B = RegionEvidence::BlockSizeFor(h);
			const double scale = B / 16.0;
			const int hw = (w + 1) / 2, hh = (h + 1) / 2;
			const double sb = params.sigmaBase * scale, s6 = params.sigmaLow * scale;
			const int rb = GrainSplit::V3HalfRadius(sb), r6 = GrainSplit::V3HalfRadius(s6), rl = (std::max)(rb, r6);
			std::vector<double> wbv, w6v;
			for (int k = -rb; k <= rb; ++k) wbv.push_back(GrainSplit::V3HalfWeight(k, sb));
			for (int k = -r6; k <= r6; ++k) w6v.push_back(GrainSplit::V3HalfWeight(k, s6));
			// The input: an rg32f half plane of deterministic values (codes about 200..800 plus noise), as HALF's `tmp`.
			std::vector<float> data(static_cast<size_t>(hw) * hh * 2);
			std::mt19937 g(77u);
			std::normal_distribution<float> noise(0.0f, 3.0f);
			for (int yy = 0; yy < hh; ++yy)
				for (int xx = 0; xx < hw; ++xx)
				{
					const size_t i = (static_cast<size_t>(yy) * hw + xx) * 2;
					data[i] = 200.0f + 600.0f * static_cast<float>(xx) / hw + noise(g);
					data[i + 1] = 300.0f + 400.0f * static_cast<float>(yy) / hh + noise(g);
				}
			pl_tex_params tp{};
			tp.w = hw; tp.h = hh; tp.format = VpvGpu::FloatFormat(gpu, 2); tp.sampleable = true; tp.storable = true; tp.initial_data = data.data();
			pl_tex tmp = pl_tex_create(gpu, &tp);
			tp.initial_data = nullptr;
			pl_tex outA = pl_tex_create(gpu, &tp), outB = pl_tex_create(gpu, &tp);
			Assert::IsTrue(tmp && outA && outB, L"textures");
			const std::string geo = VpvGpu::DefineInt("GS_HW", hw) + VpvGpu::DefineInt("GS_HH", hh);
			const std::string wlow = WeightsFn("wb", "RB", rb, wbv) + WeightsFn("w6", "R6", r6, w6v) + VpvGpu::DefineInt("RL", rl);
			// Variant B body: literal taps.
			std::string mid;
			for (int k = -rb; k <= rb; ++k)
				mid += "        ab += " + VpvGpu::Num(wbv[static_cast<size_t>(k + rb)]) + " * s_c[(ry + RL + (" + std::to_string(k) + ")) * TC + lid.x].x;\n";
			for (int k = -r6; k <= r6; ++k)
				mid += "        a6 += " + VpvGpu::Num(w6v[static_cast<size_t>(k + r6)]) + " * s_c[(ry + RL + (" + std::to_string(k) + ")) * TC + lid.x].y;\n";
			const std::string bodyA = std::string(kDownBodyHead) +
				"        for (int k = -RB; k <= RB; k++) ab += wb(k) * s_c[(ry + RL + k) * TC + lid.x].x;\n"
				"        for (int k = -R6; k <= R6; k++) a6 += w6(k) * s_c[(ry + RL + k) * TC + lid.x].y;\n" + kDownBodyTail;
			const std::string bodyB = std::string(kDownBodyHead) + mid + kDownBodyTail;
			const size_t shmem = 2 * sizeof(float) * size_t(16) * size_t(64 + 2 * rl);
			pl_timer tA = pl_timer_create(gpu), tB = pl_timer_create(gpu);
			auto run = [&](const std::string& body, pl_tex out, pl_timer t) {
				const pl_shader_desc d[2] = { VpvGpu::Sampled("tmp", tmp), VpvGpu::Storage("low_out", out) };
				return VpvGpu::Pass(dev.dispatch, "P10S0 down variant", geo + wlow + kDownHeader, body.c_str(), d, 2, nullptr, 0, (hw + 15) / 16, (hh + 63) / 64,
					shmem, 16, 16, t);
			};
			std::vector<double> ma, mb;
			for (int f = -20; f < 120; ++f)
			{
				Assert::IsTrue(run(bodyA, outA, tA), L"variant A (function arrays)");
				Assert::IsTrue(run(bodyB, outB, tB), L"variant B (literal taps)");
				pl_gpu_finish(gpu);
				const double a = TimerMs(gpu, tA), b = TimerMs(gpu, tB);
				if (f >= 0) { ma.push_back(a); mb.push_back(b); }
			}
			const std::vector<float> va = DownloadRGBA(gpu, dev.dispatch, outA), vb = DownloadRGBA(gpu, dev.dispatch, outB);
			const bool same = !va.empty() && SameBits(va, vb);
			LogF("P10S DOWN A/B %.0fx%.0f B %.0f (RB %.0f, R6 %.0f): function arrays mean %.4f ms", w, h, B, rb, r6, Mean(ma));
			LogF("P10S DOWN A/B %.0fx%.0f: literal taps mean %.4f ms (p95 arrays %.4f, literals %.4f); outputs bit-identical: %.0f (1 = yes)", w, h, Mean(mb), P95(ma), P95(mb),
				same ? 1.0 : 0.0);
			Assert::IsTrue(same, L"literal-tap DOWN output is bit-identical to the function-array DOWN output");
			pl_timer_destroy(gpu, &tA); pl_timer_destroy(gpu, &tB);
			pl_tex_destroy(gpu, &tmp); pl_tex_destroy(gpu, &outA); pl_tex_destroy(gpu, &outB);
		}
	}
};
