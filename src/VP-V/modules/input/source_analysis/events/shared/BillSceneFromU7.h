// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P6-CUTLAW (owner D1, 12-05): on the VP-V pathway Bill's scene-cut consumers (NLS / crop / subtitle resets, which read a
// SceneDetectorResult) follow U7's delivered cut, and Bill's SceneDetector analysis is not run. This is the pure mapping from
// the skeleton's SceneAnswer (U7, see SkeletonFacts.h) plus the shared P4 frame statistics to the SceneDetectorResult Bill's
// code reads. No analysis happens here: every field comes from the answer, the P4 record values the caller passes, or the
// caller's own counters.
// Two event kinds, as in Bill's detector: a confirmed hard cut (from U7, never suppressed: U7 owns the cut law) and a
// near-black ENTRY (Addendum 1: from the P4 mean and dark-sample fraction, with Bill's own event cooldown).
// When U7 cannot answer (!known) the result is Warming with every flag false and the frame is counted in st.unknownFrames;
// there is NO fallback to Bill's analysis (owner: no duplicate work); the caller makes the unanswered frames visible.
// Pure C++14, header only.

#include <SceneDetector.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/SceneDetector12.h>

#include <algorithm>
#include <cstdint>
#include <string>

struct BillSceneU7State
{
	uint64_t eventId = 0;         // monotonic; +1 on every event (a U7 delivered cut or an accepted darkness entry)
	uint64_t unknownFrames = 0;   // frames U7 could not answer
	uint64_t u7Cuts = 0;          // delivered cuts mapped so far
	bool lastNearBlack = false;   // the previous frame's near-black classification (Bill's m_previousNearBlack)
	bool havePrevious = false;    // an earlier frame was answered (differenceEvaluated)
	uint32_t cooldownFrames = 0;  // Bill's event cooldown, frames left
};

// The 9/10 dark-sample test of Bill's near-black rule (SceneDetector12.cpp: darkSampleCount >= sampleCount * 9 / 10 against
// kDarkSampleMax12) read from the P4 record's whole-axis-code histogram (one bin per 10-bit-equivalent code, SourceStats.h kHistBins).
// kDarkSampleMax12 / kScale10To12 = axis code 112; the bin of code 112 is counted whole (it spans 4 twelve-bit codes: a quantisation of
// the shared record's resolution, not a second analysis).
inline bool BillSceneDarkFractionMet(const uint32_t* hist, uint32_t binCount, uint32_t pixelCount)
{
	if (hist == nullptr || pixelCount == 0)
		return false;
	const uint32_t lastDarkBin = (std::min)(Vpv::SceneDetector12::kDarkSampleMax12 / Vpv::SceneDetector12::kScale10To12, binCount - 1u);
	uint64_t dark = 0;
	for (uint32_t bin = 0; bin <= lastDarkBin; ++bin)
		dark += hist[bin];
	return dark >= static_cast<uint64_t>(pixelCount) * 9u / 10u;
}

// The Ctrl+I status line (VP-V pathway): what the scene seam follows and how often U7 could not answer.
inline std::string BillSceneCutsStatusText(uint64_t cuts, uint64_t unansweredFrames)
{
	return "scene cuts: U7 (" + std::to_string(cuts) + " cuts, " + std::to_string(unansweredFrames) + " frames unanswered)";
}

// P4 inputs (valid only when `haveMean`): `mean12` = P4 mean on the 12-bit scale (record mean >> 4), `darkFractionMet` = at least
// 9/10 of the samples are at or below Vpv::SceneDetector12::kDarkSampleMax12, `pixelCount` = the record's real sample count.
// `frameDuration100ns` is the seam's frame duration (Bill's cooldown expression, SceneDetector12.cpp).
inline SceneDetectorResult BillSceneFromU7(
	const Vpv::Skeleton::SceneAnswer& a,
	bool haveMean, uint32_t mean12, bool darkFractionMet, uint32_t pixelCount, uint64_t frameDuration100ns,
	uint64_t seq, uint64_t generation, BillSceneU7State& st)
{
	SceneDetectorResult r;
	r.sourceSequence = seq;
	r.generation = generation;
	if (!a.known)
	{
		r.status = SceneDetectorStatus::Warming;
		r.eventId = st.eventId;
		++st.unknownFrames;
		return r;
	}
	r.status = SceneDetectorStatus::Active;
	r.differenceEvaluated = st.havePrevious;
	st.havePrevious = true;
	if (st.cooldownFrames > 0)
		--st.cooldownFrames;
	bool entry = false;
	if (haveMean)
	{
		const bool nearBlack = mean12 <= Vpv::SceneDetector12::kNearBlackAverageMax12 && darkFractionMet;
		entry = nearBlack && !st.lastNearBlack;
		st.lastNearBlack = nearBlack;
		r.sampleCount = pixelCount;
		r.averageLuma = static_cast<uint16_t>(mean12 / Vpv::SceneDetector12::kScale10To12);   // Bill's 10-bit domain
	}
	r.nearBlackEntry = entry && st.cooldownFrames == 0;
	r.hardCutCandidate = a.cutPossible || a.cut;
	bool event = false;
	if (a.cut)
	{
		++st.u7Cuts;
		r.hardCutConfirmed = true;
		r.eventFramesBack = a.cutLate ? 1 : 0;
		event = true;
	}
	else if (entry && st.cooldownFrames == 0)
		event = true;
	if (event)
	{
		const uint64_t duration = (std::max)(uint64_t{ 1 }, frameDuration100ns);
		const uint64_t cooldown = (20000000ULL + duration - 1) / duration;
		st.cooldownFrames = static_cast<uint32_t>((std::min)(cooldown, uint64_t{ 300 }));
		r.safeBoundary = true;
		++st.eventId;
	}
	r.eventId = st.eventId;
	return r;
}
