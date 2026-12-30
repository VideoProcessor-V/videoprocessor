// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include <VP-V/modules/control/skeleton/SceneDemand.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/input/signal/HdrInference.h>
#include <VP-V/modules/input/signal/HdrVetoCaptureGate.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>

#include <algorithm>
#include <cmath>

const char* ToString(HdrInferenceState state)
{
	switch (state)
	{
	case HdrInferenceState::Off: return "off";
	case HdrInferenceState::NotEligible: return "not-eligible";
	case HdrInferenceState::Waiting: return "waiting";
	case HdrInferenceState::InferredPq: return "inferred-pq";
	case HdrInferenceState::VetoedSdr: return "vetoed-sdr";
	case HdrInferenceState::Suspended: return "suspended";
	default: return "unknown";
	}
}

const char* ToString(HdrInferenceEvent event)
{
	switch (event)
	{
	case HdrInferenceEvent::None: return "none";
	case HdrInferenceEvent::CandidateSeen: return "candidate-seen";
	case HdrInferenceEvent::Inferred: return "inferred";
	case HdrInferenceEvent::CandidateCleared: return "candidate-cleared";
	case HdrInferenceEvent::Ended: return "ended";
	case HdrInferenceEvent::NewEpoch: return "new-epoch";
	case HdrInferenceEvent::ShotEvidence: return "shot-evidence";
	case HdrInferenceEvent::VetoArmed: return "veto-armed";
	case HdrInferenceEvent::VetoAtCut: return "veto-at-cut";
	case HdrInferenceEvent::VetoWithoutCut: return "veto-without-cut";
	case HdrInferenceEvent::Suspended: return "suspended";
	default: return "unknown";
	}
}

HdrInferenceEligibility EvaluateHdrInferenceEligibility(
	const HdrInferenceSignal& signal)
{
	HdrInferenceEligibility result;
	if (!signal.enabled)
		result.reason = "newlldv off";
	else if (!signal.valid)
		result.reason = "capture state invalid";
	else if (signal.dolbyVisionTunnel)
		result.reason = "Dolby Vision tunnel owns the signal";
	else if (signal.hdrInfoFrame)
		result.reason = "source sends an HDR InfoFrame";
	else if (signal.eotf != EOTF::SDR)
		result.reason = "source EOTF is not SDR";
	else if (signal.colorspace != ColorSpace::BT_2020)
		result.reason = "colorimetry is not BT.2020";
	else if (signal.bitDepth <= 0)
		result.reason = "source bit depth unknown";
	else if (signal.bitDepth < 10 && !signal.lldvIndicated && !signal.dvTunnelHandedOff)
		result.reason = "source is below 10-bit";
	else if (signal.explicitSettingsForbid)
		result.reason = "explicit hdr_colorspace REC709 forbids HDR10 inference";
	else
	{
		result.eligible = true;
		// DV input fixes 2026-10-18: 8-bit qualifies only with an LLDV
		// indication (the Dolby VSIF, or the DV tunnel hand-off on a DV
		// input); see HdrInferenceSignal.
		result.reason = signal.bitDepth >= 10 ? "BT.2020, 10/12-bit, no HDR InfoFrame" :
			signal.lldvIndicated ? "BT.2020, 8-bit, no HDR InfoFrame, Dolby VSIF says LLDV" :
			"BT.2020, 8-bit, no HDR InfoFrame, not a DV tunnel on a DV input (handed off)";
	}
	return result;
}

HdrInferenceEligibility EvaluateOriginalNewLldvEligibility(
	const HdrInferenceSignal& signal)
{
	HdrInferenceEligibility result;
	if (!signal.enabled)
		result.reason = "newlldv off";
	else if (!signal.valid)
		result.reason = "capture state invalid";
	else if (signal.colorspace != ColorSpace::BT_2020)
		result.reason = "colorimetry is not BT.2020 (original heuristic)";
	else if (signal.eotf != EOTF::SDR)
		result.reason = "source EOTF is not SDR (original heuristic)";
	else if (signal.hdrInfoFrame)
		result.reason = "source sends an HDR InfoFrame (original heuristic)";
	else
	{
		result.eligible = true;
		result.reason = "BT.2020 / SDR, no HDR InfoFrame (original heuristic)";
	}
	return result;
}

uint64_t HdrColorimetryKey(const HdrInferenceSignal& signal)
{
	uint64_t key = 0xCBF29CE484222325ull;
	const uint64_t parts[] = { uint64_t(int(signal.colorspace)), uint64_t(int(signal.eotf)), signal.hdrInfoFrame ? 1u : 0u,
		signal.lldvIndicated ? 1u : 0u, signal.dolbyVisionTunnel ? 1u : 0u };
	for (const uint64_t part : parts)
		key = (key ^ part) * 0x100000001B3ull;
	return key;
}

void HdrInferenceTracker::Reset()
{
	m_state = HdrInferenceState::Off;
	m_reason = "newlldv off";
	m_signalKey = 0;
	m_colorKey = 0;
	m_candidateSinceMs = 0;
	m_epochFlips = 0;
	m_suspendedSinceMs = 0;
	m_resumedAfterGap = false;
	ResetShots();
}

void HdrInferenceTracker::ResetShots()
{
	m_havePicture = false;
	m_lastPictureMs = 0;
	m_shotEvidenceMs = 0;
	m_shotCounted = false;
	m_shotsWithEvidence = 0;
	m_vetoArmed = false;
	m_vetoArmedMs = 0;
	m_hdrRecoveryEvidenceMs = 0;
	m_hdrRecoveryShotCounted = false;
	m_hdrRecoveryShots = 0;
}

void HdrInferenceTracker::StartEpoch(uint64_t nowMs, uint64_t signalKey, uint64_t colorKey)
{
	++m_epoch;
	m_signalKey = signalKey;
	m_colorKey = colorKey;
	m_candidateSinceMs = nowMs;
	m_epochFlips = 0;
	m_resumedAfterGap = false;
	ResetShots();
}

HdrInferenceUpdate HdrInferenceTracker::Flip(HdrInferenceEvent event)
{
	HdrInferenceUpdate update;
	update.event = event;
	update.effectiveChanged = m_state == HdrInferenceState::InferredPq;
	m_state = HdrInferenceState::VetoedSdr;
	m_reason = event == HdrInferenceEvent::VetoAtCut ?
		"SDR veto at a cut" : "SDR veto without a cut";
	++m_epochFlips;
	m_vetoArmed = false;
	// F94: start HDR re-check timing cleanly on entering VetoedSdr.
	m_havePicture = false;
	m_hdrRecoveryEvidenceMs = 0;
	m_hdrRecoveryShotCounted = false;
	m_hdrRecoveryShots = 0;
	return update;
}

HdrInferenceUpdate HdrInferenceTracker::ClearVetoToHdr()
{
	HdrInferenceUpdate update;
	update.event = HdrInferenceEvent::NewEpoch;
	update.effectiveChanged = m_state != HdrInferenceState::InferredPq;
	m_state = HdrInferenceState::InferredPq;
	m_reason = "HDR evidence restored after SDR veto";
	++m_epochFlips;
	ResetShots();
	return update;
}

HdrInferenceUpdate HdrInferenceTracker::OnSignal(
	const HdrInferenceSignal& signal, uint64_t nowMs)
{
	HdrInferenceUpdate update;
	const HdrInferenceEligibility eligibility = m_options.originalHeuristic ?
		EvaluateOriginalNewLldvEligibility(signal) : EvaluateHdrInferenceEligibility(signal);
	if (!eligibility.eligible)
	{
		// Bug hunt 37 S1: a PQ epoch whose capture signal merely went invalid (an HDMI re-sync)
		// is suspended, not ended, so the same source coming back resumes PQ at once. VP's
		// inference only; any other reason (or the window running out) ends it as before.
		if (!m_options.originalHeuristic && signal.enabled && !signal.valid &&
			m_options.resumeWindowMs > 0)
		{
			if (m_state == HdrInferenceState::InferredPq || m_state == HdrInferenceState::VetoedSdr)
			{
				// HI-2: a veto is held across the gap like a PQ epoch; it resumes only with the same colorimetry.
				const bool wasPq = m_state == HdrInferenceState::InferredPq;
				m_suspendedFrom = m_state;
				m_state = HdrInferenceState::Suspended;
				m_suspendedSinceMs = nowMs;
				m_reason = wasPq ? "suspended: capture state invalid; PQ resumes if the signal returns eligible"
					: "suspended: capture state invalid; the SDR veto resumes if the signal returns with the same colorimetry";
				ResetShots();
				update.event = HdrInferenceEvent::Suspended;
				update.effectiveChanged = wasPq;
				return update;
			}
			if (m_state == HdrInferenceState::Suspended)
			{
				if (nowMs < m_suspendedSinceMs || nowMs - m_suspendedSinceMs < m_options.resumeWindowMs)   // GEM-010: an earlier tick is not elapsed
					return update;
				m_state = HdrInferenceState::NotEligible;
				m_reason = "capture state invalid (signal gap longer than the resume window)";
				update.event = HdrInferenceEvent::Ended;
				return update;
			}
		}
		if (m_state == HdrInferenceState::Suspended)
		{
			// Back, but not eligible (or the suspension no longer applies): the epoch ends.
			m_state = signal.enabled ? HdrInferenceState::NotEligible : HdrInferenceState::Off;
			m_reason = eligibility.reason;
			ResetShots();
			update.event = HdrInferenceEvent::Ended;
			return update;
		}
		const bool wasInferred = IsInferredPq();
		if (IsCandidate())
			update.event = m_state == HdrInferenceState::Waiting ?
				HdrInferenceEvent::CandidateCleared : HdrInferenceEvent::Ended;
		update.effectiveChanged = wasInferred;
		m_state = signal.enabled ?
			HdrInferenceState::NotEligible : HdrInferenceState::Off;
		m_reason = eligibility.reason;
		ResetShots();
		return update;
	}

	const uint64_t colorKey = HdrColorimetryKey(signal);

	if (m_state == HdrInferenceState::Suspended)
	{
		if (nowMs < m_suspendedSinceMs || nowMs - m_suspendedSinceMs < m_options.resumeWindowMs)   // GEM-010
		{
			// Bug hunt 37 S1: the signal is back and eligible within the window. A new epoch
			// (as a valid-to-valid mode change) that stays PQ when colorimetry matches or LLDV VSIF is asserted.
			// HI-2: a suspended SDR veto resumes the same way, but only with the same colorimetry.
			const bool wasVeto = m_suspendedFrom == HdrInferenceState::VetoedSdr;
			const bool sameColor = colorKey == m_colorKey;
			const bool canResume = wasVeto ? sameColor : (sameColor || signal.lldvIndicated);
			if (canResume)
			{
				StartEpoch(nowMs, signal.signalKey, colorKey);
				m_state = wasVeto ? HdrInferenceState::VetoedSdr : HdrInferenceState::InferredPq;
				m_reason = wasVeto ? "SDR veto kept (resumed after a signal gap, same colorimetry)"
					: "inferred (resumed after a signal gap)";
				m_resumedAfterGap = true;
				update.event = HdrInferenceEvent::NewEpoch;
				update.effectiveChanged = !wasVeto;
				return update;
			}
		}
		m_state = HdrInferenceState::NotEligible;   // too late (or colorimetry changed): stabilise from scratch below
	}

	if (!IsCandidate())
	{
		StartEpoch(nowMs, signal.signalKey, colorKey);
		m_state = HdrInferenceState::Waiting;
		m_reason = "stabilising";
		update.event = HdrInferenceEvent::CandidateSeen;
		return update;
	}

	// Bill's original heuristic has no signal epochs: a mode change while still a candidate keeps it.
	// Sweep 2C (SW2C-05): start a new epoch on in-place colorimetry/VSIF changes even when signalKey is unchanged.
	if (!m_options.originalHeuristic && (signal.signalKey != m_signalKey || colorKey != m_colorKey))
	{
		const HdrInferenceState previous = m_state;
		const bool sameColor = colorKey == m_colorKey;
		const bool pqKept = previous == HdrInferenceState::InferredPq && (sameColor || signal.lldvIndicated);
		const bool vetoKept = previous == HdrInferenceState::VetoedSdr && sameColor;
		StartEpoch(nowMs, signal.signalKey, colorKey);
		update.event = HdrInferenceEvent::NewEpoch;
		if (pqKept)
		{
			m_state = HdrInferenceState::InferredPq;
			m_reason = "inferred (new epoch)";
		}
		else if (vetoKept)
		{
			m_state = HdrInferenceState::VetoedSdr;
			m_reason = "SDR veto kept (new epoch, same colorimetry)";
		}
		else
		{
			m_state = HdrInferenceState::Waiting;
			m_reason = "stabilising";
			update.effectiveChanged = previous == HdrInferenceState::InferredPq;
		}
		return update;
	}

	return OnTick(nowMs);
}

HdrInferenceUpdate HdrInferenceTracker::OnTick(uint64_t nowMs)
{
	HdrInferenceUpdate update;
	if (m_state == HdrInferenceState::Suspended &&
		nowMs >= m_suspendedSinceMs && nowMs - m_suspendedSinceMs >= m_options.resumeWindowMs)   // GEM-010
	{
		m_state = HdrInferenceState::NotEligible;
		m_reason = "capture state invalid (signal gap longer than the resume window)";
		update.event = HdrInferenceEvent::Ended;
		return update;
	}
	if (m_state == HdrInferenceState::Waiting &&
		nowMs >= m_candidateSinceMs && nowMs - m_candidateSinceMs >= m_options.confirmMs)   // GEM-010
	{
		m_state = HdrInferenceState::InferredPq;
		m_reason = "inferred";
		update.event = HdrInferenceEvent::Inferred;
		update.effectiveChanged = true;
		return update;
	}
	if (m_state == HdrInferenceState::InferredPq && VetoOn() &&
		m_vetoArmed && nowMs >= m_vetoArmedMs && nowMs - m_vetoArmedMs >= m_options.noCutFallbackMs)   // GEM-010
		return Flip(HdrInferenceEvent::VetoWithoutCut);
	return update;
}

HdrInferenceUpdate HdrInferenceTracker::OnPicture(
	const HdrPictureObservation& picture, uint64_t nowMs)
{
	HdrInferenceUpdate update;
	if ((m_state != HdrInferenceState::InferredPq && m_state != HdrInferenceState::VetoedSdr) || !VetoOn())
	{
		m_havePicture = false;
		return update;
	}
	if (!picture.measured)
		return update;

	const uint64_t dt = m_havePicture && nowMs >= m_lastPictureMs ?   // GEM-010: an earlier tick adds no evidence time
		(std::min<uint64_t>)(nowMs - m_lastPictureMs, m_options.maxSampleGapMs) : 0;
	m_lastPictureMs = nowMs;
	m_havePicture = true;

	if (m_state == HdrInferenceState::VetoedSdr)
	{
		if (picture.cut)
		{
			m_hdrRecoveryEvidenceMs = 0;
			m_hdrRecoveryShotCounted = false;
		}
		// F94: PQ HDR keeps diffuse white (p95) below the BT.2408+headroom SDR cut (diffuseNeeded)
		// while specular highlights (p99.9) extend above it, with no SDR evidence. Guard
		// diffuseNeeded > 0 so uninitialized zero-code frames never trigger recovery; bright SDR
		// (diffuseWhite >= diffuseNeeded) and dim SDR (p999 <= diffuseNeeded) never trigger either.
		const bool hdrEvidence = picture.activePicture &&
			!picture.sdrEvidence &&
			picture.diffuseNeeded > 0 &&
			picture.diffuseWhite < picture.diffuseNeeded &&
			picture.p999 > picture.diffuseNeeded;
		if (picture.activePicture && picture.sdrEvidence)
		{
			m_hdrRecoveryEvidenceMs = 0;
			m_hdrRecoveryShotCounted = false;
			m_hdrRecoveryShots = 0;
		}
		else if (hdrEvidence && !picture.cut)
		{
			m_hdrRecoveryEvidenceMs += dt;
		}

		if (!m_hdrRecoveryShotCounted && m_hdrRecoveryEvidenceMs >= m_options.shotEvidenceMs)
		{
			m_hdrRecoveryShotCounted = true;
			++m_hdrRecoveryShots;
		}
		else if (m_hdrRecoveryShotCounted &&
			m_hdrRecoveryEvidenceMs >= m_options.shotEvidenceMs + m_options.noCutFallbackMs)
		{
			++m_hdrRecoveryShots;
			m_hdrRecoveryEvidenceMs = m_options.shotEvidenceMs;
		}

		if (m_hdrRecoveryShots >= m_options.shotsRequired)
			return ClearVetoToHdr();
		return update;
	}

	if (picture.cut)
	{
		if (m_vetoArmed)
			return Flip(HdrInferenceEvent::VetoAtCut);
		m_shotEvidenceMs = 0;
		m_shotCounted = false;
	}

	if (picture.activePicture && picture.sdrEvidence && !picture.cut)
		m_shotEvidenceMs += dt;

	if (!m_shotCounted && m_shotEvidenceMs >= m_options.shotEvidenceMs)
	{
		m_shotCounted = true;
		++m_shotsWithEvidence;
		update.event = HdrInferenceEvent::ShotEvidence;
	}
	// One uncut shot that keeps showing SDR evidence (a static SDR menu)
	// counts again once it has done so for the no-cut interval.
	else if (m_shotCounted && !m_vetoArmed &&
		m_shotEvidenceMs >= m_options.shotEvidenceMs + m_options.noCutFallbackMs)
	{
		++m_shotsWithEvidence;
		m_shotEvidenceMs = m_options.shotEvidenceMs;
		update.event = HdrInferenceEvent::ShotEvidence;
	}

	if (!m_vetoArmed && m_shotsWithEvidence >= m_options.shotsRequired)
	{
		m_vetoArmed = true;
		m_vetoArmedMs = nowMs;
		update.event = HdrInferenceEvent::VetoArmed;
		m_reason = "SDR veto armed; waiting for a cut";
	}
	else if (m_vetoArmed && nowMs >= m_vetoArmedMs && nowMs - m_vetoArmedMs >= m_options.noCutFallbackMs)   // GEM-010
		return Flip(HdrInferenceEvent::VetoWithoutCut);
	return update;
}

double HdrInference::SdrDiffuseWhiteCutCode(const HdrVetoThresholds& thresholds)
{
	const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 4096.0 * 128.0;
	const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 4096.0 * 32.0, c3 = 2392.0 / 4096.0 * 32.0;
	const double diffuseHeadroomNits = kDiffuseHeadroomFactor * thresholds.pqDiffuseWhiteNits;
	const double norm = thresholds.pqCeilingNits > 0.0 ? (diffuseHeadroomNits / thresholds.pqCeilingNits) : 0.0;
	const double y = std::pow((std::min)((std::max)(norm, 0.0), 1.0), m1);
	const double pq = std::pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
	const double blackCode = 64.0, whiteCode = 940.0;   // limited 10-bit
	return blackCode + (whiteCode - blackCode) * pq;
}

HdrVetoFrameStats MeasureHdrVetoGrid(const uint16_t* grid, int columns, int rows,
	const HdrVetoThresholds& thresholds)
{
	HdrVetoFrameStats stats;
	if (!grid || columns <= 0 || rows <= 0)
		return stats;
	stats.measured = true;
	stats.samples = static_cast<uint32_t>(columns) * static_cast<uint32_t>(rows);

	std::array<double, HdrVetoFrameStats::GRID_COLUMNS * HdrVetoFrameStats::GRID_ROWS> sums{};
	std::array<uint32_t, HdrVetoFrameStats::GRID_COLUMNS * HdrVetoFrameStats::GRID_ROWS> counts{};
	std::array<uint32_t, HdrVetoFrameStats::HISTOGRAM_BINS> bins{};
	const uint32_t activeThreshold = (std::max<uint32_t>)(1, static_cast<uint32_t>(
		std::ceil(thresholds.activeRowFraction * columns)));
	int firstActive = -1;
	int lastActive = -1;
	for (int y = 0; y < rows; ++y)
	{
		const uint16_t* row = grid + static_cast<size_t>(y) * columns;
		const int cy = y * HdrVetoFrameStats::GRID_ROWS / rows;
		uint32_t aboveBlack = 0;
		for (int x = 0; x < columns; ++x)
		{
			const uint16_t code = (std::min<uint16_t>)(row[x], 1023);
			const int cx = x * HdrVetoFrameStats::GRID_COLUMNS / columns;
			const size_t cell = static_cast<size_t>(cy) * HdrVetoFrameStats::GRID_COLUMNS + cx;
			sums[cell] += code;
			++counts[cell];
			++bins[VpUnit::SourceStats::HistBin10(code, static_cast<uint32_t>(bins.size()))];   // U6 bin law
			if (code > thresholds.blackCode)
				++aboveBlack;
		}
		if (aboveBlack >= activeThreshold)
		{
			if (firstActive < 0)
				firstActive = y;
			lastActive = y;
		}
	}
	for (size_t i = 0; i < sums.size(); ++i)
		stats.grid[i] = counts[i] ? static_cast<float>(sums[i] / counts[i]) : 0.0f;
	VpUnit::SourceStats::Fractions<float>(bins.data(), bins.size(), stats.samples, stats.histogram.data());

	if (firstActive < 0 ||
		lastActive - firstActive + 1 < thresholds.minimumActiveRows * rows)
		return stats;

	VpUnit::SourceStats::Histogram10 active;   // U6: the active rows' 10-bit histogram
	for (int y = firstActive; y <= lastActive; ++y)
	{
		const uint16_t* row = grid + static_cast<size_t>(y) * columns;
		for (int x = 0; x < columns; ++x)
			active.Add(row[x]);
	}
	stats.activePicture = true;
	stats.activeSamples = static_cast<uint32_t>(lastActive - firstActive + 1) *
		static_cast<uint32_t>(columns);
	stats.atOrAboveHigh = static_cast<uint32_t>(active.CountAtOrAbove(thresholds.highCode));
	stats.fractionAtHigh = static_cast<double>(stats.atOrAboveHigh) / stats.activeSamples;
	const double target = 0.999 * stats.activeSamples;
	const int p999 = active.CodeReaching(target);
	if (p999 >= 0)
		stats.p999 = static_cast<uint16_t>(p999);
	const int diffuse = active.CodeReaching(thresholds.diffuseWhitePercentile * stats.activeSamples);
	if (diffuse >= 0)
		stats.diffuseWhite = static_cast<uint16_t>(diffuse);
	const double cut = HdrInference::SdrDiffuseWhiteCutCode(thresholds);
	stats.diffuseNeeded = static_cast<uint16_t>(std::ceil(cut));
	const bool highlightTest = stats.fractionAtHigh >= thresholds.highFraction || stats.p999 >= thresholds.p999Code;
	stats.sdrEvidence = highlightTest && stats.diffuseWhite >= cut;
	stats.diffuseBlocked = highlightTest && !stats.sdrEvidence;
	return stats;
}

bool SampleHdrVetoGrid(const VpvAnalysisLumaSource& source, int columns, int rows,
	std::vector<uint16_t>& grid)
{
	grid.clear();
	if (!source.IsValid() || columns <= 0 || rows <= 0 ||
		source.width <= 0 || source.height <= 0)
		return false;
	grid.reserve(static_cast<size_t>(columns) * rows);
	for (int y = 0; y < rows; ++y)
	{
		const int sy = static_cast<int>((2LL * y + 1) * source.height / (2LL * rows));
		for (int x = 0; x < columns; ++x)
		{
			const int sx = static_cast<int>((2LL * x + 1) * source.width / (2LL * columns));
			uint16_t luma = 0;
			if (!source.SampleLuma(sx, sy, luma))   // WP-23: the shared decode when ready
			{
				grid.clear();
				return false;
			}
			grid.push_back(luma);
		}
	}
	return true;
}

bool HdrVetoCutDetector::Observe(const HdrVetoFrameStats& stats)
{
	const uint64_t sequence = m_pendingSequence;
	const char* const unkeyedReason = m_pendingUnkeyedReason;
	const HdrVetoSceneReaderCtxFn readerCtxFn = m_pendingReaderCtxFn;
	void* const readerCtx = m_pendingReaderCtx;
	const uint64_t pendingMaxSpan = m_pendingMaxSpan;
	m_pendingSequence = 0;
	m_pendingUnkeyedReason = nullptr;
	m_pendingReaderCtxFn = nullptr;
	m_pendingReaderCtx = nullptr;
	m_pendingMaxSpan = 0;
	if (!stats.measured)
		return false;
	bool cut = false;
	m_lastGrid = 0.0f;
	m_lastHistogram = 0.0f;
	m_atomicLastHist.store(0.0f, std::memory_order_release);
	m_lastUsedFallback = false;
	if (m_havePrevious)
	{
		bool answered = false;
		const char* why = nullptr;
		if (sequence == 0)
		{
			++m_fallbackCutCount;
			m_lastFallbackWhy = unkeyedReason ? unkeyedReason : "unkeyed capture frame (sequence 0)";
			m_lastUsedFallback = true;
		}
		else if (m_previousSequence == 0)
		{
			++m_fallbackCutCount;
			m_lastFallbackWhy = "previous frame unkeyed";
			m_lastUsedFallback = true;
		}
		else if (sequence < m_previousSequence)
		{
			++m_fallbackCutCount;
			m_lastFallbackWhy = "renderer sequence reset";
			m_lastUsedFallback = true;
		}
		else if (sequence == m_previousSequence)
		{
			// Unchanged latestSealed: no new U7 frame has been sealed since the prior poll;
			// report no cut without raising a spurious sequence-reset fallback.
			answered = true;
			cut = false;
			m_lastFallbackWhy = nullptr;
			m_lastUsedFallback = false;
		}
		else
		{
			// BLOCKER-2: scan every renderer sequence in (m_previousSequence, sequence] so cuts on
			// skipped 20 Hz unarmed frames are never missed. Any confirmed cut in the interval wins;
			// any unsealed/evicted frame without an earlier confirmed cut falls back visibly to GridHistCut.
			bool spanExceeded = false;
			if (readerCtxFn)
			{
				static constexpr uint64_t kCustomSceneReaderMaxSpan = 1ull << 8;
				const uint64_t spanLimit = pendingMaxSpan > 0 ? pendingMaxSpan : kCustomSceneReaderMaxSpan;
				if (sequence - m_previousSequence > spanLimit)
				{
					why = pendingMaxSpan > 0 ? "u7 scene ring span exceeded" : "u7 scene reader span exceeded";
					spanExceeded = true;
				}
			}
			else if (!m_sceneReader)
			{
				FrameAnalysis::Store* const store = VpFrameAnalysis::SourceFrameTap::SingleStore();
				if (!store)
				{
					why = "no frame analysis store";
					spanExceeded = true;
				}
				else if (sequence - m_previousSequence > store->Depth())
				{
					why = "u7 scene ring span exceeded";
					spanExceeded = true;
				}
			}
			else
			{
				// S2 PROD-L9 / D-L3: bound custom m_sceneReader scan span to the 256-slot source/analysis ring ceiling.
				static constexpr uint64_t kCustomSceneReaderMaxSpan = 1ull << 8;
				if (sequence - m_previousSequence > kCustomSceneReaderMaxSpan)
				{
					why = "u7 scene reader span exceeded";
					spanExceeded = true;
				}
			}
			if (!spanExceeded)
			{
				bool anyCut = false;
				bool anyMissing = false;
				for (uint64_t s = m_previousSequence + 1; s <= sequence; ++s)
				{
					bool frameCut = false;
					const char* frameWhy = nullptr;
					const bool ok = readerCtxFn
						? readerCtxFn(readerCtx, s, frameCut, &frameWhy)
						: (m_sceneReader
							? m_sceneReader(s, frameCut, &frameWhy)
							: VpSkeleton::SceneRecordReader::CutOf(s, frameCut));
					if (ok)
					{
						if (frameCut)
						{
							anyCut = true;
							break;
						}
					}
					else
					{
						anyMissing = true;
						if (!why)
							why = frameWhy;
					}
				}
				if (anyCut)
				{
					answered = true;
					cut = true;
				}
				else if (!anyMissing)
				{
					answered = true;
					cut = false;
				}
			}
			if (answered)
			{
				++m_sharedCutHits;
				m_lastFallbackWhy = nullptr;
				m_lastUsedFallback = false;
			}
			else
			{
				++m_fallbackCutCount;
				m_lastFallbackWhy = why ? why : "u7 scene not sealed for frame";
				m_lastUsedFallback = true;
			}
		}
		float grid = 0.0f;
		float distance = 0.0f;
		if (m_previousActive && stats.activePicture)
		{
			// U7 / U6: always populate diagnostic grid & histogram differences (even when shared U7 answers)
			// so SDR-veto cut logs report real gridDifference instead of 0.0.
			grid = VpUnit::CutFadeJudge::MeanAbsDifference(stats.grid.data(), m_previous.grid.data(), stats.grid.size());
			distance = VpUnit::SourceStats::HalfL1Distance<float>(stats.histogram.data(), m_previous.histogram.data(),
				stats.histogram.size(), 1.0f, 1.0f);
			m_lastGrid = grid;
			m_lastHistogram = distance;
			m_atomicLastHist.store(distance, std::memory_order_release);
		}
		if (!answered)
		{
			if (m_previousActive != stats.activePicture)
				cut = true;   // entering or leaving black
			else if (stats.activePicture)
			{
				VpUnit::CutFadeJudge::GridHistThresholds limits;
				limits.gridDifference = GRID_DIFFERENCE;
				limits.histogramDistance = HISTOGRAM_DISTANCE;
				limits.histogramDistanceAlone = HISTOGRAM_DISTANCE_ALONE;
				cut = VpUnit::CutFadeJudge::GridHistCut(grid, distance, limits);
			}
		}
	}
	m_previous = stats;
	m_previousActive = stats.activePicture;
	m_previousSequence = sequence;
	m_havePrevious = true;
	return cut;
}

namespace HdrInference
{
	namespace
	{
		Vpv::Skeleton::SceneDemand& VetoSceneDemand()
		{
			static Vpv::Skeleton::SceneDemand* demand = new Vpv::Skeleton::SceneDemand();   // never destroyed: the veto outlives static teardown
			return *demand;
		}
		const int kVetoOwner = 0;   // the entry's owner key (only its address is used)
	}

	void SyncSceneDemand(const void* host, bool running)
	{
		if (running && host != nullptr)
			VetoSceneDemand().Ensure(host, &kVetoOwner, Vpv::Skeleton::kSceneDemandHdrVeto, "input.hdr_veto (scene cuts)",
				Vpv::Skeleton::kSceneDemandReasonHdrVeto);
		else if (host == nullptr || VetoSceneDemand().Host() == host)
			VetoSceneDemand().Clear(&kVetoOwner);
	}

	bool SceneDemandActive()
	{
		return VetoSceneDemand().Active();
	}
}

void HdrVetoCaptureGate::Arm(uint64_t generation, const VideoStateComPtr& sdrState)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	m_armed = sdrState != nullptr;
	m_generation = generation;
	m_sdrState = sdrState;
}

void HdrVetoCaptureGate::Disarm()
{
	std::lock_guard<std::mutex> guard(m_mutex);
	m_armed = false;
	m_sdrState = nullptr;
}

bool HdrVetoCaptureGate::Armed(uint64_t generation) const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return m_armed && m_generation == generation;
}

bool HdrVetoCaptureGate::WantsSample(uint64_t generation, uint64_t nowMs)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	if (generation != m_captureGeneration || !m_captureGenerationKnown)
	{
		m_captureGeneration = generation;
		m_captureGenerationKnown = true;
		DetReset();
		m_diag = HdrVetoCutDiag();
		m_lastSampleMs = 0;
		m_haveSample = false;
	}
	const bool armed = m_armed && m_generation == generation;
	if (!armed && m_haveSample && nowMs >= m_lastSampleMs && nowMs - m_lastSampleMs < UNARMED_INTERVAL_MS)
		return false;
	m_lastSampleMs = nowMs;
	m_haveSample = true;
	return true;
}

HdrVetoCaptureGate::Observation HdrVetoCaptureGate::Observe(uint64_t generation, const HdrVetoFrameStats& stats, uint64_t sequence)
{
	return Observe(generation, stats, sequence, nullptr, nullptr, 0, nullptr);
}

HdrVetoCaptureGate::Observation HdrVetoCaptureGate::Observe(uint64_t generation, const HdrVetoFrameStats& stats, uint64_t sequence,
	HdrVetoSceneReaderCtxFn reader, void* readerCtx, uint64_t maxSpan, const char* unkeyedReasonOverride)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	Observation result;
	const bool armedNow = m_armed && m_generation == generation && m_sdrState != nullptr;
	const char* const unkeyedWhy = armedNow
		? "armed before renderer ingress (u7 not yet sealed)"
		: unkeyedReasonOverride;
	result.cut = (reader && !m_sceneReader)
		? DetObserveCtx(stats, sequence, reader, readerCtx, maxSpan, &m_diag, unkeyedWhy)
		: DetObserve(stats, sequence, m_sceneReader, &m_diag, unkeyedWhy);
	result.gridDifference = DetGrid();
	result.usedFallback = m_diag.usedFallback;
	result.fallbackReason = m_diag.lastFallbackReason;
	if (result.cut && armedNow)
	{
		result.switchState = m_sdrState;
		m_armed = false;
		m_sdrState = nullptr;
	}
	return result;
}

void HdrVetoCaptureGate::SetSceneReader(HdrVetoSceneReaderFn reader)
{
	std::lock_guard<std::mutex> guard(m_mutex);
	m_sceneReader = reader;
}

float HdrVetoCaptureGate::LastGridDifference() const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return DetGrid();
}

uint64_t HdrVetoCaptureGate::SharedCutHits() const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return m_diag.sharedHits;
}

uint64_t HdrVetoCaptureGate::FallbackCutCount() const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return m_diag.fallbackCount;
}

const char* HdrVetoCaptureGate::LastFallbackReason() const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return m_diag.lastFallbackReason;
}

bool HdrVetoCaptureGate::UsedFallbackOnLastObserve() const
{
	std::lock_guard<std::mutex> guard(m_mutex);
	return m_diag.usedFallback;
}
