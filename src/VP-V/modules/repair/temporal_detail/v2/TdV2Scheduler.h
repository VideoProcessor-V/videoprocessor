// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S6 (2026-11-23_TD-consolidated-plan.md s3.2 TD-S6, s4.3 Q6 & Q7 & Q8b):
// Scheduler slice work, queue/look-ahead priority, lead E ladder, step-down tier ladder + overload arbiter,
// and late-frame carry-for-2-frames-then-0 controller.
//
// Consumes existing core scheduler contracts directly (zero private duplicates):
//   - SchedulerContract.h, PostPresentSpare.h, LaneSpareWork.h, OverloadOrder.h,
//     AdmissionTable.h, AheadCeiling.h, FallbackCatalog.h, LaneAheadPolicy.h, TdProductContracts.h.
//
// Every threshold / ratio is derived from signal physics, resolution standards, or existing VP-V contracts (Rule 1).
// Every degraded tier, reduced lead, or late-carry state is visibly recorded in StandInRegistry and/or
// FallbackCatalog::Decision (Rule 4: zero silent fallbacks).
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/core/AdmissionTable.h>
#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/LaneSpareWork.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/PostPresentSpare.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/core/SchedulerContract.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductContracts.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace TdV2
{
	// ---- Rule-1 Contract Constants ----

	// Owner Q6a: standard queue delay budget in ms, sourced directly from DelayBudget.h (included via AdmissionTable.h).
	constexpr double kDefaultQueueBudgetMs = DelayBudget::Inputs().budgetMs;

	// AdmissionTable.h AVR-safe latency ceiling in ms (200 ms = 4/5 of standard 250 ms tier; ceiling, never a floor).
	constexpr double kAvrSafeQueueCeilingMs = (4.0 / 5.0) * kDefaultQueueBudgetMs;

	// Upper queue horizon (350 ms = 7/5 of DelayBudget standard 250 ms) x HDMI 2.1 max video rate (240 Hz) = 84 frames:
	// derived upper bound before FP-to-int conversion (well above kAheadCeiling = 6, prevents UB with zero arbitrary 1024).
	constexpr double kMaxQueueHorizonMs = (7.0 / 5.0) * kDefaultQueueBudgetMs;
	constexpr double kMaxSupportedSourceHz = CaptureRateBounds::kMaximumHz;
	constexpr double kMaxDerivedQueuedFrames = (kMaxQueueHorizonMs / 1000.0) * kMaxSupportedSourceHz;

	// Owner Q7a: explicit 2-frame cap on late-frame carry before falling back cleanly to passthrough (0 delta).
	constexpr int kMaxLateCarryFrames = 2;

	// ITU-R BT.2020 UHD 4K horizontal resolution standard (used for Owner Q8b laptop native 4K reduced tier).
	constexpr int kUhd4kWidthPx = 3840;   // GENERAL-REF: Owner Q8b laptop native 4K reference width (ITU-R BT.2020 UHD)

	// ---- 1. Post-Present Slice Work (SpareClass::Slice, NEVER Fill, NEVER shed by regulator) ----

	class TdV2SliceWork : public VpSkeleton::ISpareWork
	{
	public:
		using RowRunner = std::function<double(uint32_t startRow, uint32_t rowCount)>;

		explicit TdV2SliceWork(uint16_t productId = VpSkeleton::kTdBlocks, uint32_t graphOrder = 0)
		{
			decl_.product = productId;
			decl_.cls = VpSkeleton::JobClass::Slice;   // Strictly Slice (OD:391; NEVER Fill, NEVER GapEligible in CoreFirst)
			decl_.graphOrder = graphOrder;
			decl_.splittable = true;
			decl_.cpu = false;
		}

		// Queue a new frame / anchor pass of `totalRows` splittable rows.
		void BeginFrameWork(uint32_t totalRows, RowRunner runner)
		{
			totalRows_ = totalRows;
			rowsDone_ = 0;
			rowsLeft_ = totalRows;
			runner_ = std::move(runner);
		}

		void ClearPendingWork()
		{
			totalRows_ = 0;
			rowsDone_ = 0;
			rowsLeft_ = 0;
			runner_ = nullptr;
		}

		void Reset()
		{
			ClearPendingWork();
			cost_.Reset();
			runs_ = 0;
			splitRuns_ = 0;
			failures_ = 0;
			totalRowsCompleted_ = 0;
		}

		// ---- VpSkeleton::ISpareWork ----
		uint16_t Id() const override { return decl_.product; }
		VpSkeleton::SpareClass Class() const override { return VpSkeleton::SpareClassOf(decl_.cls); }
		uint32_t Order() const override { return decl_.graphOrder; }
		bool HasWork() const override { return rowsLeft_ > 0; }
		uint32_t RowsLeft() const override { return rowsLeft_; }

		double PredictMs() const override
		{
			const double whole = cost_.PredictMs();
			if (!(whole > 0.0) || rowsLeft_ == 0 || totalRows_ == 0)
				return whole;
			return (rowsLeft_ < totalRows_)
				? (whole * static_cast<double>(rowsLeft_) / static_cast<double>(totalRows_))
				: whole;
		}

		double Run(uint32_t rows) override
		{
			if (rowsLeft_ == 0)
				return 0.0;
			const uint32_t count = (rows == 0 || rows > rowsLeft_) ? rowsLeft_ : rows;
			if (!runner_)
			{
				++failures_;
				return -1.0;
			}
			const double ms = runner_(rowsDone_, count);
			if (!std::isfinite(ms) || ms < 0.0)
			{
				++failures_;
				return -1.0;
			}
			cost_.Note(ms, count, totalRows_);
			rowsDone_ += count;
			rowsLeft_ -= count;
			++runs_;
			if (count < totalRows_)
				++splitRuns_;
			totalRowsCompleted_ += count;
			if (rowsLeft_ == 0)
				totalRows_ = 0;
			return ms;
		}

		// ---- Scheduler Contract Verification ----
		const VpSkeleton::JobDecl& JobDeclaration() const { return decl_; }
		bool IsGapEligible(VpSkeleton::ScheduleMode mode) const { return VpSkeleton::GapEligible(decl_, mode); }
		const VpSkeleton::SpareMeasuredCost& Cost() const { return cost_; }

		uint32_t TotalRows() const { return totalRows_; }
		uint32_t RowsDone() const { return rowsDone_; }
		uint64_t Runs() const { return runs_; }
		uint64_t SplitRuns() const { return splitRuns_; }
		uint64_t Failures() const { return failures_; }
		uint64_t TotalRowsCompleted() const { return totalRowsCompleted_; }

	private:
		VpSkeleton::JobDecl decl_{};
		VpSkeleton::SpareMeasuredCost cost_;
		RowRunner runner_;
		uint32_t totalRows_ = 0;
		uint32_t rowsDone_ = 0;
		uint32_t rowsLeft_ = 0;
		uint64_t runs_ = 0;
		uint64_t splitRuns_ = 0;
		uint64_t failures_ = 0;
		uint64_t totalRowsCompleted_ = 0;
	};

	// ---- 2. Owner Q6 Queue & Look-Ahead Priority ----

	struct QueuePriorityInput
	{
		bool tdEnabled = false;
		double queueBudgetMs = kDefaultQueueBudgetMs;    // Owner Q6a default: 250 ms
		double sourceHz = kDefaultSourceHz;              // Measured source rate (Hz)
		double motionLatencyMs = 0.0;                    // Measured motion-chain latency consuming queue time (ms)
		int queuedAheadFrames = -1;                      // >= 0 overrides frame count derived from queueBudgetMs & sourceHz
		int renderAheadCreditRequested = 0;              // Frames requested by render-ahead queue credit
		VpSkeleton::Admission::LatencyMode latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
		bool tdGamesMode = false;                        // OD:793: optional backward-only TD in Games mode (default off; ignored in Competitive)
	};

	struct QueuePriorityDecision
	{
		double effectiveQueueBudgetMs = kDefaultQueueBudgetMs;
		int totalQueuedAhead = 0;
		int tdLookAheadFloor = 0;                        // VpMotion::LaneAhead::kDepthMin (2) when tdEnabled in Standard/AvrSafe
		int usableLeadE = 0;                             // Clamped to [0, VpSkeleton::kAheadCeiling]
		int renderAheadCreditGranted = 0;                // 0 when queue budget is tight and TD wins (Owner Q6b)
		bool tdWinsOverCredit = false;                   // True when tdEnabled (TD look-ahead floor outranks render-ahead credit)
		bool creditTrimmed = false;                      // True when render-ahead credit was reduced/denied to protect TD floor
		bool tdProductsAllowed = false;                  // OD:793 / TD-T12: false in Competitive always; in Games only when tdEnabled && tdGamesMode
		bool tdBackwardOnly = false;                     // OD:344 / OD:793: true in Games mode when tdEnabled && tdGamesMode (no look-ahead)
		bool tdRefusedByLatencyMode = false;             // True when tdEnabled was requested but visibly refused by Competitive or Games default-off
		std::string statusNote;
		FallbackCatalog::Decision tdLatencyFallback;     // "product.temporal_detail" visibility for low-latency TD refusal / backward-only
	};

	// OD:793 / TD-T12: whether TD products may be produced under the given LatencyMode.
	// Competitive ALWAYS returns false (zero TD products, visibly); Games returns tdEnabled && tdGamesMode (default off);
	// Standard and AvrSafe return tdEnabled.
	inline bool ShouldProduceTdProducts(
		bool tdEnabled,
		VpSkeleton::Admission::LatencyMode mode,
		bool tdGamesMode = false)
	{
		if (!tdEnabled)
			return false;
		if (mode == VpSkeleton::Admission::LatencyMode::Competitive)
			return false;
		if (mode == VpSkeleton::Admission::LatencyMode::Games)
			return tdGamesMode;
		return true;
	}

	inline QueuePriorityDecision EvaluateQueuePriority(
		const QueuePriorityInput& in,
		StandInRegistry* standIns = nullptr)
	{
		QueuePriorityDecision d;
		d.tdLatencyFallback = FallbackCatalog::Released("product.temporal_detail");
		if (!std::isfinite(in.queueBudgetMs) || in.queueBudgetMs < 0.0 ||
		    !std::isfinite(in.sourceHz) || in.sourceHz <= 0.0 ||
		    !std::isfinite(in.motionLatencyMs) || in.motionLatencyMs < 0.0)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::NonFiniteClosure, "EvaluateQueuePriority invalid timing");
			d.effectiveQueueBudgetMs = 0.0;
			d.statusNote = "queue priority: invalid timing (closed to E=0)";
			return d;
		}

		// IC-2 R9 & OD:793 (Blueprint 1):
		//  - Competitive (0 queued): ZERO TD products (visibly refused even if tdEnabled / tdGamesMode), no look-ahead.
		//  - Games (1 queued): no look-ahead; TD products OPTIONAL backward-only (tdGamesMode default off).
		if (in.latencyMode == VpSkeleton::Admission::LatencyMode::Competitive)
		{
			d.effectiveQueueBudgetMs = in.queueBudgetMs;
			d.creditTrimmed = (in.renderAheadCreditRequested > 0);
			d.tdProductsAllowed = false;
			d.tdBackwardOnly = false;
			d.tdRefusedByLatencyMode = in.tdEnabled;
			if (in.tdEnabled)
			{
				d.statusNote = "queue priority: competitive mode (zero TD products, no look-ahead)";
				d.tdLatencyFallback = FallbackCatalog::Engaged(
					"product.temporal_detail",
					"competitive low latency: zero TD products (0-frame queue, motion-free)");
				if (standIns != nullptr)
				{
					standIns->Clear(StandInKind::LeadReduced);
					standIns->Engage(StandInKind::TierSteppedDown, "competitive low latency: zero TD products");
				}
			}
			else
			{
				d.statusNote = "queue priority: competitive mode (no look-ahead)";
				if (standIns != nullptr)
				{
					standIns->Clear(StandInKind::TierSteppedDown);
					standIns->Clear(StandInKind::LeadReduced);
				}
			}
			return d;
		}

		if (in.latencyMode == VpSkeleton::Admission::LatencyMode::Games)
		{
			d.effectiveQueueBudgetMs = in.queueBudgetMs;
			d.creditTrimmed = (in.renderAheadCreditRequested > 0);
			if (in.tdEnabled && in.tdGamesMode)
			{
				d.tdProductsAllowed = true;
				d.tdBackwardOnly = true;
				d.tdRefusedByLatencyMode = false;
				d.statusNote = "queue priority: games mode (TD optional backward-only, E=0, no look-ahead)";
				d.tdLatencyFallback = FallbackCatalog::Engaged(
					"product.temporal_detail",
					"games low latency: TD backward-only (no look-ahead)");
				if (standIns != nullptr)
				{
					standIns->Clear(StandInKind::TierSteppedDown);
					standIns->Engage(StandInKind::LeadReduced, "games low latency: backward-only TD (E=0)");
				}
			}
			else if (in.tdEnabled)
			{
				d.tdProductsAllowed = false;
				d.tdBackwardOnly = false;
				d.tdRefusedByLatencyMode = true;
				d.statusNote = "queue priority: games mode (TD off by default; td_games_mode=off, no look-ahead)";
				d.tdLatencyFallback = FallbackCatalog::Engaged(
					"product.temporal_detail",
					"games low latency: TD off by default (enable td_games_mode for backward-only)");
				if (standIns != nullptr)
				{
					standIns->Clear(StandInKind::LeadReduced);
					standIns->Engage(StandInKind::TierSteppedDown, "games low latency: TD off (td_games_mode=off)");
				}
			}
			else
			{
				d.tdProductsAllowed = false;
				d.tdBackwardOnly = false;
				d.tdRefusedByLatencyMode = false;
				d.statusNote = "queue priority: games mode (no look-ahead)";
				if (standIns != nullptr)
				{
					standIns->Clear(StandInKind::TierSteppedDown);
					standIns->Clear(StandInKind::LeadReduced);
				}
			}
			return d;
		}

		// Returning to Standard / AvrSafe clears any low-latency TD refusal / backward-only stand-ins.
		if (standIns != nullptr)
		{
			standIns->Clear(StandInKind::TierSteppedDown);
			standIns->Clear(StandInKind::LeadReduced);
		}

		// AdmissionTable.h: AVR-safe enforces a 200 ms ceiling on queue delay budget.
		const double effectiveBudgetMs = (in.latencyMode == VpSkeleton::Admission::LatencyMode::AvrSafe)
			? (std::min)(in.queueBudgetMs, kAvrSafeQueueCeilingMs)
			: in.queueBudgetMs;
		d.effectiveQueueBudgetMs = effectiveBudgetMs;

		int queued = in.queuedAheadFrames;
		if (queued < 0)
		{
			const double periodMs = 1000.0 / in.sourceHz;
			const double availMs = (std::max)(0.0, effectiveBudgetMs - in.motionLatencyMs);
			const double rawFrames = std::floor(availMs / periodMs);
			const double clampedFrames = (std::max)(0.0, (std::min)(kMaxDerivedQueuedFrames, rawFrames));
			queued = static_cast<int>(clampedFrames);
		}
		if (queued < 0)
			queued = 0;
		d.totalQueuedAhead = queued;

		const int ceiling = static_cast<int>(VpSkeleton::kAheadCeiling);
		const int reqCredit = in.renderAheadCreditRequested > 0 ? in.renderAheadCreditRequested : 0;

		if (!in.tdEnabled)
		{
			d.tdLookAheadFloor = 0;
			d.tdWinsOverCredit = false;
			d.tdProductsAllowed = false;
			d.tdBackwardOnly = false;
			d.tdRefusedByLatencyMode = false;
			d.renderAheadCreditGranted = (std::min)(reqCredit, queued);
			d.creditTrimmed = d.renderAheadCreditGranted < reqCredit;
			d.usableLeadE = 0;
			d.statusNote = "queue priority: TD off (render-ahead credit granted=" +
				std::to_string(d.renderAheadCreditGranted) + ")";
			return d;
		}

		d.tdProductsAllowed = true;
		d.tdBackwardOnly = false;
		d.tdRefusedByLatencyMode = false;

		// Owner Q6b: When TD is enabled, TD's look-ahead floor (LaneAhead::kDepthMin = 2) strictly outranks
		// render-ahead credit. Render-ahead credit may only take frames strictly above TD's floor.
		const int tdFloor = VpMotion::LaneAhead::kDepthMin;
		d.tdLookAheadFloor = tdFloor;
		d.tdWinsOverCredit = true;

		const int spareAfterTdFloor = (std::max)(0, queued - tdFloor);
		d.renderAheadCreditGranted = (std::min)(reqCredit, spareAfterTdFloor);
		d.creditTrimmed = d.renderAheadCreditGranted < reqCredit;

		const int remainingForTd = queued - d.renderAheadCreditGranted;
		d.usableLeadE = (std::max)(0, (std::min)(ceiling, remainingForTd));

		d.statusNote = "queue priority: TD floor " + std::to_string(tdFloor) +
			" wins over credit (E=" + std::to_string(d.usableLeadE) +
			", credit=" + std::to_string(d.renderAheadCreditGranted) + "/" + std::to_string(reqCredit) + ")";
		return d;
	}

	// ---- 3. Lead E Ladder (0..VpSkeleton::kAheadCeiling) ----

	struct LeadLadderState
	{
		int usableLeadE = 0;               // Clamped to [0, VpSkeleton::kAheadCeiling]
		bool nextPeak = false;             // Future peak reference y_2 available
		bool p15Lead2 = false;             // Full P15 lead-2 detector (false => P15c causal provisional)
		bool anchorPreShow = false;        // Anchor repair pre-show available
		bool anchorPreShowNarrow = false;  // Narrow pre-show margin at E == 3
		bool reduced = false;              // True whenever E < LaneAhead::kDepthTarget (4)
		std::string statusNote;
	};

	inline LeadLadderState EvaluateLeadLadder(int rawLeadE, StandInRegistry* standIns = nullptr)
	{
		const int ceiling = static_cast<int>(VpSkeleton::kAheadCeiling);
		const int target = VpMotion::LaneAhead::kDepthTarget; // 4
		const int e = (std::max)(0, (std::min)(ceiling, rawLeadE));

		LeadLadderState st;
		st.usableLeadE = e;
		if (e >= target)
		{
			st.nextPeak = true;
			st.p15Lead2 = true;
			st.anchorPreShow = true;
			st.anchorPreShowNarrow = false;
			st.reduced = false;
			st.statusNote = "E=" + std::to_string(e) + "/" + std::to_string(target) + ": full look-ahead";
		}
		else if (e == 3)
		{
			st.nextPeak = true;
			st.p15Lead2 = true;
			st.anchorPreShow = true;
			st.anchorPreShowNarrow = true;
			st.reduced = true;
			st.statusNote = "E=3/4: narrow anchor pre-show";
		}
		else if (e == 2)
		{
			// Central 4K24 250 ms operating point (Owner Q6a).
			st.nextPeak = true;
			st.p15Lead2 = true;
			st.anchorPreShow = false;
			st.anchorPreShowNarrow = false;
			st.reduced = true;
			st.statusNote = "E=2/4: two-sided peaks + P15 lead-2, no anchor pre-show";
		}
		else if (e == 1)
		{
			st.nextPeak = true;
			st.p15Lead2 = false;   // P15c causal provisional
			st.anchorPreShow = false;
			st.anchorPreShowNarrow = false;
			st.reduced = true;
			st.statusNote = "E=1/4: next peak only (P15c provisional)";
		}
		else
		{
			st.nextPeak = false;   // One-sided causal
			st.p15Lead2 = false;
			st.anchorPreShow = false;
			st.anchorPreShowNarrow = false;
			st.reduced = true;
			st.statusNote = "E=0/4: one-sided causal";
		}

		if (standIns != nullptr)
		{
			if (st.reduced)
				standIns->Engage(StandInKind::LeadReduced, st.statusNote.c_str());
			else
				standIns->Clear(StandInKind::LeadReduced);
		}
		return st;
	}

	// ---- 4. Step-Down Tier Ladder & Owner Q7b Overload Order ----

	enum class TdTier : uint8_t
	{
		OffBudget = 0,
		LocalPeaksOnly = 1,
		ReducedAnchor = 2,
		Full = 3
	};

	inline const char* TdTierName(TdTier t)
	{
		switch (t)
		{
		case TdTier::OffBudget: return "off (budget)";
		case TdTier::LocalPeaksOnly: return "local peaks only (tier 1)";
		case TdTier::ReducedAnchor: return "reduced anchor (tier 2)";
		case TdTier::Full: return "full (tier 3)";
		}
		return "unknown";
	}

	struct TierSpec
	{
		TdTier tier = TdTier::Full;
		int momentPoolRadiusCells = 1;
		bool enableLongAnchor = true;
		bool enableCarryForward = true;
		bool enableAnchoredCarry = true;
		bool preferChromaReuseLuma = false;  // UPG-MED-3: ReducedAnchor may reuse luma weights on chroma for GPU headroom
		bool enableChroma = true;
		bool realTimeLmOnly = false;        // SC-11: L+M only in LocalPeaksOnly (skips H-band & Layer-4 guard passes)
		bool preferBilinearWarp = false;    // SC-09: hardware bilinear warp in LocalPeaksOnly (1 tap vs 16 bicubic)
		bool tdActive = true;
		bool preservesCellIntegrity = true;  // Invariant: STRICT/CELL integrity preserved at EVERY tier
		bool usesL3ClampForBudget = false;   // Invariant: NEVER uses L3 clamp to save GPU budget (Owner 2026-11-11 11:15)
	};

	inline TierSpec SpecForTier(TdTier tier)
	{
		TierSpec s;
		s.tier = tier;
		s.preservesCellIntegrity = true;
		s.usesL3ClampForBudget = false;
		switch (tier)
		{
		case TdTier::Full:
			s.momentPoolRadiusCells = 1; // 3x3 cells
			s.enableLongAnchor = true;
			s.enableCarryForward = true;
			s.enableAnchoredCarry = true;
			s.preferChromaReuseLuma = false;
			s.enableChroma = true;
			s.realTimeLmOnly = false;
			s.preferBilinearWarp = false;
			s.tdActive = true;
			break;
		case TdTier::ReducedAnchor:
			s.momentPoolRadiusCells = 1; // 3x3 cells
			s.enableLongAnchor = false;  // Drops long-reach I-anchor first
			s.enableCarryForward = true;
			s.enableAnchoredCarry = false;
			s.preferChromaReuseLuma = true;
			s.enableChroma = true;
			s.realTimeLmOnly = false;
			s.preferBilinearWarp = false;
			s.tdActive = true;
			break;
		case TdTier::LocalPeaksOnly:
			s.momentPoolRadiusCells = 0; // 1x1 cell
			s.enableLongAnchor = false;
			s.enableCarryForward = false;
			s.enableAnchoredCarry = false;
			s.preferChromaReuseLuma = true;
			s.enableChroma = false;      // Luma-only local peaks (0 chroma passes)
			s.realTimeLmOnly = false;    // B7: keep H-band + Layer-4 guard until owner approves measured RTX 3050 Ti numbers
			s.preferBilinearWarp = true; // SC-09: 1-tap hardware bilinear warp vs 16-tap bicubic
			s.tdActive = true;
			break;
		case TdTier::OffBudget:
			s.momentPoolRadiusCells = 0;
			s.enableLongAnchor = false;
			s.enableCarryForward = false;
			s.enableAnchoredCarry = false;
			s.preferChromaReuseLuma = true;
			s.enableChroma = false;
			s.realTimeLmOnly = false;
			s.preferBilinearWarp = false;
			s.tdActive = false;
			break;
		}
		return s;
	}

	// Derived relative GPU frame-cost ratio per TD tier directly from SpecForTier work units (Rule 1: zero magic numbers):
	//   - Active luma ref streams: 1 base local-peak + 1 carry/forward + 1 anchor (3 Full, 2 ReducedAnchor, 1 LocalPeaksOnly)
	//   - Band factor: 1.0 for full L+M+H+Layer4 vs 0.75 for L+M-only (realTimeLmOnly skips H-band & Layer-4 guard)
	//   - Anchor/DPB write pass: 1.0 when enableAnchoredCarry, else 0.0
	//   - Chroma passes: 1.0 full chroma, 0.5 lean reuse-luma chroma, 0.0 luma-only (LocalPeaksOnly)
	// Normalized by Full (3*1.0 + 1.0 + 1.0 = 5.0 units): Full=1.00, ReducedAnchor=0.50, LocalPeaksOnly=0.20, OffBudget=0.00.
	inline double EstimatedTierGpuCostRatio(TdTier tier) noexcept
	{
		const TierSpec s = SpecForTier(tier);
		if (!s.tdActive)
			return 0.0;
		const double lumaRefs = 1.0
			+ (s.enableCarryForward ? 1.0 : 0.0)
			+ ((s.enableLongAnchor || s.enableAnchoredCarry) ? 1.0 : 0.0);
		const double lumaBandFactor = s.realTimeLmOnly ? 0.75 : 1.0;
		const double anchorWrite = s.enableAnchoredCarry ? 1.0 : 0.0;
		const double chromaUnits = s.enableChroma ? (s.preferChromaReuseLuma ? 0.5 : 1.0) : 0.0;
		constexpr double kFullUnits = 5.0;
		return (lumaRefs * lumaBandFactor + anchorWrite + chromaUnits) / kFullUnits;
	}

	// Applies tier cleanly to Config as min(preset, tier) so Full tier NEVER overrides RealTime shortcuts SC-01/SC-02,
	// while strictly preserving STRICT/CELL residual integrity and NEVER enabling L3 for budget.
	inline TierSpec ApplyTierToConfig(Config& cfg, TdTier tier, StandInRegistry* standIns = nullptr)
	{
		const TierSpec spec = SpecForTier(tier);
		cfg.momentPoolRadiusCells = (std::max)(0, (std::min)(cfg.momentPoolRadiusCells, spec.momentPoolRadiusCells));
		cfg.enableLongAnchor = cfg.enableLongAnchor && spec.enableLongAnchor;
		cfg.enableCarryForward = cfg.enableCarryForward && spec.enableCarryForward;
		cfg.enableAnchoredCarry = cfg.enableAnchoredCarry && spec.enableAnchoredCarry;
		cfg.enableDpbDetailBankV2 = cfg.enableDpbDetailBankV2 && spec.enableAnchoredCarry;
		cfg.chromaReuseLumaWeights = cfg.chromaReuseLumaWeights || spec.preferChromaReuseLuma;
		cfg.realTimeLmOnly = cfg.realTimeLmOnly || spec.realTimeLmOnly;
		cfg.enableBilinearHardwareWarp = cfg.enableBilinearHardwareWarp || spec.preferBilinearWarp;
		// ResidualMode (STRICT vs CELL) is NEVER weakened or substituted with L3 clamp under GPU budget pressure.
		if (!spec.tdActive)
			cfg.mode = Mode::Off;

		if (standIns != nullptr)
		{
			if (tier != TdTier::Full)
				standIns->Engage(StandInKind::TierSteppedDown, TdTierName(tier));
			else
				standIns->Clear(StandInKind::TierSteppedDown);
		}
		return spec;
	}

	// Configure-time initial tier selection handling Owner Q8b (laptop native 4K -> ReducedAnchor visibly)
	// and measured slice headroom vs tdMinMs / tdWantMs (the AdmissionFacts fields; Admit removed, owner Q1 2026-12-05).
	inline TdTier SelectInitialTier(
		int width,
		int height,
		double sliceMs,
		double tdMinMs,
		double tdWantMs,
		bool isLaptopBudget,
		StandInRegistry* standIns = nullptr)
	{
		if (width <= 0 || height <= 0 ||
		    !std::isfinite(sliceMs) || !std::isfinite(tdMinMs) || !std::isfinite(tdWantMs) ||
		    sliceMs < 0.0 || tdMinMs < 0.0 || tdWantMs < 0.0)
		{
			if (standIns != nullptr)
			{
				standIns->Engage(StandInKind::NonFiniteClosure, "SelectInitialTier invalid arguments");
				standIns->Engage(StandInKind::TierSteppedDown, "invalid budget/geometry -> off");
			}
			return TdTier::OffBudget;
		}

		TdTier tier = TdTier::Full;
		const char* reason = nullptr;
		// Guard inverted caller bounds (tdMinMs > tdWantMs) so tier thresholds stay monotonic.
		const double effWantMs = (tdWantMs > 0.0 && tdMinMs > tdWantMs) ? tdMinMs : tdWantMs;

		if (sliceMs <= 0.0)
		{
			tier = TdTier::OffBudget;
			reason = "zero TD slice budget";
		}
		else if (tdMinMs > 0.0 && sliceMs < tdMinMs)
		{
			// Mirrors the removed AdmissionTable.h Admit (owner Q1 2026-12-05) rule (tdReduced = sliceMs < tdMinMs): step down to LocalPeaksOnly visibly.
			tier = TdTier::LocalPeaksOnly;
			reason = "slice < tdMinMs (AdmissionTable tdReduced) -> local peaks only";
		}
		else if (width >= kUhd4kWidthPx && isLaptopBudget)
		{
			// Owner Q8b: laptop native 4K runs reduced tier visibly.
			tier = TdTier::ReducedAnchor;
			reason = "laptop native 4K -> reduced anchor tier";
		}
		else if (effWantMs > 0.0 && sliceMs < effWantMs)
		{
			tier = TdTier::ReducedAnchor;
			reason = "slice < tdWantMs -> reduced anchor tier";
		}

		if (standIns != nullptr)
		{
			if (tier != TdTier::Full)
				standIns->Engage(StandInKind::TierSteppedDown, reason);
			else
				standIns->Clear(StandInKind::TierSteppedDown);
		}
		return tier;
	}

	// Blueprint 1 (OD:793 / TD-T12): latency-mode-aware initial tier selection.
	//  - Competitive: ALWAYS TdTier::OffBudget (zero TD products, visibly refused).
	//  - Games (tdGamesMode == false): TdTier::OffBudget (optional TD off by default, visibly refused).
	//  - Games (tdGamesMode == true): backward-only cap at TdTier::LocalPeaksOnly (no look-ahead / long anchor).
	//  - Standard / AvrSafe: delegates to SelectInitialTier unchanged.
	inline TdTier SelectInitialTierForLatencyMode(
		int width,
		int height,
		double sliceMs,
		double tdMinMs,
		double tdWantMs,
		bool isLaptopBudget,
		VpSkeleton::Admission::LatencyMode mode,
		bool tdGamesMode = false,
		StandInRegistry* standIns = nullptr)
	{
		if (mode == VpSkeleton::Admission::LatencyMode::Competitive)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::TierSteppedDown, "competitive low latency: zero TD products");
			return TdTier::OffBudget;
		}
		if (mode == VpSkeleton::Admission::LatencyMode::Games)
		{
			if (!tdGamesMode)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::TierSteppedDown, "games low latency: TD off by default (td_games_mode=off)");
				return TdTier::OffBudget;
			}
			const TdTier base = SelectInitialTier(width, height, sliceMs, tdMinMs, tdWantMs, isLaptopBudget, standIns);
			if (base == TdTier::OffBudget)
				return TdTier::OffBudget;
			if (standIns != nullptr)
				standIns->Engage(StandInKind::TierSteppedDown, "games low latency: backward-only TD (local peaks only)");
			return TdTier::LocalPeaksOnly;
		}
		return SelectInitialTier(width, height, sliceMs, tdMinMs, tdWantMs, isLaptopBudget, standIns);
	}

	// Runtime overload tier controller wrapping VpSkeleton::OverloadArbiter (core/OverloadOrder.h).
	// Enforces exact Owner Q7b order: None -> FillOff -> TdStepDown (3->2->1->0) -> ExtrasStepDown -> CoreDeferred -> FeatureOff.
	class TdV2TierController
	{
	public:
		explicit TdV2TierController(TdTier baseTier = TdTier::Full)
			: baseTier_(baseTier), currentTier_(baseTier)
		{
		}

		TdV2TierController(const TdV2TierController&) = delete;
		TdV2TierController& operator=(const TdV2TierController&) = delete;

		void SetBaseTier(TdTier baseTier)
		{
			baseTier_ = baseTier;
			if (static_cast<uint8_t>(currentTier_) > static_cast<uint8_t>(baseTier_))
				currentTier_ = baseTier_;
		}

		void SetOptionalFills(const char* const* names, size_t count)
		{
			arbiter_.SetOptionalFills(names, count);
		}

		void Reset()
		{
			arbiter_.Reset();
			currentTier_ = baseTier_;
		}

		TdTier Step(
			double nowMs,
			const VpSkeleton::SlotBudget& budget,
			bool extrasActive,
			StandInRegistry* standIns = nullptr)
		{
			const uint8_t fullVal = static_cast<uint8_t>(baseTier_);
			const VpSkeleton::OverloadState st = arbiter_.Step(nowMs, budget, extrasActive, fullVal);
			const uint8_t minActiveTier = (fullVal > 0u) ? static_cast<uint8_t>(TdTier::LocalPeaksOnly) : 0u;
			const uint8_t nextVal = (std::max<uint8_t>)(minActiveTier, (std::min<uint8_t>)(st.tdTier, fullVal));
			currentTier_ = static_cast<TdTier>(nextVal);

			if (standIns != nullptr)
			{
				if (currentTier_ != TdTier::Full)
				{
					const char* detail = (st.step == VpSkeleton::OverloadStep::None)
						? "base tier reduced (budget/4K laptop)"
						: (st.line ? st.line : TdTierName(currentTier_));
					standIns->Engage(StandInKind::TierSteppedDown, detail);
				}
				else
				{
					standIns->Clear(StandInKind::TierSteppedDown);
				}
			}
			return currentTier_;
		}

		void NoteCoreDeferred(uint32_t n) { arbiter_.NoteCoreDeferred(n); }

		TdTier BaseTier() const { return baseTier_; }
		TdTier CurrentTier() const { return currentTier_; }
		bool ExtrasAllowed() const { return VpSkeleton::ExtrasAllowed(arbiter_.State()); }
		bool FillAllowed() const { return VpSkeleton::FillAllowed(arbiter_.State()); }
		const VpSkeleton::OverloadState& OverloadState() const { return arbiter_.State(); }
		unsigned long long StepsDown() const { return arbiter_.StepsDown(); }
		unsigned long long StepsUp() const { return arbiter_.StepsUp(); }
		unsigned long long DeferredTotal() const { return arbiter_.DeferredTotal(); }

		FallbackCatalog::Decision FallbackDecision() const
		{
			const VpSkeleton::OverloadState& st = arbiter_.State();
			if (st.step == VpSkeleton::OverloadStep::None && currentTier_ == TdTier::Full)
				return FallbackCatalog::Released("product.temporal_detail");
			std::string why = (st.step == VpSkeleton::OverloadStep::None)
				? std::string("base tier reduced (budget/4K laptop)")
				: (st.line ? std::string(st.line) : std::string("overload"));
			why += "; tier=";
			why += TdTierName(currentTier_);
			return FallbackCatalog::Engaged("product.temporal_detail", why);
		}

	private:
		VpSkeleton::OverloadArbiter arbiter_;
		TdTier baseTier_ = TdTier::Full;
		TdTier currentTier_ = TdTier::Full;
	};

	// ---- 5. Owner Q7a Late-Frame Carry Controller (2-frame cap -> passthrough, NEVER L3 clamp) ----

	// Optional active-bounds & residual context for late-frame carry (Q7a: checked against current frame's
	// active STRICT/CELL or pixel-domain bounds AND residual consistency).
	struct LateCarryContext
	{
		bool transformIdentified8x8 = false;
		ResidualMode residualMode = ResidualMode::Cell;
		double stepDelta = 0.0;                    // Codec quantization step Delta (used when transformIdentified8x8 == true)
		double deadZonePhi = kDeadZonePhiInter;    // Dead-zone offset phi in (0, 1)
		int sourceBits = 10;                       // Source bit depth for pixel code-range POCS
		int cellProjIterations = 2;                // <= 2 POCS steps
		double pixelBoundKappa = kPixelBoundKappaDefault; // TD-U3 (Owner D3): statistical bound kappa in [1.0, 3.0]
		const TdV2Plane* codecModelPb = nullptr;   // Field B P_B prediction (absent -> visible statistical bound fallback)
		const TdV2Plane* referenceClean = nullptr; // Optional aligned reference clean plane for residual consistency only (NEVER fake P_B)
	};

	struct LateCarryDecision
	{
		bool carried = false;
		bool expired = false;
		bool usesL3Clamp = false;               // Invariant: ALWAYS false (Owner Q7a)
		bool usedTransformProjection = false;   // True when 8x8 DCT STRICT/CELL projection ran on carried delta
		int lateStreak = 0;
		double decayScale = 0.0;                // 2/3 on frame 1, 1/3 on frame 2, 0.0 when expired
		size_t residualRejectedPixels = 0;      // Pixels where carried delta disagreed with current frame residual
		TdV2Plane delta;                        // Carried & cell-bounded delta (zero plane when expired)
		std::string statusText;
		FallbackCatalog::Decision fallback;     // "product.temporal_detail"
	};

	class TdV2LateCarryController
	{
	public:
		void OnOnTimeFrame(
			const TdV2Plane& delta,
			StandInRegistry* standIns = nullptr,
			const TdV2Plane* onTimeClean = nullptr,
			const ActiveRect& onTimeActive = ActiveRect{})
		{
			prevDelta_ = delta;
			hasPrevDelta_ = !delta.Empty();
			const bool armActive = hasPrevDelta_ && !onTimeActive.Empty();
			const ActiveRect effAr = armActive ? onTimeActive.ClampedTo(delta.w, delta.h) : ActiveRect{};
			hasPrevActive_ = armActive && !effAr.Empty();
			prevActive_ = hasPrevActive_ ? effAr : ActiveRect{};
			if (hasPrevActive_)
			{
				for (int y = 0; y < prevDelta_.h; ++y)
				{
					const bool yIn = (y >= prevActive_.y0 && y < prevActive_.y1);
					for (int x = 0; x < prevDelta_.w; ++x)
					{
						if (!yIn || x < prevActive_.x0 || x >= prevActive_.x1)
							prevDelta_.at(x, y) = 0.0;
					}
				}
			}
			if (onTimeClean != nullptr && !onTimeClean->Empty() &&
			    onTimeClean->w == delta.w && onTimeClean->h == delta.h)
			{
				prevClean_ = *onTimeClean;
				prevCleanValid_.assign(static_cast<size_t>(onTimeClean->w) * static_cast<size_t>(onTimeClean->h), 1u);
				if (hasPrevActive_)
				{
					for (int y = 0; y < prevClean_.h; ++y)
					{
						const bool yIn = (y >= prevActive_.y0 && y < prevActive_.y1);
						for (int x = 0; x < prevClean_.w; ++x)
						{
							if (!yIn || x < prevActive_.x0 || x >= prevActive_.x1)
								prevCleanValid_[static_cast<size_t>(y) * static_cast<size_t>(prevClean_.w) + static_cast<size_t>(x)] = 0u;
						}
					}
				}
				hasPrevClean_ = true;
			}
			else
			{
				prevClean_ = TdV2Plane{};
				prevCleanValid_.clear();
				hasPrevClean_ = false;
			}
			lateStreak_ = 0;
			expired_ = false;
			if (standIns != nullptr)
			{
				standIns->Clear(StandInKind::LateCarryActive);
				standIns->Clear(StandInKind::LateCarryExpired);
			}
		}

		// Scene cut / geometry change / reset: clears stored delta & clean reference so TD NEVER carries across cuts.
		void OnCutOrReset(StandInRegistry* standIns = nullptr)
		{
			prevDelta_ = TdV2Plane{};
			hasPrevDelta_ = false;
			hasPrevActive_ = false;
			prevActive_ = ActiveRect{};
			prevClean_ = TdV2Plane{};
			prevCleanValid_.clear();
			hasPrevClean_ = false;
			lateStreak_ = 0;
			expired_ = false;
			if (standIns != nullptr)
			{
				standIns->Clear(StandInKind::LateCarryActive);
				standIns->Clear(StandInKind::LateCarryExpired);
			}
		}

		int LateStreak() const { return lateStreak_; }
		bool HasStoredDelta() const { return hasPrevDelta_; }
		bool IsExpiredLatched() const { return expired_; }

		LateCarryDecision OnLateFrame(
			const TdV2Plane& curClean,
			const ActiveRect& active,
			const CellMotionField* carryMotion,
			double stepTotalVar,
			int cellsW,
			int cellsH,
			int cellPx,
			StandInRegistry* standIns = nullptr,
			const LateCarryContext* ctx = nullptr)
		{
			LateCarryDecision dec;
			dec.usesL3Clamp = false;
			if (!curClean.Empty())
				dec.delta = TdV2Plane(curClean.w, curClean.h, 0.0);

			auto makeExpired = [&](const char* detail) -> LateCarryDecision
			{
				expired_ = true;
				prevCleanValid_.clear();
				dec.carried = false;
				dec.expired = true;
				dec.usesL3Clamp = false;
				dec.lateStreak = lateStreak_;
				dec.decayScale = 0.0;
				dec.statusText = MetaOf(StandInKind::LateCarryExpired).statusText;
				dec.fallback = FallbackCatalog::Engaged("product.temporal_detail", dec.statusText);
				if (standIns != nullptr)
				{
					standIns->Clear(StandInKind::LateCarryActive);
					standIns->Engage(StandInKind::LateCarryExpired, detail);
				}
				return dec;
			};

			if (curClean.Empty() || !std::isfinite(stepTotalVar) || stepTotalVar < 0.0)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2LateCarryController invalid frame or stepTotalVar");
				++lateStreak_;
				return makeExpired("invalid frame or stepTotalVar");
			}

			// Validate STRICT/CELL context upfront when transform-identified projection is requested.
			const bool useTransform8x8 = (ctx != nullptr && ctx->transformIdentified8x8);
			if (useTransform8x8)
			{
				const bool ctxNonFinite = !std::isfinite(ctx->stepDelta) || !std::isfinite(ctx->deadZonePhi);
				if (ctxNonFinite || ctx->stepDelta <= 0.0 || ctx->deadZonePhi <= 0.0 || ctx->deadZonePhi >= 1.0 ||
				    !(PeakCodeForBits(ctx->sourceBits) > 0.0))
				{
					if (standIns != nullptr)
					{
						if (ctxNonFinite)
							standIns->Engage(StandInKind::NonFiniteClosure, "TdV2LateCarryController non-finite STRICT/CELL context");
						standIns->Engage(StandInKind::A2StatsInvalid, "TdV2LateCarryController invalid STRICT/CELL stepDelta/phi");
					}
					++lateStreak_;
					return makeExpired("invalid STRICT/CELL context");
				}
			}

			// Once any late frame expires (null motion, empty active rect, geometry mismatch, or cap reached),
			// stay expired until OnOnTimeFrame or OnCutOrReset resets the latch.
			if (expired_)
			{
				++lateStreak_;
				return makeExpired("late carry latched expired (awaiting on-time frame)");
			}

			if (!hasPrevDelta_)
			{
				++lateStreak_;
				return makeExpired("no stored delta (cut/reset)");
			}

			if (prevDelta_.w != curClean.w || prevDelta_.h != curClean.h)
			{
				++lateStreak_;
				return makeExpired("geometry mismatch vs stored delta");
			}

			if (lateStreak_ >= kMaxLateCarryFrames)
			{
				++lateStreak_;
				return makeExpired("2-frame late carry cap reached");
			}

			if (carryMotion == nullptr || !carryMotion->IsWellFormed(cellsW, cellsH) || cellPx <= 0)
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::MotionFieldStandIn, "TdV2LateCarryController null/invalid carry motion");
				++lateStreak_;
				return makeExpired("carry motion unavailable");
			}

			const ActiveRect ar = active.ClampedTo(curClean.w, curClean.h);
			if (ar.Empty())
			{
				++lateStreak_;
				return makeExpired("empty active rect");
			}
			if (hasPrevActive_ && !(prevActive_ == ar))
			{
				++lateStreak_;
				return makeExpired("active rect changed vs stored delta");
			}

			++lateStreak_;
			// Exact linear decay over kMaxLateCarryFrames + 1 steps:
			//   late frame 1 -> 1 - 1/3 = 2/3, late frame 2 -> 1 - 2/3 = 1/3, late frame 3 -> expired (0).
			const double decay = 1.0 - static_cast<double>(lateStreak_) / static_cast<double>(kMaxLateCarryFrames + 1);

			TdV2Plane zeroFallback(curClean.w, curClean.h, 0.0);
			TdV2Plane warpedDelta;
			std::vector<uint8_t> validMask;
			WarpCleanReference(
				prevDelta_, zeroFallback, ar,
				carryMotion->vx, carryMotion->vy,
				cellsW, cellsH, cellPx,
				warpedDelta, validMask, standIns, &carryMotion->valid);

			// Prepare aligned clean reference guide for residual consistency check (Q7a):
			// prefer explicit ctx->referenceClean if supplied, else warp stored on-time prevClean_.
			const TdV2Plane* refGuide = nullptr;
			TdV2Plane warpedPrevClean;
			std::vector<uint8_t> prevCleanValidMask;
			const bool hasExplicitRef = (ctx != nullptr && ctx->referenceClean != nullptr &&
			                             !ctx->referenceClean->Empty() &&
			                             ctx->referenceClean->w == curClean.w && ctx->referenceClean->h == curClean.h);
			if (hasExplicitRef)
			{
				refGuide = ctx->referenceClean;
				prevClean_ = *ctx->referenceClean;
				prevCleanValid_.assign(
					static_cast<size_t>(curClean.w) * static_cast<size_t>(curClean.h),
					static_cast<uint8_t>(1u));
				hasPrevClean_ = true;
			}
			else if (hasPrevClean_ && prevClean_.w == curClean.w && prevClean_.h == curClean.h)
			{
				WarpCleanReference(
					prevClean_, curClean, ar,
					carryMotion->vx, carryMotion->vy,
					cellsW, cellsH, cellPx,
					warpedPrevClean, prevCleanValidMask, nullptr, &carryMotion->valid);

				// Propagate prior-hop invalidity across the 4x4 bicubic sampling footprint so
				// late frame 2 never samples OOB/invalid-motion fallback pixels from late frame 1.
				const size_t expectedPixels = static_cast<size_t>(curClean.w) * static_cast<size_t>(curClean.h);
				if (prevCleanValid_.size() == expectedPixels)
				{
					for (int y = ar.y0; y < ar.y1; ++y)
					{
						const int cy = (std::min)(cellsH - 1, y / cellPx);
						for (int x = ar.x0; x < ar.x1; ++x)
						{
							const size_t pIdx = static_cast<size_t>(y) * static_cast<size_t>(curClean.w) + static_cast<size_t>(x);
							if (prevCleanValidMask[pIdx] == 0u)
								continue;
							const int cx = (std::min)(cellsW - 1, x / cellPx);
							const size_t cIdx = static_cast<size_t>(cy) * static_cast<size_t>(cellsW) + static_cast<size_t>(cx);
							const double vx = carryMotion->vx[cIdx];
							const double vy = carryMotion->vy[cIdx];
							if (!std::isfinite(vx) || !std::isfinite(vy))
							{
								prevCleanValidMask[pIdx] = 0u;
								warpedPrevClean.at(x, y) = curClean.at(x, y);
								continue;
							}
							const double sx = static_cast<double>(x) + vx;
							const double sy = static_cast<double>(y) + vy;
							const int ix0 = static_cast<int>(std::floor(sx)) - 1;
							const int iy0 = static_cast<int>(std::floor(sy)) - 1;
							bool anyInvalidTap = false;
							for (int ty = iy0; ty <= iy0 + 3 && !anyInvalidTap; ++ty)
							{
								const int clampedY = (std::max)(ar.y0, (std::min)(ar.y1 - 1, ty));
								for (int tx = ix0; tx <= ix0 + 3; ++tx)
								{
									const int clampedX = (std::max)(ar.x0, (std::min)(ar.x1 - 1, tx));
									const size_t tapIdx = static_cast<size_t>(clampedY) * static_cast<size_t>(curClean.w) +
									                      static_cast<size_t>(clampedX);
									if (prevCleanValid_[tapIdx] == 0u)
									{
										anyInvalidTap = true;
										break;
									}
								}
							}
							if (anyInvalidTap)
							{
								prevCleanValidMask[pIdx] = 0u;
								warpedPrevClean.at(x, y) = curClean.at(x, y);
							}
						}
					}
				}

				refGuide = &warpedPrevClean;
				prevClean_ = warpedPrevClean;
				prevCleanValid_ = prevCleanValidMask;
			}

			const int bxStart = ((ar.x0 + 7) / 8) * 8;
			const int byStart = ((ar.y0 + 7) / 8) * 8;
			const int bxEnd = (ar.x1 / 8) * 8;
			const int byEnd = (ar.y1 / 8) * 8;
			const bool hasInterior8x8 = useTransform8x8 && (bxStart < bxEnd) && (byStart < byEnd);

			const bool hasValidPb = (ctx != nullptr && ctx->codecModelPb != nullptr &&
			                         !ctx->codecModelPb->Empty() &&
			                         ctx->codecModelPb->w == curClean.w && ctx->codecModelPb->h == curClean.h);

			// TD-U3 / H-1 / UPG-HIGH-3: Only project 8x8 DCT STRICT/CELL when real encoder prediction codecModelPb is supplied!
			// NEVER substitute warped *refGuide as fake P_B; absent P_B visibly falls back to statistical kappa * sqrt(U) bound.
			const double effKappa = (ctx != nullptr) ? ClampPixelBoundKappa(ctx->pixelBoundKappa) : kPixelBoundKappaDefault;
			const bool canRunTransform8x8 = hasInterior8x8 && hasValidPb;
			if (hasInterior8x8 && !hasValidPb && standIns != nullptr)
			{
				standIns->Engage(StandInKind::CodecModelPbStandIn,
					ctx->codecModelPb == nullptr
						? "TdV2LateCarryController Field B P_B absent; using statistical pixel bound"
						: "TdV2LateCarryController codecModelPb dimension mismatch; using statistical pixel bound");
			}
			const int numBlocksX = canRunTransform8x8 ? ((bxEnd - bxStart) / 8) : 0;
			const int numBlocksY = canRunTransform8x8 ? ((byEnd - byStart) / 8) : 0;
			std::vector<uint8_t> blockProjectable(
				static_cast<size_t>(numBlocksX) * static_cast<size_t>(numBlocksY), 0u);
			bool anyProjectableBlock = false;
			if (canRunTransform8x8)
			{
				for (int by = byStart; by < byEnd; by += 8)
				{
					const int bRow = (by - byStart) / 8;
					for (int bx = bxStart; bx < bxEnd; bx += 8)
					{
						const int bCol = (bx - bxStart) / 8;
						blockProjectable[static_cast<size_t>(bRow) * static_cast<size_t>(numBlocksX) +
						                 static_cast<size_t>(bCol)] = 1u;
						anyProjectableBlock = true;
					}
				}
			}

			auto canProjectBlock = [&](int bx, int by) -> bool
			{
				if (!canRunTransform8x8 || bx < bxStart || bx + 8 > bxEnd || by < byStart || by + 8 > byEnd)
					return false;
				const int bCol = (bx - bxStart) / 8;
				const int bRow = (by - byStart) / 8;
				return blockProjectable[static_cast<size_t>(bRow) * static_cast<size_t>(numBlocksX) +
				                        static_cast<size_t>(bCol)] != 0u;
			};

			// Keep an un-decayed 1-hop warped delta so late frame 2 can advance accurately by another 1-hop carryMotion.
			TdV2Plane nextPrevDelta(curClean.w, curClean.h, 0.0);
			bool anyPixelBounded = false;
			bool anyNonFinitePixel = false;

			auto isMaskedPixel = [&](int x, int y) -> bool
			{
				const int cy = (std::min)(cellsH - 1, y / cellPx);
				const int cx = (std::min)(cellsW - 1, x / cellPx);
				const size_t cIdx = static_cast<size_t>(cy) * static_cast<size_t>(cellsW) + static_cast<size_t>(cx);
				const size_t pIdx = static_cast<size_t>(y) * static_cast<size_t>(curClean.w) + static_cast<size_t>(x);
				return validMask[pIdx] == 0u ||
				       carryMotion->valid[cIdx] == 0u ||
				       carryMotion->cls[cIdx] == RegionMotionClass::Overlay ||
				       carryMotion->cls[cIdx] == RegionMotionClass::DynamicTexture;
			};

			for (int y = ar.y0; y < ar.y1; ++y)
			{
				for (int x = ar.x0; x < ar.x1; ++x)
				{
					// Mask out Overlay cells, DynamicTexture cells, invalid motion cells, and out-of-bounds/non-finite warp landings.
					if (isMaskedPixel(x, y))
					{
						dec.delta.at(x, y) = 0.0;
						continue;
					}

					const double curVal = curClean.at(x, y);
					const double wDelta = warpedDelta.at(x, y);
					if (!std::isfinite(curVal) || !std::isfinite(wDelta))
					{
						anyNonFinitePixel = true;
						dec.delta.at(x, y) = 0.0;
						continue;
					}

					nextPrevDelta.at(x, y) = wDelta;
					double scaled = wDelta * decay;
					if (scaled == 0.0)
					{
						dec.delta.at(x, y) = 0.0;
						continue;
					}

					// Residual consistency check (Q7a: "checked against current frame's bounds & residual"):
					// reject carried delta that opposes the current frame's residual direction relative to the aligned
					// reference, clamp to convex hull [cur, ref], and apply 3-sigma Huber taper on large discrepancies.
					if (refGuide != nullptr)
					{
						const size_t pIdx = static_cast<size_t>(y) * static_cast<size_t>(curClean.w) + static_cast<size_t>(x);
						const bool refValid = hasExplicitRef || (pIdx < prevCleanValidMask.size() && prevCleanValidMask[pIdx] != 0u);
						if (refValid)
						{
							const double refVal = refGuide->at(x, y);
							if (!std::isfinite(refVal))
							{
								anyNonFinitePixel = true;
								dec.delta.at(x, y) = 0.0;
								continue;
							}
							const double desiredDir = refVal - curVal;
							if (scaled * desiredDir < 0.0)
							{
								++dec.residualRejectedPixels;
								dec.delta.at(x, y) = 0.0;
								continue;
							}
							if (std::fabs(scaled) > std::fabs(desiredDir))
								scaled = desiredDir;
							if (stepTotalVar > 0.0)
								scaled *= HuberPixelTaper(curVal - refVal, stepTotalVar);
						}
					}

					const bool inFull8x8 = canRunTransform8x8 && (x >= bxStart) && (x < bxEnd) &&
					                       (y >= byStart) && (y < byEnd) &&
					                       canProjectBlock((x / 8) * 8, (y / 8) * 8);
					if (inFull8x8)
					{
						dec.delta.at(x, y) = scaled;
					}
					else
					{
						// Bound each non-zero carried pixel via current frame's quantization cell bound honoring effKappa (TD-U3).
						dec.delta.at(x, y) = ApplyTransformUnknownBound(scaled, stepTotalVar, nullptr, effKappa);
						anyPixelBounded = true;
					}
				}
			}

			// Transform-identified 8x8 DCT STRICT/CELL projection on carried delta strictly when real codecModelPb exists (Q7a & H-1).
			if (canRunTransform8x8 && anyProjectableBlock)
			{
				const TdV2Plane& predClean = *ctx->codecModelPb;
				const double peakCode = PeakCodeForBits(ctx->sourceBits);
				const int iters = (std::max)(1, (std::min)(2, ctx->cellProjIterations));
				for (int it = 0; it < iters; ++it)
				{
					for (int by = byStart; by < byEnd; by += 8)
					{
						for (int bx = bxStart; bx < bxEnd; bx += 8)
						{
							if (!canProjectBlock(bx, by))
								continue;
							bool anyNonZero = false;
							for (int j = 0; j < 8 && !anyNonZero; ++j)
								for (int i = 0; i < 8; ++i)
									if (dec.delta.at(bx + i, by + j) != 0.0) { anyNonZero = true; break; }
							if (!anyNonZero)
								continue;

							double sentRes[64] = {}, blendRes[64] = {}, projRes[64] = {};
							bool blockNonFinite = false;
							for (int j = 0; j < 8; ++j)
							{
								for (int i = 0; i < 8; ++i)
								{
									const double cVal = curClean.at(bx + i, by + j);
									const double pVal = predClean.at(bx + i, by + j);
									if (!std::isfinite(cVal) || !std::isfinite(pVal))
									{
										blockNonFinite = true;
										break;
									}
									sentRes[j * 8 + i] = cVal - pVal;
									blendRes[j * 8 + i] = (cVal + dec.delta.at(bx + i, by + j)) - pVal;
								}
								if (blockNonFinite)
									break;
							}
							if (blockNonFinite)
							{
								anyNonFinitePixel = true;
								for (int j = 0; j < 8; ++j)
									for (int i = 0; i < 8; ++i)
										dec.delta.at(bx + i, by + j) = 0.0;
								continue;
							}
							ProjectResidual8x8Dct(sentRes, blendRes, ctx->stepDelta, ctx->deadZonePhi, ctx->residualMode, projRes);
							for (int j = 0; j < 8; ++j)
							{
								for (int i = 0; i < 8; ++i)
								{
									const double cVal = curClean.at(bx + i, by + j);
									const double pVal = predClean.at(bx + i, by + j);
									dec.delta.at(bx + i, by + j) = (pVal + projRes[j * 8 + i]) - cVal;
								}
							}
						}
					}

					// Pixel-domain code range projection [0, peakCode] (2-set POCS) on projected blocks only.
					if (peakCode > 0.0)
					{
						for (int y = byStart; y < byEnd; ++y)
						{
							const int by = (y / 8) * 8;
							for (int x = bxStart; x < bxEnd; ++x)
							{
								if (!canProjectBlock((x / 8) * 8, by))
									continue;
								const double dVal = dec.delta.at(x, y);
								if (dVal == 0.0)
									continue;
								const double cVal = curClean.at(x, y);
								const double clamped = (std::max)(0.0, (std::min)(peakCode, cVal + dVal));
								dec.delta.at(x, y) = clamped - cVal;
							}
						}
					}
				}

				// Re-enforce strict 0.0 on masked cells (Overlay / DynamicTexture / invalid motion) after 8x8 DCT.
				for (int y = byStart; y < byEnd; ++y)
				{
					const int by = (y / 8) * 8;
					for (int x = bxStart; x < bxEnd; ++x)
					{
						if (canProjectBlock((x / 8) * 8, by) && isMaskedPixel(x, y))
							dec.delta.at(x, y) = 0.0;
					}
				}
				dec.usedTransformProjection = true;
			}

			// Advance stored delta to the un-decayed warped delta for a subsequent 1-hop late frame.
			prevDelta_ = std::move(nextPrevDelta);

			if (standIns != nullptr)
			{
				if (anyNonFinitePixel)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdV2LateCarryController non-finite pixel");
				if (anyPixelBounded)
					standIns->Engage(StandInKind::TransformUnknownBound);
			}

			dec.carried = true;
			dec.expired = false;
			dec.usesL3Clamp = false;
			dec.lateStreak = lateStreak_;
			dec.decayScale = decay;
			dec.statusText = MetaOf(StandInKind::LateCarryActive).statusText;
			dec.fallback = FallbackCatalog::Engaged("product.temporal_detail", dec.statusText);
			if (standIns != nullptr)
			{
				standIns->Clear(StandInKind::LateCarryExpired);
				standIns->Engage(StandInKind::LateCarryActive);
			}
			return dec;
		}

	private:
		TdV2Plane prevDelta_;
		bool hasPrevDelta_ = false;
		bool hasPrevActive_ = false;
		ActiveRect prevActive_{};
		TdV2Plane prevClean_;
		std::vector<uint8_t> prevCleanValid_;
		bool hasPrevClean_ = false;
		int lateStreak_ = 0;
		bool expired_ = false;
	};

	// ---- 5. Unified Forward-Horizon Degradation & Fallback Ladder (Owner 2026-12-09 TD Pre-Compute Contract) ----
	// Single continuous forward-horizon ladder E = target -> ... -> 1 -> 0 (backward-only) -> 2-frame late carry -> passthrough,
	// unifying spare-budget pressure (NoSpare / incomplete TdV2SliceWork) with Low-Latency / Games mode (backwardOnly).
	// Every threshold is contract-derived (Rule 1: DelayBudget::kDesignDepth, VpSkeleton::kAheadCeiling, kMaxLateCarryFrames)
	// and every degraded state is surfaced visibly via StandInRegistry + FallbackCatalog::Decision (Rule 4).
	enum class HorizonLevel : uint8_t
	{
		FullH0 = 0,         // E == targetLeadE (all forward derivatives pre-computed in spare slot)
		TrimmedH1,          // 1 <= E < targetLeadE (shortened forward horizon under spare pressure / queue ceiling)
		RenderAssistH2,     // single transient miss of farthest derivative: render path computes only that derivative, trims E by 1
		BackwardOnlyH3,     // E == 0 (causal prevPeak + carry only; unified path for heavy pressure AND Games low-latency)
		LateCarryH4,        // render budget exceeded: carries clean TD delta up to kMaxLateCarryFrames (2)
		PassthroughOff      // delta == 0 (disabled, Competitive, Games without tdGamesMode, cut during late carry, or late carry expired)
	};

	struct HorizonInput
	{
		VpSkeleton::Admission::LatencyMode latencyMode = VpSkeleton::Admission::LatencyMode::Standard;
		bool tdEnabled = true;
		bool tdGamesMode = false;
		int targetLeadE = DelayBudget::kDesignDepth;   // clamped to [0, kAheadCeiling]
		bool spareBudgetShort = false;                 // NoSpare / incomplete TdV2SliceWork slices on upcoming pair
		bool farthestDerivativeMissing = false;        // needed farthest future ref derivative not warm yet on render frame t
		bool renderHeadroomAllowsAssist = false;       // render thread has slack to compute that single missing derivative
		bool renderBudgetExceeded = false;             // even E == 0 exceeds frame budget
		bool sceneCut = false;                         // cuts expire late carry immediately to passthrough
	};

	struct HorizonDecision
	{
		HorizonLevel level = HorizonLevel::PassthroughOff;
		int activeLeadE = 0;
		bool backwardOnly = false;
		bool allowRenderAssist = false;
		bool allowLateCarry = false;
		bool passthroughZero = false;
		bool forceLowestTier = false; // Audit C S5: over budget past kMaxLateCarryFrames -> LocalPeaksOnly immediately
		int lateStreak = 0;
		FallbackCatalog::Decision fallback = FallbackCatalog::Released("product.temporal_detail");
		std::string statusNote;
	};

	// Audit C S5: combine overload arbiter tier with immediate HorizonDecision::forceLowestTier so
	// frames over budget past late carry drop to LocalPeaksOnly at once instead of waiting ~6 s at Full.
	inline TdTier ResolveEffectiveHorizonTier(TdTier arbiterTier, const HorizonDecision& horizon) noexcept
	{
		if (horizon.forceLowestTier &&
			static_cast<uint8_t>(arbiterTier) > static_cast<uint8_t>(TdTier::LocalPeaksOnly))
		{
			return TdTier::LocalPeaksOnly;
		}
		return arbiterTier;
	}

	class UnifiedHorizonLadder
	{
	public:
		// Damped recovery window: require one full design lookahead window (DelayBudget::kDesignDepth = 4) of
		// consecutive clean spare frames before stepping activeLeadE back up by +1 (Rule 1: derived, zero magic constants).
		static constexpr int kRecoveryStableFrames = DelayBudget::kDesignDepth;

		void Reset(int initialLeadE = DelayBudget::kDesignDepth)
		{
			const int maxLead = static_cast<int>(VpSkeleton::kAheadCeiling);
			activeLeadE_ = (std::max)(0, (std::min)(maxLead, initialLeadE));
			initialized_ = true;
			stableCleanFrames_ = 0;
			lateStreak_ = 0;
			renderAssistCount_ = 0;
			trimStepDowns_ = 0;
		}

		static void SyncHorizonStandIns(
			StandInRegistry* standIns,
			bool leadReduced,
			bool tierDown,
			bool lateActive,
			bool lateExpired,
			const char* note)
		{
			if (standIns == nullptr)
				return;
			if (leadReduced) standIns->Engage(StandInKind::LeadReduced, note);
			else             standIns->Clear(StandInKind::LeadReduced);
			if (tierDown)    standIns->Engage(StandInKind::TierSteppedDown, note);
			else             standIns->Clear(StandInKind::TierSteppedDown);
			if (lateActive)  standIns->Engage(StandInKind::LateCarryActive, note);
			else             standIns->Clear(StandInKind::LateCarryActive);
			if (lateExpired) standIns->Engage(StandInKind::LateCarryExpired, note);
			else             standIns->Clear(StandInKind::LateCarryExpired);
		}

		HorizonDecision Step(const HorizonInput& in, StandInRegistry* standIns = nullptr)
		{
			HorizonDecision d;
			const int maxLead = static_cast<int>(VpSkeleton::kAheadCeiling);
			const int target = (std::max)(0, (std::min)(maxLead, in.targetLeadE));
			if (!initialized_)
			{
				activeLeadE_ = target;
				initialized_ = true;
			}
			else if (activeLeadE_ > target)
			{
				activeLeadE_ = target;
			}

			// 1. Off / Competitive / Games (td_games_mode=off): strict passthrough (0 forward demand).
			if (!in.tdEnabled ||
			    in.latencyMode == VpSkeleton::Admission::LatencyMode::Competitive ||
			    (in.latencyMode == VpSkeleton::Admission::LatencyMode::Games && !in.tdGamesMode))
			{
				activeLeadE_ = 0;
				stableCleanFrames_ = 0;
				lateStreak_ = 0;
				d.level = HorizonLevel::PassthroughOff;
				d.activeLeadE = 0;
				d.passthroughZero = true;
				if (!in.tdEnabled)
				{
					d.statusNote = "TD horizon: off";
					SyncHorizonStandIns(standIns, false, false, false, false, "");
				}
				else
				{
					d.statusNote = (in.latencyMode == VpSkeleton::Admission::LatencyMode::Competitive)
						? "TD horizon: competitive mode (zero TD products, E=0)"
						: "TD horizon: games mode (TD off by default, E=0)";
					d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
					SyncHorizonStandIns(standIns, false, true, false, false, d.statusNote.c_str());
				}
				return d;
			}

			// 2. Render budget exceeded even at E=0 -> H4 LateCarry (up to kMaxLateCarryFrames = 2, cut -> immediate passthrough).
			if (in.renderBudgetExceeded)
			{
				activeLeadE_ = 0;
				stableCleanFrames_ = 0;
				if (in.sceneCut)
				{
					// Scene cut resets late-carry history cleanly (lateStreak_=0, lateExpired=false)
					// while stepping down immediately to lowest working tier LocalPeaksOnly in H3 (never off).
					lateStreak_ = 0;
					d.level = HorizonLevel::BackwardOnlyH3;
					d.activeLeadE = 0;
					d.backwardOnly = true;
					d.passthroughZero = false;
					d.forceLowestTier = true;
					d.lateStreak = 0;
					d.statusNote = "Temporal Detail horizon H3: scene cut during overload (reduced backward-only, E=0)";
					d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
					SyncHorizonStandIns(standIns, false, true, false, false, d.statusNote.c_str());
					return d;
				}
				++lateStreak_;
				d.activeLeadE = 0;
				d.backwardOnly = true;
				d.lateStreak = lateStreak_;
				if (lateStreak_ <= kMaxLateCarryFrames)
				{
					d.level = HorizonLevel::LateCarryH4;
					d.allowLateCarry = true;
					d.statusNote = "Temporal Detail horizon H4: late carry active (E=0)";
					d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
					SyncHorizonStandIns(standIns, false, false, true, false, d.statusNote.c_str());
				}
				else
				{
					// F25 (OD:1196) + Audit C S5: late carry expired after 2 frames; immediately drop to the
					// lowest working tier (LocalPeaksOnly) in backward-only H3 instead of waiting ~6 s at Full tier
					// or going to passthrough delta=0 (both TierSteppedDown and LateCarryExpired visibly ON).
					d.level = HorizonLevel::BackwardOnlyH3;
					d.passthroughZero = false;
					d.forceLowestTier = true;
					d.statusNote = "Temporal Detail horizon H3: overload reduced strength (backward-only, E=0; local peaks only)";
					d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
					SyncHorizonStandIns(standIns, false, true, false, true, d.statusNote.c_str());
				}
				return d;
			}

			// Frame fits render budget -> clear any prior H4 late-carry streak.
			lateStreak_ = 0;

			// 3. Games (td_games_mode=true) or explicit targetLeadE == 0: unified H3 backward-only (E=0).
			if (in.latencyMode == VpSkeleton::Admission::LatencyMode::Games || target == 0)
			{
				activeLeadE_ = 0;
				stableCleanFrames_ = 0;
				d.level = HorizonLevel::BackwardOnlyH3;
				d.activeLeadE = 0;
				d.backwardOnly = true;
				d.statusNote = (in.latencyMode == VpSkeleton::Admission::LatencyMode::Games)
					? "TD horizon H3: games low-latency backward-only (E=0)"
					: "TD horizon H3: backward-only (E=0)";
				d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
				SyncHorizonStandIns(standIns, true, false, false, false, d.statusNote.c_str());
				return d;
			}

			// 4. Transient miss of farthest needed future derivative while E > 0:
			//    - If render headroom permits: allow single-frame render assist (H2) on THIS frame
			//      (activeLeadE = max(1, nextLead), backwardOnly = false) while stepping persistent activeLeadE_
			//      down by 1 (including 1 -> 0) for subsequent frames.
			//    - Otherwise: trim E down by 1 immediately (H1 or H3) with zero render stall.
			if (in.farthestDerivativeMissing && activeLeadE_ > 0)
			{
				stableCleanFrames_ = 0;
				const int nextLead = activeLeadE_ - 1;
				activeLeadE_ = nextLead;
				++trimStepDowns_;
				if (in.renderHeadroomAllowsAssist)
				{
					++renderAssistCount_;
					d.level = HorizonLevel::RenderAssistH2;
					d.activeLeadE = (std::max)(1, nextLead);
					d.backwardOnly = false;
					d.allowRenderAssist = true;
					d.statusNote = "TD horizon H2: main render path computing missing farthest derivative; forward lead trimmed by 1";
				}
				else
				{
					d.activeLeadE = activeLeadE_;
					d.backwardOnly = (activeLeadE_ == 0);
					d.level = (activeLeadE_ > 0) ? HorizonLevel::TrimmedH1 : HorizonLevel::BackwardOnlyH3;
					d.statusNote = (activeLeadE_ > 0)
						? "TD horizon H1: forward lead trimmed by 1 (farthest derivative missed spare slot, no render slack)"
						: "TD horizon H3: stepped down to backward-only (E=0)";
				}
				d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
				SyncHorizonStandIns(standIns, true, false, false, false, d.statusNote.c_str());
				return d;
			}

			// 5. Spare budget short (NoSpare / incomplete TdV2SliceWork) -> step forward lead down by 1 (H1 -> H3).
			if (in.spareBudgetShort)
			{
				stableCleanFrames_ = 0;
				if (activeLeadE_ > 0)
				{
					--activeLeadE_;
					++trimStepDowns_;
				}
				d.activeLeadE = activeLeadE_;
				d.backwardOnly = (activeLeadE_ == 0);
				d.level = (activeLeadE_ > 0) ? HorizonLevel::TrimmedH1 : HorizonLevel::BackwardOnlyH3;
				d.statusNote = (activeLeadE_ > 0)
					? "TD horizon H1: spare budget tight, forward lead trimmed by 1"
					: "TD horizon H3: spare budget exhausted, backward-only (E=0)";
				d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
				SyncHorizonStandIns(standIns, true, false, false, false, d.statusNote.c_str());
				return d;
			}

			// 6. Clean spare frame: damped step-up recovery toward target after kRecoveryStableFrames clean frames.
			if (activeLeadE_ < target)
			{
				++stableCleanFrames_;
				if (stableCleanFrames_ >= kRecoveryStableFrames)
				{
					++activeLeadE_;
					stableCleanFrames_ = 0;
				}
			}
			else
			{
				stableCleanFrames_ = 0;
			}

			d.activeLeadE = activeLeadE_;
			d.backwardOnly = (activeLeadE_ == 0);
			if (activeLeadE_ == target)
			{
				d.level = HorizonLevel::FullH0;
				d.statusNote = "TD horizon H0: full pre-compute lead active";
				SyncHorizonStandIns(standIns, false, false, false, false, "");
			}
			else
			{
				d.level = (activeLeadE_ > 0) ? HorizonLevel::TrimmedH1 : HorizonLevel::BackwardOnlyH3;
				d.statusNote = (activeLeadE_ > 0)
					? "TD horizon H1: recovering forward lead"
					: "TD horizon H3: recovering from backward-only (E=0)";
				d.fallback = FallbackCatalog::Engaged("product.temporal_detail", d.statusNote);
				SyncHorizonStandIns(standIns, true, false, false, false, d.statusNote.c_str());
			}
			return d;
		}

		int ActiveLeadE() const { return activeLeadE_; }
		uint64_t RenderAssistCount() const { return renderAssistCount_; }
		uint64_t TrimStepDowns() const { return trimStepDowns_; }

	private:
		int activeLeadE_ = DelayBudget::kDesignDepth;
		bool initialized_ = false;
		int stableCleanFrames_ = 0;
		int lateStreak_ = 0;
		uint64_t renderAssistCount_ = 0;
		uint64_t trimStepDowns_ = 0;
	};
}
