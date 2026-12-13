// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// output.dither / dither need: the HOST SEAM (setting dither_need = off | auto, default off).
//
// DitherNeed.h is the law and the temporal state; DitherNeedGpu.h the GPU block pass. This header is the per-frame decision
// the output-finish segment takes before the sigma-delta runs, from the shared products only (rule 25: nothing is recomputed,
// no private frame history):
//
//   P12 light level   LightLevel::Lut (live fill via the Entrance seam, G6; absent today = visible fallback)
//   P11 region stats  RegionEvidence::View + GrainView (block statistics, banding, grain level)
//   P14 source quality  SourceIdentity::QualityView (the ONE read API; the tier and the quality 0..1 decide HOW MUCH extra
//                       amplitude a clean source needs: DitherNeed(quality) = 1 - quality scales the wanted amplitude)
//
// Every outcome that is not "on" is VISIBLE: the FallbackCatalog "dither need" entry (Ctrl+I line / Config status) with the
// named missing inputs, and counted (Counters). A product older than kMaxProductAgeSeconds counts as missing (kStaleProduct).
// Off, and the Original pathway, return at once: no product is read, no state is touched except the tracker reset, nothing
// is counted or reported (off == byte-identical; the sigma-delta's dither_need parameter stays 0, nothing is bound).
//
// LINK-NOISE limit: the extra dither is judged by its OWN limit, not by the +-5 % grain rule (owner design intent, doc 115
// items 12-13; tools/eval/link_noise.py): noise against plain + 4 at most kLinkNoiseLimitShadow in shadow blocks where the
// grain is already below the link step (sigmaOut < kLinkNoiseShadowSigmaOut) and kLinkNoiseLimitElsewhere elsewhere. The limit
// is a named constant here (the acceptance gate of the offline evaluation and of the owner's A/B), not a hidden literal.
//
// Pure CPU, header-only, C++14, deterministic (no clock: ages and dt are passed in; nothing is hard-coded to a rate or size).
#pragma once

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/source_analysis/identity/SourceQualityView.h>
#include <VP-V/modules/output/dither/DitherNeed.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace DitherNeedSeam
{
	// ---- the LINK-NOISE limit (its own constants; doc 115 items 12-13) -------------------------------------------------
	constexpr double kLinkNoiseLimitShadow = 1.40;       // noise vs plain + 4, shadow blocks (sigmaOut < kLinkNoiseShadowSigmaOut)
	constexpr double kLinkNoiseLimitElsewhere = 1.05;    // noise vs plain + 4, every other block
	constexpr double kLinkNoiseShadowSigmaOut = 0.35;    // grain rms in link codes below which the "grain" is quantiser noise

	inline double LinkNoiseLimit(double sigmaOutCodes)
	{
		return sigmaOutCodes < kLinkNoiseShadowSigmaOut ? kLinkNoiseLimitShadow : kLinkNoiseLimitElsewhere;
	}
	inline bool LinkNoiseWithinLimit(double noiseRatio, double sigmaOutCodes)
	{
		return noiseRatio <= LinkNoiseLimit(sigmaOutCodes);
	}

	// A shared product older than this (source seconds, measured by the caller) is not trusted: it counts as missing.
	constexpr double kMaxProductAgeSeconds = 0.5;

	// What the host has this frame. Every pointer may be null (product absent). Ages are seconds since the product was
	// filled (0 = this frame); < 0 = unknown, treated as fresh.
	struct Feed
	{
		const RegionEvidence::GrainView* grain = nullptr;            // P11 grain level (CPU view)
		const RegionEvidence::View* evidence = nullptr;              // P11 region block statistics
		const LightLevel::Lut* lut = nullptr;                        // P12 light level
		const SourceIdentity::QualityView* quality = nullptr;        // P14 source quality (tier, quality)
		double grainAgeSeconds = 0.0, evidenceAgeSeconds = 0.0, lutAgeSeconds = 0.0;
		int colorBits = 8;                                           // the link's colour depth (SigmaDeltaDomain::Domain::color)
		int sourceBits = 0;                                          // source colour depth (0 = unspecified / same as link)
		bool domainSupported = true;                                 // the sigma-delta can serve this output domain
		double dtSeconds = 0.0;                                      // measured frame interval; <= 0 = unknown
		bool discontinuity = false;                                  // cut, resync, re-base, context change
		bool gpuGrainValid = false;                                  // live GPU P10 blocks texture present
		bool gpuEvidenceValid = false;                               // live GPU P11 precursor textures present
		bool nlsActive = false;                                      // GEM-224: non-linear stretch active (affine placement invalid)
		unsigned extraMissing = 0;                                   // additional DitherNeed::Missing bits (GPU validation / bind)
	};

	struct Counters
	{
		uint64_t framesOn = 0, framesNotNeeded = 0, framesUnavailable = 0, framesStale = 0, framesClassicalQuality = 0, framesNlsDeclined = 0;
	};

	struct Outcome
	{
		DitherNeed::Result result = DitherNeed::Result::Off;
		bool active = false;                  // the setting was on and the Original pathway was not
		unsigned missing = 0;                 // DitherNeed::Missing bits
		bool extraAllowed = false;            // result == On: the GPU block pass may run and be bound
		bool classicalQuality = false;        // true when P14 QualityView fell back to classical while On
		double qualityNeed = 1.0;             // 0..1: scales the wanted amplitude
		int tier = -1;
		DitherNeed::Params params;            // the law's parameters of this frame (aNeed scaled by qualityNeed)
		DitherNeed::Decision decision;        // the tracker's reset / off / status decision
		std::string status;                   // "" when not active; else the Ctrl+I / Config line
		FallbackCatalog::Decision fallback;   // engaged when the setting is on and an input is missing or stale
	};

	class Stage
	{
	public:
		Outcome Evaluate(bool requested, bool originalPathway, const Feed& f, const RegionEvidence::Grid& grid,
			const DitherNeed::Params& base = DitherNeed::Params())
		{
			Outcome o;
			o.fallback = FallbackCatalog::Released("dither need");
			if (!requested || originalPathway)
			{
				DitherNeed::FrameArgs off;
				off.enabled = false;
				tracker_.Decide(off);   // the next full frame resets e = target
				cache_.Reset();
				return o;
			}
			o.active = true;
			unsigned missing = f.extraMissing;
			auto isStaleAge = [](double ageSeconds)
			{
				return !std::isfinite(ageSeconds) || ageSeconds > kMaxProductAgeSeconds;
			};
			const bool stale =
				isStaleAge(f.lutAgeSeconds) || isStaleAge(f.evidenceAgeSeconds) || isStaleAge(f.grainAgeSeconds);
			if (!f.lut) missing |= DitherNeed::kNoLut;
			if (!f.gpuGrainValid && (!f.grain || !f.grain->CpuValid())) missing |= DitherNeed::kNoGrain;
			if (!f.gpuEvidenceValid && (!f.evidence || !f.evidence->Valid())) missing |= DitherNeed::kNoPrecursors;
			if (!f.domainSupported) missing |= DitherNeed::kUnsupportedDomain;
			if (f.nlsActive) missing |= DitherNeed::kNonLinearStretch;
			if (stale) missing |= DitherNeed::kStaleProduct;

			// Source quality decides how much of the wanted amplitude a source needs, floored by bit-depth quantization
			// when the source is finer than the link (GEM-022).
			bool classical = false;
			if (f.quality && std::isfinite(f.quality->quality))
			{
				const double rawNeed = SourceIdentity::DitherNeed(*f.quality);
				if (std::isfinite(rawNeed))
				{
					o.qualityNeed = (std::min)((std::max)(rawNeed, 0.0), 1.0);
					o.tier = f.quality->tier;
					classical = f.quality->fallback.engaged;
				}
				else
				{
					o.qualityNeed = 1.0;
					classical = true;
				}
			}
			else
			{
				o.qualityNeed = 1.0;
				classical = true;   // no view at all (or non-finite): the full designed amplitude, said in the status
			}
			// Bit-depth quantization floor (GEM-022): when sourceBits > colorBits (with colorBits > 0), one source code is
			// 2^(-sourceBits) and one link code is 2^(-colorBits), so the fraction of a link step not already quantized by
			// the source is 1 - 2^(colorBits - sourceBits) (e.g. 10->8 = 0.75, 12->8 = 15/16, 9->8 = 0.5, <= link = 0).
			// A clean high-bitrate source still needs link dithering for sub-link precision above the link depth.
			const double bitDepthFloor = (f.sourceBits > f.colorBits && f.colorBits > 0)
				? (1.0 - std::ldexp(1.0, f.colorBits - f.sourceBits))
				: 0.0;
			o.qualityNeed = (std::max)(o.qualityNeed, bitDepthFloor);
			o.params = base;
			o.params.aNeed = base.aBase + (base.aNeed - base.aBase) * o.qualityNeed;

			const double q = DitherNeed::QOut(f.colorBits);
			bool needed = true;
			if (f.lut && !(missing & DitherNeed::kNoLut))
				needed = cache_.Get(*f.lut, q, o.params);
			if (o.qualityNeed < 1e-3) needed = false;   // a clean same-or-coarser-depth source: nothing to add

			DitherNeed::FrameArgs a;
			a.params = o.params;
			a.grid = grid;
			a.dtSeconds = f.dtSeconds;
			a.discontinuity = f.discontinuity;
			a.enabled = true;
			a.missing = missing;
			a.needed = needed;
			a.colorBits = f.colorBits;
			a.lutFingerprint = f.lut ? f.lut->fingerprint : std::string();
			o.decision = tracker_.Decide(a);
			o.result = o.decision.result;
			o.missing = o.decision.missing;
			o.extraAllowed = o.result == DitherNeed::Result::On;
			o.status = o.decision.status;
			if (classical && o.result == DitherNeed::Result::On)
			{
				o.classicalQuality = true;
				o.status += " [" + std::string(SourceIdentity::ConsumerStatusText(SourceIdentity::QualityConsumer::DitherNeed)) + "]";
				++counters_.framesClassicalQuality;
			}
			o.fallback = FallbackCatalog::DitherNeed(true, DitherNeed::MissingText(o.missing));
			switch (o.result)
			{
			case DitherNeed::Result::On:
			++counters_.framesOn;
			break;
			case DitherNeed::Result::NotNeeded:
			++counters_.framesNotNeeded;
			break;
			case DitherNeed::Result::Unavailable:
				++counters_.framesUnavailable;
				if (o.missing & DitherNeed::kStaleProduct) ++counters_.framesStale;
				if (o.missing & DitherNeed::kNonLinearStretch) ++counters_.framesNlsDeclined;
				break;
			case DitherNeed::Result::Off: break;
			}
			return o;
		}

		// Converts an Evaluate() == On outcome to Unavailable when the subsequent GPU pass/bind fails.
		// undoCountedOn: false when called from a secondary-draw reuse path that did not increment counters_.framesOn.
		void RecordGpuFailure(Outcome& o, unsigned gpuMissing, bool undoCountedOn = true)
		{
			const unsigned m = gpuMissing ? gpuMissing : DitherNeed::kPassFailed;
			if (undoCountedOn && o.result == DitherNeed::Result::On && counters_.framesOn > 0) --counters_.framesOn;
			if (undoCountedOn && o.result == DitherNeed::Result::On && o.classicalQuality && counters_.framesClassicalQuality > 0) --counters_.framesClassicalQuality;
			o.classicalQuality = false;
			o.missing |= m;
			o.result = DitherNeed::Result::Unavailable;
			o.extraAllowed = false;
			o.decision.result = o.result;
			o.decision.off = true;
			o.decision.reset = false;
			o.decision.missing = o.missing;
			o.status = o.decision.status = DitherNeed::StatusOf(true, o.missing, true);
			o.fallback = FallbackCatalog::DitherNeed(true, DitherNeed::MissingText(o.missing));
			tracker_.Invalidate();
			++counters_.framesUnavailable;
			if (m & DitherNeed::kStaleProduct) ++counters_.framesStale;
			if (m & DitherNeed::kNonLinearStretch) ++counters_.framesNlsDeclined;
		}

		const Counters& Count() const { return counters_; }
		void Reset() {
			tracker_.Invalidate();
			cache_.Reset();
			counters_ = Counters();
		}

	private:
		DitherNeed::StateTracker tracker_;
		DitherNeed::NeedCache cache_;
		Counters counters_;
	};
}
