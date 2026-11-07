// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// S-16a: in-situ pass-overhead ladder. N trivial compute passes issued through libplacebo's
// pl_dispatch (shader generation + cache lookup + D3D11 dispatch, on this thread) at 1/4, 1/2 and
// full 4K resolution, N = 1, 4, 8, 16, 32, in a tight loop and in "gap" mode (idle until a 41.7 ms
// period has elapsed between bursts, emulating the 4K24 clock state). Also one 16-tap gather-warp
// kernel (R16F, per-block displacements, 50% of the tiles), an ALU-bound kernel and one existing
// VP pass (GpuRgbUnpack, R210 at 4K) to calibrate the 0.6 x BW / 0.25 x peak constants.
// Hardware adapter only (VP_TEST_ADAPTER, default NVIDIA); mains power only; never alongside other
// GPU work. Writes VP_S16A_CSV (default D:\codex\td2-study\S16a-insitu.csv); tools/td-cli/td_bench/
// s16a_report.py turns it into the markdown report.
#include "CppUnitTest.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#pragma comment(lib, "winmm.lib")
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders/custom.h>
#include <VP-V/modules/input/capture/GpuRgbUnpack.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace S16aLadder
{
	inline std::string Env(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string s;
		if (_dupenv_s(&v, &n, name) == 0 && v) { s = v; free(v); }
		return s;
	}

	inline double Now()
	{
		static const double freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return static_cast<double>(f.QuadPart); }();
		LARGE_INTEGER c;
		QueryPerformanceCounter(&c);
		return c.QuadPart * 1e6 / freq;   // microseconds
	}

	inline double Pct(std::vector<double> v, double p)
	{
		if (v.empty()) return std::numeric_limits<double>::quiet_NaN();
		std::sort(v.begin(), v.end());
		return v[static_cast<size_t>(p * (v.size() - 1))];
	}

	const char* const TRIVIAL_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < w && g.y < h) {
    float v = texelFetch(src, g, 0).x;
    imageStore(dst, g, vec4(v * 0.999 + 0.0005, 0.0, 0.0, 1.0));
}
)GLSL";

	// ALU-bound: 8 independent bounded FMA chains (contraction x = fma(x, 0.97, c)), 128 steps each:
	// 1024 FMA = 2048 flops per pixel, ILP 8 so it is throughput- not latency-bound; one load, one store.
	const char* const ALU_BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
if (g.x < w && g.y < h) {
    float v = texelFetch(src, g, 0).x;
    float x0 = v, x1 = v + 0.1, x2 = v + 0.2, x3 = v + 0.3, x4 = v + 0.4, x5 = v + 0.5, x6 = v + 0.6, x7 = v + 0.7;
    for (int i = 0; i < 128; i++) {
        x0 = fma(x0, 0.97, 0.011); x1 = fma(x1, 0.97, 0.012); x2 = fma(x2, 0.97, 0.013); x3 = fma(x3, 0.97, 0.014);
        x4 = fma(x4, 0.97, 0.015); x5 = fma(x5, 0.97, 0.016); x6 = fma(x6, 0.97, 0.017); x7 = fma(x7, 0.97, 0.018);
    }
    imageStore(dst, g, vec4((x0 + x1 + x2 + x3 + x4 + x5 + x6 + x7) * 0.125, 0.0, 0.0, 1.0));
}
)GLSL";

	// 16-tap gather warp on 50% of the 16x16 tiles (strided tile list = a compacted dispatch),
	// per-tile displacement from a small texture; R16F in and out.
	const char* const GATHER_BODY = R"GLSL(
int b = int(gl_WorkGroupID.x) * 2;
int bx = b % bw, by = b / bw;
ivec2 g = ivec2(bx * 16, by * 16) + ivec2(gl_LocalInvocationID.xy);
if (g.x < w && g.y < h) {
    vec4 dsp = texelFetch(disp, ivec2(bx, by), 0);
    ivec2 o = ivec2(round(dsp.xy * 8.0));
    float s = 0.0;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            ivec2 p = clamp(g + o + ivec2(i - 1, j - 1), ivec2(0), ivec2(w - 1, h - 1));
            s += texelFetch(src, p, 0).x * (0.0625 + 0.001 * float(i + j));
        }
    imageStore(dst, g, vec4(s, 0.0, 0.0, 1.0));
}
)GLSL";

	inline pl_shader_desc Sampled(const char* name, pl_tex tex)
	{
		pl_shader_desc desc{};
		desc.desc.name = name;
		desc.desc.type = PL_DESC_SAMPLED_TEX;
		desc.binding.object = tex;
		desc.binding.address_mode = PL_TEX_ADDRESS_CLAMP;
		desc.binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		return desc;
	}
	inline pl_shader_desc Storage(const char* name, pl_tex tex)
	{
		pl_shader_desc desc{};
		desc.desc.name = name;
		desc.desc.type = PL_DESC_STORAGE_IMG;
		desc.desc.access = PL_DESC_ACCESS_WRITEONLY;
		desc.binding.object = tex;
		return desc;
	}

	// VP_S16A_TRACE=1: a flushed trace file next to the csv (survives a hard crash) plus libplacebo's
	// log at PL_LOG_DEBUG. Off by default so ordinary runs measure undisturbed.
	inline FILE*& TraceFile() { static FILE* f = nullptr; return f; }
	inline void Trace(const char* fmt, ...)
	{
		FILE* f = TraceFile();
		if (!f) return;
		va_list ap;
		va_start(ap, fmt);
		vfprintf(f, fmt, ap);
		va_end(ap);
		fflush(f);
	}

	inline void LogCb(void*, enum pl_log_level, const char* msg)
	{
		if (FILE* f = TraceFile()) { fprintf(f, "[pl] %s\n", msg); fflush(f); return; }
		Logger::WriteMessage(msg);
		Logger::WriteMessage("\n");
	}

	// RAII: every member is released by the destructor whatever stage Init() reached.
	struct Dev
	{
		pl_log log = nullptr;
		pl_d3d11 d3d = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_timer timer = nullptr;               // timers[0]
		pl_timer timers[32] = {};               // one pl_timer per pass of a burst (a single pl_timer keeps only 16 results)
		std::string name;
		Dev() = default;
		Dev(const Dev&) = delete;
		Dev& operator=(const Dev&) = delete;
		void Init()
		{
			pl_log_params lp{};
			lp.log_level = TraceFile() ? PL_LOG_DEBUG : (Env("VP_TEST_PL_LOG") == "1" ? PL_LOG_ERR : PL_LOG_NONE);
			lp.log_cb = LogCb;
			log = pl_log_create(PL_API_VER, &lp);
			std::string want = Env("VP_TEST_ADAPTER");
			if (want.empty()) want = "NVIDIA";
			pl_d3d11_params dp{};
			IDXGIFactory1* factory = nullptr;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
			{
				IDXGIAdapter1* adapter = nullptr;
				for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
				{
					DXGI_ADAPTER_DESC1 desc{};
					adapter->GetDesc1(&desc);
					adapter->Release();
					char nm[128] = {};
					WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nm, sizeof(nm) - 1, nullptr, nullptr);
					if (std::string(nm).find(want) != std::string::npos && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
					{
						dp.adapter_luid = desc.AdapterLuid;
						name = nm;
						break;
					}
				}
				factory->Release();
			}
			Assert::IsFalse(name.empty(), L"no hardware adapter matching VP_TEST_ADAPTER");
			d3d = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d, L"libplacebo D3D11 device");
			gpu = d3d->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			for (auto& t : timers) { t = pl_timer_create(gpu); Assert::IsNotNull(t, L"pl_timer"); }
			timer = timers[0];
		}
		~Dev()
		{
			if (gpu) for (auto& t : timers) if (t) pl_timer_destroy(gpu, &t);
			pl_dispatch_destroy(&dispatch);
			pl_d3d11_destroy(&d3d);
			pl_log_destroy(&log);
		}
	};

	struct FileCloser { void operator()(FILE* f) const { if (f) fclose(f); } };
	using FilePtr = std::unique_ptr<FILE, FileCloser>;

	struct Planes
	{
		Dev* dev = nullptr;
		pl_tex a = nullptr, b = nullptr, disp = nullptr;
		int w = 0, h = 0, bw = 0, bh = 0;
		Planes() = default;
		Planes(const Planes&) = delete;
		Planes& operator=(const Planes&) = delete;
		~Planes()
		{
			if (!dev) return;
			pl_tex_destroy(dev->gpu, &a);
			pl_tex_destroy(dev->gpu, &b);
			pl_tex_destroy(dev->gpu, &disp);
		}
	};
	// Same for a texture owned for one scope.
	struct TexHolder
	{
		Dev* dev;
		pl_tex t = nullptr;
		explicit TexHolder(Dev& d) : dev(&d) {}
		TexHolder(const TexHolder&) = delete;
		TexHolder& operator=(const TexHolder&) = delete;
		~TexHolder() { if (dev && dev->gpu) pl_tex_destroy(dev->gpu, &t); }
	};

	inline uint16_t RandHalf(uint32_t& s)
	{
		s = s * 1664525u + 1013904223u;
		return static_cast<uint16_t>(0x2800 + ((s >> 16) % 0x1400));
	}

	// pl_tex_create under SEH: the C0000005 seen at the 2nd rung is reported with the faulting module and
	// address instead of taking the test host down. No C++ objects with destructors in these functions.
	struct SehInfo { DWORD code = 0; void* addr = nullptr; ULONG_PTR rw = 0, target = 0; void* frames[16] = {}; USHORT nframes = 0; };
	inline std::string& FaultPath() { static std::string p; return p; }
	inline int SehFilter(EXCEPTION_POINTERS* ep, SehInfo* out)
	{
		out->nframes = RtlCaptureStackBackTrace(0, 16, out->frames, nullptr);   // the filter runs on top of the faulting stack
		out->code = ep->ExceptionRecord->ExceptionCode;
		out->addr = ep->ExceptionRecord->ExceptionAddress;
		if (ep->ExceptionRecord->NumberParameters >= 2)
		{
			out->rw = ep->ExceptionRecord->ExceptionInformation[0];
			out->target = ep->ExceptionRecord->ExceptionInformation[1];
		}
		return EXCEPTION_EXECUTE_HANDLER;
	}
	inline pl_tex CreateGuarded(pl_gpu gpu, const pl_tex_params* params, SehInfo* info, bool* faulted)
	{
		__try { return pl_tex_create(gpu, params); }
		__except (SehFilter(GetExceptionInformation(), info)) { *faulted = true; return nullptr; }
	}
	// "module.dll+0xRVA" for an address (basename only, so ASLR-independent).
	inline std::string ModRva(const void* addr)
	{
		char path[MAX_PATH] = "?";
		HMODULE hm = nullptr;
		unsigned long long rva = 0;
		if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCSTR>(addr), &hm) && hm)
		{
			GetModuleFileNameA(hm, path, MAX_PATH);
			rva = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(hm);
		}
		const char* base = strrchr(path, '\\');
		char buf[MAX_PATH + 48];
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "%s+0x%llx", base ? base + 1 : path, rva);
		return buf;
	}
	inline std::string DescribeFault(const SehInfo& e)
	{
		char buf[96];
		_snprintf_s(buf, sizeof(buf), _TRUNCATE, "SEH %08lX rw=%llu target=%p at ", e.code,
			static_cast<unsigned long long>(e.rw), reinterpret_cast<void*>(e.target));
		std::string out = buf + ModRva(e.addr) + " stack:";
		for (USHORT i = 0; i < e.nframes; ++i) out += " " + ModRva(e.frames[i]);
		return out;
	}

	inline pl_tex MakeTex(Dev& d, const char* fmtName, int w, int h, bool noise, int comps)
	{
		pl_fmt fmt = pl_find_named_fmt(d.gpu, fmtName);
		Assert::IsNotNull(fmt, L"format");
		// A texel is `comps` 16-bit halves: the initial data must be exactly pitch x h bytes or the driver reads past it.
		Assert::AreEqual(static_cast<size_t>(comps) * 2u, static_cast<size_t>(fmt->texel_size), L"texel_size vs the host data layout");
		Assert::IsTrue((fmt->caps & PL_FMT_CAP_SAMPLEABLE) && (fmt->caps & PL_FMT_CAP_STORABLE), L"format needs sampleable+storable");
		pl_tex_params p{};
		p.w = w; p.h = h; p.format = fmt;
		p.sampleable = true; p.storable = true; p.host_writable = true;
		std::vector<uint16_t> data;
		if (noise)
		{
			data.resize(static_cast<size_t>(w) * h * comps);
			uint32_t s = 12345u + w * 7u + h;
			for (auto& v : data) v = RandHalf(s);
			p.initial_data = data.data();
		}
		Trace("MakeTex %s %dx%d texel_size=%d caps=0x%x data=%p bytes=%zu\n", fmtName, w, h, static_cast<int>(fmt->texel_size),
			static_cast<unsigned>(fmt->caps), static_cast<const void*>(data.data()), data.size() * 2);
		SehInfo info;
		bool faulted = false;
		pl_tex t = CreateGuarded(d.gpu, &p, &info, &faulted);
		if (faulted)
		{
			const std::string what = DescribeFault(info) + " in pl_tex_create(" + fmtName + " " + std::to_string(w) + "x" + std::to_string(h) + ")";
			Trace("%s\n", what.c_str());
			Logger::WriteMessage((what + "\n").c_str());
			if (!FaultPath().empty())
			{
				FILE* ff = nullptr;
				fopen_s(&ff, FaultPath().c_str(), "w");
				if (ff) { fprintf(ff, "%s\n", what.c_str()); fclose(ff); }
			}
			Assert::Fail(std::wstring(what.begin(), what.end()).c_str());
		}
		Assert::IsNotNull(t, L"texture create");
		Trace("MakeTex ok %p\n", static_cast<const void*>(t));
		return t;
	}

	inline void MakePlanes(Dev& d, Planes& P, int w, int h)
	{
		P.dev = &d;
		P.w = w; P.h = h; P.bw = (w + 15) / 16; P.bh = (h + 15) / 16;
		// NATIVE half-float formats ("r16hf"/"rgba16hf", 2/8 bytes per texel). "r16f"/"rgba16f" are EMULATED here (32-bit host floats,
		// texel_size 4/16): uploading 16-bit halves into them read 2x past the buffer -> C0000005 in pl_tex_create at 960x540.
		P.a = MakeTex(d, "r16hf", w, h, true, 1);
		P.b = MakeTex(d, "r16hf", w, h, true, 1);
		P.disp = MakeTex(d, "rgba16hf", P.bw, P.bh, true, 4);
	}

	enum class Kind { Trivial, Alu, Gather };

	// Issues one pass through pl_dispatch (shader begin + custom + compute), timed by d.timer.
	inline bool IssueKernel(Dev& d, Kind kind, Planes& P, int idx)
	{
		pl_tex src = (idx & 1) ? P.b : P.a;
		pl_tex dst = (idx & 1) ? P.a : P.b;
		int w = P.w, h = P.h, bw = P.bw;
		pl_shader_desc descs[3] = { Sampled("src", src), Storage("dst", dst), Sampled("disp", P.disp) };
		pl_shader_var vars[3] = { { pl_var_int("w"), &w, false }, { pl_var_int("h"), &h, false }, { pl_var_int("bw"), &bw, false } };
		pl_custom_shader custom{};
		custom.description = kind == Kind::Trivial ? "S16a trivial" : kind == Kind::Alu ? "S16a alu" : "S16a gather";
		custom.header = "";
		custom.body = kind == Kind::Trivial ? TRIVIAL_BODY : kind == Kind::Alu ? ALU_BODY : GATHER_BODY;
		custom.input = PL_SHADER_SIG_NONE;
		custom.output = PL_SHADER_SIG_NONE;
		custom.descriptors = descs;
		custom.num_descriptors = kind == Kind::Gather ? 3 : 2;
		custom.variables = vars;
		custom.num_variables = kind == Kind::Gather ? 3 : 2;
		custom.compute = true;
		custom.compute_group_size[0] = 16;
		custom.compute_group_size[1] = 16;
		pl_shader sh = pl_dispatch_begin(d.dispatch);
		if (!pl_shader_custom(sh, &custom)) { pl_dispatch_abort(d.dispatch, &sh); return false; }
		pl_dispatch_compute_params cp{};
		cp.shader = &sh;
		if (kind == Kind::Gather)
		{
			cp.dispatch_size[0] = (P.bw * P.bh) / 2;
			cp.dispatch_size[1] = 1;
		}
		else
		{
			cp.dispatch_size[0] = (w + 15) / 16;
			cp.dispatch_size[1] = (h + 15) / 16;
		}
		cp.dispatch_size[2] = 1;
		cp.timer = d.timers[idx & 31];
		return pl_dispatch_compute(d.dispatch, &cp);
	}

	struct Cell
	{
		std::string kernel, mode;
		int w = 0, h = 0, n = 0, reps = 0;
		double cpuUs = 0, cpuUsP90 = 0, gpuMsPerPass = 0, gpuMsP90 = 0, wallMs = 0, results = 0, firstCallMs = 0;
	};

	inline void DrainTimer(Dev& d)
	{
		for (auto t : d.timers) while (pl_timer_query(d.gpu, t) > 0) {}
	}

	// reps bursts of n passes; gap: idle out to a 41.7 ms period from each burst's start.
	inline Cell Measure(Dev& d, const std::string& kernel, int w, int h, int n, bool gap, int reps,
		const std::function<bool(int)>& issue, double firstCallMs)
	{
		Trace("Measure %s n=%d %s\n", kernel.c_str(), n, gap ? "gap" : "tight");
		Cell c;
		c.kernel = kernel; c.w = w; c.h = h; c.n = n; c.mode = gap ? "gap" : "tight"; c.reps = reps; c.firstCallMs = firstCallMs;
		std::vector<double> cpu, gpu, wall, results;
		const int warm = 4;
		for (int r = 0; r < reps + warm; ++r)
		{
			pl_gpu_finish(d.gpu);
			DrainTimer(d);
			pl_dispatch_reset_frame(d.dispatch);   // one burst = one "frame" for the dispatch's pass cache
			const double t0 = Now();
			bool ok = true;
			for (int i = 0; i < n; ++i) ok = issue(i) && ok;
			const double t1 = Now();
			pl_gpu_finish(d.gpu);
			const double t2 = Now();
			Assert::IsTrue(ok, L"pass issue failed");
			double ns = 0;
			int count = 0;
			for (int i = 0; i < n; ++i)
			{
				uint64_t v = 0;
				for (int tries = 0; tries < 200 && (v = pl_timer_query(d.gpu, d.timers[i & 31])) == 0; ++tries) Sleep(1);
				if (v > 0) { ns += static_cast<double>(v); ++count; }
			}
			if (r >= warm)
			{
				Assert::AreEqual(n, count, L"pl_timer must return exactly one result per pass");
				cpu.push_back((t1 - t0) / n);
				wall.push_back((t2 - t0) / 1000.0);
				if (count > 0) { gpu.push_back(ns / 1e6 / count); results.push_back(count); }
			}
			if (gap)
			{
				const double deadline = t0 + 41700.0;
				while (Now() < deadline) { if (deadline - Now() > 2500.0) Sleep(1); }
			}
		}
		c.cpuUs = Pct(cpu, 0.5); c.cpuUsP90 = Pct(cpu, 0.9);
		c.gpuMsPerPass = Pct(gpu, 0.5); c.gpuMsP90 = Pct(gpu, 0.9);
		c.wallMs = Pct(wall, 0.5); c.results = Pct(results, 0.5);
		return c;
	}

	inline void Row(FILE* f, const Cell& c)
	{
		fprintf(f, "%s,%d,%d,%d,%s,%d,%.3f,%.3f,%.5f,%.5f,%.4f,%.0f,%.2f\n", c.kernel.c_str(), c.w, c.h, c.n, c.mode.c_str(), c.reps,
			c.cpuUs, c.cpuUsP90, c.gpuMsPerPass, c.gpuMsP90, c.wallMs, c.results, c.firstCallMs);
		fflush(f);
	}
}

TEST_CLASS(PassOverheadLadderGpuTests)
{
public:
	TEST_METHOD(RunLadder)
	{
		using namespace S16aLadder;
		// Opt-in only: the chain gate and ordinary GPU tiers never run this.
		if (Env("VP_S16A") != "1")
		{
			Logger::WriteMessage("S-16a ladder is opt-in: set VP_S16A=1 (mains power, hardware adapter, GPU-QUIET held) - skipped\n");
			return;
		}
		SYSTEM_POWER_STATUS sp{};
		if (GetSystemPowerStatus(&sp) && sp.ACLineStatus == 0)
		{
			Logger::WriteMessage("on battery: the pass-overhead ladder needs mains power - skipped\n");
			return;
		}
		timeBeginPeriod(1);
		struct Restore { ~Restore() { timeEndPeriod(1); } } restore;
		std::string csvPath = Env("VP_S16A_CSV");
		if (csvPath.empty())
		{
			if (GetFileAttributesA("D:\\codex\\td2-study") != INVALID_FILE_ATTRIBUTES)
				csvPath = "D:\\codex\\td2-study\\S16a-insitu.csv";
			else
			{
				char tmp[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, tmp);
				csvPath = std::string(tmp) + "S16a-insitu.csv";
			}
		}
		FaultPath() = csvPath + ".fault.txt";
		if (Env("VP_S16A_TRACE") == "1")
		{
			FILE* tf = nullptr;
			fopen_s(&tf, (csvPath + ".trace.txt").c_str(), "w");
			TraceFile() = tf;
		}
		struct TraceCloser { ~TraceCloser() { if (FILE*& f = TraceFile()) { fclose(f); f = nullptr; } } } traceCloser;
		Dev d;
		d.Init();
		FILE* raw = nullptr;
		fopen_s(&raw, csvPath.c_str(), "w");
		FilePtr fileOwner(raw);
		Assert::IsNotNull(raw, L"cannot open the csv");
		FILE* f = raw;
		fprintf(f, "# adapter: %s\n", d.name.c_str());
		fprintf(f, "kernel,w,h,n,mode,reps,cpu_us_per_dispatch_med,cpu_us_p90,gpu_ms_per_pass_med,gpu_ms_p90,burst_wall_ms_med,timer_results_med,first_call_ms\n");

		const int W = 3840, H = 2160;
		// 64x64 is the fixed-cost rung (one group-sized dispatch); the others give the intercept fit.
		const int resW[4] = { 64, W / 4, W / 2, W }, resH[4] = { 64, H / 4, H / 2, H };
		const char* resName[4] = { "tiny64", "quarter", "half", "full" };
		const int Ns[5] = { 1, 4, 8, 16, 32 };
		// Planes of earlier rungs stay alive until the end of the test: destroying textures that a cached
		// pl_dispatch pass has bound crashed the next pl_tex_create on this driver (access violation).
		std::vector<std::unique_ptr<Planes>> keepAlive;
		for (int ri = 0; ri < 4; ++ri)
		{
			keepAlive.push_back(std::make_unique<Planes>());
			Planes& P = *keepAlive.back();
			Trace("rung %d %dx%d\n", ri, resW[ri], resH[ri]);
			MakePlanes(d, P, resW[ri], resH[ri]);
			// first call = shader generation + D3D11 shader compile (fxc) hitch
			double t0 = Now();
			Assert::IsTrue(IssueKernel(d, Kind::Trivial, P, 0));
			pl_gpu_finish(d.gpu);
			const double first = (Now() - t0) / 1000.0;
			for (int gap = 0; gap < 2; ++gap)
				for (int ni = 0; ni < 5; ++ni)
				{
					Cell c = Measure(d, std::string("trivial_") + resName[ri], resW[ri], resH[ri], Ns[ni], gap != 0, gap ? 30 : 60,
						[&](int i) { return IssueKernel(d, Kind::Trivial, P, i); }, first);
					Row(f, c);
				}
			if (ri == 3)
			{
				// gather-warp, 16 taps, 50% tiles, full res
				t0 = Now();
				Assert::IsTrue(IssueKernel(d, Kind::Gather, P, 0));
				pl_gpu_finish(d.gpu);
				const double gfirst = (Now() - t0) / 1000.0;
				for (int gap = 0; gap < 2; ++gap)
					for (int n : { 1, 4 })
						Row(f, Measure(d, "gather16_50pct_full", W, H, n, gap != 0, gap ? 30 : 60, [&](int i) { return IssueKernel(d, Kind::Gather, P, i); }, gfirst));
			}
		}
		{
			// ALU-bound calibration at 1080p
			keepAlive.push_back(std::make_unique<Planes>());
			Planes& P = *keepAlive.back();
			MakePlanes(d, P, 1920, 1080);
			double t0 = Now();
			Assert::IsTrue(IssueKernel(d, Kind::Alu, P, 0));
			pl_gpu_finish(d.gpu);
			const double afirst = (Now() - t0) / 1000.0;
			for (int gap = 0; gap < 2; ++gap)
				Row(f, Measure(d, "alu2048flop_1080p", 1920, 1080, 1, gap != 0, gap ? 30 : 60, [&](int i) { return IssueKernel(d, Kind::Alu, P, i); }, afirst));
		}
		{
			// An existing VP pass: GpuRgbUnpack R210 at 4K from an already-uploaded rgba8 frame.
			TexHolder uploaded(d), rgb(d), luma(d);   // declared before unpack: unpack (and its cached passes) is destroyed first
			GpuRgbUnpack unpack(d.log, d.gpu);
			pl_fmt rgba8 = pl_find_fmt(d.gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba8);
			std::vector<uint8_t> rawFrame(static_cast<size_t>(W) * H * 4);
			uint32_t s = 99u;
			for (auto& b : rawFrame) { s = s * 1664525u + 1013904223u; b = static_cast<uint8_t>(s >> 24); }
			pl_tex_params rp{};
			rp.w = W; rp.h = H; rp.format = rgba8; rp.sampleable = true; rp.host_writable = true; rp.initial_data = rawFrame.data();
			uploaded.t = pl_tex_create(d.gpu, &rp);
			Assert::IsNotNull(uploaded.t);
			auto call = [&](int i) { unpack.SetTimerForTest(d.timers[i & 31]); return unpack.Unpack(VideoFrameEncoding::R210, false, nullptr, static_cast<size_t>(W) * 4, W, H, rgb.t, luma.t, false, uploaded.t); };
			double t0 = Now();
			Assert::IsTrue(call(0), L"GpuRgbUnpack");
			pl_gpu_finish(d.gpu);
			const double ufirst = (Now() - t0) / 1000.0;
			for (int gap = 0; gap < 2; ++gap)
				for (int n : { 1, 4 })
					Row(f, Measure(d, "VP_GpuRgbUnpack_R210_4k", W, H, n, gap != 0, gap ? 30 : 60, call, ufirst));
		}
		fprintf(f, "# END\n");
		pl_gpu_finish(d.gpu);
		pl_dispatch_destroy(&d.dispatch);   // passes cached against the planes go first
		keepAlive.clear();
		Logger::WriteMessage(("S-16a ladder written to " + csvPath + "\n").c_str());
	}
};
