// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
/*
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */

#pragma once

// Rate-independent fast-attack / slow-release dynamic tone-mapping (DTM) peak
// luminance envelope tracker for HDR10+ fallback (CR:CO-C16, 115:COLOUR 32).
//
// When HDR10+ dynamic metadata is absent on an HDR10 frame or drops mid-stream,
// this tracker smooths measured scene peak luminance with asymmetric perceptual
// time constants via the shared OnePole unit (U23: alpha = 1 - exp(-1/(tau * f_src))):
//   - Fast attack (tau_attack = 0.05 s): Bloch's-law flash integration timescale;
//     converges > 90% within 3 * tau_attack = 0.15 s at any source rate to avoid
//     clipping bright highlights.
//   - Slow release (tau_release = 1.5 s, ratio 30:1): slow perceptual dark
//     adaptation to avoid brightness pumping on transient dark dips.
//   - Immediate 1-frame snap on a U7 confirmed cut so bright-to-dark cuts are
//     never over-dimmed.
//   - Always surfaces an explicit visible status string (zero silent fallbacks).

#include <VP-V/core/OnePole.h>
#include <VP-V/core/lib/SceneDescriptor.h>
#include <VP-V/modules/colour/display_mapping/DvMath.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace Hdr10PlusDtmFallback
{
	// Perceptually derived envelope time constants (seconds, rate-independent).
	constexpr double kDefaultTauAttackSeconds = 0.05;  // Bloch's-law flash response (~50 ms)
	constexpr double kDefaultTauReleaseSeconds = 1.5;  // perceptual dark adaptation (30 * tau_attack)
	constexpr double kMaxSt2084LuminanceNits = 10000.0; // SMPTE ST 2084 ceiling (prevents float +Inf overflow)

	// Converts Q6 analysis-axis luma stats (10-bit 0..1023 << 6 = 0..65472) into SMPTE ST 2084 nits.
	// When VpvAnalysisLumaSource ran with sourceCodingFixes && !OriginalPathway(), full-range sources
	// were already remapped into studio [64..940] (Q6 [4096..60160]) before P4 accumulation, so
	// p4InStudioDomain must be true regardless of renderImage.repr.levels; uses exact maxCodeQ6 / 65472.0
	// on the same kAxisQ6Max scale as SourceStats::NormalisedMean so uniform frames never violate peak >= avg.
	inline void MeasureNitsFromP4Codes(
		uint32_t maxCodeQ6,
		uint32_t hiBin,
		bool hasNonZeroHist,
		double meanNorm,
		bool p4InStudioDomain,
		double& outPeakNits,
		double& outAvgNits)
	{
		constexpr double kAxisMax = 1023.0;
		constexpr double kAxisQ6Max = 65472.0; // 1023u << 6 (Vpv::AnalysisDomain::kAxisQ6Max)
		constexpr double kStudioLo10 = 64.0;
		constexpr double kStudioSpan10 = 940.0 - 64.0;
		const double loCode = p4InStudioDomain ? (kStudioLo10 / kAxisMax) : 0.0;
		const double spanCode = p4InStudioDomain ? (kStudioSpan10 / kAxisMax) : 1.0;
		const auto codeToPq = [loCode, spanCode](double normAxis) {
			if (!std::isfinite(normAxis))
				return 0.0;
			const double v = (normAxis - loCode) / spanCode;
			return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
		};
		double peakNorm = 0.0;
		if (maxCodeQ6 > 0u)
		{
			const double raw = static_cast<double>(maxCodeQ6) / kAxisQ6Max;
			peakNorm = raw > 1.0 ? 1.0 : raw;
		}
		else if (hasNonZeroHist)
		{
			const double raw = static_cast<double>(hiBin) / kAxisMax;
			peakNorm = raw > 1.0 ? 1.0 : raw;
		}
		outPeakNits = DvMath::NitsFromPq(codeToPq(peakNorm));
		outAvgNits = DvMath::NitsFromPq(codeToPq(meanNorm));
	}

	// Single source of truth called by CoreSegments.inl for HDR10+ DTM fallback measurement input.
	// Priority:
	//   1. Valid dynamic HDR10+ scene peak/average.
	//   2. Upstream measured PQ luminance (renderImage.color.hdr.max_pq_y > 0).
	//   3. P4 source stats (Q6 codes).
	// When P4 is missing (`haveP4 == false`), ALWAYS outputs 0.0 / 0.0 — NEVER substitutes static
	// HDR10 MaxCLL / masteringDisplayMaxLuminance / MaxFALL into the DTM envelope tracker.
	struct FallbackMeasurementInput
	{
		bool hasValidDynamic = false;
		bool dynamicPeakPresent = false;
		double dynamicPeakNits = 0.0;
		bool dynamicAvgPresent = false;
		double dynamicAvgNits = 0.0;
		float upstreamMaxPqY = 0.0f;
		float upstreamAvgPqY = 0.0f;
		bool haveP4 = false;
		uint32_t p4MaxCodeQ6 = 0u;
		uint32_t p4HiBin = 0u;
		bool p4HasNonZeroHist = false;
		double p4MeanNorm = 0.0;
		bool p4InStudioDomain = true;
		// Carried explicitly so callers and tests exercise the contract that static HDR10 InfoFrame
		// values never enter the tracker when P4 is unavailable.
		double staticMaxCll = 0.0;
		double staticMasteringMaxNits = 0.0;
		double staticMaxFall = 0.0;
	};

	inline void ResolveFallbackMeasurement(
		const FallbackMeasurementInput& in,
		double& outPeakNits,
		double& outAvgNits)
	{
		outPeakNits = 0.0;
		outAvgNits = 0.0;
		if (in.hasValidDynamic)
		{
			outPeakNits = in.dynamicPeakPresent ? in.dynamicPeakNits : 0.0;
			outAvgNits = in.dynamicAvgPresent ? in.dynamicAvgNits : 0.0;
			return;
		}
		if (in.upstreamMaxPqY > 0.0f)
		{
			outPeakNits = DvMath::NitsFromPq(static_cast<double>(in.upstreamMaxPqY));
			outAvgNits = in.upstreamAvgPqY > 0.0f
				? DvMath::NitsFromPq(static_cast<double>(in.upstreamAvgPqY))
				: 0.0;
			return;
		}
		if (in.haveP4)
		{
			MeasureNitsFromP4Codes(
				in.p4MaxCodeQ6, in.p4HiBin, in.p4HasNonZeroHist, in.p4MeanNorm,
				in.p4InStudioDomain, outPeakNits, outAvgNits);
		}
	}

	struct Params
	{
		double tauAttackSeconds = kDefaultTauAttackSeconds;
		double tauReleaseSeconds = kDefaultTauReleaseSeconds;
	};

	struct State
	{
		bool active = false;             // true while substituting for missing/dropped HDR10+ metadata
		bool droppedMidStream = false;   // true if HDR10+ dynamic metadata was previously present and vanished
		bool snappedOnCut = false;       // true on the frame an immediate U7 cut snap occurred
		bool pendingCutSnap = false;     // true when a confirmed cut fell on a missing-P4 frame and waits for next valid peak
		double trackedPeakNits = 0.0;    // smoothed scene peak luminance (cd/m^2)
		double trackedAvgNits = 0.0;     // smoothed scene average luminance (cd/m^2)
		uint64_t fallbackFrames = 0;     // monotonic count of frames served by DTM fallback
		uint64_t cutSnaps = 0;           // monotonic count of immediate cut snaps
		std::string statusText;          // visible Ctrl+I / FallbackCatalog status text
	};

	class Tracker
	{
	public:
		explicit Tracker(const Params& params = Params{})
			: m_params(params)
		{}

		void Reset()
		{
			m_initialized = false;
			m_avgInitialized = false;
			m_seenDynamicMetadata = false;
			m_pendingCutSnap = false;
			m_state = State{};
		}

		// Called when valid HDR10+ dynamic metadata is present on the current frame.
		// Keeps the envelope seeded with the latest dynamic scene luminance so a
		// mid-stream metadata drop transitions smoothly with zero step discontinuity.
		void OnDynamicMetadataPresent(double scenePeakNits, double sceneAvgNits = -1.0)
		{
			auto clampSt2084 = [](double nits) { return nits > kMaxSt2084LuminanceNits ? kMaxSt2084LuminanceNits : nits; };
			m_seenDynamicMetadata = true;
			m_pendingCutSnap = false;
			m_state.active = false;
			m_state.droppedMidStream = false;
			m_state.snappedOnCut = false;
			m_state.pendingCutSnap = false;
			m_state.statusText.clear();
			if (std::isfinite(scenePeakNits) && scenePeakNits > 0.0)
			{
				m_state.trackedPeakNits = clampSt2084(scenePeakNits);
				if (std::isfinite(sceneAvgNits) && sceneAvgNits > 0.0)
				{
					m_state.trackedAvgNits = clampSt2084(sceneAvgNits);
					m_avgInitialized = true;
				}
				else if (std::isfinite(sceneAvgNits) && sceneAvgNits == 0.0 && m_avgInitialized)
				{
					m_state.trackedAvgNits = 0.0;
				}
				m_initialized = true;
			}
		}

		// Steps the asymmetric peak/average envelope when HDR10+ metadata is absent
		// or invalid. `sourceRateHz` is the measured source cadence; `confirmedCut`
		// comes from the shared U7 cut/fade judge and triggers a 1-frame snap.
		const State& StepFallback(double measuredPeakNits, double measuredAvgNits,
			double sourceRateHz, bool confirmedCut)
		{
			auto clampSt2084 = [](double nits) { return nits > kMaxSt2084LuminanceNits ? kMaxSt2084LuminanceNits : nits; };
			m_state.active = true;
			m_state.droppedMidStream = m_seenDynamicMetadata;
			m_state.snappedOnCut = false;
			++m_state.fallbackFrames;

			const bool peakValid = std::isfinite(measuredPeakNits) && measuredPeakNits > 0.0;
			const bool avgValid = std::isfinite(measuredAvgNits) && measuredAvgNits >= 0.0;
			const double clampedPeak = peakValid ? clampSt2084(measuredPeakNits) : 0.0;
			const double clampedAvg = avgValid ? clampSt2084(measuredAvgNits) : 0.0;

			if (!peakValid)
			{
				// Preserve cut snap across missing-P4 frames: keep it pending so the first valid
				// measurement of the new shot snaps cleanly instead of decaying over tau_release.
				// A second cut before any valid measurement simply keeps the snap pending (replaces it).
				if (confirmedCut && m_initialized)
					m_pendingCutSnap = true;
				m_state.pendingCutSnap = m_pendingCutSnap;
				if (m_initialized)
				{
					char buf[224];
					std::snprintf(buf, sizeof(buf),
						"HDR10+ DTM fallback: %s (no valid measured peak; holding %.0f nits%s)",
						m_state.droppedMidStream ? "metadata dropped mid-stream" : "dynamic metadata absent",
						m_state.trackedPeakNits,
						m_pendingCutSnap ? ", cut snap pending" : "");
					m_state.statusText = buf;
				}
				else
				{
					m_state.statusText = m_state.droppedMidStream
						? "HDR10+ DTM fallback: metadata dropped mid-stream (awaiting valid measured peak)"
						: "HDR10+ DTM fallback: dynamic metadata absent (awaiting valid measured peak)";
				}
				return m_state;
			}

			const bool applyCutSnap = confirmedCut || m_pendingCutSnap;
			m_pendingCutSnap = false;
			m_state.pendingCutSnap = false;

			if (!m_initialized || applyCutSnap)
			{
				const bool wasInitialized = m_initialized;
				m_state.trackedPeakNits = clampedPeak;
				if (avgValid)
				{
					m_state.trackedAvgNits = clampedAvg;
					m_avgInitialized = clampedAvg > 0.0;
				}
				else if (applyCutSnap)
				{
					m_state.trackedAvgNits = 0.0;
					m_avgInitialized = false;
				}
				m_initialized = true;
				if (wasInitialized && applyCutSnap)
				{
					m_state.snappedOnCut = true;
					++m_state.cutSnaps;
				}
			}
			else
			{
				const double alphaPeak = AlphaForTransition(clampedPeak, m_state.trackedPeakNits, sourceRateHz);
				m_state.trackedPeakNits += alphaPeak * (clampedPeak - m_state.trackedPeakNits);
				if (avgValid)
				{
					if (!m_avgInitialized)
					{
						m_state.trackedAvgNits = clampedAvg;
						m_avgInitialized = clampedAvg > 0.0;
					}
					else
					{
						const double alphaAvg = AlphaForTransition(clampedAvg, m_state.trackedAvgNits, sourceRateHz);
						m_state.trackedAvgNits += alphaAvg * (clampedAvg - m_state.trackedAvgNits);
					}
				}
			}

			char buf[224];
			std::snprintf(buf, sizeof(buf),
				"HDR10+ DTM fallback: %s (envelope %.0f nits%s)",
				m_state.droppedMidStream ? "metadata dropped mid-stream" : "dynamic metadata absent",
				m_state.trackedPeakNits,
				m_state.snappedOnCut ? ", cut snap" : ", fast-attack/slow-release");
			m_state.statusText = buf;
			return m_state;
		}

		// Builds a Measured SceneDescriptor from the current tracked envelope,
		// preserving mastering primaries and static content light from `staticBase`.
		SceneDescriptor ToMeasuredScene(const SceneDescriptor& staticBase) const
		{
			MeasuredSceneStats stats;
			stats.valid = m_initialized && m_state.trackedPeakNits > 0.0;
			stats.maxNits = static_cast<float>(m_state.trackedPeakNits);
			stats.avgNits = static_cast<float>(m_state.trackedAvgNits);
			stats.frameCount = static_cast<uint32_t>(m_state.fallbackFrames);
			return SceneDescriptorParsers::FromMeasured(stats, staticBase);
		}

		const State& Current() const { return m_state; }
		bool IsInitialized() const { return m_initialized; }
		bool PendingCutSnap() const { return m_pendingCutSnap; }
		const Params& Parameters() const { return m_params; }

	private:
		double AlphaForTransition(double target, double current, double sourceRateHz) const
		{
			if (!std::isfinite(sourceRateHz) || !(sourceRateHz > 0.0))
				return 1.0;
			const double tau = (target >= current)
				? m_params.tauAttackSeconds
				: m_params.tauReleaseSeconds;
			return OnePole::AlphaPerFrame(tau, sourceRateHz);
		}

		Params m_params;
		State m_state;
		bool m_initialized = false;
		bool m_avgInitialized = false;
		bool m_seenDynamicMetadata = false;
		bool m_pendingCutSnap = false;
	};
}
