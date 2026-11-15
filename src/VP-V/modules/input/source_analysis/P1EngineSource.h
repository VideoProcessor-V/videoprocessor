// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// 15b A6 (coreplan-C10-15b-PC-grain.md, lead18 2026-11-15): the optical-flow producer's ONE engine-luma reader, owned by
// input/source_analysis (the P1 owner). The producer reads only IP1Source::ReadEngine8 (MotionAheadProducer.cpp LumaAtTarget);
// the decode it used to keep (HalfLuma8) is the owner's engine-codes variant (lane/EngineHalf8.h, in the P1 lane owner folder).
//
// Order per frame:
//   1. P1 through the skeleton (P1AcquireSource: Acquire(kP1HalfLuma, seq, Cpu) - lane slot, memo, owner fill), its engine view
//      Engine8Half (byte-identical to the producer's codes for every format whose codes are the shared decode);
//   2. else the owner's engine-codes variant fill (EngineHalf8Fill), counted apart:
//        VariantFilled = a format whose engine codes are not P1's (RGB structure luma, raw full-range 4:2:x: FIX-B4-RGB codes kept,
//                        refused by step 1 as OwnDecode) or another tap depth;
//        MissFilled    = P1 was not readable for the frame (no memo, lane off, a miss) - the nested fill by the owner.
//   3. neither (the source is not a readable frame): false, how = None; the producer publishes nothing for the frame and the
//      consumer takes the matcher path, shown as the existing fallback line.
// Bytes: identical to the old producer HalfLuma8 in every case (plan section d, A6 IDENTICAL).
//
// Any thread. Header-only, C++14.
#pragma once

#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/modules/input/source_analysis/lane/EngineHalf8.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>

#include <atomic>
#include <cstdint>
#include <utility>
#include <vector>

namespace VpFrameAnalysis
{
	class P1EngineSource : public VpSkeleton::IP1Source
	{
	public:
		explicit P1EngineSource(P1AcquireSource::AcquireFn acquire = P1AcquireSource::AcquireFn(),
			uint8_t p1TapMsbShift = P1AcquireSource::kExactP1TapMsbShift)
			: m_p1(std::move(acquire), p1TapMsbShift), m_p1TapMsbShift(p1TapMsbShift) {}
		P1EngineSource(const P1EngineSource&) = delete;
		P1EngineSource& operator=(const P1EngineSource&) = delete;

		bool ReadEngine8(uint64_t seq, const AnalysisLumaSource& source, std::vector<uint8_t>& out, int& hw, int& hh,
			VpSkeleton::P1ReadKind& how) override
		{
			if (m_p1.ReadEngine8(seq, source, out, hw, hh, how) && how != VpSkeleton::P1ReadKind::None)
				return true;
			// The same test step 1 refuses with (per frame, not from the shared counter: several threads may read at once).
			const bool variant = m_p1TapMsbShift != P1AcquireSource::kExactP1TapMsbShift || P1EngineViewDiffersFromProducer(source);
			if (!m_variant.ReadEngine8(seq, source, out, hw, hh, how))
				return false;
			(variant ? m_variantFilled : m_missFilled).fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		const P1AcquireSource& P1() const { return m_p1; }
		uint64_t VariantFilled() const { return m_variantFilled.load(std::memory_order_relaxed); }
		uint64_t MissFilled() const { return m_missFilled.load(std::memory_order_relaxed); }
		uint64_t Unreadable() const { return m_variant.Unreadable(); }

	private:
		P1AcquireSource m_p1;
		uint8_t m_p1TapMsbShift = P1AcquireSource::kExactP1TapMsbShift;
		EngineHalf8Fill m_variant;
		std::atomic<uint64_t> m_variantFilled{ 0 }, m_missFilled{ 0 };
	};
}
