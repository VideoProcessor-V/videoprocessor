// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line ambient-adaptation filter and black-level maths (see AmbientAdaptation.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/colour/display_mapping/AmbientAdaptation.h>

#include <VP-V/core/OnePole.h>
#include <VP-V/core/RobustStats.h>

#include <algorithm>
#include <cmath>

namespace AmbientAdapt
{
	namespace
	{
		double GridBase(double displayBlackNits)
		{
			return (std::max)(displayBlackNits, kMinGridNits);
		}

		// The continuous step position of `nits` (0 at the grid base).
		double StepPosition(double displayBlackNits, double nits)
		{
			const double base = GridBase(displayBlackNits);
			return nits > base ? kStepsPerStop * std::log2(nits / base) : 0.0;
		}

		// Step k on the grid; k == 0 is B itself (exactly).
		double GridPoint(double displayBlackNits, int k)
		{
			if (k <= 0)
				return displayBlackNits;
			return GridBase(displayBlackNits) * std::exp2(k / kStepsPerStop);
		}

		int StepOf(double displayBlackNits, double gridNits)
		{
			if (!(gridNits > displayBlackNits) || !std::isfinite(gridNits))
				return 0;
			return static_cast<int>(std::lround(StepPosition(displayBlackNits, gridNits)));
		}

		int FloorStep(double x)
		{
			return static_cast<int>(std::floor(x + 1e-9));
		}
	}

	double Filter::Alpha(double dt, double tau)
	{
		return OnePole::AlphaFor(dt, tau, OnePole::DtRule::AsGiven);   // core/OnePole.h (ND05); callers clamp dt >= 0
	}

	void Filter::AddReading(double lux, double now)
	{
		if (!std::isfinite(lux) || !std::isfinite(now))
			return;
		lux = (std::max)(0.0, lux);
		m_window[m_windowNext] = lux;
		m_windowNext = (m_windowNext + 1) % kMedianWindow;
		if (m_windowCount < kMedianWindow)
			++m_windowCount;
		const double target = std::log2(RobustStats::MedianOf(m_window, m_windowCount) + kLuxOffset);
		if (!m_haveState)
		{
			m_state = target;
			m_haveState = true;
		}
		else
		{
			const double dt = (std::max)(0.0, now - m_lastUpdate);
			const double tau = target > m_state ? m_settings.tauUpSeconds : m_settings.tauDownSeconds;
			m_state += (target - m_state) * Alpha(dt, tau);
		}
		m_lastUpdate = now;
		m_lastReading = now;
		m_valid = true;
		m_phase = Phase::Tracking;
	}

	void Filter::Tick(double now)
	{
		if (!m_haveState || !std::isfinite(now))
			return;
		if (now - m_lastReading <= kSensorLossSeconds)
			return;
		const double decayStart = m_lastReading + kSensorLossSeconds + kHoldSeconds;
		if (now <= decayStart)
		{
			m_phase = Phase::Holding;
			return;
		}
		m_phase = Phase::Decaying;
		const double from = (std::max)(m_lastUpdate, decayStart);
		const double dt = (std::max)(0.0, now - from);
		const double off = std::log2(kLuxOffset);
		m_state += (off - m_state) * Alpha(dt, kDecayTauSeconds);
		m_lastUpdate = now;
		if (SmoothedLux() < kOffLux)
		{
			// Off: forget everything; the next reading starts afresh.
			Reset();
			m_phase = Phase::Lost;
		}
	}

	double Filter::SmoothedLux() const
	{
		if (!m_haveState)
			return 0.0;
		const double lux = std::exp2(m_state) - kLuxOffset;
		return lux < 1e-9 ? 0.0 : lux;
	}

	void Filter::Reset()
	{
		m_valid = false;
		m_haveState = false;
		m_state = 0.0;
		m_windowCount = 0;
		m_windowNext = 0;
		m_phase = Phase::None;
	}

	bool Active(const Settings& s)
	{
		return s.enabled && std::isfinite(s.strength) && s.strength > 0.0;
	}

	double EffectiveBlackNits(const Settings& s, double displayBlackNits, double smoothedLux)
	{
		if (!Active(s) || !std::isfinite(smoothedLux))
			return displayBlackNits;
		const double strength = (std::min)(1.0, s.strength);
		const double reflect = (std::max)(0.0, s.screenReflectNitsPerLux);
		const double veil = (std::max)(0.0, smoothedLux) * reflect;
		const double raised = displayBlackNits + strength * veil;
		const double cap = (std::max)(displayBlackNits, s.maxBlackNits);
		return (std::max)(displayBlackNits, (std::min)(cap, raised));
	}

	double QuantisedBlackNits(const Settings& s, double displayBlackNits, double smoothedLux)
	{
		const double wanted = EffectiveBlackNits(s, displayBlackNits, smoothedLux);
		if (!(wanted > displayBlackNits))
			return displayBlackNits;
		return GridPoint(displayBlackNits,
			FloorStep(StepPosition(displayBlackNits, wanted)));
	}

	double QuantisedBlackNits(const Settings& s, double displayBlackNits, double smoothedLux,
		double previousQuantisedNits)
	{
		if (!Active(s))
			return displayBlackNits;
		const double wanted = EffectiveBlackNits(s, displayBlackNits, smoothedLux);
		const int previous = StepOf(displayBlackNits, previousQuantisedNits);
		const double x = wanted > displayBlackNits ? StepPosition(displayBlackNits, wanted) : 0.0;
		int k = previous;
		if (x < previous - kHysteresisSteps || x >= previous + 1.0 + kHysteresisSteps)
			k = FloorStep(x);
		const double cap = (std::max)(displayBlackNits, s.maxBlackNits);
		if (GridPoint(displayBlackNits, k) > cap * (1.0 + 1e-12))
			k = FloorStep(StepPosition(displayBlackNits, cap));
		return GridPoint(displayBlackNits, k);
	}

	double NextAppliedBlackNits(double appliedNits, double wantedNits, bool atCut, double secondsSinceLastStep)
	{
		if (!std::isfinite(wantedNits) || appliedNits == wantedNits)
			return appliedNits;
		if (atCut || !std::isfinite(appliedNits))
			return wantedNits;
		const double dt = std::isfinite(secondsSinceLastStep) ? (std::max)(0.0, secondsSinceLastStep) : 0.0;
		const double reference = (std::max)(kMinGridNits, (std::min)(appliedNits, wantedNits));
		const double step = kSlewPerSecond * reference * dt;
		if (wantedNits > appliedNits)
			return (std::min)(wantedNits, appliedNits + step);
		return (std::max)(wantedNits, appliedNits - step);
	}

	void FillStatus(const Settings& s, const Filter& f, double displayBlackNits, double appliedNits,
		AmbientIntentStatus& out)
	{
		out = AmbientIntentStatus();
		out.enabled = s.enabled;
		out.sensorValid = f.Valid();
		const double lux = f.Valid() ? f.SmoothedLux() : 0.0;
		out.smoothedLux = static_cast<float>(lux);
		out.veilNits = static_cast<float>(lux * (std::max)(0.0, s.screenReflectNitsPerLux));
		out.displayBlackNits = static_cast<float>(displayBlackNits);
		const double wanted = EffectiveBlackNits(s, displayBlackNits, lux);
		const double target = QuantisedBlackNits(s, displayBlackNits, lux);
		out.targetBlackNits = static_cast<float>(target);
		out.appliedBlackNits = static_cast<float>(appliedNits);
		const char* reason = "tracking";
		if (!s.enabled)
			reason = "off";
		else if (!Active(s))
			reason = "strength 0: display black";
		else if (f.Lost())
			reason = "sensor lost: decayed to off";
		else if (!f.Valid())
			reason = "no lux source";
		else if (f.Holding())
			reason = "sensor lost: holding";
		else if (f.Decaying())
			reason = "sensor lost: decaying toward off";
		else if (wanted > displayBlackNits && wanted >= (std::max)(displayBlackNits, s.maxBlackNits))
			reason = "capped at ambient_max_black_nits";
		else if (target == displayBlackNits)
			reason = "veil below one step: display black";
		else if (appliedNits != target)
			reason = "waiting for a cut / slewing";
		CopyIntentText(out.reason, reason);
	}
}
