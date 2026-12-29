// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>

#include <libplacebo/shaders/custom.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sstream>
#include <string>
#include <vector>

// Motion engine shader warm-up: the contract (key), the gate and the decision of when the engine is wanted
// (fix soak-shader, spec 4a). The de-judder's matcher / estimate passes, the interpolator, the rendered warp (6d) and the
// render variant with its PRE_OUTPUT cache hook and the output-encoding repair were compiled lazily on the render
// thread at their first use: a 3-4 s stall and dropped frames (HLSL -> DXBC takes 1.6-2.2 s per large shader). A
// preparation worker (MotionWarmupJob.h) compiles them into the renderer's shared pl_cache on a private device;
// until it reports Ready this gate holds the engine's first live estimate on the current path (no motion: the
// vectors' users fall back until a fresh pair), visibly, and never longer than a hold budget.
//
// Pure, header-only, C++14, no clock of its own (the caller passes seconds): unit-tested on the CPU. The gate is the
// twin of VpRebaseWarmup::Gate (same policy constants, one message family for the motion engine): that class names the
// re-base in every status and fallback text, so it cannot be shared without changing those texts.
namespace VpMotionWarmup
{
	enum class Status { Missing, Pending, Ready, Failed };

	// The motion engine may be used for this source: de-judder strength above zero, an interpolation mode, the
	// occlusion mask, hiccup repair (fill_gaps) or an analysis demand for an estimate.
	template <class Settings>
	inline bool Wanted(const Settings& s, bool analysisEstimateDemand)
	{
		using Mode = decltype(s.interpolation);
		return s.dejudderStrength > 0.0 || s.dejudderStrengthEven > 0.0 || s.interpolation != Mode::Off || s.occlusionMask ||
			s.interpolationFillGaps || analysisEstimateDemand;
	}

	// ---- the contract -------------------------------------------------------------------------------------------
	enum class LumaPath { Yuv, RgbLuma, NativeRgb };

	// A plane's description (the job builds worker-owned textures of it); not part of the key beyond format and match size.
	struct PlaneDesc
	{
		std::string format;   // the libplacebo format name ("" = no plane)
		int w = 0, h = 0;
	};

	// The motion contract: everything that decides the shader text of the matcher / interpolator / 6d render variant.
	struct Contract
	{
		LumaPath path = LumaPath::Yuv;
		std::vector<std::string> planeFormats;   // luma, then chroma ("" or absent: none)
		double chromaShiftX = 1.0, chromaShiftY = 1.0;
		int matchWidth = 0, matchHeight = 0;     // the matcher's input size (the luma plane)
		bool warp = false;                       // the extras warp A's rendered picture (6d); else the source warp
		bool occlusionMask = false;
		bool nlsMapping = false;
		std::string targetFormat;                // the render target's first plane format
		std::vector<std::string> hooks;          // the frame's hooks in the LIVE chain's order (OutputHookOrder.h)
		unsigned long long revision = 0;         // device / settings generation
		// Extra fields (not in the per-axis contract): the matcher settings that are baked into shader text (MatcherSignature),
		// the interpolator on / its grain, and a signature of the render frames' colour contract.
		unsigned long long matcherSignature = 0;
		bool interpolator = false;
		int grain = 0;
		unsigned long long renderSignature = 0;
		bool dejudderConfigured = true;          // true: source/rendered de-judder may run (default true keeps existing callers/tests unchanged)
		bool sceneCamera = false;                // CAMERA-BUILD-SPEC-2 s5: precompile 33+4 scene camera HLSL shaders in motion warm-up
	};

	namespace detail
	{
		struct StringSink
		{
			std::ostringstream out;
			void Text(const char* text) { out << '|' << text; }
			void Int(long long value) { out << '|' << value; }
			void Real(double value) { out << '|' << value; }
		};
		struct HashSink
		{
			unsigned long long hash = 14695981039346656037ULL;
			void Byte(unsigned char value) {
				hash ^= value;
				hash *= 1099511628211ULL;
			}
			void Mix(unsigned long long value) { for (int i = 0; i < 8; ++i) Byte(static_cast<unsigned char>(value >> (8 * i))); }
			void Text(const char* text) {
				for (; *text; ++text) Byte(static_cast<unsigned char>(*text));
				Byte(0xFF);
			}
			void Int(long long value) { Mix(static_cast<unsigned long long>(value)); }
			void Real(double value) {
				unsigned long long bits = 0;
				std::memcpy(&bits, &value, sizeof(bits));
				Mix(bits);
			}
		};

		// Every matcher setting that is baked into shader text (WarpHeader), as the matcher is built from it. The measured
		// rates (sourceHz, referenceRateHz) are NOT part of it: rate-derived values reach the shaders as uniforms (fade_lo/hi,
		// rate, hysteresis); the one structural use, `holdHysteresis > 1`, is decided from the raw setting here.
		template <class Sink>
		inline void MatcherSettings(const Dejudder::Settings& m, Sink& sink)
		{
			for (float v : { m.matchTolerance, m.consistencyPixels, m.minTrustedShare, m.motionScaleLo, m.motionScaleHi, m.trustScaleFull,
				m.strengthRate, m.estLambda, m.estSplitSad, m.holdFeatherPx, m.taperSad, m.rollLo, m.rollHi, m.rollFloor, m.objectStrength,
				m.textureTolerance, m.cutHistogram, m.fadeFloor, m.verifyShare, m.verifyFactor, m.pixelTrustLo, m.pixelTrustHi,
				m.pixelTrustLoUntrusted, m.pixelTrustHiUntrusted, m.landingCheck, m.referenceHeight, m.pixelOwnTexture, m.pixelOwnError,
				m.pixelFastFrom, m.pixelFastFloor })
				sink.Real(v);
			for (int v : { m.coarseRange, m.holdHysteresis })
				sink.Int(v);
			for (bool v : { m.globalPrior, m.vectorSmooth, m.occlusionFill, m.estCandidates, m.estQpel, m.estStillZero, m.estGate, m.estSplit,
				m.blockTaper, m.motionRolloff, m.lowRes, m.lowResAll, m.globalTwo, m.regionalHold, m.fadeMatch, m.verifyPixels, m.pixelTrust,
				m.sourceWarpCatmull, m.generalRates, m.pictureArea, m.opticalFlow, m.opticalFlowCandidate, m.opticalFlowSeed,
				m.opticalFlowGlobal, m.opticalFlowGlobalFallback, m.opticalFlowCostTrust, m.opticalFlowFbCheck, m.historyFixes,
				m.pixelTrustedVectors, m.pixelTrustMotion, m.sceneCamera })
				sink.Int(v ? 1 : 0);
		}
	}

	// The matcher settings that decide shader text, as one 64-bit signature (the Contract's matcherSignature).
	inline unsigned long long MatcherSignature(const Dejudder::Settings& settings)
	{
		detail::HashSink sink;
		detail::MatcherSettings(settings, sink);
		return sink.hash;
	}

	// The contract visited into a sink (readable text or a hash): false when it cannot be keyed (no luma plane / match size).
	template <class Sink>
	inline bool VisitContract(const Contract& c, Sink& sink)
	{
		sink.Text("motion");
		sink.Int(static_cast<long long>(c.revision));
		sink.Int(static_cast<long long>(c.path));
		sink.Int(static_cast<long long>(c.planeFormats.size()));
		for (const std::string& format : c.planeFormats)
			sink.Text(format.c_str());
		sink.Real(c.chromaShiftX);
		sink.Real(c.chromaShiftY);
		sink.Int(c.matchWidth);
		sink.Int(c.matchHeight);
		sink.Int(c.warp ? 1 : 0);
		sink.Int(c.occlusionMask ? 1 : 0);
		sink.Int(c.nlsMapping ? 1 : 0);
		sink.Text(c.targetFormat.c_str());
		sink.Int(static_cast<long long>(c.hooks.size()));
		for (const std::string& hook : c.hooks)
			sink.Text(hook.c_str());
		sink.Int(static_cast<long long>(c.matcherSignature));
		sink.Int(c.interpolator ? 1 : 0);
		sink.Int(c.grain);
		sink.Int(static_cast<long long>(c.renderSignature));
		sink.Int(c.dejudderConfigured ? 1 : 0);
		sink.Int(c.sceneCamera ? 1 : 0);
		return !c.planeFormats.empty() && !c.planeFormats[0].empty() && c.matchWidth > 0 && c.matchHeight > 0;
	}

	// A stable, readable identity of the contract; empty when it cannot be keyed.
	inline std::string MakeKey(const Contract& c)
	{
		detail::StringSink sink;
		if (!VisitContract(c, sink)) return std::string();
		return sink.out.str();
	}

	// A cheap signature, to notice a changed contract without building the text every frame.
	inline unsigned long long Signature(const Contract& c)
	{
		detail::HashSink sink;
		return VisitContract(c, sink) ? sink.hash : 0ULL;
	}

	inline std::string Label(const Contract& c)
	{
		return std::to_string(c.matchWidth) + "x" + std::to_string(c.matchHeight) +
			(c.path == LumaPath::Yuv ? "" : c.path == LumaPath::RgbLuma ? " RGB luma" : " RGB");
	}

	// ---- the hooks de-judder WILL submit -----------------------------------------------------------------------------
	// Plain facts, no device and no state: what the CONFIGURED de-judder adds to the frame's chain once it engages (the same
	// condition DejudderCacheStage::Register applies, taken from the settings and not from the current Active state).
	struct EngagedFacts
	{
		bool extrasConfigured = false;   // de-judder strength above zero (the extras may run)
		bool warpRendered = false;       // dejudder_warp_rendered (6d)
		bool interpolationOff = true;    // an interpolating frame draws its own refreshes: no cache hook
		bool nlsMapped = true;           // no NLS in the chain, or its map is known (an unknown NLS shader keeps the source path)
		bool repairNeeded = false;       // OutputEncodingRepair::Needed for the chain with the cache hook (7.360.1; false on Beta 377)
	};

	namespace detail
	{
		// A hook that only runs at OUTPUT (the occlusion mask, the quantiser): the cache goes before them. NOT the repair: it ranks
		// first (OutputHookOrder::Ranks::kEncodingRepair 100 < kDejudderCache 248), so the cache goes after a live repair.
		inline bool OutputStageOnly(const std::string& name)
		{
			if (name == "occlusion_mask")
				return true;
			if (name.compare(0, 3, "pl:") != 0)
				return false;
			const unsigned long stages = std::strtoul(name.c_str() + 3, nullptr, 16);
			return stages != 0 && (stages & ~static_cast<unsigned long>(PL_HOOK_OUTPUT)) == 0;
		}
	}

	// The live chain (previous frame, by name, in OutputHookOrder order) plus the hooks engagement adds, each at its position:
	// `encoding_repair` first (rank 100), `dejudder_cache` after the PRE_OUTPUT hooks and before the OUTPUT-stage ones (rank 248).
	// Identical before and after the first engagement: nothing is added that the live chain already has.
	inline std::vector<std::string> EngagedHooks(const std::vector<std::string>& live, const EngagedFacts& facts)
	{
		std::vector<std::string> out = live;
		const auto has = [&out](const char* name) { return std::find(out.begin(), out.end(), name) != out.end(); };
		const bool cache = facts.extrasConfigured && facts.warpRendered && facts.interpolationOff && facts.nlsMapped;
		if (cache && !has("dejudder_cache"))
		{
			auto at = out.begin();
			while (at != out.end() && !detail::OutputStageOnly(*at))
				++at;
			out.insert(at, "dejudder_cache");
		}
		if (cache && facts.repairNeeded && !has("encoding_repair"))
			out.insert(out.begin(), "encoding_repair");
		return out;
	}

	// ---- the gate -----------------------------------------------------------------------------------------------
	struct Step
	{
		bool allow = true;     // true: the engine's estimate may run this frame; false: stay on the current path
		bool submit = false;   // true: hand the key to the worker now
		bool pending = false;  // the status line / "preparing" flag: warm-up in flight
		bool failed = false;   // visible failure: warm-up unavailable or too slow, current path until retry
		bool bypass = false;   // allowed WITHOUT a compiled warm-up (budget, failures, no key, no cache); visible
		std::string log;       // a line to log (only on a state change; empty otherwise)
		std::string status;    // a plain-language status for the fallback / status surfaces (empty = none)
	};

	// The "Fallbacks engaged" entry: engaged while there is a status, released otherwise.
	inline FallbackCatalog::Decision FallbackDecision(const std::string& status)
	{
		return status.empty() ? FallbackCatalog::Released("motion warm-up") : FallbackCatalog::Engaged("motion warm-up", status);
	}

	// Spec 5b: visible presentation of one gate step (hold/status/fallback appear only when engagement was requested).
	struct Presentation
	{
		bool hold = false;
		std::string status;
		FallbackCatalog::Decision fallback = FallbackDecision(std::string());
	};

	inline Presentation Present(bool engagementRequested, const Step& step)
	{
		Presentation p;
		if (!engagementRequested)
			return p;
		p.hold = !step.allow;
		p.status = step.status;
		p.fallback = FallbackDecision(step.status);
		return p;
	}

	class Gate
	{
	public:
		// The same policy constants as VpRebaseWarmup::Gate.
		static constexpr double kTimeoutSeconds = 45.0;
		static constexpr double kRetryFirstSeconds = 5.0;
		static constexpr double kRetryMaxSeconds = 60.0;
		static constexpr size_t kMaxReadyKeys = 16;
		static constexpr int kMaxFailures = 3;
		static constexpr double kHoldBudgetSeconds = 3.0 * kTimeoutSeconds;
		static constexpr double kEpochGraceSeconds = 10.0;

		Step Evaluate(bool wanted, const std::string& key, const std::string& label, Status status, double nowSeconds)
		{
			Step step;
			if (!wanted)
			{
				announced = false;
				resumed = true;
				return step;
			}
			if (key.empty())
				return Skip("the motion contract cannot be keyed", label);
			skipReason.clear();
			if (key != activeKey)
			{
				activeKey = key;
				since = nowSeconds;
				retryAt = 0.0;
				retrySeconds = kRetryFirstSeconds;
				announced = false;
				timedOut = false;
				failures = 0;
				bypassLogged = false;
				resumed = false;
			}
			else if (resumed)
			{
				since = nowSeconds;
				resumed = false;
			}
			if (IsKnownReady(key) || status == Status::Ready)
			{
				Remember(key);
				if (announced)
				{
					char text[160];
					std::snprintf(text, sizeof(text), "Motion shader warm-up ready for %s after %.1f s; the motion engine starts",
						label.c_str(), nowSeconds - since);
					step.log = text;
					announced = false;
				}
				timedOut = false;
				epochActive = false;
				epochBypass = false;
				return step;
			}
			if (!epochActive || nowSeconds - epochLast > kEpochGraceSeconds)
			{
				epochActive = true;
				epochStart = nowSeconds;
				epochBypass = false;
				epochLogged = false;
			}
			epochLast = nowSeconds;
			if (!epochBypass && nowSeconds - epochStart > kHoldBudgetSeconds)
				epochBypass = true;
			if (epochBypass)
			{
				char text[200];
				std::snprintf(text, sizeof(text), "motion shader warm-up for %s did not finish within %.0f s; compiling on demand",
					label.c_str(), kHoldBudgetSeconds);
				step.bypass = true;
				step.status = text;
				if (!epochLogged)
				{
					epochLogged = true;
					step.log = std::string("Motion shader warm-up for ") + label + " did not finish within " +
						std::to_string(static_cast<int>(kHoldBudgetSeconds)) + " s of holding; the motion engine now compiles on demand (a stall is possible)";
				}
				return step;
			}
			if (failures >= kMaxFailures)
				return FailureBypass(label);
			step.allow = false;
			if (status == Status::Failed)
			{
				step.failed = true;
				step.status = "motion engine waiting: shader warm-up for " + label + " failed; current path continues, retrying";
				if (nowSeconds >= retryAt)
				{
					if (++failures >= kMaxFailures) return FailureBypass(label);
					step.submit = true;
					retryAt = nowSeconds + retrySeconds;
					char text[200];
					std::snprintf(text, sizeof(text), "Motion shader warm-up for %s failed; staying on the current path, retry in %.0f s",
						label.c_str(), retrySeconds);
					step.log = text;
					const double cap = kRetryMaxSeconds;   // by value: a constexpr static member is not ODR-used (C++14)
					retrySeconds = (std::min)(cap, retrySeconds * 2.0);
					since = nowSeconds;
					timedOut = false;
				}
				return step;
			}
			step.pending = true;
			if (status == Status::Missing)
				step.submit = true;
			if (nowSeconds - since > kTimeoutSeconds)
			{
				since = nowSeconds;
				if (++failures >= kMaxFailures) return FailureBypass(label);
				timedOut = true;
				step.log = "Motion shader warm-up for " + label + " is taking too long (" + std::to_string(failures) + " of " +
					std::to_string(kMaxFailures) + "); staying on the current path until it finishes";
			}
			if (timedOut)
			{
				step.failed = true;
				step.pending = false;
				step.status = "motion engine waiting: shader warm-up for " + label + " is taking too long; current path continues";
				return step;
			}
			if (!announced)
			{
				announced = true;
				step.log = "Motion engine pending shader warm-up for " + label + " (current path continues)";
			}
			step.status = "motion engine pending shader warm-up for " + label + " (current path continues)";
			return step;
		}

		// The warm-up cannot work for a reason known to the caller (no key, shader cache disabled, no worker): the engine
		// proceeds on demand, visibly, and the reason is logged once until it changes.
		Step Skip(const std::string& why, const std::string& label)
		{
			Step step;
			step.bypass = true;
			step.status = "motion shader warm-up skipped for " + label + " (" + why + "); compiling on demand";
			if (skipReason != why)
			{
				skipReason = why;
				step.log = "Motion shader warm-up skipped for " + label + ": " + why +
					"; the motion engine compiles on demand (a stall is possible)";
			}
			return step;
		}

		void NoteReady(const std::string& key) { if (!key.empty()) Remember(key); }

		// A device / settings change: the compiled variants no longer apply.
		void Reset()
		{
			ready.clear();
			activeKey.clear();
			announced = false;
			timedOut = false;
			failures = 0;
			bypassLogged = false;
			resumed = false;
			epochActive = false;
			epochBypass = false;
			epochLogged = false;
			skipReason.clear();
		}

		bool IsKnownReady(const std::string& key) const { return std::find(ready.begin(), ready.end(), key) != ready.end(); }

	private:
		Step FailureBypass(const std::string& label)
		{
			Step step;
			step.bypass = true;
			step.status = "motion shader warm-up unavailable for " + label + "; compiling on demand";
			if (!bypassLogged)
			{
				bypassLogged = true;
				step.log = "Motion shader warm-up for " + label + " failed or timed out " + std::to_string(failures) +
					" times; the motion engine now compiles on demand (a stall is possible)";
			}
			return step;
		}
		void Remember(const std::string& key)
		{
			if (IsKnownReady(key)) return;
			if (ready.size() >= kMaxReadyKeys) ready.erase(ready.begin());
			ready.push_back(key);
		}
		std::vector<std::string> ready;
		std::string activeKey;
		std::string skipReason;
		double since = 0.0;
		double retryAt = 0.0;
		double retrySeconds = kRetryFirstSeconds;
		double epochStart = 0.0;
		double epochLast = 0.0;
		bool announced = false;
		bool timedOut = false;
		bool bypassLogged = false;
		bool resumed = false;
		bool epochActive = false;
		bool epochBypass = false;
		bool epochLogged = false;
		int failures = 0;
	};
}
