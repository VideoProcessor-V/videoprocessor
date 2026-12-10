// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/core/lib/GeneralRate.h>
#include <vprenderer/AlphaCadenceCorrectionPolicy.h>

#include <cstdint>

struct VpvAlphaCadenceCorrectionInput : public AlphaCadenceCorrectionInput
{
	bool timingFixes = false;
	double arrivalSeconds = 0.0;
	bool captureRateMeasured = true;
};

// The capture rate on QPC (hunt 2 13-timing M1): exponentially weighted least-squares line
// through (frame index, arrival time). Moved out of Bill's AlphaCadenceCorrectionPolicy.h.
class AlphaArrivalRateEstimator
{
public:
	static constexpr double kWindowSeconds = 120.0;
	static constexpr double kMinimumSpanSeconds = 10.0;
	static constexpr double kMaximumGapSeconds = 1.0;
	static constexpr double kHintChangeShare = 0.01;

	AlphaArrivalRateEstimator() = default;
	~AlphaArrivalRateEstimator();
	AlphaArrivalRateEstimator(const AlphaArrivalRateEstimator& other);
	AlphaArrivalRateEstimator& operator=(const AlphaArrivalRateEstimator& other);

	void Reset();
	void Add(double arrivalSeconds, double rateHintHz);
	double RateHz() const;

private:
	bool m_started = false;
	double m_t0 = 0.0;
	double m_last = 0.0;
	double m_index = 0.0;
	double m_hintHz = 0.0;
	double m_w = 0.0;
	double m_x = 0.0;
	double m_y = 0.0;
	double m_xx = 0.0;
	double m_xy = 0.0;
	GeneralRate::FallbackNotice m_rateFallback;
};

namespace Vpv
{
	namespace CadencePolicy
	{
		constexpr double kStableSeconds = 2.0;
		constexpr double kPredictionSeconds = 10.0;
		constexpr double kCooldownSeconds = 2.0;
		constexpr double kRateFilterSeconds = 10.0;
		constexpr double kRateFilterAlpha = 1.0 / 600.0;
		constexpr double kMaximumPhaseFrames = 2.0;
		constexpr uint32_t kLegacyStableSamples = 120;
		constexpr uint32_t kLegacyPredictionSamples = 600;
		constexpr uint32_t kLegacyCooldownFrames = 120; // GENERAL-REF: legacy 2s cooldown at 60 Hz reference

		uint32_t FramesFor(double seconds, double rateHz, uint32_t legacy, bool timingFixes);
		double FilterAlpha(double rateHz, bool timingFixes);
	}
}

bool ResolveCadenceCaptureRatePolicy(
	const VpvAlphaCadenceCorrectionInput& input,
	AlphaArrivalRateEstimator& arrivalRate,
	uint32_t rateFilterSamples,
	double& captureRateHz,
	bool& updateFilter);

// VP-V queue_timing_fixes cadence correction policy (keeps Bill's AlphaCadenceCorrectionPolicy
// 100% untouched on the Original pathway).
class VpvAlphaCadenceCorrectionPolicy
{
public:
	void Reset(uint64_t generation);
	void CancelPendingAction();
	AlphaCadenceCorrectionDecision Evaluate(const VpvAlphaCadenceCorrectionInput& input);

	static uint32_t FramesFor(double seconds, double rateHz, uint32_t legacy, bool timingFixes)
	{
		return Vpv::CadencePolicy::FramesFor(seconds, rateHz, legacy, timingFixes);
	}
	static double FilterAlpha(double rateHz, bool timingFixes)
	{
		return Vpv::CadencePolicy::FilterAlpha(rateHz, timingFixes);
	}
	static uint32_t LegacyStableSamples() { return Vpv::CadencePolicy::kLegacyStableSamples; }
	static uint32_t LegacyPredictionSamples() { return Vpv::CadencePolicy::kLegacyPredictionSamples; }
	static uint32_t LegacyCooldownFrames() { return Vpv::CadencePolicy::kLegacyCooldownFrames; }

private:
	static constexpr double MAXIMUM_RATE_MISMATCH_PPM = 5000.0;
	static constexpr double PLAN_PHASE_FRAMES = 0.75;
	static constexpr double ACTION_PHASE_FRAMES = 1.0;
	static constexpr double MAXIMUM_QUEUE_AGE_MS = 10000.0;
	static constexpr double MINIMUM_PREDICTION_PPM = 1.0;
	static constexpr double DIRECTION_REVERSAL_PPM = 2.0;

	AlphaArrivalRateEstimator m_arrivalRate;
	uint64_t m_generation = 0;
	double m_phaseFrames = 0.0;
	uint32_t m_stableSamples = 0;
	uint32_t m_rateFilterSamples = 0;
	uint32_t m_plannedFrames = 0;
	uint32_t m_cooldownFrames = 0;
	uint64_t m_lastSceneEventId = 0;
	bool m_verificationPending = false;
	AlphaCadenceAction m_verificationAction = AlphaCadenceAction::None;
	uint32_t m_verificationDebt = 0;
	uint64_t m_verificationPresentId = 0;
	bool m_lastVerificationValid = false;
	bool m_lastVerificationSucceeded = false;
	double m_filteredPhasePerFrame = 0.0;
	AlphaCadenceAction m_predictionDirection = AlphaCadenceAction::None;
};
