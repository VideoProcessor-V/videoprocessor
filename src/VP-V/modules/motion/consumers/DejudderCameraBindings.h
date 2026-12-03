// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// K9-3 (C6, B4): smoothed P9 camera bindings for the four motion-consumer stages in fixed ladder order:
//   1. Hiccup repair (gap-fill phase displacement across dropped frames);
//   2. R-A motion roll-off (fast-pan strength fall-off from smoothed camera speed);
//   3. De-judder phase warp (per-block phase vector via CameraPhase::AtPhase in log-scale / shortest-arc angle);
//   4. R-B camera/object split (object_strength separating camera motion from moving objects).
//
// Policy: strictest preset (CameraPhase::StrictPolicy: threshold 0.85, floor 0.70, blendWidth 0.05, rateLimit 0.20,
// identical to CameraModel::PolicyFor(CameraModel::Consumer::DejudderWarp)).
// Default OFF: when `enabled == false` (default, and forced off in the Original pathway), ICameraLink is never
// queried, every stage returns its uncompensated input byte-identically, and no status line or fallback is emitted.
// Absent / late / degenerate P9: falls back cleanly to uncompensated measured values with visible late counters
// and status line (never silent). Short-queue causal P7 is recorded visibly ("camera: causal (queue short)").
//
// Pure, deterministic, C++14, no Windows / GPU headers.
#pragma once

#include <VP-V/core/Ramp.h>
#include <VP-V/modules/motion/estimation/global_model/CameraAccessor.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLink.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraPhaseInterp.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace VpMotion
{
	constexpr const char* kDejudderCameraStandbyText = "camera P9 standby (stages not wired; uncompensated path used)";

	enum class DejudderCameraStage : uint8_t
	{
		Hiccup = 0,
		RollOffRA = 1,
		DejudderWarp = 2,
		ObjectSplitRB = 3
	};

	struct DejudderCameraConfig
	{
		bool enabled = false;           // camera_use_dejudder (default OFF; Original pathway forces OFF)
		bool hiccup = true;             // stage 1: hiccup repair binding (when enabled)
		bool rolloffRA = true;          // stage 2: R-A motion roll-off binding (when enabled)
		bool dejudderWarp = true;       // stage 3: de-judder phase warp binding (when enabled)
		bool objectSplitRB = true;      // stage 4: R-B camera/object split binding (when enabled)
		// R-A roll-off parameters (source px per frame; matches dejudder_roll_lo / hi / floor).
		double rollLo = 16.0;
		double rollHi = 26.0;
		double rollFloor = 0.25;
		// R-B object strength (0..1; 1.0 = unsplit, < 1 attenuates object motion relative to camera).
		double objectStrength = 1.0;
	};

	struct DejudderCameraStats
	{
		uint64_t queries = 0;
		uint64_t smoothedFrames = 0;    // frames served by P9 look-ahead smoothed model
		uint64_t causalFrames = 0;      // frames served by causal P7 (queue short)
		uint64_t lateFrames = 0;        // frames where camera was wanted but absent, invalid, degenerate or below floor
		uint64_t hiccupApplied = 0;
		uint64_t rolloffApplied = 0;
		uint64_t warpApplied = 0;
		uint64_t objectSplitApplied = 0;
		double lastWeight = 0.0;
		bool lastSmoothed = false;
		bool lastCausalFallback = false;
		bool lastLate = false;
		bool lastAnyStageApplied = false;
	};

	// Inputs for the canonical four-stage runner (1. Hiccup -> 2. RollOffRA -> 3. DejudderWarp -> 4. ObjectSplitRB).
	struct DejudderCameraStageInputs
	{
		// Stage 1: Hiccup repair (picture-centred coordinates and measured gap vector).
		double hiccupCx = 0.0;
		double hiccupCy = 0.0;
		float hiccupMeasuredVx = 0.0f;
		float hiccupMeasuredVy = 0.0f;
		// Stage 2: R-A motion roll-off (measured frame speed in source px/pair).
		double rollOffMeasuredSpeedPx = 0.0;
		// Stage 3: De-judder phase warp grid.
		int gridW = 0;
		int gridH = 0;
		double blockSize = 0.0;
		std::vector<float> gridMeasuredVx;
		std::vector<float> gridMeasuredVy;
		std::vector<uint8_t> gridTrusted;
		// Stage 4: R-B camera/object split (picture-centred coordinates and measured object vector).
		double objectSplitCx = 0.0;
		double objectSplitCy = 0.0;
		float objectSplitMeasuredVx = 0.0f;
		float objectSplitMeasuredVy = 0.0f;
	};

	// Outputs produced by the canonical four-stage runner (every field is written unconditionally).
	struct DejudderCameraStageOutputs
	{
		// Stage 1 output.
		float hiccupOutVx = 0.0f;
		float hiccupOutVy = 0.0f;
		// Stage 2 output.
		double rollOffScale = 1.0;
		// Stage 3 output.
		std::vector<float> gridOutVx;
		std::vector<float> gridOutVy;
		// Stage 4 output.
		float objectSplitOutVx = 0.0f;
		float objectSplitOutVy = 0.0f;
	};

	// Prepared per-frame camera phase context, built once from ICameraLink::SmoothedRecord(seq) and reused
	// across the four ordered stages (one motion source; never starts the matcher).
	struct DejudderCameraFrame
	{
		bool active = false;            // usable P9/P7 model with blend weight > 0 and valid PhaseField
		bool wanted = false;            // config.enabled was true
		bool smoothed = false;          // true = P9 look-ahead smoothed, false = causal P7
		bool late = false;              // wanted, but record absent / unusable / degenerate / below floor
		double weight = 0.0;            // strict-policy rate-limited blend weight in [0, 1]
		double phase = 0.0;             // evaluated phase t in [-1, 2]
		double cameraSpeedPx = 0.0;     // characteristic camera displacement magnitude (source px/pair)
		CameraPhase::PhaseField field;  // precomputed similarity + residual evaluator at `phase`
		std::shared_ptr<const CameraModel::CameraMotion> record;
	};

	namespace detail
	{
		// Characteristic per-pair speed (source px) of a camera model: RMS displacement across centre + 4 corners.
		double ModelCharacteristicSpeed(const CameraModel::Params& p, const CameraModel::Rect& pic);

		// Smoothstep roll-off scale in [rollFloor, 1.0]: 1 below rollLo, rollFloor above rollHi.
		double RollOffScale(double speedPx, double rollLo, double rollHi, double rollFloor);
	}

	// Render-thread state for K9-3 smoothed de-judder bindings (embedded in DejudderPolicyState, default OFF).
	struct DejudderCameraState
	{
		DejudderCameraConfig config;
		CameraModel::BlendState blend;
		DejudderCameraStats stats;
		std::vector<DejudderCameraStage> lastStageOrder;   // diagnostic trace of the stages executed on the last frame

		void Reset();

		// Acquires P9 (or causal P7 fallback) once for frame `seq` at phase `phase` under the strictest policy.
		// When config.enabled is false, does NOT query `link` and returns an inactive frame with zero side effects.
		DejudderCameraFrame Prepare(const CameraLink::ICameraLink* link, uint64_t seq, double phase);

		// Stage 1: Hiccup repair (gap fill across dropped frames). Blends measured gap vector with
		// phase-interpolated camera displacement at picture-centred point (cx, cy).
		void ApplyHiccup(const DejudderCameraFrame& f, double cx, double cy, float measuredVx, float measuredVy,
			float& outVx, float& outVy);

		// Stage 2: R-A motion roll-off. Computes roll-off scale from camera speed blended with measured speed.
		double ApplyRollOffRA(const DejudderCameraFrame& f, double measuredSpeedPx);

		// Stage 3: De-judder phase warp grid (CPU mirror). Evaluates phase-interpolated camera vectors on the
		// block grid and blends camera-labelled blocks with measured vectors; object / overlay / untrusted blocks
		// keep measured vectors unchanged. Off / late -> exact copy of measured vectors.
		void ApplyDejudderPhaseGrid(const DejudderCameraFrame& f, int gridW, int gridH, double blockSize,
			const std::vector<float>& measVx, const std::vector<float>& measVy, const std::vector<uint8_t>& trusted,
			std::vector<float>& outVx, std::vector<float>& outVy);

		// Stage 4: R-B camera/object split. At objectStrength < 1, objects moving relative to the camera move by
		// cam + objectStrength * (meas - cam); at objectStrength >= 1 or off/late, returns measured unchanged.
		void ApplyObjectSplitRB(const DejudderCameraFrame& f, double cx, double cy, float measuredVx, float measuredVy,
			float& outVx, float& outVy);

		// Canonical production stage runner: executes all four consumer stages in locked fixed ladder order:
		//   1. ApplyHiccup -> 2. ApplyRollOffRA -> 3. ApplyDejudderPhaseGrid -> 4. ApplyObjectSplitRB.
		// When config.enabled is false or `f` is inactive, leaves lastStageOrder empty and
		// stats.lastAnyStageApplied == false, and writes exact uncompensated inputs to `out`.
		void RunStages(const DejudderCameraFrame& f, const DejudderCameraStageInputs& in, DejudderCameraStageOutputs& out);

		// Single-call production frame runner: Prepare() followed by RunStages() in locked fixed ladder order.
		// When config.enabled is false, never queries `link`, leaves lastStageOrder empty and
		// stats.lastAnyStageApplied == false, writes exact uncompensated inputs to `out`, and emits empty StatusSuffix().
		DejudderCameraFrame RunFrame(const CameraLink::ICameraLink* link, uint64_t seq, double phase,
			const DejudderCameraStageInputs& in, DejudderCameraStageOutputs& out);

		// Visible status line when camera_use_dejudder is active (empty when off -> byte-identical status).
		std::string StatusSuffix() const;
	};
}
