// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Camera link (K1-1, doc 56 section 1.4): the seconds between the two source frames of a pair. No rate is hard coded:
// the period is 1 / film rate while the cadence is locked, otherwise 1 / the measured source rate, otherwise (visibly)
// 1 / the nominal rate, otherwise unknown (0: the fitter answers NoInput, status "no model (timing unknown)").
// Pure, header-only, C++14, deterministic.
#pragma once

#include <cmath>
#include <cstdint>

namespace CameraLink
{
	enum class TimingBasis : uint8_t { Unknown, FilmLock, Measured, Nominal };

	inline const char* Text(TimingBasis b)
	{
		switch (b)
		{
		case TimingBasis::FilmLock: return "film cadence lock";
		case TimingBasis::Measured: return "measured source rate";
		case TimingBasis::Nominal: return "nominal rate";
		default: return "unknown";
		}
	}

	// What the host knows at a kTiming relatch.
	struct TimingFacts
	{
		double measuredSourceHz = 0;   // measured rate of the SOURCE frames (unique frames per second); 0 = unknown
		double filmHz = 0;             // the locked film rate (e.g. 23.976); only meaningful with cadenceLocked
		bool cadenceLocked = false;
		double nominalHz = 0;          // the container / signal nominal rate; 0 = unknown
	};

	// What the frame-analysis read of the previous frame's cadence said (C7b).
	enum class CadenceRead : uint8_t
	{
		None,       // no read (no store, the first frame): nothing to hold, no film lock
		Ok,         // read: filmHz > 0 is a film lock, 0 is no lock
		NotYet,     // Missing / Late: not written yet or evicted - no evidence that the cadence unlocked
		Refused,    // a stale epoch (discontinuity), an invalid group, the store off: the film lock is dropped
	};

	// Camfix R8: the frame-analysis store's read outcome as a cadence read (CameraExtension UpdateTiming): Ok decides; Missing / Late
	// (not written yet / evicted) = NotYet; any other outcome (stale epoch, invalid group, store off) = Refused. A template so this
	// header keeps no store include (Status = FrameAnalysis::ReadStatus).
	template <typename Status>
	inline CadenceRead CadenceReadOf(Status status)
	{
		if (status == Status::Ok)
			return CadenceRead::Ok;
		return status == Status::Missing || status == Status::Late ? CadenceRead::NotYet : CadenceRead::Refused;
	}

	// C7b: the cadence part of the facts for this frame. Only an Ok read decides locked / unlocked; a NotYet read holds the latched
	// film timing (a single missed read would otherwise relatch for one frame and reset the fit's timing basis). Every other outcome
	// unlocks. The measured source rate in t is never touched.
	inline bool ValidRatePeriod(double hz, double& outPeriodSeconds) noexcept
	{
		if (!std::isfinite(hz) || !(hz > 0.0))
		{
			outPeriodSeconds = 0.0;
			return false;
		}
		const double period = 1.0 / hz;
		if (!std::isfinite(period) || !(period > 0.0))
		{
			outPeriodSeconds = 0.0;
			return false;
		}
		outPeriodSeconds = period;
		return true;
	}

	inline void ApplyCadenceRead(TimingFacts& t, CadenceRead read, double filmHz, bool haveLatched, const TimingFacts& latched)
	{
		t.filmHz = 0;
		t.cadenceLocked = false;
		double period = 0.0;
		if (read == CadenceRead::Ok && ValidRatePeriod(filmHz, period))
		{
			t.filmHz = filmHz;
			t.cadenceLocked = true;
		}
		else if (read == CadenceRead::NotYet && haveLatched && latched.cadenceLocked && ValidRatePeriod(latched.filmHz, period))
		{
			t.filmHz = latched.filmHz;
			t.cadenceLocked = true;
		}
	}

	// Sweep 2C (SW2C-17): drop pre-switch 3:2 film-cadence lock across VpIndicator::kFull | kTiming discontinuities
	// while preserving C7b (single kContinuity drop / late write) and D3 #9 (kGraph / settings rebuild in same timing era).
	inline void ResolveEraCadenceRead(
		TimingFacts& t,
		CadenceRead rawPrevRead,
		double rawPrevFilmHz,
		bool prevInCurrentTimingEra,
		bool haveLatchedInCurrentTimingEra,
		const TimingFacts& latched)
	{
		const CadenceRead effectiveRead = prevInCurrentTimingEra ? rawPrevRead : CadenceRead::Refused;
		const double effectiveFilmHz = prevInCurrentTimingEra ? rawPrevFilmHz : 0.0;
		ApplyCadenceRead(t, effectiveRead, effectiveFilmHz, haveLatchedInCurrentTimingEra, latched);
	}

	class PairTiming
	{
	public:
		// kTiming relatch: re-derive the period from the facts.
		void Latch(const TimingFacts& f)
		{
			m_basis = TimingBasis::Unknown;
			m_period = 0;
			double period = 0.0;
			if (f.cadenceLocked && ValidRatePeriod(f.filmHz, period))
			{
				m_period = period;
				m_basis = TimingBasis::FilmLock;
			}
			else if (ValidRatePeriod(f.measuredSourceHz, period))
			{
				m_period = period;
				m_basis = TimingBasis::Measured;
			}
			else if (ValidRatePeriod(f.nominalHz, period))
			{
				m_period = period;
				m_basis = TimingBasis::Nominal;
			}
			++m_latches;
		}

		double Period() const { return m_period; }
		TimingBasis Basis() const { return m_basis; }
		uint32_t Latches() const { return m_latches; }

		// Seconds between pairFrom and pairTo. uniqueFramesBetween = number of UNIQUE source frame steps (cadence repeats
		// skipped, as the matcher does; a plain consecutive pair is 1). For a VFR file with source timestamps on both frames
		// (seconds, to > from >= 0) the timestamps win. 0 = unknown.
		double Seconds(int uniqueFramesBetween, bool haveTimestamps = false, double tsFrom = 0, double tsTo = 0) const
		{
			if (haveTimestamps && std::isfinite(tsFrom) && std::isfinite(tsTo) && tsTo > tsFrom && tsFrom >= 0.0)
			{
				const double dt = tsTo - tsFrom;
				if (std::isfinite(dt) && dt > 0.0)
					return dt;
			}
			if (!std::isfinite(m_period) || m_period <= 0.0 || uniqueFramesBetween <= 0)
				return 0;
			const double span = m_period * static_cast<double>(uniqueFramesBetween);
			return (std::isfinite(span) && span > 0.0) ? span : 0.0;
		}

	private:
		double m_period = 0;
		TimingBasis m_basis = TimingBasis::Unknown;
		uint32_t m_latches = 0;
	};
}
