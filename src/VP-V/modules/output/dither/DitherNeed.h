// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// output.dither / dither need map (DRAFT, setting dither_need = off | auto, default off).
//
// The output sigma-delta (Temporal sigma-delta.glsl) dithers the 8-bit link with a fixed noise_amplitude. Where the picture
// carries enough grain, the grain itself dithers the link; where it does not (a grain-free gradient, a fade, a clean CGI
// sky) and one LINK step is a visible step, the link bands. This module derives a per-region-block EXTRA amplitude that is
// added to noise_amplitude only there:
//
//   amplitude(pixel) = noise_amplitude + extra(pixel),   extra >= 0, 0 where the grain dithers or the step is invisible.
//
// Everything is read through the shared products (never recomputed): the block grain level N through
// RegionEvidence::GrainView::Level, mean luma, banding-prone, in-picture and overlay through RegionEvidence::View, and the
// light-level LUT (LightLevel::Fetch: V = visibility of one input code in Weber JNDs, Sout = d sdrCode / d code).
//
// The law (per block, 10-bit-scale codes; q_out = 2^(10 - colorBits) is the link code step in that scale):
//
//   sigmaOut = sqrt(max(N,0)) * |Sout| / q_out                       grain rms in link codes
//   aTarget  = clamp(aNeed - sigmaOut, aBase, max(aMax, aBase))
//   gVis     = |Sout| > 1e-6 ? smoothstep(visLo, visHi, V * q_out / |Sout|) : 0        one LINK step in JND
//   g        = (inPicture && !overlay) ? banding * gVis : 0
//   target   = g * (aTarget - aBase)                                 EXTRA amplitude
//
// Temporal state per block (Map::Update): reset to the target on the first frame, a discontinuity (cut, resync, re-base,
// context change), a grid / LUT / colour-depth / aBase change; otherwise hysteresis (|target - e| <= deadband holds e) and a
// one-pole e += alpha (target - e), alpha = 1 - exp(-dt / tau) with dt the MEASURED frame interval (same time constant at
// every frame rate; computed on the CPU, a uniform in the shader).
//
// Missing input (no grain product, grain of another grid, no precursors, no LUT, unsupported domain) = target 0 for every
// block, e reset: amplitude == noise_amplitude, i.e. today's behaviour, and the status string names every missing input
// (no silent fallback). The next frame with all inputs present recovers by itself (e = target).
//
// Frame-level skip: NeededAnywhere (is any code's link step visible at all?) is evaluated once per LUT fingerprint; if not,
// the pass is skipped and the status says so.
//
// CPU reference = the double instantiation of the templates; the float instantiation is the arithmetic order of the shader
// (TargetBlock<float>, SampleExtra). Raster loops, fixed order, no threads: deterministic. Header-only, C++14; no Windows
// or libplacebo headers (the colour depth is an argument; SigmaDeltaDomain::Domain::color supplies it at integration).
#pragma once

#include <VP-V/core/OnePole.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace DitherNeed
{
	constexpr int kVersion = 1;

	// Skeleton token of the product (Products.h registers tokens only for products declared outside FirstProducts by a
	// comment block; this module keeps its own constant instead of editing Products.h).
	constexpr const char* kTokenDitherNeed = "dither.need";

	struct Params
	{
		double aBase = 0.15;       // the shader's noise_amplitude (passed in)
		double aNeed = 0.55;       // total amplitude wanted with no grain
		double aMax = 0.5;         // ceiling (the quantiser's exact-code safety limit)
		double visLo = 0.25;       // one link step in JND: invisible below, fully visible above visHi
		double visHi = 0.75;
		double deadband = 0.02;    // hysteresis on the extra amplitude
		double tauSeconds = 0.25;  // smoothing time constant
	};

	// One link code step in the 10-bit code scale: 2^(10 - colorBits) (8 -> 4, 10 -> 1).
	inline double QOut(int colorBits)
	{
		const int bits = (std::min)((std::max)(colorBits, 1), 16);
		return std::ldexp(1.0, 10 - bits);
	}

	// Smoothing coefficient of one frame interval; dt <= 0 (unknown) = no smoothing.
	inline double AlphaFor(double dtSeconds, double tauSeconds)
	{
		return OnePole::AlphaFor(dtSeconds, tauSeconds);   // core/OnePole.h (ND05): dt <= 0 = no smoothing
	}

	// Visibility gate of one LINK step at an input level (V, Sout from the LUT).
	template <class T> inline T GateVis(const Params& p, T V, T Sout, T qOut)
	{
		if (!std::isfinite(static_cast<double>(V)) || !std::isfinite(static_cast<double>(Sout)) ||
			!std::isfinite(static_cast<double>(qOut)) || !(qOut > T(0)))
			return T(0);
		const T aS = Sout < T(0) ? -Sout : Sout;
		return aS > T(1e-6) ? RampMath::Smoothstep<T>(T(p.visLo), T(p.visHi), V * qOut / aS, RampMath::SmoothRule::StepWhenNotAscending) : T(0);
	}

	// The law for one block (see the header comment). N, V, Sout, banding are the already-read scalars.
	template <class T>
	inline T TargetBlock(const Params& p, T N, T V, T Sout, T banding, bool inPicture, bool overlay, T qOut)
	{
		if (!std::isfinite(static_cast<double>(N)) || !std::isfinite(static_cast<double>(V)) ||
			!std::isfinite(static_cast<double>(Sout)) || !std::isfinite(static_cast<double>(banding)) ||
			!std::isfinite(static_cast<double>(qOut)) || !(qOut > T(0)))
			return T(0);
		const T aS = Sout < T(0) ? -Sout : Sout;
		const T sigmaOut = std::sqrt(N > T(0) ? N : T(0)) * aS / qOut;
		const T aBase = T(p.aBase);
		const T hi = (std::max)(T(p.aMax), aBase);
		const T aTarget = (std::min)((std::max)(T(p.aNeed) - sigmaOut, aBase), hi);
		const T gVis = GateVis<T>(p, V, Sout, qOut);
		const T g = (inPicture && !overlay) ? banding * gVis : T(0);
		const T target = g * (aTarget - aBase);
		return std::isfinite(static_cast<double>(target)) ? target : T(0);
	}

	// ---- frame-level gate -----------------------------------------------------------------------------------------------

	struct LutGate
	{
		bool needed = false;
		double maxGate = 0.0;     // max over codes 0..1023 of gVis
		int worstCode = 0;
	};

	inline LutGate Gate(const LightLevel::Lut& lut, double qOut, const Params& p)
	{
		LutGate g;
		for (int c = 0; c < LightLevel::kLutSize; ++c)
		{
			const LightLevel::Entry& en = lut.e[static_cast<size_t>(c)];
			const double v = GateVis<double>(p, en.V, en.Sout, qOut);
			if (v > g.maxGate) {
				g.maxGate = v;
				g.worstCode = c;
			}
		}
		g.needed = g.maxGate > 0.0;
		return g;
	}

	// Is the link step visible at any code? false = the pass is skipped (cost ~0).
	inline bool NeededAnywhere(const LightLevel::Lut& lut, double qOut, const Params& p) { return Gate(lut, qOut, p).needed; }

	// NeededAnywhere once per non-empty (LUT fingerprint, qOut, visLo, visHi).
	class NeedCache
	{
	public:
		bool Get(const LightLevel::Lut& lut, double qOut, const Params& p)
		{
			const bool canCache = !lut.fingerprint.empty();
			rebuilt_ = !canCache || !valid_ || fp_ != lut.fingerprint || qOut != q_ || p.visLo != lo_ || p.visHi != hi_;
			if (rebuilt_)
			{
				needed_ = NeededAnywhere(lut, qOut, p);
				if (canCache)
				{
					fp_ = lut.fingerprint;
					q_ = qOut;
					lo_ = p.visLo;
					hi_ = p.visHi;
					valid_ = true;
				}
				else
				{
					fp_.clear();
					valid_ = false;
				}
			}
			return needed_;
		}
		bool LastRebuilt() const { return rebuilt_; }
		void Reset() { valid_ = false; fp_.clear(); }
	private:
		std::string fp_;
		double q_ = 0.0, lo_ = 0.0, hi_ = 0.0;
		bool needed_ = false, valid_ = false, rebuilt_ = false;
	};

	// ---- inputs ---------------------------------------------------------------------------------------------------------

	enum Missing : unsigned
	{
		kNoGrain = 1u << 0,                 // no CPU grain product
		kGrainGridMismatch = 1u << 1,       // grain product on another block grid / raster
		kNoPrecursors = 1u << 2,            // no region precursors (block statistics)
		kNoLut = 1u << 3,                   // no light-level table
		kUnsupportedDomain = 1u << 4,       // output code domain the sigma-delta cannot serve (float / 16-bit target)
		kEvidenceGridMismatch = 1u << 5,    // precursors on another block grid than the grain product's
		kLutSizeMismatch = 1u << 6,         // a light-level table that is not 1024 texels wide
		kNoSetTexture = 1u << 7,            // libplacebo without pl_mpv_user_shader_set_texture: the map cannot be bound
		kPassFailed = 1u << 8,              // the GPU block pass (or the texture bind) failed this frame
		kStaleProduct = 1u << 9,            // a shared product (P11, P12 or the grain split) is older than DitherNeedSeam's age limit
		kNonLinearStretch = 1u << 10        // GEM-224: non-linear stretch active; affine VPDN placement would misalign
	};

	inline std::string MissingText(unsigned mask)
	{
		static const struct {
			unsigned bit;
			const char* text;
		} kNames[] = {
			{ kNoGrain, "no grain product" },
			{ kGrainGridMismatch, "grain product on another grid" },
			{ kNoPrecursors, "no region precursors" },
			{ kEvidenceGridMismatch, "region precursors on another grid" },
			{ kNoLut, "no light-level table" },
			{ kLutSizeMismatch, "light-level table of the wrong size" },
			{ kNoSetTexture, "libplacebo without set_texture" },
			{ kPassFailed, "GPU pass failed" },
			{ kStaleProduct, "a shared product is stale" },
			{ kNonLinearStretch, "non-linear stretch active" },
			{ kUnsupportedDomain, "output domain not supported" } };
		std::string s;
		for (const auto& n : kNames)
			if (mask & n.bit) s += (s.empty() ? "" : "; ") + std::string(n.text);
		return s;
	}

	// engaged = the setting is on. raised/total only matter when on.
	std::string StatusOf(bool enabled, unsigned missingMask, bool needed, size_t raised = 0, size_t total = 0);

	struct Inputs
	{
		const RegionEvidence::GrainView* grain = nullptr;
		const RegionEvidence::View* evidence = nullptr;
		const LightLevel::Lut* lut = nullptr;
		int colorBits = 8;
		bool domainSupported = true;
	};

	template <class T> struct BlockInT
	{
		T N = T(0), meanY = T(0), banding = T(0), V = T(0), Sout = T(1);
		bool inPicture = false, overlay = false;
	};
	using BlockIn = BlockInT<double>;

	// Fills `out` (raster order over `grid`) from the shared products and returns the missing mask (0 = complete; `out` is
	// then empty when anything is missing). Checks: grain CpuValid and on exactly this grid and raster; precursors valid,
	// same block size and same grid dimensions (probed at the grid's corners); a LUT; a supported domain. Block values:
	// N = GrainView::Level; meanY = View::Stat(kMeanY); banding / InPicture / Overlay = View::At; V, Sout = Fetch at meanY.
	inline unsigned Gather(const Inputs& in, const RegionEvidence::Grid& grid, std::vector<BlockIn>& out)
	{
		out.clear();
		unsigned miss = 0;
		if (!in.lut) miss |= kNoLut;
		if (!in.domainSupported) miss |= kUnsupportedDomain;
		if (!in.grain || !in.grain->CpuValid()) miss |= kNoGrain;
		else
		{
			const GrainSplit::Split* s = in.grain->Split();
			if (!s || s->B <= 0 || grid.B <= 0)
				miss |= kGrainGridMismatch;
			else if ((grid.w > 0 && s->w != grid.w) || (grid.h > 0 && s->h != grid.h))
				miss |= kGrainGridMismatch;
			else if (s->B == grid.B)
			{
				if (s->bw != grid.gw || s->bh != grid.gh)
					miss |= kGrainGridMismatch;
			}
			else if (s->B > grid.B && (s->B % grid.B) == 0)
			{
				// B3 / A2: accept a coarser integer-multiple nested P10 grain lattice (e.g. 16 px vs P11 8 px at <=720p).
				const RegionEvidence::Grid expG = RegionEvidence::MakeGrid(s->w, s->h, s->B);
				if (s->bw != expG.gw || s->bh != expG.gh)
					miss |= kGrainGridMismatch;
			}
			else
				miss |= kGrainGridMismatch;
		}
		if (!in.evidence || !in.evidence->Valid()) miss |= kNoPrecursors;
		else if (in.evidence->BlockSize() != grid.B || grid.gw <= 0 || grid.gh <= 0 ||
			!in.evidence->At(grid.gw - 1, grid.gh - 1).valid || in.evidence->At(grid.gw, 0).valid || in.evidence->At(0, grid.gh).valid)
			miss |= kEvidenceGridMismatch;
		if (miss) return miss;

		const GrainSplit::Split* gs = in.grain->Split();
		const bool nestedGrain = gs->B > grid.B;
		out.resize(grid.Count());
		for (int by = 0; by < grid.gh; ++by)
			for (int bx = 0; bx < grid.gw; ++bx)
			{
				BlockIn& b = out[static_cast<size_t>(by) * grid.gw + bx];
				const RegionEvidence::Sample s = in.evidence->At(bx, by);
				const int gbx = nestedGrain ? (std::min)((bx * grid.B) / gs->B, gs->bw - 1) : bx;
				const int gby = nestedGrain ? (std::min)((by * grid.B) / gs->B, gs->bh - 1) : by;
				b.N = in.grain->Level(gbx, gby);
				b.meanY = in.evidence->Stat(bx, by, RegionEvidence::kMeanY);
				b.banding = static_cast<double>(s.banding);
				b.inPicture = s.InPicture();
				b.overlay = s.Overlay();
				const LightLevel::Entry en = LightLevel::Fetch(*in.lut, b.meanY);
				b.V = en.V;
				b.Sout = en.Sout;
			}
		return 0;
	}

	// ---- temporal state ---------------------------------------------------------------------------------------------------

	enum class Result : int { Off, Unavailable, NotNeeded, On };

	struct FrameArgs
	{
		Params params;
		RegionEvidence::Grid grid;
		double dtSeconds = 0.0;          // measured frame interval; <= 0 = unknown (no smoothing)
		bool discontinuity = false;      // cut, resync, re-base, context change (the caller's epoch change)
		bool enabled = true;             // dither_need = auto
		unsigned missing = 0;            // Gather's mask (or the caller's own)
		bool needed = true;              // NeededAnywhere / NeedCache
		int colorBits = 8;
		std::string lutFingerprint;
		// R1-W1-RES: the read path of the temporal-detail engine's products (grain level, stability, motion model, confidence).
		// Defaults = reset 1: the engine is not requested, the placeholder producer publishes nothing; the law above is untouched.
		const TdProducts::Snapshot* td = TdProducts::PlaceholderSnapshot();
		bool tdRequested = TdProducts::kEngineRequestedToday;
		int64_t tdNowUs = 0;
	};

	// ---- the shared reset / off / missing decision ---------------------------------------------------------------------------

	struct Decision
	{
		Result result = Result::Off;
		bool reset = false;          // e = target for every block (no valid state, discontinuity, grid / LUT / colour depth / aBase change)
		bool off = true;             // write / bind nothing: Off, Unavailable or NotNeeded (the sigma-delta runs at its base amplitude)
		unsigned missing = 0;
		std::string status;
		TdProducts::ReadResult td;   // the temporal-detail read path of the frame (not requested in reset 1: nothing changes)
	};

	// CPU-only; needs NO grain or evidence planes: the grid, the LUT fingerprint, the colour depth, aBase, the caller's
	// discontinuity flag and whether the inputs are present (FrameArgs::missing) and needed. MapT (CPU) and the GPU callers
	// (DitherNeedGpu.h BlockPass) take the same decision from the same tracker.
	class StateTracker
	{
	public:
		Decision Decide(const FrameArgs& a)
		{
			Decision d;
			d.missing = a.enabled ? a.missing : 0u;
			if (!a.enabled) d.result = Result::Off;
			else if (d.missing) d.result = Result::Unavailable;
			else if (!a.needed) d.result = Result::NotNeeded;
			else d.result = Result::On;
			d.off = d.result != Result::On;
			if (d.off)
			{
				valid_ = false;   // the next full frame resets e = target
			}
			else
			{
				d.reset = !valid_ || a.discontinuity || a.grid.gw != gw_ || a.grid.gh != gh_ || a.grid.B != B_ ||
					a.lutFingerprint != fp_ || a.colorBits != colorBits_ || a.params.aBase != aBase_;
				valid_ = true;
			}
			gw_ = a.grid.gw;
			gh_ = a.grid.gh;
			B_ = a.grid.B;
			fp_ = a.lutFingerprint;
			colorBits_ = a.colorBits;
			aBase_ = a.params.aBase;
			d.status = StatusOf(a.enabled, d.missing, a.needed);
			// The classical grain / bitrate-quality terms stand in while a requested engine lacks a product: said, never silent.
			d.td = TdProducts::Read(TdProducts::Consumer::DitherNeed, a.td, a.enabled && a.tdRequested, a.tdNowUs);
			if (d.td.fallback.engaged)
				d.status += " [" + TdProducts::StatusLine(TdProducts::Consumer::DitherNeed, d.td) + "]";
			return d;
		}
		bool Valid() const { return valid_; }
		void Invalidate() { valid_ = false; }   // a failed pass: the state on the GPU is unknown

	private:
		int gw_ = 0, gh_ = 0, B_ = 0, colorBits_ = 0;
		std::string fp_;
		double aBase_ = 0.0;
		bool valid_ = false;
	};

	// W4-6.5 (T2#2): optional P3 motion field and P7 projective homography for CPU MapT temporal state advection.
	// `homography` is the forward frame-pixel homography H (prev -> cur, row-major 3x3); advection evaluates H^{-1}(cp).
	struct MotionAdvection
	{
		const float* fieldVx = nullptr;
		const float* fieldVy = nullptr;
		const float* fieldTrust = nullptr;
		int fieldW = 0, fieldH = 0;
		float fieldPitchX = 16.0f, fieldPitchY = 16.0f;
		float motionScale = 1.0f;
		float homography[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
		bool hasHomography = false;
	};

	// Exact 3x3 homography inverse in double (rejects non-finite / singular matrices using the same
	// 1e-14 * maxAbs^3 numerical singularity guard as GlobalModelGeometry::Invert).
	inline bool InvertHomography3x3(const double a[9], double inv[9])
	{
		double maxAbs = 0.0;
		for (int i = 0; i < 9; ++i)
		{
			if (!std::isfinite(a[i]))
				return false;
			const double ab = std::fabs(a[i]);
			if (ab > maxAbs) maxAbs = ab;
		}
		if (!(maxAbs > 0.0))
			return false;
		const double c00 = a[4] * a[8] - a[5] * a[7];
		const double c01 = a[5] * a[6] - a[3] * a[8];
		const double c02 = a[3] * a[7] - a[4] * a[6];
		const double det = a[0] * c00 + a[1] * c01 + a[2] * c02;
		if (!std::isfinite(det) || !(std::fabs(det) > 1e-14 * maxAbs * maxAbs * maxAbs))
			return false;
		const double id = 1.0 / det;
		inv[0] = c00 * id;
		inv[1] = (a[2] * a[7] - a[1] * a[8]) * id;
		inv[2] = (a[1] * a[5] - a[2] * a[4]) * id;
		inv[3] = c01 * id;
		inv[4] = (a[0] * a[8] - a[2] * a[6]) * id;
		inv[5] = (a[2] * a[3] - a[0] * a[5]) * id;
		inv[6] = c02 * id;
		inv[7] = (a[1] * a[6] - a[0] * a[7]) * id;
		inv[8] = (a[0] * a[4] - a[1] * a[3]) * id;
		double invMax = 0.0;
		for (int i = 0; i < 9; ++i)
		{
			if (!std::isfinite(inv[i]))
				return false;
			const double ab = std::fabs(inv[i]);
			if (ab > invMax) invMax = ab;
		}
		if (!(invMax > 0.0))
			return false;
		// Normalize homogeneous magnitude by positive |inv[8]| to preserve projective chirality (sign of hw).
		const double abs8 = std::fabs(inv[8]);
		if (abs8 > 1e-12 * invMax)
		{
			const double s = 1.0 / abs8;
			for (int i = 0; i < 9; ++i)
			{
				inv[i] *= s;
				if (!std::isfinite(inv[i]))
					return false;
			}
			inv[8] = inv[8] >= 0.0 ? 1.0 : -1.0;
		}
		return true;
	}

	inline bool InvertHomography3x3(const float h[9], double inv[9])
	{
		double a[9];
		for (int i = 0; i < 9; ++i)
			a[i] = static_cast<double>(h[i]);
		return InvertHomography3x3(a, inv);
	}

	namespace detail
	{
		void UpdateState(const FrameArgs& a, const std::vector<BlockInT<double>>& blocks,
			const MotionAdvection* motion, bool reset, std::vector<double>& e);
		void UpdateState(const FrameArgs& a, const std::vector<BlockInT<float>>& blocks,
			const MotionAdvection* motion, bool reset, std::vector<float>& e);
	}

	template <class T>
	class MapT
	{
	public:
		// One frame. blocks = Gather's output (ignored unless on). Returns the result; Extra() is the per-block extra amplitude.
		// Optional `motion` advects the previous temporal state along P3/P7 (default nullptr = bit-exact static behavior).
		Result Update(const FrameArgs& a, const std::vector<BlockInT<T>>& blocks, const MotionAdvection* motion = nullptr)
		{
			const size_t n = a.grid.Count();
			FrameArgs in = a;
			if (in.enabled && in.missing == 0 && blocks.size() != n) in.missing |= kGrainGridMismatch;   // defensive: inconsistent caller
			const Decision dec = tracker_.Decide(in);
			missing_ = dec.missing;
			if (dec.off) return Finish(dec.result, a, true);

			const bool reset = dec.reset || e_.size() != n;
			detail::UpdateState(a, blocks, motion, reset, e_);
			result_ = Result::On;
			raised_ = 0;
			for (size_t i = 0; i < n; ++i) if (e_[i] > T(1e-3)) ++raised_;
			total_ = n;
			return result_;
		}

		const std::vector<T>& Extra() const { return e_; }
		std::vector<float> ExtraFloat() const   // the GPU upload (one float per block, R32F)
		{
			std::vector<float> f(e_.size());
			for (size_t i = 0; i < e_.size(); ++i) f[i] = static_cast<float>(e_[i]);
			return f;
		}
		Result LastResult() const { return result_; }
		unsigned LastMissing() const { return missing_; }
		size_t Raised() const { return raised_; }
		bool Valid() const { return tracker_.Valid(); }
		std::string Status() const
		{
			return StatusOf(result_ != Result::Off, missing_, result_ != Result::NotNeeded, raised_, total_);
		}

	private:
		// Every non-On outcome: no extra, no state (the next full frame resets e = target; the tracker already invalidated).
		Result Finish(Result r, const FrameArgs& a, bool zero)
		{
			if (zero) e_.assign(a.grid.Count(), T(0));
			result_ = r;
			raised_ = 0;
			total_ = a.grid.Count();
			return r;
		}

		std::vector<T> e_;
		StateTracker tracker_;
		Result result_ = Result::Off;
		unsigned missing_ = 0;
		size_t raised_ = 0, total_ = 0;
	};
	using Map = MapT<double>;
	using MapF = MapT<float>;

	// ---- per-pixel sampling (the output raster) ---------------------------------------------------------------------------

	// Bilinear over the block centres, 4 fetches with indices CLAMPED to the grid (filter independent). The host supplies
	// the output -> source mapping: src = (pos + 0.5) * scale + off. float, the order of the GLSL mirror.
	inline float SampleExtra(const float* map, int gw, int gh, int blockPx, float scaleX, float scaleY, float offX, float offY,
		int posX, int posY)
	{
		if (!map || gw <= 0 || gh <= 0 || blockPx <= 0) return 0.0f;
		if (!std::isfinite(scaleX) || !std::isfinite(scaleY) || !std::isfinite(offX) || !std::isfinite(offY))
			return 0.0f;
		const float srcX = (static_cast<float>(posX) + 0.5f) * scaleX + offX;
		const float srcY = (static_cast<float>(posY) + 0.5f) * scaleY + offY;
		const float u = srcX / static_cast<float>(blockPx) - 0.5f;
		const float v = srcY / static_cast<float>(blockPx) - 0.5f;
		if (!std::isfinite(u) || !std::isfinite(v)) return 0.0f;
		const float hiU = static_cast<float>(gw);
		const float hiV = static_cast<float>(gh);
		const float cu = (std::min)((std::max)(u, -1.0f), hiU);
		const float cv = (std::min)((std::max)(v, -1.0f), hiV);
		const float fx0 = std::floor(cu), fy0 = std::floor(cv);
		const float fx = (u >= -1.0f && u <= hiU) ? (u - fx0) : 0.0f;
		const float fy = (v >= -1.0f && v <= hiV) ? (v - fy0) : 0.0f;
		const int x0 = static_cast<int>(fx0), y0 = static_cast<int>(fy0);
		const int i0 = (std::min)((std::max)(x0, 0), gw - 1), i1 = (std::min)((std::max)(x0 + 1, 0), gw - 1);
		const int j0 = (std::min)((std::max)(y0, 0), gh - 1), j1 = (std::min)((std::max)(y0 + 1, 0), gh - 1);
		float a = map[static_cast<size_t>(j0) * gw + i0], b = map[static_cast<size_t>(j0) * gw + i1];
		float c = map[static_cast<size_t>(j1) * gw + i0], d = map[static_cast<size_t>(j1) * gw + i1];
		a = std::isfinite(a) ? a : 0.0f;
		b = std::isfinite(b) ? b : 0.0f;
		c = std::isfinite(c) ? c : 0.0f;
		d = std::isfinite(d) ? d : 0.0f;
		const float top = a + (b - a) * fx, bot = c + (d - c) * fx;
		const float res = top + (bot - top) * fy;
		return std::isfinite(res) ? res : 0.0f;
	}

	// ---- setting ----------------------------------------------------------------------------------------------------------

	struct Settings
	{
		bool on = false;
	};

	// Key dither_need: off | auto (case-insensitive, surrounding blanks ignored). Absent or empty = off. Any other value:
	// an error line and off.
	inline bool Parse(const std::function<bool(const std::string&, std::string&)>& getKey, Settings& out,
		std::vector<std::string>& errors)
	{
		out.on = false;
		std::string raw;
		if (!getKey || !getKey("dither_need", raw)) return true;
		size_t b = 0, e = raw.size();
		while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
		while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
		std::string v = raw.substr(b, e - b), low = v;
		for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		if (low.empty() || low == "off") return true;
		if (low == "auto") {
			out.on = true;
			return true;
		}
		errors.push_back("dither_need: invalid value '" + v + "' (expected off or auto); using off");
		return false;
	}

	// ---- skeleton product -------------------------------------------------------------------------------------------------

	// One product node "dither.need": GPU compute, history 1 (the previous frame's smoothed state, ping-pong), inputs the
	// grain split and the region block statistics at lag 0. Block-grid rgba32f state texture, ping-pong x2 = blocks * 16 * 2
	// bytes. missingInputForm: without its inputs it is still filled (all zero = today's amplitude, named in the status).
	// Filled live by its only consumer (output.dither, before the sigma-delta); no lane precompute (sourceFrame = false).
	inline VpSkeleton::ProductId AppendProduct(std::vector<VpSkeleton::ProductDecl>& decls, VpSkeleton::ProductId grainSplitId,
		VpSkeleton::ProductId blockStatsId, VpSkeleton::Dims frame)
	{
		using namespace VpSkeleton;
		using namespace VpIndicator;
		const RegionEvidence::Cost c = RegionEvidence::CostAt(frame);
		ProductDecl d = VpSkeleton::detail::Make(static_cast<ProductId>(decls.size()), kTokenDitherNeed, "dither need map",
			Backend::GpuCompute, 1, Tier::T1, Bit(kFull) | Bit(kContinuity), Bit(kSettingsOutput));
		VpSkeleton::detail::AddInput(d, grainSplitId, 0);
		VpSkeleton::detail::AddInput(d, blockStatsId, 0);
		d.size.fixedBytes = static_cast<uint32_t>(c.blocks * 16 * 2);
		d.missingInputForm = true;
		d.refRenderMs = 0.05f;   // estimate: one tiny pass over the block grid
		decls.push_back(d);
		return d.id;
	}

	// The product's only consumer: output.dither (id assigned at integration).
	inline VpSkeleton::ConsumerDecl Consumer(VpSkeleton::ProductId needId, uint16_t id)
	{
		VpSkeleton::ConsumerDecl c;
		c.id = id;
		c.name = "output.dither (dither need map)";
		VpSkeleton::AddConsume(c, needId, 0);
		return c;
	}
}
