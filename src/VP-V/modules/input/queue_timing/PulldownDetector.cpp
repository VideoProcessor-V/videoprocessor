// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line bodies of Pulldown::Detector, Pulldown::FilmClock, and helpers (see PulldownDetector.h).
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace Pulldown
{
	uint64_t Signature(const void* data, size_t rowBytes, size_t height, size_t sampleRows)
	{
		if (!data || rowBytes == 0 || height == 0)
			return 0;
		const uint8_t* bytes = static_cast<const uint8_t*>(data);
		uint64_t h = 0x9E3779B97F4A7C15ull ^ (rowBytes * 31 + height);
		const size_t rows = sampleRows < height ? sampleRows : height;
		for (size_t r = 0; r < rows; ++r)
		{
			const uint8_t* row = bytes + ((r * 2 + 1) * height / (rows * 2)) * rowBytes;
			const size_t words = rowBytes / 8;
			for (size_t i = 0; i < words; ++i)
			{
				uint64_t k;
				std::memcpy(&k, row + i * 8, 8);
				h = (h ^ (k * 0xC2B2AE3D27D4EB4Full)) * 0x9E3779B97F4A7C15ull;
				h ^= h >> 29;
			}
		}
		return h == 0 ? 1 : h;
	}

	bool IsEvenPattern(const std::string& pattern)
	{
		int unique = 0;
		for (char c : pattern)
			unique += c == 'N' ? 1 : 0;
		const int length = static_cast<int>(pattern.size());
		if (unique < 1 || unique >= length)
			return false;
		const int shortHold = length / unique, longHold = (length + unique - 1) / unique;
		// Hold lengths around the cycle (it wraps): from each 'N' to the next.
		for (int i = 0; i < length; ++i)
		{
			if (pattern[i] != 'N')
				continue;
			int hold = 1;
			while (pattern[(i + hold) % length] != 'N')
				++hold;
			if (hold < shortHold || hold > longHold)
				return false;
		}
		return true;
	}

	bool IsMaximallyEvenPattern(const std::string& pattern)
	{
		const int length = static_cast<int>(pattern.size());
		int unique = 0;
		for (char c : pattern)
			unique += c == 'N' ? 1 : 0;
		if (unique < 1 || unique >= length)
			return false;
		std::string word(static_cast<size_t>(length), 'R');
		for (int j = 0; j < unique; ++j)
			word[static_cast<size_t>(j * length / unique)] = 'N';
		for (int rotation = 0; rotation < length; ++rotation)
		{
			bool match = true;
			for (int k = 0; k < length && match; ++k)
				match = pattern[static_cast<size_t>(k)] == word[static_cast<size_t>((k + rotation) % length)];
			if (match)
				return true;
		}
		return false;
	}

	std::string Describe(double filmHz, double signalHz, int unique, int cycle)
	{
		char text[96];
		std::snprintf(text, sizeof(text), "%.3fp film in %.3f Hz (%d new of %d)", filmHz, signalHz, unique, cycle);
		return text;
	}

	int Detector::MaxCycle(double signalHz)
	{
		const int limit = kHistory / kCyclesToLock;
		if (!(std::isfinite(signalHz) && signalHz > 0.0))
			return 2 < limit ? 2 : limit;
		const double ceiled = std::ceil(signalHz);
		return ceiled < static_cast<double>(limit) ? static_cast<int>(ceiled) : limit;
	}

	int Detector::FramesToLock(int cycle, double signalHz)
	{
		const int maxCycles = kHistory / kCyclesToLock;
		const int clampedCycle = cycle <= 0 ? 0 : (cycle < maxCycles ? cycle : maxCycles);
		int need = clampedCycle * kCyclesToLock;
		if (std::isfinite(signalHz) && signalHz > 0.0)
		{
			const double secFrames = std::ceil(signalHz * kSecondsToLock);
			const int seconds = secFrames < static_cast<double>(kHistory) ? static_cast<int>(secFrames) : kHistory;
			if (seconds > need)
				need = seconds;
		}
		return need < kHistory ? need : kHistory;
	}

	void Detector::Reset()
	{
		ResetState();
		m_pendingDiscontinuity = false;
	}

	void Detector::SetSettings(const Settings& settings)
	{
		const bool differs = settings.keepLockAcrossMisses != m_settings.keepLockAcrossMisses ||
			settings.rephaseInPlace != m_settings.rephaseInPlace ||
			settings.cadenceAwareClock != m_settings.cadenceAwareClock ||
			settings.exclusiveFilmFloor != m_settings.exclusiveFilmFloor ||
			settings.trackingLatenessMax != m_settings.trackingLatenessMax ||
			settings.retryNeedsFailure != m_settings.retryNeedsFailure ||
			settings.maximallyEvenPattern != m_settings.maximallyEvenPattern;
		m_settings = settings;
		if (!differs)
			return;
		EndTracking();
		m_probationUntil = 0;
		m_retrying = false;
		m_missCarry = false;
		m_abandonedFailed = false;
		m_rephases.clear();
	}

	Decision Detector::Next(bool repeat, bool gap, double signalHz, int missedFrames)
	{
		const bool wasLocked = m_locked;
		Decision decision = Decide(repeat, gap, signalHz, missedFrames);
		// Audit 2026-10-16 (D1): a lock change is pending until a kept frame
		// consumes it, so one landing on a dropped repeat is not lost.
		decision.lockChanged = decision.locked != wasLocked || decision.relocked || decision.rephased;
		if (decision.lockChanged)
			m_pendingDiscontinuity = true;
		decision.discontinuity = m_pendingDiscontinuity;
		return decision;
	}

	bool Detector::ConsumeDiscontinuity()
	{
		const bool pending = m_pendingDiscontinuity;
		m_pendingDiscontinuity = false;
		return pending;
	}

	double Detector::FilmToSignalRatio() const
	{
		return m_locked && !m_pattern.empty() ? static_cast<double>(m_unique) / static_cast<double>(m_pattern.size()) : 1.0;
	}

	Decision Detector::Decide(bool repeat, bool gap, double signalHz, int missedFrames)
	{
		const double cleanHz = (std::isfinite(signalHz) && signalHz > 0.0) ? signalHz : 0.0;
		// The fixed 0.5% rule. Bug hunt 35 #3 / 25a R5: also in `on` (timing re-latch), as a backstop
		// for a move the timing event cannot see (a window that never fills between gaps); a re-latch
		// moves m_signalHz first, so a move it already handled never trips it.
		if (m_signalHz > 0.0 && cleanHz > 0.0 && std::fabs(cleanHz - m_signalHz) > m_signalHz * 0.005)
			ResetState();
		else if (gap && !SkipMissed(missedFrames))
			ResetState();
		if (cleanHz > 0.0 && m_signalHz <= 0.0)
			m_signalHz = cleanHz;
		++m_frames;
		m_history.push_back(repeat ? 'R' : 'N');
		if (static_cast<int>(m_history.size()) > kHistory)
			m_history.pop_front();

		Decision decision;
		if (m_locked)
		{
			const double activeHz = cleanHz > 0.0
				? cleanHz
				: ((std::isfinite(m_signalHz) && m_signalHz > 0.0) ? m_signalHz : 0.0);
			m_phase = (m_phase + 1) % static_cast<int>(m_pattern.size());
			const double rawWindow = std::ceil(
				(activeHz > 0.0 ? activeHz : 60.0) * kContradictionSeconds); // GENERAL-REF: fallback signal rate only when measured signalHz <= 0
			const uint64_t maxWindow = static_cast<uint64_t>(kHistory) * 4ULL;
			const uint64_t window = (!std::isfinite(rawWindow) || rawWindow >= static_cast<double>(maxWindow))
				? maxWindow
				: (rawWindow <= 1.0 ? 1ULL : static_cast<uint64_t>(rawWindow));
			while (!m_contradictions.empty() && m_frames - m_contradictions.front() >= window)
				m_contradictions.pop_front();
			// Audit 2026-10-16 (D4): the first frame after a counted miss
			// whose missed slots held a new picture, on a repeat slot: new
			// against the frame before the miss = that missed film frame
			// (already counted), shown at once; a repeat = a still.
			const bool carry = m_missCarry;
			m_missCarry = false;
			if (carry && m_pattern[m_phase] == 'R')
				return Locked(decision, activeHz, repeat, false, false, false);
			const char observed = repeat ? 'R' : 'N';
			char expected = m_pattern[m_phase];
			bool contradiction = expected == 'R' && !repeat;
			// Audit 2026-10-16 (D3/D4): the cycle after a re-phase or a
			// counted miss verifies it; a contradiction there drops the lock,
			// except that with re-phasing on one more re-phase may resolve it
			// (a 23.976-in-60 slip inside the window, a miscounted miss) - if
			// that finds no rotation, or its own verification is contradicted,
			// the lock drops.
			if (m_probationUntil > 0 && m_frames > m_probationUntil)
			{
				m_probationUntil = 0;
				m_retrying = false;
			}
			bool unlock = false;
			if (contradiction && m_probationUntil > 0)
			{
				unlock = !m_settings.rephaseInPlace || m_retrying;
				m_retrying = true;
				m_probationUntil = 0;
			}
			if (unlock)
				Unlock();
			else
			{
				bool rephased = false;
				if (m_settings.rephaseInPlace)
					expected = Track(observed, expected, contradiction, rephased);
				if (m_retrying && !rephased && m_trackFrames == 0 && m_probationUntil == 0)
				{
					// The retry found no rotation. Hunt 2 (06-interp L3): a lone
					// contradiction (a subtitle) after which the locked phase never
					// failed again leaves a correct lock - it counts on the usual
					// 3-in-1 s rule (AbandonTracking counted it) and the retry ends.
					if (!m_settings.retryNeedsFailure || m_abandonedFailed)
						unlock = true;
					else
						m_retrying = false;
					m_abandonedFailed = false;
				}
				// Corpus 2026-10-17: kContradictionsToUnlock re-phases within the
				// time a lock needs are another cadence beating against a short
				// pattern (24p in 50 under a 2:2 lock re-phases every half second,
				// two contradictions a second - under the release rule), not phase
				// shifts (an edit and a rate-mismatch slip may still fall close).
				if (rephased)
				{
					const uint64_t lockFrames = static_cast<uint64_t>(FramesToLock(static_cast<int>(m_pattern.size()), activeHz));
					while (!m_rephases.empty() && m_frames - m_rephases.front() >= lockFrames)
						m_rephases.pop_front();
					m_rephases.push_back(m_frames);
					if (static_cast<int>(m_rephases.size()) >= kContradictionsToUnlock)
						unlock = true;
				}
				if (contradiction)
					m_contradictions.push_back(m_frames);
				if (unlock || static_cast<int>(m_contradictions.size()) >= kContradictionsToUnlock)
					Unlock();
				else
				{
					decision.rephased = rephased;
					return Locked(decision, activeHz, expected == 'R' && repeat, false, expected == 'R' && !repeat);
				}
			}
		}

		// Not locked: the shortest cycle the latest frames follow exactly.
		const int size = static_cast<int>(m_history.size());
		const int maxCycle = MaxCycle(cleanHz);
		for (int cycle = 2; cycle <= maxCycle; ++cycle)
		{
			const int need = FramesToLock(cycle, cleanHz);
			if (size < need)
				break;   // longer cycles need at least as much history
			bool periodic = true;
			for (int i = size - need + cycle; i < size && periodic; ++i)
				periodic = m_history[i] == m_history[i - cycle];
			if (!periodic)
				continue;
			// The shortest period: is it pulldown? (A longer period of the
			// same frames is only this one repeated, so nothing else is.)
			const std::string pattern(m_history.end() - cycle, m_history.end());
			int unique = 0;
			for (char c : pattern)
				unique += c == 'N' ? 1 : 0;
			const double filmHz = cleanHz * unique / cycle;
			if (!IsEvenPattern(pattern) || (m_settings.maximallyEvenPattern && !IsMaximallyEvenPattern(pattern)) ||
				!AboveFilmFloor(filmHz, m_settings.exclusiveFilmFloor))
				break;
			m_locked = true;
			m_pattern = pattern;
			m_phase = cycle - 1;   // the latest frame is the pattern's last slot
			m_unique = unique;
			m_filmIndex = 0;
			m_contradictions.clear();
			EndTracking();
			m_probationUntil = 0;
			m_retrying = false;
			m_missCarry = false;
			BuildLateness();
			return Locked(decision, cleanHz, repeat && pattern[m_phase] == 'R', true, false);
		}
		return decision;
	}

	bool Detector::Acquiring(double signalHz) const
	{
		if (m_locked)
			return false;
		const double hz = (std::isfinite(signalHz) && signalHz > 0.0) ? signalHz : m_signalHz;
		const int size = static_cast<int>(m_history.size());
		const int maxCycle = MaxCycle(hz);
		for (int cycle = 2; cycle <= maxCycle; ++cycle)
		{
			const int need = cycle * kCyclesToLock;
			if (size < need)
				break;   // longer cycles need at least as much history
			bool periodic = true;
			for (int i = size - need + cycle; i < size && periodic; ++i)
				periodic = m_history[i] == m_history[i - cycle];
			if (!periodic)
				continue;
			// W23-DV-H3: match Decide()'s exact lockability guards (IsEvenPattern, IsMaximallyEvenPattern,
			// AboveFilmFloor) so <= 15.15 fps holds and mixed cadences never pin standing NVOF demand warm.
			const std::string pattern(m_history.end() - cycle, m_history.end());
			int unique = 0;
			for (char c : pattern)
				unique += c == 'N' ? 1 : 0;
			if (!(unique >= 1 && unique < cycle))
				return false;
			if (!IsEvenPattern(pattern) || (m_settings.maximallyEvenPattern && !IsMaximallyEvenPattern(pattern)))
				return false;
			const double filmHz = hz * unique / cycle;
			return !(hz > 0.0) || AboveFilmFloor(filmHz, m_settings.exclusiveFilmFloor);
		}
		return false;
	}

	bool Detector::RelatchSignalHz(double signalHz)
	{
		if (!(std::isfinite(signalHz) && signalHz > 0.0))
			return false;
		if (m_signalHz > 0.0 && m_locked && !m_pattern.empty())
		{
			const double tolerance = 1.0 / static_cast<double>(FramesToLock(static_cast<int>(m_pattern.size()), m_signalHz));
			if (std::fabs(signalHz - m_signalHz) > m_signalHz * tolerance)
			{
				ResetState();
				m_signalHz = signalHz;
				m_pendingDiscontinuity = true;   // as a lock change in Next (D1): the next kept frame carries it
				return true;
			}
		}
		m_signalHz = signalHz;
		return false;
	}

	Decision Detector::Locked(Decision& decision, double signalHz, bool drop, bool relocked, bool update)
	{
		return Locked(decision, signalHz, drop, relocked, update, !drop && !update);
	}

	Decision Detector::Locked(Decision& decision, double signalHz, bool drop, bool relocked, bool update, bool advance)
	{
		decision.locked = true;
		decision.relocked = relocked;
		decision.update = update;
		decision.cycle = static_cast<int>(m_pattern.size());
		decision.unique = m_unique;
		decision.filmHz = signalHz * m_unique / decision.cycle;
		decision.drop = drop;
		if (advance)
			++m_filmIndex;
		decision.filmIndex = m_filmIndex;
		if (m_settings.cadenceAwareClock && signalHz > 0.0 && m_phase < static_cast<int>(m_lateness.size()))
		{
			decision.cadenceLateness = m_lateness[m_phase] / signalHz;
			decision.cadenceLatenessMax = m_latenessMax / signalHz;
			// Hunt 2 (06-interp M1): the locked phase is contradicted while a
			// re-phase is tracked, so m_phase's lateness may be wrong by up to
			// the most; reported as the most, the offset can only be lower than
			// the truth and never raises the clock's (largest-offset) anchor.
			if (m_settings.trackingLatenessMax && m_trackFrames > 0 && m_currentFailed)
			{
				decision.phaseUncertain = true;
				decision.cadenceLateness = decision.cadenceLatenessMax;
			}
		}
		return decision;
	}

	void Detector::Unlock()
	{
		m_locked = false;
		m_pattern.clear();
		m_phase = 0;
		m_unique = 0;
		m_filmIndex = 0;
		m_contradictions.clear();
		EndTracking();
		m_probationUntil = 0;
		m_retrying = false;
		m_missCarry = false;
		m_rephases.clear();
		m_abandonedFailed = false;
	}

	void Detector::BuildLateness()
	{
		const int cycle = static_cast<int>(m_pattern.size());
		m_lateness.assign(static_cast<size_t>(cycle), 0.0);
		const double hold = static_cast<double>(cycle) / static_cast<double>(m_unique);
		double earliest = 1e9, latest = -1e9;
		int film = -1;   // a leading repeat shows the previous cycle's last film frame
		for (int k = 0; k < cycle; ++k)
		{
			film += m_pattern[k] == 'N' ? 1 : 0;
			m_lateness[k] = k - film * hold;
			if (m_pattern[k] == 'N')
			{
				earliest = m_lateness[k] < earliest ? m_lateness[k] : earliest;
				latest = m_lateness[k] > latest ? m_lateness[k] : latest;
			}
		}
		for (double& lateness : m_lateness)
			lateness -= earliest;
		m_latenessMax = latest - earliest;
	}

	void Detector::ResetState()
	{
		m_history.clear();
		Unlock();
		m_signalHz = 0.0;
	}

	bool Detector::SkipMissed(int missed)
	{
		const int cycle = static_cast<int>(m_pattern.size());
		if (!m_settings.keepLockAcrossMisses || !m_locked || missed <= 0 || missed > cycle)
			return false;
		for (int i = 0; i < missed; ++i)
		{
			m_phase = (m_phase + 1) % cycle;
			if (m_pattern[m_phase] == 'N')
			{
				++m_filmIndex;   // a film frame went by unseen: the clock stays on time
				m_missCarry = true;
			}
		}
		// The missed slots are unknown: a later relock needs fresh frames.
		m_history.clear();
		EndTracking();
		m_probationUntil = m_frames + static_cast<uint64_t>(cycle);   // verify over the next cycle
		m_pendingDiscontinuity = true;
		return true;
	}

	void Detector::EndTracking()
	{
		m_trackFrames = 0;
		m_candidates.clear();
		m_currentFailed = false;
		m_absorbed.clear();
	}

	void Detector::AbandonTracking()
	{
		m_abandonedFailed = m_currentFailed;   // Hunt 2 (L3): whether the locked phase failed again
		for (uint64_t frame : m_absorbed)
			m_contradictions.insert(std::upper_bound(m_contradictions.begin(), m_contradictions.end(), frame), frame);
		EndTracking();
	}

	char Detector::Track(char observed, char expected, bool& contradiction, bool& rephased)
	{
		const int cycle = static_cast<int>(m_pattern.size());
		bool restart = false, carry = false;
		if (m_trackFrames > 0)
		{
			++m_trackFrames;
			size_t kept = 0;
			for (int candidate : m_candidates)
			{
				const int next = (candidate + 1) % cycle;
				if (m_pattern[next] == observed)
					m_candidates[kept++] = next;
			}
			m_candidates.resize(kept);
			if (observed != expected)
				m_currentFailed = true;
			if (m_candidates.empty())
			{
				// Every rotation died: start afresh from this frame. The first
				// such restart keeps the held-back contradictions (a restart
				// then a slip inside one cycle); after that they count, and only
				// a new picture starts again.
				if (m_restartsLeft > 0)
				{
					--m_restartsLeft;
					carry = true;
					m_trackFrames = 0;
					restart = true;
				}
				else
				{
					AbandonTracking();
					restart = observed == 'N';
				}
			}
			else if (m_trackFrames > cycle)
			{
				if (m_currentFailed && m_candidates.size() == 1)
				{
					// The contradiction that started it stays counted: content
					// that keeps moving phase (24p through a 30p lock) still
					// unlocks on the usual rule instead of re-phasing forever.
					m_phase = m_candidates.front();
					rephased = true;
					contradiction = false;
					m_probationUntil = m_frames + static_cast<uint64_t>(cycle);
					EndTracking();
					return m_pattern[m_phase];
				}
				AbandonTracking();
			}
			else if (m_currentFailed)
			{
				if (contradiction)
				{
					m_absorbed.push_back(m_frames);
					contradiction = false;
				}
				return observed;
			}
			else
				return expected;
		}
		if (contradiction || restart)
		{
			for (int phase = 0; phase < cycle; ++phase)
				if (phase != m_phase)
					m_candidates.push_back(phase);
			m_trackFrames = m_candidates.empty() ? 0 : 1;
			m_currentFailed = false;
			m_abandonedFailed = false;
			if (!carry)
				m_restartsLeft = 1;
		}
		return expected;
	}

	void FilmClock::Reset()
	{
		m_offsets.clear();
		m_late.clear();
		m_haveTime = false;
		m_lastTime = 0.0;
		m_baseIndex = 0;
		m_baseTime = 0.0;
		m_filmHz = 0.0;
		m_lastIndex = 0;
		m_lastIdeal = 0.0;
		m_haveLast = false;
	}

	bool FilmClock::SetRebaseOnRateChange(bool on)
	{
		if (on == m_rebase)
			return false;
		m_rebase = on;
		if (!m_haveLast && m_offsets.empty())
			return false;   // nothing timed yet
		Reset();
		return true;
	}

	bool FilmClock::SetRobustAnchor(bool on)
	{
		if (on == m_robust)
			return false;
		m_robust = on;
		if (!InUse())
			return false;
		Reanchor();
		return true;
	}

	double FilmClock::Time(uint64_t filmIndex, double arrival, double filmHz, double lateness, double latenessMax)
	{
		if (!std::isfinite(filmHz) || !(filmHz > 0.0) ||
			!std::isfinite(arrival) || !std::isfinite(lateness) || !std::isfinite(latenessMax))
		{
			return std::isfinite(arrival) ? arrival : 0.0;
		}
		double ideal = static_cast<double>(filmIndex) / filmHz;
		if (m_rebase)
		{
			// Bug hunt 2026-10-17: re-base at the last frame on a rate change.
			if (m_haveLast && m_filmHz > 0.0 && std::abs(filmHz - m_filmHz) > kRebaseTolerance * m_filmHz)
			{
				m_baseIndex = m_lastIndex;
				m_baseTime = m_lastIdeal;
				++m_rebases;
			}
			m_filmHz = filmHz;
			ideal = m_baseTime + (static_cast<double>(filmIndex) - static_cast<double>(m_baseIndex)) / filmHz;
			m_lastIndex = filmIndex;
			m_lastIdeal = ideal;
			m_haveLast = true;
		}
		const double offset = arrival - lateness - ideal;
		if (m_lateGuard && !m_offsets.empty())
		{
			// Q1: judged against the window as it stands for this frame.
			while (m_offsets.size() > 1 && ideal - m_offsets.front().first > kWindowSeconds)
				m_offsets.pop_front();
			const double before = Anchor();
			if (offset > before + kLateArrivalSeconds)
			{
				m_late.push_back({ ideal, offset });
				if (ideal - m_late.front().first < kLatePersistSeconds)
				{
					++m_lateArrivals;
					return Floor(before + ideal + latenessMax, arrival);
				}
				// A lasting step of the arrivals: the new level.
				for (const auto& late : m_late)
					m_offsets.push_back(late);
				m_late.clear();
			}
			else
			{
				m_late.clear();
				m_offsets.push_back({ ideal, offset });
			}
		}
		else
			m_offsets.push_back({ ideal, offset });
		while (m_offsets.size() > 1 && ideal - m_offsets.front().first > kWindowSeconds)
			m_offsets.pop_front();
		return Floor(Anchor() + ideal + latenessMax, arrival);
	}

	double FilmClock::Anchor() const
	{
		double anchor = m_offsets.front().second;
		double second = -1e300;
		for (const auto& offset : m_offsets)
		{
			if (offset.second > anchor)
			{
				second = anchor;
				anchor = offset.second;
			}
			else if (offset.second > second && &offset != &m_offsets.front())
				second = offset.second;
		}
		if (m_robust && m_offsets.size() >= 3)
			anchor = second;
		return anchor;
	}

	double FilmClock::Floor(double time, double arrival)
	{
		if (time < arrival)
			time = arrival;
		if (m_lateGuard && m_haveTime && time <= m_lastTime)
		{
			time = m_lastTime + kMinStepSeconds;
			++m_floorHolds;
		}
		m_lastTime = time;
		m_haveTime = true;
		return time;
	}

	size_t LockedQueueTarget(size_t targetFrames, double filmToSignalRatio, size_t minimumFrames)
	{
		if (!(filmToSignalRatio > 0.0 && filmToSignalRatio < 1.0) || targetFrames == 0)
			return targetFrames;
		const double scaled = std::round(static_cast<double>(targetFrames) * filmToSignalRatio);
		const size_t frames = scaled < 1.0 ? size_t{ 1 } : static_cast<size_t>(scaled);
		const size_t floor = targetFrames < minimumFrames ? targetFrames : minimumFrames;
		return frames > floor ? frames : floor;
	}
}
