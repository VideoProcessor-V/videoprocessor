// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 package E: three GPU defects (capability map s4.9 / design note s3 C20-C22) + r2/td-opt audit MEDIUM-4.
//   C20  VRAM governor: the late carry used the engine's governor id (kUserTemporalDetail). The one TD user now carries the
//        late carry as its first shed step; both budgets are accounted, nothing is overwritten, the shedding order is
//        late carry -> GPU chroma -> luma.
//   C21  td.maps GPU format: the contract (core\Products.h kTdMaps, TdMapsView.h) is 3 x RGBA16F per 16 px block. Every GPU
//        path writes / returns the contract format, a caller RGBA32F target is rejected visibly, the CPU tdMaps (the
//        specification) and the GPU texture agree within half rounding on all 12 fields, the VRAM estimate counts 24 B a block.
//   C22  zero-copy parity: the shipping ProcessFrameGpu with readbackCellDiagnostics = false against the CPU reference engine
//        and the CPU-staging ProcessFrame (readback on) at P0 = VpvTdV2Settings::ToTdV2Config(temporal_detail = on), on
//        Y, td.delta and td.maps, over multi-frame sequences (EB history, async counter summary, coverage-adaptive K).
//   MEDIUM-4  the same comparison with VarianceEstimator::FableEnergy (Antisymmetric, Full, MinGuarded) at RealTime and
//        MakeRealTime4k60Preset, plus the per-cell c export where the engine provides it.
// Synthetic fixtures only (no video pixels). WARP only.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>

#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/repair/temporal_detail/shared/TdMapsView.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2GpuLateCarry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace TdV2GpuDefectsENs
{
	using namespace TdV2;
	using namespace TdV2::Gpu;

	constexpr double kPi = 3.14159265358979323846;
	constexpr double kParityTol = 1e-3;        // TD v2 CPU/GPU twin tolerance (1e-3 of a 10-bit code, TdV2CpuGpuParityTests)
	constexpr double kRtSelfParityTol = 2e-3;  // RealTime self-parity tolerance (TdV2Pass3RedTeamTests)
	constexpr double kHalfRel = 1.0 / 1024.0;  // one half ulp relative (10-bit mantissa): covers round-to-nearest with margin
	constexpr float kHalfMax = 65504.0f;
	// SC-06 (enableNorm16RealTimeBands, 4K60 preset only; no CPU twin yet, lead 6 follow-up row): RG16 normalized band storage
	// quantises the bands, so the CPU reference differs from BOTH GPU paths by up to 0.14 codes on these fixtures (measured on
	// WARP 2026-11-29: Fable 0.038-0.070, current estimator up to 0.140; with norm16 off <= 4.3e-4). A NAMED envelope for the
	// CPU-vs-GPU pairs of the full 4K60 preset only; staging vs zero-copy stays at the 1e-3 twin tolerance.
	constexpr double kSc06Norm16Envelope = 0.2;

	static std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	static std::string Fmt(const char* fmt, double a = 0.0, double b = 0.0, double c = 0.0, double d = 0.0)
	{
		char buf[512];
		std::snprintf(buf, sizeof(buf), fmt, a, b, c, d);
		return std::string(buf);
	}

	static double MaxAbsDiff(const TdV2Plane& a, const TdV2Plane& b)
	{
		if (a.w != b.w || a.h != b.h || a.v.size() != b.v.size())
			return 1e30;
		double m = 0.0;
		for (size_t i = 0; i < a.v.size(); ++i)
			m = (std::max)(m, std::fabs(a.v[i] - b.v[i]));
		return m;
	}

	// ---- IEEE half helpers (test-local: the test checks the engine, it does not reuse it) ----
	static float HalfToFloat(uint16_t h)
	{
		const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
		uint32_t exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu, bits;
		if (exp == 0u)
		{
			if (man == 0u) bits = sign;
			else
			{
				int e = -1;
				do { man <<= 1; ++e; } while ((man & 0x400u) == 0u);
				bits = sign | (static_cast<uint32_t>(127 - 15 - e) << 23) | ((man & 0x3FFu) << 13);
			}
		}
		else if (exp == 0x1Fu) bits = sign | 0x7F800000u | (man << 13);
		else bits = sign | ((exp + 112u) << 23) | (man << 13);
		float f;
		std::memcpy(&f, &bits, 4);
		return f;
	}

	// Round-to-nearest-even float -> half -> float (the value an RGBA16F texel holds), saturating above kHalfMax like the writer.
	static float HalfRound(float f)
	{
		if (!std::isfinite(f))
			return f;
		const float a = std::fabs(f);
		if (a >= kHalfMax)
			return f < 0.0f ? -kHalfMax : kHalfMax;
		int e = 0;
		(void)std::frexp(a, &e);                  // a = m * 2^e, m in [0.5, 1)
		const int unbiased = (std::max)(e - 1, -14); // subnormal spacing below 2^-14
		const double q = std::ldexp(1.0, unbiased - 10);
		const double r = std::nearbyint(static_cast<double>(a) / q) * q;
		return static_cast<float>(f < 0.0f ? -r : r);
	}

	static bool IsHalfExact(float f) { return !std::isfinite(f) || HalfRound(f) == f; }

	// ---- WARP ----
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

	struct Tex
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		explicit Tex(pl_gpu g) : gpu(g) {}
		~Tex() { if (tex) pl_tex_destroy(gpu, &tex); }
		Tex(const Tex&) = delete;
		Tex& operator=(const Tex&) = delete;
	};

	static void MakeTex(pl_gpu gpu, Tex& t, int w, int h, VpSkeleton::TexFormat f, bool hostWritable = false)
	{
		const pl_fmt fmt = VpSkeleton::PlTexBackend::FindFormat(gpu, f);
		Assert::IsNotNull(fmt, L"WARP format missing");
		pl_tex_params tp{};
		tp.w = w;
		tp.h = h;
		tp.format = fmt;
		tp.sampleable = true;
		tp.storable = true;
		tp.host_readable = true;
		tp.host_writable = hostWritable;
		Assert::IsTrue(pl_tex_recreate(gpu, &t.tex, &tp), L"pl_tex_recreate");
	}

	static void UploadPlane(pl_gpu gpu, Tex& t, const TdV2Plane& p)
	{
		MakeTex(gpu, t, p.w, p.h, VpSkeleton::TexFormat::R32F, true);
		std::vector<float> buf(p.v.size());
		for (size_t i = 0; i < p.v.size(); ++i) buf[i] = static_cast<float>(p.v[i]);
		pl_tex_transfer_params tp{};
		tp.tex = t.tex;
		tp.ptr = buf.data();
		Assert::IsTrue(pl_tex_upload(gpu, &tp), L"upload");
	}

	// Downloads any float texture (16 or 32 bit components) as floats, `comps` per texel.
	static std::vector<float> DownloadAny(pl_gpu gpu, pl_tex tex, int& comps)
	{
		const pl_fmt f = tex->params.format;
		comps = f->num_components;
		const size_t n = static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * static_cast<size_t>(comps);
		std::vector<float> out(n, 0.0f);
		pl_tex_transfer_params tp{};
		tp.tex = tex;
		if (f->component_depth[0] == 16)
		{
			std::vector<uint16_t> hb(n, 0u);
			tp.ptr = hb.data();
			Assert::IsTrue(pl_tex_download(gpu, &tp), L"download");
			for (size_t i = 0; i < n; ++i) out[i] = HalfToFloat(hb[i]);
		}
		else
		{
			tp.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &tp), L"download");
		}
		return out;
	}

	static TdV2Plane DownloadPlaneX(pl_gpu gpu, pl_tex tex)
	{
		int comps = 0;
		const std::vector<float> buf = DownloadAny(gpu, tex, comps);
		TdV2Plane p(tex->params.w, tex->params.h, 0.0);
		for (size_t i = 0; i < p.v.size(); ++i) p.v[i] = static_cast<double>(buf[i * static_cast<size_t>(comps)]);
		return p;
	}

	static std::vector<TdMapsView::Block> DownloadMaps(pl_gpu gpu, pl_tex tex, int cw, int ch)
	{
		int comps = 0;
		const std::vector<float> buf = DownloadAny(gpu, tex, comps);
		Assert::AreEqual(4, comps, L"td.maps texture must have 4 components");
		std::vector<TdMapsView::Block> maps(static_cast<size_t>(cw * ch));
		for (int cy = 0; cy < ch; ++cy)
			for (int cx = 0; cx < cw; ++cx)
			{
				float packed[TdMapsView::kPlanes][4] = {};
				for (int pl = 0; pl < TdMapsView::kPlanes; ++pl)
					for (int c = 0; c < 4; ++c)
						packed[pl][c] = buf[((static_cast<size_t>(pl * ch + cy) * cw) + cx) * 4u + static_cast<size_t>(c)];
				maps[static_cast<size_t>(cy * cw + cx)] = TdMapsView::Unpack(packed);
			}
		return maps;
	}

	// ---- Fixtures (synthetic) ----
	static TdV2Plane AddUniformNoise(const TdV2Plane& p, double halfWidth, uint32_t seed)
	{
		TdV2Plane o = p;
		std::mt19937 rng(seed);
		std::uniform_real_distribution<double> d(-halfWidth, halfWidth);
		for (double& v : o.v) v += d(rng);
		return o;
	}

	static double PanSceneSample(double x, double y)
	{
		const double base = 460.0 + 85.0 * std::sin(2.0 * kPi * x / 67.0 + 0.3) * std::cos(2.0 * kPi * y / 59.0 - 0.2);
		const double mid = 24.0 * std::sin(2.0 * kPi * (x / 11.0 + y / 15.0) + 0.7);
		const double fine = 9.0 * std::cos(2.0 * kPi * (x / 3.1 - y / 3.7) + 1.1);
		return base + mid + fine;
	}

	// Spatially correlated film-like grain (3-tap smoothed Gaussian), amplitude ~sigma codes.
	static TdV2Plane GrainField(int w, int h, double sigma, uint32_t seed)
	{
		std::mt19937 rng(seed);
		std::normal_distribution<double> nd(0.0, 1.0);
		TdV2Plane g(w, h, 0.0), o(w, h, 0.0);
		for (double& v : g.v) v = nd(rng);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				double a = 0.0;
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx)
						a += g.at((std::min)(w - 1, (std::max)(0, x + dx)), (std::min)(h - 1, (std::max)(0, y + dy)));
				o.at(x, y) = sigma * a / 3.0;
			}
		return o;
	}

	// One sequence frame: the CPU input plus the planes it points at (owned here).
	struct SeqFrame
	{
		TdV2Plane cur, prev, next;
		CellMotionField prevMf, nextMf;
		bool hasPrev = false, hasNext = false;
		FrameProcessInput in;
		uint64_t prevSeq = kInvalidBandRingSeq, nextSeq = kInvalidBandRingSeq;
		std::vector<uint8_t> faceMask;   // optional per-cell face / non-rigid mask (empty = none)
	};
	using Sequence = std::vector<std::unique_ptr<SeqFrame>>;

	static void Wire(SeqFrame& f)
	{
		f.in.prevPeak = ReferenceInput{};
		f.in.nextPeak = ReferenceInput{};
		if (f.hasPrev) { f.in.prevPeak.cleanPlane = &f.prev; f.in.prevPeak.motion = &f.prevMf; }
		if (f.hasNext) { f.in.nextPeak.cleanPlane = &f.next; f.in.nextPeak.motion = &f.nextMf; }
		f.in.faceMask = f.faceMask.empty() ? nullptr : &f.faceMask;
	}

	// Fixture P (existing TdV2CpuGpuParityTests PanFixture shape): camera pan (1.5, 0.5) px/frame, distinct noisy refs,
	// letterbox bars, odd active-rect edges. Frames 1..4 move on; frame 5 is a cut (no refs, isCutOrSpanInvalid).
	static Sequence PanSequence()
	{
		Sequence s;
		const int w = 96, h = 64, cw = 6, ch = 4;
		const ActiveRect active{ 1, 5, 95, 59 };
		auto render = [&](double sx, double sy, double sigma, uint32_t seed, double top, double bot)
		{
			TdV2Plane p(w, h, 0.0);
			std::mt19937 rng(seed);
			std::normal_distribution<double> nd(0.0, sigma);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					if (y < active.y0) { p.at(x, y) = top; continue; }
					if (y >= active.y1) { p.at(x, y) = bot; continue; }
					p.at(x, y) = PanSceneSample(x - sx, y - sy) + nd(rng);
				}
			return p;
		};
		for (int t = 0; t < 5; ++t)
		{
			std::unique_ptr<SeqFrame> f(new SeqFrame());
			const double ox = 1.5 * t, oy = 0.5 * t;
			f->cur = render(ox + 1.5, oy + 0.5, 8.0, 7051u + 10u * t, 64.0, 72.0);
			f->in.seq = 705 + static_cast<uint64_t>(t);
			f->in.receivedY = f->cur;
			f->in.hasCleanSplit = true;
			f->in.cleanY = f->cur;
			f->in.activeRect = active;
			f->in.hasStepPrior = true;
			f->in.estimatedStepDelta = 24.0;
			f->in.deadZonePhi = kDeadZonePhiInter;
			f->in.zeroCoeffFraction = 0.35;
			if (t < 4)
			{
				f->prev = render(ox, oy, 1.5, 7052u + 10u * t, 130.0, 145.0);
				f->next = render(ox + 3.0, oy + 1.0, 1.5, 7053u + 10u * t, 135.0, 150.0);
				f->prevMf = CellMotionField::Uniform(cw, ch, -1.5, -0.5, -1.5, -0.5, RegionMotionClass::Camera);
				f->nextMf = CellMotionField::Uniform(cw, ch, +1.5, +0.5, +1.5, +0.5, RegionMotionClass::Camera);
				f->hasPrev = f->hasNext = true;
				f->prevSeq = 9000u + 2u * t;
				f->nextSeq = 9001u + 2u * t;
			}
			else
			{
				f->in.isCutOrSpanInvalid = true; // cut frame: no refs, carry reset
			}
			Wire(*f);
			s.push_back(std::move(f));
		}
		return s;
	}

	// Fixture G (new): 128 x 96 two-reference sequence with REAL motion (non-uniform per-cell vectors: a 2.25 px/frame pan
	// and a 16 x 16 cell block moving against it) and a correlated grain texture on the current frame, so the EB / pooling
	// branches see textured cells with different motion classes. Frame 0 is a seed (no refs), frames 1..5 are two-sided.
	static Sequence GrainMotionSequence()
	{
		Sequence s;
		const int w = 128, h = 96, cw = 8, ch = 6;
		auto scene = [&](double sx, double sy, double objX)
		{
			TdV2Plane p(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const bool inObj = (x >= 48 + objX && x < 80 + objX && y >= 32 && y < 64);
					p.at(x, y) = inObj ? 300.0 + 40.0 * std::sin(0.9 * (x - objX) + 0.4 * y) + 25.0 * std::cos(1.7 * y)
					                   : PanSceneSample(x - sx, y - sy);
				}
			return p;
		};
		for (int t = 0; t < 6; ++t)
		{
			std::unique_ptr<SeqFrame> f(new SeqFrame());
			const double sx = 2.25 * t, sy = 0.75 * t, ox = -1.0 * t;
			const TdV2Plane grain = GrainField(w, h, 3.0, 4100u + static_cast<uint32_t>(t));
			const TdV2Plane clean = scene(sx, sy, ox);
			f->cur = clean;
			for (size_t i = 0; i < f->cur.v.size(); ++i) f->cur.v[i] += grain.v[i];
			f->in.seq = 300 + static_cast<uint64_t>(t);
			f->in.receivedY = f->cur;
			f->in.hasCleanSplit = true;
			f->in.cleanY = AddUniformNoise(clean, 0.4, 4200u + static_cast<uint32_t>(t));
			f->in.retainedGrainVar.assign(static_cast<size_t>(cw * ch), 9.0 * 256.0 / 3.0);
			f->in.hasStepPrior = true;
			f->in.estimatedStepDelta = 12.0;
			f->in.deadZonePhi = kDeadZonePhiInter;
			f->in.zeroCoeffFraction = 0.2;
			f->in.frameRole = (t % 2) ? QualityPattern::FrameRole::NonReference : QualityPattern::FrameRole::Peak;
			if (t > 0)
			{
				f->prev = AddUniformNoise(scene(sx - 2.25, sy - 0.75, ox + 1.0), 1.0, 4300u + static_cast<uint32_t>(t));
				f->next = AddUniformNoise(scene(sx + 2.25, sy + 0.75, ox - 1.0), 1.0, 4400u + static_cast<uint32_t>(t));
				f->prevMf = CellMotionField::Uniform(cw, ch, -2.25, -0.75, -2.25, -0.75, RegionMotionClass::Camera);
				f->nextMf = CellMotionField::Uniform(cw, ch, +2.25, +0.75, +2.25, +0.75, RegionMotionClass::Camera);
				for (int cy = 2; cy < 4; ++cy)
					for (int cx = 3; cx < 5; ++cx)
					{
						const size_t c = static_cast<size_t>(cy * cw + cx);
						f->prevMf.vx[c] = +1.0; f->prevMf.vy[c] = 0.0; f->prevMf.cls[c] = RegionMotionClass::Object;
						f->nextMf.vx[c] = -1.0; f->nextMf.vy[c] = 0.0; f->nextMf.cls[c] = RegionMotionClass::Object;
					}
				f->hasPrev = f->hasNext = true;
				f->prevSeq = 8000u + 2u * t;
				f->nextSeq = 8001u + 2u * t;
			}
			Wire(*f);
			s.push_back(std::move(f));
		}
		return s;
	}

	// Fixture F (existing TdV2CpuGpuParityTests FeedFixture shape): left half optically defocused, right half sharp, still.
	static Sequence FeedSequence()
	{
		Sequence s;
		const int w = 128, h = 64, cw = 8, ch = 4;
		TdV2Plane sharp(w, h, 0.0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
			{
				const int qx = ((x + 8) / 16) & 1, qy = ((y + 8) / 16) & 1;
				sharp.at(x, y) = 512.0 + ((qx ^ qy) ? 200.0 : -200.0) + 18.0 * std::sin(1.48 * x - 0.82 * y) + 14.0 * std::cos(1.64 * y + 0.71 * x);
			}
		TdV2Plane scene = sharp;
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w / 2; ++x)
				scene.at(x, y) = 0.25 * (sharp.at((std::max)(0, x - 2), y) + sharp.at((std::min)(w - 1, x + 2), y) +
				                         sharp.at(x, (std::max)(0, y - 2)) + sharp.at(x, (std::min)(h - 1, y + 2)));
		for (int t = 0; t < 3; ++t)
		{
			std::unique_ptr<SeqFrame> f(new SeqFrame());
			f->prev = AddUniformNoise(scene, 1.5, 8101u + 3u * t);
			f->next = AddUniformNoise(scene, 1.5, 8102u + 3u * t);
			f->cur = AddUniformNoise(scene, 4.0, 8103u + 3u * t);
			f->prevMf = CellMotionField::Uniform(cw, ch, 0.0, 0.0, 0.0, 0.0, RegionMotionClass::Still);
			f->nextMf = f->prevMf;
			f->hasPrev = f->hasNext = true;
			f->prevSeq = 7000u + 2u * t;
			f->nextSeq = 7001u + 2u * t;
			f->in.seq = 1u + static_cast<uint64_t>(t);
			f->in.receivedY = f->cur;
			f->in.hasCleanSplit = true;
			f->in.cleanY = f->cur;
			f->in.hasStepPrior = true;
			f->in.estimatedStepDelta = 8.0;
			Wire(*f);
			s.push_back(std::move(f));
		}
		return s;
	}

	// Fixture D (TdV2FableEstimatorTests DeficitScene shape, moving): the current frame lost detail (L + 0.4 M + 0.2 H of the
	// master) while the two references carry it, under a 1.25 px/frame camera pan, so the Fable estimator repairs (non-vacuous).
	static Sequence DeficitSequence()
	{
		Sequence s;
		const int w = 96, h = 96, cw = 6, ch = 6;
		auto master = [&](double sx, double sy)
		{
			TdV2Plane p(w, h, 0.0);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					p.at(x, y) = PanSceneSample(x - sx, y - sy) + 12.0 * std::sin(2.0 * kPi * ((x - sx) / 2.7 + (y - sy) / 4.3));
			return p;
		};
		for (int t = 0; t < 4; ++t)
		{
			std::unique_ptr<SeqFrame> f(new SeqFrame());
			const double sx = 1.25 * t, sy = 0.5 * t;
			const TdV2Plane m = master(sx, sy);
			const ThreeBandPlanes mb = DecomposeActiveBands(m, ActiveRect::Full(w, h));
			f->cur = TdV2Plane(w, h, 0.0);
			for (size_t i = 0; i < f->cur.v.size(); ++i) f->cur.v[i] = mb.L.v[i] + 0.4 * mb.M.v[i] + 0.2 * mb.H.v[i];
			f->prev = AddUniformNoise(master(sx - 1.25, sy - 0.5), 1.0, 6100u + static_cast<uint32_t>(t));
			f->next = AddUniformNoise(master(sx + 1.25, sy + 0.5), 1.0, 6200u + static_cast<uint32_t>(t));
			f->prevMf = CellMotionField::Uniform(cw, ch, -1.25, -0.5, -1.25, -0.5, RegionMotionClass::Camera);
			f->nextMf = CellMotionField::Uniform(cw, ch, +1.25, +0.5, +1.25, +0.5, RegionMotionClass::Camera);
			f->hasPrev = f->hasNext = true;
			f->prevSeq = 6000u + 2u * t;
			f->nextSeq = 6001u + 2u * t;
			f->in.seq = 60 + static_cast<uint64_t>(t);
			if (t == 2)
			{
				// Two face / non-rigid cells: delta 0 there, td.maps still publishes their real detail (F4) on every path.
				f->faceMask.assign(static_cast<size_t>(cw * ch), 0u);
				f->faceMask[static_cast<size_t>(2 * cw + 2)] = 1u;
				f->faceMask[static_cast<size_t>(3 * cw + 3)] = 1u;
			}
			f->in.receivedY = f->cur;
			f->in.hasCleanSplit = true;
			f->in.cleanY = f->cur;
			Wire(*f);
			s.push_back(std::move(f));
		}
		return s;
	}

	// ---- P0: the VP-V defaults through the ONE production mapping, temporal_detail = on ----
	static Config P0Config()
	{
		VpvRenderer::Fields f;
		std::string problem;
		Assert::IsTrue(VpvTdV2Settings::Assign(f, *VpvTdV2Settings::Find("temporal_detail"), "on", problem), L"temporal_detail=on");
		std::string problems;
		const Config c = VpvTdV2Settings::ToTdV2Config(f, false, &problems);
		Assert::IsTrue(problems.empty(), W("P0 mapping problems: " + problems).c_str());
		Assert::IsTrue(c.mode == Mode::On, L"P0: TD on");
		return c;
	}

	// ---- three-way runner ----
	// Diagnostic knobs (defaults = the shipping zero-copy configuration): the band-ring keys (cleanSeq) and readback.
	static bool g_zcRingSeq = true;
	static bool g_zcReadback = false;
	static bool g_assert = true;
	struct WayOut
	{
		TdV2Plane y, delta;
		std::vector<TdMapsView::Block> maps;
		std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3> diagCellC;
		size_t saturated = 0;
		std::vector<uint8_t> focusChange;  // CPU and staging only (the zero-copy path keeps it on the GPU)
		uint64_t ringServed = 0, ringFallback = 0; // zero-copy band-ring counters (C22)
		double ms = 0.0;                           // zero-copy ProcessFrameGpu wall time on WARP (diagnostic only)
		bool ok = false;
	};

	struct FieldStats
	{
		double worst[TdMapsView::kFields] = {};
		float minV[TdMapsView::kFields], maxV[TdMapsView::kFields];
		FieldStats()
		{
			for (int i = 0; i < TdMapsView::kFields; ++i) { minV[i] = 1e30f; maxV[i] = -1e30f; }
		}
	};

	// |a - b| per td.maps field against the CPU specification `ref` (half-rounded and saturated like the writer).
	static double MapsDiff(const std::vector<TdMapsView::Block>& got, const std::vector<TdMapsView::Block>& ref, double tol,
	                       std::string& where, FieldStats* stats = nullptr, bool refIsCpu = true)
	{
		if (got.size() != ref.size())
		{
			where = "size " + std::to_string(got.size()) + " vs " + std::to_string(ref.size());
			return 1e30;
		}
		double worstExcess = 0.0;
		for (size_t c = 0; c < ref.size(); ++c)
			for (int f = 0; f < TdMapsView::kFields; ++f)
			{
				const float r = refIsCpu ? HalfRound(ref[c].f[f]) : ref[c].f[f];
				const float g = got[c].f[f];
				if (stats != nullptr)
				{
					stats->minV[f] = (std::min)(stats->minV[f], ref[c].f[f]);
					stats->maxV[f] = (std::max)(stats->maxV[f], ref[c].f[f]);
				}
				double d = std::fabs(static_cast<double>(g) - static_cast<double>(r));
				if (!std::isfinite(g) || !std::isfinite(r))
					d = (std::isfinite(g) == std::isfinite(r)) ? 0.0 : 1e30;
				if (f == TdMapsView::kBandMask && std::lround(g) != std::lround(r))
					d = 1e30;
				const double allow = tol + 2.0 * kHalfRel * std::fabs(static_cast<double>(r));
				if (stats != nullptr)
					stats->worst[f] = (std::max)(stats->worst[f], d);
				if (d - allow > worstExcess)
				{
					worstExcess = d - allow;
					where = std::string(TdMapsView::Name(f)) + " cell " + std::to_string(c) + Fmt(" got %.6g ref %.6g", g, r);
				}
			}
		return worstExcess;
	}

	class ThreeWay
	{
	public:
		ThreeWay(WarpContext& ctx, const Config& cfg)
			: ctx_(ctx), cfg_(cfg), cpu_(cfg), staging_(cfg), zc_(cfg),
			  outY_(ctx.gpu), outClean_(ctx.gpu), outDelta_(ctx.gpu), outMaps_(ctx.gpu),
			  rec_(ctx.gpu), clean_(ctx.gpu), prev_(ctx.gpu), next_(ctx.gpu) {}
		~ThreeWay()
		{
			staging_.Release(ctx_.gpu);
			zc_.Release(ctx_.gpu);
		}

		// Runs one frame through the three paths. exportDiag: the per-cell c export (TD_EXPORT_CELL_DIAG) on all three.
		void Run(const SeqFrame& f, bool exportDiag, WayOut& c, WayOut& s, WayOut& z)
		{
			FrameProcessInput in = f.in;
			in.exportCellDiagnostics = exportDiag;
			const int w = in.receivedY.w, h = in.receivedY.h;
			const int cellPx = cfg_.cellPx > 0 ? cfg_.cellPx : kCanonicalBlockPx;
			const int cw = (w + cellPx - 1) / cellPx, ch = (h + cellPx - 1) / cellPx;
			const TdV2Plane& curClean = in.hasCleanSplit ? in.cleanY : in.receivedY;

			// (i) CPU reference engine.
			const FrameProcessResult cr = cpu_.ProcessFrame(in);
			c.y = cr.outputY;
			c.delta = TdV2Plane(w, h, 0.0);
			for (size_t i = 0; i < c.delta.v.size(); ++i) c.delta.v[i] = cr.outputClean.v[i] - curClean.v[i];
			c.maps = cr.tdMaps;
			c.diagCellC = cr.diagCellC;
			c.focusChange = cr.focusChangeCells;
			c.ok = true;

			// (ii) CPU-staging ProcessFrame (readback forced on).
			const GpuProcessResult sr = staging_.ProcessFrame(ctx_.gpu, ctx_.dispatch, in, nullptr, nullptr);
			Assert::IsTrue(sr.succeeded, W("staging ProcessFrame failed: " + sr.lastError).c_str());
			s.y = sr.outputY;
			s.delta = sr.tdDelta;
			s.maps = sr.tdMaps;
			s.diagCellC = sr.diagCellC;
			s.saturated = sr.tdMapsResidualSaturatedCells;
			s.focusChange = sr.focusChangeCells;
			s.ok = true;

			// (iii) zero-copy ProcessFrameGpu, readbackCellDiagnostics = false (the shipping RealTime path).
			UploadPlane(ctx_.gpu, rec_, in.receivedY);
			UploadPlane(ctx_.gpu, clean_, curClean);
			MakeTex(ctx_.gpu, outY_, w, h, VpSkeleton::TexFormat::R32F);
			MakeTex(ctx_.gpu, outClean_, w, h, VpSkeleton::TexFormat::R32F);
			MakeTex(ctx_.gpu, outDelta_, w, h, VpSkeleton::TexFormat::RG32F);
			MakeTex(ctx_.gpu, outMaps_, cw, 3 * ch, VpSkeleton::TexFormat::RGBA16F); // the td.maps contract format
			GpuFrameInput gi{};
			gi.seq = in.seq;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = rec_.tex;
			gi.cleanYTex = clean_.tex;
			gi.hasCleanSplit = in.hasCleanSplit;
			gi.activeRect = in.activeRect;
			if (f.hasPrev)
			{
				UploadPlane(ctx_.gpu, prev_, f.prev);
				gi.prevPeak.cleanTex = prev_.tex;
				gi.prevPeak.motion = &f.prevMf;
				gi.prevPeak.cleanSeq = g_zcRingSeq ? f.prevSeq : kInvalidBandRingSeq;
			}
			if (f.hasNext)
			{
				UploadPlane(ctx_.gpu, next_, f.next);
				gi.nextPeak.cleanTex = next_.tex;
				gi.nextPeak.motion = &f.nextMf;
				gi.nextPeak.cleanSeq = g_zcRingSeq ? f.nextSeq : kInvalidBandRingSeq;
			}
			gi.retainedGrainVar = in.retainedGrainVar;
			gi.cellStepScale = in.cellStepScale;
			gi.hasStepPrior = in.hasStepPrior;
			gi.estimatedStepDelta = in.estimatedStepDelta;
			gi.deadZonePhi = in.deadZonePhi;
			gi.zeroCoeffFraction = in.zeroCoeffFraction;
			gi.transformIdentified8x8 = in.transformIdentified8x8;
			gi.isCutOrSpanInvalid = in.isCutOrSpanInvalid;
			gi.fadeKeep = in.fadeKeep;
			gi.frameRole = in.frameRole;
			gi.faceMask = in.faceMask;
			gi.exportCellDiagnostics = exportDiag;
			GpuFrameOutput go{};
			go.outputYTex = outY_.tex;
			go.outputCleanTex = outClean_.tex;
			go.tdDeltaTex = outDelta_.tex;
			go.tdMapsTex = outMaps_.tex;
			go.readbackCellDiagnostics = g_zcReadback;
			const auto t0 = std::chrono::steady_clock::now();
			const bool ok = zc_.ProcessFrameGpu(ctx_.gpu, ctx_.dispatch, gi, go, nullptr, nullptr);
			pl_gpu_finish(ctx_.gpu);
			z.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			z.ringServed = go.bandRingServedRefs;
			z.ringFallback = go.bandRingWarpFallbackRefs;
			Assert::IsTrue(ok && go.succeeded, W("zero-copy ProcessFrameGpu failed: " + go.lastError).c_str());
			z.y = DownloadPlaneX(ctx_.gpu, outY_.tex);
			z.delta = DownloadPlaneX(ctx_.gpu, outDelta_.tex);
			z.maps = DownloadMaps(ctx_.gpu, outMaps_.tex, cw, ch);
			z.diagCellC = go.diagCellC;
			z.saturated = go.tdMapsResidualSaturatedCells;
			z.ok = true;
		}

	private:
		WarpContext& ctx_;
		Config cfg_;
		TdV2ReferenceEngine cpu_;
		TdV2GpuEngine staging_;
		TdV2GpuEngine zc_;
		Tex outY_, outClean_, outDelta_, outMaps_, rec_, clean_, prev_, next_;
	};

	struct ParityReport
	{
		double yCS = 0, yCZ = 0, ySZ = 0, dCS = 0, dCZ = 0, dSZ = 0, mCS = 0, mCZ = 0, mSZ = 0, cDiag = 0, maxDelta = 0;
		std::string where;
	};

	static double DiagRel(const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& a,
	                      const std::array<std::array<std::vector<double>, kMaxBlendRefs>, 3>& b)
	{
		double worst = 0.0;
		for (int bd = 0; bd < 3; ++bd)
			for (int k = 0; k < kMaxBlendRefs; ++k)
			{
				if (a[bd][k].size() != b[bd][k].size())
					return 1e30;
				for (size_t i = 0; i < a[bd][k].size(); ++i)
				{
					const double x = a[bd][k][i], y = b[bd][k][i];
					if (std::isnan(x) || std::isnan(y))
					{
						if (std::isnan(x) != std::isnan(y)) return 1e30;
						continue;
					}
					worst = (std::max)(worst, std::fabs(x - y) / (std::max)(1e-6, (std::max)(std::fabs(x), std::fabs(y))));
				}
			}
		return worst;
	}

	// Runs a sequence through the three paths and asserts every frame within `tol` on Y, td.delta and td.maps.
	static ParityReport RunSequence(WarpContext& ctx, const Config& cfg, const Sequence& seq, double tol, const std::string& tag,
	                                bool exportDiag = false, FieldStats* stats = nullptr, double tolCpu = -1.0)
	{
		const double tolSZ = tol;
		if (tolCpu < 0.0) tolCpu = tol;
		ThreeWay tw(ctx, cfg);
		ParityReport rep;
		for (size_t t = 0; t < seq.size(); ++t)
		{
			WayOut c, s, z;
			tw.Run(*seq[t], exportDiag, c, s, z);
			const std::string ft = tag + " frame " + std::to_string(t);
			std::string w1, w2, w3;
			const double yCS = MaxAbsDiff(c.y, s.y), yCZ = MaxAbsDiff(c.y, z.y), ySZ = MaxAbsDiff(s.y, z.y);
			const double dCS = MaxAbsDiff(c.delta, s.delta), dCZ = MaxAbsDiff(c.delta, z.delta), dSZ = MaxAbsDiff(s.delta, z.delta);
			const double mCS = MapsDiff(s.maps, c.maps, tolCpu, w1, stats);
			const double mCZ = MapsDiff(z.maps, c.maps, tolCpu, w2);
			const double mSZ = MapsDiff(z.maps, s.maps, tolSZ, w3, nullptr, false);
			if (!w1.empty() || !w2.empty() || !w3.empty())
				Logger::WriteMessage((ft + " maps worst: C-S " + w1 + " | C-Z " + w2 + " | S-Z " + w3).c_str());
			Logger::WriteMessage((ft + Fmt(": Y |C-S| %.3g |C-Z| %.3g |S-Z| %.3g", yCS, yCZ, ySZ) +
			                      Fmt("; delta |C-S| %.3g |C-Z| %.3g |S-Z| %.3g", dCS, dCZ, dSZ) +
			                      Fmt("; maps excess C-S %.3g C-Z %.3g S-Z %.3g", mCS, mCZ, mSZ)).c_str());
			for (double v : c.delta.v) rep.maxDelta = (std::max)(rep.maxDelta, std::fabs(v));
			rep.yCS = (std::max)(rep.yCS, yCS); rep.yCZ = (std::max)(rep.yCZ, yCZ); rep.ySZ = (std::max)(rep.ySZ, ySZ);
			rep.dCS = (std::max)(rep.dCS, dCS); rep.dCZ = (std::max)(rep.dCZ, dCZ); rep.dSZ = (std::max)(rep.dSZ, dSZ);
			rep.mCS = (std::max)(rep.mCS, mCS); rep.mCZ = (std::max)(rep.mCZ, mCZ); rep.mSZ = (std::max)(rep.mSZ, mSZ);
			if (g_assert) Assert::IsTrue(yCS <= tolCpu && yCZ <= tolCpu && ySZ <= tolSZ,
				W(ft + Fmt(": outputY parity |C-S| %.6f |C-Z| %.6f |S-Z| %.6f (tol %.4f)", yCS, yCZ, ySZ, tolSZ)).c_str());
			if (g_assert) Assert::IsTrue(dCS <= tolCpu && dCZ <= tolCpu && dSZ <= tolSZ,
				W(ft + Fmt(": td.delta parity |C-S| %.6f |C-Z| %.6f |S-Z| %.6f (tol %.4f)", dCS, dCZ, dSZ, tolSZ)).c_str());
			if (g_assert) Assert::IsTrue(mCS <= 0.0, W(ft + ": td.maps staging vs CPU: " + w1).c_str());
			if (g_assert) Assert::IsTrue(mCZ <= 0.0, W(ft + ": td.maps zero-copy vs CPU: " + w2).c_str());
			if (g_assert) Assert::IsTrue(mSZ <= 0.0, W(ft + ": td.maps zero-copy vs staging: " + w3).c_str());
			if (g_assert) Assert::AreEqual(s.saturated, z.saturated, W(ft + ": F3 saturation counter staging vs zero-copy").c_str());
			if (exportDiag && !c.diagCellC[0][0].empty())
			{
				const double rCS = DiagRel(c.diagCellC, s.diagCellC), rCZ = DiagRel(c.diagCellC, z.diagCellC);
				rep.cDiag = (std::max)(rep.cDiag, (std::max)(rCS, rCZ));
				if (g_assert) Assert::IsTrue(rCS <= kRtSelfParityTol && rCZ <= kRtSelfParityTol,
					W(ft + Fmt(": per-cell c export rel |C-S| %.3g |C-Z| %.3g (tol %.3g)", rCS, rCZ, kRtSelfParityTol)).c_str());
			}
		}
		Logger::WriteMessage((tag + Fmt(": max |CPU delta| %.4f (non-vacuity)", rep.maxDelta)).c_str());
		return rep;
	}
}

TEST_CLASS(TdV2GpuDefectsETests)
{
public:
	// (a) C20: the engine and the late carry declared together: both budgets accounted under ONE kUserTemporalDetail user
	// (no id collision, nothing overwritten), and the governor sheds in the stated order: late carry -> GPU chroma -> luma.
	TEST_METHOD(E_C20_GovernorAccountsLateCarryAndEngineUnderOneUser)
	{
		using namespace TdV2GpuDefectsENs;
		using namespace VpSkeleton;
		const int w = 1920, h = 1080;
		const uint64_t lc = TdV2GpuLateCarryController::EstimatedPersistentVramBytes(w, h);
		Assert::IsTrue(lc > 0u, L"late-carry bytes");
		const VramUser base = TdV2GpuEngine::MakeVramUser(w, h, kCanonicalBlockPx, Preset::RealTime, true);
		const VramUser withLc = TdV2GpuEngine::MakeVramUser(w, h, kCanonicalBlockPx, Preset::RealTime, true,
			false, false, false, false, false, false, false, false, lc);
		Assert::IsTrue(base.levels.size() == 3u, L"engine user without late carry: [L+C, L, 0] (unchanged)");
		Assert::IsTrue(withLc.levels.size() == 4u, L"with late carry: [L+C+LC, L+C, L, 0]");
		Assert::AreEqual(static_cast<int>(kUserTemporalDetail), static_cast<int>(withLc.id));
		Assert::AreEqual(base.levels[0] + lc, withLc.levels[0], L"level 0 = engine + late carry");
		Assert::AreEqual(base.levels[0], withLc.levels[1], L"level 1 sheds the late carry first");
		Assert::AreEqual(base.levels[1], withLc.levels[2], L"level 2 sheds GPU chroma (luma only)");
		Assert::AreEqual(static_cast<uint64_t>(0u), withLc.levels[3], L"level 3 = off");
		Assert::IsTrue(withLc.levelText[1] != nullptr && std::string(withLc.levelText[1]).find("late carry") != std::string::npos,
			L"level 1 names the late carry");
		// The Config-aware helper carries the same step.
		const Config rt = MakePreset(Preset::RealTime, Mode::On);
		const VramUser cfgUser = TdV2GpuEngine::MakeVramUserForConfig(w, h, DeliveredChromaFormat::Yuv422, ChromaSubsampling::Yuv420,
			rt, false, false, lc);
		const VramUser cfgBase = TdV2GpuEngine::MakeVramUserForConfig(w, h, DeliveredChromaFormat::Yuv422, ChromaSubsampling::Yuv420, rt);
		Assert::AreEqual(cfgBase.levels[0] + lc, cfgUser.levels[0], L"ForConfig: level 0 includes the late carry");
		Assert::AreEqual(cfgBase.levels[0], cfgUser.levels[1], L"ForConfig: late carry sheds first");

		// The registry: one TD stage object (one owner) declares the one user; nothing is overwritten and the snapshot holds
		// both budgets. Negative control: a second declaration of the same (owner, id) replaces the first (why one user).
		VramUsers& reg = VramUsers::Instance();
		reg.ResetForTesting();
		int owner = 0;
		reg.Declare(&owner, withLc, withLc.levels[0]);
		VramUsers::Snapshot snap = reg.Take();
		Assert::AreEqual(size_t(1), snap.users.size(), L"one TD governor user");
		Assert::AreEqual(base.levels[0] + lc, snap.users[0].levels[0], L"snapshot level 0 = engine + late carry");
		Assert::AreEqual(base.levels[0] + lc, snap.heldBytes, L"held bytes = engine + late carry");
		VramUser lcOnly;
		lcOnly.id = kUserTemporalDetail;
		lcOnly.tier = Tier::T1;
		lcOnly.levels = { lc, 0 };
		lcOnly.levelText = { nullptr, nullptr };
		reg.Declare(&owner, lcOnly, lc);
		snap = reg.Take();
		Assert::AreEqual(lc, snap.heldBytes, L"negative control: a second same-id declaration of one owner overwrites the first");
		reg.ResetForTesting();

		// The governor plan: budget one byte short of the full need -> exactly the late carry is shed; one byte short of the
		// late-carry-off level -> chroma goes too; the status lines name each step.
		auto planAt = [&](uint64_t over) {
			GovernorInput gi;
			gi.card.vramBudgetBytes = 64ull << 30;
			gi.card.vramUsageBytes = 0;
			gi.headroom = kHeadroomMax;
			const uint64_t budget = GovernorBudget(gi.card, 0, gi.headroom);
			gi.transientBytes = budget - over;
			gi.users.push_back(withLc);
			return PlanVram(gi);
		};
		const GovernorPlan p1 = planAt(withLc.levels[0] - 1u);
		Assert::AreEqual(size_t(1), p1.Find(kUserTemporalDetail)->level, L"first shed step = late carry");
		Assert::IsTrue(!p1.lines.empty() && p1.lines[0].find("late carry off") != std::string::npos, W("status: " + (p1.lines.empty() ? std::string() : p1.lines[0])).c_str());
		const GovernorPlan p2 = planAt(withLc.levels[1] - 1u);
		Assert::AreEqual(size_t(2), p2.Find(kUserTemporalDetail)->level, L"second shed step = GPU chroma");
		Assert::IsTrue(p2.lines[0].find("luma only") != std::string::npos, W("status: " + p2.lines[0]).c_str());
		const GovernorPlan p0 = planAt(withLc.levels[0]);
		Assert::AreEqual(size_t(0), p0.Find(kUserTemporalDetail)->level, L"exact fit: nothing shed");
	}

	// (b) C21: the td.maps VRAM estimate counts the contract's 24 B per block, and the live allocation matches the estimate.
	BEGIN_TEST_METHOD_ATTRIBUTE(E_C21_Warp_TdMapsContractFormatEveryPath)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(E_C21_Warp_TdMapsContractFormatEveryPath)
	{
		using namespace TdV2GpuDefectsENs;
		WarpContext ctx;
		Assert::AreEqual(static_cast<uint64_t>(TdMapsView::kBytesPerBlock),
			static_cast<uint64_t>(3u * VpSkeleton::BytesPerTexel(VpSkeleton::TexFormat::RGBA16F)), L"contract: 3 x RGBA16F = 24 B a block");

		const Sequence pan = PanSequence();
		const FrameProcessInput& in = pan[0]->in;
		const int w = in.receivedY.w, h = in.receivedY.h, cw = 6, ch = 4;
		const Config ref = MakePreset(Preset::Reference, Mode::On);

		// Staging path: the returned tdMaps are what an RGBA16F texture holds (every value half-exact), within half rounding of
		// the CPU specification on all 12 fields. (Before C21 the GPU kept RGBA32F: values are not half-exact.)
		{
			const FrameProcessResult cpu = TdV2ReferenceEngine(ref).ProcessFrame(in);
			TdV2GpuEngine eng(ref);
			const GpuProcessResult gr = eng.ProcessFrame(ctx.gpu, ctx.dispatch, in, nullptr, nullptr);
			Assert::IsTrue(gr.succeeded, W(gr.lastError).c_str());
			size_t notHalf = 0;
			for (const TdMapsView::Block& b : gr.tdMaps)
				for (int f = 0; f < TdMapsView::kFields; ++f)
					notHalf += IsHalfExact(b.f[f]) ? 0u : 1u;
			Assert::AreEqual(size_t(0), notHalf, L"staging tdMaps must be read back from the contract RGBA16F texture");
			std::string where;
			FieldStats st;
			const double ex = MapsDiff(gr.tdMaps, cpu.tdMaps, kParityTol, where, &st);
			for (int f = 0; f < TdMapsView::kFields; ++f)
				Logger::WriteMessage((std::string("Reference pan F") + std::to_string(f) + " " + TdMapsView::Name(f) +
					Fmt(": CPU range [%.6g, %.6g], worst |GPU - half(CPU)| %.3g", st.minV[f], st.maxV[f], st.worst[f])).c_str());
			Assert::IsTrue(ex <= 0.0, W("staging tdMaps vs CPU (half rounding): " + where).c_str());
			// The estimate stays an upper bound of the live allocation (the internal td.maps texture is now 24 B a block).
			const uint64_t est = TdV2GpuEngine::EstimatedPersistentVramBytes(w, h, kCanonicalBlockPx, Preset::Reference);
			const uint64_t live = eng.AllocatedPersistentLumaVramBytes();
			Logger::WriteMessage(Fmt("Reference 96x64 staging: live persistent %.0f B, estimate %.0f B", static_cast<double>(live), static_cast<double>(est)).c_str());
			Assert::IsTrue(live <= est, L"live persistent bytes <= estimate");
			eng.Release(ctx.gpu);
		}

		// Zero-copy caller targets: RGBA16F accepted (normal, seed and cut frames); RGBA32F rejected visibly, never converted.
		auto runZc = [&](VpSkeleton::TexFormat mapsFmt, const FrameProcessInput& fin, bool withRefs, StandInRegistry& reg,
		                 TdV2GpuEngine& eng, Tex& maps, GpuFrameOutput& go)
		{
			Tex rec(ctx.gpu), prev(ctx.gpu), next(ctx.gpu), outY(ctx.gpu);
			UploadPlane(ctx.gpu, rec, fin.receivedY);
			MakeTex(ctx.gpu, outY, w, h, VpSkeleton::TexFormat::R32F);
			MakeTex(ctx.gpu, maps, cw, 3 * ch, mapsFmt, true);
			GpuFrameInput gi{};
			gi.seq = fin.seq;
			gi.w = w;
			gi.h = h;
			gi.receivedYTex = rec.tex;
			gi.cleanYTex = rec.tex;
			gi.hasCleanSplit = true;
			gi.activeRect = fin.activeRect;
			if (withRefs)
			{
				UploadPlane(ctx.gpu, prev, *fin.prevPeak.cleanPlane);
				UploadPlane(ctx.gpu, next, *fin.nextPeak.cleanPlane);
				gi.prevPeak.cleanTex = prev.tex;
				gi.prevPeak.motion = fin.prevPeak.motion;
				gi.nextPeak.cleanTex = next.tex;
				gi.nextPeak.motion = fin.nextPeak.motion;
			}
			gi.hasStepPrior = fin.hasStepPrior;
			gi.estimatedStepDelta = fin.estimatedStepDelta;
			gi.isCutOrSpanInvalid = fin.isCutOrSpanInvalid;
			go = GpuFrameOutput{};
			go.outputYTex = outY.tex;
			go.tdMapsTex = maps.tex;
			go.readbackCellDiagnostics = false;
			return eng.ProcessFrameGpu(ctx.gpu, ctx.dispatch, gi, go, nullptr, &reg);
		};
		{
			StandInRegistry reg;
			TdV2GpuEngine eng(ref);
			Tex maps(ctx.gpu);
			GpuFrameOutput go;
			Assert::IsFalse(runZc(VpSkeleton::TexFormat::RGBA32F, in, true, reg, eng, maps, go),
				L"an RGBA32F caller td.maps target must be rejected");
			Assert::IsFalse(go.succeeded, L"rejected: succeeded false");
			Assert::IsTrue(reg.IsActive(StandInKind::GpuDispatchFailed), L"rejected visibly (StandInKind::GpuDispatchFailed)");
			Assert::IsTrue(go.lastError.find("tdMapsTex format") != std::string::npos, W("error names the format: " + go.lastError).c_str());
			eng.Release(ctx.gpu);
		}
		{
			StandInRegistry reg;
			TdV2GpuEngine eng(ref);
			Tex maps(ctx.gpu);
			GpuFrameOutput go;
			// Seed frame (no refs): accepted, zeroed with light gain 1 the CPU way.
			FrameProcessInput seed = in;
			seed.prevPeak = ReferenceInput{};
			seed.nextPeak = ReferenceInput{};
			Assert::IsTrue(runZc(VpSkeleton::TexFormat::RGBA16F, seed, false, reg, eng, maps, go), W("seed: " + go.lastError).c_str());
			const FrameProcessResult cpuSeed = TdV2ReferenceEngine(ref).ProcessFrame(seed);
			std::string where;
			Assert::IsTrue(MapsDiff(DownloadMaps(ctx.gpu, maps.tex, cw, ch), cpuSeed.tdMaps, kParityTol, where) <= 0.0,
				W("seed td.maps vs CPU: " + where).c_str());
			// Normal frame.
			Assert::IsTrue(runZc(VpSkeleton::TexFormat::RGBA16F, in, true, reg, eng, maps, go), W("normal: " + go.lastError).c_str());
			// Cut frame.
			FrameProcessInput cut = in;
			cut.isCutOrSpanInvalid = true;
			Assert::IsTrue(runZc(VpSkeleton::TexFormat::RGBA16F, cut, true, reg, eng, maps, go), W("cut: " + go.lastError).c_str());
			Assert::IsFalse(reg.IsActive(StandInKind::GpuDispatchFailed), L"contract target: no failure engaged");
			eng.Release(ctx.gpu);
		}
	}

	// (b) C21: F3 saturates at the half maximum (never +inf) and the saturated cells are counted on both GPU paths.
	BEGIN_TEST_METHOD_ATTRIBUTE(E_C21_Warp_ResidualSaturatesVisibly)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(E_C21_Warp_ResidualSaturatesVisibly)
	{
		using namespace TdV2GpuDefectsENs;
		WarpContext ctx;
		// The refs disagree with the current frame by ~900 codes on one region: residual RMS > 443 codes there.
		Sequence s = FeedSequence();
		s.resize(1);
		SeqFrame& f = *s[0];
		for (int y = 0; y < 32; ++y)
			for (int x = 64; x < 96; ++x)
			{
				f.cur.at(x, y) = 512.0;
				// +-900 codes about 512 (a 12-bit-range swing): residual RMS well above 443 codes.
				f.prev.at(x, y) = (((x + y) & 1) ? 1412.0 : -388.0);
				f.next.at(x, y) = (((x + y) & 1) ? -388.0 : 1412.0);
			}
		f.in.receivedY = f.cur;
		f.in.cleanY = f.cur;
		Wire(f);
		Config cfg = MakePreset(Preset::Reference, Mode::On);
		cfg.enableGpuCounterSummary = true;
		const FrameProcessResult cpu = TdV2ReferenceEngine(cfg).ProcessFrame(f.in);
		size_t cpuOver = 0;
		float cpuMaxF3 = 0.0f;
		for (const TdMapsView::Block& b : cpu.tdMaps)
		{
			cpuOver += (b.f[TdMapsView::kResidual] >= kHalfMax) ? 1u : 0u;
			cpuMaxF3 = (std::max)(cpuMaxF3, b.f[TdMapsView::kResidual]);
		}
		Logger::WriteMessage(Fmt("CPU cells with F3 >= 65504: %.0f (max F3 %.6g codes^2)", static_cast<double>(cpuOver), cpuMaxF3).c_str());
		Assert::IsTrue(cpuOver > 0u, L"fixture: some cell's residual energy exceeds the half range (non-vacuous)");
		ThreeWay tw(ctx, cfg);
		WayOut c, st, z;
		tw.Run(f, false, c, st, z);
		size_t inf = 0;
		for (const auto* m : { &st.maps, &z.maps })
			for (const TdMapsView::Block& b : *m)
				inf += std::isfinite(b.f[TdMapsView::kResidual]) ? 0u : 1u;
		Assert::AreEqual(size_t(0), inf, L"F3 never holds +inf");
		Assert::AreEqual(cpuOver, st.saturated, L"staging counts the saturated cells");
		Assert::AreEqual(cpuOver, z.saturated, L"zero-copy counter summary counts the saturated cells");
	}

	// (c) C22, Phase A early-out (on in the 4K60 preset): skipped cells still publish their current-frame td.maps fields.
	// The cell-stats pass used to skip the whole pixel loop for face cells and for cells with no passing motion gate, so F4
	// (real detail) and F6 inputs were 0 there on the GPU while the CPU publishes them, and a gate-rejected cell's reference
	// band energies (focus guard -> focus-change cells) were 0. RealTime P0 with only enablePhaseATileEarlyOut switched on.
	BEGIN_TEST_METHOD_ATTRIBUTE(E_C22_Warp_PhaseASkippedCellsKeepTdMaps)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(E_C22_Warp_PhaseASkippedCellsKeepTdMaps)
	{
		using namespace TdV2GpuDefectsENs;
		WarpContext ctx;
		Config cfg = P0Config();
		cfg.enablePhaseATileEarlyOut = true;
		struct Fx { const char* name; Sequence seq; };
		Fx fx[2] = { { "deficit (face cells)", DeficitSequence() }, { "grain+motion (gate-rejected object cells)", GrainMotionSequence() } };
		size_t faceChecked = 0, gateChecked = 0;
		for (Fx& x : fx)
		{
			ThreeWay tw(ctx, cfg);
			for (size_t t = 0; t < x.seq.size(); ++t)
			{
				const SeqFrame& f = *x.seq[t];
				WayOut c, s, z;
				tw.Run(f, false, c, s, z);
				const std::string ft = std::string(x.name) + " frame " + std::to_string(t);
				for (size_t ci = 0; ci < c.maps.size(); ++ci)
				{
					const bool face = !f.faceMask.empty() && f.faceMask[ci] != 0u;
					const bool skippedKind = face || (c.maps[ci].f[TdMapsView::kValidity] < 0.5f && f.hasPrev);
					if (!skippedKind || c.maps[ci].f[TdMapsView::kRealDetail] <= 0.5f)
						continue;
					(face ? faceChecked : gateChecked) += 1u;
					for (const int fld : { static_cast<int>(TdMapsView::kRealDetail), static_cast<int>(TdMapsView::kOwnGrain) })
					{
						const double r = HalfRound(c.maps[ci].f[fld]);
						const double allow = kParityTol + 2.0 * kHalfRel * std::fabs(r);
						Assert::IsTrue(std::fabs(s.maps[ci].f[fld] - r) <= allow && std::fabs(z.maps[ci].f[fld] - r) <= allow,
							W(ft + " cell " + std::to_string(ci) + " " + TdMapsView::Name(fld) +
							  Fmt(": CPU %.5g staging %.5g zero-copy %.5g", r, s.maps[ci].f[fld], z.maps[ci].f[fld])).c_str());
					}
				}
				Assert::IsTrue(c.focusChange == s.focusChange, W(ft + ": focus-change cells CPU vs staging (reference energies)").c_str());
				Assert::IsTrue(MaxAbsDiff(c.y, z.y) <= kParityTol && MaxAbsDiff(s.y, z.y) <= kParityTol, W(ft + ": Y parity").c_str());
			}
		}
		Logger::WriteMessage(Fmt("checked face cells %.0f, gate-rejected cells %.0f", static_cast<double>(faceChecked), static_cast<double>(gateChecked)).c_str());
		Assert::IsTrue(faceChecked > 0u && gateChecked > 0u, L"non-vacuity: both skip kinds are exercised with real detail > 0.5");
	}

	// (c) C22: CPU vs ProcessFrame (staging) vs ProcessFrameGpu (readback off) at P0 on the parity fixtures, the new
	// two-reference grain + motion fixture, and a seed / cut frame; Y, td.delta and td.maps within the twin tolerance.
	BEGIN_TEST_METHOD_ATTRIBUTE(E_C22_Warp_ZeroCopyParityAtP0)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(E_C22_Warp_ZeroCopyParityAtP0)
	{
		using namespace TdV2GpuDefectsENs;
		WarpContext ctx;
		const Config p0 = P0Config();
		Logger::WriteMessage(Fmt("P0: preset RealTime=%.0f kappa %.3f halfResLowBandSplit %.0f", p0.preset == Preset::RealTime ? 1.0 : 0.0,
			p0.pixelBoundKappa, p0.enableHalfResLowBandSplit ? 1.0 : 0.0).c_str());
		Assert::IsTrue(p0.enableHalfResLowBandSplit, L"P0 keeps G's SC-05 preset value (half-res L split on)");
		FieldStats st;
		RunSequence(ctx, p0, FeedSequence(), kParityTol, "P0 feed", false, &st);
		RunSequence(ctx, p0, PanSequence(), kParityTol, "P0 pan+cut", false, &st);
		const ParityReport rg = RunSequence(ctx, p0, GrainMotionSequence(), kParityTol, "P0 grain+motion (seed first)", false, &st);
		const ParityReport rd = RunSequence(ctx, p0, DeficitSequence(), kParityTol, "P0 deficit pan", false, &st);
		Assert::IsTrue(rg.maxDelta > 0.5 && rd.maxDelta > 0.5,
			W(Fmt("non-vacuity: P0 must repair (max |delta| grain %.4f deficit %.4f)", rg.maxDelta, rd.maxDelta)).c_str());
		for (int f = 0; f < TdMapsView::kFields; ++f)
			Logger::WriteMessage((std::string("P0 F") + std::to_string(f) + " " + TdMapsView::Name(f) +
				Fmt(": CPU range [%.6g, %.6g]", st.minV[f], st.maxV[f])).c_str());
	}

	// (c2) audit MEDIUM-4: the Fable band-energy estimator, every form, at RealTime and the 4K60 preset, through the
	// zero-copy path, with the per-cell c export where the engine provides it. All pairs at the 1e-3 twin tolerance (tighter
	// than the brief's kRtSelfParityTol 2e-3); the full 4K60 preset's CPU-vs-GPU pairs use the named SC-06 envelope.
	BEGIN_TEST_METHOD_ATTRIBUTE(E_M4_Warp_FableFormsZeroCopyParity)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(E_M4_Warp_FableFormsZeroCopyParity)
	{
		using namespace TdV2GpuDefectsENs;
		WarpContext ctx;
		const FableForm forms[] = { FableForm::Antisymmetric, FableForm::Full, FableForm::MinGuarded };
		const char* formNames[] = { "Antisymmetric", "Full", "MinGuarded" };
		const char* presetNames[] = { "RealTime", "4K60 (norm16 off)", "4K60 (full preset)" };
		for (int pi = 0; pi < 3; ++pi)
			for (int fi = 0; fi < 3; ++fi)
			{
				Config cfg = (pi == 0) ? MakePreset(Preset::RealTime, Mode::On) : MakeRealTime4k60Preset(Mode::On);
				if (pi == 1) cfg.enableNorm16RealTimeBands = false;
				cfg.estimator = VarianceEstimator::FableEnergy;
				cfg.fableForm = forms[fi];
				const std::string tag = std::string(presetNames[pi]) + " Fable " + formNames[fi];
				Assert::IsTrue(cfg.enableHalfResLowBandSplit, L"RealTime / 4K60 keep the SC-05 field at its preset value (on)");
				const double tolCpu = (pi == 2) ? kSc06Norm16Envelope : kParityTol;
				const ParityReport rd = RunSequence(ctx, cfg, DeficitSequence(), kParityTol, tag + " deficit pan", true, nullptr, tolCpu);
				Assert::IsTrue(rd.maxDelta > 0.5, W(tag + Fmt(": non-vacuity - the Fable estimator must repair the deficit (max |delta| %.4f)", rd.maxDelta)).c_str());
				RunSequence(ctx, cfg, GrainMotionSequence(), kParityTol, tag + " grain+motion", true, nullptr, tolCpu);
				RunSequence(ctx, cfg, PanSequence(), kParityTol, tag + " pan+cut", true, nullptr, tolCpu);
				if (pi == 2)
					Logger::WriteMessage((tag + Fmt(": SC-06 CPU-vs-GPU (deficit) Y %.4f (envelope %.2f)", (std::max)(rd.yCS, rd.yCZ), kSc06Norm16Envelope)).c_str());
			}
	}

	// (c) C22 cause: the 4K60 band ring served moving references by decompose -> warp (not the CPU's warp -> decompose).
	// The ring now serves only identity warps; moving references fall back visibly (bandRingWarpFallbackRefs). Static and
	// moving fixtures, full 4K60 preset, current estimator: staging == zero-copy within 1e-3, the counters say which path ran,
	// and the WARP cost of the fallback is logged (ring keys set vs unset).
	BEGIN_TEST_METHOD_ATTRIBUTE(E_C22_Warp_BandRingServesOnlyExactWarps)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(E_C22_Warp_BandRingServesOnlyExactWarps)
	{
		using namespace TdV2GpuDefectsENs;
		WarpContext ctx;
		const Config cfg = MakeRealTime4k60Preset(Mode::On);
		Assert::IsTrue(cfg.enableBandRingCache, L"4K60 preset enables the band ring");
		struct Fx { const char* name; bool moving; };
		const Fx fxs[2] = { { "static feed", false }, { "moving deficit pan", true } };
		for (const Fx& fx : fxs)
		{
			uint64_t served = 0, fallback = 0;
			double msRing = 0.0, msNoRing = 0.0;
			for (int ring = 1; ring >= 0; --ring)
			{
				g_zcRingSeq = (ring == 1);
				const Sequence seq = fx.moving ? DeficitSequence() : FeedSequence();
				ThreeWay tw(ctx, cfg);
				for (size_t t = 0; t < seq.size(); ++t)
				{
					WayOut c, s, z;
					tw.Run(*seq[t], false, c, s, z);
					const std::string ft = std::string(fx.name) + (ring ? " ring keys" : " no ring keys") + " frame " + std::to_string(t);
					const double ySZ = MaxAbsDiff(s.y, z.y), dSZ = MaxAbsDiff(s.delta, z.delta);
					std::string w3;
					const double mSZ = MapsDiff(z.maps, s.maps, kParityTol, w3, nullptr, false);
					Assert::IsTrue(ySZ <= kParityTol && dSZ <= kParityTol && mSZ <= 0.0,
						W(ft + Fmt(": staging vs zero-copy Y %.6f delta %.6f", ySZ, dSZ) + " maps " + w3).c_str());
					if (ring) { served += z.ringServed; fallback += z.ringFallback; }
					(ring ? msRing : msNoRing) += z.ms;
				}
			}
			g_zcRingSeq = true;
			Logger::WriteMessage((std::string(fx.name) + Fmt(": ring-served refs %.0f, warp fallbacks %.0f; WARP zero-copy ms (sum) ring keys %.1f / none %.1f",
				static_cast<double>(served), static_cast<double>(fallback), msRing, msNoRing)).c_str());
			if (fx.moving)
				Assert::IsTrue(fallback > 0u && served == 0u, L"moving references take warp -> split, counted");
			else
				Assert::IsTrue(served > 0u && fallback == 0u, L"static references keep the ring, counted");
		}
	}
};
}
