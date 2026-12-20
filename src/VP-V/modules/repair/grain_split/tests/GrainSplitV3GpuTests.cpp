// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// repair.grain_split v3 GPU kernel against its CPU law (P10 v3, refs/116 s5): the five-pass kernel (HALF+across, DOWN, STATS,
// NMIN, APPLY) in both layouts (Full, Compact) on a libplacebo device (WARP unless VP_TEST_GPU=hardware) against
// GrainSplit::Compute (the v3 law in doubles): odd and even plane sizes, block edges 8 / 16 / 32 with the lane law's scale B / 16.
//   V3GpuMatchesCpuReference  max |s1|, |s2|, |base| <= 0.05 code, f <= 1/255, N and e3 / e1 / e2 relative <= 1e-3.
//   V3GpuIsDeterministic      two runs: bit-identical product and blocks.
//   V3StepLoopEqualsCompute   Step(0..6) is bit-identical to Compute.
//   V5ChunkedStatsEqualsUnit4 unit 5 (STATS per 16x16 chunk + REDUCE, refs/127 A1) against the unit-4 output: the FNV-1a 64 of the
//                             product and blocks at every live block edge (8 / 16 / 32 / 64) pinned to the values the unit-4
//                             kernel wrote on the WARP device; a hardware device logs only. B 32 at its lane scale runs the
//                             32x32 STATS (P-GRAIN-FASTPATH) and must hit the same unit-4 pins.
// Every measured worst value is written to the test log. No assertion is loosened to fit a result (rule 28): a miss is reported
// with its numbers.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/repair/grain_split/tests/GrainSplitV3GpuShared.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainSplitV3GpuTestsNs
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

	// Same fixture layout as MakePlane, with the left-third ramp normalized to [0, 1] coordinates (matching 681169e12) so
	// 4K (3840x2160) never clips at 1023.0 and spans [250, 750) (bins 1..5 of 8 pre-noise; [230, 770] even at +/-10 sigma).
	// MakePlane above stays untouched for V5ChunkedStatsEqualsUnit4's 10 pinned unit-4 FNV-1a hashes.
	Plane MakePlaneNormalized(int w, int h, uint32_t seed)
	{
		Plane p(w, h);
		std::mt19937 g(seed);
		std::normal_distribution<double> noise(0.0, 2.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				double v;
				if (x < w / 3)
				{
					const double lw = static_cast<double>((std::max)(1, w / 3));
					const double lh = static_cast<double>((std::max)(1, h));
					v = 250.0 + 300.0 * static_cast<double>(x) / lw + 200.0 * static_cast<double>(y) / lh;
				}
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
			pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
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

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard() { Reset(); }
		void Reset(pl_tex next = nullptr)
		{
			if (gpu && tex) pl_tex_destroy(gpu, &tex);
			tex = next;
		}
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

	struct BackendTexVecGuard
	{
		VpSkeleton::PlTexBackend& backend;
		std::vector<pl_tex>& vec;
		BackendTexVecGuard(VpSkeleton::PlTexBackend& b, std::vector<pl_tex>& v) : backend(b), vec(v) {}
		~BackendTexVecGuard()
		{
			for (pl_tex& t : vec)
				if (t) backend.Destroy(t);
		}
		BackendTexVecGuard(const BackendTexVecGuard&) = delete;
		BackendTexVecGuard& operator=(const BackendTexVecGuard&) = delete;
	};

	struct ScratchGuard
	{
		VpSkeleton::PlTexBackend& backend;
		GrainSplit::Gpu::Scratch& scratch;
		ScratchGuard(VpSkeleton::PlTexBackend& b, GrainSplit::Gpu::Scratch& sc) : backend(b), scratch(sc) {}
		~ScratchGuard()
		{
			for (pl_tex* t : { &scratch.tmp, &scratch.low, &scratch.part, &scratch.quiet, &scratch.level })
				if (*t) backend.Destroy(*t);
		}
		ScratchGuard(const ScratchGuard&) = delete;
		ScratchGuard& operator=(const ScratchGuard&) = delete;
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

	// The product of one run, read back: Full: a = (s1, s2, f, base) per texel, b empty; Compact: a = (s1, s2, -, -),
	// b = (f, base x codeUnit, -, -). blocks = (N, e3, e1, e2) per block in Compact; Full carries (N, e3, 0, 0).
	struct Product
	{
		bool ok = false;
		std::string error;
		bool compact = false;
		int w = 0, h = 0, bw = 0, bh = 0;
		std::vector<float> a, b, blocks;
		// P6-GRAIN-TESTS item 2: what the run really did, read before Release (Release resets both).
		GrainSplit::Gpu::StatsPath statsPath = GrainSplit::Gpu::StatsPath::None;
		size_t unit6Bytes = 0;
	};

	// One run on the device: Splitter::Compute, or (stepLoop) the six Step calls with the same arguments.
	Product Run(GpuDevice& dev, pl_tex tex, int B, double scale, Storage storage, bool stepLoop = false, uint32_t component = 0,
		const GrainSplit::Params& params = GrainSplit::Params(), bool unit6SingleG1 = false,
		GrainSplit::Gpu::StatsVariant variant = GrainSplit::Gpu::StatsVariant::Auto)
	{
		Product r;
		pl_gpu gpu = dev.Gpu();
		GrainSplit::Gpu::Splitter splitter;
		SplitterGuard spGuard(gpu, &splitter);
		GrainSplit::Gpu::Options o;
		o.storage = storage;
		o.unit6SingleG1 = unit6SingleG1;
		o.statsVariant = variant;   // P-GRAIN-FASTPATH: Auto = production; ChunkedOnly = the pre-fast-path STATS kernel
		bool ok = true;
		if (stepLoop)
		{
			for (uint32_t s = 0; s < GrainSplit::Gpu::Splitter::StepCount() && ok; ++s)
				ok = splitter.Step(gpu, dev.dispatch, tex, component, kCodeUnit, scale, B, params, o, s);
		}
		else
			ok = splitter.Compute(gpu, dev.dispatch, tex, component, kCodeUnit, scale, B, params, o);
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
		r.statsPath = splitter.LastStatsPath();
		r.unit6Bytes = splitter.Unit6ScratchBytes();
		return r;
	}

	// P6-GRAIN-TESTS item 2 (FP M-13, TG #8): the STATS variant a private-texture Compute must take, from the gates of
	// GrainSplitGpu.cpp step 2 (stated here as the expectation; the run's Splitter::LastStatsPath() is the observation).
	// D3D11 compute shaders get at most 32768 B of groupshared memory (cs_5_0, on WARP and on hardware alike).
	//   Unit-5 Whole32 ("grain level (32x32)"), P-GRAIN-FASTPATH: B == 32, subBlocks == 4, variant Auto and
	//     4 (SY_N + 32 ap32 + 2 la32^2 + 1024) <= 32768 B with SY_N = max(ap32^2, 2048) (STATS32_BODY reuses s_y as two 1024-float
	//     reduction arrays, indices 0..2047, so s_y is sized for both uses instead of gating on ap32 >= 46);
	//     ap32 = 32 + 2 r1, la32 = 19, r1 = GaussRadius(sigmaFine scale) = ceil(3 sigmaFine scale).
	//     At the lane pairing B = 32 / scale 2 with sigmaFine 1: r1 = 6, ap32 = 44, 4 (2048 + 1408 + 722 + 1024) = 20808 B: Whole32.
	//     At scale 2.5: r1 = ceil(7.5) = 8, ap32 = 48, 4 (2304 + 1536 + 722 + 1024) = 22344 B: Whole32.
	//     r1 = 16 (ap32 64): 31560 B fits; r1 = 17 (ap32 66): 32856 B > 32768: Chunked.
	//   Unit-6 Unit6Whole32 ("grain level + G1V (32x32)"): B == 32, subBlocks == 4, variant Auto and
	//     4 max(32 ap32, 4096) + 8 la32^2 <= 32768 (no ap32 gate). Otherwise the chunked variant of the same unit.
	//   StatsVariant::ChunkedOnly (diagnostic / test) forces the chunked variant of either unit.
	inline GrainSplit::Gpu::StatsPath ExpectedStatsPath(int B, double scale, const GrainSplit::Params& p, bool unit6,
		GrainSplit::Gpu::StatsVariant variant = GrainSplit::Gpu::StatsVariant::Auto)
	{
		constexpr uint64_t kGroupShared = 32768u;
		const uint64_t r1 = static_cast<uint64_t>(GrainSplit::Gpu::GaussRadius(p.sigmaFine * scale));
		const uint64_t ap32 = 32u + 2u * r1, la32 = 32u / 2u + 3u;
		const bool b32 = B == 32 && p.subBlocks == 4 && variant == GrainSplit::Gpu::StatsVariant::Auto;
		if (unit6)
		{
			const uint64_t sh = 4u * (std::max)(ap32 * 32u, uint64_t(4096u)) + 8u * la32 * la32;
			return b32 && sh <= kGroupShared ? GrainSplit::Gpu::StatsPath::Unit6Whole32 : GrainSplit::Gpu::StatsPath::Unit6Chunked;
		}
		const uint64_t sy = (std::max)(ap32 * ap32, uint64_t(2048u));
		const uint64_t sh = 4u * (sy + ap32 * 32u + 2u * la32 * la32 + 1024u);
		return b32 && sh <= kGroupShared ? GrainSplit::Gpu::StatsPath::Whole32 : GrainSplit::Gpu::StatsPath::Chunked;
	}
	inline int PathCode(GrainSplit::Gpu::StatsPath s) { return static_cast<int>(s); }

	bool SameBits(const std::vector<float>& x, const std::vector<float>& y)
	{
		return x.size() == y.size() && (x.empty() || std::memcmp(x.data(), y.data(), x.size() * sizeof(float)) == 0);
	}

	// (s1, s2, f, base) in codes of texel i, whichever the layout.
	struct Texel { double s1, s2, f, base; };
	Texel Decode(const Product& p, size_t i)
	{
		if (!p.compact) return { p.a[i * 4], p.a[i * 4 + 1], p.a[i * 4 + 2], p.a[i * 4 + 3] };
		return { p.a[i * 4], p.a[i * 4 + 1], p.b[i * 4], p.b[i * 4 + 1] / kCodeUnit };
	}

	// Relative error with a floor: the energies of a nearly flat block are around the plane's 1/64-code quantisation noise (1e-4
	// codes^2 and below), where a float32 kernel and a double reference cannot agree in relative terms; 1e-2 codes^2 is below
	// every grain level the test planes carry (sigma >= 1 code).
	constexpr double kRelFloor = 1e-2;
	double Rel(double got, double ref) { return std::fabs(got - ref) / (std::max)(std::fabs(ref), kRelFloor); }

	// ---- the consumer-level classes (test d): flat, gradient, dark flat, texture, edges, planted grain 1 and 3 codes -------

	enum class Cls { Flat, Gradient, DarkFlat, Texture, Edges, Grain1, Grain3, Count };
	const char* ClsName(Cls c)
	{
		static const char* n[] = { "flat", "gradient", "dark flat", "texture", "edges", "grain 1 code", "grain 3 codes" };
		return n[static_cast<int>(c)];
	}

	Plane MakeClass(Cls c, int w, int h, uint32_t seed)
	{
		Plane p(w, h);
		std::mt19937 g(seed);
		std::normal_distribution<double> unit(0.0, 1.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				double v = 400.0;
				switch (c)
				{
				case Cls::Flat: v = 400.0; break;
				case Cls::Gradient: v = 150.0 + 0.45 * x + 0.2 * y; break;
				case Cls::DarkFlat: v = 70.0 + 0.02 * x; break;
				case Cls::Texture:
					// Include a quiet flat background strip (left quarter at matching luma 350.0, >10% of blocks
					// for the NLF 10th-percentile level cap) alongside the majority textured region so the quiet-block
					// NLF estimator measures true low N and RegionEvidence distinguishes Texture from Grain3.
					v = (x < w / 4)
						? 350.0
						: (350.0 + 14.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.5) + 9.0 * std::sin(2.0 * kPi * (x + y) / 9.0));
					break;
				case Cls::Edges:
				{
					const bool tile = (((x / 40) + (y / 36)) & 1) != 0;
					v = 300.0 + (tile ? 220.0 : 0.0) + 60.0 * std::tanh((x * 0.6 + y * 0.8 - 0.5 * w) / 0.9);
					break;
				}
				case Cls::Grain1: v = 400.0 + 0.15 * x + 1.0 * unit(g); break;
				case Cls::Grain3: v = 400.0 + 0.15 * x + 3.0 * unit(g); break;
				default: break;
				}
				p.at(x, y) = std::round((std::min)(1023.0, (std::max)(0.0, v)) * 64.0) / 64.0;
			}
		return p;
	}

	// The discrete classifications of one block from the derive law's maps (thresholds: the law's own constants where it has
	// them, round numbers elsewhere), as one bit each.
	constexpr int kNumFlags = 8;
	const char* const kFlagName[kNumFlags] = { "banding>=0.5", "ringing>=0.25", "texture>=flatLo", "texture>=flatHi",
		"grain>=0.5", "grain>=2", "edgeContrast>=0.5", "flags word" };
	uint32_t Classify(const RegionEvidence::DeriveParams& dp, const double* precursors)
	{
		double m[RegionEvidence::kMapChannels];
		RegionEvidence::DeriveBlock<double>(dp, precursors, m);
		uint32_t bits = 0;
		bits |= (m[RegionEvidence::kBanding] >= 0.5 ? 1u : 0u) << 0;
		bits |= (m[RegionEvidence::kRinging] >= 0.25 ? 1u : 0u) << 1;
		bits |= (m[RegionEvidence::kTexture] >= dp.flatLo ? 1u : 0u) << 2;
		bits |= (m[RegionEvidence::kTexture] >= dp.flatHi ? 1u : 0u) << 3;
		bits |= (m[RegionEvidence::kGrain] >= 0.5 ? 1u : 0u) << 4;
		bits |= (m[RegionEvidence::kGrain] >= 2.0 ? 1u : 0u) << 5;
		bits |= (m[RegionEvidence::kEdgeContrast] >= 0.5 ? 1u : 0u) << 6;
		// the flags word is an exact small integer: its low bits (inPicture, overlay, noGrain, tinyMover) are folded in by value
		const uint32_t word = static_cast<uint32_t>(m[RegionEvidence::kFlags] + 0.5);
		return bits | (word << 8);
	}

	// ---- P6-GRAIN-TESTS item 3 (FP M-12): the FP32 error budget of the v3 kernel against GrainSplit::Compute -----------------
	// Every bound below is derived from stated inputs, never from GPU output:
	//   u = 2^-24 (FP32 unit roundoff); gamma(k) = k u / (1 - k u) (Higham: any-order sum of k terms); M = max |Y| of the plane
	//   in codes (every Gaussian / mean / bilinear is a convex combination, so no intermediate band value exceeds M).
	//   Format conversions: the D3D11 tolerance of 0.6 ULP / 0.6 unorm step (rounded up to 1 ULP for the r16 input read).
	//   Y read: r16 unorm -> float (<= 1 ULP) times 1 / codeUnit (one rounding), plus the constant's own rounding: 3 u M.
	//   One separable Gaussian pass of n taps (weights rounded, n products, n - 1 adds): (n + 2) u M on top of its input error.
	//   G1 = 2 passes of n1 = 2 GaussRadius(sigmaFine s) + 1 taps at full resolution (GrainSplitGpu.cpp STATS / APPLY G1 loops).
	//   Half plane: the U3 four-tap mean, 4 u M; base / G6 = 2 half passes of 2 V3HalfRadius + 1 taps, then the bilinear read
	//   (three lerps, 6 u M). d1 = Y - G1, d2 = G1 - base, d3 = base - G6, D = d1 + d2: errors add, plus one rounding (2 u M).
	//   Mean of k squares a^2 vs b^2 with |a - b| <= eps (Cauchy-Schwarz): 2 eps sqrt(mean a^2) + eps^2, plus gamma(k + 2) of it.
	//   quiet = grainCal x mean of the q smallest sub-block energies: 1-Lipschitz in the max sub-block error (order statistics).
	//   N = min over the neighbourhood, then the NLF cap: monotone non-decreasing in every quiet value once each block's luma bin
	//   and boundary exclusion are certified identical (checked as a precondition), so N lies in [N(quiet_lo), N(quiet_hi)]
	//   evaluated by the untouched CPU law (ApplyLevelCap), widened by the cap's luma slope x the base error.
	//   f = clamp01(1 - kappa N / max(e, floor)) is decreasing in N and increasing in e: f in [f(N_hi, e_lo), f(N_lo, e_hi)].
	//   s = f d: the interval product, plus the storage rounding (Full rgba32f: u |s|; Compact rg16f: < 1.0 fp16 ULP per
	//   D3D11 §3.2.3 mandatory FLOAT32 -> FLOAT16 RTZ for UAV stores; f and base x codeUnit in rg16 unorm: 0.6 of 1/65535).
	// The bound assumes nothing about summation order, FMA contraction or the chunking of STATS (all covered by gamma).
	constexpr double kU = 1.0 / 16777216.0;
	constexpr double kUnormConvTol = 0.6;   // D3D11 float <-> unorm conversion tolerance, in unorm steps
	constexpr double kFp16ConvTol = 1.0;    // D3D11 §3.2.3 mandatory FLOAT32 -> FLOAT16 RTZ (< 1.0 FP16 ULP for rg16f UAV stores)
	inline double Gamma(double k) { return k * kU / (1.0 - k * kU); }

	inline double Fp16StoreTol(double a)
	{
		a = std::fabs(a);
		if (a < std::ldexp(1.0, -14))
			return kFp16ConvTol * std::ldexp(1.0, -24);   // subnormal fp16: ULP 2^-24
		int e = 0;
		std::frexp(a, &e);                                // a = m 2^e, m in [0.5, 1): floor(log2 a) = e - 1
		return kFp16ConvTol * std::ldexp(1.0, (e - 1) - 10);   // 10 fraction bits: ULP 2^(floor(log2 a) - 10)
	}

	inline double EnergyErr(double meanSq, double eps, double count)
	{
		const double r = std::sqrt((std::max)(0.0, meanSq));
		const double data = 2.0 * r * eps + eps * eps;
		return data + Gamma(count + 2.0) * (meanSq + data);
	}

	struct V3Budget { double y = 0, g1 = 0, base = 0, g6 = 0, d1 = 0, d2 = 0, d = 0, d3 = 0; };

	inline V3Budget MakeV3Budget(double M, double scale, const GrainSplit::Params& p)
	{
		V3Budget b;
		const double n1 = 2.0 * GrainSplit::Gpu::GaussRadius(p.sigmaFine * scale) + 1.0;
		const double nb = 2.0 * GrainSplit::V3HalfRadius(p.sigmaBase * scale) + 1.0;
		const double n6 = 2.0 * GrainSplit::V3HalfRadius(p.sigmaLow * scale) + 1.0;
		b.y = 3.0 * kU * M;
		b.g1 = b.y + 2.0 * (n1 + 2.0) * kU * M;
		const double half = b.y + 4.0 * kU * M;
		b.base = half + 2.0 * (nb + 2.0) * kU * M + 6.0 * kU * M;
		b.g6 = half + 2.0 * (n6 + 2.0) * kU * M + 6.0 * kU * M;
		b.d1 = b.y + b.g1 + 2.0 * kU * M;
		b.d2 = b.g1 + b.base + 2.0 * kU * M;
		b.d = b.d1 + b.d2 + 2.0 * kU * M;
		b.d3 = b.base + b.g6 + 2.0 * kU * M;
		return b;
	}

	struct V3BoundResult
	{
		bool precondition = true;
		std::string preconditionMiss;
		size_t checked = 0, violations = 0;
		std::string firstViolation;
		double worstRatio = 0.0;   // max |gpu - centre| / half-width over all checked values (diagnostic only)
	};

	// Checks one GPU product against the CPU law at the budget above. The CPU reference (GrainSplit::Compute) is untouched;
	// the quiet values are re-derived here from its d1 + d2 with Compute's exact loop and verified to reproduce its N bit for
	// bit before they are used (guards this re-derivation).
	inline V3BoundResult CheckV3Bound(const Plane& y, double scale, int B, const GrainSplit::Params& p, const Product& g)
	{
		V3BoundResult res;
		const GrainSplit::Split sp = GrainSplit::Compute(y, scale, B, p);
		double M = 0.0;
		for (double v : y.v) M = (std::max)(M, std::fabs(v));
		const V3Budget bud = MakeV3Budget(M, scale, p);
		const int w = y.w, h = y.h, bw = sp.bw, bh = sp.bh;
		const size_t nb = static_cast<size_t>(bw) * bh;
		auto note = [&](const char* what, double got, double lo, double hi, int a, int b) {
			++res.checked;
			const double centre = 0.5 * (lo + hi), half = (std::max)(0.5 * (hi - lo), 1e-300);
			res.worstRatio = (std::max)(res.worstRatio, std::fabs(got - centre) / half);
			if (got >= lo && got <= hi && std::isfinite(got))
				return;
			if (res.violations++ == 0)
			{
				char line[256];
				std::snprintf(line, sizeof line, "%s at (%d,%d): gpu %.9g outside [%.9g, %.9g]", what, a, b, got, lo, hi);
				res.firstViolation = line;
			}
		};

		// quiet per block and its error, Compute's loop verbatim (sum order, sort, mean of the quietest).
		std::vector<double> quiet(nb, 0.0), quietErr(nb, 0.0);
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				std::vector<double> e;
				double worstErr = 0.0;
				for (int sj = 0; sj < p.subBlocks; ++sj)
					for (int si = 0; si < p.subBlocks; ++si)
					{
						const int x0 = bx * B + si * B / p.subBlocks, x1 = (std::min)(w, bx * B + (si + 1) * B / p.subBlocks);
						const int y0 = by * B + sj * B / p.subBlocks, y1 = (std::min)(h, by * B + (sj + 1) * B / p.subBlocks);
						if (x1 <= x0 || y1 <= y0) continue;
						double sum = 0.0;
						for (int yy = y0; yy < y1; ++yy)
							for (int xx = x0; xx < x1; ++xx)
							{
								const double dv = sp.d1.at(xx, yy) + sp.d2.at(xx, yy);
								sum += dv * dv;
							}
						const double cnt = static_cast<double>((x1 - x0) * (y1 - y0));
						e.push_back(sum / cnt);
						worstErr = (std::max)(worstErr, EnergyErr(sum / cnt, bud.d, cnt));
					}
				std::sort(e.begin(), e.end());
				const size_t n = (std::min)(e.size(), static_cast<size_t>((std::max)(1, p.quietSubBlocks)));
				double m = 0.0;
				for (size_t i = 0; i < n; ++i) m += e[i];
				const size_t bi = static_cast<size_t>(by) * bw + bx;
				quiet[bi] = n ? p.grainCal * m / static_cast<double>(n) : 0.0;
				quietErr[bi] = p.grainCal * worstErr + Gamma(static_cast<double>(n) + 3.0) * quiet[bi];
			}
		std::vector<double> blockLuma(nb, 0.0);
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
				blockLuma[static_cast<size_t>(by) * bw + bx] = sp.base.at((std::min)(bx * B + B / 2, w - 1), (std::min)(by * B + B / 2, h - 1));
		auto neighbourhoodMin = [&](const std::vector<double>& q) {
			std::vector<double> out(nb, 0.0);
			for (int by = 0; by < bh; ++by)
				for (int bx = 0; bx < bw; ++bx)
				{
					double m = 1e300;
					for (int j = -p.neighbourhood; j <= p.neighbourhood; ++j)
						for (int i = -p.neighbourhood; i <= p.neighbourhood; ++i)
						{
							const int cy = (std::max)(0, (std::min)(bh - 1, by + j)), cx = (std::max)(0, (std::min)(bw - 1, bx + i));
							m = (std::min)(m, q[static_cast<size_t>(cy) * bw + cx]);
						}
					out[static_cast<size_t>(by) * bw + bx] = m;
				}
			return out;
		};
		{
			std::vector<double> nSelf = neighbourhoodMin(quiet);
			GrainSplit::ApplyLevelCap(nSelf, quiet, blockLuma, p);
			Assert::IsTrue(nSelf == sp.N, L"the test's re-derived quiet reproduces GrainSplit::Compute's N bit for bit");
		}
		std::vector<double> qLo(nb), qHi(nb);
		for (size_t i = 0; i < nb; ++i)
		{
			qLo[i] = (std::max)(0.0, quiet[i] - quietErr[i]);
			qHi[i] = quiet[i] + quietErr[i];
		}
		// Precondition: every block's luma bin and boundary exclusion are the same at both ends of its error interval.
		const double cs = GrainSplit::DepthScale(p.sourceBits), es = cs * cs;
		for (size_t i = 0; i < nb && res.precondition; ++i)
		{
			const int binLo = GrainSplit::LevelBin((blockLuma[i] - bud.base) / cs, p);
			const int binHi = GrainSplit::LevelBin((blockLuma[i] + bud.base) / cs, p);
			const bool exLo = GrainSplit::LevelBlockExcluded(binLo, qLo[i] / es, p);
			const bool exHi = GrainSplit::LevelBlockExcluded(binLo, qHi[i] / es, p);
			if (binLo != binHi || exLo != exHi)
			{
				res.precondition = false;
				res.preconditionMiss = "block " + std::to_string(i) + ": luma bin or boundary exclusion not certified by the error budget";
			}
		}
		if (!res.precondition)
			return res;
		std::vector<double> nLo = neighbourhoodMin(qLo), nHi = neighbourhoodMin(qHi);
		GrainSplit::ApplyLevelCap(nLo, qLo, blockLuma, p);
		GrainSplit::ApplyLevelCap(nHi, qHi, blockLuma, p);
		{
			// cap(L) is piecewise linear between bin centres: slope <= max level x levelBins / 1024 per ten-bit code.
			std::vector<double> level(static_cast<size_t>(p.levelBins));
			std::unique_ptr<bool[]> valid(new bool[static_cast<size_t>(p.levelBins)]);
			GrainSplit::GrainLevelTable(qHi, blockLuma, p, level.data(), valid.get());
			double maxLevel = 0.0;
			for (int j = 0; j < p.levelBins; ++j)
				if (valid[j]) maxLevel = (std::max)(maxLevel, level[static_cast<size_t>(j)]);
			const double capSlack = maxLevel * es * (p.levelBins / 1024.0) * (bud.base / cs);
			for (size_t i = 0; i < nb; ++i)
			{
				nLo[i] = (std::max)(0.0, (nLo[i] - capSlack) * (1.0 - Gamma(8.0)));
				nHi[i] = (nHi[i] + capSlack) * (1.0 + Gamma(8.0));
			}
		}

		// Blocks: (N, e3, e1, e2); Full stores (N, e3, 0, 0).
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const size_t bi = static_cast<size_t>(by) * bw + bx;
				const double cnt = static_cast<double>(((std::min)(w, (bx + 1) * B) - bx * B) * ((std::min)(h, (by + 1) * B) - by * B));
				note("N", g.blocks[bi * 4], nLo[bi], nHi[bi], bx, by);
				const double e3e = EnergyErr(sp.e3[bi], bud.d3, cnt) + kU * sp.e3[bi];
				note("e3", g.blocks[bi * 4 + 1], sp.e3[bi] - e3e, sp.e3[bi] + e3e, bx, by);
				if (g.compact)
				{
					const double e1e = EnergyErr(sp.e1[bi], bud.d1, cnt) + kU * sp.e1[bi];
					const double e2e = EnergyErr(sp.e2[bi], bud.d2, cnt) + kU * sp.e2[bi];
					note("e1", g.blocks[bi * 4 + 2], sp.e1[bi] - e1e, sp.e1[bi] + e1e, bx, by);
					note("e2", g.blocks[bi * 4 + 3], sp.e2[bi] - e2e, sp.e2[bi] + e2e, bx, by);
				}
			}

		// Pixels: base, f, s1, s2.
		const double floorE = p.energyFloor * es;
		auto fOf = [&](double n, double e) { return (std::min)(1.0, (std::max)(0.0, 1.0 - p.kappa * n / (std::max)(e, floorE))); };
		const double unormTol = kUnormConvTol / 65535.0;
		for (int py = 0; py < h; ++py)
			for (int px = 0; px < w; ++px)
			{
				const size_t i = static_cast<size_t>(py) * w + px;
				const Texel t = Decode(g, i);
				double e = 0.0;
				for (int j = -1; j <= 1; ++j)
					for (int k = -1; k <= 1; ++k)
					{
						const int cx = (std::max)(0, (std::min)(w - 1, px + k)), cy = (std::max)(0, (std::min)(h - 1, py + j));
						const double dv = sp.d1.at(cx, cy) + sp.d2.at(cx, cy);
						e += dv * dv;
					}
				e /= 9.0;
				const double eErr = EnergyErr(e, bud.d, 9.0);
				const size_t bi = static_cast<size_t>(py / B) * bw + static_cast<size_t>(px / B);
				const double fStore = g.compact ? unormTol + kU : kU;
				const double fLo = (std::max)(0.0, fOf(nHi[bi], (std::max)(0.0, e - eErr)) - 4.0 * kU);
				const double fHi = (std::min)(1.0, fOf(nLo[bi], e + eErr) + 4.0 * kU);
				note("f", t.f, fLo - fStore, fHi + fStore, px, py);

				const double b0 = sp.base.at(px, py);
				const double baseStore = g.compact ? unormTol / kCodeUnit + 2.0 * kU * std::fabs(b0) : kU * std::fabs(b0);
				note("base", t.base, b0 - bud.base - baseStore, b0 + bud.base + baseStore, px, py);

				auto sInterval = [&](double d, double dErr, double& lo, double& hi) {
					const double c[4] = { fLo * (d - dErr), fLo * (d + dErr), fHi * (d - dErr), fHi * (d + dErr) };
					lo = (std::min)((std::min)(c[0], c[1]), (std::min)(c[2], c[3]));
					hi = (std::max)((std::max)(c[0], c[1]), (std::max)(c[2], c[3]));
					const double mag = (std::max)(std::fabs(lo), std::fabs(hi));
					const double store = g.compact ? Fp16StoreTol(mag) + kU * mag : kU * mag;
					lo -= kU * mag + store;
					hi += kU * mag + store;
				};
				double lo = 0.0, hi = 0.0;
				sInterval(sp.d1.at(px, py), bud.d1, lo, hi);
				note("s1", t.s1, lo, hi, px, py);
				sInterval(sp.d2.at(px, py), bud.d2, lo, hi);
				note("s2", t.s2, lo, hi, px, py);
			}
		return res;
	}

	// CPU-only input-fixture certification matching CheckV3Bound's exact precondition (every block's luma bin and boundary
	// exclusion are identical at both ends of the FP32 error interval, independent of GPU output).
	inline bool VerifyFixtureCertified(const Plane& y, double scale, int B, const GrainSplit::Params& p)
	{
		double M = 0.0;
		for (double v : y.v) M = (std::max)(M, std::fabs(v));
		const V3Budget bud = MakeV3Budget(M, scale, p);
		const int w = y.w, h = y.h, bw = (w + B - 1) / B, bh = (h + B - 1) / B;
		const Plane yh = GrainSplit::V3Half(y);
		const Plane gbh = GrainSplit::V3HalfBlur(yh, p.sigmaBase * scale);
		const double cs = GrainSplit::DepthScale(p.sourceBits), es = cs * cs;
		bool anyBoundaryBin = false;
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const double luma = GrainSplit::V3LowAt(gbh, (std::min)(bx * B + B / 2, w - 1), (std::min)(by * B + B / 2, h - 1));
				const int binLo = GrainSplit::LevelBin((luma - bud.base) / cs, p);
				const int binHi = GrainSplit::LevelBin((luma + bud.base) / cs, p);
				if (binLo != binHi)
					return false;
				if (binLo == 0 || binLo == p.levelBins - 1)
					anyBoundaryBin = true;
			}
		if (!anyBoundaryBin)
			return true;
		const GrainSplit::Split sp = GrainSplit::Compute(y, scale, B, p);
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const double luma = sp.base.at((std::min)(bx * B + B / 2, w - 1), (std::min)(by * B + B / 2, h - 1));
				const int binLo = GrainSplit::LevelBin((luma - bud.base) / cs, p);
				const int binHi = GrainSplit::LevelBin((luma + bud.base) / cs, p);
				if (binLo != binHi)
					return false;
				if (binLo != 0 && binLo != p.levelBins - 1)
					continue;
				std::vector<double> e;
				double worstErr = 0.0;
				for (int sj = 0; sj < p.subBlocks; ++sj)
					for (int si = 0; si < p.subBlocks; ++si)
					{
						const int x0 = bx * B + si * B / p.subBlocks, x1 = (std::min)(w, bx * B + (si + 1) * B / p.subBlocks);
						const int y0 = by * B + sj * B / p.subBlocks, y1 = (std::min)(h, by * B + (sj + 1) * B / p.subBlocks);
						if (x1 <= x0 || y1 <= y0) continue;
						double sum = 0.0;
						for (int yy = y0; yy < y1; ++yy)
							for (int xx = x0; xx < x1; ++xx)
							{
								const double dv = sp.d1.at(xx, yy) + sp.d2.at(xx, yy);
								sum += dv * dv;
							}
						const double cnt = static_cast<double>((x1 - x0) * (y1 - y0));
						e.push_back(sum / cnt);
						worstErr = (std::max)(worstErr, EnergyErr(sum / cnt, bud.d, cnt));
					}
				std::sort(e.begin(), e.end());
				const size_t n = (std::min)(e.size(), static_cast<size_t>((std::max)(1, p.quietSubBlocks)));
				double m = 0.0;
				for (size_t i = 0; i < n; ++i) m += e[i];
				const double q = n ? p.grainCal * m / static_cast<double>(n) : 0.0;
				const double qErr = p.grainCal * worstErr + Gamma(static_cast<double>(n) + 3.0) * q;
				const double qLo = (std::max)(0.0, q - qErr);
				const double qHi = q + qErr;
				if (GrainSplit::LevelBlockExcluded(binLo, qLo / es, p) != GrainSplit::LevelBlockExcluded(binLo, qHi / es, p))
					return false;
			}
		return true;
	}

	// Cross-kernel Unit-6 vs Unit-5 IEEE-754 FP32 hardware comparator (zero invented constants).
	// Derives per-texel and per-block intervals directly from input plane y (clamped to [ax0, ax1) x [ay0, ay1) identically
	// to GrainSplitGpu.cpp HALF / DOWN / STATS / STATS32 / G1H / STATS_G1V / STATS32_G1V / G1V_BARS / APPLY / APPLY*_NOG1),
	// reusing kU = 2^-24, Gamma, Fp16StoreTol, kUnormConvTol, EnergyErr, and MakeV3Budget (n1 = 2 * GaussRadius(sigmaFine * scale) + 1).
	// Handles cropped active rects (odd/even origins, rect-anchored block lattice), neutral-chroma guard bins (isChroma),
	// and blocks straddling LevelBin / kLevelZeroEnergyFloor / 1/8-octave LevelKey boundaries via exact monotone interval bounds
	// on the NLF percentile table. Both u6 and u5 are verified against the derived interval (so |u6 - u5| <= hi - lo).
	struct CrossKernelBoundResult
	{
		bool structuralOk = true;
		size_t activeChecked = 0, activeViolations = 0;
		size_t barChecked = 0, barViolations = 0;
		size_t splitViolations = 0, splitBViolations = 0, blockViolations = 0;
		size_t totalChecked = 0, totalViolations = 0;
		std::string firstViolation;
		bool Ok() const { return structuralOk && totalChecked > 0u && totalViolations == 0u; }
	};

	inline CrossKernelBoundResult CompareCrossKernelV6V5Hw(const Plane& y, double scale, int B, const GrainSplit::Params& p,
		int ax0, int ay0, int ax1, int ay1, bool isChroma, const Product& u6, const Product& u5)
	{
		CrossKernelBoundResult res;
		const int w = y.w, h = y.h;
		const int rw = ax1 - ax0, rh = ay1 - ay0;
		if (!u6.ok || !u5.ok || u6.compact != u5.compact || u6.w != w || u6.h != h || u5.w != w || u5.h != h ||
			rw < 1 || rh < 1 || B < 1 || ax0 < 0 || ay0 < 0 || ax1 > w || ay1 > h)
		{
			res.structuralOk = false;
			res.firstViolation = "structural mismatch (ok/compact/dims/activeRect)";
			return res;
		}
		const int bw = (rw + B - 1) / B, bh = (rh + B - 1) / B;
		const size_t pxCount = static_cast<size_t>(w) * static_cast<size_t>(h);
		const size_t nb = static_cast<size_t>(bw) * static_cast<size_t>(bh);
		if (u6.bw != bw || u6.bh != bh || u5.bw != bw || u5.bh != bh ||
			u6.a.size() != pxCount * 4u || u5.a.size() != pxCount * 4u ||
			u6.blocks.size() != nb * 4u || u5.blocks.size() != nb * 4u ||
			(u6.compact ? (u6.b.size() != pxCount * 4u || u5.b.size() != pxCount * 4u) : (!u6.b.empty() || !u5.b.empty())))
		{
			res.structuralOk = false;
			res.firstViolation = "structural mismatch (block grid or buffer sizes)";
			return res;
		}

		// Active half-plane bounds matching GrainSplitGpu.cpp MakePassText (lines 2407-2424).
		const int hw = (w + 1) / 2, hh = (h + 1) / 2;
		int ahx0 = 0, ahy0 = 0, ahx1 = hw, ahy1 = hh;
		if (ax0 > 0 || ax1 < w)
		{
			ahx0 = (std::max)(0, (std::min)(hw - 1, ax0 / 2));
			ahx1 = (std::max)(ahx0 + 1, (std::min)(hw, (ax1 + 1) / 2));
		}
		if (ay0 > 0 || ay1 < h)
		{
			ahy0 = (std::max)(0, (std::min)(hh - 1, ay0 / 2));
			ahy1 = (std::max)(ahy0 + 1, (std::min)(hh, (ay1 + 1) / 2));
		}

		// Clamped 2x2 box half-plane matching HALF_BODY + VpUnit::HalfLuma::GlslComponentClamped.
		Plane half(hw, hh, 0.0);
		for (int qy = ahy0; qy < ahy1; ++qy)
		{
			const int y0 = (std::max)(ay0, (std::min)(ay1 - 1, 2 * qy));
			const int y1 = (std::max)(ay0, (std::min)(ay1 - 1, 2 * qy + 1));
			for (int qx = ahx0; qx < ahx1; ++qx)
			{
				const int x0 = (std::max)(ax0, (std::min)(ax1 - 1, 2 * qx));
				const int x1 = (std::max)(ax0, (std::min)(ax1 - 1, 2 * qx + 1));
				half.at(qx, qy) = VpUnit::HalfLuma::MeanF(y.at(x0, y0), y.at(x1, y0), y.at(x0, y1), y.at(x1, y1));
			}
		}
		auto halfBlurCropped = [&](double fullSigma) -> Plane {
			const int r = GrainSplit::V3HalfRadius(fullSigma);
			std::vector<double> k(static_cast<size_t>(2 * r + 1));
			for (int i = -r; i <= r; ++i) k[static_cast<size_t>(i + r)] = GrainSplit::V3HalfWeight(i, fullSigma);
			Plane tmp(hw, hh, 0.0), out(hw, hh, 0.0);
			for (int qy = ahy0; qy < ahy1; ++qy)
				for (int qx = ahx0; qx < ahx1; ++qx)
				{
					double a = 0.0;
					for (int i = -r; i <= r; ++i)
						a += k[static_cast<size_t>(i + r)] * half.at((std::max)(ahx0, (std::min)(ahx1 - 1, qx + i)), qy);
					tmp.at(qx, qy) = a;
				}
			for (int qy = ahy0; qy < ahy1; ++qy)
				for (int qx = ahx0; qx < ahx1; ++qx)
				{
					double a = 0.0;
					for (int i = -r; i <= r; ++i)
						a += k[static_cast<size_t>(i + r)] * tmp.at(qx, (std::max)(ahy0, (std::min)(ahy1 - 1, qy + i)));
					out.at(qx, qy) = a;
				}
			return out;
		};
		const Plane gbHalf = halfBlurCropped(p.sigmaBase * scale);
		const Plane g6Half = halfBlurCropped(p.sigmaLow * scale);
		auto lowAtCropped = [&](const Plane& hp, int px, int py) -> double {
			const double hx = (px + 0.5) * 0.5 - 0.5, hy = (py + 0.5) * 0.5 - 0.5;
			const int i0 = static_cast<int>(std::floor(hx)), j0 = static_cast<int>(std::floor(hy));
			const double fx = hx - i0, fy = hy - j0;
			const int x0 = (std::max)(ahx0, (std::min)(ahx1 - 1, i0));
			const int x1 = (std::max)(ahx0, (std::min)(ahx1 - 1, i0 + 1));
			const int y0 = (std::max)(ahy0, (std::min)(ahy1 - 1, j0));
			const int y1 = (std::max)(ahy0, (std::min)(ahy1 - 1, j0 + 1));
			const double a = hp.at(x0, y0), b = hp.at(x1, y0), c = hp.at(x0, y1), d = hp.at(x1, y1);
			const double top = a + (b - a) * fx, bot = c + (d - c) * fx;
			return top + (bot - top) * fy;
		};

		// Shared-tile low_s(ivec2(qx, qy), lo) matching LOW_S_GLSL (:99-110) with s_l loaded at [lo, lo + la - 1]
		// clamped to [ahx0, ahx1 - 1] x [ahy0, ahy1 - 1] and tile index clamped to [0, la - 2] (unclamped f).
		// On cropped runs both Unit-5 (APPLY_BODY, :2835) and Unit-6 (APPLY16_NOG1_BODY, :2801) force AC = 16, LA = 10;
		// on uncropped runs this equals lowAtCropped for both AC = 16 and AC = 32.
		const int applyAc = 16;
		const int applyLa = applyAc / 2 + 2;
		auto lowSTile = [&](const Plane& hp, int qx, int qy, int loX, int loY, int la) -> double {
			const double hx = (qx + 0.5) * 0.5 - 0.5, hy = (qy + 0.5) * 0.5 - 0.5;
			const int i0 = static_cast<int>(std::floor(hx)), j0 = static_cast<int>(std::floor(hy));
			const double fx = hx - i0, fy = hy - j0;
			const int ax = (std::max)(0, (std::min)(la - 2, i0 - loX));
			const int ay = (std::max)(0, (std::min)(la - 2, j0 - loY));
			const int x0 = (std::max)(ahx0, (std::min)(ahx1 - 1, loX + ax));
			const int x1 = (std::max)(ahx0, (std::min)(ahx1 - 1, loX + ax + 1));
			const int y0 = (std::max)(ahy0, (std::min)(ahy1 - 1, loY + ay));
			const int y1 = (std::max)(ahy0, (std::min)(ahy1 - 1, loY + ay + 1));
			const double a = hp.at(x0, y0), b = hp.at(x1, y0), c = hp.at(x0, y1), d = hp.at(x1, y1);
			const double top = a + (b - a) * fx, bot = c + (d - c) * fx;
			return top + (bot - top) * fy;
		};

		// Active picture crop (all G1H/G1V/STATS/APPLY taps clamp into [ax0, ax1) x [ay0, ay1)).
		Plane active(rw, rh, 0.0);
		double M = 0.0;
		for (int ly = 0; ly < rh; ++ly)
			for (int lx = 0; lx < rw; ++lx)
			{
				const double v = y.at(ax0 + lx, ay0 + ly);
				active.at(lx, ly) = v;
				M = (std::max)(M, std::fabs(v));
			}
		const double sigma1 = p.sigmaFine * scale;
		if (!(std::isfinite(sigma1) && sigma1 > 0.0 && std::isfinite(sigma1 * sigma1) && sigma1 * sigma1 > 0.0))
		{
			res.structuralOk = false;
			char line[192];
			std::snprintf(line, sizeof line, "invalid sigmaFine * scale: %.9g (must be finite > 0 with finite positive square)", sigma1);
			res.firstViolation = line;
			return res;
		}
		const Plane g1Active = GrainSplit::Gauss(active, sigma1);
		// Full-plane separable G1 with per-tap active-rect clamping matching G1H_BODY (:648-665),
		// STATS32_G1V_BODY / STATS_G1V_BODY (:680-707, :767-791), G1V_BARS_BODY (:825-833), and APPLY_BODY (:365-406).
		Plane g1Full(w, h, 0.0);
		{
			const int r1 = GrainSplit::Gpu::GaussRadius(sigma1);
			std::vector<double> w1(static_cast<size_t>(2 * r1 + 1));
			for (int k = -r1; k <= r1; ++k)
				w1[static_cast<size_t>(k + r1)] = GrainSplit::Gpu::GaussWeight(k, sigma1);
			Plane g1H(w, h, 0.0);
			for (int py = 0; py < h; ++py)
			{
				const int sy = (std::max)(ay0, (std::min)(ay1 - 1, py));
				for (int px = 0; px < w; ++px)
				{
					double acc = 0.0;
					for (int k = -r1; k <= r1; ++k)
						acc += w1[static_cast<size_t>(k + r1)] * y.at((std::max)(ax0, (std::min)(ax1 - 1, px + k)), sy);
					g1H.at(px, py) = acc;
				}
			}
			for (int py = 0; py < h; ++py)
				for (int px = 0; px < w; ++px)
				{
					double acc = 0.0;
					for (int k = -r1; k <= r1; ++k)
						acc += w1[static_cast<size_t>(k + r1)] * g1H.at(px, (std::max)(ay0, (std::min)(ay1 - 1, py + k)));
					g1Full.at(px, py) = acc;
				}
		}
		for (int ly = 0; ly < rh; ++ly)
			for (int lx = 0; lx < rw; ++lx)
			{
				const double diff = std::fabs(g1Full.at(ax0 + lx, ay0 + ly) - g1Active.at(lx, ly));
				if (!(diff < 1e-12))
				{
					res.structuralOk = false;
					char line[192];
					std::snprintf(line, sizeof line, "g1Full vs g1Active mismatch at (%d,%d): diff=%.9g", lx, ly, diff);
					res.firstViolation = line;
					return res;
				}
			}
		Plane d1Active(rw, rh, 0.0), d2Active(rw, rh, 0.0), d3Active(rw, rh, 0.0);
		for (int ly = 0; ly < rh; ++ly)
			for (int lx = 0; lx < rw; ++lx)
			{
				const double yv = active.at(lx, ly);
				const double g1v = g1Active.at(lx, ly);
				const double gbv = lowAtCropped(gbHalf, ax0 + lx, ay0 + ly);
				const double g6v = lowAtCropped(g6Half, ax0 + lx, ay0 + ly);
				d1Active.at(lx, ly) = yv - g1v;
				d2Active.at(lx, ly) = g1v - gbv;
				d3Active.at(lx, ly) = gbv - g6v;
			}

		const V3Budget bud = MakeV3Budget(M, scale, p);
		const double budDApply = bud.y + bud.base + 2.0 * kU * M;   // APPLY s_d = y - gb (no G1)

		// Per-block quiet interval + block means (rect-anchored lattice matching LatticeTwin).
		std::vector<double> quiet(nb, 0.0), quietErr(nb, 0.0), e1Ref(nb, 0.0), e2Ref(nb, 0.0), e3Ref(nb, 0.0), bCnt(nb, 1.0);
		std::vector<double> blockLuma(nb, 0.0);
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const size_t bi = static_cast<size_t>(by) * static_cast<size_t>(bw) + static_cast<size_t>(bx);
				std::vector<double> subE;
				double worstSubErr = 0.0;
				for (int sj = 0; sj < p.subBlocks; ++sj)
					for (int si = 0; si < p.subBlocks; ++si)
					{
						const int lx0 = bx * B + (si * B) / p.subBlocks;
						const int lx1 = (std::min)(rw, bx * B + ((si + 1) * B) / p.subBlocks);
						const int ly0 = by * B + (sj * B) / p.subBlocks;
						const int ly1 = (std::min)(rh, by * B + ((sj + 1) * B) / p.subBlocks);
						if (lx1 <= lx0 || ly1 <= ly0) continue;
						double sum = 0.0;
						for (int ly = ly0; ly < ly1; ++ly)
							for (int lx = lx0; lx < lx1; ++lx)
							{
								const double dv = d1Active.at(lx, ly) + d2Active.at(lx, ly);
								sum += dv * dv;
							}
						const double cnt = static_cast<double>((lx1 - lx0) * (ly1 - ly0));
						subE.push_back(sum / cnt);
						worstSubErr = (std::max)(worstSubErr, EnergyErr(sum / cnt, bud.d, cnt));
					}
				std::sort(subE.begin(), subE.end());
				const size_t n = (std::min)(subE.size(), static_cast<size_t>((std::max)(1, p.quietSubBlocks)));
				double m = 0.0;
				for (size_t i = 0; i < n; ++i) m += subE[i];
				quiet[bi] = n ? p.grainCal * m / static_cast<double>(n) : 0.0;
				quietErr[bi] = p.grainCal * worstSubErr + Gamma(static_cast<double>(n) + 3.0) * quiet[bi];

				const int bx0 = bx * B, bx1 = (std::min)(rw, (bx + 1) * B);
				const int by0 = by * B, by1 = (std::min)(rh, (by + 1) * B);
				double s1 = 0.0, s2 = 0.0, s3 = 0.0;
				for (int ly = by0; ly < by1; ++ly)
					for (int lx = bx0; lx < bx1; ++lx)
					{
						s1 += d1Active.at(lx, ly) * d1Active.at(lx, ly);
						s2 += d2Active.at(lx, ly) * d2Active.at(lx, ly);
						s3 += d3Active.at(lx, ly) * d3Active.at(lx, ly);
					}
				const double cnt = static_cast<double>((bx1 - bx0) * (by1 - by0));
				bCnt[bi] = cnt;
				e1Ref[bi] = s1 / cnt;
				e2Ref[bi] = s2 / cnt;
				e3Ref[bi] = s3 / cnt;
				const int lpx = (std::min)(ax0 + bx * B + B / 2, ax1 - 1);
				const int lpy = (std::min)(ay0 + by * B + B / 2, ay1 - 1);
				blockLuma[bi] = lowAtCropped(gbHalf, lpx, lpy);
			}

		std::vector<double> qLo(nb, 0.0), qHi(nb, 0.0);
		for (size_t i = 0; i < nb; ++i)
		{
			qLo[i] = (std::max)(0.0, quiet[i] - quietErr[i]);
			qHi[i] = quiet[i] + quietErr[i];
		}
		auto neighbourhoodMin = [&](const std::vector<double>& q) {
			std::vector<double> out(nb, 0.0);
			for (int by = 0; by < bh; ++by)
				for (int bx = 0; bx < bw; ++bx)
				{
					double m = std::numeric_limits<double>::infinity();
					for (int j = -p.neighbourhood; j <= p.neighbourhood; ++j)
						for (int i = -p.neighbourhood; i <= p.neighbourhood; ++i)
						{
							const int cy = (std::max)(0, (std::min)(bh - 1, by + j));
							const int cx = (std::max)(0, (std::min)(bw - 1, bx + i));
							m = (std::min)(m, q[static_cast<size_t>(cy) * static_cast<size_t>(bw) + static_cast<size_t>(cx)]);
						}
					out[static_cast<size_t>(by) * static_cast<size_t>(bw) + static_cast<size_t>(bx)] = m;
				}
			return out;
		};
		const std::vector<double> nLocalLo = neighbourhoodMin(qLo);
		const std::vector<double> nLocalHi = neighbourhoodMin(qHi);
		std::vector<double> nLo(nb, 0.0), nHi(nb, 0.0);
		if (p.levelCap && p.levelBins > 0)
		{
			const double cs = GrainSplit::DepthScale(p.sourceBits), es = cs * cs;
			const int nBins = p.levelBins;
			const size_t minB = static_cast<size_t>((std::max)(1, p.levelMinBlocks));
			std::vector<std::vector<int>> certLo(static_cast<size_t>(nBins)), certHi(static_cast<size_t>(nBins));
			std::vector<std::vector<int>> optLo(static_cast<size_t>(nBins)), optHi(static_cast<size_t>(nBins));
			for (size_t i = 0; i < nb; ++i)
			{
				const double lSlack = 4.0 * kU * (std::fabs(blockLuma[i]) / cs + 1.0);
				const int binLo = GrainSplit::LevelBin((blockLuma[i] - bud.base) / cs - lSlack, p);
				const int binHi = GrainSplit::LevelBin((blockLuma[i] + bud.base) / cs + lSlack, p);
				const double qLo10 = (std::max)(0.0, qLo[i] / es - kU * GrainSplit::kLevelZeroEnergyFloor);
				const double qHi10 = qHi[i] / es + kU * GrainSplit::kLevelZeroEnergyFloor;
				for (int j = binLo; j <= binHi; ++j)
				{
					const bool exAtLo = GrainSplit::LevelBlockExcluded(j, qLo10, p, isChroma);
					const bool exAtHi = GrainSplit::LevelBlockExcluded(j, qHi10, p, isChroma);
					if (exAtHi) continue;
					const int kLo = GrainSplit::LevelKey(exAtLo ? (std::max)(qLo[i] / es, GrainSplit::kLevelZeroEnergyFloor) : (qLo[i] / es));
					const int kHi = GrainSplit::LevelKey(qHi[i] / es);
					if (binLo == binHi && !exAtLo)
					{
						certLo[static_cast<size_t>(j)].push_back(kLo);
						certHi[static_cast<size_t>(j)].push_back(kHi);
					}
					else
					{
						optLo[static_cast<size_t>(j)].push_back(kLo);
						optHi[static_cast<size_t>(j)].push_back(kHi);
					}
				}
			}
			std::vector<bool> mustValid(static_cast<size_t>(nBins), false), canValid(static_cast<size_t>(nBins), false);
			std::vector<double> levelLo(static_cast<size_t>(nBins), 0.0), levelHi(static_cast<size_t>(nBins), 0.0);
			std::vector<int> buf;
			for (int j = 0; j < nBins; ++j)
			{
				const size_t ju = static_cast<size_t>(j);
				const size_t nc = certLo[ju].size(), no = optLo[ju].size();
				mustValid[ju] = (nc >= minB);
				canValid[ju] = (nc + no >= minB);
				if (!canValid[ju]) continue;
				std::sort(optLo[ju].begin(), optLo[ju].end());
				std::sort(optHi[ju].begin(), optHi[ju].end());
				int minKey = GrainSplit::kLevelKeys, maxKey = -1;
				for (size_t m = 0; m <= no; ++m)
				{
					const size_t n = nc + m;
					if (n < minB) continue;
					const size_t idx = static_cast<size_t>((std::max)(1, (p.levelPercentile * static_cast<int>(n) + 99) / 100) - 1);
					buf = certLo[ju];
					for (size_t t = 0; t < m; ++t) buf.push_back(optLo[ju][t]);
					std::nth_element(buf.begin(), buf.begin() + static_cast<std::vector<int>::difference_type>(idx), buf.end());
					minKey = (std::min)(minKey, buf[idx]);

					buf = certHi[ju];
					for (size_t t = 0; t < m; ++t) buf.push_back(optHi[ju][no - m + t]);
					std::nth_element(buf.begin(), buf.begin() + static_cast<std::vector<int>::difference_type>(idx), buf.end());
					maxKey = (std::max)(maxKey, buf[idx]);
				}
				levelLo[ju] = GrainSplit::LevelOfKey(minKey);
				levelHi[ju] = GrainSplit::LevelOfKey(maxKey);
			}
			const double posScale = static_cast<double>(nBins) / 1024.0;
			const double kInf = std::numeric_limits<double>::infinity();
			for (size_t i = 0; i < nb; ++i)
			{
				const double pCenterLo = ((blockLuma[i] - bud.base) / cs) * posScale;
				const double pCenterHi = ((blockLuma[i] + bud.base) / cs) * posScale;
				const double posLo = pCenterLo - 0.5 - 4.0 * kU * (std::fabs(pCenterLo) + 0.5);
				const double posHi = pCenterHi - 0.5 + 4.0 * kU * (std::fabs(pCenterHi) + 0.5);
				double capLo = kInf, capHi = 0.0;
				bool anyPair = false;
				for (int lo = -1; lo < nBins; ++lo)
				{
					if (lo >= 0 && !canValid[static_cast<size_t>(lo)]) continue;
					for (int hi = -1; hi < nBins; ++hi)
					{
						if (hi >= 0 && !canValid[static_cast<size_t>(hi)]) continue;
						if (lo >= 0 && hi >= 0 && lo > hi) continue;
						const double pLo = lo >= 0 ? (std::max)(posLo, static_cast<double>(lo)) : posLo;
						const double pHi = hi >= 0 ? (std::min)(posHi, static_cast<double>(hi)) : posHi;
						if (pLo > pHi) continue;
						double eLo = pLo, eHi = pHi;
						bool loStrict = false, hiStrict = false;
						for (int k = 0; k < nBins; ++k)
						{
							if (!mustValid[static_cast<size_t>(k)]) continue;
							const double kd = static_cast<double>(k);
							if (k > lo && kd <= eHi) { eHi = kd; hiStrict = true; }
							if ((hi < 0 || k < hi) && kd >= eLo) { eLo = kd; loStrict = true; }
						}
						if (eLo > eHi || (eLo == eHi && (loStrict || hiStrict))) continue;
						anyPair = true;
						if (lo < 0 && hi < 0)
						{
							capHi = kInf;
						}
						else if (lo < 0)
						{
							capLo = (std::min)(capLo, levelLo[static_cast<size_t>(hi)]);
							capHi = (std::max)(capHi, levelHi[static_cast<size_t>(hi)]);
						}
						else if (hi < 0 || hi == lo)
						{
							capLo = (std::min)(capLo, levelLo[static_cast<size_t>(lo)]);
							capHi = (std::max)(capHi, levelHi[static_cast<size_t>(lo)]);
						}
						else
						{
							const double denom = static_cast<double>(hi - lo);
							const double tLo = (eLo - static_cast<double>(lo)) / denom;
							const double tHi = (eHi - static_cast<double>(lo)) / denom;
							const double l0 = levelLo[static_cast<size_t>(lo)], l1 = levelLo[static_cast<size_t>(hi)];
							const double h0 = levelHi[static_cast<size_t>(lo)], h1 = levelHi[static_cast<size_t>(hi)];
							capLo = (std::min)(capLo, (std::min)(l0 + (l1 - l0) * tLo, l0 + (l1 - l0) * tHi) - 4.0 * kU * (std::max)(l0, l1));
							capHi = (std::max)(capHi, (std::max)(h0 + (h1 - h0) * tLo, h0 + (h1 - h0) * tHi) + 4.0 * kU * (std::max)(h0, h1));
						}
					}
				}
				const double cLo = anyPair ? (std::isfinite(capLo) ? capLo * es : kInf) : kInf;
				const double cHi = anyPair ? (std::isfinite(capHi) ? capHi * es : kInf) : kInf;
				nLo[i] = (std::max)(0.0, (std::min)(nLocalLo[i], cLo) * (1.0 - Gamma(8.0)));
				nHi[i] = (std::min)(nLocalHi[i], cHi) * (1.0 + Gamma(8.0));
			}
		}
		else
		{
			for (size_t i = 0; i < nb; ++i)
			{
				nLo[i] = (std::max)(0.0, nLocalLo[i] * (1.0 - Gamma(8.0)));
				nHi[i] = nLocalHi[i] * (1.0 + Gamma(8.0));
			}
		}

		// kind: 0 = split (a), 1 = splitB (b), 2 = blocks
		auto note = [&](const char* what, int kind, bool isBar, double v6, double v5, double lo, double hi, int x, int yp) {
			++res.totalChecked;
			if (kind == 0 || kind == 1)
			{
				if (isBar) ++res.barChecked;
				else ++res.activeChecked;
			}
			const bool ok6 = std::isfinite(v6) && v6 >= lo && v6 <= hi;
			const bool ok5 = std::isfinite(v5) && v5 >= lo && v5 <= hi;
			if (ok6 && ok5) return;
			++res.totalViolations;
			if (kind == 0) ++res.splitViolations;
			else if (kind == 1) ++res.splitBViolations;
			else ++res.blockViolations;
			if (kind == 0 || kind == 1)
			{
				if (isBar) ++res.barViolations;
				else ++res.activeViolations;
			}
			if (res.firstViolation.empty())
			{
				char line[320];
				std::snprintf(line, sizeof line, "%s %s at (%d,%d): u6=%.9g u5=%.9g outside [%.9g, %.9g]",
					ok6 ? "u5" : "u6", what, x, yp, v6, v5, lo, hi);
				res.firstViolation = line;
			}
		};

		// Blocks: REDUCE_BODY + NMIN_BODY write (N, e3, e1, e2) in both Full and Compact.
		for (int by = 0; by < bh; ++by)
			for (int bx = 0; bx < bw; ++bx)
			{
				const size_t bi = static_cast<size_t>(by) * static_cast<size_t>(bw) + static_cast<size_t>(bx);
				const double cnt = bCnt[bi];
				note("N", 2, false, u6.blocks[bi * 4u], u5.blocks[bi * 4u], nLo[bi], nHi[bi], bx, by);
				const double e3e = EnergyErr(e3Ref[bi], bud.d3, cnt) + kU * e3Ref[bi];
				note("e3", 2, false, u6.blocks[bi * 4u + 1u], u5.blocks[bi * 4u + 1u], e3Ref[bi] - e3e, e3Ref[bi] + e3e, bx, by);
				const double e1e = EnergyErr(e1Ref[bi], bud.d1, cnt) + kU * e1Ref[bi];
				note("e1", 2, false, u6.blocks[bi * 4u + 2u], u5.blocks[bi * 4u + 2u], e1Ref[bi] - e1e, e1Ref[bi] + e1e, bx, by);
				const double e2e = EnergyErr(e2Ref[bi], bud.d2, cnt) + kU * e2Ref[bi];
				note("e2", 2, false, u6.blocks[bi * 4u + 3u], u5.blocks[bi * 4u + 3u], e2Ref[bi] - e2e, e2Ref[bi] + e2e, bx, by);
			}

		// Pixels (both active interior and letterbox/pillarbox bars): s1, s2, f, base.
		const double cs = GrainSplit::DepthScale(p.sourceBits);
		const double floorE = p.energyFloor * cs * cs;
		auto fOf = [&](double n, double e) { return (std::min)(1.0, (std::max)(0.0, 1.0 - p.kappa * n / (std::max)(e, floorE))); };
		const double unormTol = kUnormConvTol / 65535.0;
		const int fbKind = u6.compact ? 1 : 0;
		for (int py = 0; py < h; ++py)
			for (int px = 0; px < w; ++px)
			{
				const bool isBar = (px < ax0 || px >= ax1 || py < ay0 || py >= ay1);
				const size_t i = static_cast<size_t>(py) * static_cast<size_t>(w) + static_cast<size_t>(px);
				const Texel t6 = Decode(u6, i);
				const Texel t5 = Decode(u5, i);
				const int clx = (std::max)(ax0, (std::min)(ax1 - 1, px)) - ax0;
				const int cly = (std::max)(ay0, (std::min)(ay1 - 1, py)) - ay0;
				const int orgX = (px / applyAc) * applyAc;
				const int orgY = (py / applyAc) * applyAc;
				const int loX = orgX / 2 - 1;
				const int loY = orgY / 2 - 1;
				double e = 0.0;
				for (int j = -1; j <= 1; ++j)
					for (int k = -1; k <= 1; ++k)
					{
						const int qx = (std::max)(ax0, (std::min)(ax1 - 1, px + k));
						const int qy = (std::max)(ay0, (std::min)(ay1 - 1, py + j));
						const double dv = y.at(qx, qy) - lowSTile(gbHalf, qx, qy, loX, loY, applyLa);
						e += dv * dv;
					}
				e /= 9.0;
				const double eErr = EnergyErr(e, budDApply, 9.0);
				const int bx = (std::max)(0, (std::min)(bw - 1, (std::max)(px - ax0, 0) / B));
				const int by = (std::max)(0, (std::min)(bh - 1, (std::max)(py - ay0, 0) / B));
				const size_t bi = static_cast<size_t>(by) * static_cast<size_t>(bw) + static_cast<size_t>(bx);
				const double fStore = u6.compact ? unormTol + kU : kU;
				const double fLo = (std::max)(0.0, fOf(nHi[bi], (std::max)(0.0, e - eErr)) - 4.0 * kU);
				const double fHi = (std::min)(1.0, fOf(nLo[bi], e + eErr) + 4.0 * kU);
				note("f", fbKind, isBar, t6.f, t5.f, fLo - fStore, fHi + fStore, px, py);

				const double b0 = lowSTile(gbHalf, px, py, loX, loY, applyLa);
				const double baseStore = u6.compact ? unormTol / kCodeUnit + 2.0 * kU * std::fabs(b0) : kU * std::fabs(b0);
				note("base", fbKind, isBar, t6.base, t5.base, b0 - bud.base - baseStore, b0 + bud.base + baseStore, px, py);

				const double yv = active.at(clx, cly);
				const double g1v = g1Full.at(px, py);
				auto sInterval = [&](double d, double dErr, double& lo, double& hi) {
					const double c[4] = { fLo * (d - dErr), fLo * (d + dErr), fHi * (d - dErr), fHi * (d + dErr) };
					lo = (std::min)((std::min)(c[0], c[1]), (std::min)(c[2], c[3]));
					hi = (std::max)((std::max)(c[0], c[1]), (std::max)(c[2], c[3]));
					const double mag = (std::max)(std::fabs(lo), std::fabs(hi));
					const double store = u6.compact ? Fp16StoreTol(mag) + kU * mag : kU * mag;
					lo -= kU * mag + store;
					hi += kU * mag + store;
				};
				double lo = 0.0, hi = 0.0;
				sInterval(yv - g1v, bud.d1, lo, hi);
				note("s1", 0, isBar, t6.s1, t5.s1, lo, hi, px, py);
				sInterval(g1v - b0, bud.d2, lo, hi);
				note("s2", 0, isBar, t6.s2, t5.s2, lo, hi, px, py);
			}
		return res;
	}

	inline CrossKernelBoundResult CompareCrossKernelV6V5Hw(const Plane& y, double scale, int B, const GrainSplit::Params& p,
		const Product& u6, const Product& u5)
	{
		return CompareCrossKernelV6V5Hw(y, scale, B, p, 0, 0, y.w, y.h, false, u6, u5);
	}
}

// P-GRAIN-FASTPATH (tests): the helpers GrainSplitFastPathTimingTests.cpp reuses (GrainSplitV3GpuShared.h), thin wrappers so
// the derived budget keeps one implementation.
namespace GrainSplitV3GpuShared
{
	GrainSplit::Plane MakePlane(int w, int h, uint32_t seed) { return GrainSplitV3GpuTestsNs::MakePlane(w, h, seed); }
	pl_tex UploadLuma(pl_gpu gpu, const GrainSplit::Plane& y) { return GrainSplitV3GpuTestsNs::UploadLuma(gpu, y); }
	std::vector<float> DownloadRGBA(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
	{
		return GrainSplitV3GpuTestsNs::DownloadRGBA(gpu, dispatch, tex);
	}

	BoundCheck CheckAgainstCpuLaw(const GrainSplit::Plane& y, double scale, int B, const GrainSplit::Params& p, bool compact,
		const std::vector<float>& a, const std::vector<float>& b, const std::vector<float>& blocks)
	{
		static_assert(kFixtureCodeUnit == GrainSplitV3GpuTestsNs::kCodeUnit, "one fixture code unit");
		GrainSplitV3GpuTestsNs::Product g;
		g.ok = true;
		g.compact = compact;
		g.w = y.w;
		g.h = y.h;
		g.a = a;
		g.b = b;
		g.blocks = blocks;
		const GrainSplitV3GpuTestsNs::V3BoundResult r = GrainSplitV3GpuTestsNs::CheckV3Bound(y, scale, B, p, g);
		BoundCheck c;
		c.precondition = r.precondition;
		c.preconditionMiss = r.preconditionMiss;
		c.checked = r.checked;
		c.violations = r.violations;
		c.firstViolation = r.firstViolation;
		c.worstRatio = r.worstRatio;
		return c;
	}
}

// P-REPAIR B2 (prepair-b2-spec.md s4, R-B2-a / R-B2-d / R-B2-f): the crop split's block lattice is anchored at the rect origin.
// Picture law: content in picture-relative (u, v) whose grain amplitude is set per 16-px block of the PICTURE by an integer hash
// class (neighbouring blocks differ in N by far more than 2x), so a one-block or sub-block misindex is visible; bars carry a strong
// relative-hashed checker so leakage is visible. No expected value is hard-coded: every comparison is GPU vs GPU (another origin)
// or GPU vs the CPU law on the cut-out.
namespace GrainSplitB2Ns
{
	using namespace GrainSplitV3GpuTestsNs;
	namespace G = GrainSplit::Gpu;

	inline uint32_t Hash(int x, int y, uint32_t seed)
	{
		uint32_t h = seed * 0x9E3779B9u ^ static_cast<uint32_t>(x + 4096) * 0x85EBCA6Bu ^ static_cast<uint32_t>(y + 4096) * 0xC2B2AE35u;
		h ^= h >> 16; h *= 0x7FEB352Du; h ^= h >> 15; h *= 0x846CA68Bu; h ^= h >> 16;
		return h;
	}

	// Integer codes at picture-relative (u, v): inside the picture a ramp + light texture + hashed grain whose amplitude is
	// {2, 6, 18} codes by 16-px picture block class (bx + 2 by) % 3; outside (bars) a strong 4-px checker with hashed jitter.
	inline double PictureCode(int u, int v, int pw, int ph, bool chroma, uint32_t seed)
	{
		const bool inside = u >= 0 && u < pw && v >= 0 && v < ph;
		if (!inside)
		{
			const bool on = ((((u + 4096) >> 2) ^ ((v + 4096) >> 2)) & 1) != 0;
			const int jitter = static_cast<int>(Hash(u, v, seed ^ 0xBA5u) % 5u) - 2;
			return chroma ? (on ? 960.0 : 64.0) + jitter : (on ? 1000.0 : 8.0) + jitter;
		}
		// Monotonic per-block-column grain amplitude staircase spanning > 2 * neighbourhood + 1 = 5 blocks with a
		// matched luma ramp (keeps every 5x5 NMIN window and NLF bin distinct so >= 25% of adjacent blocks differ in N by >= 2x,
		// while staying unclipped across [0, 1023] at every picture height including 4K letterbox).
		static const int kAmp[8] = { 1, 2, 4, 7, 12, 20, 34, 56 };
		const int amp = kAmp[(std::min)(u / 16, 7)];
		const int noise = static_cast<int>(Hash(u, v, seed) % static_cast<uint32_t>(2 * amp + 1)) - amp;
		const double texture = std::round(2.0 * std::sin(2.0 * kPi * u / 7.0) * std::cos(2.0 * kPi * v / 5.0));
		const double ramp = chroma ? 512.0 + std::floor((u - (v % 128)) / 4.0)
			: 144.0 + std::floor(2.75 * u) + std::round(3.0 * std::sin(2.0 * kPi * v / 48.0));
		return (std::min)(1023.0, (std::max)(0.0, ramp + texture + noise));
	}

	// The picture placed at plane origin (ox, oy) in a W x H plane (the bars absorb the rest).
	inline Plane Placed(int W, int H, int ox, int oy, int pw, int ph, bool chroma, uint32_t seed)
	{
		Plane p(W, H);
		for (int y = 0; y < H; ++y)
			for (int x = 0; x < W; ++x)
				p.at(x, y) = PictureCode(x - ox, y - oy, pw, ph, chroma, seed);
		return p;
	}

	// The picture alone (the rect as its own plane), optionally starting `skipRows` picture rows down.
	inline Plane CutOut(int pw, int ph, bool chroma, uint32_t seed, int skipRows = 0)
	{
		Plane p(pw, ph - skipRows);
		for (int v = 0; v < p.h; ++v)
			for (int u = 0; u < pw; ++u)
				p.at(u, v) = PictureCode(u, v + skipRows, pw, ph, chroma, seed);
		return p;
	}

	// RG16: channel 0 = Cb, channel 1 = Cr.
	inline pl_tex UploadPair(pl_gpu gpu, const Plane& cb, const Plane& cr)
	{
		std::vector<uint16_t> data(cb.v.size() * 2);
		for (size_t i = 0; i < cb.v.size(); ++i)
		{
			data[i * 2] = static_cast<uint16_t>(std::lround(cb.v[i] * 64.0));
			data[i * 2 + 1] = static_cast<uint16_t>(std::lround(cr.v[i] * 64.0));
		}
		pl_tex_params p{};
		p.w = cb.w; p.h = cb.h; p.format = pl_find_named_fmt(gpu, "rg16"); p.sampleable = true; p.initial_data = data.data();
		return pl_tex_create(gpu, &p);
	}

	struct Out
	{
		int w = 0, h = 0, bw = 0, bh = 0, blkStride = 0;
		bool compact = false;
		std::vector<float> a, b, blocks;
		int lowW = 0, lowH = 0;      // Frame::low (half-res (Gb, G6) in codes; Options::keepLow), downloaded as rgba
		std::vector<float> low;
		const float* Low(int qx, int qy) const { return &low[(static_cast<size_t>(qy) * lowW + qx) * 4]; }
		float Block(int i, int j, int c) const { return blocks[(static_cast<size_t>(j) * blkStride + i) * 4 + c]; }
		Texel At(int x, int y) const
		{
			const size_t i = static_cast<size_t>(y) * w + x;
			if (!compact) return { a[i * 4], a[i * 4 + 1], a[i * 4 + 2], a[i * 4 + 3] };
			return { a[i * 4], a[i * 4 + 1], b[i * 4], b[i * 4 + 1] / kCodeUnit };
		}
	};
	struct Result
	{
		bool ok = false;
		std::string error;
		int n = 0;
		Out out[2];
		G::StatsPath statsPath = G::StatsPath::None;   // Splitter::LastStatsPath(), read before Release
	};

	inline Out Grab(GpuDevice& dev, const G::Frame& f)
	{
		Out o;
		o.w = f.w; o.h = f.h; o.bw = f.bw; o.bh = f.bh;
		o.compact = G::Compact(&f);
		o.blkStride = f.blocks ? f.blocks->params.w : 0;
		o.a = DownloadRGBA(dev.Gpu(), dev.dispatch, f.split);
		if (o.compact) o.b = DownloadRGBA(dev.Gpu(), dev.dispatch, f.splitB);
		o.blocks = DownloadRGBA(dev.Gpu(), dev.dispatch, f.blocks);
		if (f.low)
		{
			o.lowW = f.low->params.w;
			o.lowH = f.low->params.h;
			o.low = DownloadRGBA(dev.Gpu(), dev.dispatch, f.low);
		}
		return o;
	}

	// One private-Splitter run: Compute on component 0, or (pair) ComputePair on an RG16 CbCr plane.
	inline Result RunRect(GpuDevice& dev, pl_tex tex, int B, double scale, const G::Options& o, bool pair)
	{
		Result r;
		G::Splitter s;
		SplitterGuard sGuard(dev.Gpu(), &s);
		if (pair)
		{
			G::Frame cb, cr;
			r.ok = s.ComputePair(dev.Gpu(), dev.dispatch, tex, kCodeUnit, scale, B, GrainSplit::Params(), o, cb, cr);
			if (r.ok) { r.out[0] = Grab(dev, cb); r.out[1] = Grab(dev, cr); r.n = 2; }
		}
		else
		{
			r.ok = s.Compute(dev.Gpu(), dev.dispatch, tex, 0, kCodeUnit, scale, B, GrainSplit::Params(), o);
			if (r.ok) { r.out[0] = Grab(dev, s.Out()); r.n = 1; }
		}
		r.error = s.LastError();
		r.statsPath = s.LastStatsPath();
		return r;
	}

	inline G::Options RectOptions(Storage storage, bool unit6, bool chroma, int x0, int y0, int x1, int y1)
	{
		G::Options o;
		o.storage = storage;
		o.unit6SingleG1 = unit6;
		o.isChroma = chroma;
		o.activeX0 = x0; o.activeY0 = y0; o.activeX1 = x1; o.activeY1 = y1;
		return o;
	}

	struct Diff
	{
		size_t blockDiff = 0, blocks = 0, inDiff = 0, in = 0, barDiff = 0, bar = 0;
	};

	// Run A (picture at (ax, ay)) against run R (picture at (rx, ry)): every block (i, j) and every texel at the same
	// picture-relative pixel present in both planes (picture and bars), bit for bit.
	inline Diff CompareShifted(const Out& A, int ax, int ay, const Out& R, int rx, int ry, int pw, int ph)
	{
		Diff d;
		for (int j = 0; j < (std::min)(A.bh, R.bh); ++j)
			for (int i = 0; i < (std::min)(A.bw, R.bw); ++i)
			{
				++d.blocks;
				for (int c = 0; c < 4; ++c)
					if (std::memcmp(&A.blocks[(static_cast<size_t>(j) * A.blkStride + i) * 4 + c],
						&R.blocks[(static_cast<size_t>(j) * R.blkStride + i) * 4 + c], sizeof(float)) != 0) { ++d.blockDiff; break; }
			}
		for (int y = 0; y < A.h; ++y)
		{
			const int v = y - ay, yr = v + ry;
			if (yr < 0 || yr >= R.h) continue;
			for (int x = 0; x < A.w; ++x)
			{
				const int u = x - ax, xr = u + rx;
				if (xr < 0 || xr >= R.w) continue;
				const size_t ia = (static_cast<size_t>(y) * A.w + x) * 4, ir = (static_cast<size_t>(yr) * R.w + xr) * 4;
				bool diff = std::memcmp(&A.a[ia], &R.a[ir], 4 * sizeof(float)) != 0;
				if (!diff && A.compact) diff = std::memcmp(&A.b[ia], &R.b[ir], 4 * sizeof(float)) != 0;
				const bool inside = u >= 0 && u < pw && v >= 0 && v < ph;
				if (inside) { ++d.in; if (diff) ++d.inDiff; }
				else { ++d.bar; if (diff) ++d.barDiff; }
			}
		}
		return d;
	}

	// The rect [x0, x0 + pw) x [y0, y0 + ph) of a crop run as a whole-plane Product (texels re-indexed to the cut-out, blocks
	// repacked to row stride bw), so CheckV3Bound holds it to the CPU law on the cut-out (even origins only, as R-B2-d).
	inline Product CutOutProduct(const Out& o, int x0, int y0, int pw, int ph)
	{
		Product g;
		g.ok = true;
		g.compact = o.compact;
		g.w = pw;
		g.h = ph;
		g.bw = o.bw;
		g.bh = o.bh;
		g.a.resize(static_cast<size_t>(pw) * ph * 4);
		if (o.compact) g.b.resize(g.a.size());
		for (int v = 0; v < ph; ++v)
			for (int u = 0; u < pw; ++u)
			{
				const size_t src = (static_cast<size_t>(y0 + v) * o.w + (x0 + u)) * 4, dst = (static_cast<size_t>(v) * pw + u) * 4;
				std::memcpy(&g.a[dst], &o.a[src], 4 * sizeof(float));
				if (o.compact) std::memcpy(&g.b[dst], &o.b[src], 4 * sizeof(float));
			}
		g.blocks.resize(static_cast<size_t>(o.bw) * o.bh * 4);
		for (int j = 0; j < o.bh; ++j)
			std::memcpy(&g.blocks[static_cast<size_t>(j) * o.bw * 4], &o.blocks[static_cast<size_t>(j) * o.blkStride * 4],
				static_cast<size_t>(o.bw) * 4 * sizeof(float));
		return g;
	}

	struct Mode { Storage storage; bool unit6; bool pair; const char* name; };
	const Mode kModes[] = {
		{ Storage::Full, false, false, "Full" },
		{ Storage::Compact, false, false, "Compact" },
		{ Storage::Full, true, false, "Full unit6" },
		{ Storage::Compact, true, false, "Compact unit6" },
		{ Storage::Full, false, true, "pair (CbCr)" },
	};
}

TEST_CLASS(GrainSplitV3GpuTests)
{
	using GpuDevice = GrainSplitV3GpuTestsNs::GpuDevice;

public:
	// (a) the GPU kernel against the CPU v3 law: planes, block edges and layouts.
	TEST_METHOD(V3GpuMatchesCpuReference)
	{
		using namespace GrainSplitV3GpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int sizes[3][2] = { { 257, 143 }, { 320, 180 }, { 251, 139 } };
		const int edges[5] = { 8, 9, 16, 17, 32 };
		for (int si = 0; si < 3; ++si)
			for (int bi = 0; bi < 5; ++bi)
			{
				const int w = sizes[si][0], h = sizes[si][1], B = edges[bi];
				const double scale = B / 16.0;
				const Plane y = MakePlane(w, h, 101u + static_cast<uint32_t>(si * 5 + bi));
				const GrainSplit::Split ref = GrainSplit::Compute(y, scale, B);
				TexGuard texGuard(gpu, UploadLuma(gpu, y));
				pl_tex tex = texGuard.tex;
				Assert::IsNotNull(tex, L"upload");
				for (int st = 0; st < 2; ++st)
				{
					const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
					const Product p = Run(dev, tex, B, scale, storage);
					Assert::IsTrue(p.ok, Wide(p.error).c_str());
					Assert::IsTrue(!p.a.empty() && !p.blocks.empty() && (storage == Storage::Full || !p.b.empty()), L"downloaded");
					Assert::AreEqual(ref.bw, p.bw, L"block grid width");
					Assert::AreEqual(ref.bh, p.bh, L"block grid height");
					double worstS = 0, worstSrel = 0, worstBase = 0, worstF = 0;
					for (int py = 0; py < h; ++py)
						for (int px = 0; px < w; ++px)
						{
							const size_t i = static_cast<size_t>(py) * w + px;
							const Texel t = Decode(p, i);
							// fp16 keeps 11 significant bits (Compact): absolute up to |s| = 64 codes, relative above (the bound of
							// GrainSplitCompactGpuTests; opus gate SHOULD 1 - an absolute 0.05 fails from 128 codes on).
							const double r1 = ref.s1.at(px, py), r2 = ref.s2.at(px, py);
							const double e1 = std::fabs(t.s1 - r1), e2 = std::fabs(t.s2 - r2);
							if (std::fabs(r1) <= 64.0) worstS = (std::max)(worstS, e1); else worstSrel = (std::max)(worstSrel, e1 / std::fabs(r1));
							if (std::fabs(r2) <= 64.0) worstS = (std::max)(worstS, e2); else worstSrel = (std::max)(worstSrel, e2 / std::fabs(r2));
							worstBase = (std::max)(worstBase, std::fabs(t.base - ref.base.at(px, py)));
							worstF = (std::max)(worstF, std::fabs(t.f - ref.f.at(px, py)));
						}
					double worstN = 0, worstE3 = 0, worstE1 = 0, worstE2 = 0;
					for (size_t i = 0; i < static_cast<size_t>(ref.bw) * ref.bh; ++i)
					{
						worstN = (std::max)(worstN, Rel(p.blocks[i * 4], ref.N[i]));
						worstE3 = (std::max)(worstE3, Rel(p.blocks[i * 4 + 1], ref.e3[i]));
						if (storage == Storage::Compact)
						{
							worstE1 = (std::max)(worstE1, Rel(p.blocks[i * 4 + 2], ref.e1[i]));
							worstE2 = (std::max)(worstE2, Rel(p.blocks[i * 4 + 3], ref.e2[i]));
						}
					}
					char head[160];
					std::snprintf(head, sizeof head, "v3 GPU %s vs CPU %dx%d B %d scale %.3f", GrainSplit::Token(storage), w, h, B, scale);
					Logger::WriteMessage(head);
					LogF("  max |s1,s2| err %.5f codes (|s| <= 64), rel %.2e (|s| > 64), |base| err %.5f codes, |f| err %.6f", worstS, worstSrel, worstBase, worstF);
					LogF("  block rel err: N %.2e, e3 %.2e, e1 %.2e, e2 %.2e (floor %.0e codes^2)", worstN, worstE3, worstE1, worstE2, kRelFloor);
					const std::wstring tag = Wide(head);
					Assert::IsTrue(worstS <= 0.05, (tag + L": |s1|,|s2| error within 0.05 code for |s| <= 64").c_str());
					Assert::IsTrue(worstSrel <= 1.0 / 1024.0, (tag + L": |s1|,|s2| relative error within 2^-10 above 64 codes").c_str());
					Assert::IsTrue(worstBase <= 0.05, (tag + L": max |base| error within 0.05 code").c_str());
					Assert::IsTrue(worstF <= 1.0 / 255.0, (tag + L": max |f| error within 1/255").c_str());
					Assert::IsTrue(worstN <= 1e-3, (tag + L": N relative error within 1e-3").c_str());
					Assert::IsTrue(worstE3 <= 1e-3, (tag + L": e3 relative error within 1e-3").c_str());
					if (storage == Storage::Compact)
					{
						Assert::IsTrue(worstE1 <= 1e-3, (tag + L": e1 relative error within 1e-3").c_str());
						Assert::IsTrue(worstE2 <= 1e-3, (tag + L": e2 relative error within 1e-3").c_str());
					}
				}
			}
	}

	// (a2) component 1 of an RG16 texture (plane in channel 1, noise in channel 0) equals component 0 of an R16 texture of the plane.
	TEST_METHOD(V3ComponentOneEqualsComponentZero)
	{
		using namespace GrainSplitV3GpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int cases[3][3] = { { 320, 180, 16 }, { 251, 139, 9 }, { 257, 143, 32 } };
		for (const auto& cs : cases)
		{
			const int w = cs[0], h = cs[1], B = cs[2];
			const Plane y = MakePlane(w, h, 401u + static_cast<uint32_t>(B));
			TexGuard rgGuard(gpu, UploadLumaInChannel1(gpu, y));
			TexGuard rGuard(gpu, UploadLuma(gpu, y));
			pl_tex rg = rgGuard.tex, r = rGuard.tex;
			Assert::IsNotNull(rg, L"rg16 upload");
			Assert::IsNotNull(r, L"r16 upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Product a = Run(dev, rg, B, B / 16.0, storage, false, 1);
				const Product b = Run(dev, r, B, B / 16.0, storage, false, 0);
				Assert::IsTrue(a.ok, Wide(a.error).c_str());
				Assert::IsTrue(b.ok, Wide(b.error).c_str());
				Assert::IsTrue(!a.a.empty() && !a.blocks.empty(), L"downloaded");
				const bool same = SameBits(a.a, b.a) && SameBits(a.b, b.b) && SameBits(a.blocks, b.blocks);
				LogF("v3 component 1 (RG16) vs component 0 (R16) %.0fx%.0f B %.0f: %.0f (0 = bit-identical)", w, h, B, same ? 0.0 : 1.0);
				Assert::IsTrue(same, L"component 1 of RG16 is bit-identical to component 0 of R16 (split and blocks)");
			}
		}
	}

	// (b) two runs on the same plane give a bit-identical product and blocks.
	TEST_METHOD(V3GpuIsDeterministic)
	{
		using namespace GrainSplitV3GpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int cases[3][3] = { { 320, 180, 16 }, { 257, 143, 8 }, { 257, 143, 32 } };
		for (const auto& cs : cases)
		{
			const int w = cs[0], h = cs[1], B = cs[2];
			const Plane y = MakePlane(w, h, 211u + static_cast<uint32_t>(B));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Product p1 = Run(dev, tex, B, B / 16.0, storage);
				const Product p2 = Run(dev, tex, B, B / 16.0, storage);
				Assert::IsTrue(p1.ok && p2.ok, Wide(p1.error + p2.error).c_str());
				Assert::IsTrue(!p1.a.empty() && !p1.blocks.empty(), L"downloaded");
				const bool same = SameBits(p1.a, p2.a) && SameBits(p1.b, p2.b) && SameBits(p1.blocks, p2.blocks);
				LogF("v3 GPU determinism %.0fx%.0f B %.0f: %.0f (0 = bit-identical)", w, h, B, same ? 0.0 : 1.0);
				Assert::IsTrue(same, L"two runs are bit-identical (split and blocks)");
			}
		}
	}

	// (c) Step(0..6) with the same arguments records exactly Compute's dispatches: bit-identical output.
	TEST_METHOD(V3StepLoopEqualsCompute)
	{
		using namespace GrainSplitV3GpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		Assert::AreEqual(static_cast<uint32_t>(7), GrainSplit::Gpu::Splitter::StepCount(), L"seven steps (unit 5)");
		const int cases[3][3] = { { 320, 180, 16 }, { 257, 143, 8 }, { 257, 143, 32 } };
		for (const auto& cs : cases)
		{
			const int w = cs[0], h = cs[1], B = cs[2];
			const Plane y = MakePlane(w, h, 307u + static_cast<uint32_t>(B));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Product whole = Run(dev, tex, B, B / 16.0, storage, false);
				const Product steps = Run(dev, tex, B, B / 16.0, storage, true);
				Assert::IsTrue(whole.ok, Wide(whole.error).c_str());
				Assert::IsTrue(steps.ok, Wide(steps.error).c_str());
				Assert::IsTrue(!whole.a.empty() && !whole.blocks.empty(), L"downloaded");
				const bool same = SameBits(whole.a, steps.a) && SameBits(whole.b, steps.b) && SameBits(whole.blocks, steps.blocks);
				LogF("v3 step loop %.0fx%.0f B %.0f: %.0f (0 = bit-identical to Compute)", w, h, B, same ? 0.0 : 1.0);
				Assert::IsTrue(same, L"Step(0..6) is bit-identical to Compute");
			}
		}
	}

	// P6-GRAIN-TESTS item 3 (FP M-12, sweep S03 N12): THE one pin of GrainSplit::Gpu::FullShaderFingerprint(), kept only
	// together with an independent check in this same test that the pinned pass text computes the CPU law.
	//   Pin history: 0x41cef8707edf809d (v2) -> 0x8949becef0aab5c9 (v3) -> 0x7fe213d86466cc12 (v4 LEVEL/NLF/depth)
	//   -> 0xf33e0215cda77a66 (v5 STATS/REDUCE) -> 0x25867c1fa10f515b (GS-155 NaN/+Inf guard) -> 0xc36376ebb10388d7 (19d10c929)
	//   -> 0xf87972fcfd6ff22c (432818710 + 3ad95bc94) -> 0xb91bc301c48fd99f: pin source commit 1c55a58a3 (test re-pin, after
	//   dc96a08ae 0xb91b and c53234157 0x13cb), pass text of production commit 09c12c40a (Wave P3 32x32 STATS / APPLY kernels; owner-approved 2026-12-03)
	//   -> 0xcd4e101fb33022dc (P-GRAIN-FASTPATH): the 4c5091603 pass text with the single STATS32_HEADER line
	//   "shared float s_y[AP * AP];" replaced by "shared float s_y[SY_N];" (s_y sized max(AP^2, 2048) by the host, so the Unit-5
	//   32x32 STATS also runs at the lane pairing B 32 / scale 2). Computed offline: a script reads the raw strings
	//   R"GLSL(...)GLSL" of GrainSplitGpu.cpp at 4c5091603 by name, FNV-1a 64 over the 18 constants in FullShaderFingerprint()'s
	//   order with '\r' skipped; on the unchanged text it reproduces 0xb91bc301c48fd99f (the script's control), then the one
	//   line is replaced in STATS32_HEADER only (STATS_HEADER keeps its own s_y[AP * AP]).
	//   -> 0xb711aaf290641f78 (bb3806055 + deb404eda): REDUCE_BODY expanded the floatBitsToUint NaN/Inf check from s.x only
	//   to all four channels (bb3806055), and deb404eda split the bitwise OR into separate per-component
	//   (floatBitsToUint(s.*) & 0x7f800000u) == 0x7f800000u checks in both REDUCE_BODY and gs_reduce_part. FNV-1a 64
	//   verified offline over the 18 GLSL constants in FullShaderFingerprint()'s order with '\r' skipped (reproduces
	//   0xcd4e101fb33022dc on ceb2bf2a6 and 0xb711aaf290641f78 on HEAD).
	//   Backing check (this test): the GPU product of the pinned text against GrainSplit::Compute (the untouched CPU law, doubles)
	//   at the derived FP32 budget of CheckV3Bound, Full and Compact, block edges 16 / 17 / 32 at their lane scale and B = 32 at
	//   scale 2.5. With the s_y sizing, B = 32 runs the Unit-5 32x32 STATS at scale 2 (the lane pairing, r1 = 6) and at scale 2.5
	//   (r1 = 8) alike (ExpectedStatsPath; asserted per run below).
	//   Negative controls: the same kernel run with kappa x 1.05 and with sigmaFine x 1.05 must violate the same budget.
	// A re-pin needs this check green in the same change. The duplicate pins in GrainNodeTests, WaveP3GpuParityTests and
	// LaneGpuGrainKernelWarpTests had no in-test check and were removed in favour of this one.
	BEGIN_TEST_METHOD_ATTRIBUTE(V3PinnedPassTextMatchesCpuLawWithinDerivedFp32Bound)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V3PinnedPassTextMatchesCpuLawWithinDerivedFp32Bound)
	{
		using namespace GrainSplitV3GpuTestsNs;
		constexpr uint64_t kPinned = 0xb711aaf290641f78ull;
		Assert::IsTrue(GrainSplit::Gpu::FullShaderFingerprint() == kPinned, L"Full pass GLSL fingerprint (see the pin history above)");

		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int w = 257, h = 143;
		struct Case { int B; double scale; };
		const Case cases[] = { { 16, 1.0 }, { 17, 17.0 / 16.0 }, { 32, 2.0 }, { 32, 2.5 } };
		const GrainSplit::Params nominal;
		for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci)
		{
			const Case& cs = cases[ci];
			const Plane y = MakePlane(w, h, 1501u + static_cast<uint32_t>(ci));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				char head[160];
				std::snprintf(head, sizeof head, "pinned text vs CPU law %s %dx%d B %d scale %.4f", GrainSplit::Token(storage), w, h, cs.B, cs.scale);
				const std::wstring tag = Wide(head);
				const Product p = Run(dev, tex, cs.B, cs.scale, storage);
				Assert::IsTrue(p.ok, Wide(p.error).c_str());
				Assert::IsTrue(!p.a.empty() && !p.blocks.empty() && (storage == Storage::Full || !p.b.empty()), L"downloaded");
				Assert::AreEqual(PathCode(ExpectedStatsPath(cs.B, cs.scale, nominal, false)), PathCode(p.statsPath),
					(tag + L": STATS path of the checked pass text").c_str());
				const V3BoundResult r = CheckV3Bound(y, cs.scale, cs.B, nominal, p);
				Logger::WriteMessage(head);
				LogF("  checked %.0f values, violations %.0f, worst |gpu - centre| / half-width %.4f", static_cast<double>(r.checked),
					static_cast<double>(r.violations), r.worstRatio);
				if (!r.firstViolation.empty())
					Logger::WriteMessage(("  first violation: " + r.firstViolation).c_str());
				Assert::IsTrue(r.precondition, (tag + L": fixture precondition: " + Wide(r.preconditionMiss)).c_str());
				Assert::IsTrue(r.checked > 0u, (tag + L": nothing checked").c_str());
				Assert::AreEqual(static_cast<size_t>(0), r.violations, (tag + L": within the derived FP32 budget; first: " + Wide(r.firstViolation)).c_str());

				// Negative controls through production: the kernel with a perturbed law against the nominal CPU law.
				GrainSplit::Params badKappa = nominal;
				badKappa.kappa *= 1.05;
				GrainSplit::Params badSigma = nominal;
				badSigma.sigmaFine *= 1.05;
				const GrainSplit::Params* bads[2] = { &badKappa, &badSigma };
				const wchar_t* badNames[2] = { L"kappa x 1.05", L"sigmaFine x 1.05" };
				for (int k = 0; k < 2; ++k)
				{
					const Product bad = Run(dev, tex, cs.B, cs.scale, storage, false, 0, *bads[k]);
					Assert::IsTrue(bad.ok, Wide(bad.error).c_str());
					const V3BoundResult rb = CheckV3Bound(y, cs.scale, cs.B, nominal, bad);
					LogF("  negative control %.0f: violations %.0f", static_cast<double>(k), static_cast<double>(rb.violations));
					Assert::IsTrue(rb.precondition && rb.violations > 0u,
						(tag + L": negative control " + badNames[k] + L" must violate the budget").c_str());
				}
			}
		}
	}

	// (e) unit 5 against unit 4 (condition a): the chunked STATS + REDUCE leave every live block edge
	// bit-identical. The pins are the FNV-1a 64 of (product, blocks) the unit-4 kernel (one workgroup per block) wrote for
	// these planes on the WARP device, recorded at r2/job1-base f61d18823 with this test before the restructure.
	// P6-GRAIN-TESTS item 2 (FP M-13): the claim is WARP-only. P-GRAIN-FASTPATH: it now covers BOTH Unit-5 STATS variants, the
	// variant of every pinned case asserted per run through Splitter::LastStatsPath() against ExpectedStatsPath: B 8 / 16 / 64
	// run Chunked (not 32), and the B 32 cases at their lane scale 2 (3840x2160 and 257x143; r1 = 6, ap32 = 44, s_y sized
	// max(44^2, 2048), 20808 B of groupshared memory) run the 32x32 STATS (Whole32). The unit-4 pins are UNCHANGED: Whole32
	// hitting them is the 0-ULP WARP proof that the fast path is picture-identical to unit 4 (its claimed summation order).
	// An extra case, 257x143 B 32 at scale 2.5 (r1 = 8, ap32 = 48, 22344 B), is asserted Whole32 and checked against the CPU law
	// at the derived FP32 budget (CheckV3Bound): there is no unit-4 pin for it. Hardware: see V5V6HardwareParityWithinDerivedFp32Bound.
	TEST_METHOD(V5ChunkedStatsEqualsUnit4)
	{
		using namespace GrainSplitV3GpuTestsNs;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const bool warp = dev.name.find("WARP") != std::string::npos || dev.name.find("Basic Render") != std::string::npos;
		struct Case { int w, h, B; uint64_t full, compact; };
		const Case cases[] = {
			{ 1280, 720, 8, 0x308ec19d2183c7b1ull, 0xefe7a232b85c1a98ull },
			{ 1920, 1080, 16, 0xcfa64dbed42d3583ull, 0x485bcd46682e3108ull },
			{ 3840, 2160, 32, 0xe212f34b353d3b06ull, 0x3337c8b02768ad22ull },   // post GS-155 (6bfb1d462): 4K flat-clipped bin-7 blocks excluded
			{ 1031, 587, 64, 0xdceedb61daa8de8dull, 0x18b58ec0492b7f28ull },
			{ 257, 143, 32, 0xbb99a79cc34ce9d6ull, 0x13a4b5dae2aa48b5ull },
		};
		auto fnv = [](uint64_t h, const std::vector<float>& v) {
			const unsigned char* b = reinterpret_cast<const unsigned char*>(v.data());
			for (size_t i = 0; i < v.size() * sizeof(float); ++i) { h ^= b[i]; h *= 1099511628211ull; }
			return h;
		};
		bool all = true;
		const GrainSplit::Params nominalLaw;
		int whole32Runs = 0;
		for (const Case& cs : cases)
		{
			const Plane y = MakePlane(cs.w, cs.h, 401u + static_cast<uint32_t>(cs.B));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Product p = Run(dev, tex, cs.B, cs.B / 16.0, storage, false);
				Assert::IsTrue(p.ok, Wide(p.error).c_str());
				Assert::AreEqual(PathCode(ExpectedStatsPath(cs.B, cs.B / 16.0, nominalLaw, false)), PathCode(p.statsPath),
					L"every pinned unit-4 case runs the STATS variant its gate selects (B 32 at the lane scale 2: Whole32)");
				whole32Runs += p.statsPath == GrainSplit::Gpu::StatsPath::Whole32 ? 1 : 0;
				const uint64_t h = fnv(fnv(fnv(14695981039346656037ull, p.a), p.b), p.blocks);
				const uint64_t pin = st == 0 ? cs.full : cs.compact;
				if (warp)
				{
					char line[256];
					std::snprintf(line, sizeof line, "v5 vs unit 4 %dx%d B %d %s: hash 0x%016llx pin 0x%016llx (WARP pinned)", cs.w, cs.h, cs.B,
						st == 0 ? "full" : "compact", static_cast<unsigned long long>(h), static_cast<unsigned long long>(pin));
					Logger::WriteMessage(line);
					if (h != pin) all = false;
				}
				else
				{
					// SR-S14: on hardware assert run-to-run bit-identical determinism (WARP stays the pinned reference).
					const Product p2 = Run(dev, tex, cs.B, cs.B / 16.0, storage, false);
					Assert::IsTrue(p2.ok, Wide(p2.error).c_str());
					const uint64_t h2 = fnv(fnv(fnv(14695981039346656037ull, p2.a), p2.b), p2.blocks);
					char line[256];
					std::snprintf(line, sizeof line, "v5 hw determinism %dx%d B %d %s: run1 0x%016llx run2 0x%016llx (WARP pin 0x%016llx)", cs.w, cs.h, cs.B,
						st == 0 ? "full" : "compact", static_cast<unsigned long long>(h), static_cast<unsigned long long>(h2), static_cast<unsigned long long>(pin));
					Logger::WriteMessage(line);
					if (h != h2) all = false;
				}
			}
		}
		Assert::IsTrue(all, L"unit 5 output is bit-identical to the unit-4 output at every live block edge");
		// The pinned set really exercised the 32x32 STATS: the two B 32 cases (3840x2160, 257x143) in both layouts.
		Assert::AreEqual(4, whole32Runs, L"the unit-4 pins covered the 32x32 STATS at the lane pairing (2 cases x 2 layouts)");

		// The 32x32 STATS fast path, on a geometry that provably satisfies its gate (derivation above).
		{
			const int w = 257, h = 143, B = 32;
			const double scale = 2.5;
			const GrainSplit::Params nominal;
			Assert::AreEqual(PathCode(GrainSplit::Gpu::StatsPath::Whole32), PathCode(ExpectedStatsPath(B, scale, nominal, false)),
				L"precondition: B 32 at scale 2.5 satisfies the Unit-5 32x32 STATS gate");
			const Plane y = MakePlane(w, h, 433u);
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Product p = Run(dev, tex, B, scale, storage, false);
				Assert::IsTrue(p.ok, Wide(p.error).c_str());
				Assert::AreEqual(PathCode(GrainSplit::Gpu::StatsPath::Whole32), PathCode(p.statsPath),
					L"B 32 at scale 2.5 must run the 32x32 STATS path");
				const V3BoundResult r = CheckV3Bound(y, scale, B, nominal, p);
				LogF("v5 32x32 STATS layout %.0f (0 full, 1 compact) 257x143 B 32 scale 2.5: checked %.0f, violations %.0f", st == 0 ? 0.0 : 1.0,
					static_cast<double>(r.checked), static_cast<double>(r.violations));
				Assert::IsTrue(r.precondition, Wide("fixture precondition: " + r.preconditionMiss).c_str());
				Assert::AreEqual(static_cast<size_t>(0), r.violations, Wide("32x32 STATS vs CPU law: " + r.firstViolation).c_str());
				// Negative control: the same case forced to the chunked STATS (StatsVariant::ChunkedOnly) runs Chunked, so the path
				// query distinguishes the two (P-GRAIN-FASTPATH: the lane scale 2 is no longer a Chunked case).
				const Product forced = Run(dev, tex, B, scale, storage, false, 0, nominal, false, GrainSplit::Gpu::StatsVariant::ChunkedOnly);
				Assert::IsTrue(forced.ok, Wide(forced.error).c_str());
				Assert::AreEqual(PathCode(GrainSplit::Gpu::StatsPath::Chunked), PathCode(forced.statsPath),
					L"negative control: B 32 at scale 2.5 forced ChunkedOnly runs Chunked, not Whole32");
			}
		}
	}

	// P6-GRAIN-TESTS item 2 (FP M-13, audit-td-grain #8, sweep S03 N3): the hardware twin. The 0-ULP claims (Unit-6 == Unit-5,
	// chunked == unit 4) are proven on WARP only; a hardware driver may contract a * b + c into an FMA, reorder sums or use its
	// own conversions, so 0 ULP is not assumable there. On the hardware adapter (VP_TEST_GPU=hardware; this test FAILS, never
	// skips, without it):
	//   - every run asserts the STATS variant its gate selects (ExpectedStatsPath) and, for Unit-6, the engaged scratch bytes;
	//   - Unit-5 (chunked, and the 32x32 STATS at B 32 / scale 2.5) is held to the CPU law at the derived FP32 budget of
	//     CheckV3Bound. That budget is order- and contraction-independent: an FMA rounds once where mul + add rounds twice, so
	//     every per-operation term (k + 2) u M already covers it. The unit-4 kernel no longer exists, so on hardware the CPU law
	//     stands in for it (the WARP pins of V5ChunkedStatsEqualsUnit4 stay the unit-4 reference);
	//   - Unit-6 is held to the same budget, so |Unit-6 - Unit-5| <= the width of that interval per value (both lie in it): the
	//     derived FP32-contraction bound of the Unit-6 vs Unit-5 comparison. The bit-differing value count is logged.
	//   - P-GRAIN-FASTPATH: the lane pairing at 4K (3840x2160, B 32, scale 2) runs the Unit-5 32x32 STATS (Whole32). Wherever
	//     Unit-5 runs Whole32, the same plane is also run forced to the chunked STATS (StatsVariant::ChunkedOnly, the pre-fast-path
	//     kernel) and held to the same budget, so |Whole32 - Chunked| <= the interval width per value; the bit-differing count
	//     between the two is logged.
	// Negative control: the hardware Unit-6 run with kappa x 1.05 must violate the budget.
	BEGIN_TEST_METHOD_ATTRIBUTE(V5V6HardwareParityWithinDerivedFp32Bound)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V5V6HardwareParityWithinDerivedFp32Bound)
	{
		using namespace GrainSplitV3GpuTestsNs;
		Assert::IsTrue(ExtendedRangeGpuProbe::OnHardwareGpu(), L"GpuHardware test: set VP_TEST_GPU=hardware (a WARP run is not this test)");
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo hardware test device");
		pl_gpu gpu = dev.Gpu();
		struct Case { int w, h, B; double scale; };
		const Case cases[] = { { 257, 143, 16, 1.0 }, { 137, 91, 17, 17.0 / 16.0 }, { 257, 143, 32, 2.0 }, { 257, 143, 32, 2.5 },
			{ 3840, 2160, 32, 2.0 } };
		const GrainSplit::Params nominal;
		for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci)
		{
			const Case& cs = cases[ci];
			Plane y;
			bool certified = false;
			const uint32_t baseSeed = 1601u + static_cast<uint32_t>(ci);
			for (uint32_t attempt = 0; attempt < 64u; ++attempt)
			{
				y = MakePlaneNormalized(cs.w, cs.h, baseSeed + attempt * 17u);
				if (VerifyFixtureCertified(y, cs.scale, cs.B, nominal))
				{
					certified = true;
					break;
				}
			}
			Assert::IsTrue(certified, L"V5V6HardwareParityWithinDerivedFp32Bound fixture certified by VerifyFixtureCertified");
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				char head[192];
				std::snprintf(head, sizeof head, "hardware %s %dx%d B %d scale %.4f", GrainSplit::Token(storage), cs.w, cs.h, cs.B, cs.scale);
				const std::wstring tag = Wide(head);
				const Product u5 = Run(dev, tex, cs.B, cs.scale, storage, false, 0, nominal, false);
				const Product u6 = Run(dev, tex, cs.B, cs.scale, storage, false, 0, nominal, true);
				Assert::IsTrue(u5.ok && u6.ok, Wide(u5.error + u6.error).c_str());
				Assert::AreEqual(PathCode(ExpectedStatsPath(cs.B, cs.scale, nominal, false)), PathCode(u5.statsPath), (tag + L": Unit-5 STATS path").c_str());
				Assert::AreEqual(PathCode(ExpectedStatsPath(cs.B, cs.scale, nominal, true)), PathCode(u6.statsPath), (tag + L": Unit-6 STATS path").c_str());
				Assert::AreEqual(static_cast<size_t>(0), u5.unit6Bytes, (tag + L": Unit-5 holds no Unit-6 scratch").c_str());
				Assert::AreEqual(static_cast<size_t>(2) * static_cast<size_t>(cs.w) * static_cast<size_t>(cs.h) * sizeof(float), u6.unit6Bytes,
					(tag + L": Unit-6 engaged (2 R32F planes)").c_str());
				const V3BoundResult r5 = CheckV3Bound(y, cs.scale, cs.B, nominal, u5);
				const V3BoundResult r6 = CheckV3Bound(y, cs.scale, cs.B, nominal, u6);
				size_t bitDiff = 0;
				for (size_t i = 0; i < u5.a.size() && i < u6.a.size(); ++i) bitDiff += std::memcmp(&u5.a[i], &u6.a[i], sizeof(float)) != 0 ? 1u : 0u;
				for (size_t i = 0; i < u5.b.size() && i < u6.b.size(); ++i) bitDiff += std::memcmp(&u5.b[i], &u6.b[i], sizeof(float)) != 0 ? 1u : 0u;
				for (size_t i = 0; i < u5.blocks.size() && i < u6.blocks.size(); ++i)
					bitDiff += std::memcmp(&u5.blocks[i], &u6.blocks[i], sizeof(float)) != 0 ? 1u : 0u;
				Logger::WriteMessage(head);
				LogF("  Unit-5 violations %.0f of %.0f, Unit-6 violations %.0f of %.0f, Unit-6 vs Unit-5 bit-differing values %.0f",
					static_cast<double>(r5.violations), static_cast<double>(r5.checked), static_cast<double>(r6.violations),
					static_cast<double>(r6.checked), static_cast<double>(bitDiff));
				Assert::IsTrue(r5.precondition && r6.precondition, (tag + L": fixture precondition: " + Wide(r5.preconditionMiss)).c_str());
				Assert::AreEqual(static_cast<size_t>(0), r5.violations, (tag + L": Unit-5 vs CPU law; first: " + Wide(r5.firstViolation)).c_str());
				Assert::AreEqual(static_cast<size_t>(0), r6.violations, (tag + L": Unit-6 vs CPU law; first: " + Wide(r6.firstViolation)).c_str());

				if (u5.statsPath == GrainSplit::Gpu::StatsPath::Whole32)
				{
					const Product u5c = Run(dev, tex, cs.B, cs.scale, storage, false, 0, nominal, false, GrainSplit::Gpu::StatsVariant::ChunkedOnly);
					Assert::IsTrue(u5c.ok, Wide(u5c.error).c_str());
					Assert::AreEqual(PathCode(GrainSplit::Gpu::StatsPath::Chunked), PathCode(u5c.statsPath), (tag + L": ChunkedOnly STATS path").c_str());
					const V3BoundResult rc = CheckV3Bound(y, cs.scale, cs.B, nominal, u5c);
					size_t wcDiff = 0;
					for (size_t i = 0; i < u5.a.size() && i < u5c.a.size(); ++i) wcDiff += std::memcmp(&u5.a[i], &u5c.a[i], sizeof(float)) != 0 ? 1u : 0u;
					for (size_t i = 0; i < u5.b.size() && i < u5c.b.size(); ++i) wcDiff += std::memcmp(&u5.b[i], &u5c.b[i], sizeof(float)) != 0 ? 1u : 0u;
					for (size_t i = 0; i < u5.blocks.size() && i < u5c.blocks.size(); ++i)
						wcDiff += std::memcmp(&u5.blocks[i], &u5c.blocks[i], sizeof(float)) != 0 ? 1u : 0u;
					LogF("  Unit-5 ChunkedOnly violations %.0f of %.0f, Whole32 vs Chunked bit-differing values %.0f",
						static_cast<double>(rc.violations), static_cast<double>(rc.checked), static_cast<double>(wcDiff));
					Assert::IsTrue(rc.precondition, (tag + L": fixture precondition (ChunkedOnly): " + Wide(rc.preconditionMiss)).c_str());
					Assert::AreEqual(static_cast<size_t>(0), rc.violations, (tag + L": ChunkedOnly vs CPU law; first: " + Wide(rc.firstViolation)).c_str());
				}

				GrainSplit::Params badKappa = nominal;
				badKappa.kappa *= 1.05;
				const Product bad = Run(dev, tex, cs.B, cs.scale, storage, false, 0, badKappa, true);
				Assert::IsTrue(bad.ok, Wide(bad.error).c_str());
				const V3BoundResult rb = CheckV3Bound(y, cs.scale, cs.B, nominal, bad);
				Assert::IsTrue(rb.precondition && rb.violations > 0u, (tag + L": negative control kappa x 1.05 must violate the budget").c_str());
			}
		}
	}

	// P-GRAIN-FASTPATH proof 1: the lane pairing takes the Unit-5 32x32 STATS. The Splitter is driven exactly as the lane kernel
	// drives it (LaneGpuGrainKernel.cpp GrainSplitKernel::Step): Step(0..StepCount()-1) on an R16 plane, component 0, the kernel's
	// code unit, B = RegionEvidence::BlockSizeFor(h), scale B / 16, GrainSplit::DefaultParams() with the kernel's sourceBits, no
	// arena, the outputs supplied as targets in the kernel's own layout (GrainSplitKernel::Layout), Full and Compact. At 2160 lines
	// that is B 32 / scale 2 (asserted first, derived from the lane law, so the case IS the lane pairing): r1 = 6, ap32 = 44,
	// 20808 B of groupshared memory (ExpectedStatsPath). Before the fix the `ap32 >= 46` gate sent every 4K lane frame to the
	// chunked STATS: Splitter::LastStatsPath() == Chunked there.
	// Negative controls: the same 4K run with Options::statsVariant = ChunkedOnly reports Chunked; 1920x1080 (B 16) reports Chunked.
	BEGIN_TEST_METHOD_ATTRIBUTE(LanePairingTakesWhole32Stats)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(LanePairingTakesWhole32Stats)
	{
		using namespace GrainSplitV3GpuTestsNs;
		using GrainSplit::Gpu::StatsPath;
		using GrainSplit::Gpu::StatsVariant;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		Assert::IsTrue(VpLaneProducts::GrainSplitKernel::CodeUnit() == kCodeUnit, L"the fixture upload uses the lane kernel's code unit");

		// One lane-form run (all steps) on `tex`; returns the STATS variant the Splitter reports.
		auto laneRun = [&](pl_tex tex, int w, int h, Storage requested, StatsVariant variant) -> StatsPath {
			const int B = RegionEvidence::BlockSizeFor(h);
			const double scale = double(B) / 16.0;
			GrainSplit::Params law = GrainSplit::DefaultParams();
			law.sourceBits = VpLaneProducts::GrainSplitKernel::SourceBits();
			const VpLaneProducts::GrainSplitKernel kernel(requested);
			const VpSkeleton::Dims dims{ uint32_t(w), uint32_t(h) };
			const VpSkeleton::ProductTexLayout layout = kernel.Layout(dims);
			VpSkeleton::PlTexBackend backend(gpu);
			std::vector<pl_tex> outs;
			BackendTexVecGuard outsGuard(backend, outs);
			for (size_t i = 0; i < layout.terms.size(); ++i)
				outs.push_back(backend.Create(layout.ShapeOf(i, dims)));
			const bool compact = kernel.Granted() == Storage::Compact;
			Assert::AreEqual(compact ? size_t(3) : size_t(2), outs.size(), L"the kernel's output terms");
			for (pl_tex t : outs)
				Assert::IsNotNull(t, L"lane output texture");
			GrainSplit::Gpu::Options o;
			o.storage = kernel.Granted();
			o.arena = nullptr;
			o.seq = 1;
			o.statsVariant = variant;
			o.targets.split = outs[0];
			if (compact)
			{
				o.targets.splitB = outs[1];
				o.targets.blocks = outs[2];
			}
			else
				o.targets.blocks = outs[1];
			GrainSplit::Gpu::Splitter sp;
			SplitterGuard spGuard(gpu, &sp);
			bool ok = true;
			for (uint32_t s = 0; s < GrainSplit::Gpu::Splitter::StepCount() && ok; ++s)
				ok = sp.Step(gpu, dev.dispatch, tex, 0, VpLaneProducts::GrainSplitKernel::CodeUnit(), scale, B, law, o, s);
			Assert::IsTrue(ok, Wide("lane-form step loop: " + sp.LastError()).c_str());
			return sp.LastStatsPath();
		};

		// The 4K lane pairing, derived from the lane law (not typed).
		const int w4 = 3840, h4 = 2160;
		const int B4 = RegionEvidence::BlockSizeFor(h4);
		const double scale4 = double(B4) / 16.0;
		GrainSplit::Params law = GrainSplit::DefaultParams();
		law.sourceBits = VpLaneProducts::GrainSplitKernel::SourceBits();
		Assert::AreEqual(32, B4, L"the lane law gives B 32 at 2160 lines");
		Assert::IsTrue(scale4 == 2.0, L"the lane law gives scale B / 16 = 2 at 2160 lines");
		Assert::AreEqual(4, law.subBlocks, L"the lane law has 4 x 4 sub-blocks");
		Assert::AreEqual(PathCode(StatsPath::Whole32), PathCode(ExpectedStatsPath(B4, scale4, law, false)),
			L"the gate derivation: the lane pairing fits the 32x32 STATS (20808 B <= 32768 B)");

		TexGuard tex4Guard(gpu, UploadLuma(gpu, MakePlaneNormalized(w4, h4, 1701u)));
		pl_tex tex4 = tex4Guard.tex;
		Assert::IsNotNull(tex4, L"4K upload");
		for (Storage storage : { Storage::Full, Storage::Compact })
		{
			const std::wstring name = storage == Storage::Full ? L"Full" : L"Compact";
			const StatsPath fast = laneRun(tex4, w4, h4, storage, StatsVariant::Auto);
			LogF("lane pairing 3840x2160 B 32 scale 2 layout %.0f (0 Full, 1 Compact): STATS path %.0f (2 = Whole32)",
				storage == Storage::Full ? 0.0 : 1.0, static_cast<double>(PathCode(fast)));
			Assert::AreEqual(PathCode(StatsPath::Whole32), PathCode(fast), (name + L": the 4K lane pairing runs the 32x32 STATS").c_str());
			const StatsPath forced = laneRun(tex4, w4, h4, storage, StatsVariant::ChunkedOnly);
			Assert::AreEqual(PathCode(StatsPath::Chunked), PathCode(forced),
				(name + L": negative control: StatsVariant::ChunkedOnly reports the chunked STATS").c_str());
		}

		// Negative control: 1080 lines, B 16 (not 32): the chunked STATS.
		const int w2 = 1920, h2 = 1080;
		Assert::AreEqual(16, RegionEvidence::BlockSizeFor(h2), L"the lane law gives B 16 at 1080 lines");
		TexGuard tex2Guard(gpu, UploadLuma(gpu, MakePlane(w2, h2, 1702u)));
		pl_tex tex2 = tex2Guard.tex;
		Assert::IsNotNull(tex2, L"1080p upload");
		for (Storage storage : { Storage::Full, Storage::Compact })
			Assert::AreEqual(PathCode(StatsPath::Chunked), PathCode(laneRun(tex2, w2, h2, storage, StatsVariant::Auto)),
				L"negative control: 1920x1080 (B 16) runs the chunked STATS");
	}

	// P-GRAIN-FASTPATH proof 2 (WARP): at the lane pairing (B 32, scale 2) the 32x32 STATS (Auto -> Whole32) and the forced
	// chunked STATS (StatsVariant::ChunkedOnly, the pre-fast-path kernel) give a 0-ULP equal product (split A / B and blocks), at
	// 3840x2160 and 257x143, Full and Compact; both lie within the derived FP32 budget of CheckV3Bound against GrainSplit::Compute
	// (MakeV3Budget: per-operation (k + 2) u M terms, order- and FMA-independent; not refitted here). The unit-4 WARP pins of
	// V5ChunkedStatsEqualsUnit4 are the independent 0-ULP reference for the same Whole32 runs.
	// Negative controls: the Whole32 product with kappa x 1.05 violates CheckV3Bound and is not bit-equal to the chunked product
	// (the comparator can fail).
	BEGIN_TEST_METHOD_ATTRIBUTE(LaneWhole32EqualsForcedChunked)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(LaneWhole32EqualsForcedChunked)
	{
		using namespace GrainSplitV3GpuTestsNs;
		using GrainSplit::Gpu::StatsPath;
		using GrainSplit::Gpu::StatsVariant;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int B = RegionEvidence::BlockSizeFor(2160);
		const double scale = double(B) / 16.0;
		Assert::AreEqual(32, B, L"the lane pairing: B 32 (lane law at 2160 lines)");
		const GrainSplit::Params nominal;
		const int sizes[2][2] = { { 3840, 2160 }, { 257, 143 } };
		for (int si = 0; si < 2; ++si)
		{
			const int w = sizes[si][0], h = sizes[si][1];
			const uint32_t baseSeed = 1711u + static_cast<uint32_t>(si);
			Plane y;
			bool certified = false;
			for (uint32_t attempt = 0; attempt < 64u; ++attempt)
			{
				y = MakePlaneNormalized(w, h, baseSeed + attempt * 17u);
				if (VerifyFixtureCertified(y, scale, B, nominal))
				{
					certified = true;
					break;
				}
			}
			Assert::IsTrue(certified, L"LaneWhole32EqualsForcedChunked fixture certified by VerifyFixtureCertified");
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				char head[160];
				std::snprintf(head, sizeof head, "Whole32 vs forced chunked %s %dx%d B %d scale %.2f", GrainSplit::Token(storage), w, h, B, scale);
				const std::wstring tag = Wide(head);
				const Product fast = Run(dev, tex, B, scale, storage, false, 0, nominal, false, StatsVariant::Auto);
				const Product chunked = Run(dev, tex, B, scale, storage, false, 0, nominal, false, StatsVariant::ChunkedOnly);
				Assert::IsTrue(fast.ok && chunked.ok, Wide(fast.error + chunked.error).c_str());
				Assert::IsTrue(!fast.a.empty() && !fast.blocks.empty() && (storage == Storage::Full || !fast.b.empty()), L"downloaded");
				Assert::AreEqual(PathCode(StatsPath::Whole32), PathCode(fast.statsPath), (tag + L": Auto runs the 32x32 STATS").c_str());
				Assert::AreEqual(PathCode(StatsPath::Chunked), PathCode(chunked.statsPath), (tag + L": ChunkedOnly runs the chunked STATS").c_str());
				const bool same = SameBits(fast.a, chunked.a) && SameBits(fast.b, chunked.b) && SameBits(fast.blocks, chunked.blocks);
				const V3BoundResult rf = CheckV3Bound(y, scale, B, nominal, fast);
				const V3BoundResult rc = CheckV3Bound(y, scale, B, nominal, chunked);
				Logger::WriteMessage(head);
				LogF("  0-ULP equal %.0f (1 = yes); Whole32 violations %.0f of %.0f, chunked violations %.0f of %.0f", same ? 1.0 : 0.0,
					static_cast<double>(rf.violations), static_cast<double>(rf.checked), static_cast<double>(rc.violations), static_cast<double>(rc.checked));
				if (!ExtendedRangeGpuProbe::OnHardwareGpu())
					Assert::IsTrue(same, (tag + L": the 32x32 STATS product is 0-ULP equal to the chunked STATS product").c_str());
				Assert::IsTrue(rf.precondition && rc.precondition,
					(tag + L": fixture precondition: " + Wide(rf.preconditionMiss + rc.preconditionMiss)).c_str());
				Assert::IsTrue(rf.checked > 0u && rc.checked > 0u, (tag + L": nothing checked").c_str());
				Assert::AreEqual(static_cast<size_t>(0), rf.violations, (tag + L": Whole32 vs CPU law; first: " + Wide(rf.firstViolation)).c_str());
				Assert::AreEqual(static_cast<size_t>(0), rc.violations, (tag + L": chunked vs CPU law; first: " + Wide(rc.firstViolation)).c_str());

				GrainSplit::Params badKappa = nominal;
				badKappa.kappa *= 1.05;
				const Product bad = Run(dev, tex, B, scale, storage, false, 0, badKappa, false, StatsVariant::Auto);
				Assert::IsTrue(bad.ok, Wide(bad.error).c_str());
				Assert::AreEqual(PathCode(StatsPath::Whole32), PathCode(bad.statsPath), (tag + L": negative control runs the 32x32 STATS").c_str());
				const V3BoundResult rb = CheckV3Bound(y, scale, B, nominal, bad);
				Assert::IsTrue(rb.precondition && rb.violations > 0u, (tag + L": negative control kappa x 1.05 must violate the budget").c_str());
				const bool badSame = SameBits(bad.a, chunked.a) && SameBits(bad.b, chunked.b) && SameBits(bad.blocks, chunked.blocks);
				Assert::IsFalse(badSame, (tag + L": negative control: the comparator rejects a different product").c_str());
			}
		}
	}

	// P-GRAIN-FASTPATH (no silent fallback, rule 16): a requested Options::unit6SingleG1 that Splitter::Begin refuses is visible.
	// Splitter::Unit6Note() says why ("arena path", "caller intermediates supplied", ...) and Unit6Decision() is the
	// FallbackCatalog entry "grain split unit6", engaged with the reason "Unit-6 single-G1 refused, using Unit-5: " + note
	// (GrainSplit::Gpu::Unit6Fallback). The note is cleared at every Begin and by Release. The R32F-format and shared-memory
	// declines cannot be provoked on WARP (it has r32f and 32768 B); their text is pinned through Unit6Fallback only.
	// Negative controls: the private path with unit6SingleG1 = true is granted on WARP (Unit6ScratchBytes() > 0) and released;
	// unit6SingleG1 = false (private or arena) is released with an empty note; Release() empties the note.
	BEGIN_TEST_METHOD_ATTRIBUTE(Unit6DeclineIsVisible)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(Unit6DeclineIsVisible)
	{
		using namespace GrainSplitV3GpuTestsNs;
		const std::string kId = "grain split unit6";
		const std::string kPrefix = "Unit-6 single-G1 refused, using Unit-5: ";

		// The free function (pure contract).
		{
			const FallbackCatalog::Decision released = GrainSplit::Gpu::Unit6Fallback(std::string());
			Assert::IsTrue(released.id == kId && !released.engaged, L"Unit6Fallback(\"\"): released, id \"grain split unit6\"");
			const FallbackCatalog::Decision engaged = GrainSplit::Gpu::Unit6Fallback("no r32f format");
			Assert::IsTrue(engaged.id == kId && engaged.engaged, L"Unit6Fallback(why): engaged, id \"grain split unit6\"");
			Assert::IsTrue(engaged.reason == kPrefix + "no r32f format", Wide("Unit6Fallback reason: " + engaged.reason).c_str());
		}

		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int w = 137, h = 91, B = 32;
		const double scale = B / 16.0;
		const GrainSplit::Params params;
		TexGuard texGuard(gpu, UploadLuma(gpu, MakePlane(w, h, 1721u)));
		pl_tex tex = texGuard.tex;
		Assert::IsNotNull(tex, L"upload");

		GrainSplit::Gpu::Splitter sp;
		SplitterGuard spGuard(gpu, &sp);
		auto expectReleased = [&](const wchar_t* what) {
			const FallbackCatalog::Decision d = sp.Unit6Decision();
			Assert::IsTrue(sp.Unit6Note().empty(), (std::wstring(what) + L": Unit6Note() empty, got " + Wide(sp.Unit6Note())).c_str());
			Assert::IsTrue(d.id == kId && !d.engaged, (std::wstring(what) + L": Unit6Decision() released").c_str());
		};
		auto expectDeclined = [&](const std::string& why, const wchar_t* what) {
			const FallbackCatalog::Decision d = sp.Unit6Decision();
			const std::wstring noteMsg = std::wstring(what) + L": Unit6Note() == \"" + Wide(why) + L"\", got \"" + Wide(sp.Unit6Note()) + L"\"";
			Assert::IsTrue(sp.Unit6Note() == why, noteMsg.c_str());
			Assert::IsTrue(d.id == kId && d.engaged, (std::wstring(what) + L": Unit6Decision() engaged").c_str());
			Assert::IsTrue(d.reason.compare(0, kPrefix.size(), kPrefix) == 0 && d.reason == kPrefix + why,
				(std::wstring(what) + L": reason " + Wide(d.reason)).c_str());
			Assert::AreEqual(static_cast<size_t>(0), sp.Unit6ScratchBytes(), (std::wstring(what) + L": the declined run holds no Unit-6 scratch").c_str());
		};
		expectReleased(L"fresh Splitter");

		GrainSplit::Gpu::Options priv6;
		priv6.storage = Storage::Full;
		priv6.unit6SingleG1 = true;
		GrainSplit::Gpu::Options priv5 = priv6;
		priv5.unit6SingleG1 = false;

		// (1) Arena path: refused. Then the same Splitter on the private path: the note is cleared at Begin and Unit-6 is granted.
		{
			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
				GrainSplit::Gpu::Splitter::ArenaRequests(gpu, w, h, B, Storage::Full), VpSkeleton::Tier::T2)), L"arena Reserve");
			arena.BeginFrame();
			GrainSplit::Gpu::Options arena6 = priv6;
			arena6.arena = &arena;
			Assert::IsTrue(sp.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, scale, B, params, arena6), Wide(sp.LastError()).c_str());
			expectDeclined("arena path", L"arena path, unit6SingleG1");

			Assert::IsTrue(sp.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, scale, B, params, priv6), Wide(sp.LastError()).c_str());
			Assert::IsTrue(sp.Unit6ScratchBytes() > 0u, L"negative control: the private path grants Unit-6 on WARP");
			expectReleased(L"private path after an arena decline (cleared at Begin)");

			// Negative control: an arena run that did not request Unit-6 is not a decline.
			arena.BeginFrame();
			GrainSplit::Gpu::Options arena5 = priv5;
			arena5.arena = &arena;
			Assert::IsTrue(sp.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, scale, B, params, arena5), Wide(sp.LastError()).c_str());
			expectReleased(L"arena path without unit6SingleG1");
			sp.Release(gpu);
		}

		// (2) Caller-supplied intermediates: refused; Release() empties the note.
		{
			const GrainSplit::Gpu::ContextShapes shapes = GrainSplit::Gpu::ContextShapesOf(w, h, B, params);
			Assert::IsTrue(shapes.Valid(), L"valid scratch shapes");
			VpSkeleton::PlTexBackend backend(gpu);
			GrainSplit::Gpu::Scratch scratch;
			ScratchGuard scratchGuard(backend, scratch);
			scratch.tmp = backend.Create(shapes.tmp);
			scratch.low = backend.Create(shapes.low);
			scratch.part = backend.Create(shapes.part);
			scratch.quiet = backend.Create(shapes.quiet);
			scratch.level = backend.Create(shapes.level);
			Assert::IsTrue(scratch.All(), L"caller intermediates allocated");
			GrainSplit::Gpu::Options caller6 = priv6;
			caller6.scratch = scratch;
			Assert::IsTrue(sp.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, scale, B, params, caller6), Wide(sp.LastError()).c_str());
			expectDeclined("caller intermediates supplied", L"caller intermediates, unit6SingleG1");
			sp.Release(gpu);
			expectReleased(L"after Release()");
		}

		// (3) Private path, Unit-6 not requested: released.
		Assert::IsTrue(sp.Compute(gpu, dev.dispatch, tex, 0, kCodeUnit, scale, B, params, priv5), Wide(sp.LastError()).c_str());
		Assert::AreEqual(static_cast<size_t>(0), sp.Unit6ScratchBytes(), L"Unit-5 run holds no Unit-6 scratch");
		expectReleased(L"private path without unit6SingleG1");
	}

	// S2-H7: Splitter::Release(nullptr) (detached/lost GPU) must null all 9 private texture handles AND reset the active
	// stepped run (m_run), so a mid-step Release(nullptr) cannot continue via Step(...) and reusing the same Splitter on a
	// fresh WARP device succeeds cleanly with bit-identical output for both Full and Compact layouts.
	BEGIN_TEST_METHOD_ATTRIBUTE(V3ReleaseNullClearsActiveStepAndRecoversOnFreshDevice)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V3ReleaseNullClearsActiveStepAndRecoversOnFreshDevice)
	{
		using namespace GrainSplitV3GpuTestsNs;

		const int w = 128, h = 96, B = 16;
		const double scale = B / 16.0;
		const Plane y = MakePlane(w, h, 709u);
		const GrainSplit::Params params;
		GrainSplit::Gpu::Options fullOpts;
		fullOpts.storage = Storage::Full;
		GrainSplit::Gpu::Options compactOpts;
		compactOpts.storage = Storage::Compact;

		Product refFull, refCompact;
		GrainSplit::Gpu::Splitter splitter;   // survives dev1 teardown to verify fresh-device recovery on dev2

		// Phase 1: first WARP device (negative controls, mid-step Release(nullptr), and handle-forgetting verification).
		{
			GpuDevice dev1;
			Assert::IsTrue(dev1.Create(), L"Could not create first libplacebo test device");
			pl_gpu gpu1 = dev1.Gpu();
			TexGuard tex1{ gpu1, UploadLuma(gpu1, y) };
			Assert::IsNotNull(tex1.tex, L"upload plane on dev1");

			// (1) Same-input negative control: without Release(nullptr), Step(0), Step(1), Step(2)..Step(6) succeed
			// continuously and produce a valid Frame and reference outputs for both Full and Compact layouts.
			{
				GrainSplit::Gpu::Splitter control;
				SplitterGuard controlGuard{ gpu1, &control };
				Assert::IsTrue(control.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, 0u),
					Wide("control Step(0): " + control.LastError()).c_str());
				Assert::IsTrue(control.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, 1u),
					Wide("control Step(1): " + control.LastError()).c_str());
				Assert::IsTrue(control.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, 2u),
					Wide("negative control: without Release(nullptr), Step(2) must continue the active run: " + control.LastError()).c_str());
				for (uint32_t s = 3u; s < GrainSplit::Gpu::Splitter::StepCount(); ++s)
				{
					Assert::IsTrue(control.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, s),
						Wide("control Step(" + std::to_string(s) + "): " + control.LastError()).c_str());
				}
				const GrainSplit::Gpu::Frame& cf = control.Out();
				Assert::IsNotNull(cf.split, L"control Full Out().split");
				Assert::IsNotNull(cf.blocks, L"control Full Out().blocks");
				Assert::AreEqual(w, cf.w, L"control Full Out().w");
				Assert::AreEqual(h, cf.h, L"control Full Out().h");
				Assert::AreEqual(GrainSplit::kUnitVersion, cf.version, L"control Full Out().version");
				refFull.a = DownloadRGBA(gpu1, dev1.dispatch, cf.split);
				refFull.blocks = DownloadRGBA(gpu1, dev1.dispatch, cf.blocks);
				Assert::IsTrue(!refFull.a.empty() && !refFull.blocks.empty(), L"control Full download");

				Assert::IsTrue(control.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, compactOpts),
					Wide("control Compact Compute: " + control.LastError()).c_str());
				const GrainSplit::Gpu::Frame& cc = control.Out();
				Assert::IsNotNull(cc.split, L"control Compact Out().split");
				Assert::IsNotNull(cc.splitB, L"control Compact Out().splitB");
				Assert::IsNotNull(cc.blocks, L"control Compact Out().blocks");
				refCompact.a = DownloadRGBA(gpu1, dev1.dispatch, cc.split);
				refCompact.b = DownloadRGBA(gpu1, dev1.dispatch, cc.splitB);
				refCompact.blocks = DownloadRGBA(gpu1, dev1.dispatch, cc.blocks);
				Assert::IsTrue(!refCompact.a.empty() && !refCompact.b.empty() && !refCompact.blocks.empty(), L"control Compact download");
			}

			// (2) Populate all 9 private texture handles (Compact allocates m_tmp..m_level, m_blocks, m_outA, m_outB;
			// starting a Full stepped run also allocates m_outFull while leaving m_run active mid-step at next = 2).
			Assert::IsTrue(splitter.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, compactOpts),
				Wide("splitter Compact Compute on dev1: " + splitter.LastError()).c_str());
			Assert::IsNotNull(splitter.Out().split, L"pre-release Compact Out().split is live");
			Assert::IsNotNull(splitter.Out().splitB, L"pre-release Compact Out().splitB is live");
			Assert::IsNotNull(splitter.Out().blocks, L"pre-release Compact Out().blocks is live");
			Assert::AreEqual(w, splitter.Out().w, L"pre-release Out().w");
			Assert::AreEqual(h, splitter.Out().h, L"pre-release Out().h");
			Assert::AreEqual(GrainSplit::kUnitVersion, splitter.Out().version, L"pre-release Out().version");

			Assert::IsTrue(splitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, 0u),
				Wide("splitter Step(0) on dev1: " + splitter.LastError()).c_str());
			Assert::IsTrue(splitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, 1u),
				Wide("splitter Step(1) confirms active run with live textures before Release(nullptr): " + splitter.LastError()).c_str());

			// Mid-step Release(nullptr): simulates lost/detached GPU where pl_tex_destroy cannot be called.
			splitter.Release(nullptr);
			Assert::IsNull(splitter.Out().split, L"Release(nullptr) clears Out().split");
			Assert::IsNull(splitter.Out().splitB, L"Release(nullptr) clears Out().splitB");
			Assert::IsNull(splitter.Out().blocks, L"Release(nullptr) clears Out().blocks");
			Assert::AreEqual(0, splitter.Out().w, L"Release(nullptr) clears Out().w");
			Assert::AreEqual(0, splitter.Out().h, L"Release(nullptr) clears Out().h");
			Assert::AreEqual(static_cast<uint32_t>(0), splitter.Out().version, L"Release(nullptr) clears Out().version");

			// Pre-fix bug #1: Release(nullptr) left m_run.active = true and m_run.next = 2, so Step(2) succeeded
			// using stale handles instead of failing cleanly with "step out of order".
			const bool continuedAfterNullRelease = splitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts, 2u);
			Assert::IsFalse(continuedAfterNullRelease,
				L"Step(2) after mid-step Release(nullptr) must fail rather than continuing the abandoned run");
			Assert::IsTrue(splitter.LastError().find("step out of order") != std::string::npos,
				Wide("expected 'step out of order' after Release(nullptr), got: " + splitter.LastError()).c_str());
			Assert::IsNull(splitter.Out().split, L"failed Step(2) leaves Out().split null");
			Assert::IsNull(splitter.Out().splitB, L"failed Step(2) leaves Out().splitB null");
			Assert::IsNull(splitter.Out().blocks, L"failed Step(2) leaves Out().blocks null");

			// (3) Pre-fix bug #2 deterministic pointer-identity proof (zero UB): without Release(nullptr), pl_tex_recreate
			// reuses cached non-null output handles; after Release(nullptr), all cached handles must be forgotten so
			// subsequent Compute allocates fresh pl_tex handles at distinct addresses while the abandoned ones remain live.
			{
				GrainSplit::Gpu::Splitter ptrProbe;
				Assert::IsTrue(ptrProbe.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts),
					Wide("ptrProbe Full Compute 1: " + ptrProbe.LastError()).c_str());
				pl_tex oldFullSplit = ptrProbe.Out().split;
				pl_tex oldFullBlocks = ptrProbe.Out().blocks;
				Assert::IsNotNull(oldFullSplit, L"ptrProbe oldFullSplit");
				Assert::IsNotNull(oldFullBlocks, L"ptrProbe oldFullBlocks");

				Assert::IsTrue(ptrProbe.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, compactOpts),
					Wide("ptrProbe Compact Compute 1: " + ptrProbe.LastError()).c_str());
				pl_tex oldCompactA = ptrProbe.Out().split;
				pl_tex oldCompactB = ptrProbe.Out().splitB;
				Assert::IsNotNull(oldCompactA, L"ptrProbe oldCompactA");
				Assert::IsNotNull(oldCompactB, L"ptrProbe oldCompactB");

				// Negative control: without Release(nullptr), cached handles are reused identically by pl_tex_recreate.
				Assert::IsTrue(ptrProbe.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, compactOpts),
					Wide("ptrProbe Compact Compute negative control: " + ptrProbe.LastError()).c_str());
				Assert::IsTrue(ptrProbe.Out().split == oldCompactA,
					L"negative control: without Release(nullptr), Splitter reuses cached m_outA handle");
				Assert::IsTrue(ptrProbe.Out().splitB == oldCompactB,
					L"negative control: without Release(nullptr), Splitter reuses cached m_outB handle");
				Assert::IsTrue(ptrProbe.Out().blocks == oldFullBlocks,
					L"negative control: without Release(nullptr), Splitter reuses cached m_blocks handle");

				ptrProbe.Release(nullptr);
				Assert::IsNull(ptrProbe.Out().split, L"ptrProbe Release(nullptr) clears Out().split");
				Assert::IsNull(ptrProbe.Out().splitB, L"ptrProbe Release(nullptr) clears Out().splitB");
				Assert::IsNull(ptrProbe.Out().blocks, L"ptrProbe Release(nullptr) clears Out().blocks");

				// After Release(nullptr), private pointers must be nulled so pl_tex_recreate allocates new handles
				// rather than reusing the old ones (which were not destroyed because gpu was nullptr).
				Assert::IsTrue(ptrProbe.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, fullOpts),
					Wide("ptrProbe Full Compute after Release(nullptr): " + ptrProbe.LastError()).c_str());
				Assert::IsNotNull(ptrProbe.Out().split, L"ptrProbe newFullSplit");
				Assert::IsNotNull(ptrProbe.Out().blocks, L"ptrProbe newFullBlocks");
				Assert::IsTrue(ptrProbe.Out().split != oldFullSplit,
					L"Release(nullptr) must null m_outFull so a new texture is allocated instead of reusing the old handle");
				Assert::IsTrue(ptrProbe.Out().blocks != oldFullBlocks,
					L"Release(nullptr) must null m_blocks so a new texture is allocated instead of reusing the old handle");

				Assert::IsTrue(ptrProbe.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, scale, B, params, compactOpts),
					Wide("ptrProbe Compact Compute after Release(nullptr): " + ptrProbe.LastError()).c_str());
				Assert::IsNotNull(ptrProbe.Out().split, L"ptrProbe newCompactA");
				Assert::IsNotNull(ptrProbe.Out().splitB, L"ptrProbe newCompactB");
				Assert::IsTrue(ptrProbe.Out().split != oldCompactA,
					L"Release(nullptr) must null m_outA so a new texture is allocated instead of reusing the old handle");
				Assert::IsTrue(ptrProbe.Out().splitB != oldCompactB,
					L"Release(nullptr) must null m_outB so a new texture is allocated instead of reusing the old handle");

				// Clean up both the newly created textures and the four saved old output textures (proven distinct above).
				ptrProbe.Release(gpu1);
				pl_tex_destroy(gpu1, &oldFullSplit);
				pl_tex_destroy(gpu1, &oldFullBlocks);
				pl_tex_destroy(gpu1, &oldCompactA);
				pl_tex_destroy(gpu1, &oldCompactB);
			}
		}   // dev1 is now completely destroyed (simulating real device loss)

		// Phase 2: create a brand-new WARP device and reuse the SAME Splitter instance across all 9 texture slots.
		{
			GpuDevice dev2;
			Assert::IsTrue(dev2.Create(), L"Could not create second libplacebo test device");
			pl_gpu gpu2 = dev2.Gpu();
			SplitterGuard splitterGuard{ gpu2, &splitter };
			TexGuard tex2{ gpu2, UploadLuma(gpu2, y) };
			Assert::IsNotNull(tex2.tex, L"upload plane on dev2");

			// Full Compute on dev2 exercises Ensure on m_tmp, m_low, m_part, m_quiet, m_level, m_blocks, m_outFull.
			Assert::IsTrue(splitter.Compute(gpu2, dev2.dispatch, tex2.tex, 0, kCodeUnit, scale, B, params, fullOpts),
				Wide("Full Compute on fresh device after Release(nullptr) failed: " + splitter.LastError()).c_str());
			const GrainSplit::Gpu::Frame& f2 = splitter.Out();
			Assert::IsNotNull(f2.split, L"dev2 Full Out().split");
			Assert::IsNull(f2.splitB, L"dev2 Full Out().splitB is null");
			Assert::IsNotNull(f2.blocks, L"dev2 Full Out().blocks");
			Assert::AreEqual(w, f2.w, L"dev2 Full Out().w");
			Assert::AreEqual(h, f2.h, L"dev2 Full Out().h");
			Assert::AreEqual(GrainSplit::kUnitVersion, f2.version, L"dev2 Full Out().version");
			const std::vector<float> gotFullA = DownloadRGBA(gpu2, dev2.dispatch, f2.split);
			const std::vector<float> gotFullBlocks = DownloadRGBA(gpu2, dev2.dispatch, f2.blocks);
			Assert::IsTrue(SameBits(refFull.a, gotFullA) && SameBits(refFull.blocks, gotFullBlocks),
				L"Full output on fresh device after Release(nullptr) must be bit-identical to dev1 reference");

			// Compact Compute on dev2 also exercises Ensure on m_outA and m_outB (covering all 9 m_* handles).
			Assert::IsTrue(splitter.Compute(gpu2, dev2.dispatch, tex2.tex, 0, kCodeUnit, scale, B, params, compactOpts),
				Wide("Compact Compute on fresh device after Release(nullptr) failed: " + splitter.LastError()).c_str());
			const GrainSplit::Gpu::Frame& c2 = splitter.Out();
			Assert::IsNotNull(c2.split, L"dev2 Compact Out().split");
			Assert::IsNotNull(c2.splitB, L"dev2 Compact Out().splitB");
			Assert::IsNotNull(c2.blocks, L"dev2 Compact Out().blocks");
			const std::vector<float> gotCompactA = DownloadRGBA(gpu2, dev2.dispatch, c2.split);
			const std::vector<float> gotCompactB = DownloadRGBA(gpu2, dev2.dispatch, c2.splitB);
			const std::vector<float> gotCompactBlocks = DownloadRGBA(gpu2, dev2.dispatch, c2.blocks);
			Assert::IsTrue(SameBits(refCompact.a, gotCompactA) && SameBits(refCompact.b, gotCompactB) && SameBits(refCompact.blocks, gotCompactBlocks),
				L"Compact output on fresh device after Release(nullptr) must be bit-identical to dev1 reference");

			// Stepped loop on dev2 also recovers cleanly and matches Full reference bit-for-bit.
			for (uint32_t s = 0u; s < GrainSplit::Gpu::Splitter::StepCount(); ++s)
			{
				Assert::IsTrue(splitter.Step(gpu2, dev2.dispatch, tex2.tex, 0, kCodeUnit, scale, B, params, fullOpts, s),
					Wide("dev2 Step(" + std::to_string(s) + "): " + splitter.LastError()).c_str());
			}
			const std::vector<float> gotSteppedA = DownloadRGBA(gpu2, dev2.dispatch, splitter.Out().split);
			const std::vector<float> gotSteppedBlocks = DownloadRGBA(gpu2, dev2.dispatch, splitter.Out().blocks);
			Assert::IsTrue(SameBits(refFull.a, gotSteppedA) && SameBits(refFull.blocks, gotSteppedBlocks),
				L"stepped run on fresh device after Release(nullptr) must match dev1 reference bit-for-bit");

			// Mid-step Release(validGpu) must also reset m_run so Step(2) fails cleanly instead of touching freed handles.
			Assert::IsTrue(splitter.Step(gpu2, dev2.dispatch, tex2.tex, 0, kCodeUnit, scale, B, params, fullOpts, 0u),
				Wide("dev2 pre-Release(gpu2) Step(0): " + splitter.LastError()).c_str());
			Assert::IsTrue(splitter.Step(gpu2, dev2.dispatch, tex2.tex, 0, kCodeUnit, scale, B, params, fullOpts, 1u),
				Wide("dev2 pre-Release(gpu2) Step(1): " + splitter.LastError()).c_str());
			splitter.Release(gpu2);
			Assert::IsNull(splitter.Out().split, L"Release(gpu2) clears Out().split");
			Assert::IsNull(splitter.Out().blocks, L"Release(gpu2) clears Out().blocks");
			Assert::AreEqual(static_cast<uint32_t>(0), splitter.Out().version, L"Release(gpu2) clears Out().version");
			Assert::IsFalse(splitter.Step(gpu2, dev2.dispatch, tex2.tex, 0, kCodeUnit, scale, B, params, fullOpts, 2u),
				L"Step(2) after mid-step Release(gpu2) must fail cleanly");
			Assert::IsTrue(splitter.LastError().find("step out of order") != std::string::npos,
				Wide("expected 'step out of order' after Release(gpu2), got: " + splitter.LastError()).c_str());

			Logger::WriteMessage("S2-H7: mid-step Release(nullptr) cleared active run + all 9 handles and recovered bit-identically on fresh device");
		}
	}

	// S2-M2: Splitter::Begin and StepOn must visibly reject non-finite (+Inf/-Inf/NaN and overflowing reciprocals/products)
	// scale, codeUnit, and Params fields before any GPU pass or GaussRadius cast, clear Out(), report "non-finite" in
	// LastError(), and recover cleanly on the same Splitter instance with valid finite arguments.
	BEGIN_TEST_METHOD_ATTRIBUTE(SplitterRejectsInfiniteScaleCodeUnitAndSigmasVisibly)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(SplitterRejectsInfiniteScaleCodeUnitAndSigmasVisibly)
	{
		using namespace GrainSplitV3GpuTestsNs;

		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();

		const int w = 64, h = 64, B = 16;
		const double validScale = 1.0;
		const double validCodeUnit = 1.0 / 1023.0;
		const GrainSplit::Params validParams{};
		const Plane y = MakePlane(w, h, 823u);
		TexGuard tex{ gpu, UploadLuma(gpu, y) };
		Assert::IsNotNull(tex.tex, L"upload plane");

		GrainSplit::Gpu::Splitter splitter;
		SplitterGuard splitterGuard{ gpu, &splitter };

		// (1) Positive control on the exact same texture: valid finite arguments succeed and populate Out().
		Assert::IsTrue(splitter.Compute(gpu, dev.dispatch, tex.tex, 0, validCodeUnit, validScale, B, validParams),
			Wide("positive control Compute failed: " + splitter.LastError()).c_str());
		Assert::IsTrue(splitter.LastError().empty(),
			Wide("positive control must clear LastError, got: " + splitter.LastError()).c_str());
		Assert::IsNotNull(splitter.Out().split, L"positive control Out().split");
		Assert::IsNotNull(splitter.Out().blocks, L"positive control Out().blocks");
		Assert::AreEqual(w, splitter.Out().w, L"positive control Out().w");
		Assert::AreEqual(h, splitter.Out().h, L"positive control Out().h");
		Assert::AreEqual(GrainSplit::kUnitVersion, splitter.Out().version, L"positive control Out().version");
		const std::vector<float> refSplit = DownloadRGBA(gpu, dev.dispatch, splitter.Out().split);
		const std::vector<float> refBlocks = DownloadRGBA(gpu, dev.dispatch, splitter.Out().blocks);
		Assert::IsTrue(!refSplit.empty() && !refBlocks.empty(), L"positive control download");

		// (2) Non-finite adversarial inputs on the exact same texture and Splitter instance.
		const double kInf = std::numeric_limits<double>::infinity();
		const double kNan = std::numeric_limits<double>::quiet_NaN();
		auto withParam = [&](auto mutator) {
			GrainSplit::Params p = validParams;
			mutator(p);
			return p;
		};
		struct BadCase
		{
			const char* label;
			double codeUnit;
			double scale;
			GrainSplit::Params params;
		};
		const BadCase badCases[] = {
			{ "scale=+Inf", validCodeUnit, kInf, validParams },
			{ "scale=-Inf", validCodeUnit, -kInf, validParams },
			{ "scale=NaN", validCodeUnit, kNan, validParams },
			{ "codeUnit=+Inf", kInf, validScale, validParams },
			{ "codeUnit=1e-320 (1/codeUnit overflows to +Inf)", 1e-320, validScale, validParams },
			{ "params.sigmaFine=+Inf", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.sigmaFine = kInf; }) },
			{ "params.sigmaBase=+Inf", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.sigmaBase = kInf; }) },
			{ "params.sigmaLow=+Inf", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.sigmaLow = kInf; }) },
			{ "params.grainCal=+Inf", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.grainCal = kInf; }) },
			{ "params.kappa=NaN", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.kappa = kNan; }) },
			{ "params.energyFloor=+Inf", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.energyFloor = kInf; }) },
			{ "params.sigmaFine=1e200 (s1*s1 overflows to +Inf)", validCodeUnit, validScale, withParam([&](GrainSplit::Params& p) { p.sigmaFine = 1e200; }) },
		};
		for (const BadCase& c : badCases)
		{
			const std::wstring tag = Wide(std::string(c.label));
			const bool ok = splitter.Compute(gpu, dev.dispatch, tex.tex, 0, c.codeUnit, c.scale, B, c.params);
			Assert::IsFalse(ok, (tag + L": non-finite input must be refused").c_str());
			Assert::IsNull(splitter.Out().split, (tag + L": refused Compute must leave Out().split null").c_str());
			Assert::IsNull(splitter.Out().splitB, (tag + L": refused Compute must leave Out().splitB null").c_str());
			Assert::IsNull(splitter.Out().blocks, (tag + L": refused Compute must leave Out().blocks null").c_str());
			Assert::AreEqual(static_cast<uint32_t>(0), splitter.Out().version, (tag + L": refused Compute must clear Out().version").c_str());
			Assert::IsFalse(splitter.LastError().empty(), (tag + L": refused Compute must populate LastError()").c_str());
			Assert::IsTrue(splitter.LastError().find("non-finite") != std::string::npos,
				Wide(std::string(c.label) + ": expected LastError() to name 'non-finite', got: " + splitter.LastError()).c_str());
		}

		// Mid-step non-finite rejection: Step(0) succeeds validly, then Step(1) with scale=+Inf aborts the active run visibly.
		const GrainSplit::Gpu::Options defaultOpts{};
		Assert::IsTrue(splitter.Step(gpu, dev.dispatch, tex.tex, 0, validCodeUnit, validScale, B, validParams, defaultOpts, 0u),
			Wide("mid-step setup Step(0) failed: " + splitter.LastError()).c_str());
		Assert::IsFalse(splitter.Step(gpu, dev.dispatch, tex.tex, 0, validCodeUnit, kInf, B, validParams, defaultOpts, 1u),
			L"mid-step Step(1) with scale=+Inf must be refused");
		Assert::IsNull(splitter.Out().split, L"mid-step non-finite refusal leaves Out().split null");
		Assert::IsNull(splitter.Out().blocks, L"mid-step non-finite refusal leaves Out().blocks null");
		Assert::IsTrue(splitter.LastError().find("non-finite") != std::string::npos,
			Wide("mid-step Step(1) with scale=+Inf expected 'non-finite', got: " + splitter.LastError()).c_str());
		Assert::IsFalse(splitter.Step(gpu, dev.dispatch, tex.tex, 0, validCodeUnit, validScale, B, validParams, defaultOpts, 2u),
			L"aborted stepped run must not allow Step(2) to continue");

		// (3) Recovery check: the same Splitter instance succeeds cleanly on valid finite input and matches the baseline bit-for-bit.
		Assert::IsTrue(splitter.Compute(gpu, dev.dispatch, tex.tex, 0, validCodeUnit, validScale, B, validParams),
			Wide("recovery Compute after non-finite refusals failed: " + splitter.LastError()).c_str());
		Assert::IsTrue(splitter.LastError().empty(),
			Wide("recovery Compute must clear LastError, got: " + splitter.LastError()).c_str());
		Assert::IsNotNull(splitter.Out().split, L"recovery Out().split");
		Assert::IsNotNull(splitter.Out().blocks, L"recovery Out().blocks");
		Assert::AreEqual(w, splitter.Out().w, L"recovery Out().w");
		Assert::AreEqual(h, splitter.Out().h, L"recovery Out().h");
		Assert::AreEqual(GrainSplit::kUnitVersion, splitter.Out().version, L"recovery Out().version");
		const std::vector<float> recSplit = DownloadRGBA(gpu, dev.dispatch, splitter.Out().split);
		const std::vector<float> recBlocks = DownloadRGBA(gpu, dev.dispatch, splitter.Out().blocks);
		Assert::IsTrue(SameBits(refSplit, recSplit) && SameBits(refBlocks, recBlocks),
			L"recovery Compute after non-finite refusals must match positive-control output bit-for-bit");

		Logger::WriteMessage("S2-M2: Splitter visibly rejected all 12 non-finite Compute cases + mid-step +Inf and recovered bit-identically");
	}

	// Unit-6 adversarial Red-Team parity: Options::unit6SingleG1 = true (1D G1H + fused 1D G1V in STATS32_G1V / STATS_G1V +
	// blur-free APPLY16_NOG1) must match Options::unit6SingleG1 = false (Unit-5) 0-ULP bit-for-bit across split, splitB, and
	// blocks for Full and Compact modes, B == 32 and non-multiple / chunk-overlapping B in {8, 9, 16, 17, 64}, odd dimensions,
	// non-zero RG16 component 1, and Step(0..6) vs Compute(), backed by same-input negative controls on the exact helper.
	BEGIN_TEST_METHOD_ATTRIBUTE(V6SingleG1EqualsUnit5AcrossGeometriesAndModes)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V6SingleG1EqualsUnit5AcrossGeometriesAndModes)
	{
		using namespace GrainSplitV3GpuTestsNs;

		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();

		// P6-GRAIN-TESTS item 1 (S03 N2 = audit-td-grain #7): Unit-6 engagement. Splitter::Begin silently falls back to Unit-5
		// when Options::arena or caller scratch is set, or when the R32F format / shared-memory gate refuses (GrainSplitGpu.cpp
		// Begin, "Unit-6 Single-G1 (Option A, opt-in)"); a Unit-5 run compared with Unit-5 is 0-ULP equal, so the parity below
		// was vacuous on such a device. The engaged run holds exactly the two full-res R32F scratch planes m_g1H + m_g1:
		// 2 planes x w x h x 4 B (one R32F texel), the same law as WorkingBytes(..., unit6SingleG1 = true). The bar is exact
		// (a byte count, no tolerance). lastUnit6Bytes is read BEFORE Release (Release zeroes it).
		size_t lastUnit6Bytes = 0;
		GrainSplit::Gpu::StatsPath lastStatsPath = GrainSplit::Gpu::StatsPath::None;
		auto expectedUnit6Bytes = [](pl_tex tex) -> size_t {
			return static_cast<size_t>(2) * static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * sizeof(float);
		};
		auto unit6Engaged = [&](pl_tex tex, size_t heldBytes) -> bool {
			return heldBytes != 0u && heldBytes == expectedUnit6Bytes(tex);
		};

		auto runOptsRaw = [&](pl_tex tex, int component, double scale, int B, const GrainSplit::Params& params,
			const GrainSplit::Gpu::Options& opts, bool stepLoop) -> Product {
			Product r;
			GrainSplit::Gpu::Splitter sp;
			SplitterGuard spGuard(gpu, &sp);
			bool ok = true;
			if (stepLoop)
			{
				for (uint32_t s = 0u; s < GrainSplit::Gpu::Splitter::StepCount() && ok; ++s)
					ok = sp.Step(gpu, dev.dispatch, tex, component, kCodeUnit, scale, B, params, opts, s);
			}
			else
			{
				ok = sp.Compute(gpu, dev.dispatch, tex, component, kCodeUnit, scale, B, params, opts);
			}
			r.ok = ok;
			r.error = sp.LastError();
			if (ok)
			{
				const GrainSplit::Gpu::Frame& f = sp.Out();
				r.compact = GrainSplit::Gpu::Compact(&f);
				r.w = f.w; r.h = f.h; r.bw = f.bw; r.bh = f.bh;
				r.a = DownloadRGBA(gpu, dev.dispatch, f.split);
				if (r.compact) r.b = DownloadRGBA(gpu, dev.dispatch, f.splitB);
				r.blocks = DownloadRGBA(gpu, dev.dispatch, f.blocks);
			}
			lastUnit6Bytes = sp.Unit6ScratchBytes();
			lastStatsPath = sp.LastStatsPath();
			return r;
		};

		// Every run of this test: a requested Unit-6 run must have engaged Unit-6 (else the comparison below is Unit-5 vs
		// Unit-5), and a Unit-5 run must hold no Unit-6 scratch (else it is not the Unit-5 reference).
		auto runOpts = [&](pl_tex tex, int component, double scale, int B, const GrainSplit::Params& params,
			const GrainSplit::Gpu::Options& opts, bool stepLoop) -> Product {
			Product r = runOptsRaw(tex, component, scale, B, params, opts, stepLoop);
			if (!r.ok)
				return r;
			char tag[192];
			std::snprintf(tag, sizeof tag, "%s %dx%d B=%d scale=%.4f comp %d%s: Unit6ScratchBytes %llu, expected %llu",
				GrainSplit::Token(opts.storage), tex->params.w, tex->params.h, B, scale, component, stepLoop ? " (steps)" : "",
				static_cast<unsigned long long>(lastUnit6Bytes), static_cast<unsigned long long>(expectedUnit6Bytes(tex)));
			if (opts.unit6SingleG1)
				Assert::IsTrue(unit6Engaged(tex, lastUnit6Bytes), Wide(std::string("Unit-6 requested but not engaged: ") + tag).c_str());
			else
				Assert::AreEqual(static_cast<size_t>(0), lastUnit6Bytes, Wide(std::string("Unit-5 run holds Unit-6 scratch: ") + tag).c_str());
			// P6-GRAIN-TESTS item 2: the STATS variant actually run is the one its gate selects (ExpectedStatsPath).
			Assert::AreEqual(PathCode(ExpectedStatsPath(B, scale, params, opts.unit6SingleG1)), PathCode(lastStatsPath),
				Wide(std::string("STATS path (0 None, 1 Chunked, 2 Whole32, 3 Unit6Chunked, 4 Unit6Whole32): ") + tag).c_str());
			return r;
		};

		auto sameProductBits = [](const Product& u6, const Product& u5) -> bool {
			if (!u6.ok || !u5.ok) return false;
			if (u6.compact != u5.compact || u6.w != u5.w || u6.h != u5.h || u6.bw != u5.bw || u6.bh != u5.bh) return false;
			if (u6.a.empty() || u6.blocks.empty() || (u6.compact && u6.b.empty())) return false;
			return SameBits(u6.a, u5.a) && SameBits(u6.b, u5.b) && SameBits(u6.blocks, u5.blocks);
		};

		auto firstMismatch = [](const char* name, const std::vector<float>& x, const std::vector<float>& y, int strideW) -> std::string {
			if (x.size() != y.size())
				return std::string(name) + " size mismatch (" + std::to_string(x.size()) + " vs " + std::to_string(y.size()) + ")";
			for (size_t i = 0; i < x.size(); ++i)
			{
				uint32_t bx = 0, by = 0;
				std::memcpy(&bx, &x[i], sizeof(uint32_t));
				std::memcpy(&by, &y[i], sizeof(uint32_t));
				if (bx != by)
				{
					const int px = strideW > 0 ? static_cast<int>((i / 4u) % static_cast<size_t>(strideW)) : static_cast<int>(i / 4u);
					const int py = strideW > 0 ? static_cast<int>((i / 4u) / static_cast<size_t>(strideW)) : 0;
					const int ch = static_cast<int>(i % 4u);
					char buf[256];
					std::snprintf(buf, sizeof buf, "%s(%d,%d)[%d]: u6=%.8g (0x%08x) vs u5=%.8g (0x%08x)",
						name, px, py, ch, static_cast<double>(x[i]), bx, static_cast<double>(y[i]), by);
					return std::string(buf);
				}
			}
			return std::string();
		};

		auto diffReport = [&](const Product& u6, const Product& u5) -> std::string {
			if (!u6.ok || !u5.ok) return "error u6='" + u6.error + "' u5='" + u5.error + "'";
			std::string s = firstMismatch("split", u6.a, u5.a, u6.w);
			if (s.empty() && u6.compact) s = firstMismatch("splitB", u6.b, u5.b, u6.w);
			if (s.empty()) s = firstMismatch("blocks", u6.blocks, u5.blocks, u6.bw);
			return s;
		};

		const GrainSplit::Params nominalParams{};
		const bool onHw = ExtendedRangeGpuProbe::OnHardwareGpu();

		// (1) Mandatory same-input negative controls on the exact same runOpts + sameProductBits (and on hardware,
		//     CompareCrossKernelV6V5Hw) comparator:
		//     (a) perturbing sigmaFine (which governs G1 -> s1, s2 in split and e1, e2 in blocks; D = d1 + d2 = Y - G6 cancels G1)
		//         breaks SameBits (and on hardware violates the derived FP32 bound) across split and blocks;
		//     (b) perturbing sigmaLow + sigmaBase (which govern G6 -> f and Gb -> base in Compact splitB) and perturbing 1 single
		//         pixel at (w/2, h/2) break SameBits (and on hardware violate the derived FP32 bound) across Compact splitB as well
		//         as the full product in both Full and Compact.
		{
			const int nw = 137, nh = 91;
			const Plane yNom = MakePlane(nw, nh, 901u);
			Plane yOnePx = yNom;
			const double cur = yOnePx.at(nw / 2, nh / 2);
			yOnePx.at(nw / 2, nh / 2) = cur <= 800.0 ? (cur + 128.0) : (cur - 128.0);
			TexGuard texNom{ gpu, UploadLuma(gpu, yNom) };
			TexGuard texOnePx{ gpu, UploadLuma(gpu, yOnePx) };
			Assert::IsNotNull(texNom.tex, L"negative control nominal upload");
			Assert::IsNotNull(texOnePx.tex, L"negative control 1-px perturbed upload");

			GrainSplit::Params badSigmaParams = nominalParams;
			badSigmaParams.sigmaFine *= 1.25;
			GrainSplit::Params badLowBaseParams = nominalParams;
			badLowBaseParams.sigmaLow *= 1.25;
			badLowBaseParams.sigmaBase *= 1.25;

			const int negEdges[2] = { 32, 17 };
			for (int bi = 0; bi < 2; ++bi)
			{
				const int B = negEdges[bi];
				const double scale = B / 16.0;
				for (int st = 0; st < 2; ++st)
				{
					const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
					GrainSplit::Gpu::Options o5, o6;
					o5.storage = storage; o5.unit6SingleG1 = false;
					o6.storage = storage; o6.unit6SingleG1 = true;

					const Product baseU5 = runOpts(texNom.tex, 0, scale, B, nominalParams, o5, false);
					const Product badSigmaU6 = runOpts(texNom.tex, 0, scale, B, badSigmaParams, o6, false);
					const Product onePxU6 = runOpts(texOnePx.tex, 0, scale, B, nominalParams, o6, false);
					Assert::IsTrue(baseU5.ok && badSigmaU6.ok && onePxU6.ok, L"negative control runs must succeed");
					Assert::IsFalse(sameProductBits(badSigmaU6, baseU5),
						L"negative control: perturbing G1 sigmaFine must break SameProductBits");
					Assert::IsFalse(SameBits(badSigmaU6.a, baseU5.a),
						L"negative control: perturbing G1 sigmaFine must alter split");
					Assert::IsFalse(SameBits(badSigmaU6.blocks, baseU5.blocks),
						L"negative control: perturbing G1 sigmaFine must alter blocks");
					Assert::IsFalse(sameProductBits(onePxU6, baseU5),
						L"negative control: perturbing 1 pixel of input must break SameProductBits");
					Assert::IsFalse(SameBits(onePxU6.a, baseU5.a),
						L"negative control: perturbing 1 pixel of input must alter split");
					const CrossKernelBoundResult rBadSigma = CompareCrossKernelV6V5Hw(yNom, scale, B, nominalParams, badSigmaU6, baseU5);
					Assert::IsFalse(rBadSigma.Ok(), L"negative control: perturbing G1 sigmaFine must fail CompareCrossKernelV6V5Hw");
					Assert::IsTrue(rBadSigma.splitViolations > 0u, L"negative control: perturbing G1 sigmaFine must violate split bound");
					Assert::IsTrue(rBadSigma.blockViolations > 0u, L"negative control: perturbing G1 sigmaFine must violate blocks bound");
					const CrossKernelBoundResult rOnePx = CompareCrossKernelV6V5Hw(yNom, scale, B, nominalParams, onePxU6, baseU5);
					Assert::IsFalse(rOnePx.Ok(), L"negative control: perturbing 1 pixel must fail CompareCrossKernelV6V5Hw");
					Assert::IsTrue(rOnePx.splitViolations > 0u, L"negative control: perturbing 1 pixel must violate split bound");
					if (storage == Storage::Compact)
						Assert::IsTrue(rOnePx.splitBViolations > 0u, L"negative control: perturbing 1 pixel must violate Compact splitB bound");
					if (storage == Storage::Compact)
					{
						const Product badLowBaseU6 = runOpts(texNom.tex, 0, scale, B, badLowBaseParams, o6, false);
						Assert::IsTrue(badLowBaseU6.ok, L"negative control badLowBaseU6 must succeed");
						Assert::IsFalse(SameBits(badLowBaseU6.b, baseU5.b),
							L"negative control: perturbing sigmaLow/sigmaBase must alter Compact splitB");
						Assert::IsFalse(SameBits(onePxU6.b, baseU5.b),
							L"negative control: perturbing 1 pixel of input must alter Compact splitB");
						const CrossKernelBoundResult rBadLowBase = CompareCrossKernelV6V5Hw(yNom, scale, B, nominalParams, badLowBaseU6, baseU5);
						Assert::IsFalse(rBadLowBase.Ok(), L"negative control: perturbing sigmaLow/sigmaBase must fail CompareCrossKernelV6V5Hw");
						Assert::IsTrue(rBadLowBase.splitBViolations > 0u, L"negative control: perturbing sigmaLow/sigmaBase must violate Compact splitB bound");
					}
				}
			}
		}

		// (1b) Negative control of the engagement check (P6-GRAIN-TESTS item 1), through production: unit6SingleG1 = true WITH a
		//      scratch arena is the documented private-path-only case, so Splitter::Begin runs Unit-5 instead (freeUnit6). That
		//      forced Unit-5 run must report no Unit-6 scratch, so unit6Engaged() is false: the assert in runOpts would catch
		//      it. Its output is bit-identical to Unit-5, which is why the old 0-ULP comparison alone could not.
		{
			const int nw = 137, nh = 91, B = 32;
			const double scale = B / 16.0;
			TexGuard texFb{ gpu, UploadLuma(gpu, MakePlane(nw, nh, 905u)) };
			Assert::IsNotNull(texFb.tex, L"forced Unit-5 negative control upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				VpSkeleton::PlTexBackend backend(gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
					GrainSplit::Gpu::Splitter::ArenaRequests(gpu, nw, nh, B, storage), VpSkeleton::Tier::T2)),
					L"forced Unit-5 negative control: arena Reserve");
				arena.BeginFrame();
				GrainSplit::Gpu::Options o5, o6Arena;
				o5.storage = storage; o5.unit6SingleG1 = false;
				o6Arena.storage = storage; o6Arena.unit6SingleG1 = true; o6Arena.arena = &arena;
				const Product forced = runOptsRaw(texFb.tex, 0, scale, B, nominalParams, o6Arena, false);
				const size_t forcedBytes = lastUnit6Bytes;
				const GrainSplit::Gpu::StatsPath forcedPath = lastStatsPath;
				Assert::IsTrue(forced.ok, Wide("forced Unit-5 (arena) run failed: " + forced.error).c_str());
				Assert::AreEqual(static_cast<size_t>(0), forcedBytes,
					L"negative control: the arena-forced Unit-5 run must report Unit6ScratchBytes() == 0");
				Assert::IsFalse(unit6Engaged(texFb.tex, forcedBytes),
					L"negative control: the engagement check must reject the arena-forced Unit-5 run");
				Assert::AreEqual(PathCode(ExpectedStatsPath(B, scale, nominalParams, false)), PathCode(forcedPath),
					L"negative control: the arena-forced run took a Unit-5 STATS path, not a Unit-6 one");
				const Product u5 = runOpts(texFb.tex, 0, scale, B, nominalParams, o5, false);
				Assert::IsTrue(sameProductBits(forced, u5),
					Wide("negative control: the forced Unit-5 run equals Unit-5 0-ULP (the old check passes it): " + diffReport(forced, u5)).c_str());
			}
		}

		// (2) Bit-exact 0-ULP parity across odd/non-block-aligned dimensions, Full & Compact, B == 32 (STATS32_G1V) and
		//     non-multiple / multi-chunk B in {8, 9, 16, 17, 64} (targeting the STATS_G1V chunk overlap guard and wide G1 radii).
		struct GeomCase { int w, h, B; double scale; };
		const GeomCase geomCases[] = {
			{ 137, 91, 8, 8.0 / 16.0 },
			{ 137, 91, 9, 9.0 / 16.0 },
			{ 137, 91, 16, 16.0 / 16.0 },
			{ 137, 91, 17, 17.0 / 16.0 },
			{ 137, 91, 32, 32.0 / 16.0 },
			{ 137, 91, 64, 64.0 / 16.0 },
			{ 257, 143, 8, 8.0 / 16.0 },
			{ 257, 143, 9, 9.0 / 16.0 },
			{ 257, 143, 16, 16.0 / 16.0 },
			{ 257, 143, 17, 17.0 / 16.0 },
			{ 257, 143, 17, 2.0 },          // 4K 21-tap Gaussian radius forced onto non-multiple B=17 chunked STATS_G1V
			{ 257, 143, 32, 32.0 / 16.0 },
			{ 65, 35, 9, 9.0 / 16.0 },
			{ 65, 35, 17, 17.0 / 16.0 },
			{ 65, 35, 32, 32.0 / 16.0 },
		};

		int lastW = 0, lastH = 0;
		Plane cachedPlane(1, 1);
		TexGuard rawTex(gpu, nullptr);
		for (size_t ci = 0; ci < sizeof(geomCases) / sizeof(geomCases[0]); ++ci)
		{
			const GeomCase& gc = geomCases[ci];
			if (gc.w != lastW || gc.h != lastH)
			{
				cachedPlane = MakePlane(gc.w, gc.h, 910u + static_cast<uint32_t>(gc.w * 3 + gc.h));
				rawTex.Reset(UploadLuma(gpu, cachedPlane));
				Assert::IsNotNull(rawTex.tex, L"geometry plane upload");
				lastW = gc.w;
				lastH = gc.h;
			}
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				GrainSplit::Gpu::Options o5, o6;
				o5.storage = storage; o5.unit6SingleG1 = false;
				o6.storage = storage; o6.unit6SingleG1 = true;

				const Product u5 = runOpts(rawTex.tex, 0, gc.scale, gc.B, nominalParams, o5, false);
				const Product u6 = runOpts(rawTex.tex, 0, gc.scale, gc.B, nominalParams, o6, false);
				if (!onHw)
				{
					if (!sameProductBits(u6, u5))
					{
						char hdr[192];
						std::snprintf(hdr, sizeof hdr, "Unit6 vs Unit5 %s %dx%d B=%d scale=%.4f MISMATCH: ",
							GrainSplit::Token(storage), gc.w, gc.h, gc.B, gc.scale);
						Assert::Fail(Wide(std::string(hdr) + diffReport(u6, u5)).c_str());
					}
				}
				const CrossKernelBoundResult r = CompareCrossKernelV6V5Hw(cachedPlane, gc.scale, gc.B, nominalParams, u6, u5);
				if (!r.Ok())
				{
					char hdr[192];
					std::snprintf(hdr, sizeof hdr, "Unit6 vs Unit5 %s %s %dx%d B=%d scale=%.4f MISMATCH: ",
						onHw ? "HW" : "WARP", GrainSplit::Token(storage), gc.w, gc.h, gc.B, gc.scale);
					Assert::Fail(Wide(std::string(hdr) + r.firstViolation).c_str());
				}
			}
		}

		// (3) Non-zero component (RG16 component 1 with uncorrelated noise in component 0) + Step(0..6) vs Compute() equivalence.
		const int stepCompCases[3][3] = { { 257, 143, 32 }, { 137, 91, 17 }, { 137, 91, 9 } };
		for (int ci = 0; ci < 3; ++ci)
		{
			const int w = stepCompCases[ci][0], h = stepCompCases[ci][1], B = stepCompCases[ci][2];
			const double scale = B / 16.0;
			const Plane y = MakePlane(w, h, 953u + static_cast<uint32_t>(ci * 13 + B));
			TexGuard rg{ gpu, UploadLumaInChannel1(gpu, y) };
			TexGuard r0{ gpu, UploadLuma(gpu, y) };
			Assert::IsNotNull(rg.tex, L"RG16 upload");
			Assert::IsNotNull(r0.tex, L"R16 upload");

			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				GrainSplit::Gpu::Options o5, o6;
				o5.storage = storage; o5.unit6SingleG1 = false;
				o6.storage = storage; o6.unit6SingleG1 = true;

				const Product u5R0 = runOpts(r0.tex, 0, scale, B, nominalParams, o5, false);
				const Product u5Comp1 = runOpts(rg.tex, 1, scale, B, nominalParams, o5, false);
				const Product u6R0 = runOpts(r0.tex, 0, scale, B, nominalParams, o6, false);
				const Product u6Comp1Compute = runOpts(rg.tex, 1, scale, B, nominalParams, o6, false);
				const Product u6Comp1Steps = runOpts(rg.tex, 1, scale, B, nominalParams, o6, true);
				const Product u6WrongComp0 = runOpts(rg.tex, 0, scale, B, nominalParams, o6, false);

				// Same-kernel comparisons remain 0-ULP bit-exact on BOTH WARP and hardware.
				Assert::IsTrue(sameProductBits(u5Comp1, u5R0),
					Wide("Unit5 RG16 component 1 vs Unit5 R16 component 0 mismatch: " + diffReport(u5Comp1, u5R0)).c_str());
				Assert::IsTrue(sameProductBits(u6Comp1Compute, u6R0),
					Wide("Unit6 RG16 component 1 vs Unit6 R16 component 0 mismatch: " + diffReport(u6Comp1Compute, u6R0)).c_str());
				Assert::IsTrue(sameProductBits(u6Comp1Steps, u6Comp1Compute),
					Wide("Unit6 Step(0..6) vs Compute mismatch: " + diffReport(u6Comp1Steps, u6Comp1Compute)).c_str());

				Assert::IsFalse(sameProductBits(u6WrongComp0, u5Comp1),
					L"negative control: RG16 component 0 carries distinct noise from component 1");
				if (!onHw)
				{
					Assert::IsTrue(sameProductBits(u6Comp1Compute, u5Comp1),
						Wide("Unit6 RG16 component 1 Compute vs Unit5 mismatch: " + diffReport(u6Comp1Compute, u5Comp1)).c_str());
					Assert::IsTrue(sameProductBits(u6Comp1Compute, u5R0),
						Wide("Unit6 RG16 component 1 Compute vs Unit5 R16 component 0 mismatch: " + diffReport(u6Comp1Compute, u5R0)).c_str());
				}
				const CrossKernelBoundResult rWrong = CompareCrossKernelV6V5Hw(y, scale, B, nominalParams, u6WrongComp0, u5Comp1);
				Assert::IsFalse(rWrong.Ok(),
					L"negative control: RG16 component 0 distinct noise must fail CompareCrossKernelV6V5Hw");
				Assert::IsTrue(rWrong.splitViolations > 0u && rWrong.blockViolations > 0u,
					L"negative control: RG16 component 0 distinct noise must violate both split and blocks bounds");
				const CrossKernelBoundResult rComp1 = CompareCrossKernelV6V5Hw(y, scale, B, nominalParams, u6Comp1Compute, u5Comp1);
				Assert::IsTrue(rComp1.Ok(),
					Wide(std::string("Unit6 RG16 component 1 Compute vs Unit5 ") + (onHw ? "HW" : "WARP") + " mismatch: " + rComp1.firstViolation).c_str());
				const CrossKernelBoundResult rR0 = CompareCrossKernelV6V5Hw(y, scale, B, nominalParams, u6Comp1Compute, u5R0);
				Assert::IsTrue(rR0.Ok(),
					Wide(std::string("Unit6 RG16 component 1 Compute vs Unit5 R16 component 0 ") + (onHw ? "HW" : "WARP") + " mismatch: " + rR0.firstViolation).c_str());
			}
		}

		Logger::WriteMessage(onHw
			? "Unit-6 vs Unit-5 (HW): same-kernel 0-ULP + cross-kernel within derived IEEE-754 FP32 bound across Full/Compact, B={8,9,16,17,32,64}, odd dims, RG16 comp 1, and Step(0..6)"
			: "Unit-6 vs Unit-5: 0-ULP bit-exact across Full/Compact, B={8,9,16,17,32,64}, odd dims, RG16 comp 1, and Step(0..6)");
	}

	// Unit-6 cropped activeRect parity: letterbox + pillarbox bars (unaligned and aligned rects, luma and chroma) on a
	// pre-dirtied Splitter (whose private m_g1H / m_g1 already hold full-frame values from a prior uncropped run) must match
	// Unit-5 0-ULP both INSIDE the active picture rect AND INSIDE the letterbox/pillarbox bars.
	BEGIN_TEST_METHOD_ATTRIBUTE(V6SingleG1CroppedActiveRectMatchesUnit5InsideAndInBars)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V6SingleG1CroppedActiveRectMatchesUnit5InsideAndInBars)
	{
		using namespace GrainSplitV3GpuTestsNs;

		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();

		auto makeCroppedPlane = [](int w, int h, int ax0, int ay0, int ax1, int ay1, bool isChroma, uint32_t seed) -> Plane {
			Plane active = MakePlane(w, h, seed);
			Plane p(w, h);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const bool inside = (x >= ax0 && x < ax1 && y >= ay0 && y < ay1);
					if (inside)
					{
						if (isChroma)
							p.at(x, y) = std::round((std::min)(1023.0, (std::max)(0.0, 512.0 + 0.35 * (active.at(x, y) - 350.0))) * 64.0) / 64.0;
						else
							p.at(x, y) = active.at(x, y);
					}
					else
					{
						// Studio-black luma bar (64 codes + tiny deterministic dither) or neutral-chroma bar (512 codes).
						const double dither = isChroma ? 0.0 : (((x * 7 + y * 13) % 3 == 0) ? (1.0 / 64.0) : 0.0);
						p.at(x, y) = (isChroma ? 512.0 : 64.0) + dither;
					}
				}
			}
			return p;
		};

		struct CropCase
		{
			int w, h;
			int ax0, ay0, ax1, ay1;
			int B;
			bool isChroma;
		};
		const CropCase cases[] = {
			{ 257, 143, 19, 13, 233, 127, 32, false },
			{ 257, 143, 19, 13, 233, 127, 17, false },
			{ 137, 91, 11, 9, 123, 79, 32, true },
			{ 137, 91, 11, 9, 123, 79, 9, true },
			{ 320, 180, 32, 24, 288, 156, 32, false },
			{ 320, 180, 32, 24, 288, 156, 16, false },
		};

		const GrainSplit::Params params{};
		const bool onHw = ExtendedRangeGpuProbe::OnHardwareGpu();
		auto wrapProduct = [](int w, int h, int bw, int bh, Storage storage,
			const std::vector<float>& a, const std::vector<float>& b, const std::vector<float>& blocks) -> Product {
			Product pr;
			pr.ok = true;
			pr.compact = (storage == Storage::Compact);
			pr.w = w; pr.h = h; pr.bw = bw; pr.bh = bh;
			pr.a = a; pr.b = b; pr.blocks = blocks;
			return pr;
		};
		for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci)
		{
			const CropCase& cc = cases[ci];
			const double scale = cc.B / 16.0;
			const Plane poisonFull = MakePlane(cc.w, cc.h, 1103u + static_cast<uint32_t>(ci));
			const Plane cropped = makeCroppedPlane(cc.w, cc.h, cc.ax0, cc.ay0, cc.ax1, cc.ay1, cc.isChroma, 1201u + static_cast<uint32_t>(ci));
			TexGuard poisonTex{ gpu, UploadLuma(gpu, poisonFull) };
			TexGuard cropTex{ gpu, UploadLuma(gpu, cropped) };
			Assert::IsNotNull(poisonTex.tex, L"poison full-frame upload");
			Assert::IsNotNull(cropTex.tex, L"cropped plane upload");

			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;

				// Clean Unit-5 reference on the cropped activeRect.
				GrainSplit::Gpu::Splitter refSplitter;
				SplitterGuard refGuard{ gpu, &refSplitter };
				GrainSplit::Gpu::Options o5;
				o5.storage = storage;
				o5.activeX0 = cc.ax0; o5.activeY0 = cc.ay0; o5.activeX1 = cc.ax1; o5.activeY1 = cc.ay1;
				o5.isChroma = cc.isChroma;
				o5.unit6SingleG1 = false;
				Assert::IsTrue(refSplitter.Compute(gpu, dev.dispatch, cropTex.tex, 0, kCodeUnit, scale, cc.B, params, o5),
					Wide("Unit5 cropped Compute failed: " + refSplitter.LastError()).c_str());
				Assert::AreEqual(static_cast<size_t>(0), refSplitter.Unit6ScratchBytes(), L"the cropped Unit-5 reference holds no Unit-6 scratch");
				Assert::AreEqual(PathCode(ExpectedStatsPath(cc.B, scale, params, false)), PathCode(refSplitter.LastStatsPath()),
					L"the cropped Unit-5 reference took the Unit-5 STATS variant its gate selects");
				const std::vector<float> refA = DownloadRGBA(gpu, dev.dispatch, refSplitter.Out().split);
				const std::vector<float> refB = storage == Storage::Compact ? DownloadRGBA(gpu, dev.dispatch, refSplitter.Out().splitB) : std::vector<float>{};
				const std::vector<float> refBlocks = DownloadRGBA(gpu, dev.dispatch, refSplitter.Out().blocks);
				// P-REPAIR B2 (rect-anchored lattice): the cropped blocks are the rect grid ceil(rw/B) x ceil(rh/B) from the rect
				// origin (they were the plane grid); the split stays plane-sized. Bar pixels map to the edge blocks of that grid.
				const int rectBw = (cc.ax1 - cc.ax0 + cc.B - 1) / cc.B, rectBh = (cc.ay1 - cc.ay0 + cc.B - 1) / cc.B;
				Assert::AreEqual(rectBw, refSplitter.Out().bw, L"B2: cropped Unit-5 bw = ceil(rw / B)");
				Assert::AreEqual(rectBh, refSplitter.Out().bh, L"B2: cropped Unit-5 bh = ceil(rh / B)");
				Assert::AreEqual(cc.w, refSplitter.Out().w, L"B2: cropped split stays plane width");
				Assert::AreEqual(cc.h, refSplitter.Out().h, L"B2: cropped split stays plane height");
				Assert::AreEqual(static_cast<size_t>(rectBw) * static_cast<size_t>(rectBh) * 4u, refBlocks.size(),
					L"B2: a fresh private Splitter's cropped blocks texture is the rect grid");
				const Product refProd = wrapProduct(cc.w, cc.h, rectBw, rectBh, storage, refA, refB, refBlocks);

				// Fresh un-poisoned Unit-6 reference on the cropped activeRect (same-kernel 0-ULP target on both WARP and hardware).
				GrainSplit::Gpu::Options o6 = o5;
				o6.unit6SingleG1 = true;
				GrainSplit::Gpu::Splitter cleanU6;
				SplitterGuard cleanU6Guard{ gpu, &cleanU6 };
				Assert::IsTrue(cleanU6.Compute(gpu, dev.dispatch, cropTex.tex, 0, kCodeUnit, scale, cc.B, params, o6),
					Wide("clean Unit6 cropped Compute failed: " + cleanU6.LastError()).c_str());
				Assert::AreEqual(static_cast<size_t>(2) * static_cast<size_t>(cc.w) * static_cast<size_t>(cc.h) * sizeof(float),
					cleanU6.Unit6ScratchBytes(), L"clean cropped Unit-6 run must hold exactly 2 * w * h * 4 B of Unit-6 scratch");
				Assert::AreEqual(PathCode(ExpectedStatsPath(cc.B, scale, params, true)), PathCode(cleanU6.LastStatsPath()),
					L"clean cropped Unit-6 run took the Unit-6 STATS variant its gate selects");
				Assert::AreEqual(rectBw, cleanU6.Out().bw, L"B2: clean cropped Unit-6 bw = ceil(rw / B)");
				Assert::AreEqual(rectBh, cleanU6.Out().bh, L"B2: clean cropped Unit-6 bh = ceil(rh / B)");
				const std::vector<float> cleanU6A = DownloadRGBA(gpu, dev.dispatch, cleanU6.Out().split);
				const std::vector<float> cleanU6B = storage == Storage::Compact ? DownloadRGBA(gpu, dev.dispatch, cleanU6.Out().splitB) : std::vector<float>{};
				const std::vector<float> cleanU6Blocks = DownloadRGBA(gpu, dev.dispatch, cleanU6.Out().blocks);

				// Same-input negative control (first case): omitting activeRect on the exact same cropped plane alters the output,
				// proving activeRect clamping/bar exclusion genuinely takes effect on this input.
				if (ci == 0)
				{
					GrainSplit::Gpu::Splitter uncroppedSplitter;
					SplitterGuard uncroppedGuard{ gpu, &uncroppedSplitter };
					GrainSplit::Gpu::Options oUncropped;
					oUncropped.storage = storage;
					oUncropped.isChroma = cc.isChroma;
					oUncropped.unit6SingleG1 = true;
					Assert::IsTrue(uncroppedSplitter.Compute(gpu, dev.dispatch, cropTex.tex, 0, kCodeUnit, scale, cc.B, params, oUncropped),
						Wide("uncropped negative control Compute failed: " + uncroppedSplitter.LastError()).c_str());
					const std::vector<float> uncA = DownloadRGBA(gpu, dev.dispatch, uncroppedSplitter.Out().split);
					const std::vector<float> uncB = storage == Storage::Compact ? DownloadRGBA(gpu, dev.dispatch, uncroppedSplitter.Out().splitB) : std::vector<float>{};
					const std::vector<float> uncBlocks = DownloadRGBA(gpu, dev.dispatch, uncroppedSplitter.Out().blocks);
					Assert::IsFalse(SameBits(uncA, refA) && SameBits(uncBlocks, refBlocks),
						L"negative control: cropped activeRect must differ from uncropped full-plane execution on the same texture");
					const Product uncProd = wrapProduct(cc.w, cc.h, uncroppedSplitter.Out().bw, uncroppedSplitter.Out().bh, storage, uncA, uncB, uncBlocks);
					const CrossKernelBoundResult rUnc = CompareCrossKernelV6V5Hw(cropped, scale, cc.B, params,
						cc.ax0, cc.ay0, cc.ax1, cc.ay1, cc.isChroma, uncProd, refProd);
					Assert::IsFalse(rUnc.Ok(),
						L"negative control: uncropped full-plane execution must fail CompareCrossKernelV6V5Hw against cropped reference");
					// Also verify pixel values alone differ (independent of block-grid size mismatch).
					const Product uncSameGrid = wrapProduct(cc.w, cc.h, rectBw, rectBh, storage, uncA, uncB, refBlocks);
					const CrossKernelBoundResult rUncPx = CompareCrossKernelV6V5Hw(cropped, scale, cc.B, params,
						cc.ax0, cc.ay0, cc.ax1, cc.ay1, cc.isChroma, uncSameGrid, refProd);
					Assert::IsFalse(rUncPx.Ok(),
						L"negative control: uncropped split pixels must fail CompareCrossKernelV6V5Hw even ignoring block grid size");
					Assert::IsTrue(rUncPx.activeViolations > 0u && rUncPx.barViolations > 0u,
						Wide("negative control: uncropped split pixels must violate both activeRect and bar bounds (active="
							+ std::to_string(rUncPx.activeViolations) + ", bar=" + std::to_string(rUncPx.barViolations) + ")").c_str());
				}

				// Unit-6 run on a pre-dirtied Splitter: first run an uncropped bright noisy frame so every texel of m_g1H and m_g1
				// (including bar coordinates) holds non-zero stale data, then run the cropped activeRect frame.
				GrainSplit::Gpu::Splitter u6Splitter;
				SplitterGuard u6Guard{ gpu, &u6Splitter };
				GrainSplit::Gpu::Options oPoison;
				oPoison.storage = storage;
				oPoison.unit6SingleG1 = true;
				Assert::IsTrue(u6Splitter.Compute(gpu, dev.dispatch, poisonTex.tex, 0, kCodeUnit, scale, cc.B, params, oPoison),
					Wide("Unit6 poison warmup failed: " + u6Splitter.LastError()).c_str());

				Assert::IsTrue(u6Splitter.Compute(gpu, dev.dispatch, cropTex.tex, 0, kCodeUnit, scale, cc.B, params, o6),
					Wide("Unit6 cropped Compute failed: " + u6Splitter.LastError()).c_str());
				// P6-GRAIN-TESTS item 1 (S03 N2, cropped variant): Unit-6 really ran (2 R32F planes x w x h x 4 B held; Unit-5
				// holds 0), so the comparison below is Unit-6 vs Unit-5 and not Unit-5 vs Unit-5.
				Assert::AreEqual(static_cast<size_t>(2) * static_cast<size_t>(cc.w) * static_cast<size_t>(cc.h) * sizeof(float),
					u6Splitter.Unit6ScratchBytes(), L"cropped Unit-6 run must hold exactly 2 * w * h * 4 B of Unit-6 scratch (engaged)");
				Assert::AreEqual(PathCode(ExpectedStatsPath(cc.B, scale, params, true)), PathCode(u6Splitter.LastStatsPath()),
					L"cropped Unit-6 run took the Unit-6 STATS variant its gate selects");
				const std::vector<float> gotA = DownloadRGBA(gpu, dev.dispatch, u6Splitter.Out().split);
				const std::vector<float> gotB = storage == Storage::Compact ? DownloadRGBA(gpu, dev.dispatch, u6Splitter.Out().splitB) : std::vector<float>{};
				const std::vector<float> gotBlocks = DownloadRGBA(gpu, dev.dispatch, u6Splitter.Out().blocks);
				Assert::AreEqual(rectBw, u6Splitter.Out().bw, L"B2: cropped Unit-6 bw = ceil(rw / B) after an uncropped run");
				Assert::AreEqual(rectBh, u6Splitter.Out().bh, L"B2: cropped Unit-6 bh = ceil(rh / B) after an uncropped run");

				Assert::AreEqual(refA.size(), gotA.size(), L"cropped split size");
				Assert::AreEqual(refB.size(), gotB.size(), L"cropped splitB size");
				Assert::AreEqual(refBlocks.size(), gotBlocks.size(), L"cropped blocks size");
				Assert::AreEqual(cleanU6A.size(), gotA.size(), L"clean Unit-6 split size");
				Assert::AreEqual(cleanU6B.size(), gotB.size(), L"clean Unit-6 splitB size");
				Assert::AreEqual(cleanU6Blocks.size(), gotBlocks.size(), L"clean Unit-6 blocks size");

				// Explicitly partition pixel-by-pixel verification into INSIDE activeRect vs INSIDE letterbox/pillarbox bars.
				// Same-kernel poisoned u6 vs fresh cleanU6 stays 0-ULP on BOTH WARP and hardware.
				size_t activePixels = 0, barPixels = 0, diffInActive = 0, diffInBars = 0, diffCleanActive = 0, diffCleanBars = 0;
				for (int py = 0; py < cc.h; ++py)
				{
					for (int px = 0; px < cc.w; ++px)
					{
						const size_t baseIdx = (static_cast<size_t>(py) * static_cast<size_t>(cc.w) + static_cast<size_t>(px)) * 4u;
						bool pxDiff = std::memcmp(&gotA[baseIdx], &refA[baseIdx], 4u * sizeof(float)) != 0;
						if (!pxDiff && storage == Storage::Compact)
							pxDiff = std::memcmp(&gotB[baseIdx], &refB[baseIdx], 4u * sizeof(float)) != 0;
						bool cleanDiff = std::memcmp(&gotA[baseIdx], &cleanU6A[baseIdx], 4u * sizeof(float)) != 0;
						if (!cleanDiff && storage == Storage::Compact)
							cleanDiff = std::memcmp(&gotB[baseIdx], &cleanU6B[baseIdx], 4u * sizeof(float)) != 0;
						if (px >= cc.ax0 && px < cc.ax1 && py >= cc.ay0 && py < cc.ay1)
						{
							++activePixels;
							if (pxDiff) ++diffInActive;
							if (cleanDiff) ++diffCleanActive;
						}
						else
						{
							++barPixels;
							if (pxDiff) ++diffInBars;
							if (cleanDiff) ++diffCleanBars;
						}
					}
				}
				Assert::IsTrue(activePixels > 0u && barPixels > 0u, L"both activeRect interior and letterbox/pillarbox bars must be non-empty");
				Assert::AreEqual(static_cast<size_t>(0), diffCleanActive,
					L"poisoned Unit-6 cropped activeRect must match fresh un-poisoned Unit-6 0-ULP inside the active picture rect");
				Assert::AreEqual(static_cast<size_t>(0), diffCleanBars,
					L"poisoned Unit-6 cropped activeRect must match fresh un-poisoned Unit-6 0-ULP inside the letterbox and pillarbox bars");
				Assert::IsTrue(SameBits(gotBlocks, cleanU6Blocks),
					L"poisoned Unit-6 cropped activeRect blocks must match fresh un-poisoned Unit-6 0-ULP");

				if (!onHw)
				{
					Assert::AreEqual(static_cast<size_t>(0), diffInActive,
						L"Unit-6 cropped activeRect must match Unit-5 0-ULP inside the active picture rect");
					Assert::AreEqual(static_cast<size_t>(0), diffInBars,
						L"Unit-6 cropped activeRect must match Unit-5 0-ULP inside the letterbox and pillarbox bars");
					Assert::IsTrue(SameBits(gotBlocks, refBlocks),
						L"Unit-6 cropped activeRect blocks must match Unit-5 0-ULP");
				}
				const Product gotProd = wrapProduct(cc.w, cc.h, rectBw, rectBh, storage, gotA, gotB, gotBlocks);
				const CrossKernelBoundResult r = CompareCrossKernelV6V5Hw(cropped, scale, cc.B, params,
					cc.ax0, cc.ay0, cc.ax1, cc.ay1, cc.isChroma, gotProd, refProd);
				Assert::IsTrue(r.activeChecked > 0u && r.barChecked > 0u, L"cropped cross-kernel check must cover both active rect and bars");
				Assert::AreEqual(static_cast<size_t>(0), r.activeViolations,
					Wide(std::string("Unit-6 cropped ") + (onHw ? "HW" : "WARP") + " activeRect mismatch vs Unit-5: " + r.firstViolation).c_str());
				Assert::AreEqual(static_cast<size_t>(0), r.barViolations,
					Wide(std::string("Unit-6 cropped ") + (onHw ? "HW" : "WARP") + " bars mismatch vs Unit-5: " + r.firstViolation).c_str());
				Assert::AreEqual(static_cast<size_t>(0), r.blockViolations,
					Wide(std::string("Unit-6 cropped ") + (onHw ? "HW" : "WARP") + " blocks mismatch vs Unit-5: " + r.firstViolation).c_str());
				Assert::IsTrue(r.Ok(), Wide(std::string("Unit-6 cropped ") + (onHw ? "HW" : "WARP") + " mismatch vs Unit-5: " + r.firstViolation).c_str());

				// Also verify stepped Step(0..6) on cropped activeRect (first case) matches fresh cleanU6 0-ULP everywhere
				// (and Unit-5 0-ULP on WARP / within derived FP32 bound on hardware).
				if (ci == 0)
				{
					Assert::IsTrue(u6Splitter.Compute(gpu, dev.dispatch, poisonTex.tex, 0, kCodeUnit, scale, cc.B, params, oPoison),
						L"Unit6 poison before stepped cropped run");
					for (uint32_t s = 0u; s < GrainSplit::Gpu::Splitter::StepCount(); ++s)
					{
						Assert::IsTrue(u6Splitter.Step(gpu, dev.dispatch, cropTex.tex, 0, kCodeUnit, scale, cc.B, params, o6, s),
							Wide("Unit6 cropped Step(" + std::to_string(s) + ") failed: " + u6Splitter.LastError()).c_str());
					}
					const std::vector<float> stepA = DownloadRGBA(gpu, dev.dispatch, u6Splitter.Out().split);
					const std::vector<float> stepB = storage == Storage::Compact ? DownloadRGBA(gpu, dev.dispatch, u6Splitter.Out().splitB) : std::vector<float>{};
					const std::vector<float> stepBlocks = DownloadRGBA(gpu, dev.dispatch, u6Splitter.Out().blocks);
					Assert::IsTrue(SameBits(stepA, cleanU6A) && SameBits(stepB, cleanU6B) && SameBits(stepBlocks, cleanU6Blocks),
						L"poisoned Unit-6 stepped Step(0..6) on cropped activeRect must match fresh un-poisoned Unit-6 0-ULP inside active rect, bars, and blocks");
					if (!onHw)
					{
						Assert::IsTrue(SameBits(stepA, refA) && SameBits(stepB, refB) && SameBits(stepBlocks, refBlocks),
							L"Unit-6 stepped Step(0..6) on cropped activeRect must match Unit-5 0-ULP inside active rect and bars");
					}
					const Product stepProd = wrapProduct(cc.w, cc.h, rectBw, rectBh, storage, stepA, stepB, stepBlocks);
					const CrossKernelBoundResult rs = CompareCrossKernelV6V5Hw(cropped, scale, cc.B, params,
						cc.ax0, cc.ay0, cc.ax1, cc.ay1, cc.isChroma, stepProd, refProd);
					Assert::IsTrue(rs.Ok() && rs.activeChecked > 0u && rs.barChecked > 0u,
						Wide(std::string("Unit-6 stepped Step(0..6) cropped ") + (onHw ? "HW" : "WARP") + " mismatch vs Unit-5: " + rs.firstViolation).c_str());
				}
			}
		}

		Logger::WriteMessage(onHw
			? "Unit-6 cropped activeRect (HW): poisoned vs cleanU6 0-ULP + cross-kernel vs Unit-5 within derived IEEE-754 FP32 bound inside active rect and bars (luma & chroma)"
			: "Unit-6 cropped activeRect: 0-ULP bit-exact inside active rect and inside letterbox/pillarbox bars (luma & chroma)");
	}

	// Unit-6 lifecycle, VRAM-accounting & ScratchArena transition safety:
	//   (0) Options{}.unit6SingleG1 defaults to false (zero unbudgeted live-lane VRAM growth), and WorkingBytes(..., false/true)
	//       accounts for the exact 2 * w * h * 4 B full-res R32F scratch (m_g1H + m_g1) on standard, odd, and degenerate sizes.
	//   (1) Mid-step Release(nullptr) and Release(gpu) right after Step(2) (after G1H + STATS*_G1V have allocated and written
	//       m_g1H and m_g1) cleanly reset m_g1H / m_g1, Unit6ScratchBytes(), and m_run so Step(3) / Step(6) fail visibly and
	//       subsequent runs on a fresh device recover 0-ULP bit-identically.
	//   (2) Switching the same Splitter across private Unit-6 (unit6SingleG1 = true) -> options.arena != nullptr -> private
	//       Unit-6 -> private Unit-5 (unit6SingleG1 = false) immediately drops Unit6ScratchBytes() from 2 * w * h * 4 to 0
	//       whenever Unit-6 is inactive, keeps the exact 4 arena acquires, never mis-binds stale m_g1H / m_g1, and stays 0-ULP.
	BEGIN_TEST_METHOD_ATTRIBUTE(V6SingleG1MidStepReleaseAndArenaTransitionSafety)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V6SingleG1MidStepReleaseAndArenaTransitionSafety)
	{
		using namespace GrainSplitV3GpuTestsNs;

		// (0) Default Options contract + WorkingBytes(..., unit6SingleG1) law (4K baseline, odd sizes, and degenerate guards).
		{
			const GrainSplit::Gpu::Options defaultOpts{};
			Assert::IsFalse(defaultOpts.unit6SingleG1,
				L"Options::unit6SingleG1 must default to false so live GrainSplitKernel keeps its pre-Unit-6 VRAM budget");

			constexpr uint64_t k4kBaselineBytes = 35397120ull;   // 2*1920*1080*8 + 480*272*16 + 120*68*16
			constexpr uint64_t k4kUnit6Delta = 2ull * 3840ull * 2160ull * 4ull;
			Assert::AreEqual(k4kBaselineBytes, GrainSplit::Gpu::WorkingBytes(3840, 2160, 32, 4),
				L"4-arg WorkingBytes(3840, 2160, 32, 4) must match exact pre-Unit-6 baseline");
			Assert::AreEqual(k4kBaselineBytes, GrainSplit::Gpu::WorkingBytes(3840, 2160, 32, 4, false),
				L"WorkingBytes(3840, 2160, 32, 4, false) must match exact pre-Unit-6 baseline");
			Assert::AreEqual(k4kBaselineBytes + k4kUnit6Delta, GrainSplit::Gpu::WorkingBytes(3840, 2160, 32, 4, true),
				L"WorkingBytes(3840, 2160, 32, 4, true) must add exact 2 * 3840 * 2160 * 4 bytes for m_g1H + m_g1");

			const uint64_t oddBase257 = GrainSplit::Gpu::WorkingBytes(257, 143, 17, 4, false);
			Assert::IsTrue(oddBase257 > 0ull, L"odd-size WorkingBytes baseline must be non-zero");
			Assert::AreEqual(oddBase257, GrainSplit::Gpu::WorkingBytes(257, 143, 17, 4),
				L"odd-size 4-arg WorkingBytes must default to unit6SingleG1 = false");
			Assert::AreEqual(oddBase257 + 2ull * 257ull * 143ull * 4ull,
				GrainSplit::Gpu::WorkingBytes(257, 143, 17, 4, true),
				L"odd-size WorkingBytes(257, 143, 17, 4, true) must add exact 2 * 257 * 143 * 4 bytes");

			const uint64_t oddBase137 = GrainSplit::Gpu::WorkingBytes(137, 91, 32, 4, false);
			Assert::IsTrue(oddBase137 > 0ull, L"odd-size 137x91 WorkingBytes baseline must be non-zero");
			Assert::AreEqual(oddBase137 + 2ull * 137ull * 91ull * 4ull,
				GrainSplit::Gpu::WorkingBytes(137, 91, 32, 4, true),
				L"odd-size WorkingBytes(137, 91, 32, 4, true) must add exact 2 * 137 * 91 * 4 bytes");

			Assert::AreEqual(static_cast<uint64_t>(0), GrainSplit::Gpu::WorkingBytes(0, 2160, 32, 4, true),
				L"degenerate w == 0 must return 0 even when unit6SingleG1 == true");
			Assert::AreEqual(static_cast<uint64_t>(0), GrainSplit::Gpu::WorkingBytes(3840, 0, 32, 4, true),
				L"degenerate h == 0 must return 0 even when unit6SingleG1 == true");
		}

		const int rw = 137, rh = 91;
		const size_t kRelU6Bytes = static_cast<size_t>(2) * static_cast<size_t>(rw) * static_cast<size_t>(rh) * sizeof(float);
		const Plane yRel = MakePlane(rw, rh, 1301u);
		const GrainSplit::Params params{};
		GrainSplit::Gpu::Options u6Full, u6Compact, u5Full, u5Compact;
		u6Full.storage = Storage::Full; u6Full.unit6SingleG1 = true;
		u6Compact.storage = Storage::Compact; u6Compact.unit6SingleG1 = true;
		u5Full.storage = Storage::Full; u5Full.unit6SingleG1 = false;
		u5Compact.storage = Storage::Compact; u5Compact.unit6SingleG1 = false;

		Product refFull32, refComp32, refFull17;
		Product refU6Full32, refU6Comp32, refU6Full17;
		const bool onHw = ExtendedRangeGpuProbe::OnHardwareGpu();
		auto captureProduct = [](GpuDevice& dev, GrainSplit::Gpu::Splitter& sp, Storage storage) -> Product {
			Product pr;
			const GrainSplit::Gpu::Frame& f = sp.Out();
			pr.ok = true;
			pr.compact = (storage == Storage::Compact);
			pr.w = f.w; pr.h = f.h; pr.bw = f.bw; pr.bh = f.bh;
			pr.a = DownloadRGBA(dev.Gpu(), dev.dispatch, f.split);
			if (pr.compact) pr.b = DownloadRGBA(dev.Gpu(), dev.dispatch, f.splitB);
			pr.blocks = DownloadRGBA(dev.Gpu(), dev.dispatch, f.blocks);
			return pr;
		};
		auto sameProdBits = [](const Product& x, const Product& y) -> bool {
			return SameBits(x.a, y.a) && SameBits(x.b, y.b) && SameBits(x.blocks, y.blocks);
		};
		GrainSplit::Gpu::Splitter survivingSplitter;   // survives dev1 destruction after Release(nullptr) past Step(2)
		Assert::AreEqual(static_cast<size_t>(0), survivingSplitter.Unit6ScratchBytes(),
			L"fresh Splitter must report Unit6ScratchBytes() == 0");

		// Phase 1: dev1 — run through Step(2) (executing G1H + STATS32_G1V so m_g1H and m_g1 are live), then Release(nullptr).
		{
			GpuDevice dev1;
			Assert::IsTrue(dev1.Create(), L"Could not create first libplacebo test device");
			pl_gpu gpu1 = dev1.Gpu();
			TexGuard tex1{ gpu1, UploadLuma(gpu1, yRel) };
			Assert::IsNotNull(tex1.tex, L"upload yRel on dev1");

			// Clean Unit-5 and Unit-6 baseline references + same-input positive control for uninterrupted Step(0..6) with unit6SingleG1 = true.
			{
				GrainSplit::Gpu::Splitter ctrl;
				SplitterGuard ctrlGuard{ gpu1, &ctrl };
				// Default Options{} run must keep Unit6ScratchBytes() == 0.
				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params),
					Wide("dev1 default Options Compute: " + ctrl.LastError()).c_str());
				Assert::AreEqual(static_cast<size_t>(0), ctrl.Unit6ScratchBytes(),
					L"default Compute() (unit6SingleG1 == false) must allocate 0 Unit-6 scratch bytes");

				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u5Full),
					Wide("dev1 refFull32: " + ctrl.LastError()).c_str());
				Assert::AreEqual(static_cast<size_t>(0), ctrl.Unit6ScratchBytes(),
					L"Unit-5 Full Compute must keep Unit6ScratchBytes() == 0");
				refFull32 = captureProduct(dev1, ctrl, Storage::Full);

				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full),
					Wide("dev1 refU6Full32: " + ctrl.LastError()).c_str());
				Assert::AreEqual(kRelU6Bytes, ctrl.Unit6ScratchBytes(),
					L"Unit-6 Full B=32 baseline must report 2 * w * h * 4 scratch bytes");
				Assert::AreEqual(PathCode(ExpectedStatsPath(32, 2.0, params, true)), PathCode(ctrl.LastStatsPath()),
					L"Unit-6 Full B=32 baseline took the Unit-6 STATS variant");
				refU6Full32 = captureProduct(dev1, ctrl, Storage::Full);

				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u5Compact),
					Wide("dev1 refComp32: " + ctrl.LastError()).c_str());
				refComp32 = captureProduct(dev1, ctrl, Storage::Compact);

				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Compact),
					Wide("dev1 refU6Comp32: " + ctrl.LastError()).c_str());
				Assert::AreEqual(kRelU6Bytes, ctrl.Unit6ScratchBytes(),
					L"Unit-6 Compact B=32 baseline must report 2 * w * h * 4 scratch bytes");
				Assert::AreEqual(PathCode(ExpectedStatsPath(32, 2.0, params, true)), PathCode(ctrl.LastStatsPath()),
					L"Unit-6 Compact B=32 baseline took the Unit-6 STATS variant");
				refU6Comp32 = captureProduct(dev1, ctrl, Storage::Compact);

				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u5Full),
					Wide("dev1 refFull17: " + ctrl.LastError()).c_str());
				refFull17 = captureProduct(dev1, ctrl, Storage::Full);

				Assert::IsTrue(ctrl.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u6Full),
					Wide("dev1 refU6Full17: " + ctrl.LastError()).c_str());
				Assert::AreEqual(kRelU6Bytes, ctrl.Unit6ScratchBytes(),
					L"Unit-6 Full B=17 baseline must report 2 * w * h * 4 scratch bytes");
				Assert::AreEqual(PathCode(ExpectedStatsPath(17, 17.0 / 16.0, params, true)), PathCode(ctrl.LastStatsPath()),
					L"Unit-6 Full B=17 baseline took the Unit-6 STATS variant");
				refU6Full17 = captureProduct(dev1, ctrl, Storage::Full);

				// Cross-kernel baseline check: 0-ULP on WARP, plus derived IEEE-754 FP32 bound on both WARP and hardware.
				if (!onHw)
				{
					Assert::IsTrue(sameProdBits(refU6Full32, refFull32), L"dev1 refU6Full32 matches refFull32 0-ULP");
					Assert::IsTrue(sameProdBits(refU6Comp32, refComp32), L"dev1 refU6Comp32 matches refComp32 0-ULP");
					Assert::IsTrue(sameProdBits(refU6Full17, refFull17), L"dev1 refU6Full17 matches refFull17 0-ULP");
				}
				const char* const backendTag = onHw ? "HW: " : "WARP: ";
				const CrossKernelBoundResult rFull32 = CompareCrossKernelV6V5Hw(yRel, 2.0, 32, params, refU6Full32, refFull32);
				Assert::IsTrue(rFull32.Ok(),
					Wide(std::string("dev1 refU6Full32 vs refFull32 within derived FP32 bound on ") + backendTag + rFull32.firstViolation).c_str());
				const CrossKernelBoundResult rComp32 = CompareCrossKernelV6V5Hw(yRel, 2.0, 32, params, refU6Comp32, refComp32);
				Assert::IsTrue(rComp32.Ok(),
					Wide(std::string("dev1 refU6Comp32 vs refComp32 within derived FP32 bound on ") + backendTag + rComp32.firstViolation).c_str());
				const CrossKernelBoundResult rFull17 = CompareCrossKernelV6V5Hw(yRel, 17.0 / 16.0, 17, params, refU6Full17, refFull17);
				Assert::IsTrue(rFull17.Ok(),
					Wide(std::string("dev1 refU6Full17 vs refFull17 within derived FP32 bound on ") + backendTag + rFull17.firstViolation).c_str());

				// Uninterrupted Unit-6 Step(0..6) positive control: Step(3)..Step(6) succeed when Release(nullptr) is NOT called.
				for (uint32_t s = 0u; s < GrainSplit::Gpu::Splitter::StepCount(); ++s)
				{
					Assert::IsTrue(ctrl.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full, s),
						Wide("dev1 uninterrupted Unit6 Step(" + std::to_string(s) + "): " + ctrl.LastError()).c_str());
				}
				Assert::AreEqual(kRelU6Bytes, ctrl.Unit6ScratchBytes(),
					L"Unit-6 stepped run must report Unit6ScratchBytes() == 2 * w * h * 4");
				const Product stepCtrl = captureProduct(dev1, ctrl, Storage::Full);
				Assert::IsTrue(sameProdBits(refU6Full32, stepCtrl),
					L"dev1 uninterrupted Unit-6 Step(0..6) matches refU6Full32 0-ULP");
				if (!onHw)
					Assert::IsTrue(sameProdBits(refFull32, stepCtrl),
						L"dev1 uninterrupted Unit-6 Step(0..6) matches Unit-5 reference 0-ULP");
			}

			// Populate all private textures including m_g1H and m_g1 via Compact Compute, then advance a stepped Full run
			// through Step(0), Step(1), AND Step(2) (where Unit-6 runs G1H + STATS32_G1V into m_g1H and m_g1).
			Assert::IsTrue(survivingSplitter.Compute(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Compact),
				Wide("survivingSplitter Unit6 Compact Compute on dev1: " + survivingSplitter.LastError()).c_str());
			Assert::AreEqual(kRelU6Bytes, survivingSplitter.Unit6ScratchBytes(),
				L"survivingSplitter Unit-6 Compact Compute must report 2 * w * h * 4 scratch bytes");
			Assert::IsTrue(survivingSplitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full, 0u),
				Wide("survivingSplitter Step(0): " + survivingSplitter.LastError()).c_str());
			Assert::IsTrue(survivingSplitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full, 1u),
				Wide("survivingSplitter Step(1): " + survivingSplitter.LastError()).c_str());
			Assert::IsTrue(survivingSplitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full, 2u),
				Wide("survivingSplitter Step(2) (G1H + STATS32_G1V): " + survivingSplitter.LastError()).c_str());
			Assert::AreEqual(kRelU6Bytes, survivingSplitter.Unit6ScratchBytes(),
				L"survivingSplitter after Step(2) holds 2 * w * h * 4 Unit-6 scratch bytes");

			// Release(nullptr) right after Step(2): must clear Out(), m_run (including g1H/g1), null m_g1H/m_g1, and zero Unit6ScratchBytes().
			survivingSplitter.Release(nullptr);
			Assert::AreEqual(static_cast<size_t>(0), survivingSplitter.Unit6ScratchBytes(),
				L"Release(nullptr) after Step(2) must zero Unit6ScratchBytes()");
			Assert::IsNull(survivingSplitter.Out().split, L"Release(nullptr) after Step(2) clears Out().split");
			Assert::IsNull(survivingSplitter.Out().splitB, L"Release(nullptr) after Step(2) clears Out().splitB");
			Assert::IsNull(survivingSplitter.Out().blocks, L"Release(nullptr) after Step(2) clears Out().blocks");
			Assert::AreEqual(static_cast<uint32_t>(0), survivingSplitter.Out().version, L"Release(nullptr) clears Out().version");

			Assert::IsFalse(survivingSplitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full, 3u),
				L"Step(3) after mid-step Release(nullptr) at Step(2) must fail");
			Assert::IsTrue(survivingSplitter.LastError().find("step out of order") != std::string::npos,
				Wide("expected 'step out of order' at Step(3), got: " + survivingSplitter.LastError()).c_str());
			Assert::IsFalse(survivingSplitter.Step(gpu1, dev1.dispatch, tex1.tex, 0, kCodeUnit, 2.0, 32, params, u6Full, 6u),
				L"Step(6) (APPLY16_NOG1) after mid-step Release(nullptr) must fail instead of reading nulled m_g1");
		}   // dev1 is now destroyed; any non-nulled m_g1H / m_g1 handle inside survivingSplitter would now dangle!

		// Phase 2: fresh dev2 — verify survivingSplitter recovers cleanly AND verify Private <-> Arena <-> Unit-5 transitions.
		{
			GpuDevice dev2;
			Assert::IsTrue(dev2.Create(), L"Could not create second libplacebo test device");
			pl_gpu gpu2 = dev2.Gpu();
			VpSkeleton::PlTexBackend backend(gpu2);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			SplitterGuard survivingGuard{ gpu2, &survivingSplitter };
			TexGuard texRel2{ gpu2, UploadLuma(gpu2, yRel) };
			Assert::IsNotNull(texRel2.tex, L"upload yRel on dev2");

			// (a) Recovery on fresh device across B=32 Full, B=32 Compact, B=17 Full, and mid-step Release(gpu2).
			Assert::IsTrue(survivingSplitter.Compute(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 2.0, 32, params, u6Full),
				Wide("dev2 Unit6 Full B=32 recovery failed: " + survivingSplitter.LastError()).c_str());
			Assert::AreEqual(kRelU6Bytes, survivingSplitter.Unit6ScratchBytes(),
				L"dev2 Unit-6 recovery must re-allocate 2 * w * h * 4 Unit-6 scratch bytes");
			const Product recFull32 = captureProduct(dev2, survivingSplitter, Storage::Full);
			Assert::IsTrue(sameProdBits(refU6Full32, recFull32),
				L"dev2 Unit-6 Full B=32 after Release(nullptr) must match dev1 refU6Full32 0-ULP");
			if (!onHw)
				Assert::IsTrue(sameProdBits(refFull32, recFull32),
					L"dev2 Unit-6 Full B=32 after Release(nullptr) must match dev1 reference 0-ULP");

			Assert::IsTrue(survivingSplitter.Compute(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 2.0, 32, params, u6Compact),
				Wide("dev2 Unit6 Compact B=32 recovery failed: " + survivingSplitter.LastError()).c_str());
			const Product recComp32 = captureProduct(dev2, survivingSplitter, Storage::Compact);
			Assert::IsTrue(sameProdBits(refU6Comp32, recComp32),
				L"dev2 Unit-6 Compact B=32 after Release(nullptr) must match dev1 refU6Comp32 0-ULP");
			if (!onHw)
				Assert::IsTrue(sameProdBits(refComp32, recComp32),
					L"dev2 Unit-6 Compact B=32 after Release(nullptr) must match dev1 reference 0-ULP");

			// Mid-step Release(gpu2) (non-null GPU) after Step(2) on B=17 (chunked STATS_G1V) also frees m_g1H/m_g1 cleanly and recovers.
			Assert::IsTrue(survivingSplitter.Step(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u6Full, 0u), L"dev2 B=17 Step(0)");
			Assert::IsTrue(survivingSplitter.Step(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u6Full, 1u), L"dev2 B=17 Step(1)");
			Assert::IsTrue(survivingSplitter.Step(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u6Full, 2u), L"dev2 B=17 Step(2)");
			Assert::AreEqual(kRelU6Bytes, survivingSplitter.Unit6ScratchBytes(), L"Unit6ScratchBytes live before Release(gpu2)");
			survivingSplitter.Release(gpu2);
			Assert::AreEqual(static_cast<size_t>(0), survivingSplitter.Unit6ScratchBytes(),
				L"Release(gpu2) must free m_g1H/m_g1 and zero Unit6ScratchBytes()");
			Assert::IsFalse(survivingSplitter.Step(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u6Full, 3u),
				L"Step(3) after mid-step Release(gpu2) at Step(2) must fail cleanly");
			Assert::IsTrue(survivingSplitter.Compute(gpu2, dev2.dispatch, texRel2.tex, 0, kCodeUnit, 17.0 / 16.0, 17, params, u6Full),
				Wide("dev2 B=17 recovery after Release(gpu2): " + survivingSplitter.LastError()).c_str());
			Assert::AreEqual(kRelU6Bytes, survivingSplitter.Unit6ScratchBytes(),
				L"Unit6ScratchBytes restored to 2 * w * h * 4 after recovery");
			const Product recFull17 = captureProduct(dev2, survivingSplitter, Storage::Full);
			Assert::IsTrue(sameProdBits(refU6Full17, recFull17),
				L"dev2 Unit-6 B=17 recovery after Release(gpu2) must match refU6Full17 0-ULP");
			if (!onHw)
				Assert::IsTrue(sameProdBits(refFull17, recFull17),
					L"dev2 Unit-6 B=17 recovery after Release(gpu2) must match reference 0-ULP");

			// (b) Private (unit6SingleG1 = true) -> ScratchArena -> Private (unit6SingleG1 = true) -> Private (unit6SingleG1 = false):
			//     Use two distinct planes of identical odd geometry (257x143) so if arena mode or unit6SingleG1 = false retained or
			//     mis-bound stale private m_g1H / m_g1 from planeA, Unit6ScratchBytes() or SameBits against refB would fail immediately.
			const int aw = 257, ah = 143;
			const size_t kArenaTestU6Bytes = static_cast<size_t>(2) * static_cast<size_t>(aw) * static_cast<size_t>(ah) * sizeof(float);
			const Plane planeA = MakePlane(aw, ah, 1401u);
			const Plane planeB = MakePlane(aw, ah, 1402u);
			TexGuard texA{ gpu2, UploadLuma(gpu2, planeA) };
			TexGuard texB{ gpu2, UploadLuma(gpu2, planeB) };
			Assert::IsNotNull(texA.tex, L"upload planeA");
			Assert::IsNotNull(texB.tex, L"upload planeB");

			GrainSplit::Gpu::Splitter transSplitter;
			SplitterGuard transGuard{ gpu2, &transSplitter };

			const int arenaEdges[2] = { 32, 17 };
			for (int bi = 0; bi < 2; ++bi)
			{
				const int B = arenaEdges[bi];
				const double scale = B / 16.0;
				for (int st = 0; st < 2; ++st)
				{
					const Storage storage = st == 0 ? Storage::Full : Storage::Compact;

					// Clean Unit-5 and Unit-6 baseline references for planeA and planeB.
					GrainSplit::Gpu::Splitter cleanRef;
					SplitterGuard cleanRefGuard{ gpu2, &cleanRef };
					GrainSplit::Gpu::Options oRef, oRefU6;
					oRef.storage = storage;
					oRef.unit6SingleG1 = false;
					oRefU6.storage = storage;
					oRefU6.unit6SingleG1 = true;
					Assert::IsTrue(cleanRef.Compute(gpu2, dev2.dispatch, texA.tex, 0, kCodeUnit, scale, B, params, oRef), L"refA Compute");
					const Product refA = captureProduct(dev2, cleanRef, storage);

					Assert::IsTrue(cleanRef.Compute(gpu2, dev2.dispatch, texB.tex, 0, kCodeUnit, scale, B, params, oRef), L"refB Compute");
					const Product refB = captureProduct(dev2, cleanRef, storage);

					Assert::IsTrue(cleanRef.Compute(gpu2, dev2.dispatch, texA.tex, 0, kCodeUnit, scale, B, params, oRefU6), L"refU6A Compute");
					Assert::AreEqual(kArenaTestU6Bytes, cleanRef.Unit6ScratchBytes(), L"refU6A holds 2 * w * h * 4 Unit-6 scratch bytes");
					Assert::AreEqual(PathCode(ExpectedStatsPath(B, scale, params, true)), PathCode(cleanRef.LastStatsPath()),
						L"refU6A took the Unit-6 STATS variant");
					const Product refU6A = captureProduct(dev2, cleanRef, storage);

					Assert::IsTrue(cleanRef.Compute(gpu2, dev2.dispatch, texB.tex, 0, kCodeUnit, scale, B, params, oRefU6), L"refU6B Compute");
					Assert::AreEqual(kArenaTestU6Bytes, cleanRef.Unit6ScratchBytes(), L"refU6B holds 2 * w * h * 4 Unit-6 scratch bytes");
					Assert::AreEqual(PathCode(ExpectedStatsPath(B, scale, params, true)), PathCode(cleanRef.LastStatsPath()),
						L"refU6B took the Unit-6 STATS variant");
					const Product refU6B = captureProduct(dev2, cleanRef, storage);

					if (!onHw)
					{
						Assert::IsTrue(sameProdBits(refU6A, refA), L"refU6A matches refA 0-ULP");
						Assert::IsTrue(sameProdBits(refU6B, refB), L"refU6B matches refB 0-ULP");
					}
					const char* const backendTag = onHw ? "HW: " : "WARP: ";
					const CrossKernelBoundResult rA = CompareCrossKernelV6V5Hw(planeA, scale, B, params, refU6A, refA);
					Assert::IsTrue(rA.Ok(),
						Wide(std::string("refU6A vs refA within derived FP32 bound on ") + backendTag + rA.firstViolation).c_str());
					const CrossKernelBoundResult rB = CompareCrossKernelV6V5Hw(planeB, scale, B, params, refU6B, refB);
					Assert::IsTrue(rB.Ok(),
						Wide(std::string("refU6B vs refB within derived FP32 bound on ") + backendTag + rB.firstViolation).c_str());

					// Negative control: planeA and planeB have distinct G1 and outputs at the exact same geometry.
					Assert::IsFalse(SameBits(refA.a, refB.a) || SameBits(refA.blocks, refB.blocks),
						L"negative control: planeA and planeB must produce distinct split and blocks (Unit-5)");
					Assert::IsFalse(SameBits(refU6A.a, refU6B.a) || SameBits(refU6A.blocks, refU6B.blocks),
						L"negative control: planeA and planeB must produce distinct split and blocks (Unit-6)");
					Assert::IsFalse(CompareCrossKernelV6V5Hw(planeA, scale, B, params, refU6B, refA).Ok(),
						L"negative control: planeB Unit-6 output must fail CompareCrossKernelV6V5Hw against planeA");
					Assert::IsFalse(CompareCrossKernelV6V5Hw(planeB, scale, B, params, refU6A, refB).Ok(),
						L"negative control: planeA Unit-6 output must fail CompareCrossKernelV6V5Hw against planeB");

					// Step 1: Private Unit-6 run on planeA (populates transSplitter's private m_g1H / m_g1 with planeA's G1).
					GrainSplit::Gpu::Options oPriv;
					oPriv.storage = storage;
					oPriv.arena = nullptr;
					oPriv.unit6SingleG1 = true;
					Assert::IsTrue(transSplitter.Compute(gpu2, dev2.dispatch, texA.tex, 0, kCodeUnit, scale, B, params, oPriv),
						Wide("transSplitter private Unit6 on planeA failed: " + transSplitter.LastError()).c_str());
					Assert::AreEqual(kArenaTestU6Bytes, transSplitter.Unit6ScratchBytes(),
						L"private Unit-6 on planeA must hold exact 2 * w * h * 4 Unit-6 scratch bytes");
					const Product step1 = captureProduct(dev2, transSplitter, storage);
					Assert::IsTrue(sameProdBits(refU6A, step1),
						L"private Unit-6 on planeA must match refU6A 0-ULP");
					if (!onHw)
						Assert::IsTrue(sameProdBits(refA, step1),
							L"private Unit-6 on planeA must match refA 0-ULP");

					// Step 2: Switch the SAME transSplitter to ScratchArena mode (keeping unit6SingleG1 = true) on planeB.
					Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(
						GrainSplit::Gpu::Splitter::ArenaRequests(gpu2, aw, ah, B, storage), VpSkeleton::Tier::T2)),
						L"arena Reserve for ArenaRequests (4 scratch textures)");
					arena.BeginFrame();
					const uint64_t beforeAcq = arena.Acquired();

					GrainSplit::Gpu::Options oArena;
					oArena.storage = storage;
					oArena.arena = &arena;
					oArena.unit6SingleG1 = true;
					Assert::IsTrue(transSplitter.Compute(gpu2, dev2.dispatch, texB.tex, 0, kCodeUnit, scale, B, params, oArena),
						Wide("transSplitter arena Compute after private Unit6 failed: " + transSplitter.LastError()).c_str());
					Assert::AreEqual(static_cast<size_t>(0), transSplitter.Unit6ScratchBytes(),
						L"switching to options.arena != nullptr must immediately destroy m_g1H/m_g1 and zero Unit6ScratchBytes()");
					Assert::IsFalse(transSplitter.ScratchShort(), L"arena transition must not report ScratchShort()");
					Assert::IsFalse(arena.FrameDecision().engaged, L"arena transition must not engage scratch_arena fallback");
					Assert::AreEqual(static_cast<uint64_t>(4), arena.Acquired() - beforeAcq,
						L"switching from private Unit-6 to options.arena must acquire the exact 4 arena textures (tmp, low, part, quiet)");
					Assert::IsTrue(sameProdBits(refB, captureProduct(dev2, transSplitter, storage)),
						L"arena Compute on planeB after private Unit-6 on planeA must match refB 0-ULP (no stale m_g1 mis-binding)");

					// Step 3: Switch the SAME transSplitter back to Private Unit-6 (Compute and Step(0..6)) on planeA.
					Assert::IsTrue(transSplitter.Compute(gpu2, dev2.dispatch, texA.tex, 0, kCodeUnit, scale, B, params, oPriv),
						Wide("transSplitter return to private Unit6 Compute failed: " + transSplitter.LastError()).c_str());
					Assert::AreEqual(kArenaTestU6Bytes, transSplitter.Unit6ScratchBytes(),
						L"returning from arena to private Unit-6 must restore Unit6ScratchBytes() == 2 * w * h * 4");
					const Product step3 = captureProduct(dev2, transSplitter, storage);
					Assert::IsTrue(sameProdBits(refU6A, step3),
						L"returning from arena to private Unit-6 Compute must match refU6A 0-ULP");
					if (!onHw)
						Assert::IsTrue(sameProdBits(refA, step3),
							L"returning from arena to private Unit-6 Compute must match refA 0-ULP");

					// Step 4: Switch the SAME transSplitter from unit6SingleG1 = true -> unit6SingleG1 = false (default private Unit-5)
					// on planeB: must immediately release m_g1H/m_g1 (Unit6ScratchBytes() == 0) and match refB 0-ULP.
					GrainSplit::Gpu::Options oPrivOff;
					oPrivOff.storage = storage;
					Assert::IsFalse(oPrivOff.unit6SingleG1, L"default Options::unit6SingleG1 is false");
					Assert::IsTrue(transSplitter.Compute(gpu2, dev2.dispatch, texB.tex, 0, kCodeUnit, scale, B, params, oPrivOff),
						Wide("transSplitter unit6SingleG1 true->false Compute failed: " + transSplitter.LastError()).c_str());
					Assert::AreEqual(static_cast<size_t>(0), transSplitter.Unit6ScratchBytes(),
						L"switching unit6SingleG1 from true to false must immediately free m_g1H/m_g1 and drop Unit6ScratchBytes() to 0");
					Assert::IsTrue(sameProdBits(refB, captureProduct(dev2, transSplitter, storage)),
						L"Compute after switching unit6SingleG1 true->false on planeB must match refB 0-ULP");

					// Step 5: Re-enable private Unit-6 via Step(0..6) on planeA (restores 2 * w * h * 4), then switch off Unit-6 via
					// Step(0..6) on planeB (proving Step(0) immediately frees m_g1H/m_g1 and Step(0..6) matches refB 0-ULP).
					for (uint32_t s = 0u; s < GrainSplit::Gpu::Splitter::StepCount(); ++s)
					{
						Assert::IsTrue(transSplitter.Step(gpu2, dev2.dispatch, texA.tex, 0, kCodeUnit, scale, B, params, oPriv, s),
							Wide("transSplitter private Unit6 Step(" + std::to_string(s) + "): " + transSplitter.LastError()).c_str());
					}
					Assert::AreEqual(kArenaTestU6Bytes, transSplitter.Unit6ScratchBytes(),
						L"private Unit-6 Step(0..6) must allocate 2 * w * h * 4 Unit-6 scratch bytes");
					const Product step5a = captureProduct(dev2, transSplitter, storage);
					Assert::IsTrue(sameProdBits(refU6A, step5a),
						L"private Unit-6 Step(0..6) on planeA must match refU6A 0-ULP");
					if (!onHw)
						Assert::IsTrue(sameProdBits(refA, step5a),
							L"private Unit-6 Step(0..6) on planeA must match refA 0-ULP");

					for (uint32_t s = 0u; s < GrainSplit::Gpu::Splitter::StepCount(); ++s)
					{
						Assert::IsTrue(transSplitter.Step(gpu2, dev2.dispatch, texB.tex, 0, kCodeUnit, scale, B, params, oPrivOff, s),
							Wide("transSplitter Unit6->Unit5 Step(" + std::to_string(s) + "): " + transSplitter.LastError()).c_str());
						Assert::AreEqual(static_cast<size_t>(0), transSplitter.Unit6ScratchBytes(),
							L"Step(0..6) with unit6SingleG1 = false after Unit-6 must drop Unit6ScratchBytes() to 0 from Step(0) onward");
					}
					Assert::IsTrue(sameProdBits(refB, captureProduct(dev2, transSplitter, storage)),
						L"Step(0..6) after switching unit6SingleG1 true->false on planeB must match refB 0-ULP");
				}
			}

			// Final explicit Release(gpu2) check after re-arming Unit-6 once more.
			GrainSplit::Gpu::Options oFinalU6;
			oFinalU6.storage = Storage::Compact;
			oFinalU6.unit6SingleG1 = true;
			Assert::IsTrue(transSplitter.Compute(gpu2, dev2.dispatch, texA.tex, 0, kCodeUnit, 2.0, 32, params, oFinalU6),
				L"final Unit-6 Compute before Release");
			Assert::AreEqual(kArenaTestU6Bytes, transSplitter.Unit6ScratchBytes(),
				L"Unit6ScratchBytes live before final Release");
			transSplitter.Release(gpu2);
			Assert::AreEqual(static_cast<size_t>(0), transSplitter.Unit6ScratchBytes(),
				L"final Release(gpu2) must zero Unit6ScratchBytes()");
		}

		Logger::WriteMessage("Unit-6 lifecycle, WorkingBytes & Unit6ScratchBytes safety: default-OFF, WorkingBytes, Release, Arena, and true->false cleanup verified");
	}

	// R-B2-a (P-REPAIR B2): translation identity at 0 ULP. The same picture at an off-lattice origin (y0 = 138; x0 = 10) and at an
	// aligned origin (y0 = 128; x0 = 0) in the same plane: the crop blocks (all four channels) at (i, j), and the split texels at
	// every picture-relative pixel present in both planes (picture and bars), are bit-identical, in Full, Compact, both unit 6
	// and the CbCr pair. The grid is the rect grid ceil(rw / B) x ceil(rh / B). Red under the plane-anchored lattice.
	BEGIN_TEST_METHOD_ATTRIBUTE(B2CropSplitIsTranslationInvariantForEvenShifts)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(B2CropSplitIsTranslationInvariantForEvenShifts)
	{
		using namespace GrainSplitB2Ns;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		constexpr int W = 256, H = 320, B = 16;
		const double scale = B / 16.0;
		struct Case { int ax, ay, rx, ry, pw, ph; const char* name; };
		const Case cases[] = {
			{ 0, 138, 0, 128, 256, 152, "y0 138 vs 128" },
			{ 10, 128, 0, 128, 168, 152, "x0 10 vs 0" },
		};
		for (const Case& cs : cases)
		{
			Assert::IsTrue((cs.ax - cs.rx) % 2 == 0 && (cs.ay - cs.ry) % 2 == 0, L"precondition: even shifts (half-plane pairing)");
			for (const Mode& m : kModes)
			{
				TexGuard texA(gpu, m.pair
					? UploadPair(gpu, Placed(W, H, cs.ax, cs.ay, cs.pw, cs.ph, true, 71u), Placed(W, H, cs.ax, cs.ay, cs.pw, cs.ph, true, 72u))
					: UploadLuma(gpu, Placed(W, H, cs.ax, cs.ay, cs.pw, cs.ph, false, 70u)));
				TexGuard texR(gpu, m.pair
					? UploadPair(gpu, Placed(W, H, cs.rx, cs.ry, cs.pw, cs.ph, true, 71u), Placed(W, H, cs.rx, cs.ry, cs.pw, cs.ph, true, 72u))
					: UploadLuma(gpu, Placed(W, H, cs.rx, cs.ry, cs.pw, cs.ph, false, 70u)));
				Assert::IsNotNull(texA.tex, L"upload A");
				Assert::IsNotNull(texR.tex, L"upload R");
				const Result a = RunRect(dev, texA.tex, B, scale, RectOptions(m.storage, m.unit6, m.pair, cs.ax, cs.ay, cs.ax + cs.pw, cs.ay + cs.ph), m.pair);
				const Result r = RunRect(dev, texR.tex, B, scale, RectOptions(m.storage, m.unit6, m.pair, cs.rx, cs.ry, cs.rx + cs.pw, cs.ry + cs.ph), m.pair);
				Assert::IsTrue(a.ok, Wide(a.error).c_str());
				Assert::IsTrue(r.ok, Wide(r.error).c_str());
				for (int k = 0; k < a.n; ++k)
				{
					const Out& A = a.out[k];
					const Out& R = r.out[k];
					char tag[160];
					std::snprintf(tag, sizeof tag, "R-B2-a %s %s plane %d: ", cs.name, m.name, k);
					const std::wstring wt = Wide(tag);
					Assert::IsTrue(!A.a.empty() && !A.blocks.empty() && !R.a.empty() && !R.blocks.empty(), (wt + L"downloaded").c_str());
					Assert::AreEqual((cs.pw + B - 1) / B, A.bw, (wt + L"off-lattice bw = ceil(rw / B)").c_str());
					Assert::AreEqual((cs.ph + B - 1) / B, A.bh, (wt + L"off-lattice bh = ceil(rh / B)").c_str());
					Assert::AreEqual(A.bw, R.bw, (wt + L"same grid width at both origins").c_str());
					Assert::AreEqual(A.bh, R.bh, (wt + L"same grid height at both origins").c_str());
					const Diff d = CompareShifted(A, cs.ax, cs.ay, R, cs.rx, cs.ry, cs.pw, cs.ph);
					LogF((std::string(tag) + "blocks %.0f / %.0f differ, picture texels %.0f / %.0f, bar texels %.0f / %.0f").c_str(),
						double(d.blockDiff), double(d.blocks), double(d.inDiff), double(d.in), double(d.barDiff), double(d.bar));
					Assert::IsTrue(d.blocks > 0 && d.in > 0 && d.bar > 0, (wt + L"blocks, picture and bar texels compared").c_str());
					Assert::AreEqual(size_t(0), d.blockDiff, (wt + L"crop block (i, j) is bit-identical at both origins (N, e3, e1, e2)").c_str());
					Assert::AreEqual(size_t(0), d.inDiff, (wt + L"split at picture pixel (u, v) is bit-identical at both origins").c_str());
					Assert::AreEqual(size_t(0), d.barDiff, (wt + L"split at bar pixels (same relative position) is bit-identical").c_str());
					if (k == 0 && !m.pair && m.storage == Storage::Full && !m.unit6)
					{
						// Input property (not an expected value): horizontally adjacent picture blocks differ in N by >= 2x, so a
						// one-block misindex would be visible.
						int pairs = 0, strong = 0;
						for (int j = 0; j < R.bh; ++j)
							for (int i = 0; i + 1 < R.bw; ++i)
							{
								const double n0 = R.Block(i, j, 0), n1 = R.Block(i + 1, j, 0);
								++pairs;
								if ((std::max)(n0, n1) >= 2.0 * (std::max)((std::min)(n0, n1), kRelFloor)) ++strong;
							}
						LogF("  hashed picture: %.0f of %.0f adjacent block pairs differ in N by >= 2x", strong, pairs);
						Assert::IsTrue(strong * 4 >= pairs, L"control: the hashed picture makes neighbouring blocks differ in N (>= 2x)");
					}
				}
			}
		}
	}

	// R-B2-d (P-REPAIR B2): the CPU anchor for even origins. GrainSplit::Compute on the picture cut out of the plane (the rect
	// as its own plane) agrees with the GPU crop split within the V3GpuMatchesCpuReference budget, texel (u, v) with plane
	// pixel (x0 + u, y0 + v) and block (i, j) with CPU block (i, j). Negative control: a cut-out 6 rows lower (the old plane
	// lattice row 144 for y0 = 138) misses the block budget, so the budget sees a lattice shift on this picture.
	BEGIN_TEST_METHOD_ATTRIBUTE(B2CropSplitMatchesCpuOnTheCutOutAtEvenOrigins)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(B2CropSplitMatchesCpuOnTheCutOutAtEvenOrigins)
	{
		using namespace GrainSplitB2Ns;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		constexpr int W = 256, H = 320, B = 16;
		const double scale = B / 16.0;
		struct Case { int x0, y0, pw, ph; const char* name; };
		const Case cases[] = { { 0, 138, 256, 152, "y0 138" }, { 10, 128, 168, 152, "x0 10" } };
		for (const Case& cs : cases)
		{
			Assert::IsTrue(cs.x0 % 2 == 0 && cs.y0 % 2 == 0, L"precondition: even origin (R-B2-d excludes odd origins)");
			const GrainSplit::Split ref = GrainSplit::Compute(CutOut(cs.pw, cs.ph, false, 70u), scale, B);
			TexGuard texGuard(gpu, UploadLuma(gpu, Placed(W, H, cs.x0, cs.y0, cs.pw, cs.ph, false, 70u)));
			pl_tex tex = texGuard.tex;
			Assert::IsNotNull(tex, L"upload");
			for (int st = 0; st < 2; ++st)
			{
				const Storage storage = st == 0 ? Storage::Full : Storage::Compact;
				const Result res = RunRect(dev, tex, B, scale, RectOptions(storage, false, false, cs.x0, cs.y0, cs.x0 + cs.pw, cs.y0 + cs.ph), false);
				Assert::IsTrue(res.ok, Wide(res.error).c_str());
				const Out& g = res.out[0];
				char head[160];
				std::snprintf(head, sizeof head, "R-B2-d %s %s vs CPU cut-out %dx%d: ", cs.name, GrainSplit::Token(storage), cs.pw, cs.ph);
				const std::wstring tag = Wide(head);
				Assert::AreEqual(ref.bw, g.bw, (tag + L"crop grid width = the cut-out's").c_str());
				Assert::AreEqual(ref.bh, g.bh, (tag + L"crop grid height = the cut-out's").c_str());
				double worstS = 0, worstSrel = 0, worstBase = 0, worstF = 0;
				for (int v = 0; v < cs.ph; ++v)
					for (int u = 0; u < cs.pw; ++u)
					{
						const Texel t = g.At(cs.x0 + u, cs.y0 + v);
						const double r1 = ref.s1.at(u, v), r2 = ref.s2.at(u, v);
						const double e1 = std::fabs(t.s1 - r1), e2 = std::fabs(t.s2 - r2);
						if (std::fabs(r1) <= 64.0) worstS = (std::max)(worstS, e1); else worstSrel = (std::max)(worstSrel, e1 / std::fabs(r1));
						if (std::fabs(r2) <= 64.0) worstS = (std::max)(worstS, e2); else worstSrel = (std::max)(worstSrel, e2 / std::fabs(r2));
						worstBase = (std::max)(worstBase, std::fabs(t.base - ref.base.at(u, v)));
						worstF = (std::max)(worstF, std::fabs(t.f - ref.f.at(u, v)));
					}
				double worstN = 0, worstE3 = 0, worstE1 = 0, worstE2 = 0;
				for (int j = 0; j < ref.bh; ++j)
					for (int i = 0; i < ref.bw; ++i)
					{
						const size_t bi = static_cast<size_t>(j) * ref.bw + i;
						worstN = (std::max)(worstN, Rel(g.Block(i, j, 0), ref.N[bi]));
						worstE3 = (std::max)(worstE3, Rel(g.Block(i, j, 1), ref.e3[bi]));
						if (storage == Storage::Compact)
						{
							worstE1 = (std::max)(worstE1, Rel(g.Block(i, j, 2), ref.e1[bi]));
							worstE2 = (std::max)(worstE2, Rel(g.Block(i, j, 3), ref.e2[bi]));
						}
					}
				Logger::WriteMessage(head);
				LogF("  max |s1,s2| err %.5f codes (|s| <= 64), rel %.2e (|s| > 64), |base| err %.5f codes, |f| err %.6f", worstS, worstSrel, worstBase, worstF);
				LogF("  block rel err: N %.2e, e3 %.2e, e1 %.2e, e2 %.2e (floor %.0e codes^2)", worstN, worstE3, worstE1, worstE2, kRelFloor);
				Assert::IsTrue(worstS <= 0.05, (tag + L"|s1|,|s2| error within 0.05 code for |s| <= 64").c_str());
				Assert::IsTrue(worstSrel <= 1.0 / 1024.0, (tag + L"|s1|,|s2| relative error within 2^-10 above 64 codes").c_str());
				Assert::IsTrue(worstBase <= 0.05, (tag + L"max |base| error within 0.05 code").c_str());
				Assert::IsTrue(worstF <= 1.0 / 255.0, (tag + L"max |f| error within 1/255").c_str());
				Assert::IsTrue(worstN <= 1e-3, (tag + L"N relative error within 1e-3").c_str());
				Assert::IsTrue(worstE3 <= 1e-3, (tag + L"e3 relative error within 1e-3").c_str());
				if (storage == Storage::Compact)
				{
					Assert::IsTrue(worstE1 <= 1e-3, (tag + L"e1 relative error within 1e-3").c_str());
					Assert::IsTrue(worstE2 <= 1e-3, (tag + L"e2 relative error within 1e-3").c_str());
				}

				if (st == 0 && cs.y0 % B != 0)
				{
					// Negative control: the plane-lattice cut-out (picture rows from the next plane block edge) misses the budget.
					const int skip = (B - cs.y0 % B) % B;
					const GrainSplit::Split mis = GrainSplit::Compute(CutOut(cs.pw, cs.ph, false, 70u, skip), scale, B);
					double misN = 0;
					for (int j = 0; j < (std::min)(mis.bh, g.bh); ++j)
						for (int i = 0; i < (std::min)(mis.bw, g.bw); ++i)
							misN = (std::max)(misN, Rel(g.Block(i, j, 0), mis.N[static_cast<size_t>(j) * mis.bw + i]));
					LogF("  negative control: a cut-out %.0f rows lower: N rel err %.2e", skip, misN);
					Assert::IsTrue(skip == 6, L"precondition: y0 138 is 6 rows above the plane lattice row 144");
					Assert::IsTrue(misN > 1e-3, (tag + L"negative control: a misaligned cut-out fails the N budget").c_str());
				}
			}
		}
	}

	// R-B2-f (P-REPAIR B2): the uncropped split does not move. An empty rect (zeros) and the full-plane rect (0, 0, w, h) give
	// the same bytes (split, splitB, blocks) in Full, Compact, both unit 6 and the CbCr pair, on the plane grid ceil(w / B) x
	// ceil(h / B). The uncropped bytes and pass texts are pinned by the existing pins (V5ChunkedStatsEqualsUnit4 FNV pins,
	// WaveP3GpuParityTests::FullShaderFingerprintLockedAgainstDrift, GrainNodeTests); this test adds no pasted value.
	BEGIN_TEST_METHOD_ATTRIBUTE(B2UncroppedSplitIsTheSameForZerosAndTheFullRect)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(B2UncroppedSplitIsTheSameForZerosAndTheFullRect)
	{
		using namespace GrainSplitB2Ns;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		const int sizes[2][3] = { { 257, 143, 16 }, { 320, 180, 32 } };
		for (const auto& sz : sizes)
		{
			const int w = sz[0], h = sz[1], B = sz[2];
			for (const Mode& m : kModes)
			{
				TexGuard texGuard(gpu, m.pair ? UploadPair(gpu, Placed(w, h, 0, 0, w, h, true, 81u), Placed(w, h, 0, 0, w, h, true, 82u))
					: UploadLuma(gpu, Placed(w, h, 0, 0, w, h, false, 80u)));
				Assert::IsNotNull(texGuard.tex, L"upload");
				const Result z = RunRect(dev, texGuard.tex, B, B / 16.0, RectOptions(m.storage, m.unit6, m.pair, 0, 0, 0, 0), m.pair);
				const Result f = RunRect(dev, texGuard.tex, B, B / 16.0, RectOptions(m.storage, m.unit6, m.pair, 0, 0, w, h), m.pair);
				Assert::IsTrue(z.ok && f.ok, Wide(z.error + f.error).c_str());
				for (int k = 0; k < z.n; ++k)
				{
					const std::wstring tag = Wide(std::string("R-B2-f ") + m.name + " " + std::to_string(w) + "x" + std::to_string(h) + ": ");
					Assert::AreEqual((w + B - 1) / B, z.out[k].bw, (tag + L"uncropped bw = ceil(w / B)").c_str());
					Assert::AreEqual((h + B - 1) / B, z.out[k].bh, (tag + L"uncropped bh = ceil(h / B)").c_str());
					Assert::IsTrue(SameBits(z.out[k].a, f.out[k].a) && SameBits(z.out[k].b, f.out[k].b) && SameBits(z.out[k].blocks, f.out[k].blocks),
						(tag + L"the full-plane rect is the uncropped split, byte for byte").c_str());
				}
			}
		}
	}

	// C2 (R3 review s10, P-REPAIR B2: "odd origin = plane phase"). At odd rect origins (13; 21, the 1.85 bar) the crop split's
	// half-resolution low band (Frame::low = (Gb, G6), Options::keepLow) equals the UNCROPPED split's low band of the same plane at
	// the same half-res positions, 0 ULP, at every half sample farther than the DOWN / G6 reach from the rect edge: the half
	// plane pairs plane pixels (2q, 2q + 1) whatever the rect. The reach is derived from the law (GrainSplit::V3HalfRadius of
	// sigmaBase and sigmaLow at the scale), the compared region from the rect: no pasted numbers. Negative control: the uncropped
	// low band of the plane moved one full row (a one-half-pixel phase in half-res units: the rect-relative pairing (13, 14))
	// misses at most of the same points.
	BEGIN_TEST_METHOD_ATTRIBUTE(B2CropLowBandKeepsThePlaneHalfPhaseAtOddOrigins)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(B2CropLowBandKeepsThePlaneHalfPhaseAtOddOrigins)
	{
		using namespace GrainSplitB2Ns;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		constexpr int W = 256, H = 320, B = 16;
		const double scale = B / 16.0;
		const GrainSplit::Params params = GrainSplit::Params();
		// The low band's reach in half-res samples: the base Gaussian and the G6 Gaussian (summed: conservative whether G6 is
		// taken from the half plane or from Gb).
		const int reach = GrainSplit::V3HalfRadius(params.sigmaBase * scale) + GrainSplit::V3HalfRadius(params.sigmaLow * scale);
		LogF("C2: DOWN / G6 reach %.0f half samples", double(reach));
		const int origins[] = { 13, 21 };
		const Storage storages[] = { Storage::Full, Storage::Compact };
		for (int y0 : origins)
		{
			Assert::IsTrue(y0 % 2 == 1, L"precondition: an odd origin");
			const int y1 = H - y0, ph = y1 - y0;
			const Plane plane = Placed(W, H, 0, y0, W, ph, false, 90u);
			const Plane moved = Placed(W, H, 0, y0 - 1, W, ph, false, 90u);   // moved(x, y) = plane(x, y + 1)
			TexGuard texGuard(gpu, UploadLuma(gpu, plane));
			TexGuard texMovedGuard(gpu, UploadLuma(gpu, moved));
			pl_tex tex = texGuard.tex, texMoved = texMovedGuard.tex;
			Assert::IsTrue(tex != nullptr && texMoved != nullptr, L"upload");
			for (Storage storage : storages)
			{
				G::Options crop = RectOptions(storage, false, false, 0, y0, W, y1);
				crop.keepLow = true;
				G::Options whole = RectOptions(storage, false, false, 0, 0, 0, 0);
				whole.keepLow = true;
				const Result c = RunRect(dev, tex, B, scale, crop, false);
				const Result u = RunRect(dev, tex, B, scale, whole, false);
				const Result m = RunRect(dev, texMoved, B, scale, whole, false);
				Assert::IsTrue(c.ok && u.ok && m.ok, Wide(c.error + u.error + m.error).c_str());
				const Out& C = c.out[0];
				const Out& U = u.out[0];
				const Out& M = m.out[0];
				char head[160];
				std::snprintf(head, sizeof head, "C2 origin %d %s: ", y0, GrainSplit::Token(storage));
				const std::wstring tag = Wide(head);
				Assert::IsTrue(!C.low.empty() && !U.low.empty() && !M.low.empty(), (tag + L"Frame::low stamped (keepLow)").c_str());
				Assert::IsTrue(C.lowW == U.lowW && C.lowH == U.lowH && M.lowW == U.lowW && M.lowH == U.lowH,
					(tag + L"the crop low band is plane-sized (half-res of the plane)").c_str());
				// Half samples whose pair (2q, 2q + 1) lies inside the rect, then the reach inside that.
				const int qFirst = (y0 + 1) / 2, qLast = (y1 - 2) / 2;
				const int qy0 = qFirst + reach, qy1 = qLast - reach;
				const int qx0 = reach, qx1 = W / 2 - 1 - reach;
				size_t points = 0, diff = 0, ctlDiff = 0;
				for (int qy = qy0; qy <= qy1; ++qy)
					for (int qx = qx0; qx <= qx1; ++qx)
					{
						++points;
						diff += std::memcmp(C.Low(qx, qy), U.Low(qx, qy), 2 * sizeof(float)) != 0 ? 1 : 0;
						ctlDiff += std::memcmp(C.Low(qx, qy), M.Low(qx, qy), 2 * sizeof(float)) != 0 ? 1 : 0;
					}
				LogF((std::string(head) + "%.0f points (half rows %.0f..%.0f): %.0f differ from the uncropped low band; control %.0f").c_str(),
					double(points), double(qy0), double(qy1), double(diff), double(ctlDiff));
				Assert::IsTrue(points > 0, (tag + L"the rect has half samples beyond the reach").c_str());
				Assert::AreEqual(size_t(0), diff, (tag + L"crop low band (Gb, G6) == uncropped low band at the same plane half positions (0 ULP)").c_str());
				Assert::IsTrue(2 * ctlDiff > points, (tag + L"control: the one-row (half-phase) moved plane's low band differs at most points").c_str());
			}
		}
	}

	// C3 (R3 review s10, B2 x P-GRAIN-FASTPATH). A 2160-line crop (block edge and scale from the lane law: LevelGpu::ScaleForHeight,
	// Gpu::BlockFor) runs the Unit-5 whole-block STATS on the crop lattice: origin 276 (the 4K letterbox bar, off the B lattice)
	// against 266 (an even shift) gives bit-identical blocks and texels (Full and Compact), Splitter::LastStatsPath() == Whole32
	// on both. Its Chunked twin (StatsVariant::ChunkedOnly, LastStatsPath() == Chunked) is translation-identical too, and both are
	// held to the CPU law on the cut-out at the derived FP32 budget (CheckV3Bound).
	BEGIN_TEST_METHOD_ATTRIBUTE(B2Whole32CropStatsAreRectAnchoredAt2160Lines)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(B2Whole32CropStatsAreRectAnchoredAt2160Lines)
	{
		using namespace GrainSplitB2Ns;
		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();
		constexpr int W = 256, H = 2160, ya = 276, yr = 266;
		const double scale = GrainSplit::LevelGpu::ScaleForHeight(H);
		const int B = G::BlockFor(scale);
		const GrainSplit::Params params = GrainSplit::Params();
		const int ph = H - 2 * ya;
		Assert::IsTrue((ya - yr) % 2 == 0, L"precondition: an even shift");
		Assert::IsTrue(ya % B != 0, L"precondition: origin 276 is off the plane block lattice");
		Assert::IsTrue(ExpectedStatsPath(B, scale, params, false) == G::StatsPath::Whole32,
			L"precondition: the lane law's 2160-line block edge and scale select the Unit-5 Whole32 STATS");
		uint32_t seed = 96u;
		Plane cut;
		bool certified = false;
		for (uint32_t attempt = 0; attempt < 64u; ++attempt)
		{
			seed = 96u + attempt * 17u;
			cut = CutOut(W, ph, false, seed);
			if (VerifyFixtureCertified(cut, scale, B, params))
			{
				certified = true;
				break;
			}
		}
		Assert::IsTrue(certified, L"CutOut fixture certified by VerifyFixtureCertified");
		TexGuard texAGuard(gpu, UploadLuma(gpu, Placed(W, H, 0, ya, W, ph, false, seed)));
		TexGuard texRGuard(gpu, UploadLuma(gpu, Placed(W, H, 0, yr, W, ph, false, seed)));
		pl_tex texA = texAGuard.tex, texR = texRGuard.tex;
		Assert::IsTrue(texA != nullptr && texR != nullptr, L"upload");
		const Storage storages[] = { Storage::Full, Storage::Compact };
		const G::StatsVariant variants[] = { G::StatsVariant::Auto, G::StatsVariant::ChunkedOnly };
		for (Storage storage : storages)
			for (G::StatsVariant variant : variants)
			{
				const bool whole32 = variant == G::StatsVariant::Auto;
				char head[160];
				std::snprintf(head, sizeof head, "C3 %s %s, origins %d / %d: ", GrainSplit::Token(storage), whole32 ? "Whole32" : "Chunked", ya, yr);
				const std::wstring tag = Wide(head);
				G::Options oa = RectOptions(storage, false, false, 0, ya, W, ya + ph);
				G::Options orr = RectOptions(storage, false, false, 0, yr, W, yr + ph);
				oa.statsVariant = variant;
				orr.statsVariant = variant;
				const Result a = RunRect(dev, texA, B, scale, oa, false);
				const Result r = RunRect(dev, texR, B, scale, orr, false);
				Assert::IsTrue(a.ok && r.ok, Wide(a.error + r.error).c_str());
				const G::StatsPath want = whole32 ? G::StatsPath::Whole32 : G::StatsPath::Chunked;
				Assert::IsTrue(a.statsPath == want && r.statsPath == want, (tag + L"the cropped run took the expected STATS path").c_str());
				const Out& A = a.out[0];
				const Out& R = r.out[0];
				Assert::AreEqual((W + B - 1) / B, A.bw, (tag + L"bw = ceil(rw / B)").c_str());
				Assert::AreEqual((ph + B - 1) / B, A.bh, (tag + L"bh = ceil(rh / B)").c_str());
				const Diff d = CompareShifted(A, 0, ya, R, 0, yr, W, ph);
				LogF((std::string(head) + "blocks %.0f / %.0f differ, picture texels %.0f / %.0f, bar texels %.0f / %.0f").c_str(),
					double(d.blockDiff), double(d.blocks), double(d.inDiff), double(d.in), double(d.barDiff), double(d.bar));
				Assert::IsTrue(d.blocks > 0 && d.in > 0, (tag + L"blocks and picture texels compared").c_str());
				Assert::AreEqual(size_t(0), d.blockDiff, (tag + L"crop blocks bit-identical at both origins").c_str());
				Assert::AreEqual(size_t(0), d.inDiff, (tag + L"split at picture pixels bit-identical at both origins").c_str());
				Assert::AreEqual(size_t(0), d.barDiff, (tag + L"split at bar pixels bit-identical at both origins").c_str());
				const V3BoundResult bound = CheckV3Bound(cut, scale, B, params, CutOutProduct(A, 0, ya, W, ph));
				LogF((std::string(head) + "CheckV3Bound on the cut-out: %.0f checked, %.0f violations, worst ratio %.3f").c_str(),
					double(bound.checked), double(bound.violations), bound.worstRatio);
				Assert::IsTrue(bound.precondition, Wide(std::string(head) + "bound precondition: " + bound.preconditionMiss).c_str());
				Assert::IsTrue(bound.checked > 0, (tag + L"the bound checked values").c_str());
				Assert::AreEqual(size_t(0), bound.violations, Wide(std::string(head) + "within the derived FP32 budget: " + bound.firstViolation).c_str());
			}
	}

	BEGIN_TEST_METHOD_ATTRIBUTE(V3GpuMatchesCpuConsumerRegionClassificationsAcrossClasses)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(V3GpuMatchesCpuConsumerRegionClassificationsAcrossClasses)
	{
		using namespace GrainSplitV3GpuTestsNs;


		GpuDevice dev;
		Assert::IsTrue(dev.Create(), L"Could not create the libplacebo test device");
		pl_gpu gpu = dev.Gpu();

		constexpr int w = 256, h = 144, B = 16;
		constexpr double scale = 1.0;
		RegionEvidence::Externals ex;
		RegionEvidence::FrameParams fp;
		fp.blockOverride = B;
		const RegionEvidence::DeriveParams dp;

		uint32_t majorityMask[static_cast<int>(Cls::Count)]{};
		for (int ci = 0; ci < static_cast<int>(Cls::Count); ++ci)
		{
			const Cls cls = static_cast<Cls>(ci);
			const Plane y = MakeClass(cls, w, h, 810u + static_cast<uint32_t>(ci));
			TexGuard texGuard(gpu, UploadLuma(gpu, y));
			Assert::IsNotNull(texGuard.tex, L"upload synthetic class luma");

			const GrainSplit::Split cpuSplit = GrainSplit::Compute(y, scale, B);
			const RegionEvidence::Precursors cpuPrec = RegionEvidence::Compute(y, &cpuSplit, ex, fp);
			Assert::IsTrue(cpuPrec.HaveSplit(), L"CPU precursors must recognize valid split");

			const Product gpuFull = Run(dev, texGuard.tex, B, scale, Storage::Full);
			const Product gpuComp = Run(dev, texGuard.tex, B, scale, Storage::Compact);
			Assert::IsTrue(gpuFull.ok, Wide(gpuFull.error).c_str());
			Assert::IsTrue(gpuComp.ok, Wide(gpuComp.error).c_str());
			Assert::IsTrue(SameBits(gpuFull.blocks, gpuComp.blocks), L"Full and Compact block precursors are bit-identical");

			const Storage storages[2] = { Storage::Full, Storage::Compact };
			const Product* prods[2] = { &gpuFull, &gpuComp };
			for (int si = 0; si < 2; ++si)
			{
				const Product& gp = *prods[si];
				GrainSplit::Split gpuAsSplit;
				gpuAsSplit.w = w;
				gpuAsSplit.h = h;
				gpuAsSplit.B = B;
				gpuAsSplit.bw = gp.bw;
				gpuAsSplit.bh = gp.bh;
				gpuAsSplit.d1 = Plane(w, h);
				gpuAsSplit.d2 = Plane(w, h);
				gpuAsSplit.d3 = Plane(w, h);
				const size_t nb = static_cast<size_t>(gp.bw) * static_cast<size_t>(gp.bh);
				gpuAsSplit.N.resize(nb);
				gpuAsSplit.e3.resize(nb);
				gpuAsSplit.e1.resize(nb);
				gpuAsSplit.e2.resize(nb);
				for (size_t bi = 0; bi < nb; ++bi)
				{
					gpuAsSplit.N[bi] = gp.blocks[bi * 4u + 0u];
					gpuAsSplit.e3[bi] = gp.blocks[bi * 4u + 1u];
					gpuAsSplit.e1[bi] = gp.blocks[bi * 4u + 2u];
					gpuAsSplit.e2[bi] = gp.blocks[bi * 4u + 3u];
				}
				const RegionEvidence::Precursors gpuPrec = RegionEvidence::Compute(y, &gpuAsSplit, ex, fp);
				Assert::IsTrue(gpuPrec.HaveSplit(), L"GPU block precursors must satisfy SplitMatches");

				size_t matched = 0, total = 0;
				std::vector<uint32_t> masks;
				for (int by = 0; by < cpuPrec.grid.gh; ++by)
				{
					for (int bx = 0; bx < cpuPrec.grid.gw; ++bx)
					{
						const uint32_t cMask = Classify(dp, cpuPrec.Block(bx, by));
						const uint32_t gMask = Classify(dp, gpuPrec.Block(bx, by));
						if (cMask == gMask)
							++matched;
						++total;
						if (bx >= 1 && bx + 1 < cpuPrec.grid.gw && by >= 1 && by + 1 < cpuPrec.grid.gh)
							masks.push_back(gMask);
					}
				}
				const double agreeFrac = static_cast<double>(matched) / static_cast<double>(total);
				char line[256];
				std::snprintf(line, sizeof line, "AUD04-T71 class=%s storage=%s: %zu/%zu blocks agree (%.2f%%)",
					ClsName(cls), GrainSplit::Token(storages[si]), matched, total, agreeFrac * 100.0);
				Logger::WriteMessage(line);
				Assert::IsTrue(agreeFrac >= 0.98,
					Wide(std::string("GPU vs CPU RegionEvidence classification agreement < 98% on ") + ClsName(cls)).c_str());

				if (si == 0 && !masks.empty())
				{
					std::sort(masks.begin(), masks.end());
					uint32_t bestMask = masks[0];
					size_t bestRun = 1, curRun = 1;
					for (size_t k = 1; k < masks.size(); ++k)
					{
						if (masks[k] == masks[k - 1])
						{
							++curRun;
							if (curRun > bestRun) { bestRun = curRun; bestMask = masks[k]; }
						}
						else curRun = 1;
					}
					majorityMask[ci] = bestMask;
				}
			}
		}

		const uint32_t mFlat = majorityMask[static_cast<int>(Cls::Flat)];
		const uint32_t mTex = majorityMask[static_cast<int>(Cls::Texture)];
		const uint32_t mGrain3 = majorityMask[static_cast<int>(Cls::Grain3)];
		Assert::AreNotEqual(mFlat, mTex, L"Flat and Texture classes must produce distinct consumer flag bitmasks");
		Assert::AreNotEqual(mFlat, mGrain3, L"Flat and Grain3 classes must produce distinct consumer flag bitmasks");
		Assert::AreNotEqual(mTex, mGrain3, L"Texture and Grain3 classes must produce distinct consumer flag bitmasks");
	}
};
