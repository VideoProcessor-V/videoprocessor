// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-OPT-3 (Owner D1, TD v2 build spec 2026-11-25 s3; optimisation-track brief item 3): ONE switch,
// Config::qualitySignalMode (VP-V key td_quality_signal), selects the quality / coding-step signal that feeds the engines'
// A2 step prior, for any caller (the Step-0 harness today, the session layer at wiring):
//   (a) AlignedSharpnessA2e (default): the measured own-error A2e prior; the caller's step prior is left as supplied.
//   (b) NonBlockPictureStep: the grid-free picture-only step estimate of the CURRENT received frame
//       (TdV2NonBlockStepEstimator, never 8-px block edges) with the grain-free 8x8 AC sparsity pi0 (MeasureCleanAcSparsityPi0).
//   LegacyBlockEdge8px: the 8-px block-edge step (TdV2CodingGridStandIn), kept as a diagnostic (D1: the losing method stays
//   a test / diagnostic switch).
// Both estimators already exist in TdV2FrameRole.h; this bridge only routes their output into FrameProcessInput, visibly
// (StandInKind::P16BlockGrid with the estimator named), and never hand-sets a step: a caller-measured step prior (an upstream
// P16 product) always wins, and no measurable step leaves the engine on its visible 1-LSB default. The P16 coding-evidence
// product replaces the stand-in through the existing ICodingGridSource interface (no second path). The same rule was
// test-only before (TdV2RealClipEvalTests.cpp, the 6_NonBlockStep / 7_Legacy8px arms); those tests stay as the legacy anchor.
// The GPU engine consumes the same FrameProcessInput fields through its CPU-input path; zero-copy GPU callers route the
// GPU quality-evidence pass output (TdV2GpuEngine::ComputeQualityEvidenceGpu outMeanGridFreeStep) through
// ApplyMeasuredQualitySignalStep on their GpuFrameInput fields.
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <cmath>
#include <cstddef>
#include <string>

namespace TdV2
{
	struct QualitySignalStepPriorReport
	{
		QualitySignalMode mode = QualitySignalMode::AlignedSharpnessA2e;
		bool applied = false;        // true when this bridge wrote the step prior into the input
		bool callerStepKept = false; // true when the caller already supplied a measured step prior
		double stepDelta = 0.0;      // measured step (codes) when applied
		double zeroFraction = 0.0;   // measured AC-sparsity pi0 when applied (0 when not measurable)
		bool pi0Measured = false;
		std::string status;          // plain-English status line fragment
	};

	// Core routing on the step-prior fields of any engine input (FrameProcessInput or GpuFrameInput) from an already measured
	// step (codes) and AC-sparsity pi0 (pi0 < 0 = not measurable -> 0, i.e. no zeroed-coefficient share is assumed).
	// `measuredByStandIn` = the step came from a TD stand-in estimator (engages StandInKind::P16BlockGrid visibly); false
	// when it came from the P16 coding-evidence product through ICodingGridSource (no stand-in, plain status).
	inline QualitySignalStepPriorReport ApplyMeasuredQualitySignalStep(
		QualitySignalMode mode,
		bool& hasStepPrior,
		double& estimatedStepDelta,
		double& zeroCoeffFraction,
		double measuredStep,
		double measuredPi0,
		StandInRegistry* standIns = nullptr,
		bool measuredByStandIn = true)
	{
		QualitySignalStepPriorReport r;
		r.mode = mode;
		if (mode == QualitySignalMode::AlignedSharpnessA2e)
		{
			r.status = "quality signal: own-error A2e prior";
			return r;
		}
		if (hasStepPrior)
		{
			r.callerStepKept = true;
			r.stepDelta = estimatedStepDelta;
			r.zeroFraction = zeroCoeffFraction;
			r.status = "quality signal: measured step prior from the caller kept";
			return r;
		}
		const bool nonBlock = (mode == QualitySignalMode::NonBlockPictureStep);
		if (!std::isfinite(measuredStep) || !(measuredStep > 0.0))
		{
			r.status = nonBlock
				? "quality signal: picture-only step not measurable (1-LSB default step prior)"
				: "quality signal: 8-px block-edge step not measurable (1-LSB default step prior)";
			return r;
		}
		r.pi0Measured = std::isfinite(measuredPi0) && measuredPi0 >= 0.0 && measuredPi0 <= 1.0;
		r.zeroFraction = r.pi0Measured ? measuredPi0 : 0.0;
		r.stepDelta = measuredStep;
		r.applied = true;
		hasStepPrior = true;
		estimatedStepDelta = r.stepDelta;
		zeroCoeffFraction = r.zeroFraction;
		if (!measuredByStandIn)
		{
			r.status = "quality signal: step prior from the coding evidence (P16)";
			return r;
		}
		r.status = nonBlock
			? "quality signal: picture-only step prior (non-block estimate)"
			: "quality signal: 8-px block-edge step prior (diagnostic)";
		if (standIns != nullptr)
			standIns->Engage(StandInKind::P16BlockGrid, nonBlock
				? "step prior: picture-only non-block estimate + AC-sparsity pi0 (D1 b)"
				: "step prior: 8-px block-edge estimate (D1 diagnostic)");
		return r;
	}

	// Routes the selected quality signal into `in` (see the file header): measures the step on the received picture with the
	// selected estimator and pi0 on the grain-free clean plane (the received picture when no split is supplied), inside the
	// active rect. Returns what it did. `codingSource` is the existing one-line P16 swap interface (ICodingGridSource, plan
	// s2.1 D11): a caller holding the P16 coding-evidence product passes its adapter and it replaces the TD stand-in for the
	// selected signal (nullptr = the stand-in: TdV2NonBlockStepEstimator for (b), TdV2CodingGridStandIn for the 8-px route).
	inline QualitySignalStepPriorReport ApplyQualitySignalStepPrior(
		const Config& cfg,
		FrameProcessInput& in,
		StandInRegistry* standIns = nullptr,
		const ICodingGridSource* codingSource = nullptr)
	{
		if (cfg.qualitySignalMode == QualitySignalMode::AlignedSharpnessA2e || in.hasStepPrior || in.receivedY.Empty())
			return ApplyMeasuredQualitySignalStep(cfg.qualitySignalMode, in.hasStepPrior, in.estimatedStepDelta,
			                                      in.zeroCoeffFraction, 0.0, -1.0, standIns);
		const TdV2Plane& pic = in.receivedY;
		const int cellPx = cfg.cellPx > 0 ? cfg.cellPx : kCanonicalBlockPx;
		const CodingGridSummary s = (codingSource != nullptr)
			? codingSource->Measure(pic.v.data(), nullptr, nullptr, pic.w, pic.h, cfg.sourceBits, standIns)
			: (cfg.qualitySignalMode == QualitySignalMode::NonBlockPictureStep)
				? TdV2NonBlockStepEstimator().MeasureWithOverlay(pic.v.data(), nullptr, nullptr, pic.w, pic.h, cfg.sourceBits,
				                                                  nullptr, cellPx, standIns)
				: TdV2CodingGridStandIn().Measure(pic.v.data(), nullptr, nullptr, pic.w, pic.h, cfg.sourceBits, standIns);
		const double step = s.valid ? s.stepMean : 0.0;
		double pi0 = -1.0;
		if (step > 0.0)
		{
			const bool splitOk = in.hasCleanSplit && in.cleanY.w == pic.w && in.cleanY.h == pic.h && !in.cleanY.Empty();
			const TdV2Plane& clean = splitOk ? in.cleanY : pic;
			const ActiveRect ar = in.activeRect.Empty() ? ActiveRect::Full(pic.w, pic.h) : in.activeRect.ClampedTo(pic.w, pic.h);
			double measured = 0.0;
			size_t texturedBlocks = 0;
			if (MeasureCleanAcSparsityPi0(clean.v.data(), clean.w, clean.h, cfg.sourceBits, measured, texturedBlocks, &ar))
				pi0 = measured;
		}
		return ApplyMeasuredQualitySignalStep(cfg.qualitySignalMode, in.hasStepPrior, in.estimatedStepDelta,
		                                      in.zeroCoeffFraction, step, pi0, standIns, codingSource == nullptr);
	}
}
