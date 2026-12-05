// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2: the READER of the shared frame-role product (FP3). TD owns no frame-role detector: the ONE detector lives in
// quality_pattern (QualityPattern::FrameRoleDetector, fed by the lane producer QualityPatternProducer) and publishes the P15 / P15c
// record. This adapter turns what the shared QualityPatternView says about the sealed record into the three facts the TD engine reads
// (role, confirmed peak, provisional) and keeps the stand-in ledger honest: StandInKind::P15FramePattern is engaged ONLY when the product
// is not produced or is the provisional causal form, never for a produced lead-2 record.
//
// The renderer call site (reading the record at the TD apply) is P4 of the FP plan; this header is the whole TD side. Header-only,
// C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <cassert>

namespace TdV2
{
	// What the TD engine reads of the frame-role product for one frame.
	struct FrameRoleInput
	{
		QualityPattern::FrameRole role = QualityPattern::FrameRole::Unknown;
		bool isConfirmedPeak = false;   // a produced, non-provisional Peak (the I-like anchor the canvas is built on)
		bool provisional = false;       // the record may still change (P15c or short history); false when not produced
		bool produced = false;          // the product has a record for this frame (View::available)
	};

	// `view` = QualityPattern::Read(record, isCausal). `standIns` may be null (nothing to keep honest).
	//   not produced   -> role Unknown, no confirmed peak; P15FramePattern engaged ("frame pattern: not produced (<why>)")
	//   provisional    -> the view's role, never a confirmed peak; P15FramePattern engaged ("frame pattern: provisional (causal)")
	//   produced P15   -> the view's role; a Peak is confirmed; P15FramePattern NOT engaged
	//   produced, no role (`rec` has no kValidRole: late coding evidence, an abstain, a flash / fade / cut record) -> role Unknown, no confirmed
	//                    peak; P15FramePattern engaged ("frame pattern: no role (abstained or evidence late)"). 
	// `rec` is REQUIRED: the sealed record the view was read from. nullptr is allowed only when the view says absent (view.available false);
	// a produced view with a null record is a caller bug (asserted) and is treated as having no role, never as a role.
	inline FrameRoleInput FrameRoleInputFromView(const QualityPattern::View& view, StandInRegistry* standIns,
		const QualityPattern::Record* rec)
	{
		FrameRoleInput in;
		in.produced = view.available;
		if (!view.available)
		{
			if (standIns != nullptr)
			{
				const std::string detail = "frame pattern: not produced (" + view.reason + ")";
				standIns->Engage(StandInKind::P15FramePattern, detail.c_str());
			}
			return in;
		}
		assert(rec != nullptr);
		if (rec == nullptr || (rec->validityBits & QualityPattern::kValidRole) == 0)
		{
			in.provisional = view.provisional;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::P15FramePattern, "frame pattern: no role (abstained or evidence late)");
			return in;
		}
		in.role = view.role;
		in.provisional = view.provisional;
		in.isConfirmedPeak = !view.provisional && view.role == QualityPattern::FrameRole::Peak;
		if (view.provisional && standIns != nullptr)
			standIns->Engage(StandInKind::P15FramePattern, "frame pattern: provisional (causal)");
		return in;
	}

	// Maps the shared detector's visible counters onto TD's stand-in ledger, once per change: `seen` is the caller's last snapshot of
	// the same detector's counters and is advanced here. (The detector counts; TD shows.)
	inline void EngageFromDetectorCounters(const QualityPattern::DetectorCounters& now, QualityPattern::DetectorCounters& seen,
		StandInRegistry* standIns)
	{
		if (standIns != nullptr)
		{
			if (now.nonFiniteEvidence > seen.nonFiniteEvidence)
				standIns->Engage(StandInKind::NonFiniteClosure, "frame-role detector: non-finite or invalid sourceBits");
			if (now.flashAbstained > seen.flashAbstained)
				standIns->Engage(StandInKind::FlashFrameAbstained, "P4 flash abstained in the frame-role detector");
			if (now.fadeCadenceSuspended > seen.fadeCadenceSuspended)
				standIns->Engage(StandInKind::CadenceSuspendedFade, "U7 fade suspended forensic cadence lock");
		}
		seen = now;
	}
}
