// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Temporal Detail v2 — Stage TD-S0 (2026-11-23_TD-consolidated-plan.md s2.1 & s3.2):
// Explicitly labelled, non-silent stand-in registry, status tokens, counters, and 1-line swap
// interfaces for Wave 2-6 and missing dependencies (Rule 4: ZERO silent fallbacks).
//
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

namespace TdV2
{
	// Every missing or Wave 2-6 dependency has an explicit, visible stand-in token (plan s2.1 D1-D12 + runtime fallbacks).
	enum class StandInKind : uint8_t
	{
		P10VariantRegistration = 0,
		P10gGrainSeparator,
		GrainGuardW4c,
		BandMemoW2,
		ComposedVectorsGpu,
		P3bBackwardMotion,
		P3rRefinedMotion,
		LongPairDrift,
		P13SourceRing,
		P15FramePattern,
		P16BlockGrid,
		FocusMapK32,
		TdCgChromaGrid,
		ChromaGridDetector = TdCgChromaGrid,
		TransformUnknownBound,
		LowConfidenceL3,
		NonFiniteClosure,
		StepPriorDefault,
		SingleRefA1ToA2Fallback,
		MotionFieldStandIn,
		SingularSolveClosure,
		BorderBilinearFallback,
		ChromaCflFallback,
		ZeroEnergyDarkBlockExcluded,
		GpuScratchShortage,
		GpuDispatchFailed,
		LateCarryActive,
		LateCarryExpired,
		TierSteppedDown,
		LeadReduced,
		CodecModelPbStandIn,
		ChromaCanvasGapFilled,
		A2StatsInvalid,
		GrainPriorOutOfRange,
		GpuInputOutputAlias,
		FaceNonRigidMask,
		MissingMotionNoWholeBlend,
		FaceMaskSizeMismatch,
		GpuPrivateScratchFallback,
		RegionMapsDerived,
		CoverageAdaptiveKCapped,
		RoleAdaptiveKReduced,
		Auto4k60SingleRefCap,
		FlashFrameAbstained,
		CadenceSuspendedFade,
		VoterCarryVetoed,
		ChromaLeanLumaReuse,
		RealTimeLmOnlyActive,
		FastObjectMaskActive,
		AnchorHomographyChainAbsent,
		NoSplitCarryAndBankSkipped,   // P-TD C8: no upstream split -> carry/anchor/bank writes suppressed
		NoSplitFineBandUntouched,     // P-TD C8b (owner 12-05 O2): no upstream split -> fine band left untouched
		GuardTargetUnreachable,       // P-TD C6: add-back of the input fine band cannot reach the 0.98 energy bar (counted; f = 1 or own-grain fg)
		FaceMaskAbsent,   // FP4: face_detect is on but the shared face.mask is not produced for the frame (no face protection)
		Count
	};

	struct StandInMeta
	{
		StandInKind kind;
		const char* catalogKey;   // Matches FallbackCatalog key convention
		const char* statusText;   // Plain-English Ctrl+I / Config status line
		const char* swapTarget;   // Exact Wave 2-6 / core product for 1-line swap
	};

	inline const StandInMeta& MetaOf(StandInKind kind)
	{
		static const StandInMeta kTable[static_cast<size_t>(StandInKind::Count)] = {
			{ StandInKind::P10VariantRegistration, "td.standin.p10_reg",
			  "P10 variant: td-standin-reg", "P10 variant owner registration (W2-6)" },
			{ StandInKind::P10gGrainSeparator, "td.standin.p10g",
			  "P10g: single-frame stand-in (B 8+4 / H2 GPU pending)", "P10g hybrid separator (B 8+4 + H2)" },
			{ StandInKind::GrainGuardW4c, "td.standin.grain_guard",
			  "grain_guard: W4c port stand-in", "repair/grain_split/GrainGuard.h (kUnitVersion=1)" },
			{ StandInKind::BandMemoW2, "td.standin.band_memo",
			  "band_memo: BandFromBase stand-in", "kBandMemo (id 30)" },
			{ StandInKind::ComposedVectorsGpu, "td.standin.composed_vectors",
			  "composed_vectors: TD U14 stand-in", "kComposedVectors (id 34)" },
			{ StandInKind::P3bBackwardMotion, "td.standin.p3b",
			  "motion: P3b stand-in from P2/P3", "P3b backward motion producer" },
			{ StandInKind::P3rRefinedMotion, "td.standin.p3r",
			  "motion: refinement not bound", "P3r FieldRefineProducer" },
			{ StandInKind::LongPairDrift, "td.standin.long_pair",
			  "drift: reduced (seeded search, 1-session long pair pending)", "1-session hinted NVOF long pair" },
			{ StandInKind::P13SourceRing, "td.standin.p13_ring",
			  "scheduler: render-scope stand-in (lane/P13 off)", "P13 SourceRingFeed + SpareHost" },
			{ StandInKind::P15FramePattern, "td.standin.p15",
			  "frame pattern: stand-in (CPU tile P16)", "P15 QualityPattern live GPU producer" },
			{ StandInKind::P16BlockGrid, "td.standin.p16_grid",
			  "P16 grid: TD stand-in (exact-copy + step map)", "kCodingEvidence GPU 4-ch x 2-tex grid" },
			{ StandInKind::FocusMapK32, "td.standin.focus_map",
			  "focus_map: TD E2/E3 stand-in", "kFocusMap (id 32)" },
			{ StandInKind::TdCgChromaGrid, "td.standin.td_cg",
			  "chroma: coarse band only (TD-CG pending)", "TD-CG P14g coded chroma grid" },
			{ StandInKind::TransformUnknownBound, "td.fallback.transform_unknown",
			  "transform unknown (pixel-domain band bound)", "AVC/HEVC identified transform cell" },
			{ StandInKind::LowConfidenceL3, "td.fallback.low_conf_l3",
			  "L3 low-confidence coarse carry", "Full L2/L1 high-confidence path" },
			{ StandInKind::NonFiniteClosure, "td.fallback.non_finite",
			  "non-finite input closed to zero", "Finite upstream evidence" },
			{ StandInKind::StepPriorDefault, "td.standin.step_prior",
			  "step prior: 1-LSB default stand-in (P16 step not supplied)", "P16 measured quantization step" },
			{ StandInKind::SingleRefA1ToA2Fallback, "td.fallback.single_ref_a2",
			  "A1 single-ref fallback to A2 rounding prior", "Two independent references for A1" },
			{ StandInKind::MotionFieldStandIn, "td.standin.motion_field",
			  "motion field: null/mismatched stand-in", "Valid upstream P3/P3b motion field" },
			{ StandInKind::SingularSolveClosure, "td.fallback.singular_solve",
			  "covariance solve singular (closed to zero)", "Well-conditioned covariance C" },
			{ StandInKind::BorderBilinearFallback, "td.fallback.border_bilinear",
			  "active-rect 1-2px border bilinear warp fallback", "Interior bicubic 4x4 footprint" },
			{ StandInKind::ChromaCflFallback, "td.fallback.chroma_cfl",
			  "chroma: CfL fallback (chroma residual disagreed with luma)", "Carried anchor CfL H5" },
			{ StandInKind::ZeroEnergyDarkBlockExcluded, "td.q5.zero_energy_excluded",
			  "grain NLF: zero-energy flat blocks excluded by energy", "Q5(b) dark NLF energy filter" },
			{ StandInKind::GpuScratchShortage, "td.gpu.scratch_shortage",
			  "GPU scratch arena shortage (frame skipped visibly)", "ScratchArena kUserTemporalDetail reserve" },
			{ StandInKind::GpuDispatchFailed, "td.gpu.dispatch_failed",
			  "GPU compute dispatch or input absent (frame skipped visibly)", "Valid pl_gpu / pl_dispatch / textures" },
			{ StandInKind::LateCarryActive, "td.sched.late_carry",
			  "temporal detail: lane late (carried)", "On-time TD precompute slice" },
			{ StandInKind::LateCarryExpired, "td.sched.late_expired",
			  "temporal detail: lane late (carry expired, passthrough)", "On-time TD precompute slice" },
			{ StandInKind::TierSteppedDown, "td.sched.tier_stepdown",
			  "temporal detail: tier stepped down under GPU load", "Full (tier 3) TD budget" },
			{ StandInKind::LeadReduced, "td.sched.lead_reduced",
			  "temporal detail: reduced look-ahead lead", "Full E>=4 look-ahead lead" },
			{ StandInKind::CodecModelPbStandIn, "td.standin.codec_model_pb",
			  "STRICT/CELL P_B: warped-ref stand-in (CodecModel Field B absent)", "CodecModel Field B P_B" },
			{ StandInKind::ChromaCanvasGapFilled, "td.chroma.canvas_gap_filled",
			  "chroma canvas: sparse gap filled (marked invalid beyond footprint)", "Dense sub-pixel anchor observations" },
			{ StandInKind::A2StatsInvalid, "td.fallback.a2_stats_invalid",
			  "A2 cell stats invalid (delta closed to zero)", "Valid finite A2 dead-zone & step stats" },
			{ StandInKind::GrainPriorOutOfRange, "td.fallback.grain_prior_oob",
			  "chroma grain prior index out of range (clamped visibly)", "Matching retainedGrainVar grid" },
			{ StandInKind::GpuInputOutputAlias, "td.gpu.io_alias",
			  "GPU input/output texture alias rejected visibly", "Distinct input and output pl_tex bindings" },
			{ StandInKind::FaceNonRigidMask, "td.mask.face_nonrigid",
			  "Pass-1 face/non-rigid mask active (delta=0)", "Pass-2 TD-OB/TD-PX non-rigid tracking" },
			{ StandInKind::MissingMotionNoWholeBlend, "td.fallback.no_motion_l4",
			  "L4 missing motion field: restricted to exact-copy blocks or skipped", "Valid upstream P3/P3b motion field" },
			{ StandInKind::FaceMaskSizeMismatch, "td.fallback.face_mask_size_mismatch",
			  "Pass-1 face mask size mismatch (trailing cells masked fail-closed)", "Matching cell-grid faceMask vector / pl_tex" },
			{ StandInKind::GpuPrivateScratchFallback, "td.gpu.private_scratch_fallback",
			  "GPU private scratch fallback (arena == nullptr)", "Shared ScratchArena kUserTemporalDetail" },
			{ StandInKind::RegionMapsDerived, "td.standin.region_maps_derived",
			  "region maps: derived from clean bands (P11/P12/kEdgeMap absent)", "Shared P11 focus, P12 texture, kEdgeMap products" },
			{ StandInKind::CoverageAdaptiveKCapped, "td.opt3.coverage_adaptive_k",
			  "coverage-adaptive K=2->1 cap active (high active-tile coverage)", "Full-budget K=2 multi-reference blend" },
			{ StandInKind::RoleAdaptiveKReduced, "td.opt3.role_adaptive_k",
			  "role-adaptive K reduction active (peak/shallow-dip budget)", "Fixed K=2 multi-reference blend" },
			{ StandInKind::Auto4k60SingleRefCap, "td.opt3.auto_4k60_k1",
			  "4K60p auto K=1 frame-budget cap active", "24/30p K=2 multi-reference blend" }, // GENERAL-REF: diagnostic label for Pass 3A SC-10 budget cap
			{ StandInKind::FlashFrameAbstained, "td.trans.flash_abstained",
			  "1-frame flash detected (K=0 abstained, keyframe bank preserved)", "Stable shot frame" },
			{ StandInKind::CadenceSuspendedFade, "td.trans.fade_suspended",
			  "fade transition active (cadence & keyframe bank writes suspended)", "Stable exposure shot" },
			{ StandInKind::VoterCarryVetoed, "td.dpb.voter_carry_veto",
			  "coarse-band 2-vs-1 voter vetoed disagreeing carry", "Consensus carry blend" },
			{ StandInKind::ChromaLeanLumaReuse, "td.opt3.chroma_lean_reuse",
			  "chroma lean luma-weight reuse fast-path active (C2 stats/solve skipped)", "Standalone chroma C2 stats & solver" },
			{ StandInKind::RealTimeLmOnlyActive, "td.opt4.realtime_lm_only",
			  "L+M only mode active (H band bit-exact untouched, Layer-4 grain guard bypassed)", "Full L+M+H blend with Layer-4 guard" },
			{ StandInKind::FastObjectMaskActive, "td.mask.fast_object",
			  "upstream fast-object hard-0 veto mask active", "Motion-gate velocity classification" },
			{ StandInKind::AnchorHomographyChainAbsent, "td.dpb.anchor_homography_absent",
			  "anchor: no P7 step chain - camera cells on vectors", "Consecutive P7 camera step homography chain" },
			{ StandInKind::NoSplitCarryAndBankSkipped, "td.nosplit.carry_bank_skipped",
			  "no upstream split: carry and bank not written", "Upstream P10g grain split (clean plane)" },
			{ StandInKind::NoSplitFineBandUntouched, "td.nosplit.fine_band_untouched",
			  "no upstream split: fine band untouched; low and middle bands are still averaged", "Upstream P10g grain split (clean plane)" },
			{ StandInKind::GuardTargetUnreachable, "td.guard.target_unreachable",
			  "grain guard energy target unreachable by add-back (full add-back, or own-grain amplitude law under a split)",
			  "Fine-band energy of the input" },
			{ StandInKind::FaceMaskAbsent, "td.standin.face_mask_absent",
			  "face mask: absent (face_detect on, no face protection)", "kFaceMask (id 37) produced for the frame" }
		};
		const size_t idx = static_cast<size_t>(kind);
		if (idx < static_cast<size_t>(StandInKind::Count))
			return kTable[idx];
		return kTable[static_cast<size_t>(StandInKind::NonFiniteClosure)];
	}

	struct StandInSlot
	{
		bool active = false;
		uint64_t hitCount = 0;
		std::string detail;
	};

	// Visible stand-in & fallback telemetry ledger. Every stand-in path MUST call Engage() here.
	class StandInRegistry
	{
	public:
		void Reset()
		{
			for (auto& s : slots_)
			{
				s.active = false;
				s.hitCount = 0;
				s.detail.clear();
			}
		}

		void Engage(StandInKind kind, const char* detail = nullptr)
		{
			const size_t idx = static_cast<size_t>(kind);
			if (idx >= slots_.size())
				return;
			slots_[idx].active = true;
			++slots_[idx].hitCount;
			if (detail != nullptr && detail[0] != '\0')
				slots_[idx].detail = detail;
		}

		void Clear(StandInKind kind)
		{
			const size_t idx = static_cast<size_t>(kind);
			if (idx >= slots_.size())
				return;
			slots_[idx].active = false;
		}

		bool IsActive(StandInKind kind) const
		{
			const size_t idx = static_cast<size_t>(kind);
			return idx < slots_.size() ? slots_[idx].active : false;
		}

		uint64_t HitCount(StandInKind kind) const
		{
			const size_t idx = static_cast<size_t>(kind);
			return idx < slots_.size() ? slots_[idx].hitCount : 0;
		}

		const std::string& Detail(StandInKind kind) const
		{
			static const std::string kEmpty;
			const size_t idx = static_cast<size_t>(kind);
			return idx < slots_.size() ? slots_[idx].detail : kEmpty;
		}

		size_t ActiveCount() const
		{
			size_t n = 0;
			for (const auto& s : slots_)
				if (s.active) ++n;
			return n;
		}

		bool AnyActive() const { return ActiveCount() > 0; }

		// Human-readable single-line summary for Ctrl+I / Config / test logs.
		std::string FormatStatusSummary() const
		{
			std::string out;
			for (size_t i = 0; i < slots_.size(); ++i)
			{
				if (!slots_[i].active)
					continue;
				if (!out.empty())
					out += " | ";
				const auto kind = static_cast<StandInKind>(i);
				out += MetaOf(kind).statusText;
				if (!slots_[i].detail.empty())
				{
					out += " [";
					out += slots_[i].detail;
					out += "]";
				}
			}
			return out.empty() ? std::string("all native products bound") : out;
		}

	private:
		std::array<StandInSlot, static_cast<size_t>(StandInKind::Count)> slots_{};
	};

	// ---- 1-line swap stand-in port for Wave 4c GrainSplit::Guard (STANDIN-W4C-GRAINGUARD, plan s2.1 D3) ----
	// Mirrors GrainSplit::Guard::kUnitVersion = 1 law: if output fine-band variance drops below the allowed
	// retention floor relative to input fine-band variance, compute the exact add-back fraction so own grain
	// is never attenuated. Replacing this port with Wave 4c's GrainGuard.h on merge is a 1-line swap.
	struct TdGuardPort
	{
		static constexpr uint32_t kUnitVersion = 1;
		// Tolerance derived from authoritative grain bar (refs/111 s7.3: RMS within +/-2% -> variance within 0.98^2 = 0.9604).
		static constexpr double kMinVarianceRetention = 0.98 * 0.98;
		static constexpr double kVarianceFloor = 1e-9; // strictly numerical singularity guard

		struct Decision
		{
			bool violated = false;
			double addBackFraction = 0.0; // fraction of (inFine - outFine) to add back in [0, 1]
			bool unreachable = false;     // P-TD C6: required energy exceeds the input fine energy (counted, visible)
			bool nonFinite = false;       // P-TD C7: f came from the non-finite branch (excluded as a dilation source)
		};

		// P-TD C6 (spec C6; owner 12-05): add-back law in the variance domain. The applied operand is
		// restored = (1 - f) * outH + f * inH, so Var(restored) = A(f) = (1 - f)^2 Vo + f^2 Vi + 2 f (1 - f) C
		// with C = cov(inH, outH). Violated iff Veff < kMinVarianceRetention * T. The required energy is
		// R = Vo + (kMinVarianceRetention * T - Veff) (unsplit: Veff = Vo, T = Vi, so R = 0.9604 * Vi exactly).
		// Solve A(f) = R: a = Vo + Vi - 2C, b = 2 (C - Vo), c = Vo - R (< 0). A is convex with A(0) = Vo < R, so the
		// crossing is the larger root. Grain-faithful property: for f in [0, 1], A(f) <= max(Vo, Vi), so add-back never
		// lifts grain above the input's fine energy. If R > A(1) = Vi the energy target is unreachable: Decision::unreachable
		// is set and GuardTargetUnreachable engaged (counted by the caller, never a silent cap) and f = 1, or f = fg below
		// when the grain domain exists. Non-finite input: violated, f = 1.
		// The larger root is evaluated in the cancellation-free form (algebraically identical to (-b + sqrt(disc)) / (2a)).
		//
		// Own-grain amplitude law (grain domain: Veff < Vo and T <= Vi, i.e. a split measured own grain below the output
		// energy and the target fits inside the input energy). Decompose inH = G + Si_, outH = a G + So_ with Var(G) = T,
		// a^2 T = Veff (the cov-implied own grain) and the scene parts uncorrelated with G, so Si = Vi - T, So = Vo - Veff,
		// Cs = C - sqrt(T Veff). The own grain of the restored operand is coherent, so its std-dev adds linearly:
		// grain(f) = ((1 - f) sqrt(Veff) + f sqrt(T))^2, and grain(fg) = kMinVarianceRetention * T exactly at
		// fg = (sqrt(ret T) - sqrt(Veff)) / (sqrt(T) - sqrt(Veff)) in (0, 1) (always reachable). The energy root fE obeys
		// grain(fE) - ret T = So - Scene(fE) with Scene(f) = (1-f)^2 So + f^2 Si + 2 f (1-f) Cs, so fE > fg exactly when
		// blending toward inH lowers the scene energy (Scene(fE) < So: output-only detail such as restored texture is wiped);
		// for So >= Si that holds for every f in (0, 1]. There the energy law adds back more own grain than the bar needs, so
		// f = min(fE, fg): the C6 energy law is kept wherever it does not overshoot the own-grain bar. min() of two continuous
		// laws is continuous, and as R -> Vi from below fE -> 1, so f -> fg = the unreachable-branch value (continuous across
		// R = Vi). T (not ret T) is the input own-grain energy entering Si = Vi - T; ret T is only the bar.
		static Decision EvaluateQuadrature(double inFineVar, double outFineVar, double covInOut, double targetVar,
			double measuredOutVar, StandInRegistry* standIns = nullptr)
		{
			if (standIns != nullptr)
				standIns->Engage(StandInKind::GrainGuardW4c);
			Decision d;
			if (!std::isfinite(inFineVar) || !std::isfinite(outFineVar) || !std::isfinite(covInOut) ||
			    !std::isfinite(targetVar) || !std::isfinite(measuredOutVar))
			{
				if (standIns != nullptr)
					standIns->Engage(StandInKind::NonFiniteClosure, "TdGuardPort non-finite variance");
				d.violated = true;
				d.addBackFraction = 1.0;
				d.nonFinite = true;
				return d;
			}
			if (targetVar <= kVarianceFloor)
				return d;
			if (!(measuredOutVar < kMinVarianceRetention * targetVar))
				return d;
			d.violated = true;
			const double required = outFineVar + (kMinVarianceRetention * targetVar - measuredOutVar);
			const bool hasGrainDomain = (measuredOutVar < outFineVar && targetVar <= inFineVar);
			double fg = 1.0;
			if (hasGrainDomain)
			{
				const double targetStd = std::sqrt(kMinVarianceRetention * targetVar);
				const double curStd = measuredOutVar > 0.0 ? std::sqrt(measuredOutVar) : 0.0;
				const double denom = std::sqrt(targetVar) - curStd;
				fg = (denom > kVarianceFloor) ? ((targetStd - curStd) / denom) : 1.0;
				fg = fg < 0.0 ? 0.0 : (fg > 1.0 ? 1.0 : fg);
			}
			if (required > inFineVar)
			{
				// A(f) <= max(Vo, Vi) < R: the energy target is unreachable. Always counted and visible; with a grain domain
				// the own-grain bar is still met by fg (= the limit of min(fE, fg) as R -> Vi), otherwise full add-back.
				d.unreachable = true;
				d.addBackFraction = hasGrainDomain ? fg : 1.0;
				if (standIns != nullptr)
					standIns->Engage(StandInKind::GuardTargetUnreachable, hasGrainDomain
						? "TdGuardPort required energy exceeds input fine energy (own-grain amplitude law applied)"
						: "TdGuardPort required energy exceeds input fine energy");
				return d;
			}
			const double a = outFineVar + inFineVar - 2.0 * covInOut;
			const double b = 2.0 * (covInOut - outFineVar);
			const double c = outFineVar - required;
			double f = 1.0;
			if (a > kVarianceFloor)
			{
				const double s = std::sqrt((std::max)(0.0, b * b - 4.0 * a * c));
				f = (b >= 0.0) ? ((b + s) > 0.0 ? (-2.0 * c) / (b + s) : 1.0) : (s - b) / (2.0 * a);
			}
			else if (std::fabs(b) > kVarianceFloor)
			{
				f = -c / b;
			}
			if (hasGrainDomain && fg < f)
				f = fg;
			d.addBackFraction = f < 0.0 ? 0.0 : (f > 1.0 ? 1.0 : f);
			return d;
		}

		// Legacy two-argument entry (old std-dev law == fully correlated operands, C = sqrt(Vi * Vo)); kept as a wrapper only.
		// No production call site may use it after P-TD C6 (they call EvaluateQuadrature with the measured covariance).
		static Decision Evaluate(double inFineVar, double outFineVar, StandInRegistry* standIns = nullptr)
		{
			const double outClamped = outFineVar > 0.0 ? outFineVar : 0.0;
			const double cov = std::sqrt((inFineVar > 0.0 ? inFineVar : 0.0) * outClamped);
			return EvaluateQuadrature(inFineVar, outFineVar, cov, inFineVar, outFineVar, standIns);
		}
	};
}
