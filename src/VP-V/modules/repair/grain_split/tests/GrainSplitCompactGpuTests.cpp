// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split GPU storage layouts (SA2 part B1): Full (rgba32f split + rgba32f blocks, today) against Compact (rg16f A +
// rg16 unorm B + rg32f blocks) on a libplacebo device (WARP unless VP_TEST_GPU=hardware): fidelity of the decoded product,
// bit-identity of Full with today's path (also with the scratch arena), determinism, the visible arena shortage and its
// recovery, caller-supplied target textures, and the one read accessor (GrainSplit::Gpu::ViewGlsl / BindView) run as a real
// shader in both layouts. Every measured number is written to the test log.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainSplitCompactGpuTestsNs
{
	using GrainSplit::Plane;
	using GrainSplit::Storage;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kCodeUnit = 64.0 / 65535.0;   // 10-bit codes in a 16-bit plane, 1/64-code steps (as the existing grain split test)

	void LogF(const char* fmt, double a = 0, double b = 0, double c = 0, double d = 0, double e = 0, double f = 0)
	{
		char line[384];
		std::snprintf(line, sizeof line, fmt, a, b, c, d, e, f);
		Logger::WriteMessage(line);
	}
	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// The block-edge rule (TemporalDetail kBlockPx x Scale(planeLines)): 16 px at <= 2160 lines, scaled above.
	int BlockEdge(int planeLines)
	{
		const double scale = planeLines > 2160 ? planeLines / 2160.0 : 1.0;
		return (std::max)(1, static_cast<int>(std::floor(16.0 * scale + 0.5)));
	}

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
		~GpuDevice()
		{
			if (dispatch) pl_dispatch_destroy(&dispatch);
			if (d3d11) pl_d3d11_destroy(&d3d11);
			if (log) pl_log_destroy(&log);
		}
		bool Create(bool forceWarp = false)
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_ERR;
			lp.log_cb = [](void*, enum pl_log_level, const char* msg) { Logger::WriteMessage((std::string("libplacebo: ") + msg).c_str()); };
			log = pl_log_create(PL_API_VER, &lp);
			std::string name;
			pl_d3d11_params params{};
			if (forceWarp)
			{
				params.force_software = true;
				params.allow_software = true;
				name = "WARP (software, explicit)";
			}
			else
			{
				params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
			}
			Logger::WriteMessage(("grain split compact GPU tests on: " + name).c_str());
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

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
	};

	struct SplitterGuard
	{
		pl_gpu gpu = nullptr;
		GrainSplit::Gpu::Splitter* s = nullptr;
		SplitterGuard(pl_gpu g, GrainSplit::Gpu::Splitter* sp) : gpu(g), s(sp) {}
		~SplitterGuard() { if (gpu && s) s->Release(gpu); }
		SplitterGuard(const SplitterGuard&) = delete;
		SplitterGuard& operator=(const SplitterGuard&) = delete;
	};

	struct TargetsGuard
	{
		VpSkeleton::PlTexBackend& backend;
		GrainSplit::Gpu::Targets& t;
		TargetsGuard(VpSkeleton::PlTexBackend& b, GrainSplit::Gpu::Targets& tg) : backend(b), t(tg) {}
		~TargetsGuard()
		{
			if (t.split) backend.Destroy(t.split);
			if (t.splitB) backend.Destroy(t.splitB);
			if (t.blocks) backend.Destroy(t.blocks);
		}
		TargetsGuard(const TargetsGuard&) = delete;
		TargetsGuard& operator=(const TargetsGuard&) = delete;
	};

	// Any sampleable texture as four floats per texel (unorm and half textures come back normalised / widened): a compute pass
	// copies it into a host-readable rgba32f storage texture.
	std::vector<float> DownloadRGBA(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
	{
		if (!tex) return {};
		pl_tex_params rp{};
		rp.w = tex->params.w; rp.h = tex->params.h; rp.format = VpvGpu::FloatFormat(gpu, 4); rp.host_readable = true; rp.storable = true;
		TexGuard readable(gpu, pl_tex_create(gpu, &rp));
		if (!readable.tex) return {};
		const pl_shader_desc d[2] = { VpvGpu::Sampled("src", tex), VpvGpu::Storage("dst", readable.tex) };
		Assert::IsTrue(VpvGpu::Pass(dispatch, "test copy", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y) imageStore(dst, p, texelFetch(src, p, 0));
)GLSL", d, 2, nullptr, 0, (rp.w + 15) / 16, (rp.h + 15) / 16, 0), L"DownloadRGBA copy pass");
		std::vector<float> v(static_cast<size_t>(rp.w) * rp.h * 4);
		pl_tex_transfer_params tr{}; tr.tex = readable.tex; tr.ptr = v.data();
		const bool ok = pl_tex_download(gpu, &tr);
		if (!ok) v.clear();
		return v;
	}

	// The product of one Compute, read back: Full: a = (s1, s2, f, base) per texel, b empty; Compact: a = (s1, s2, -, -),
	// b = (f, base x codeUnit, -, -). blocks = (N, e3, e1, e2) per block in both layouts (v3; four floats per texel).
	struct Product
	{
		bool ok = false;
		std::string error;
		bool scratchShort = false;
		bool compact = false;
		int w = 0, h = 0, bw = 0, bh = 0;
		std::vector<float> a, b, blocks;
	};

	Product Run(GpuDevice& dev, pl_tex tex, int B, Storage storage, VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena,
		const GrainSplit::Gpu::Targets* targets = nullptr, bool oldEntry = false)
	{
		Product r;
		pl_gpu gpu = dev.Gpu();
		GrainSplit::Gpu::Splitter splitter;
		SplitterGuard spGuard(gpu, &splitter);
		bool ok;
		if (oldEntry)
			ok = splitter.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, 1.0, B);
		else
		{
			GrainSplit::Gpu::Options o;
			o.storage = storage;
			o.arena = arena;
			if (targets) o.targets = *targets;
			ok = splitter.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, 1.0, B, GrainSplit::Params(), o);
		}
		r.ok = ok;
		r.error = splitter.LastError();
		r.scratchShort = splitter.ScratchShort();
		if (ok)
		{
			const GrainSplit::Gpu::Frame& f = splitter.Out();
			r.compact = GrainSplit::Gpu::Compact(&f);
			r.w = f.w; r.h = f.h; r.bw = f.bw; r.bh = f.bh;
			r.a = DownloadRGBA(gpu, dev.dispatch, f.split);
			if (r.compact) r.b = DownloadRGBA(gpu, dev.dispatch, f.splitB);
			r.blocks = DownloadRGBA(gpu, dev.dispatch, f.blocks);
		}
		return r;
	}

	bool SameBits(const std::vector<float>& x, const std::vector<float>& y)
	{
		return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size() * sizeof(float)) == 0);
	}

	// The accessor's decode on the CPU: (s1, s2, f, base) in codes of texel i.
	struct Texel { double s1, s2, f, base; };
	Texel Decode(const Product& p, size_t i)
	{
		if (!p.compact) return { p.a[i * 4], p.a[i * 4 + 1], p.a[i * 4 + 2], p.a[i * 4 + 3] };
		return { p.a[i * 4], p.a[i * 4 + 1], p.b[i * 4], p.b[i * 4 + 1] / kCodeUnit };
	}

	// std and lag-1 horizontal autocorrelation of g over the mask (pairs inside the mask in one row).
	void Moments(const std::vector<double>& g, const std::vector<char>& mask, int w, int h, double& stddev, double& r1, size_t& count)
	{
		double n = 0, s = 0, s2 = 0;
		for (size_t i = 0; i < g.size(); ++i)
			if (mask[i]) { n += 1; s += g[i]; s2 += g[i] * g[i]; }
		count = static_cast<size_t>(n);
		if (n < 2) { stddev = 0; r1 = 0; return; }
		const double mean = s / n, var = s2 / n - mean * mean;
		stddev = std::sqrt((std::max)(0.0, var));
		double cp = 0, np = 0;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x + 1 < w; ++x)
			{
				const size_t i = static_cast<size_t>(y) * w + x;
				if (mask[i] && mask[i + 1]) { cp += (g[i] - mean) * (g[i + 1] - mean); np += 1; }
			}
		r1 = (np > 0 && var > 1e-12) ? (cp / np) / var : 0.0;
	}
}

TEST_CLASS(GrainSplitCompactGpuTests)
{
	using GpuDevice = GrainSplitCompactGpuTestsNs::GpuDevice;

public:
	TEST_METHOD(GrainSplitCompactMatchesFull)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int sizes[2][2] = { { 256, 144 }, { 320, 180 } };
		for (int si = 0; si < 2; ++si)
		{
			const int w = sizes[si][0], h = sizes[si][1], B = BlockEdge(h);
			const Plane y = MakePlane(w, h, 17u + static_cast<uint32_t>(si));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload luma");
			const Product full = Run(dev, tex, B, Storage::Full, nullptr);
			const Product comp = Run(dev, tex, B, Storage::Compact, nullptr);
			Assert::IsTrue(full.ok, Wide(full.error).c_str());
			Assert::IsTrue(comp.ok, Wide(comp.error).c_str());
			Assert::IsTrue(!full.a.empty() && !comp.a.empty() && !comp.b.empty() && !full.blocks.empty() && !comp.blocks.empty(), L"downloaded");
			const size_t n = y.v.size();
			std::vector<double> gFull(n), gComp(n);
			std::vector<char> clsGrain(n, 0), clsStruct(n, 0), clsMixed(n, 0), clsAll(n, 1);
			double worstClean = 0, worstG = 0, worstS = 0, worstBase = 0, worstF = 0;
			for (size_t i = 0; i < n; ++i)
			{
				const Texel a = Decode(full, i), b = Decode(comp, i);
				const double cleanA = a.base + a.s1 + a.s2, cleanB = b.base + b.s1 + b.s2;
				gFull[i] = y.v[i] - cleanA;
				gComp[i] = y.v[i] - cleanB;
				worstClean = (std::max)(worstClean, std::fabs(cleanB - cleanA));
				worstG = (std::max)(worstG, std::fabs(gComp[i] - gFull[i]));
				worstS = (std::max)(worstS, (std::max)(std::fabs(b.s1 - a.s1), std::fabs(b.s2 - a.s2)));
				worstBase = (std::max)(worstBase, std::fabs(b.base - a.base));
				worstF = (std::max)(worstF, std::fabs(b.f - a.f));
				if (a.f < 0.1) clsGrain[i] = 1; else if (a.f > 0.9) clsStruct[i] = 1; else clsMixed[i] = 1;
			}
			LogF("compact vs full %.0fx%.0f B %.0f: max |clean| err %.4f codes, max |G| err %.4f codes", w, h, B, worstClean, worstG);
			LogF("  max |s1,s2| err %.4f codes, |base| err %.4f codes, |f| err %.6f", worstS, worstBase, worstF);
			Assert::IsTrue(worstClean <= 0.5, L"max |clean| error within 0.5 code");
			Assert::IsTrue(worstG <= 0.5, L"max |G| error within 0.5 code");

				struct Cls { const char* name; const std::vector<char>* mask; bool required; };
				const Cls classes[4] = {
					{ "all", &clsAll, true },
					{ "grain-only (f<0.1)", &clsGrain, true },
					{ "mixed", &clsMixed, true },
					{ "structure (f>0.9)", &clsStruct, true }
				};
				for (const Cls& c : classes)
				{
					double sdF, r1F, sdC, r1C;
					size_t cnt, cnt2;
					Moments(gFull, *c.mask, w, h, sdF, r1F, cnt);
					Moments(gComp, *c.mask, w, h, sdC, r1C, cnt2);
					char line[320];
					std::snprintf(line, sizeof line, "  class %-20s %6zu px: std(G) full %.4f compact %.4f (%.3f %%), lag-1 full %.4f compact %.4f (delta %.4f)", c.name, cnt, sdF,
						sdC, sdF > 0 ? 100.0 * std::fabs(sdC - sdF) / sdF : 0.0, r1F, r1C, std::fabs(r1C - r1F));
					Logger::WriteMessage(line);
					if (c.required)
						Assert::IsTrue(cnt >= 200, Wide(std::string("required class ") + c.name + " must have >= 200 px: " + line).c_str());
					Assert::IsTrue(std::fabs(sdC - sdF) <= 0.05 * sdF, Wide(std::string("std(G) within 5 % in class ") + c.name + ": " + line).c_str());
					// within 5 % of the full value (an absolute floor of 0.005 for a correlation near zero)
					Assert::IsTrue(std::fabs(r1C - r1F) <= (std::max)(0.05 * std::fabs(r1F), 0.005), Wide(std::string("lag-1 autocorrelation within 5 % in class ") + c.name + ": " + line).c_str());
				}
			// the block texels are bit-identical (N and e3: the .x and .y of the texel)
			bool blocksSame = full.blocks.size() == comp.blocks.size();
			size_t differing = 0;
			for (size_t i = 0; blocksSame && i < static_cast<size_t>(full.bw) * full.bh; ++i)
				if (full.blocks[i * 4] != comp.blocks[i * 4] || full.blocks[i * 4 + 1] != comp.blocks[i * 4 + 1]) ++differing;
			LogF("  blocks %.0f x %.0f: %.0f texels differ (N, e3 exact equality)", full.bw, full.bh, static_cast<double>(differing));
			Assert::IsTrue(blocksSame && differing == 0, L"N and e3 of Compact are bit-identical to Full's");
		}
	}

	TEST_METHOD(GrainSplitFullIsBitIdenticalToToday)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		VpSkeleton::PlTexBackend backend(gpu);
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);   // destroyed before the device
		const int sizes[2][2] = { { 256, 144 }, { 320, 180 } };
		for (int si = 0; si < 2; ++si)
		{
			const int w = sizes[si][0], h = sizes[si][1], B = BlockEdge(h);
			const Plane y = MakePlane(w, h, 31u + static_cast<uint32_t>(si));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload luma");
			const Product today = Run(dev, tex, B, Storage::Full, nullptr, nullptr, true);
			const Product viaNew = Run(dev, tex, B, Storage::Full, nullptr);
			Assert::IsTrue(today.ok && viaNew.ok, L"Full computes through both entries");
			Assert::IsTrue(SameBits(today.a, viaNew.a) && SameBits(today.blocks, viaNew.blocks), L"default Options: split and blocks exactly equal to the 8-arg Compute");
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(GrainSplit::Gpu::Splitter::ArenaRequests(gpu, w, h, B, Storage::Full), VpSkeleton::Tier::T2)), L"arena reserve");
			arena.BeginFrame();
			const uint64_t before = arena.Acquired();
			const Product viaArena = Run(dev, tex, B, Storage::Full, &arena);
			Assert::IsTrue(viaArena.ok, Wide(viaArena.error).c_str());
			LogF("Full via arena %.0fx%.0f: %.0f acquires (tmp, low, part, quiet), arena %.1f MB", w, h, static_cast<double>(arena.Acquired() - before),
				static_cast<double>(arena.ReservedBytes()) / (1024.0 * 1024.0));
			// old 2 (bands, quiet; rows was the product) -> new 3 (tmp, low, quiet; the
			// Full product is its own rgba32f texture): 2 half-size rg32f planes + 1 block grid = 3 acquires.
			// 3 -> 4 (tmp, low, part, quiet): the grain level pass's per-(sub-block, chunk) partial sums are one more arena texture.
			Assert::AreEqual(static_cast<uint64_t>(4), arena.Acquired() - before, L"Full takes tmp, low, part and quiet from the arena (the product is its own texture)");
			Assert::IsTrue(SameBits(today.a, viaArena.a) && SameBits(today.blocks, viaArena.blocks), L"arena intermediates: split and blocks exactly equal");
			Assert::IsFalse(arena.FrameDecision().engaged, L"no shortage");
		}
	}

	TEST_METHOD(GrainSplitCompactIsDeterministic)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int w = 256, h = 144, B = BlockEdge(h);
		const Plane y = MakePlane(w, h, 5u);
		TexGuard texGuard(gpu, UploadLuma(gpu, y));
		pl_tex tex = texGuard.tex;
		Assert::IsNotNull(tex, L"upload luma");
		const Product r1 = Run(dev, tex, B, Storage::Compact, nullptr);
		const Product r2 = Run(dev, tex, B, Storage::Compact, nullptr);
		Assert::IsTrue(r1.ok && r2.ok, L"Compact computes");
		Assert::IsTrue(SameBits(r1.a, r2.a), L"texture A identical");
		Assert::IsTrue(SameBits(r1.b, r2.b), L"texture B identical");
		Assert::IsTrue(SameBits(r1.blocks, r2.blocks), L"blocks identical");
		// the same through an arena (temporaries from pooled textures never change the result)
		VpSkeleton::PlTexBackend backend(gpu);
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(GrainSplit::Gpu::Splitter::ArenaRequests(gpu, w, h, B, Storage::Compact), VpSkeleton::Tier::T2)), L"arena reserve");
		const uint64_t before = arena.Acquired();
		const Product r3 = Run(dev, tex, B, Storage::Compact, &arena);
		Assert::IsTrue(r3.ok, Wide(r3.error).c_str());
		// v3 (wording only): the count stays 3 (old rows, bands, quiet; new tmp, low, quiet).
		// 3 -> 4 (tmp, low, part, quiet).
		Assert::AreEqual(static_cast<uint64_t>(4), arena.Acquired() - before, L"Compact takes tmp, low, part and quiet from the arena");
		Assert::IsTrue(SameBits(r1.a, r3.a) && SameBits(r1.b, r3.b) && SameBits(r1.blocks, r3.blocks), L"arena result equals the private result");
		Logger::WriteMessage("Compact: two private runs and one arena run are bit-identical (A, B, blocks)");
	}

	TEST_METHOD(GrainSplitArenaShortageIsVisible)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int w = 256, h = 144, B = BlockEdge(h);
		const Plane y = MakePlane(w, h, 9u);
		TexGuard texGuard(gpu, UploadLuma(gpu, y));
		pl_tex tex = texGuard.tex;
		Assert::IsNotNull(tex, L"upload luma");
		const Product reference = Run(dev, tex, B, Storage::Compact, nullptr);
		Assert::IsTrue(reference.ok, L"private Compact computes");
		const Product referenceFull = Run(dev, tex, B, Storage::Full, nullptr);

		VpSkeleton::PlTexBackend backend(gpu);
		VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena({}, VpSkeleton::Tier::T2)), L"empty plan reserves");
		arena.BeginFrame();
		const Product shortC = Run(dev, tex, B, Storage::Compact, &arena);
		Assert::IsFalse(shortC.ok, L"Compact with an empty plan fails (no private temporaries)");
		Assert::IsTrue(shortC.scratchShort, L"ScratchShort() set");
		const std::string prefix = "scratch memory short (grain split)";
		Assert::IsTrue(shortC.error.compare(0, prefix.size(), prefix) == 0, Wide("error text: " + shortC.error).c_str());
		const FallbackCatalog::Decision dec = arena.FrameDecision();
		Assert::IsTrue(dec.engaged && dec.id == "scratch_arena", L"scratch_arena fallback engaged");
		Logger::WriteMessage(("shortage: " + shortC.error + " | " + dec.reason).c_str());
		const Product shortF = Run(dev, tex, B, Storage::Full, &arena);
		Assert::IsFalse(shortF.ok, L"Full with an empty plan fails too");
		Assert::IsTrue(shortF.scratchShort, L"ScratchShort() set (Full)");
		// ScratchShort resets on the next Compute: a private run clears it
		const Product again = Run(dev, tex, B, Storage::Compact, nullptr);
		Assert::IsTrue(again.ok && !again.scratchShort, L"ScratchShort reset by a Compute without a shortage");

		// recovery: a larger plan, a new frame
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(GrainSplit::Gpu::Splitter::ArenaRequests(gpu, w, h, B, Storage::Compact), VpSkeleton::Tier::T2)), L"larger plan reserves");
		arena.BeginFrame();
		const Product ok = Run(dev, tex, B, Storage::Compact, &arena);
		Assert::IsTrue(ok.ok && !ok.scratchShort, Wide("recovery: " + ok.error).c_str());
		Assert::IsFalse(arena.FrameDecision().engaged, L"the fallback releases itself on the first frame that was not short");
		Assert::IsTrue(SameBits(reference.a, ok.a) && SameBits(reference.b, ok.b) && SameBits(reference.blocks, ok.blocks), L"recovered result equals the private result exactly");
		// Full after the Compact plan (v3: both layouts request the same tmp/low/quiet shapes, pooled): still equal to the private Full
		Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(GrainSplit::Gpu::Splitter::ArenaRequests(gpu, w, h, B, Storage::Full), VpSkeleton::Tier::T2)), L"Full plan reserves");
		const Product okFull = Run(dev, tex, B, Storage::Full, &arena);
		Assert::IsTrue(okFull.ok && SameBits(referenceFull.a, okFull.a) && SameBits(referenceFull.blocks, okFull.blocks), L"Full recovery equals the private Full result");
	}

	TEST_METHOD(GrainSplitCompactWritesIntoTargets)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int w = 256, h = 144, B = BlockEdge(h);
		const int bw = (w + B - 1) / B, bh = (h + B - 1) / B;
		const Plane y = MakePlane(w, h, 3u);
		TexGuard texGuard(gpu, UploadLuma(gpu, y));
		pl_tex tex = texGuard.tex;
		Assert::IsNotNull(tex, L"upload luma");
		VpSkeleton::PlTexBackend backend(gpu);
		const Product reference = Run(dev, tex, B, Storage::Compact, nullptr);
		const Product referenceFull = Run(dev, tex, B, Storage::Full, nullptr);
		Assert::IsTrue(reference.ok && referenceFull.ok, L"private runs");
		for (int mode = 0; mode < 2; ++mode)
		{
			const bool compact = mode == 0;
			VpSkeleton::TexShape a, b, blk;
			a.w = static_cast<uint32_t>(w); a.h = static_cast<uint32_t>(h); a.fmt = compact ? VpSkeleton::TexFormat::RG16F : VpSkeleton::TexFormat::RGBA32F;
			b = a; b.fmt = VpSkeleton::TexFormat::RG16;
			blk.w = static_cast<uint32_t>(bw); blk.h = static_cast<uint32_t>(bh); blk.fmt = VpSkeleton::TexFormat::RGBA32F;
			GrainSplit::Gpu::Targets t;
			TargetsGuard targetsGuard(backend, t);
			t.split = backend.Create(a);
			t.splitB = compact ? backend.Create(b) : nullptr;
			t.blocks = backend.Create(blk);
			Assert::IsTrue(t.split && t.blocks && (!compact || t.splitB), L"target textures created");
			GrainSplit::Gpu::Splitter splitter;
			SplitterGuard spGuard(gpu, &splitter);
			GrainSplit::Gpu::Options o;
			o.storage = compact ? Storage::Compact : Storage::Full;
			o.targets = t;
			Assert::IsTrue(splitter.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, 1.0, B, GrainSplit::Params(), o), Wide(splitter.LastError()).c_str());
			const GrainSplit::Gpu::Frame& f = splitter.Out();
			Assert::IsTrue(f.split == t.split && f.blocks == t.blocks && f.splitB == t.splitB, L"the frame points at the caller's targets");
			Assert::IsTrue(GrainSplit::Gpu::Fits(&f, w, h, B, 1.0, kCodeUnit, 0), L"Fits");
			const Product& ref = compact ? reference : referenceFull;
			const bool same = SameBits(ref.a, DownloadRGBA(gpu, dev.dispatch, t.split)) && SameBits(ref.blocks, DownloadRGBA(gpu, dev.dispatch, t.blocks)) &&
				(!compact || SameBits(ref.b, DownloadRGBA(gpu, dev.dispatch, t.splitB)));
			Assert::IsTrue(same, L"results in the targets equal the private result");
			// a Compact frame without B does not fit; a Full frame does not need B
			GrainSplit::Gpu::Frame noB = f;
			noB.splitB = nullptr;
			Assert::AreEqual(!compact, GrainSplit::Gpu::Fits(&noB, w, h, B, 1.0, kCodeUnit, 0), L"Fits needs splitB for Compact only");
			splitter.Release(gpu);   // never destroys the caller's targets
			Assert::IsTrue(t.split->params.w == w, L"targets survive Release");
		}
	}

	TEST_METHOD(GrainSplitViewGlslAndBind)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		const std::string full = GrainSplit::Gpu::ViewGlsl(Storage::Full, kCodeUnit);
		const std::string comp = GrainSplit::Gpu::ViewGlsl(Storage::Compact, kCodeUnit);
		Assert::IsTrue(full.find("texelFetch(split") != std::string::npos && full.find("gblocks") != std::string::npos, L"Full accessor reads split and gblocks");
		Assert::IsTrue(full.find("gs_fetch") != std::string::npos && full.find("gs_blocks") != std::string::npos, L"Full accessor defines gs_fetch and gs_blocks");
		Assert::IsTrue(comp.find("gs_a") != std::string::npos && comp.find("gs_b") != std::string::npos && comp.find("gblocks") != std::string::npos, L"Compact accessor reads gs_a, gs_b, gblocks");
		Assert::IsTrue(comp.find(VpvGpu::Num(kCodeUnit)) != std::string::npos, L"Compact accessor carries the code unit literal");

		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int sizes[2][2] = { { 256, 144 }, { 320, 180 } };
		double worstS = 0, worstSrel = 0, worstBase = 0, worstF = 0;
		for (int si = 0; si < 2; ++si)
		{
			const int w = sizes[si][0], h = sizes[si][1], B = BlockEdge(h);
			const Plane y = MakePlane(w, h, 41u + static_cast<uint32_t>(si));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload luma");
			std::vector<float> fetch[2], blocks[2];
			for (int mode = 0; mode < 2; ++mode)
			{
				const Storage st = mode == 0 ? Storage::Full : Storage::Compact;
				GrainSplit::Gpu::Splitter splitter;
				SplitterGuard spGuard(gpu, &splitter);
				GrainSplit::Gpu::Options o;
				o.storage = st;
				Assert::IsTrue(splitter.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, 1.0, B, GrainSplit::Params(), o), Wide(splitter.LastError()).c_str());
				const GrainSplit::Gpu::Frame& f = splitter.Out();
				std::vector<pl_shader_desc> desc;
				GrainSplit::Gpu::BindView(f, desc);
				Assert::AreEqual(static_cast<size_t>(mode == 0 ? 2 : 3), desc.size(), L"descriptor count");
				const char* const want[2][3] = { { "split", "gblocks", "" }, { "gs_a", "gs_b", "gblocks" } };
				for (size_t i = 0; i < desc.size(); ++i)
				{
					Assert::IsTrue(std::strcmp(desc[i].desc.name, want[mode][i]) == 0, Wide(std::string("descriptor name ") + want[mode][i]).c_str());
					Assert::IsTrue(desc[i].desc.type == PL_DESC_SAMPLED_TEX, L"sampled");
				}
				pl_tex rawFetch = nullptr, rawBlocks = nullptr;
				const pl_fmt f4 = VpvGpu::FloatFormat(gpu, 4);
				Assert::IsTrue(VpvGpu::Ensure(gpu, rawFetch, f.w, f.h, f4), L"out_fetch texture");
				TexGuard outFetchGuard(gpu, rawFetch);
				Assert::IsTrue(VpvGpu::Ensure(gpu, rawBlocks, f.bw, f.bh, f4), L"out_blocks texture");
				TexGuard outBlocksGuard(gpu, rawBlocks);
				desc.push_back(VpvGpu::Storage("out_fetch", outFetchGuard.tex));
				desc.push_back(VpvGpu::Storage("out_blocks", outBlocksGuard.tex));
				const std::string hdr = GrainSplit::Gpu::ViewGlsl(st, kCodeUnit) + VpvGpu::DefineInt("TW", f.w) + VpvGpu::DefineInt("TH", f.h) +
					VpvGpu::DefineInt("TBW", f.bw) + VpvGpu::DefineInt("TBH", f.bh);
				const bool ran = VpvGpu::Pass(dev.dispatch, "grain split accessor test", hdr, R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < TW && p.y < TH) imageStore(out_fetch, p, gs_fetch(p));
if (p.x < TBW && p.y < TBH) imageStore(out_blocks, p, vec4(gs_blocks(p), 0.0, 0.0));
)GLSL", desc.data(), static_cast<int>(desc.size()), nullptr, 0, (f.w + 15) / 16, (f.h + 15) / 16, 0);
				Assert::IsTrue(ran, L"accessor shader compiled and ran");
				fetch[mode] = DownloadRGBA(gpu, dev.dispatch, outFetchGuard.tex);
				blocks[mode] = DownloadRGBA(gpu, dev.dispatch, outBlocksGuard.tex);
				// the accessor in the Full layout is the raw texel (exact)
				if (mode == 0)
				{
					const std::vector<float> raw = DownloadRGBA(gpu, dev.dispatch, f.split), rawBlocks = DownloadRGBA(gpu, dev.dispatch, f.blocks);
					Assert::IsTrue(SameBits(raw, fetch[0]), L"Full gs_fetch returns the stored texel exactly");
					bool same = rawBlocks.size() == blocks[0].size();
					for (size_t i = 0; same && i < static_cast<size_t>(f.bw) * f.bh; ++i)
						same = rawBlocks[i * 4] == blocks[0][i * 4] && rawBlocks[i * 4 + 1] == blocks[0][i * 4 + 1];
					Assert::IsTrue(same, L"Full gs_blocks returns (N, e3) exactly");
				}
			}
			Assert::IsTrue(fetch[0].size() == fetch[1].size() && !fetch[0].empty(), L"both layouts read back");
			for (size_t i = 0; i < fetch[0].size() / 4; ++i)
			{
				for (int c = 0; c < 2; ++c)
				{
					const double a = fetch[0][i * 4 + c], b = fetch[1][i * 4 + c], d = std::fabs(b - a);
					if (std::fabs(a) <= 64.0) worstS = (std::max)(worstS, d);
					else worstSrel = (std::max)(worstSrel, d / std::fabs(a));
				}
				worstF = (std::max)(worstF, std::fabs(static_cast<double>(fetch[1][i * 4 + 2]) - fetch[0][i * 4 + 2]));
				worstBase = (std::max)(worstBase, std::fabs(static_cast<double>(fetch[1][i * 4 + 3]) - fetch[0][i * 4 + 3]));
			}
			bool blocksSame = true;
			for (size_t i = 0; i < blocks[0].size() / 4; ++i)
				blocksSame = blocksSame && blocks[0][i * 4] == blocks[1][i * 4] && blocks[0][i * 4 + 1] == blocks[1][i * 4 + 1];
			Assert::IsTrue(blocksSame, L"gs_blocks equal in both layouts");
		}
		LogF("accessor, Compact vs Full: |s| (<= 64 codes) %.5f codes, |s| relative (> 64 codes) %.2e, |base| %.5f codes, |f| %.2e", worstS, worstSrel, worstBase, worstF);
		// fp16 keeps 11 significant bits: half an ulp is 2^-11 relative (0.03 codes at 64); base is quantised to 1/65535 of the
		// plane value (about 0.0078 codes of half a step at this code unit); f to 1/65535 unorm (we allow 1/255).
		Assert::IsTrue(worstS <= 0.05, L"|ds| <= 0.05 codes for |s| <= 64");
		Assert::IsTrue(worstSrel <= 1.0 / 1024.0, L"relative error of large s within the fp16 step");
		Assert::IsTrue(worstBase <= 0.05, L"base within 0.05 codes");
		Assert::IsTrue(worstF <= 1.0 / 255.0, L"f within 1/255");
	}

	TEST_METHOD(GrainSplitCompactBlockEnergiesMatchTheModel)
	{
		// The Compact blocks carry the block mean band energies e1 = mean d1^2 and e2 = mean d2^2 (modifier fields): they match
		// GrainSplit::Compute's bands, are deterministic, and (v3) Full's blocks carry the same e1, e2 bit for bit (its VIEW still reports no energies).
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int sizes[2][2] = { { 256, 144 }, { 320, 180 } };
		for (int si = 0; si < 2; ++si)
		{
			const int w = sizes[si][0], h = sizes[si][1], B = BlockEdge(h);
			const Plane y = MakePlane(w, h, 41u + static_cast<uint32_t>(si));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload luma");
			const Product comp = Run(dev, tex, B, Storage::Compact, nullptr);
			const Product again = Run(dev, tex, B, Storage::Compact, nullptr);
			const Product full = Run(dev, tex, B, Storage::Full, nullptr);
			Assert::IsTrue(comp.ok && again.ok && full.ok, L"computes");
			Assert::IsTrue(SameBits(comp.blocks, again.blocks), L"deterministic: the block texels are bit-identical across runs");
			const GrainSplit::Split model = GrainSplit::Compute(y, 1.0, B);
			double worstRel1 = 0, worstRel2 = 0;
			for (int by = 0; by < comp.bh; ++by)
				for (int bx = 0; bx < comp.bw; ++bx)
				{
					double s1 = 0, s2 = 0, cnt = 0;
					for (int yy = by * B; yy < (std::min)(h, (by + 1) * B); ++yy)
						for (int xx = bx * B; xx < (std::min)(w, (bx + 1) * B); ++xx)
						{
							s1 += model.d1.at(xx, yy) * model.d1.at(xx, yy);
							s2 += model.d2.at(xx, yy) * model.d2.at(xx, yy);
							cnt += 1;
						}
					const size_t i = static_cast<size_t>(by) * comp.bw + bx;
					const double e1 = comp.blocks[i * 4 + 2], e2 = comp.blocks[i * 4 + 3];
					worstRel1 = (std::max)(worstRel1, std::fabs(e1 - s1 / cnt) / (std::fabs(s1 / cnt) + 1e-3));
					worstRel2 = (std::max)(worstRel2, std::fabs(e2 - s2 / cnt) / (std::fabs(s2 / cnt) + 1e-3));
				}
			LogF("block energies %.0fx%.0f: worst relative error e1 %.6f, e2 %.6f against the CPU model", w, h, worstRel1, worstRel2);
			Assert::IsTrue(worstRel1 <= 2e-3 && worstRel2 <= 2e-3, L"e1 and e2 match the model's block means of d1^2 and d2^2");
			// old "Full blocks.zw == 0 in every block" (count == blocks total) -> new "Full blocks == Compact blocks bit for
			// bit": v3 STATS/NMIN write (N, e3, e1, e2) in both layouts from the same inputs, only APPLY differs by layout.
			Assert::IsTrue(SameBits(full.blocks, comp.blocks), L"Full blocks carry (N, e3, e1, e2) exactly as Compact does");
		}
		const std::string full = GrainSplit::Gpu::ViewGlsl(Storage::Full, kCodeUnit), compact = GrainSplit::Gpu::ViewGlsl(Storage::Compact, kCodeUnit);
		Assert::IsTrue(full.find("GS_HAS_ENERGIES 0") != std::string::npos && full.find("vec2(-1.0)") != std::string::npos, L"Full: energies unavailable");
		Assert::IsTrue(compact.find("GS_HAS_ENERGIES 1") != std::string::npos && compact.find("gs_tilt") != std::string::npos && compact.find("gs_energies") != std::string::npos,
			L"Compact: energies and tilt accessors");
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(GrainSplitViewGlslEnergiesTiltAndCrAccessorsCompileAndMatchOnWarp)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(GrainSplitViewGlslEnergiesTiltAndCrAccessorsCompileAndMatchOnWarp)
	{
		using namespace GrainSplitCompactGpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(true), L"Could not create the libplacebo WARP test device");
		pl_gpu gpu = dev.Gpu();

		const int w = 256, h = 144, B = BlockEdge(h);
		const Plane cbPlane = MakePlane(w, h, 53u);
		Plane crPlane = MakePlane(w, h, 97u);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				crPlane.at(x, y) = std::round((std::min)(1023.0, (std::max)(0.0, 1023.0 - crPlane.at(x, y))) * 64.0) / 64.0;

		TexGuard cbTex(gpu, UploadLuma(gpu, cbPlane));
		TexGuard crTex(gpu, UploadLuma(gpu, crPlane));
		Assert::IsNotNull(cbTex.tex, L"upload Cb plane");
		Assert::IsNotNull(crTex.tex, L"upload Cr plane");

		std::vector<float> crFetch[2], crBlocks[2];
		for (int mode = 0; mode < 2; ++mode)
		{
			const Storage st = (mode == 0) ? Storage::Full : Storage::Compact;
			GrainSplit::Gpu::Splitter spCbRaw, spCrRaw;
			SplitterGuard spCb(gpu, &spCbRaw), spCr(gpu, &spCrRaw);
			GrainSplit::Gpu::Options o;
			o.storage = st;
			Assert::IsTrue(spCbRaw.Compute(gpu, dev.dispatch, cbTex.tex, 0, kCodeUnit, 1.0, B, GrainSplit::Params(), o),
				Wide(spCbRaw.LastError()).c_str());
			Assert::IsTrue(spCrRaw.Compute(gpu, dev.dispatch, crTex.tex, 0, kCodeUnit, 1.0, B, GrainSplit::Params(), o),
				Wide(spCrRaw.LastError()).c_str());

			const GrainSplit::Gpu::Frame& fCb = spCbRaw.Out();
			const GrainSplit::Gpu::Frame& fCr = spCrRaw.Out();

			std::vector<pl_shader_desc> desc;
			GrainSplit::Gpu::BindView(fCb, desc);
			GrainSplit::Gpu::BindViewCr(fCr, desc);
			Assert::AreEqual(static_cast<size_t>(mode == 0 ? 4 : 6), desc.size(), L"BindView + BindViewCr descriptor count");
			const char* const wantFull[4] = { "split", "gblocks", "split_cr", "gblocks_cr" };
			const char* const wantComp[6] = { "gs_a", "gs_b", "gblocks", "gs_a_cr", "gs_b_cr", "gblocks_cr" };
			for (size_t i = 0; i < desc.size(); ++i)
			{
				const char* expectedName = (mode == 0) ? wantFull[i] : wantComp[i];
				Assert::IsTrue(std::strcmp(desc[i].desc.name, expectedName) == 0,
					Wide(std::string("unexpected descriptor name: ") + desc[i].desc.name).c_str());
				Assert::IsTrue(desc[i].desc.type == PL_DESC_SAMPLED_TEX, L"sampled view texture");
			}

			const pl_fmt f4 = VpvGpu::FloatFormat(gpu, 4);
			pl_tex rawCbFetch = nullptr, rawCrFetch = nullptr, rawCbMod = nullptr, rawCrBlk = nullptr;
			Assert::IsTrue(VpvGpu::Ensure(gpu, rawCbFetch, fCb.w, fCb.h, f4), L"alloc out_cb_fetch");
			TexGuard outCbFetch(gpu, rawCbFetch);
			Assert::IsTrue(VpvGpu::Ensure(gpu, rawCrFetch, fCr.w, fCr.h, f4), L"alloc out_cr_fetch");
			TexGuard outCrFetch(gpu, rawCrFetch);
			Assert::IsTrue(VpvGpu::Ensure(gpu, rawCbMod, fCb.bw, fCb.bh, f4), L"alloc out_cb_mod");
			TexGuard outCbMod(gpu, rawCbMod);
			Assert::IsTrue(VpvGpu::Ensure(gpu, rawCrBlk, fCr.bw, fCr.bh, f4), L"alloc out_cr_blk");
			TexGuard outCrBlk(gpu, rawCrBlk);

			desc.push_back(VpvGpu::Storage("out_cb_fetch", outCbFetch.tex));
			desc.push_back(VpvGpu::Storage("out_cr_fetch", outCrFetch.tex));
			desc.push_back(VpvGpu::Storage("out_cb_mod", outCbMod.tex));
			desc.push_back(VpvGpu::Storage("out_cr_blk", outCrBlk.tex));

			const std::string hdr = GrainSplit::Gpu::ViewGlsl(st, kCodeUnit) +
				GrainSplit::Gpu::ViewGlslCr(st, kCodeUnit) +
				VpvGpu::DefineInt("TW", fCb.w) + VpvGpu::DefineInt("TH", fCb.h) +
				VpvGpu::DefineInt("TBW", fCb.bw) + VpvGpu::DefineInt("TBH", fCb.bh);
			const bool ran = VpvGpu::Pass(dev.dispatch, "grain split energies/tilt + Cr accessor test", hdr, R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < TW && p.y < TH)
{
    imageStore(out_cb_fetch, p, gs_fetch(p));
    imageStore(out_cr_fetch, p, gs_fetch_cr(p));
}
if (p.x < TBW && p.y < TBH)
{
    imageStore(out_cb_mod, p, vec4(gs_energies(p), gs_tilt(p), float(GS_HAS_ENERGIES)));
    imageStore(out_cr_blk, p, vec4(gs_blocks(p), gs_blocks_cr(p)));
}
)GLSL", desc.data(), static_cast<int>(desc.size()), nullptr, 0, (fCb.w + 15) / 16, (fCb.h + 15) / 16, 0);
			Assert::IsTrue(ran, L"ViewGlsl + ViewGlslCr shader must compile and dispatch on WARP");

			const std::vector<float> cbFetch = DownloadRGBA(gpu, dev.dispatch, outCbFetch.tex);
			crFetch[mode] = DownloadRGBA(gpu, dev.dispatch, outCrFetch.tex);
			const std::vector<float> cbMod = DownloadRGBA(gpu, dev.dispatch, outCbMod.tex);
			crBlocks[mode] = DownloadRGBA(gpu, dev.dispatch, outCrBlk.tex);
			const std::vector<float> rawCbBlocks = DownloadRGBA(gpu, dev.dispatch, fCb.blocks);
			const std::vector<float> rawCrBlocks = DownloadRGBA(gpu, dev.dispatch, fCr.blocks);

			const size_t nBlocks = static_cast<size_t>(fCb.bw) * static_cast<size_t>(fCb.bh);
			double maxCbCrBaseDiff = 0.0;
			for (size_t i = 0; i < cbFetch.size() / 4u; ++i)
				maxCbCrBaseDiff = (std::max)(maxCbCrBaseDiff,
					std::fabs(static_cast<double>(crFetch[mode][i * 4u + 3u]) - static_cast<double>(cbFetch[i * 4u + 3u])));
			Assert::IsTrue(maxCbCrBaseDiff > 100.0,
				L"negative control: gs_fetch_cr must read Cr split and differ strongly from Cb gs_fetch");

			for (size_t b = 0; b < nBlocks; ++b)
			{
				Assert::AreEqual(rawCrBlocks[b * 4u + 0u], crBlocks[mode][b * 4u + 2u], 0.0f, L"gs_blocks_cr.x == Cr N");
				Assert::AreEqual(rawCrBlocks[b * 4u + 1u], crBlocks[mode][b * 4u + 3u], 0.0f, L"gs_blocks_cr.y == Cr e3");
			}

			if (mode == 0)
			{
				const std::vector<float> rawCrSplit = DownloadRGBA(gpu, dev.dispatch, fCr.split);
				Assert::IsTrue(SameBits(rawCrSplit, crFetch[0]), L"Full gs_fetch_cr equals stored Cr split texels bit-for-bit");
				for (size_t b = 0; b < nBlocks; ++b)
				{
					Assert::AreEqual(-1.0f, cbMod[b * 4u + 0u], 0.0f, L"Full gs_energies.x == -1");
					Assert::AreEqual(-1.0f, cbMod[b * 4u + 1u], 0.0f, L"Full gs_energies.y == -1");
					Assert::AreEqual(0.0f, cbMod[b * 4u + 2u], 0.0f, L"Full gs_tilt == 0");
					Assert::AreEqual(0.0f, cbMod[b * 4u + 3u], 0.0f, L"Full GS_HAS_ENERGIES == 0");
				}
			}
			else
			{
				float minTilt = 1e9f, maxTilt = -1e9f;
				for (size_t b = 0; b < nBlocks; ++b)
				{
					const float e1 = rawCbBlocks[b * 4u + 2u];
					const float e2 = rawCbBlocks[b * 4u + 3u];
					const float expectedTilt = std::log2((e1 + 1e-3f) / (e2 + 1e-3f));
					Assert::AreEqual(e1, cbMod[b * 4u + 0u], 0.0f, L"Compact gs_energies.x == blocks.z (e1)");
					Assert::AreEqual(e2, cbMod[b * 4u + 1u], 0.0f, L"Compact gs_energies.y == blocks.w (e2)");
					Assert::AreEqual(expectedTilt, cbMod[b * 4u + 2u], 1e-5f, L"Compact gs_tilt matches log2((e1+1e-3)/(e2+1e-3))");
					Assert::AreEqual(1.0f, cbMod[b * 4u + 3u], 0.0f, L"Compact GS_HAS_ENERGIES == 1");
					minTilt = (std::min)(minTilt, cbMod[b * 4u + 2u]);
					maxTilt = (std::max)(maxTilt, cbMod[b * 4u + 2u]);
				}
				Assert::IsTrue(maxTilt - minTilt > 0.25f, L"Compact gs_tilt spans non-trivial spectral tilt");
			}
		}

		double worstCrS = 0.0, worstCrSrel = 0.0, worstCrF = 0.0, worstCrBase = 0.0;
		for (size_t i = 0; i < crFetch[0].size() / 4u; ++i)
		{
			for (int c = 0; c < 2; ++c)
			{
				const double a = crFetch[0][i * 4u + c], b = crFetch[1][i * 4u + c], d = std::fabs(b - a);
				if (std::fabs(a) <= 64.0) worstCrS = (std::max)(worstCrS, d);
				else worstCrSrel = (std::max)(worstCrSrel, d / std::fabs(a));
			}
			worstCrF = (std::max)(worstCrF, std::fabs(static_cast<double>(crFetch[1][i * 4u + 2u]) - crFetch[0][i * 4u + 2u]));
			worstCrBase = (std::max)(worstCrBase, std::fabs(static_cast<double>(crFetch[1][i * 4u + 3u]) - crFetch[0][i * 4u + 3u]));
		}
		Assert::IsTrue(worstCrS <= 0.05 && worstCrSrel <= 1.0 / 1024.0 && worstCrBase <= 0.05 && worstCrF <= 1.0 / 255.0,
			L"ViewGlslCr Compact vs Full within fp16 / unorm bounds");
	}
};
