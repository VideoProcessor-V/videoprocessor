#include "CppUnitTest.h"

#include <VP-V/nets/CpuNetExecutor.h>
#include <VP-V/nets/NetFingerprint.h>
#include <VP-V/nets/NetSlot.h>
#include <VP-V/nets/NetFusion.h>
#include <VP-V/nets/PlNetRunner.h>
#include <VP-V/nets/RgbLumaDelta.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include "NetTestSupport.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/shaders/custom.h>

#include <string>
#include <vector>

// PlNetRunner on a headless libplacebo device (D3D11), checked against the CPU reference
// executor on the same inputs, within the README tolerances.
//
// Device: WARP (software) by default, so the tests never compete with a running GPU job; with
// VP_TEST_GPU=hardware the adapter whose name contains VP_TEST_ADAPTER (default "NVIDIA"). Run the
// hardware variant on mains only and never alongside another GPU test or a running VideoProcessor.
// Short: test-size pictures only.
namespace NetRunnerTestsNs
{
	inline std::string Env(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string s;
		if (_dupenv_s(&v, &n, name) == 0 && v) { s = v; free(v); }
		return s;
	}

	// Move-only RAII wrappers for libplacebo textures and PlNetRunner teardown (TD-02).
	struct ScopedNetTex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		ScopedNetTex() = default;
		ScopedNetTex(pl_gpu g_, pl_tex t_ = nullptr) : gpu(g_), tex(t_) {}
		ScopedNetTex(ScopedNetTex&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.gpu = nullptr; o.tex = nullptr; }
		ScopedNetTex& operator=(ScopedNetTex&& o) noexcept
		{
			if (this != &o) { Reset(); gpu = o.gpu; tex = o.tex; o.gpu = nullptr; o.tex = nullptr; }
			return *this;
		}
		ScopedNetTex(const ScopedNetTex&) = delete;
		ScopedNetTex& operator=(const ScopedNetTex&) = delete;
		void Reset(pl_tex next = nullptr)
		{
			if (gpu && tex) pl_tex_destroy(gpu, &tex);
			tex = next;
		}
		~ScopedNetTex() { Reset(); }
	};

	struct ScopedNetTexList
	{
		pl_gpu gpu = nullptr;
		std::vector<pl_tex> texes;
		ScopedNetTexList() = default;
		explicit ScopedNetTexList(pl_gpu g_) : gpu(g_) {}
		ScopedNetTexList(ScopedNetTexList&& o) noexcept : gpu(o.gpu), texes(std::move(o.texes)) { o.gpu = nullptr; }
		ScopedNetTexList& operator=(ScopedNetTexList&& o) noexcept
		{
			if (this != &o) { Reset(); gpu = o.gpu; texes = std::move(o.texes); o.gpu = nullptr; }
			return *this;
		}
		ScopedNetTexList(const ScopedNetTexList&) = delete;
		ScopedNetTexList& operator=(const ScopedNetTexList&) = delete;
		pl_tex Add(pl_tex t) { texes.push_back(t); return t; }
		void Reset()
		{
			for (pl_tex& t : texes)
				if (gpu && t) pl_tex_destroy(gpu, &t);
			texes.clear();
		}
		~ScopedNetTexList() { Reset(); }
	};

	struct ScopedRunner { PlNetRunner& r; ~ScopedRunner() { r.Release(); } };

	// A headless libplacebo device for the net tests.
	struct NetGpu
	{
		pl_log log = nullptr;
		pl_d3d11 d3d = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		std::string device = "WARP (software)";

		NetGpu()
		{
			pl_log_params lp{};
			lp.log_level = Env("VP_TEST_PL_LOG") == "1" ? PL_LOG_ERR : PL_LOG_NONE;
			lp.log_cb = [](void*, enum pl_log_level, const char* msg) { Logger::WriteMessage(msg); Logger::WriteMessage("\n"); };
			log = pl_log_create(PL_API_VER, &lp);
			pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&device);
			if (ExtendedRangeGpuProbe::OnHardwareGpu())
			{
				const std::string want = Env("VP_TEST_ADAPTER");
				if (!want.empty())
				{
					IDXGIFactory1* factory = nullptr;
					if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
					{
						IDXGIAdapter1* adapter = nullptr;
						for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
						{
							DXGI_ADAPTER_DESC1 desc{};
							adapter->GetDesc1(&desc);
							adapter->Release();
							char name[128] = {};
							WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
							if (std::string(name).find(want) != std::string::npos && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
							{
								dp.adapter_luid = desc.AdapterLuid;
								device = name;
								break;
							}
						}
						factory->Release();
					}
				}
			}
			d3d = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d, L"could not create the libplacebo test device");
			gpu = d3d->gpu;
			dispatch = pl_dispatch_create(log, gpu);
			Log("net GPU tests on: " + device);
		}
		~NetGpu()
		{
			pl_dispatch_destroy(&dispatch);
			pl_d3d11_destroy(&d3d);
			pl_log_destroy(&log);
		}
		NetDeviceContext Device() const
		{
			NetDeviceContext d;
			d.gpu = const_cast<pl_gpu_t*>(gpu);
			d.dispatch = dispatch;
			return d;
		}

		static const char* FloatFormat(int comps) { return comps <= 1 ? "r32f" : comps == 2 ? "rg32f" : "rgba32f"; }

		// A CPU texture as a float pl_tex (its first `components` channels).
		pl_tex Upload(const CpuTexture& t) const
		{
			const int comps = t.components >= 3 ? 4 : t.components;
			std::vector<float> data(static_cast<size_t>(t.width) * t.height * comps);
			for (size_t i = 0; i < static_cast<size_t>(t.width) * t.height; ++i)
				for (int c = 0; c < comps; ++c) data[i * comps + c] = t.rgba[i * 4 + c];
			pl_tex_params p{};
			p.w = t.width;
			p.h = t.height;
			p.format = pl_find_named_fmt(gpu, FloatFormat(comps));
			p.sampleable = true;
			p.initial_data = data.data();
			return pl_tex_create(gpu, &p);
		}

		// Any float pl_tex back as a CpuTexture (rgba32f readback through a blit).
		CpuTexture Download(pl_tex tex) const
		{
			const int w = tex->params.w, h = tex->params.h, comps = tex->params.format->num_components;
			pl_tex_params rp{};
			rp.w = w;
			rp.h = h;
			rp.format = tex->params.format;
			rp.host_readable = true;
			rp.blit_dst = true;
			ScopedNetTex readable(gpu, pl_tex_create(gpu, &rp));
			Assert::IsNotNull(readable.tex, L"readback texture");
			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = readable.tex;
			pl_tex_blit(gpu, &bp);
			// The HOST layout decides the decoding: D3D11 "r16f"/"rgba16f" are emulated (R16_FLOAT on the
			// GPU, fp32 on the host), so component_depth (16) must not be used here (fix/net-fp16-gate).
			const pl_fmt f = tex->params.format;
			const int hostBits = f->host_bits[0] ? f->host_bits[0] : static_cast<int>(f->texel_size * 8 / comps);
			Assert::IsTrue(hostBits == 16 || hostBits == 32, W(std::string("unexpected host layout of ") + f->name).c_str());
			Assert::AreEqual(static_cast<size_t>(comps) * hostBits / 8, f->texel_size, W(std::string("texel size of ") + f->name).c_str());
			std::vector<uint8_t> raw(static_cast<size_t>(w) * h * f->texel_size);
			pl_tex_transfer_params d{};
			d.tex = readable.tex;
			d.ptr = raw.data();
			Assert::IsTrue(pl_tex_download(gpu, &d));
			return DecodeHostTexels(raw.data(), w, h, comps, hostBits);
		}

		// Values into a texture of the named format through its host layout (fp32 or IEEE half; a
		// half host layout needs values exactly representable in half).
		pl_tex UploadNamed(const char* name, int w, int h, const std::vector<float>& values) const
		{
			const pl_fmt f = pl_find_named_fmt(gpu, name);
			if (!f) return nullptr;
			const int comps = f->num_components;
			const int hostBits = f->host_bits[0] ? f->host_bits[0] : static_cast<int>(f->texel_size * 8 / comps);
			std::vector<uint8_t> raw(static_cast<size_t>(w) * h * f->texel_size);
			for (size_t i = 0; i < values.size() && i < static_cast<size_t>(w) * h * comps; ++i)
			{
				if (hostBits == 32) { std::memcpy(&raw[i * 4], &values[i], 4); continue; }
				const float v = values[i], a = std::fabs(v);
				uint16_t hb = v < 0 ? 0x8000 : 0;
				if (a >= 6.103515625e-05f)
				{
					int e = 0;
					const float m = std::frexp(a, &e);                       // a = m * 2^e, m in [0.5, 1)
					hb |= static_cast<uint16_t>(((e + 14) << 10) + (static_cast<int>(std::lround(m * 2048.0f)) - 1024));
				}
				else hb |= static_cast<uint16_t>(std::lround(a / 5.9604644775390625e-08f));
				std::memcpy(&raw[i * 2], &hb, 2);
			}
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = f;
			p.sampleable = true;
			p.blit_src = (f->caps & PL_FMT_CAP_BLITTABLE) != 0;
			p.renderable = (f->caps & PL_FMT_CAP_RENDERABLE) != 0;
			p.initial_data = raw.data();
			return pl_tex_create(gpu, &p);
		}
	};

	inline double MaxDiffCodes(const CpuTexture& a, const CpuTexture& b, int channel = 0)
	{
		double m = 0.0;
		for (int y = 0; y < a.height; ++y)
			for (int x = 0; x < a.width; ++x)
				m = (std::max)(m, static_cast<double>(std::fabs(a.At(x, y, channel) - b.At(x, y, channel))));
		return m * 1023.0;
	}

	// README "Expected GPU-vs-CPU tolerance".
	inline double Tolerance(const NetPackage& p, TexFormat intermediate)
	{
		if (p.contract.usesLinearSampling) return 0.05;
		return intermediate == TexFormat::Rgba16f ? 0.01 : 0.005;
	}

	// A tile-gated net's gate branch on the GPU vs the CPU reference at the same intermediate format:
	// the gate-branch inputs (VPNNAGP_*, VPNNAG2_*), the logits (VPNNGATE) and the decision the gated
	// layers use (VPNNGATED, a 3x3 max of the logit signs). The net OUTPUT cannot be trusted to catch a
	// gate defect: GATED's dilation and near-zero smoke output weights hide a flipped tile.
	// Restores the hard assert that 328b6d29 relaxed to logging (fix/net-fp16-gate): the "implausible"
	// fp16 logits were the readback decoding emulated-fp16 (fp32 host) bytes as halves.
	inline void CheckGateBranch(const NetGpu& g, const std::string& name, TexFormat fmt, const CpuNetExecutor& cpu, const PlNetRunner& gpu)
	{
		const bool half = fmt == TexFormat::Rgba16f;
		for (const char* n : { "VPNNAGP_0", "VPNNAGP_1", "VPNNAG2_0", "VPNNAG2_1", "VPNNGATE" })
		{
			const CpuTexture* ct = cpu.Texture(n);
			void* gt = gpu.Intermediate(n);
			if (!ct) continue;
			Assert::IsNotNull(gt, W(name + ": GPU intermediate " + n + " missing").c_str());
			const CpuTexture got = g.Download(static_cast<pl_tex>(gt));
			Assert::IsTrue(got.width == ct->width && got.height == ct->height, W(name + ": " + n + " size differs").c_str());
			double maxAbs = 0.0, maxDiff = 0.0;
			for (int y = 0; y < ct->height; ++y)
				for (int x = 0; x < ct->width; ++x)
					for (int ch = 0; ch < ct->components && ch < 4; ++ch)
					{
						maxAbs = (std::max)(maxAbs, static_cast<double>(std::fabs(ct->At(x, y, ch))));
						maxDiff = (std::max)(maxDiff, static_cast<double>(std::fabs(ct->At(x, y, ch) - got.At(x, y, ch))));
					}
			// A few half ulps of the texture's scale at fp16 (rounding at each stored layer, tie
			// rounding); summation order only at fp32.
			const double tol = (half ? 8e-3 : 2e-4) * (std::max)(1.0, maxAbs);
			char line[220];
			snprintf(line, sizeof line, "%-27s %s: %-9s max |gpu - cpu| %.6f (max |cpu| %.4f, tolerance %.6f)", name.c_str(), FormatName(fmt), n, maxDiff, maxAbs, tol);
			Log(line);
			Assert::IsTrue(maxDiff <= tol, W(name + " " + FormatName(fmt) + ": gate-branch texture " + n + " differs from the CPU reference").c_str());
		}
		// Decisions. A logit within 0.05 of zero may round either way at fp16 (GPU vs the CPU's
		// round-to-nearest-even emulation): counted and logged, never at fp32.
		const CpuTexture gate = g.Download(static_cast<pl_tex>(gpu.Intermediate("VPNNGATE")));
		const CpuTexture& cg = *cpu.Texture("VPNNGATE");
		int nearFlips = 0;
		for (int y = 0; y < cg.height; ++y)
			for (int x = 0; x < cg.width; ++x)
			{
				const bool same = (cg.At(x, y) > 0.0f) == (gate.At(x, y) > 0.0f);
				if (!same && half && std::fabs(cg.At(x, y)) < 0.05f)
				{
					++nearFlips;
					Log(name + ": near-threshold fp16 gate tile (" + std::to_string(x) + "," + std::to_string(y) + ") cpu " + std::to_string(cg.At(x, y)) +
						", gpu " + std::to_string(gate.At(x, y)));
					continue;
				}
				Assert::IsTrue(same, W(name + " " + FormatName(fmt) + ": a gate tile flipped (cpu " + std::to_string(cg.At(x, y)) + ", gpu " +
					std::to_string(gate.At(x, y)) + ")").c_str());
			}
		const CpuTexture* cd = cpu.Texture("VPNNGATED");
		void* gdt = gpu.Intermediate("VPNNGATED");
		if (!cd) return;
		Assert::IsNotNull(gdt, W(name + ": GPU VPNNGATED missing").c_str());
		const CpuTexture gd = g.Download(static_cast<pl_tex>(gdt));
		for (int y = 0; y < cd->height; ++y)
			for (int x = 0; x < cd->width; ++x)
			{
				// GATED must be the 3x3 dilation of the GPU's own logit signs, and the CPU's where no
				// near-threshold tile flipped.
				float m = -1.0f;
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx)
					{
						const int sx = (std::min)((std::max)(x + dx, 0), gate.width - 1), sy = (std::min)((std::max)(y + dy, 0), gate.height - 1);
						if (gate.At(sx, sy) > 0.0f) m = 1.0f;
					}
				Assert::AreEqual(m, gd.At(x, y), W(name + ": VPNNGATED is not the dilation of the GPU gate").c_str());
				if (!nearFlips)
					Assert::AreEqual(cd->At(x, y), gd.At(x, y), W(name + " " + FormatName(fmt) + ": VPNNGATED differs from the CPU reference").c_str());
			}
		if (nearFlips) Log(name + ": " + std::to_string(nearFlips) + " near-threshold gate tile(s) rounded differently at fp16");
	}

	TEST_CLASS(PlNetRunnerGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuRunsTheSyntheticNetLikeTheCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuRunsTheSyntheticNetLikeTheCpu)
		{
			NetGpu g;
			const NetPackage pkg = SyntheticPackage();
			CpuTexture in = SyntheticPlane(37, 21);
			ScopedNetTex tin(g.gpu, g.Upload(in));
			NetRunInputs inputs;
			inputs.textures["HOOKED"] = in.Ref();
			inputs.params["vpnn_gain"] = 0.125;
			CpuNetExecutor cpu;
			std::string err;
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			Assert::IsTrue(cpu.Prepare(NetDeviceContext(), pkg, pp, &err), W(err).c_str());
			NetTexture cout_;
			Assert::IsTrue(cpu.Run(NetDeviceContext(), inputs, cout_, &err), W(err).c_str());

			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			Assert::IsTrue(gpu.Prepare(g.Device(), pkg, pp, &err), W(err).c_str());
			NetRunInputs gin = inputs;
			gin.textures["HOOKED"].handle = const_cast<pl_tex_t*>(tin.tex);
			NetTexture out;
			Assert::IsTrue(gpu.Run(g.Device(), gin, out, &err), W(err).c_str());
			Assert::AreEqual(37, out.width);
			const CpuTexture got = g.Download(static_cast<pl_tex>(out.handle));
			const double d = MaxDiffCodes(got, cpu.Output());
			Log("synthetic: max |gpu - cpu| = " + std::to_string(d) + " codes");
			Assert::IsTrue(d <= 0.005, L"synthetic net: GPU vs CPU");
			// The half-size compute pass and its RPN size.
			const pl_tex half = static_cast<pl_tex>(gpu.Intermediate("TH"));
			Assert::IsNotNull(half);
			Assert::AreEqual(19, half->params.w, L"roundf(37 / 2 + 0.25)");
			// Pooling: a second frame reuses the textures.
			Assert::IsTrue(gpu.Run(g.Device(), gin, out, &err), W(err).c_str());
			Assert::IsTrue(static_cast<pl_tex>(gpu.Intermediate("TH")) == half, L"pass textures are pooled across frames");
		}

		// The fp16 readback in isolation: known values into r16f (emulated on D3D11: fp32 host layout)
		// and r16hf (half host layout), back through the same blit + download the net checks use.
		BEGIN_TEST_METHOD_ATTRIBUTE(R16fRoundTripReadback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(R16fRoundTripReadback)
		{
			NetGpu g;
			// Exactly representable in half: the logits of the 2026-10-24 report, signs, a subnormal,
			// the smallest normal and the largest half.
			const std::vector<float> exact = { 22.859375f, 22.84375f, 23.375f, -0.625f, 2.0f, -512.0f, -0.0078125f, 1.98046875f,
				6.103515625e-05f, 3.0f * 5.9604644775390625e-08f, 65504.0f, -1.0f };
			const int w = 4, h = 3;
			int formats = 0;
			for (const char* fmtName : { "r16f", "r16hf" })
			{
				const pl_fmt f = pl_find_named_fmt(g.gpu, fmtName);
				if (!f) { Log(std::string(fmtName) + ": not offered by this backend"); continue; }
				char info[160];
				snprintf(info, sizeof info, "%s: component_depth %d, host_bits %d, texel_size %zu, emulated %d", fmtName, f->component_depth[0], f->host_bits[0],
					f->texel_size, f->emulated ? 1 : 0);
				Log(info);
				{
					ScopedNetTex t(g.gpu, g.UploadNamed(fmtName, w, h, exact));
					Assert::IsNotNull(t.tex, W(std::string(fmtName) + ": upload").c_str());
					const CpuTexture got = g.Download(t.tex);
					for (int i = 0; i < w * h; ++i)
						Assert::AreEqual(exact[i], got.At(i % w, i / w), W(std::string(fmtName) + ": value " + std::to_string(i) + " did not round-trip").c_str());
				}
				// Non-representable values through an fp32 host layout: the GPU's half store, within one
				// half ulp of round-to-nearest-even (a store may truncate).
				if (f->host_bits[0] == 32)
				{
					const std::vector<float> rough = { 0.1f, -0.3f, 22.86f, 1.0f / 3.0f, 1000.7f, -7.77e-5f, 0.0f, 3.14159f, -2.71828f, 0.5f, 12345.6f, -0.05f };
					ScopedNetTex r(g.gpu, g.UploadNamed(fmtName, w, h, rough));
					Assert::IsNotNull(r.tex);
					const CpuTexture gr = g.Download(r.tex);
					for (int i = 0; i < w * h; ++i)
					{
						const float want = RoundToHalf(rough[i]), v = gr.At(i % w, i / w);
						int e = 0;
						std::frexp((std::max)(std::fabs(want), 6.103515625e-05f), &e);
						const float ulp = std::ldexp(1.0f, e - 11);
						Assert::IsTrue(std::fabs(v - want) <= ulp, W(std::string(fmtName) + ": " + std::to_string(rough[i]) + " read back as " + std::to_string(v)).c_str());
						Assert::AreEqual(RoundToHalf(v), v, W(std::string(fmtName) + ": the stored value is not a half").c_str());
					}
				}
				++formats;
			}
			Assert::IsTrue(formats > 0, L"no fp16 format to test");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuMatchesCpuOnTheSmokeExports)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuMatchesCpuOnTheSmokeExports)
		{
			NetGpu g;
			int ran = 0;
			std::string lastSkip;
			for (const char* set : kSets)
				for (const char* caseName : kCases)
				{
					const std::string name = std::string(set) + "/" + caseName;
					RefCase c;
					std::string skip, err;
					if (!LoadCase(name, c, &skip)) { lastSkip = name + ": " + skip; continue; }
					ScopedNetTexList uploaded(g.gpu);
					NetRunInputs gin = c.inputs;
					for (size_t k = 0; k < c.desc["bindings"].items.size(); ++k)
					{
						pl_tex t = uploaded.Add(g.Upload(c.textures[k]));
						gin.textures[c.desc["bindings"].items[k]["name"].text].handle = const_cast<pl_tex_t*>(t);
					}
					for (TexFormat fmt : { TexFormat::Rgba32f, TexFormat::Rgba16f })
					{
						if (fmt == TexFormat::Rgba16f && !c.pkg.fingerprint.fp16Allowed && c.pkg.fingerprint.intermediate == TexFormat::Rgba32f)
							continue;   // the fingerprint keeps rgba32f
						CpuNetExecutor cpu;
						Assert::IsTrue(RunCase(c, fmt, cpu, &err), W(err).c_str());
						PlNetRunner gpu;
						ScopedRunner rg{ gpu };
						NetPrepareParams pp;
						pp.intermediate = fmt;
						Assert::IsTrue(gpu.Prepare(g.Device(), c.pkg, pp, &err), W(name + ": " + err).c_str());
						NetTexture out;
						Assert::IsTrue(gpu.Run(g.Device(), gin, out, &err), W(name + ": " + err).c_str());
						const CpuTexture got = g.Download(static_cast<pl_tex>(out.handle));
						const double d = MaxDiffCodes(got, cpu.Output());
						const double tol = Tolerance(c.pkg, fmt);
						char line[200];
						snprintf(line, sizeof line, "%-27s %s: max |gpu - cpu| %.5f codes (tolerance %.3f); vs pytorch %.5f", name.c_str(),
							FormatName(fmt), d, tol, MaxDiffCodes(got, c.expected, c.outW, c.outH));
						Log(line);
						Assert::IsTrue(d <= tol, W(name + ": GPU vs CPU beyond the tolerance").c_str());
						// The gate branch, value by value, and the decisions (hard asserts at fp32 AND fp16).
						if (c.pkg.contract.tileGated && cpu.Texture("VPNNGATE"))
							CheckGateBranch(g, name, fmt, cpu, gpu);
					}
					++ran;
				}
			Log("ran " + std::to_string(ran) + " cases on the GPU");
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "GpuMatchesCpuOnTheSmokeExports",
				ran > 0, lastSkip.empty() ? "no smoke net export present" : lastSkip))
				return;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PostKernelHookEntryRunsD)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostKernelHookEntryRunsD)
		{
			RefCase c;
			std::string skip, err;
			const bool loaded = LoadCase("round1/D_hybrid_refine", c, &skip) || LoadCase("smoke/D_hybrid_refine", c, &skip);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "PostKernelHookEntryRunsD", loaded, skip))
				return;
			NetGpu g;
			ScopedNetTex out(g.gpu), src(g.gpu);
			for (size_t k = 0; k < c.desc["bindings"].items.size(); ++k)
			{
				const std::string n = c.desc["bindings"].items[k]["name"].text;
				(n == "SCALER_OUT" ? out : src).Reset(g.Upload(c.textures[k]));
			}
			Assert::IsNotNull(out.tex, L"SCALER_OUT texture upload");
			Assert::IsNotNull(src.tex, L"SCALER_SRC texture upload");
			// What AdaptiveDownscale's POST_KERNEL hook receives (PL_HOOK_SIG_TEX): the picture over the
			// destination rect at the texture origin.
			pl_hook_params hp{};
			hp.gpu = g.gpu;
			hp.dispatch = g.dispatch;
			hp.tex = out.tex;
			hp.dst_rect = { 0, 0, out.tex->params.w, out.tex->params.h };
			NetTexture srcTex;
			srcTex.handle = const_cast<pl_tex_t*>(src.tex);
			srcTex.width = src.tex->params.w;
			srcTex.height = src.tex->params.h;
			srcTex.components = 1;
			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			Assert::IsTrue(gpu.Prepare(PlNetRunner::DeviceFromHook(&hp), c.pkg, pp, &err), W(err).c_str());
			NetTexture result;
			Assert::IsTrue(gpu.RunInPostKernelHook(&hp, srcTex, result, &err), W(err).c_str());
			CpuNetExecutor cpu;
			Assert::IsTrue(RunCase(c, TexFormat::Rgba32f, cpu, &err), W(err).c_str());
			const double d = MaxDiffCodes(g.Download(static_cast<pl_tex>(result.handle)), cpu.Output());
			Log("D via the POST_KERNEL entry: max |gpu - cpu| " + std::to_string(d) + " codes");
			Assert::IsTrue(d <= Tolerance(c.pkg, TexFormat::Rgba32f));
			// A fractional source crop cannot be mapped exactly: refused, visibly.
			NetTexture cropped = srcTex;
			cropped.rect[0] = 0.5f; cropped.rect[1] = 0.0f; cropped.rect[2] = static_cast<float>(src.tex->params.w); cropped.rect[3] = static_cast<float>(src.tex->params.h);
			Assert::IsFalse(gpu.RunInPostKernelHook(&hp, cropped, result, &err));
			Assert::IsTrue(err.find("fractional") != std::string::npos, W(err).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuTimingIsRecordedAgainstTheSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuTimingIsRecordedAgainstTheSlot)
		{
			NetGpu g;
			pl_timer probe = pl_timer_create(g.gpu);
			const bool hasTimer = probe != nullptr;
			if (probe) pl_timer_destroy(g.gpu, &probe);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"GpuTimingIsRecordedAgainstTheSlot", hasTimer, "this device has no timer queries"))
				return;
			const NetPackage pkg = SyntheticPackage();
			CpuTexture in = SyntheticPlane(64, 32);
			ScopedNetTex tin(g.gpu, g.Upload(in));
			NetRunInputs inputs;
			inputs.textures["HOOKED"] = in.Ref();
			inputs.textures["HOOKED"].handle = const_cast<pl_tex_t*>(tin.tex);
			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			SlotTiming::Accumulator acc;
			gpu.SetTiming(&acc, SlotOf(pkg.role));
			std::string err;
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			Assert::IsTrue(gpu.Prepare(g.Device(), pkg, pp, &err), W(err).c_str());
			NetTexture out;
			for (int i = 0; i < 6 && !acc.Samples(PipelineSlots::Id::RepairEncoding); ++i)
			{
				Assert::IsTrue(gpu.Run(g.Device(), inputs, out, &err), W(err).c_str());
				pl_gpu_finish(g.gpu);
			}
			Assert::IsTrue(acc.Samples(PipelineSlots::Id::RepairEncoding) > 0, L"pl_timer results reach SlotTiming");
			Log("synthetic net GPU time: " + std::to_string(acc.MeanMs(PipelineSlots::Id::RepairEncoding)) + " ms (" + g.device + ")");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(UnsupportedFormatBypassesVisibly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UnsupportedFormatBypassesVisibly)
		{
			NetGpu g;
			const NetPackage pkg = SyntheticPackage();   // trained rgba32f, fp16 not proven
			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			gpu.DisableFormat(TexFormat::Rgba32f);
			FallbackStatus::Registry registry;
			NetBypassSet bypass(registry);
			NetSlot slot(gpu, bypass);
			NetRuntimeContext ctx = ContextMatching(pkg);
			ctx.policy.upstreamKey = Requirement::IfDeclared;
			Assert::IsFalse(slot.Load(g.Device(), pkg, ctx));
			Log(registry.Heading());
			Assert::IsTrue(registry.Heading().find("nets: bypassed (T_tiny: no usable intermediate format (trained rgba32f") != std::string::npos,
				W(registry.Heading()).c_str());
			// With the format back, the same slot loads and the entry clears.
			PlNetRunner ok;
			ScopedRunner rgOk{ ok };
			NetSlot slot2(ok, bypass);
			Assert::IsTrue(slot2.Load(g.Device(), pkg, ctx));
			Assert::AreEqual(std::string("Fallbacks engaged: none"), registry.Heading());
		}

		// ------------------------------------------------------------ fused compute (efficiency batch)
		BEGIN_TEST_METHOD_ATTRIBUTE(FusedLayersMatchTheCpuReference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FusedLayersMatchTheCpuReference)
		{
			NetGpu g;
			int ran = 0;
			std::string lastSkip;
			for (const char* set : kSets)
				for (const char* caseName : { "D_hybrid_refine", "A_motion_small_open", "A_single_small_open", "C_rebase_refine_h" })
				{
					const std::string name = std::string(set) + "/" + caseName;
					RefCase c;
					std::string skip, err;
					if (!LoadCase(name, c, &skip)) { lastSkip = name + ": " + skip; continue; }
					const std::vector<ConvLayer> layers = ExtractConvLayers(c.pkg);
					Assert::IsFalse(layers.empty(), W(name + ": no fusable conv layers found").c_str());
					ScopedNetTexList uploaded(g.gpu);
					NetRunInputs gin = c.inputs;
					for (size_t k = 0; k < c.desc["bindings"].items.size(); ++k)
					{
						pl_tex t = uploaded.Add(g.Upload(c.textures[k]));
						gin.textures[c.desc["bindings"].items[k]["name"].text].handle = const_cast<pl_tex_t*>(t);
					}
					CpuNetExecutor cpu;
					Assert::IsTrue(RunCase(c, TexFormat::Rgba32f, cpu, &err), W(err).c_str());
					struct Variant { const char* label; FusedKind kind; bool fp16; };
					const Variant variants[] = { { "direct", FusedKind::Direct, false }, { "winograd", FusedKind::Winograd, false },
						{ "direct+fp16", FusedKind::Direct, true }, { "winograd+fp16", FusedKind::Winograd, true } };
					CpuNetExecutor cpu16;
					const bool fp16Ok = c.pkg.fingerprint.fp16Allowed;
					if (fp16Ok) Assert::IsTrue(RunCase(c, TexFormat::Rgba16f, cpu16, &err), W(err).c_str());
					for (const Variant& v : variants)
					{
						PlNetRunner gpu;
						ScopedRunner rg{ gpu };
						gpu.SetFusion(true, v.kind, v.fp16);
						NetPrepareParams pp;
						pp.intermediate = TexFormat::Rgba32f;
						if (v.fp16 && !fp16Ok)
						{
							Assert::IsFalse(gpu.Prepare(g.Device(), c.pkg, pp, &err), W(name + ": fp16 storage must be refused").c_str());
							continue;
						}
						Assert::IsTrue(gpu.Prepare(g.Device(), c.pkg, pp, &err), W(name + ": " + err).c_str());
						Assert::AreEqual(layers.size(), gpu.FusedLayers(), W(name + ": every extracted layer fuses").c_str());
						NetTexture out;
						Assert::IsTrue(gpu.Run(g.Device(), gin, out, &err), W(name + " " + v.label + ": " + err).c_str());
						const double d = MaxDiffCodes(g.Download(static_cast<pl_tex>(out.handle)), v.fp16 ? cpu16.Output() : cpu.Output());
						const double tol = Tolerance(c.pkg, v.fp16 ? TexFormat::Rgba16f : TexFormat::Rgba32f);
						char line[200];
						snprintf(line, sizeof line, "%-27s fused %-14s (%zu layers): max |gpu - cpu| %.5f codes", name.c_str(), v.label, layers.size(), d);
						Log(line);
						Assert::IsTrue(d <= tol, W(name + " " + v.label + ": fused output beyond the tolerance").c_str());
						if (c.pkg.contract.tileGated && cpu.Texture("VPNNGATE"))
						{
							const CpuTexture gate = g.Download(static_cast<pl_tex>(gpu.Intermediate("VPNNGATE")));
							const CpuTexture& cg = *cpu.Texture("VPNNGATE");
							for (int y = 0; y < cg.height; ++y)
								for (int x = 0; x < cg.width; ++x)
									Assert::AreEqual(cg.At(x, y) > 0.0f, gate.At(x, y) > 0.0f, W(name + ": a gate tile flipped").c_str());
						}
					}
					++ran;
				}
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "FusedLayersMatchTheCpuReference",
				ran > 0, lastSkip.empty() ? "no net export present" : lastSkip))
				return;
		}

		// Timing: exported passes vs fused (direct / Winograd, fp32 / fp16) for D at the projector
		// size (2160 source -> 2560x1600). Hardware GPU only (VP_TEST_GPU=hardware), short.
		BEGIN_TEST_METHOD_ATTRIBUTE(FusedTimingVsExportedPasses)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FusedTimingVsExportedPasses)
		{
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"FusedTimingVsExportedPasses", Env("VP_TEST_GPU") == "hardware", "timing needs VP_TEST_GPU=hardware"))
				return;
			RefCase c;
			std::string skip, err;
			const bool loaded = LoadCase("round1/D_hybrid_refine", c, &skip) || LoadCase("smoke/D_hybrid_refine", c, &skip);
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus, "FusedTimingVsExportedPasses", loaded, skip))
				return;
			const size_t expectedFused = ExtractConvLayers(c.pkg).size();
			Assert::IsTrue(expectedFused > 0, L"D_hybrid_refine must have fusable conv layers");
			NetGpu g;
			pl_timer timerProbe = pl_timer_create(g.gpu);
			const bool hasTimers = timerProbe != nullptr;
			if (timerProbe) pl_timer_destroy(g.gpu, &timerProbe);
			const int ow = 2560, oh = 1600, sw = 3840, sh = 2160;
			CpuTexture out(ow, oh, 1), src(sw, sh, 1), zero(ow, oh, 1);
			uint32_t seed = 12345;
			auto rnd = [&]() { seed = seed * 1664525u + 1013904223u; return 0.2f + 0.6f * static_cast<float>(seed >> 8) / 16777216.0f; };
			for (size_t i = 0; i < out.rgba.size(); i += 4) out.rgba[i] = rnd();
			for (size_t i = 0; i < src.rgba.size(); i += 4) src.rgba[i] = rnd();
			ScopedNetTex tout(g.gpu, g.Upload(out)), tsrc(g.gpu, g.Upload(src));
			NetRunInputs in;
			in.textures["SCALER_OUT"] = out.Ref();
			in.textures["SCALER_OUT"].handle = const_cast<pl_tex_t*>(tout.tex);
			in.textures["SCALER_SRC"] = src.Ref();
			in.textures["SCALER_SRC"].handle = const_cast<pl_tex_t*>(tsrc.tex);
			struct Variant { const char* label; bool fused; FusedKind kind; bool fp16; };
			const Variant variants[] = { { "exported passes", false, FusedKind::Direct, false }, { "fused direct", true, FusedKind::Direct, false },
				{ "fused winograd", true, FusedKind::Winograd, false }, { "fused direct fp16", true, FusedKind::Direct, true },
				{ "fused winograd fp16", true, FusedKind::Winograd, true } };
			CpuTexture exportedRef;
			for (const Variant& v : variants)
			{
				PlNetRunner gpu;
				ScopedRunner rg{ gpu };
				if (v.fused) gpu.SetFusion(true, v.kind, v.fp16);
				SlotTiming::Accumulator acc;
				gpu.SetTiming(&acc, PipelineSlots::Id::ScalingOutput);
				NetPrepareParams pp;
				pp.intermediate = TexFormat::Rgba32f;
				Assert::IsTrue(gpu.Prepare(g.Device(), c.pkg, pp, &err), W(err).c_str());
				if (!v.fused)
					Assert::AreEqual<size_t>(0u, gpu.FusedLayers(), L"exported passes negative control must not fuse layers");
				else
					Assert::AreEqual(expectedFused, gpu.FusedLayers(), W(std::string(v.label) + ": every extracted conv layer must fuse").c_str());
				NetTexture o;
				for (int f = 0; f < 24; ++f)
				{
					Assert::IsTrue(gpu.Run(g.Device(), in, o, &err), W(err).c_str());
					pl_gpu_finish(g.gpu);
					if (f == 3) acc = SlotTiming::Accumulator();   // drop warm-up (shader compiles)
				}
				const CpuTexture got = g.Download(static_cast<pl_tex>(o.handle));
				if (!v.fused)
				{
					exportedRef = got;
					Assert::IsTrue(MaxDiffCodes(exportedRef, zero) > 0.01, L"exported passes output must be non-trivial");
				}
				else
				{
					const double diff = MaxDiffCodes(got, exportedRef);
					const double tol = Tolerance(c.pkg, v.fp16 ? TexFormat::Rgba16f : TexFormat::Rgba32f);
					Assert::IsTrue(std::isfinite(diff) && diff <= tol,
						W(std::string(v.label) + ": fused output drifted from exported passes").c_str());
				}
				if (hasTimers)
				{
					const uint64_t samples = acc.Samples(PipelineSlots::Id::ScalingOutput);
					const double meanMs = acc.MeanMs(PipelineSlots::Id::ScalingOutput);
					Assert::IsTrue(samples > 0, W(std::string(v.label) + ": expected GPU timer samples").c_str());
					Assert::IsTrue(std::isfinite(meanMs) && meanMs > 0.0, W(std::string(v.label) + ": expected positive finite mean GPU time").c_str());
				}
				char line[160];
				snprintf(line, sizeof line, "D %dx%d (src %dx%d) %-20s mean %.3f ms over %llu frames (%s)", ow, oh, sw, sh, v.label,
					acc.MeanMs(PipelineSlots::Id::ScalingOutput), static_cast<unsigned long long>(acc.Samples(PipelineSlots::Id::ScalingOutput)), g.device.c_str());
				Log(line);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SelfSavePingPongResizeAndStrictR16OutputMatchCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SelfSavePingPongResizeAndStrictR16OutputMatchCpu)
		{
			NetGpu g;
			// Exercises same-size self-SAVE (SRV+RTV hazard) and resized compute self-SAVE (TextureByPoolKey UAF hazard).
			const ParseResult pr = ParseShaderText(
				"//!DESC init S0\n//!HOOK LUMA\n//!BIND HOOKED\n//!SAVE S0\n//!COMPONENTS 1\n\n"
				"vec4 hook() {\n"
				"    ivec2 p = ivec2(gl_FragCoord.xy);\n"
				"    float v = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n"
				"    return vec4(v * 0.75 + 0.05, 0.0, 0.0, 1.0);\n"
				"}\n\n"
				"//!DESC self-save same-size S0\n//!HOOK LUMA\n//!BIND S0\n//!SAVE S0\n//!COMPONENTS 1\n\n"
				"ivec2 mi(ivec2 p, ivec2 s) { p = abs(p); return max((s - 1) - abs((s - 1) - p), ivec2(0)); }\n"
				"vec4 hook() {\n"
				"    ivec2 p = ivec2(gl_FragCoord.xy);\n"
				"    ivec2 s = ivec2(S0_size);\n"
				"    float a = texelFetch(S0_raw, p, 0).x * S0_mul;\n"
				"    float b = texelFetch(S0_raw, mi(p + ivec2(1, 0), s), 0).x * S0_mul;\n"
				"    return vec4(0.6 * a + 0.4 * b, 0.0, 0.0, 1.0);\n"
				"}\n\n"
				"//!DESC self-save resize compute S0\n//!HOOK LUMA\n//!BIND S0\n//!COMPUTE 8 8\n//!SAVE S0\n"
				"//!WIDTH HOOKED.w 2 / 0.25 +\n//!HEIGHT HOOKED.h 2 / 0.25 +\n//!COMPONENTS 1\n\n"
				"void hook() {\n"
				"    ivec2 P = ivec2(gl_GlobalInvocationID.xy);\n"
				"    if (any(greaterThanEqual(P, imageSize(out_image)))) return;\n"
				"    ivec2 q = min(P * 2, ivec2(S0_size) - ivec2(1));\n"
				"    float v = texelFetch(S0_raw, q, 0).x * S0_mul;\n"
				"    imageStore(out_image, P, vec4(v, 0.0, 0.0, 1.0));\n"
				"}\n\n"
				"//!DESC combine\n//!HOOK LUMA\n//!BIND HOOKED\n//!BIND S0\n//!COMPONENTS 1\n\n"
				"vec4 hook() {\n"
				"    ivec2 p = ivec2(gl_FragCoord.xy);\n"
				"    float base = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n"
				"    float h = texelFetch(S0_raw, p / 2, 0).x * S0_mul;\n"
				"    return vec4(0.5 * base + 0.5 * h, 0.0, 0.0, 1.0);\n"
				"}\n", "self_save_pingpong");
			Assert::IsTrue(pr.ok, W(pr.error).c_str());

			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			CpuNetExecutor cpu;
			ScopedNetTex tin(g.gpu);
			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			std::string err;
			Assert::IsNull(gpu.OwnerGpu());
			Assert::IsTrue(cpu.Prepare(NetDeviceContext(), pr.package, pp, &err), W(err).c_str());
			Assert::IsTrue(gpu.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());
			Assert::IsTrue(gpu.OwnerGpu() == g.Device().gpu);

			const int sizes[][2] = { { 19, 11 }, { 23, 15 } };
			for (size_t s = 0; s < 2; ++s)
			{
				CpuTexture in = SyntheticPlane(sizes[s][0], sizes[s][1]);
				tin.Reset(g.Upload(in));
				NetRunInputs cin, gin;
				cin.textures["HOOKED"] = in.Ref();
				gin.textures["HOOKED"] = in.Ref();
				gin.textures["HOOKED"].handle = const_cast<pl_tex_t*>(tin.tex);
				NetTexture cout_, gout;
				Assert::IsTrue(cpu.Run(NetDeviceContext(), cin, cout_, &err), W(err).c_str());
				Assert::IsTrue(gpu.Run(g.Device(), gin, gout, &err), W(err).c_str());
				const CpuTexture got = g.Download(static_cast<pl_tex>(gout.handle));
				Assert::IsTrue(MaxDiffCodes(got, cpu.Output()) <= 0.005);
				tin.Reset();
			}
			gpu.Release();
			Assert::IsNull(gpu.OwnerGpu());
			gpu.ForgetGpuHandles();

			// Strict R16Unorm output refuses Prepare when r16 is unavailable rather than falling back to float.
			PlNetRunner strictR16;
			ScopedRunner rgStrict{ strictR16 };
			strictR16.DisableFormat(TexFormat::R16Unorm);
			NetPrepareParams r16pp;
			r16pp.intermediate = TexFormat::Rgba32f;
			r16pp.output = TexFormat::R16Unorm;
			Assert::IsFalse(strictR16.Prepare(g.Device(), pr.package, r16pp, &err));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PostKernelHookDci4kOutputAndRangeScaledMonoMatchCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostKernelHookDci4kOutputAndRangeScaledMonoMatchCpu)
		{
			NetGpu g;
			const ParseResult pr = ParseShaderText(
				"//!DESC D src copy\n//!HOOK SCALER_SRC\n//!BIND HOOKED\n//!SAVE DSRC\n//!COMPONENTS 1\n\n"
				"vec4 hook() {\n"
				"    ivec2 p = ivec2(gl_FragCoord.xy);\n"
				"    return vec4(texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul, 0.0, 0.0, 1.0);\n"
				"}\n\n"
				"//!DESC D out blend\n//!HOOK SCALER_OUT\n//!BIND HOOKED\n//!BIND DSRC\n//!COMPONENTS 1\n\n"
				"vec4 hook() {\n"
				"    float y = texelFetch(HOOKED_raw, ivec2(gl_FragCoord.xy), 0).x * HOOKED_mul;\n"
				"    float s = DSRC_tex(HOOKED_pos).x;\n"
				"    return vec4(y + 0.25 * (s - y), 0.0, 0.0, 1.0);\n"
				"}\n", "d_postkernel_synth");
			Assert::IsTrue(pr.ok, W(pr.error).c_str());

			// DCI-width SCALER_OUT (4096 > 3840) with UHD-legal 1-component SCALER_SRC (64x4) and full->limited range scaling.
			const int ow = 4096, oh = 4, sw = 64, sh = 4;
			CpuTexture outRgb(ow, oh, 4), srcMono(sw, sh, 1);
			for (int y = 0; y < oh; ++y)
				for (int x = 0; x < ow; ++x)
				{
					const float u = static_cast<float>((x * 5 + y * 3) % 17) / 16.0f;
					float* px = &outRgb.rgba[(static_cast<size_t>(y) * ow + x) * 4];
					px[0] = 0.20f + 0.30f * u;
					px[1] = 0.35f + 0.20f * u;
					px[2] = 0.50f - 0.10f * u;
					px[3] = 0.875f;
				}
			for (size_t i = 0; i < srcMono.rgba.size(); i += 4) srcMono.rgba[i] = 0.60f;
			ScopedNetTex tout(g.gpu, g.Upload(outRgb)), tsrc(g.gpu, g.Upload(srcMono));
			ScopedNetTex toutMono(g.gpu), tsrcHi(g.gpu);

			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			std::string err;
			Assert::IsTrue(gpu.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());

			pl_hook_params hp{};
			hp.gpu = g.gpu;
			hp.dispatch = g.dispatch;
			hp.tex = tout.tex;
			hp.dst_rect = { 0, 0, ow, oh };
			NetTexture srcTex = srcMono.Ref();
			srcTex.handle = const_cast<pl_tex_t*>(tsrc.tex);

			PlNetRunner::PostKernelOptions opt;
			opt.rangeScale = 876.0f / 1023.0f;
			opt.rangeOffset = 64.0f / 1023.0f;
			NetTexture resTex;
			Assert::IsTrue(gpu.RunInPostKernelHook(&hp, srcTex, resTex, &err, opt), W(err).c_str());
			const CpuTexture got = g.Download(static_cast<pl_tex>(resTex.handle));
			Assert::AreEqual(ow, got.width);
			Assert::AreEqual(oh, got.height);
			for (int x = 0; x < ow; x += 257)
			{
				const float r0 = outRgb.At(x, 1, 0), g0 = outRgb.At(x, 1, 1), b0 = outRgb.At(x, 1, 2);
				const float y0 = LumaCoeff::LumaOf(r0, g0, b0, opt.kr, opt.kb);
				const float d = 0.25f * (0.60f - y0);
				Assert::AreEqual(r0 + d, got.At(x, 1, 0), 1e-5f);
				Assert::AreEqual(g0 + d, got.At(x, 1, 1), 1e-5f);
				Assert::AreEqual(b0 + d, got.At(x, 1, 2), 1e-5f);
				Assert::AreEqual(0.875f, got.At(x, 1, 3), 1e-6f);
			}

			// Non-positive or non-finite rangeScale is refused cleanly without division by zero.
			PlNetRunner::PostKernelOptions badOpt = opt;
			badOpt.rangeScale = 0.0f;
			Assert::IsFalse(gpu.RunInPostKernelHook(&hp, srcTex, resTex, &err, badOpt));
			badOpt.rangeScale = NAN;
			Assert::IsFalse(gpu.RunInPostKernelHook(&hp, srcTex, resTex, &err, badOpt));

			// 1-component SCALER_OUT with range scaling + clampToUnit keeps 1-component output in [0, 1].
			CpuTexture outMono(16, 4, 1);
			for (size_t i = 0; i < outMono.rgba.size(); i += 4) outMono.rgba[i] = 0.96f;
			for (size_t i = 0; i < srcMono.rgba.size(); i += 4) srcMono.rgba[i] = 1.25f;
			toutMono.Reset(g.Upload(outMono));
			tsrcHi.Reset(g.Upload(srcMono));
			hp.tex = toutMono.tex;
			hp.dst_rect = { 0, 0, 16, 4 };
			srcTex.handle = const_cast<pl_tex_t*>(tsrcHi.tex);
			opt.clampToUnit = true;
			Assert::IsTrue(gpu.RunInPostKernelHook(&hp, srcTex, resTex, &err, opt), W(err).c_str());
			const CpuTexture gotMono = g.Download(static_cast<pl_tex>(resTex.handle));
			Assert::AreEqual(1, gotMono.components);
			Assert::AreEqual(1.0f, gotMono.At(0, 0, 0), 1e-5f);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(NestedParenthesisTanhClampsStayFiniteOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NestedParenthesisTanhClampsStayFiniteOnGpu)
		{
			NetGpu g;
			const ParseResult pr = ParseShaderText(
				"//!DESC nested tanh clamp\n//!HOOK LUMA\n//!BIND HOOKED\n//!COMPONENTS 1\n\n"
				"// tanh((comment_unclosed\n"
				"/* tanh((block_comment_unclosed */\n"
				"float my_tanh(float v) { return v * 0.25; }\n"
				"vec4 hook() {\n"
				"    ivec2 p = ivec2(gl_FragCoord.xy);\n"
				"    float c = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n"
				"    float pos = tanh((c + 1.0) * (250.0 + 150.0));\n"
				"    float neg = tanh(-((c + 1.0) * 300.0));\n"
				"    float nested = tanh(tanh((c * 200.0)) * 25.0);\n"
				"    vec4 vt = tanh(vec4((c + 1.0) * 400.0, -300.0, 15.0, 0.0));\n"
				"    return vec4(0.25 * (pos - neg) + 0.25 * nested + 0.1 * (vt.x - vt.y + vt.z + vt.w) + my_tanh(c), 0.0, 0.0, 1.0);\n"
				"}\n", "nested_tanh");
			Assert::IsTrue(pr.ok, W(pr.error).c_str());

			CpuTexture in = SyntheticPlane(8, 4);
			ScopedNetTex tin(g.gpu, g.Upload(in));
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			CpuNetExecutor cpu;
			PlNetRunner gpu;
			ScopedRunner rg{ gpu };
			std::string err;
			Assert::IsTrue(cpu.Prepare(NetDeviceContext(), pr.package, pp, &err), W(err).c_str());
			Assert::IsTrue(gpu.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());
			NetRunInputs cin, gin;
			cin.textures["HOOKED"] = in.Ref();
			gin.textures["HOOKED"] = in.Ref();
			gin.textures["HOOKED"].handle = const_cast<pl_tex_t*>(tin.tex);
			NetTexture cout_, gout;
			Assert::IsTrue(cpu.Run(NetDeviceContext(), cin, cout_, &err), W(err).c_str());
			Assert::IsTrue(gpu.Run(g.Device(), gin, gout, &err), W(err).c_str());
			const CpuTexture got = g.Download(static_cast<pl_tex>(gout.handle));
			for (int y = 0; y < got.height; ++y)
				for (int x = 0; x < got.width; ++x)
					Assert::IsTrue(std::isfinite(got.At(x, y)));
			Assert::IsTrue(MaxDiffCodes(got, cpu.Output()) <= 0.005);

			// Same-runner negative control (TD-50): a malformed GLSL pass after a valid frame must fail
			// PlNetRunner::Run with non-empty err and never return stale pooled output.
			const ParseResult badPr = ParseShaderText(
				"//!DESC malformed glsl\n//!HOOK LUMA\n//!BIND HOOKED\n//!COMPONENTS 1\n\n"
				"vec4 hook() { return definitely_undeclared_glsl_symbol; }\n", "malformed_glsl");
			Assert::IsTrue(badPr.ok, W(badPr.error).c_str());
			Assert::IsTrue(gpu.Prepare(g.Device(), badPr.package, pp, &err), W(err).c_str());
			NetTexture badOut;
			err.clear();
			Assert::IsFalse(gpu.Run(g.Device(), gin, badOut, &err), L"malformed GLSL pass must fail PlNetRunner::Run");
			Assert::IsFalse(err.empty(), L"malformed GLSL failure must report non-empty error");
			Assert::IsNull(badOut.handle, L"failed Run must not return a stale pooled output handle");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RgbLumaDeltaPassClampToUnitBtbWtwAndNanGuardOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RgbLumaDeltaPassClampToUnitBtbWtwAndNanGuardOnGpu)
		{
			// TRK2-02: execute kRgbLumaDeltaPass directly on 4-component rgba32f HOOKED on D3D11 GPU with
			// vp_clamp_unit = 1.0 (headroom clamp), vp_clamp_unit = 0.0 (float BTB/WTW), and NaN/+Inf/-Inf texels.
			NetGpu g;
			const ParseResult pr = ParseShaderText(kRgbLumaDeltaPass, "vp_rgb_luma_delta_gpu");
			Assert::IsTrue(pr.ok, W(pr.error).c_str());

			PlNetRunner runner;
			struct RunnerG { PlNetRunner& r; ~RunnerG() { r.Release(); } } rg{ runner };
			struct TexG { pl_gpu gpu; pl_tex t; ~TexG() { if (gpu && t) pl_tex_destroy(gpu, &t); } };
			NetPrepareParams pp;
			pp.intermediate = TexFormat::Rgba32f;
			pp.skipSizeBypass = true;
			std::string err;
			Assert::IsTrue(runner.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());

			const int w = 4, h = 1;
			CpuTexture rgb(w, h, 4), lb(w, h, 1), la(w, h, 1);
			const float orig[16] = {
				0.98f, 0.45f, 0.12f, 1.0f,
				0.85f, 0.30f, 0.01f, 0.75f,
				0.40f, 0.55f, 0.25f, 1.0f,
				1.05f, 0.50f, -0.04f, 1.0f
			};
			const float lbV[4] = { 0.50f, 0.40f, 0.45f, 0.50f };
			const float laV[4] = { 0.58f, 0.33f, 0.49f, 0.56f };
			std::memcpy(rgb.rgba.data(), orig, sizeof(orig));
			for (int x = 0; x < w; ++x) { lb.rgba[x * 4] = lbV[x]; la.rgba[x * 4] = laV[x]; }
			TexG tRgb{ g.gpu, g.Upload(rgb) }, tLb{ g.gpu, g.Upload(lb) }, tLa{ g.gpu, g.Upload(la) };

			auto runGpu = [&](bool clampUnit, pl_tex tr, pl_tex t0, pl_tex t1) {
				NetRunInputs in;
				in.textures["HOOKED"] = rgb.Ref(); in.textures["HOOKED"].handle = const_cast<pl_tex_t*>(tr);
				in.textures["LUMA_BEFORE"] = lb.Ref(); in.textures["LUMA_BEFORE"].handle = const_cast<pl_tex_t*>(t0);
				in.textures["LUMA_AFTER"] = la.Ref(); in.textures["LUMA_AFTER"].handle = const_cast<pl_tex_t*>(t1);
				in.params["vp_delta_scale"] = kLimitedToFullDeltaScale;
				in.params["vp_clamp_unit"] = clampUnit ? 1.0 : 0.0;
				NetTexture out;
				Assert::IsTrue(runner.Run(g.Device(), in, out, &err), W(err).c_str());
				return g.Download(static_cast<pl_tex>(out.handle));
			};

			// (a) vp_clamp_unit = 1.0 matches CPU AddLumaDeltaToRgb within 1e-5f and preserves chroma.
			std::vector<float> refClamp(orig, orig + 16);
			RgbDeltaOptions optC; optC.clampToUnit = true; optC.deltaScale = kLimitedToFullDeltaScale;
			AddLumaDeltaToRgb(lbV, laV, w, refClamp.data(), w * 4, 4, w, h, optC);
			const CpuTexture gotClamp = runGpu(true, tRgb.t, tLb.t, tLa.t);
			for (int x = 0; x < w; ++x)
				for (int ch = 0; ch < 4; ++ch)
					Assert::AreEqual(refClamp[x * 4 + ch], gotClamp.At(x, 0, ch), 1e-5f, L"TRK2-02: GPU kRgbLumaDeltaPass clamp=1 must match CPU");

			// (b) vp_clamp_unit = 0.0 preserves BTB/WTW float excursions unclamped.
			std::vector<float> refFloat(orig, orig + 16);
			RgbDeltaOptions optF; optF.clampToUnit = false; optF.deltaScale = kLimitedToFullDeltaScale;
			AddLumaDeltaToRgb(lbV, laV, w, refFloat.data(), w * 4, 4, w, h, optF);
			const CpuTexture gotFloat = runGpu(false, tRgb.t, tLb.t, tLa.t);
			for (int ch = 0; ch < 4; ++ch)
				Assert::AreEqual(refFloat[12 + ch], gotFloat.At(3, 0, ch), 1e-5f, L"TRK2-02: GPU kRgbLumaDeltaPass clamp=0 must preserve BTB/WTW");
			Assert::IsTrue(gotFloat.At(3, 0, 0) > 1.05f);

			// (c) IEEE NaN / +Inf / -Inf injected into HOOKED, LUMA_BEFORE, LUMA_AFTER stays 100% finite on D3D11 HLSL.
			CpuTexture rgbNan = rgb, lbNan = lb, laNan = la;
			rgbNan.rgba[0] = std::numeric_limits<float>::quiet_NaN();
			lbNan.rgba[4] = std::numeric_limits<float>::infinity();
			laNan.rgba[8] = -std::numeric_limits<float>::infinity();
			TexG tRgbN{ g.gpu, g.Upload(rgbNan) }, tLbN{ g.gpu, g.Upload(lbNan) }, tLaN{ g.gpu, g.Upload(laNan) };
			const CpuTexture gotNan = runGpu(true, tRgbN.t, tLbN.t, tLaN.t);
			for (int x = 0; x < w; ++x)
				for (int ch = 0; ch < 4; ++ch)
					Assert::IsTrue(std::isfinite(gotNan.At(x, 0, ch)), L"TRK2-02: GPU kRgbLumaDeltaPass 0x7f800000u firewall must keep output finite");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ParamSsboSpillFusedOverflowCapSizeExprAndParamBoundsOnGpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ParamSsboSpillFusedOverflowCapSizeExprAndParamBoundsOnGpu)
		{
			NetGpu g;

			// Part 1: 14 //!BIND textures + 2 //!PARAMs (float, int) across fragment + //!COMPUTE 8 8 passes over 4 frames.
			{
				std::string src;
				src += "//!PARAM p_gain\n//!TYPE float\n//!MINIMUM 0.0\n//!MAXIMUM 4.0\n1.0\n\n";
				src += "//!PARAM p_step\n//!TYPE int\n//!MINIMUM 0\n//!MAXIMUM 10\n1\n\n";
				src += "//!DESC spill_frag\n//!HOOK LUMA\n//!BIND HOOKED\n";
				for (int i = 1; i <= 13; ++i)
					src += "//!BIND T" + std::to_string(i) + "\n";
				src += "//!SAVE MID\n//!COMPONENTS 1\n\n";
				src += "vec4 hook() {\n";
				src += "    ivec2 p = ivec2(gl_FragCoord.xy);\n";
				src += "    float s = texelFetch(HOOKED_raw, p, 0).x * HOOKED_mul;\n";
				for (int i = 1; i <= 13; ++i)
					src += "    s += texelFetch(T" + std::to_string(i) + "_raw, p, 0).x * T" + std::to_string(i) + "_mul;\n";
				src += "    return vec4(s * (p_gain * 0.05) + float(p_step) * 0.01, 0.0, 0.0, 1.0);\n";
				src += "}\n\n";

				src += "//!DESC spill_comp\n//!HOOK LUMA\n//!BIND MID\n";
				for (int i = 1; i <= 13; ++i)
					src += "//!BIND T" + std::to_string(i) + "\n";
				src += "//!COMPUTE 8 8\n//!COMPONENTS 1\n\n";
				src += "void hook() {\n";
				src += "    ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n";
				src += "    if (any(greaterThanEqual(p, imageSize(out_image)))) return;\n";
				src += "    float v = texelFetch(MID_raw, p, 0).x * MID_mul;\n";
				for (int i = 1; i <= 13; ++i)
					src += "    v += 0.01 * (texelFetch(T" + std::to_string(i) + "_raw, p, 0).x * T" + std::to_string(i) + "_mul);\n";
				src += "    v += p_gain * 0.02 + float(p_step) * 0.005;\n";
				src += "    imageStore(out_image, p, vec4(v, 0.0, 0.0, 1.0));\n";
				src += "}\n";

				const ParseResult pr = ParseShaderText(src, "gap10_spill_14bind");
				Assert::IsTrue(pr.ok, W(pr.error).c_str());

				const int w = 8, h = 8;
				std::vector<CpuTexture> cpuTex;
				std::vector<ScopedNetTex> gpuTex;
				cpuTex.reserve(14);
				gpuTex.reserve(14);
				for (int i = 0; i < 14; ++i)
				{
					CpuTexture t(w, h, 1);
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
							t.rgba[(y * w + x) * 4] = 0.05f * static_cast<float>(i + 1) + 0.01f * static_cast<float>((x + y) & 7);
					gpuTex.emplace_back(g.gpu, g.Upload(t));
					cpuTex.push_back(std::move(t));
				}

				NetPrepareParams pp;
				pp.intermediate = TexFormat::Rgba32f;
				CpuNetExecutor cpu;
				PlNetRunner gpu;
				ScopedRunner rg{ gpu };
				std::string err;
				Assert::IsTrue(cpu.Prepare(NetDeviceContext(), pr.package, pp, &err), W(err).c_str());
				Assert::IsTrue(gpu.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());

				for (int frame = 0; frame < 4; ++frame)
				{
					NetRunInputs cin, gin;
					cin.textures["HOOKED"] = cpuTex[0].Ref();
					gin.textures["HOOKED"] = cpuTex[0].Ref();
					gin.textures["HOOKED"].handle = const_cast<pl_tex_t*>(gpuTex[0].tex);
					for (int i = 1; i <= 13; ++i)
					{
						const std::string name = "T" + std::to_string(i);
						cin.textures[name] = cpuTex[static_cast<size_t>(i)].Ref();
						gin.textures[name] = cpuTex[static_cast<size_t>(i)].Ref();
						gin.textures[name].handle = const_cast<pl_tex_t*>(gpuTex[static_cast<size_t>(i)].tex);
					}
					const double gain = 0.5 + 0.5 * static_cast<double>(frame);
					const double step = static_cast<double>(frame + 1);
					cin.params["p_gain"] = gain;
					cin.params["p_step"] = step;
					gin.params["p_gain"] = gain;
					gin.params["p_step"] = step;

					NetTexture cout_, gout;
					Assert::IsTrue(cpu.Run(NetDeviceContext(), cin, cout_, &err), W(err).c_str());
					Assert::IsTrue(gpu.Run(g.Device(), gin, gout, &err), W(err).c_str());
					const CpuTexture got = g.Download(static_cast<pl_tex>(gout.handle));
					Assert::IsTrue(MaxDiffCodes(got, cpu.Output()) <= 1e-4,
						L"GAP-10: 14-bind fragment + compute SSBO spill must match CpuNetExecutor within <= 1e-4");
				}
			}

			// Part 2: 9-layer fusable conv package where each layer binds >= 14 descriptors (13 inputs + 1 output = 14):
			// PlNetRunner caps fused overflow layers at 8 (kMaxParamSsboOverflowPassesPerFrame) and runs layer 9 exported.
			{
				std::string src;
				for (int l = 0; l < 9; ++l)
				{
					src += "//!DESC layer_" + std::to_string(l) + "\n//!HOOK LUMA\n";
					for (int i = 0; i < 13; ++i)
						src += "//!BIND IN" + std::to_string(i) + "\n";
					src += "//!SAVE L" + std::to_string(l) + "_0\n//!COMPONENTS 4\n\n";
					src += "ivec2 mi(ivec2 p, ivec2 s) { return clamp(p, ivec2(0), s - ivec2(1)); }\n";
					src += "vec4 hook() {\n";
					src += "    vec4 r = vec4(0.01, 0.02, 0.03, 0.04);\n";
					const std::string w = std::to_string(0.02 + 0.005 * static_cast<double>(l));
					for (int i = 0; i < 13; ++i)
					{
						const std::string nm = "IN" + std::to_string(i);
						src += "    r += mat4(" + w + ",0.0,0.0,0.0, 0.0," + w + ",0.0,0.0, 0.0,0.0," + w + ",0.0, 0.0,0.0,0.0," + w + ") * (texelFetch("
							+ nm + "_raw, mi(ivec2(" + nm + "_pos * " + nm + "_size) + ivec2(0, 0), ivec2(" + nm + "_size)), 0) * " + nm + "_mul);\n";
					}
					src += "    return max(r, vec4(0.0));\n";
					src += "}\n\n";
				}
				src += "//!DESC sum_9layers\n//!HOOK LUMA\n";
				for (int l = 0; l < 9; ++l)
					src += "//!BIND L" + std::to_string(l) + "_0\n";
				src += "//!COMPONENTS 4\n\nvec4 hook() {\n    ivec2 p = ivec2(gl_FragCoord.xy);\n    vec4 s = vec4(0.0);\n";
				for (int l = 0; l < 9; ++l)
					src += "    s += texelFetch(L" + std::to_string(l) + "_0_raw, p, 0) * L" + std::to_string(l) + "_0_mul;\n";
				src += "    return s * 0.1;\n}\n";

				const ParseResult pr = ParseShaderText(src, "gap10_9layer_overflow");
				Assert::IsTrue(pr.ok, W(pr.error).c_str());
				const auto extracted = ExtractConvLayers(pr.package);
				Assert::AreEqual<size_t>(9, extracted.size(), L"precondition: synthetic package must extract 9 fusable conv layers");

				const int w = 8, h = 8;
				std::vector<CpuTexture> cpuIn;
				std::vector<ScopedNetTex> gpuIn;
				cpuIn.reserve(13);
				gpuIn.reserve(13);
				for (int i = 0; i < 13; ++i)
				{
					CpuTexture t(w, h, 4);
					for (size_t px = 0; px < static_cast<size_t>(w * h); ++px)
						for (int c = 0; c < 4; ++c)
							t.rgba[px * 4 + c] = 0.04f * static_cast<float>(i + 1) + 0.02f * static_cast<float>(c);
					gpuIn.emplace_back(g.gpu, g.Upload(t));
					cpuIn.push_back(std::move(t));
				}

				NetPrepareParams pp;
				pp.intermediate = TexFormat::Rgba32f;
				CpuNetExecutor cpu;
				PlNetRunner gpu;
				ScopedRunner rg{ gpu };
				gpu.SetFusion(true);
				std::string err;
				Assert::IsTrue(cpu.Prepare(NetDeviceContext(), pr.package, pp, &err), W(err).c_str());
				Assert::IsTrue(gpu.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());
				Assert::AreEqual<size_t>(8, gpu.FusedLayers(),
					L"GAP-10: 9 overflow conv layers must cap fused layers at 8 (kMaxParamSsboOverflowPassesPerFrame)");

				NetRunInputs cin, gin;
				cin.textures["HOOKED"] = cpuIn[0].Ref();
				gin.textures["HOOKED"] = cpuIn[0].Ref();
				gin.textures["HOOKED"].handle = const_cast<pl_tex_t*>(gpuIn[0].tex);
				for (int i = 0; i < 13; ++i)
				{
					const std::string nm = "IN" + std::to_string(i);
					cin.textures[nm] = cpuIn[static_cast<size_t>(i)].Ref();
					gin.textures[nm] = cpuIn[static_cast<size_t>(i)].Ref();
					gin.textures[nm].handle = const_cast<pl_tex_t*>(gpuIn[static_cast<size_t>(i)].tex);
				}
				NetTexture cout_, gout;
				Assert::IsTrue(cpu.Run(NetDeviceContext(), cin, cout_, &err), W(err).c_str());
				Assert::IsTrue(gpu.Run(g.Device(), gin, gout, &err), W(err).c_str());
				const CpuTexture got = g.Download(static_cast<pl_tex>(gout.handle));
				Assert::IsTrue(MaxDiffCodes(got, cpu.Output()) <= 1e-4,
					L"GAP-10: 8 fused + 1 exported fallback layer must match CpuNetExecutor within <= 1e-4");
			}

			// Part 3: Negative controls for PreparseSizeExpr / EvalSize and NaN / out-of-range int params.
			{
				CpuTexture in = SyntheticPlane(64, 4);
				ScopedNetTex tin(g.gpu, g.Upload(in));
				NetPrepareParams pp;
				pp.intermediate = TexFormat::Rgba32f;

				auto expectRunFails = [&](const std::string& shader, const std::map<std::string, double>& params, const wchar_t* msg) {
					const ParseResult pr = ParseShaderText(shader, "gap10_neg");
					Assert::IsTrue(pr.ok, W(pr.error).c_str());
					PlNetRunner gpu;
					ScopedRunner rg{ gpu };
					std::string err;
					Assert::IsTrue(gpu.Prepare(g.Device(), pr.package, pp, &err), W(err).c_str());
					NetRunInputs gin;
					gin.textures["HOOKED"] = in.Ref();
					gin.textures["HOOKED"].handle = const_cast<pl_tex_t*>(tin.tex);
					gin.params = params;
					NetTexture gout;
					err.clear();
					Assert::IsFalse(gpu.Run(g.Device(), gin, gout, &err), msg);
					Assert::IsFalse(err.empty(), msg);
				};

				expectRunFails(
					"//!DESC bad_w_big\n//!HOOK LUMA\n//!BIND HOOKED\n//!WIDTH HOOKED.w 1000 *\n//!HEIGHT HOOKED.h\n//!COMPONENTS 1\n"
					"vec4 hook() { return vec4(0.5, 0.0, 0.0, 1.0); }\n",
					{}, L"GAP-10: WIDTH > 32768 must fail PlNetRunner::Run with error");
				expectRunFails(
					"//!DESC bad_w_neg\n//!HOOK LUMA\n//!BIND HOOKED\n//!WIDTH 0 5 -\n//!HEIGHT HOOKED.h\n//!COMPONENTS 1\n"
					"vec4 hook() { return vec4(0.5, 0.0, 0.0, 1.0); }\n",
					{}, L"GAP-10: WIDTH < 1 must fail PlNetRunner::Run with error");
				expectRunFails(
					"//!DESC bad_w_div0\n//!HOOK LUMA\n//!BIND HOOKED\n//!WIDTH HOOKED.w 0 /\n//!HEIGHT HOOKED.h\n//!COMPONENTS 1\n"
					"vec4 hook() { return vec4(0.5, 0.0, 0.0, 1.0); }\n",
					{}, L"GAP-10: WIDTH div-by-zero must fail PlNetRunner::Run with error");
				expectRunFails(
					"//!PARAM p_nan\n//!TYPE float\n0.0\n\n"
					"//!DESC bad_nan\n//!HOOK LUMA\n//!BIND HOOKED\n//!COMPONENTS 1\n"
					"vec4 hook() { return vec4(p_nan, 0.0, 0.0, 1.0); }\n",
					{ { "p_nan", std::numeric_limits<double>::quiet_NaN() } },
					L"GAP-10: NaN float param must fail PlNetRunner::Run with error");
				expectRunFails(
					"//!PARAM p_huge\n//!TYPE int\n0\n\n"
					"//!DESC bad_int_range\n//!HOOK LUMA\n//!BIND HOOKED\n//!COMPONENTS 1\n"
					"vec4 hook() { return vec4(float(p_huge), 0.0, 0.0, 1.0); }\n",
					{ { "p_huge", 1.0e20 } },
					L"GAP-10: 1.0e20 unbounded int param must fail PlNetRunner::Run with error");
			}
		}
	};
}
