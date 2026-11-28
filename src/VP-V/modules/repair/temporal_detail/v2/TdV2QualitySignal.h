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
// P16 product) always wins, and no measurable step leaves the engine on its visible 1-LSB default.
//
// SCAFFOLD (TD-OPT-3-SCAFFOLD): inert declarations only; the routing lands in the TD-OPT-3 prod commit.
// Header-only, C++14/17, no Windows headers.
#pragma once

#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2FrameRole.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ReferenceEngine.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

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

	// Routes the selected quality signal into `in` (see the file header). Returns what it did.
	inline QualitySignalStepPriorReport ApplyQualitySignalStepPrior(
		const Config& cfg,
		FrameProcessInput& in,
		StandInRegistry* standIns = nullptr,
		const ICodingGridSource* codingSource = nullptr)
	{
		(void)in;
		(void)standIns;
		(void)codingSource;
		QualitySignalStepPriorReport r;
		r.mode = cfg.qualitySignalMode;
		return r;
	}
}
