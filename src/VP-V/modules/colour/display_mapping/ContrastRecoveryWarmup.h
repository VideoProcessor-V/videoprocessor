// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/FallbackCatalog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

// Contrast-recovery 0 <-> >0 crossing shader warm-up (L2 Stage B): pure CPU contract, key, and hold gate.
//
// When DmCurve::RecoveryFromNeed flips color_map_params.contrast_recovery across the 0 <-> >0 boundary
// (e.g. cold-start 0.3 -> 0.0 once SourceResolutionMonitor publishes a clean reading, or mid-stream ABR
// drop 0.0 -> 0.3), libplacebo either drops the feature-extraction pyramid and fuses downscaling +
// tone map + gamut map + color encoding into a new shader, or inserts the pyramid and splits the passes.
// Compiling that new variant on the render thread stalls playback and fails the render-compile counter.
//
// A private-device worker (ContrastRecoveryWarmupJob.h) compiles the opposite polarity into its own
// private pl_cache and publishes serialized bytes for between-window adoption on the render thread.
// Until Ready (adopted), this gate holds contrast_recovery on the currently compiled polarity visibly
// within the same derived hold budget as VpMotionWarmup::Gate / VpRebaseWarmup::Gate, and bypasses
// visibly on timeout/failure so the feature is never permanently locked.
//
// Pure, header-only, C++14, no libplacebo, no Windows, no clock (caller passes seconds).
namespace VpContrastRecoveryWarmup
{
	enum class Status { Missing, Pending, Ready, Failed };

	// Matches libplacebo renderer.c get_feature_map(): contrast recovery extracts a feature pyramid
	// only when contrast_recovery > 0 and contrast_smoothness > 1.0 (below/at 1.0 the lowpass is disabled).
	inline bool EffectiveContrastRecoveryActive(float recovery, float smoothness)
	{
		return recovery > 0.0f && smoothness > 1.0f;
	}

	struct PlaneKey
	{
		std::string format;
		int w = 0;
		int h = 0;
		int components = 0;
		bool flipped = false;
		double shiftX = 0.0;
		double shiftY = 0.0;
		int mapping[4] = { 0, 0, 0, 0 };
	};

	struct FrameKey
	{
		std::vector<PlaneKey> planes;
		int reprSys = 0;
		int reprLevels = 0;
		int reprAlpha = 0;
		int sampleDepth = 0;
		int colorDepth = 0;
		int bitShift = 0;
		bool hasDovi = false;
		int doviPivots[3] = { 0, 0, 0 };
		unsigned int doviMethod[3] = { 0u, 0u, 0u };
		int primaries = 0;
		int transfer = 0;
		bool isHdr = false;
		double hdrPrim[8] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
		double cropW = 0.0;
		double cropH = 0.0;
		bool cropFlipX = false;
		bool cropFlipY = false;
		int rotation = 0;
		int field = 0;
		unsigned long long lutSignature = 0;
		int lutType = 0;
		bool hasProfile = false;
	};

	// Everything that decides the GLSL shader text of pl_render_image across a contrast_recovery 0 <-> >0 flip.
	struct Contract
	{
		unsigned long long revision = 0;        // device / settings generation (nlsPreparationRevision)
		bool targetActive = false;              // target polarity: true (effective CR on) vs false (off)
		bool processedSource = false;           // true when temporal renderer renders into intermediate float16
		bool needsToneAdaptation = true;        // true when HDR tone adaptation actually runs for source -> target
		FrameKey source;
		FrameKey target;

		// Color map fields that affect shader text (lut_size is a dynamic 1D texture size, not baked into GLSL).
		std::string toneMappingFunction;
		int toneMappingScaling = 0;
		std::string gamutMapping;
		int hdrMetadata = 0;
		double contrastSmoothness = 3.5;        // libplacebo default; <= 1.0 disables feature pyramid, > 1.0 sets cr_w/cr_h
		double contrastRecoveryValue = 0.0;     // baked into GLSL when !dynamicConstants; 0.0 when dynamicConstants
		double filmStrength = 0.0;              // libplacebo 7.377 film_strength (0.0 on 7.360)
		bool vpGamutCompression = false;        // libplacebo 7.377 vp_gamut_compression
		bool showClipping = false;
		double masteringClip = 0.0;             // libplacebo 7.377 mastering_clip
		bool dynamicTarget = false;             // libplacebo 7.377 dynamic_target
		bool lut3dTricubic = false;
		bool gamutExpansion = false;
		bool inverseToneMapping = false;
		bool forceToneMappingLut = false;
		bool visualizeLut = false;
		bool vpvIdentityPqPassthrough = false;  // libplacebo Beta vpv_identity_pq_passthrough

		// Render parameter fields that affect shader text and pass fusion.
		std::string upscaler;
		std::string downscaler;
		std::string planeUpscaler;
		std::string planeDownscaler;
		std::string frameMixer;
		bool hasSigmoid = false;
		bool hasPeakDetect = false;
		bool peakAllowDelayed = false;
		bool hasDeband = false;
		int debandIterations = 0;
		bool hasDither = false;
		int ditherMethod = 0;
		int ditherLutSize = 0;
		bool ditherTemporal = false;
		int ditherTransfer = 0;
		std::string errorDiffusion;
		bool hasColorAdjustment = false;
		bool hasCone = false;
		int coneMask = 0;
		double coneStrength = 1.0;
		bool hasBlend = false;
		bool hasDeinterlace = false;
		bool hasDistort = false;
		unsigned long long renderLutSignature = 0;
		int renderLutType = 0;
		bool skipAntiAliasing = false;
		bool disableLinearScaling = false;
		bool disableBuiltinScalers = false;
		bool correctSubpixelOffsets = false;
		bool forceDither = false;
		bool disableDitherGammaCorrection = false;
		bool disableFbos = false;
		bool forceLowBitDepthFbos = false;
		bool dynamicConstants = false;
		bool fboFloat32 = false;
		bool outputFboFloat32 = false;

		// Live hook pass-boundary topology (stage barrier bitmask + color-hook stages + repair/ER twins + ordered signatures).
		unsigned int hookBarrierStages = 0;
		unsigned int colorHookStages = 0;
		bool hasEncodingRepair = false;
		bool hasExtendedRangeRestore = false;
		bool hasExtendedRangeRestoreTex = false;
		unsigned int barrierBeforeErRestoreStages = 0;
		bool hasUntwinnedColorHook = false;
		unsigned long long liveHooksSignature = 0;
		std::string adapterEnvTag;
	};

	namespace detail
	{
		struct StringSink
		{
			std::ostringstream out;
			StringSink() { out.imbue(std::locale::classic()); }
			void Text(const char* text) { out << '|' << (text ? text : ""); }
			void Int(long long value) { out << '|' << value; }
			void Real(double value)
			{
				const double clean = std::isnan(value)
					? std::numeric_limits<double>::quiet_NaN()
					: (value == 0.0 ? 0.0 : value);
				if (std::isnan(clean))
					out << "|nan";
				else
					out << '|' << clean;
			}
		};

		struct HashSink
		{
			unsigned long long hash = 14695981039346656037ULL;
			void Byte(unsigned char value)
			{
				hash ^= value;
				hash *= 1099511628211ULL;
			}
			void Mix(unsigned long long value)
			{
				for (int i = 0; i < 8; ++i)
					Byte(static_cast<unsigned char>(value >> (8 * i)));
			}
			void Text(const char* text)
			{
				if (text)
				{
					for (; *text; ++text)
						Byte(static_cast<unsigned char>(*text));
				}
				Byte(0xFF);
			}
			void Int(long long value) { Mix(static_cast<unsigned long long>(value)); }
			void Real(double value)
			{
				const double clean = std::isnan(value)
					? std::numeric_limits<double>::quiet_NaN()
					: (value == 0.0 ? 0.0 : value);
				unsigned long long bits = 0x7ff8000000000000ULL;
				if (!std::isnan(clean))
					std::memcpy(&bits, &clean, sizeof(bits));
				Mix(bits);
			}
		};

		template <class Sink>
		inline bool VisitFrame(const FrameKey& f, Sink& sink)
		{
			if (f.planes.empty())
				return false;
			sink.Int(static_cast<long long>(f.planes.size()));
			for (const PlaneKey& p : f.planes)
			{
				if (p.format.empty() || p.w <= 0 || p.h <= 0)
					return false;
				sink.Text(p.format.c_str());
				sink.Int(p.w);
				sink.Int(p.h);
				sink.Int(p.components);
				sink.Int(p.flipped ? 1 : 0);
				sink.Real(p.shiftX);
				sink.Real(p.shiftY);
				for (int m : p.mapping)
					sink.Int(m);
			}
			sink.Int(f.reprSys);
			sink.Int(f.reprLevels);
			sink.Int(f.reprAlpha);
			sink.Int(f.sampleDepth);
			sink.Int(f.colorDepth);
			sink.Int(f.bitShift);
			sink.Int(f.hasDovi ? 1 : 0);
			for (int p : f.doviPivots)
				sink.Int(p);
			for (unsigned int m : f.doviMethod)
				sink.Int(static_cast<long long>(m));
			sink.Int(f.primaries);
			sink.Int(f.transfer);
			sink.Int(f.isHdr ? 1 : 0);
			for (double pr : f.hdrPrim)
				sink.Real(pr);
			sink.Real(f.cropW);
			sink.Real(f.cropH);
			sink.Int(f.cropFlipX ? 1 : 0);
			sink.Int(f.cropFlipY ? 1 : 0);
			sink.Int(f.rotation);
			sink.Int(f.field);
			sink.Int(static_cast<long long>(f.lutSignature));
			sink.Int(f.lutType);
			sink.Int(f.hasProfile ? 1 : 0);
			return true;
		}
	}

	template <class Sink>
	inline bool VisitContract(const Contract& c, Sink& sink)
	{
		sink.Text("contrast_recovery");
		sink.Int(static_cast<long long>(c.revision));
		sink.Int(c.targetActive ? 1 : 0);
		sink.Int(c.processedSource ? 1 : 0);
		sink.Int(c.needsToneAdaptation ? 1 : 0);
		if (!detail::VisitFrame(c.source, sink) || !detail::VisitFrame(c.target, sink))
			return false;
		sink.Text(c.toneMappingFunction.c_str());
		sink.Int(c.toneMappingScaling);
		sink.Text(c.gamutMapping.c_str());
		sink.Int(c.hdrMetadata);
		sink.Real(c.contrastSmoothness);
		sink.Real(c.contrastRecoveryValue);
		sink.Real(c.filmStrength);
		sink.Int(c.vpGamutCompression ? 1 : 0);
		sink.Int(c.showClipping ? 1 : 0);
		sink.Real(c.masteringClip);
		sink.Int(c.dynamicTarget ? 1 : 0);
		sink.Int(c.lut3dTricubic ? 1 : 0);
		sink.Int(c.gamutExpansion ? 1 : 0);
		sink.Int(c.inverseToneMapping ? 1 : 0);
		sink.Int(c.forceToneMappingLut ? 1 : 0);
		sink.Int(c.visualizeLut ? 1 : 0);
		sink.Int(c.vpvIdentityPqPassthrough ? 1 : 0);
		sink.Text(c.upscaler.c_str());
		sink.Text(c.downscaler.c_str());
		sink.Text(c.planeUpscaler.c_str());
		sink.Text(c.planeDownscaler.c_str());
		sink.Text(c.frameMixer.c_str());
		sink.Int(c.hasSigmoid ? 1 : 0);
		sink.Int(c.hasPeakDetect ? 1 : 0);
		sink.Int(c.peakAllowDelayed ? 1 : 0);
		sink.Int(c.hasDeband ? 1 : 0);
		sink.Int(c.debandIterations);
		sink.Int(c.hasDither ? 1 : 0);
		sink.Int(c.ditherMethod);
		sink.Int(c.ditherLutSize);
		sink.Int(c.ditherTemporal ? 1 : 0);
		sink.Int(c.ditherTransfer);
		sink.Text(c.errorDiffusion.c_str());
		sink.Int(c.hasColorAdjustment ? 1 : 0);
		sink.Int(c.hasCone ? 1 : 0);
		sink.Int(c.coneMask);
		sink.Real(c.coneStrength);
		sink.Int(c.hasBlend ? 1 : 0);
		sink.Int(c.hasDeinterlace ? 1 : 0);
		sink.Int(c.hasDistort ? 1 : 0);
		sink.Int(static_cast<long long>(c.renderLutSignature));
		sink.Int(c.renderLutType);
		sink.Int(c.skipAntiAliasing ? 1 : 0);
		sink.Int(c.disableLinearScaling ? 1 : 0);
		sink.Int(c.disableBuiltinScalers ? 1 : 0);
		sink.Int(c.correctSubpixelOffsets ? 1 : 0);
		sink.Int(c.forceDither ? 1 : 0);
		sink.Int(c.disableDitherGammaCorrection ? 1 : 0);
		sink.Int(c.disableFbos ? 1 : 0);
		sink.Int(c.forceLowBitDepthFbos ? 1 : 0);
		sink.Int(c.dynamicConstants ? 1 : 0);
		sink.Int(c.fboFloat32 ? 1 : 0);
		sink.Int(c.outputFboFloat32 ? 1 : 0);
		sink.Int(static_cast<long long>(c.hookBarrierStages));
		sink.Int(static_cast<long long>(c.colorHookStages));
		sink.Int(c.hasEncodingRepair ? 1 : 0);
		sink.Int(c.hasExtendedRangeRestore ? 1 : 0);
		sink.Int(c.hasExtendedRangeRestoreTex ? 1 : 0);
		sink.Int(static_cast<long long>(c.barrierBeforeErRestoreStages));
		sink.Int(c.hasUntwinnedColorHook ? 1 : 0);
		sink.Int(static_cast<long long>(c.liveHooksSignature));
		if (!c.adapterEnvTag.empty())
			sink.Text(c.adapterEnvTag.c_str());
		return true;
	}

	inline std::string MakeKey(const Contract& c)
	{
		detail::StringSink sink;
		if (!VisitContract(c, sink))
			return std::string();
		return sink.out.str();
	}

	inline unsigned long long Signature(const Contract& c)
	{
		detail::HashSink sink;
		return VisitContract(c, sink) ? sink.hash : 0ULL;
	}

	inline std::string Label(const Contract& c)
	{
		const std::string mode = c.targetActive ? "on" : "off";
		if (c.source.planes.empty() || c.target.planes.empty())
			return "contrast recovery " + mode;
		return "contrast recovery " + mode + " (" + std::to_string(c.source.planes[0].w) + "x" +
			std::to_string(c.source.planes[0].h) + " -> " + std::to_string(c.target.planes[0].w) + "x" +
			std::to_string(c.target.planes[0].h) + ")";
	}

	struct Step
	{
		bool allow = true;     // true: switch polarity now; false: stay on currently compiled polarity
		bool submit = false;   // true: hand the key to the background worker now
		bool pending = false;  // status flag: warm-up in flight
		bool failed = false;   // visible failure while retrying
		bool bypass = false;   // allowed without a warmed cache (budget/failures/no-key/no-cache); visible
		std::string log;       // state-change log line (empty when unchanged)
		std::string status;    // visible fallback status text (empty = none)
	};

	inline FallbackCatalog::Decision FallbackDecision(const std::string& status)
	{
		return status.empty()
			? FallbackCatalog::Released("contrast recovery warm-up")
			: FallbackCatalog::Engaged("contrast recovery warm-up", status);
	}

	class Gate
	{
	public:
		// Same derived policy constants as VpRebaseWarmup::Gate and VpMotionWarmup::Gate.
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
				return Skip("the contrast-recovery contract cannot be keyed", label);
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
				timedOut = false;
				resumed = false;
			}
			if (nowSeconds < since)
				since = nowSeconds;
			if (IsKnownReady(key) || status == Status::Ready)
			{
				Remember(key);
				if (announced)
				{
					char text[192];
					std::snprintf(text, sizeof(text),
						"Contrast-recovery shader warm-up ready for %s after %.1f s; switching now",
						label.c_str(), nowSeconds - since);
					step.log = text;
					announced = false;
				}
				timedOut = false;
				epochActive = false;
				epochBypass = false;
				return step;
			}
			if (epochActive && nowSeconds < epochLast)
			{
				epochLast = nowSeconds;
				if (nowSeconds < epochStart)
					epochStart = nowSeconds;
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
				char text[220];
				std::snprintf(text, sizeof(text),
					"contrast-recovery shader warm-up for %s did not finish within %.0f s; switching on demand",
					label.c_str(), kHoldBudgetSeconds);
				step.bypass = true;
				step.status = text;
				if (!epochLogged)
				{
					epochLogged = true;
					step.log = std::string("Contrast-recovery shader warm-up for ") + label + " did not finish within " +
						std::to_string(static_cast<int>(kHoldBudgetSeconds)) +
						" s of holding; switching on demand (a stall is possible)";
				}
				return step;
			}
			if (failures >= kMaxFailures)
				return FailureBypass(label);
			step.allow = false;
			if (status == Status::Failed)
			{
				step.failed = true;
				step.status = "contrast-recovery switch waiting: shader warm-up for " + label +
					" failed; keeping current polarity, retrying";
				if (nowSeconds >= retryAt)
				{
					if (++failures >= kMaxFailures)
						return FailureBypass(label);
					step.submit = true;
					retryAt = nowSeconds + retrySeconds;
					char text[220];
					std::snprintf(text, sizeof(text),
						"Contrast-recovery shader warm-up for %s failed; keeping current polarity, retry in %.0f s",
						label.c_str(), retrySeconds);
					step.log = text;
					const double cap = kRetryMaxSeconds;   // by value: C++14 constexpr member not ODR-used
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
				if (++failures >= kMaxFailures)
					return FailureBypass(label);
				timedOut = true;
				step.log = "Contrast-recovery shader warm-up for " + label + " is taking too long (" +
					std::to_string(failures) + " of " + std::to_string(kMaxFailures) +
					"); keeping current polarity until it finishes";
			}
			if (timedOut)
			{
				step.failed = true;
				step.pending = false;
				step.status = "contrast-recovery switch waiting: shader warm-up for " + label +
					" is taking too long; keeping current polarity";
				return step;
			}
			if (!announced)
			{
				announced = true;
				step.log = "Contrast-recovery pending shader warm-up for " + label + " (keeping current polarity)";
			}
			step.status = "contrast-recovery pending shader warm-up for " + label + " (keeping current polarity)";
			return step;
		}

		Step Skip(const std::string& why, const std::string& label)
		{
			Step step;
			step.bypass = true;
			step.status = "contrast-recovery shader warm-up bypassed for " + label + " (" + why + "); switching on demand";
			if (skipReason != why)
			{
				skipReason = why;
				step.log = "Contrast-recovery shader warm-up bypassed for " + label + ": " + why +
					"; switching on demand (a stall is possible)";
			}
			return step;
		}

		void NoteReady(const std::string& key)
		{
			if (!key.empty())
				Remember(key);
		}

		void Reset()
		{
			ready.clear();
			activeKey.clear();
			skipReason.clear();
			announced = false;
			timedOut = false;
			failures = 0;
			bypassLogged = false;
			resumed = false;
			epochActive = false;
			epochBypass = false;
			epochLogged = false;
		}

		bool IsKnownReady(const std::string& key) const
		{
			return std::find(ready.begin(), ready.end(), key) != ready.end();
		}

	private:
		Step FailureBypass(const std::string& label)
		{
			Step step;
			step.bypass = true;
			step.status = "contrast-recovery shader warm-up failed for " + label + "; switching on demand";
			if (!bypassLogged)
			{
				bypassLogged = true;
				step.log = "Contrast-recovery shader warm-up for " + label + " failed or timed out " +
					std::to_string(failures) + " times; switching on demand (a stall is possible)";
			}
			return step;
		}

		void Remember(const std::string& key)
		{
			if (IsKnownReady(key))
				return;
			if (ready.size() >= kMaxReadyKeys)
				ready.erase(ready.begin());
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
