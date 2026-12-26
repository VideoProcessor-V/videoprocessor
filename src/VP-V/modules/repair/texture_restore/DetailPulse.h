// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/renderer.h>

#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/core/lib/GeneralRate.h>

#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/texture_restore/DetailRestoreDefaults.h>
#include <VP-V/modules/repair/texture_restore/SceneRestart.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace VpSkeleton { class SkeletonMemo; }

// detail_pulse_stabilise (owner 2026-10-17; docs/VP-detail-restore.md): scales each frame's own luma detail (D1 = Y - G(s1)Y,
// D2 = G(s1)Y - L, wide L via kBandMemo with visible BandMemo::GlslOf fallback) towards its best-coded recent neighbour; runs after
// VpDebander without touching the source-resolution monitor or matcher. Shared maths with DetailPulseModel.h: 32x32 tiles, winsorised
// energy, GPU ring + U7-gated look-ahead, dead-zone capped gain, vector/change veto, U7 restart/partial keep, Y' = Y + w((g1-1)D1 + (g2-1)D2).
namespace DetailPulse
{
	// kDefaultCap, kCapMin, kCapMax, kDefaultFast live in DetailRestoreDefaults.h.

	// Band sigmas in plane px at 1080 lines and below (x Scale() above, 2.0 at 2160 lines, capped at kMaxScale), imported from shared unit U2.
	using VpUnit::BandFromBase::kSigmaFine;
	// The tile: the measure and apply passes' 32 x 32 work block (16 x 16 threads, 2 x 2 px each).
	constexpr int kTilePx = 32;
	// History (research-gate tuning on D:\hfr\breathing, 2026-10-17): a window of 0.17 s (4
	// frames at 23.976) keeps the I-frame gain at 1.00 on CRF 32, where a P-frame five frames
	// before the I-frame was coded better than the I-frame itself (a 0.5 s window lifted that
	// I-frame by 1.04). The decay weighs the older frames of the window down a little.
	constexpr double kWindowSeconds = 0.17;
	constexpr double kDecayPerSecond = 0.9;
	constexpr double kReferenceHz = 23.976;
	// Estimator noise: an energy ratio within 1 % is steady detail (gain exactly 1).
	constexpr double kDeadZone = 0.01;
	// Tiles below this band RMS (8-bit codes, D1 and D2 together) are not measured.
	constexpr double kFloorCodes8 = 0.25;
	constexpr double kWinsorise = 4.0;
	constexpr double kTileEnergyJump = 3.0;
	// The no-vector veto: tile change above kVetoNoiseMul x the coding-noise RMS
	// (GrainPreserve::CodingNoiseCodes) starts vetoing, fully at twice that.
	constexpr double kVetoNoiseMul = 4.0;
	// With vectors: blocks whose trust (.z) is at or below kTrustMin are untrusted; a tile with
	// kVetoUntrustedShare of its area untrusted keeps gain 1.
	constexpr double kTrustMin = 0.5;
	constexpr double kVetoUntrustedShare = 0.25;
	constexpr double kCutMul = 3.0;      // x VetoCodes
	constexpr double kAheadMaxRatio = 2.5;
	// P-TD E4 (owner 12-05): the fine band carries the grain; its gain deviates from the source by at most this fraction.
	constexpr double kGrainGainBound = 0.10;
	constexpr int kRingSlots = 128;      // per-frame history slots (the window is far shorter)
	// The band passes keep their neighbourhoods in shared memory, sized for the sigmas at this
	// scale (4320 lines = 4.0: 23,808 B fast low-band / 21,492 B fast measure-apply, both < 32 KB;
	// non-fast path steps down dynamically against gpu->glsl.max_shmem_size in Prepare()).
	constexpr double kMaxScale = 4.0;

	// F120: keep DetailPulse band scale consistent with ScaleForHeight at 4K (2.0 at 2160 lines).
	inline double Scale(double planeLines)
	{
		if (!std::isfinite(planeLines) || planeLines <= 0.0)
			return 1.0;
		return (std::min)(kMaxScale, (std::max)(1.0, planeLines / 1080.0));
	}
	// The fine band's Gaussian is the U2 unit's one band Gaussian (ND03: VpUnit::BandFromBase::BandRadius, ceil(3 sigma), at
	// least one tap; FIX-B2-ND03: the same radius as the old ceil(3 sigma - 1e-9), no minimum, at every scale this module runs).
	inline int FineRadius(double scale) { return VpUnit::BandFromBase::BandRadius(VpUnit::BandFromBase::kSigmaFine * scale); }
	inline double FineWeight(int i, double scale) { return VpUnit::BandFromBase::BandWeight(i, VpUnit::BandFromBase::kSigmaFine * scale); }
	inline double WideSigma(double scale) { return VpUnit::BandFromBase::kSigmaBase * scale; }
	struct CpuBandResult
	{
		std::vector<float> samples;
		bool fromBandMemo = false;
		std::string fallbackReason;
	};
	CpuBandResult AcquireFineCpuBand(const std::vector<float>& plane, int w, int h, double scale,
		VpSkeleton::SkeletonMemo* memo = nullptr, uint64_t seq = 0);
	CpuBandResult AcquireWideCpuBand(const std::vector<float>& halfPlane, int hw, int hh, double scale,
		VpSkeleton::SkeletonMemo* memo = nullptr, uint64_t seq = 0);
	inline double ClampCap(double cap) { return !(cap >= kCapMin) ? kCapMin : (cap > kCapMax ? kCapMax : cap); }
	inline double RateHz(double sourceHz) { return (std::isfinite(sourceHz) && sourceHz > 0.0) ? sourceHz : kReferenceHz; }
	inline int WindowFrames(double sourceHz)
	{
		const double n = kWindowSeconds * RateHz(sourceHz), hi = kRingSlots - 2;
		return static_cast<int>(std::lround(!(n > 1.0) ? 1.0 : (n > hi ? hi : n)));
	}
	inline double DecayPerFrame(double sourceHz) { return std::pow(kDecayPerSecond, 1.0 / RateHz(sourceHz)); }
	inline double EightBitStep(int colorDepth) { return std::pow(2.0, (std::max)(8, (std::min)(16, colorDepth)) - 8); }
	inline double FloorEnergy(int colorDepth)
	{
		const double f = kFloorCodes8 * EightBitStep(colorDepth);
		return f * f;
	}
	inline double VetoCodes(double bitrateQuality, int colorDepth)
	{
		return kVetoNoiseMul * GrainPreserve::CodingNoiseCodes(bitrateQuality) * EightBitStep(colorDepth);
	}
	inline double CutCodes(double bitrateQuality, int colorDepth) { return kCutMul * VetoCodes(bitrateQuality, colorDepth); }
	// The gain law (gain_law in the shader).
	inline double Gain(double reference, double energy, double cap)
	{
		if (!std::isfinite(reference) || !std::isfinite(energy) || !(energy > 0.0)) return 1.0;
		const double r = reference / energy;
		if (r <= 1.0 + kDeadZone) return 1.0;
		return (std::max)(1.0, (std::min)(ClampCap(cap), std::sqrt(r / (1.0 + kDeadZone))));
	}
	// The fine band's gain cap (fine_cap in the shader): the user cap, bounded by the grain bound. The mid band keeps the user cap.
	inline double FineBandCap(double cap) { return (std::min)(ClampCap(cap), 1.0 + kGrainGainBound); }
	// P-TD E4: exact discrete 2D-separable centre impulse weights of D1 = Y - G(fine)Y and
	// D2 = G(fine)Y - Low2(wide)Y (where Low2 is 2x2 box -> GrainPreserve::LowWeight -> bilinear upsample).
	// For uncorrelated white grain, E[<Y' - Y, G>/<G, G>] = (g1 - 1)*c1 + (g2 - 1)*c2.
	inline void GrainImpulseShares(double scale, double& c1, double& c2)
	{
		const double h10 = FineWeight(0, scale);
		const double wideSigma = WideSigma(scale);
		const double w20 = GrainPreserve::LowWeight(0, wideSigma);
		const double w21 = GrainPreserve::LowWeight(1, wideSigma);
		const double h20 = (3.0 * w20 + w21) * 0.125;
		const double g10 = h10 * h10;
		const double g20 = h20 * h20;
		c1 = (std::max)(1e-6, 1.0 - g10);
		c2 = (std::max)(0.0, g10 - g20);
	}
	// P-TD E4: exact 2D-separable discrete Parseval white-grain variance transfer ratio ||H2||_2^2 / ||H1||_2^2
	// at reference grain scale 1.0 (scale-invariant above 2160 lines because grain size scales with GrainScale).
	// Used to subtract white-grain reference spillover rho_w * max(r1 - e1, 0) from (r2 - e2) before computing g2.
	inline double GrainBandEnergyRatio()
	{
		const int r1 = FineRadius(1.0);
		const double wideSigma = WideSigma(1.0);
		const int r2 = GrainPreserve::LowRadius(wideSigma);
		auto w1At = [&](int dx) -> double {
			return (dx >= -r1 && dx <= r1) ? FineWeight(dx, 1.0) : 0.0;
		};
		auto lHalf = [&](int k) -> double {
			return (k >= -r2 && k <= r2) ? 0.5 * GrainPreserve::LowWeight(k, wideSigma) : 0.0;
		};
		auto l2At = [&](int dx) -> double {
			const int h = (dx >= 0) ? (dx / 2) : ((dx - 1) / 2);
			return ((dx & 1) == 0) ? (0.75 * lHalf(h) + 0.25 * lHalf(h - 1)) : (0.75 * lHalf(h) + 0.25 * lHalf(h + 1));
		};
		const int lim = (std::max)(r1, 2 * r2 + 2);
		double s11 = 0.0, s12 = 0.0, s22 = 0.0;
		for (int dx = -lim; dx <= lim; ++dx)
		{
			const double a = w1At(dx);
			const double b = l2At(dx);
			s11 += a * a;
			s12 += a * b;
			s22 += b * b;
		}
		const double w10 = w1At(0);
		const double v1 = (std::max)(1e-12, 1.0 - 2.0 * w10 * w10 + s11 * s11);
		const double v2 = (std::max)(0.0, s11 * s11 - 2.0 * s12 * s12 + s22 * s22);
		return v2 / v1;
	}
	// P-TD E4 combined two-band gain law (CPU single source of truth matching REDUCE_BODY in DetailPulse.cpp):
	//   1. g1 = Gain(r1, e1, FineBandCap(cap))  (bounded by <= 1 + kGrainGainBound, never starved by g2)
	//   2. r2_sig = e2 + max((r2 - e2) - GrainBandEnergyRatio() * max(r1 - e1, 0), 0)
	//   3. mid_cap = min(ClampCap(cap), 1 + max(0, kGrainGainBound*(c1 + c2) - max(g1 - 1, 0)*c1) / c2)
	//   4. g2 = Gain(r2_sig, e2, mid_cap)
	inline void BandGains(double r1, double r2, double e1, double e2, double cap, double scale, double& g1Out, double& g2Out)
	{
		const double clampedCap = ClampCap(cap);
		const double fineCap = FineBandCap(clampedCap);
		double c1 = 1.0, c2 = 0.0;
		GrainImpulseShares(scale, c1, c2);
		c1 = (std::max)(c1, 1e-6);
		c2 = (std::max)(c2, 1e-6);
		const double gx = Gain(r1, e1, fineCap);
		const double r2Sig = e2 + (std::max)((r2 - e2) - GrainBandEnergyRatio() * (r1 > e1 ? r1 - e1 : 0.0), 0.0);
		const double remY = (std::max)(0.0, kGrainGainBound * (c1 + c2) - (std::max)(gx - 1.0, 0.0) * c1);
		const double midCap = (std::min)(clampedCap, 1.0 + remY / c2);
		const double gy = Gain(r2Sig, e2, midCap);
		g1Out = gx;
		g2Out = gy;
	}
	inline double VetoWeight(double change, double vetoCodes)
	{
		return 1.0 - RampMath::Smoothstep<double>(vetoCodes, 2.0 * vetoCodes, change, RampMath::SmoothRule::Unguarded);
	}
	inline double TrustWeight(double untrustedShare)
	{
		return 1.0 - RampMath::Smoothstep<double>(0.0, kVetoUntrustedShare, untrustedShare, RampMath::SmoothRule::Unguarded);
	}

	struct Params
	{
		double cap = kDefaultCap;      // detail_pulse_cap, clamped to [kCapMin, kCapMax]
		int colorDepth = 10;           // the signal's code depth
		double planeLines = 0.0;       // the picture's lines in this plane (re-based height); 0 = the luma plane's height
		double sourceHz = 0.0;         // the measured content rate; 0 = unknown (reference 23.976)
		double bitrateQuality = 1.0;   // SourceResolutionDetector reading (coding-noise allowance)
		// Vectors (optional): the de-judder's block field of this source frame (rgba = vx, vy in
		// native luma px, trust, error; one texel per 16x16 native block), only when valid for
		// this frame (MotionValidity). Null = the no-vector fallback.
		pl_tex field = nullptr;
		double fieldScale = 1.0;       // native px per plane px down (1 / re-base factor)
		double fieldScaleX = 0.0;      // across (0 = fieldScale)
		uint64_t sequence = 0;         // this source frame; a repeat (same) never advances the history
		// Hunt 3 F8/F9: a one-plane RGB(A) picture (an RGB capture, the subtitle move's composed
		// picture) is stabilised on its luma Y = Kr R + Kg G + Kb B, the same delta added to R, G
		// and B (adding d to R, G and B adds d to Y and leaves Cb, Cr unchanged, so it is the
		// YCbCr pulse exactly). lumaSystem: the YCbCr system the picture was decoded from (its
		// Kr, Kb; unknown = BT.2020 NC for BT.2020 primaries, else BT.709). codeLevels: the code
		// domain a float RGB picture's luma is measured in (the YCbCr source's levels, so a
		// composed picture reads the same codes as the planes it was made from; unknown = the
		// frame's own levels). A UNORM RGB plane reads its own codes.
		enum pl_color_system lumaSystem = PL_COLOR_SYSTEM_UNKNOWN;
		enum pl_color_levels codeLevels = PL_COLOR_LEVELS_UNKNOWN;
		// detail_pulse_fast (2026-10-18, default on): the same maths in fewer texture reads (2 x 2
		// quads by textureGather, the measure pass's low band reused by a new frame's apply pass,
		// blocks whose weight or gains are exactly 1 copied). Off = the original passes (A/B).
		bool fast = kDefaultFast;
		// Bug hunt 33 F1 (2026-10-31): the active picture (black bars left out), normalised over
		// the plane (x0, y0, x1, y1; the raster's trusted picture over its size: the re-base scales
		// the whole raster); empty = the whole plane. Only pixels wholly inside are measured and
		// changed, every code read is clamped to it (its edge acts as the plane's border, so the
		// bar edge is no unsharp-mask edge: no undershoot into the bars, no overshoot beside them),
		// and the bars come out as the source. PictureBounds() has the rounding.
		pl_rect2df picture{};
		// The reader of the source frame's scene group (the shared cut / fade verdict, U7 via P4); null = the skeleton's store.
		VpDetailRestore::SceneReaderFn sceneReader = nullptr;
		// cut_soft_reset (default on): soft reset on high-confidence non-cut candidate (SceneRestart.h).
		bool softReset = VpDetailRestore::kDefaultCutSoftReset;
		bool vectorVeto = false;  // W23-IR-H2: default OFF per SceneRestart.h:7 and 115:1435
		VpDetailRestore::VectorTrustReaderFn vectorTrustReader = nullptr;  // null = query memo P7/P2
		VpSkeleton::SkeletonMemo* memo = nullptr;   // optional: acquire shared kBandMemo GPU wide low band
		bool localExtremaClamp = false;             // M3-03: clamp restored luma to local 3x3 extrema to prevent DoG halos
	};

	// The active picture in plane px, inclusive (x0, y0, x1, y1): the pixels wholly inside the
	// normalised rectangle. False (out = the whole plane) when it is empty, covers the plane, or
	// no pixel is wholly inside.
	inline bool PictureBounds(const pl_rect2df& r, int w, int h, int out[4])
	{
		out[0] = 0;
		out[1] = 0;
		out[2] = w - 1;
		out[3] = h - 1;
		const float x0 = (std::min)(r.x0, r.x1), x1 = (std::max)(r.x0, r.x1);
		const float y0 = (std::min)(r.y0, r.y1), y1 = (std::max)(r.y0, r.y1);
		if (!(x1 > x0) || !(y1 > y0) || w <= 0 || h <= 0)
			return false;
		const double eps = 1e-4;
		const int lx = (std::max)(0, static_cast<int>(std::ceil(x0 * static_cast<double>(w) - eps)));
		const int ly = (std::max)(0, static_cast<int>(std::ceil(y0 * static_cast<double>(h) - eps)));
		const int hx = (std::min)(w - 1, static_cast<int>(std::floor(x1 * static_cast<double>(w) + eps)) - 1);
		const int hy = (std::min)(h - 1, static_cast<int>(std::floor(y1 * static_cast<double>(h) + eps)) - 1);
		if (hx < lx || hy < ly || (lx == 0 && ly == 0 && hx == w - 1 && hy == h - 1))
			return false;
		out[0] = lx;
		out[1] = ly;
		out[2] = hx;
		out[3] = hy;
		return true;
	}

	// Hunt 3 F8: Kr, Kg, Kb of a YCbCr system (the luma of an RGB picture). Inline: adaptive
	// scaling uses it too (bug hunt 33 F3).
	// The table lives in core/LumaWeights.h (ND02); this forwards to it.
	inline void LumaWeights(enum pl_color_system system, enum pl_color_primaries primaries, double out[3])
	{
		LumaCoeff::ForSystem(system, primaries, out);
	}

	// Diagnostics (tests, one GPU at a time): GPU time per pass kind - 0 measure, 1 reduce,
	// 2 apply, 3 low band (detail_pulse_fast; look-ahead and other-geometry passes are not
	// timed) - averaged over the completed passes since the last reset.
	void SetPassTimers(pl_gpu gpu, bool on);
	void PassTimes(double ms[4], bool reset);

	class Module
	{
	public:
		Module() = default;
		Module(const Module&) = delete;
		Module& operator=(const Module&) = delete;
		~Module();   // frees the CPU state only: call Release(gpu) first for the textures

		// Restores luma of `source` into this module's texture; repeated seq reapplies stored decision on picture's own bands.
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& out, bool upstreamModified = false);
		// Applies held decision (HistorySequence()) on a picture of another geometry without advancing history.
		bool ApplyForeign(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& out);
		// Optional look-ahead: measure the next source frame's band energies (its luma plane,
		// in the same domain as Apply's: only when no re-base is engaged) so the reference
		// can include it. Safe to skip.
		bool MeasureAhead(pl_gpu gpu, pl_dispatch dispatch, pl_tex luma, uint64_t sequence, const Params& params);
		// Hunt 3 F4: the look-ahead in Apply's domain. Apply measures the frame after VP's
		// debander; the next frame is debanded the same way first (per picture, the debander's
		// look-ahead slot, its hold left alone) when `debander` and a threshold are given.
		bool MeasureAhead(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& next, uint64_t sequence, const Params& params,
			VpDebander::Module* debander, const VpDebander::Params* deband);
		// A discontinuity (MotionValidity invalidation, re-base factor change, cut known to
		// the caller): the history restarts at the next frame.
		void Forget();
		void Release(pl_gpu gpu);
		// True while any GPU texture this module owns is allocated (FeatureTextureIdle's "holds").
		bool HoldsTextures() const;
		const std::string& LastError() const { return error; }
		unsigned long long Failures() const { return failures; }
		unsigned long long Frames() const { return frames; }
		// Diagnostics (read-only): the source frame the history last advanced on, the
		// consecutive frames behind it, and how many Apply calls used a look-ahead.
		uint64_t HistorySequence() const;
		int HistoryFrames() const;
		unsigned long long AheadFrames() const { return aheadUsed; }
		// Frames restarted because no scene group was readable (never judged privately).
		unsigned long long SceneMissing() const { return sceneMissing; }
		// The last judged frame had no scene record and restarted (shown in Ctrl+I / Config status, never silent).
		bool SceneJudgeUnavailable() const { return sceneUnavailable; }
		const char* SceneJudgeWhy() const { return sceneWhy ? sceneWhy : VpDetailRestore::SceneUnavailableWhy(); }
		// U7 v3 partial reset on fades (SceneRestart.h): partials, fade-without-keep restarts, and last history keep (1 = no fade, 0 = restart).
		unsigned long long ScenePartials() const { return scenePartials; }
		unsigned long long SceneFadeRestarts() const { return sceneFadeRestarts; }
		float LastHistoryKeep() const { return lastHistoryKeep; }
		// cut_soft_reset: soft-reset frame count (0 with Params::softReset off) and strength sum.
		unsigned long long SceneSoftResets() const { return sceneSoftResets; }
		double SceneSoftStrengthSum() const { return sceneSoftStrengthSum; }
		// cut_soft_reset M3: provisional-only inactivity status (SoftResetWatch) and waiting frame count.
		bool SceneSoftResetInactive() const { return softWatch.Inactive(); }
		unsigned long long SceneSoftWaiting() const { return softWatch.waiting; }
		unsigned long long BandMemoHits() const;
		unsigned long long BandMemoFallbacks() const;
		const std::string& LastBandMemoFallback() const;
		unsigned long long P11EnergyHits() const;
		unsigned long long P11EnergyFallbacks() const;
		const std::string& LastP11EnergyFallback() const;
		// M3: non-empty when the last measure read the shared P11 CROP product of the active picture (the success line, never log-only).
		const std::string& LastP11CropNote() const;
		bool LastP11CropBandsMissing() const;   // the crop product has no grain-split bands (engages product.detail_pulse.crop)
		unsigned long long SceneVectorVetoes() const;
		unsigned long long AheadSceneHits() const;
		unsigned long long AheadSceneRestarts() const;
		unsigned long long AheadSceneFallbacks() const;
		const std::string& LastAheadSceneFallback() const;

	private:
		struct Impl;
		Impl* impl = nullptr;
		std::string error, lastBandMemoFallback, lastP11EnergyFallback, lastAheadSceneFallback, lastP11CropNote;
		bool lastP11CropBandsMissing = false;
		unsigned long long failures = 0, frames = 0, aheadUsed = 0, sceneMissing = 0, scenePartials = 0, sceneFadeRestarts = 0;
		unsigned long long sceneSoftResets = 0, sceneVectorVetoes = 0, bandMemoHits = 0, bandMemoFallbacks = 0, p11EnergyHits = 0, p11EnergyFallbacks = 0;
		unsigned long long aheadSceneHits = 0, aheadSceneRestarts = 0, aheadSceneFallbacks = 0;
		GeneralRate::FallbackNotice rateNotice;   // TR-12: sourceHz == 0 (kReferenceHz assumed) shows as "rate assumed"
		double sceneSoftStrengthSum = 0.0;
		VpDetailRestore::SoftResetWatch softWatch;
		bool sceneUnavailable = false;
		const char* sceneWhy = nullptr;
		float lastHistoryKeep = 1.0f;
	};
}
