// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/repair/RepairStackOrder.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>

#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <cstdint>
#include <string>
#include <vector>

namespace VpSkeleton { class SkeletonMemo; }

// Stage 12 §2b / §2d (owner 2026-10-15): VP's HDR-safe debander in signal domain (fixed
// sample ring, no added grain, optional vector-informed weight hold, spatial grain guard or
// grain split on the SHARED products only: P10 / P10c or kBandMemo for the low band, P11 for the tensor). CF-D A (owner 11-29): the
// module has no private grain split and no private tensor; a plane without the shared products is returned unchanged and the reason
// is shown (GrainProductsMissingReason, FallbackCatalog "deband.grain_products_missing").
namespace VpDebander
{
	struct Params
	{
		double thresholdCodes = 0.0, radiusScale = 1.0;
		int colorDepth = 10;
		pl_tex field = nullptr, grainError = nullptr;
		double fieldScale = 1.0, fieldScaleX = 0.0;
		uint64_t sequence = 0;
		double holdAlpha = 0.5, grainCodes = 2.0;
		bool grainGuard = true, grainSplit = true;
		VpSkeleton::SkeletonMemo* memo = nullptr;
	};

	// The threshold in codes from the readings (spec 2d / 2b): the content's
	// level step (2^(colorDepth - effectiveBits) codes, x1.5 for the mean's
	// spread) and, for a poor bitrate quality, up to three 8-bit steps. 0 =
	// nothing to deband.
	// snapLevels (source_coding_fixes on, hunt 2 sweep): the occupancy reading counts a few
	// in-between codes (an upscale's ramps, a PQ remap) and so reads 8-bit content in a 10-bit
	// signal at ~8.8 bits, which would give 1.5 x 2^1.2 = 3.4 codes: below the real 4-code
	// step. Content has a whole number of bits, so the step is taken at floor(bits + 0.1)
	// (8.8 -> 8 -> 6 codes), and readings within half a bit of the signal depth are the
	// signal's own depth (true 10-bit with grain reads 9.6 or more). false = the earlier formula.
	double Strength(double effectiveBits, int colorDepth, double bitrateQuality, bool useQuality, bool snapLevels = false);

	class Module
	{
	public:
		Module() = default;
		Module(const Module&) = delete;
		Module& operator=(const Module&) = delete;

		enum class StatusScope
		{
			Auto = 0,
			Main = 1,
			Extra = 2,
			None = 3,
		};

		// `source` with every plane debanded into this module's textures;
		// false (and `out` untouched) on any failure: the caller renders the
		// frame as it was. `slot` 0 = the main frame (keeps the hold state),
		// 1 = a de-judder extra or phase picture (decides per frame, leaves the hold state alone); hunt 3:
		// kSlotLookAhead = the detail pulse's look-ahead picture, kSlotCrossfade = the
		// crossfade's path being left (both per frame, the state left alone; their own
		// textures, so the frame a lower slot returned stays valid).
		// `statusScope` separates main-path status latches from Path::Extra when both share slot 1.
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& out, int slot = 0,
			StatusScope statusScope = StatusScope::Auto);
		void Release(pl_gpu gpu);
		// True while any GPU texture this module owns is allocated (FeatureTextureIdle's "holds").
		bool HoldsTextures() const;
		// A motion discontinuity (MotionValidity, plan step 1 E): the hold weights
		// belong to the frames before it; the next frame starts a new hold run.
		// A missed-capture gap keeps the sequence contiguous, so the sequence
		// check alone would carry the hold across it.
		void ForgetHold() {
			weightSequence = 0;
			prevValid = false;
		}
		// Interpolation Stage B: a source frame no refresh showed (a source faster than the
		// display). The hold carries over it - the last weights stand for it - so the next
		// shown frame still holds; a broken run (ForgetHold on an invalidation, a hole) does
		// not carry.
		void CarryHold(uint64_t sequence)
		{
			if (weightSequence != 0 && sequence == weightSequence + 1)
			{
				weightSequence = sequence;
				prevValid = false;
			}
		}
		uint64_t HoldSequence() const { return weightSequence; }
		void SetHoldSequenceForTest(uint64_t sequence) { weightSequence = sequence; }
		// The grain guard's busy-share texture of a slot's plane (grainGuard on, grainSplit off; null otherwise): the guard parity test.
		pl_tex GuardTextureForTest(int slot, int plane) const
		{
			return (slot >= 0 && slot < kSlots && plane >= 0 && plane < PL_MAX_PLANES) ? guard[slot][plane] : nullptr;
		}
		// CF-D A: non-empty while the last Apply returned a plane UNCHANGED because the shared grain products ((P10 | P10c | kBandMemo)
		// AND P11) were missing; the first such plane's reason. Empty after an Apply that served every plane (and after Release).
		const std::string& GrainProductsMissingReason() const { return lastGrainProductsMissing; }
		const std::string& LastError() const { return error; }
		const std::string& LastFailureError() const { return lastFailureError; }
		// R1-W1-RES (doc 72 item 2): the debander is the FALLBACK LAYER under temporal detail (order TD -> deband -> CR). Its read path
		// of td.maps (validity, stability) and coding_evidence: reset 1 = not requested, the debander decides exactly as today
		// everywhere; a requested engine with a product absent keeps today's deband everywhere and says so (engaged decision).
		const TdProducts::ReadResult& TemporalDetailRead() const { return tdRead; }
		// WP9 (wave S2): repair stack order is TD -> deband -> contrast recovery (fallback layer under TD).
		// Built on status refresh (not per-frame); when TD is requested but unusable the line says so and why,
		// appended by the host to the "VP deband" status line (recovers by itself).
		// API present, not wired (TD v2 unwired): StackStatusLine() has no host caller yet; TD is off.
		RepairStack::Plan StackPlan() const { return RepairStack::Decide(tdRead.requested, tdRead.usable, tdRead.reason); }
		std::string StackStatusLine() const { return StackPlan().status; }
		unsigned long long Failures() const { return failures; }
		// True after an Apply that failed, false after an Apply that succeeded and after Release (Failures() is the
		// lifetime diagnostic counter; the host's fallback decisions follow this one so a transient failure recovers).
		bool LastApplyFailed() const { return lastApplyFailed; }
		// The non-empty product fallback reasons (grain guard, band memo, JND, edge map), in that order, joined by "; ".
		std::string ProductFallbackReason() const;
		// Separate per-extra product fallback reasons (never clobbers main-path status latches).
		std::string ExtraProductFallbackReason() const;
		unsigned long long HeldFrames() const { return held; }
		unsigned long long BandMemoHits() const;
		unsigned long long BandMemoFallbacks() const;
		const std::string& LastBandMemoFallback() const;
		unsigned long long GrainGuardHits() const;
		unsigned long long GrainGuardFallbacks() const;
		const std::string& LastGrainGuardFallback() const;
		unsigned long long JndHits() const;
		unsigned long long JndFallbacks() const;
		const std::string& LastJndFallback() const;
		// M3: non-empty when the last frame read the shared P11 / P12 CROP products of the active picture (the success line).
		const std::string& LastCropProductNote() const;
		const std::string& LastRgbLumaNote() const;   // a one-plane RGB frame: the luma-equivalent Y' the shared P11 / P12 were measured on (CF-D D3)
		bool LastCropBandsMissing() const;   // the crop product has no grain-split bands (engages product.debander.crop)
		unsigned long long EdgeMapHits() const;
		unsigned long long EdgeMapFallbacks() const;
		const std::string& LastEdgeMapFallback() const;
		static constexpr int kSlotLookAhead = 2;
		static constexpr int kSlotCrossfade = 3;

	private:
		static constexpr int kSlots = 4;
		pl_gpu ownerGpu = nullptr;
		pl_tex out[kSlots][PL_MAX_PLANES] = {};
		pl_tex weight[2][PL_MAX_PLANES] = {};   // blur weights (slot 0): this source frame's and the previous one's
		pl_tex weightDummy = nullptr;           // 1x1 r32f sink bound on non-main slots (reuses the compiled shader, no cold compile)
		pl_tex weightDummy2 = nullptr;          // 1x1 rg32f sink bound on non-main SEMI_CHROMA slots
		pl_tex guard[kSlots][PL_MAX_PLANES] = {};   // grainGuard: the spatial grain share per 16x16 block
		VpvGpu::ParamSsboPool paramSsboPool[kSlots];
		void ForgetGpuHandles();
		static StatusScope ResolveStatusScope(int slot, StatusScope scope);
		bool ApplyImpl(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& out, int slot,
			StatusScope statusScope);
		bool lastApplyFailed = false;
		int curIndex = 0;                        // weight[curIndex] = weightSequence's
		bool prevValid = false;                  // weight[1 - curIndex] = weightSequence - 1's
		uint64_t weightSequence = 0;
		int weightW[2][PL_MAX_PLANES] = {}, weightH[2][PL_MAX_PLANES] = {};
		float weightRect[2][PL_MAX_PLANES][4] = {};
		std::string error, lastFailureError, lastBandMemoFallback, lastGrainGuardFallback, lastJndFallback, lastCropNote, lastEdgeMapFallback, headerScratch;
		std::string extraGrainGuardFallback, extraBandMemoFallback, extraJndFallback, extraEdgeMapFallback;
		std::string lastGrainProductsMissing, lastRgbLumaNote;
		bool lastCropBandsMissing = false;
		std::vector<pl_shader_desc> descScratch;
		TdProducts::ReadResult tdRead;
		unsigned long long failures = 0, held = 0, bandMemoHits = 0, bandMemoFallbacks = 0;
		unsigned long long grainGuardHits = 0, grainGuardFallbacks = 0, jndHits = 0, jndFallbacks = 0;
		unsigned long long edgeMapHits = 0, edgeMapFallbacks = 0;
	};
}
