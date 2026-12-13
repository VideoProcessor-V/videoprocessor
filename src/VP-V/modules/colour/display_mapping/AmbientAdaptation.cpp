// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line room-light sensor filter (see AmbientAdaptation.h).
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
	void Filter::Configure(const Settings& settings)
	{
		const Settings defaults{};
		m_settings = settings;
		if (!std::isfinite(m_settings.tauUpSeconds) || m_settings.tauUpSeconds <= 0.0)
			m_settings.tauUpSeconds = defaults.tauUpSeconds;
		if (!std::isfinite(m_settings.tauDownSeconds) || m_settings.tauDownSeconds <= 0.0)
			m_settings.tauDownSeconds = defaults.tauDownSeconds;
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
		const bool m_haveStatePrior = m_haveState;
		if (!m_haveStatePrior)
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
		m_lastUpdate = m_haveStatePrior ? (std::max)(m_lastUpdate, now) : now;
		m_lastReading = m_haveStatePrior ? (std::max)(m_lastReading, now) : now;
		m_valid = true;
		m_phase = Phase::Tracking;
	}

	void Filter::Tick(double now)
	{
		if (!m_haveState || !std::isfinite(now) || now < m_lastUpdate)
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
}
