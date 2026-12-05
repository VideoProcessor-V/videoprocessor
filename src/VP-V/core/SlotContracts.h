// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "PipelineSlots.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// What each pipeline slot NEEDS and GIVES, for reorderable modules (owner 2026-10-24, ADR-0021).
// Read with OrderValidator.h (which uses these contracts to accept or reject an order) and
// SlotRegistry.h (which holds the order the renderer follows).
namespace PipelineSlots
{
	// ---------------------------------------------------------------------------------------
	// REORDERABLE MODULES (owner 2026-10-24, ADR-0021). The order is DATA: the designed order
	// (the table above) is the default; a custom order permutes slots within their ZONE. Each
	// slot declares what it needs and what it gives (resolution domain, light/colour domain,
	// plane layout, vectors, "must see the original frame") plus hard precede rules; Validate()
	// accepts or rejects a whole order with a plain reason, and an invalid order never runs.
	// Net fingerprints include UpstreamKey(), so moving a module changes the key of every
	// module after it and a dependent net bypasses VISIBLY ("Fallbacks engaged").
	// ---------------------------------------------------------------------------------------

	// Zones a slot may never leave. Host slots are outside the pixel path (fixed). Libplacebo-
	// internal slots run where libplacebo's stages put them (fixed: its hooks allow no move).
	enum class Zone : uint8_t { Host, FrontEnd, Libplacebo, OutputHooks, Quantise, Present };

	inline Zone ZoneOf(Id id)
	{
		switch (Get(id).hook)
		{
		case HookPoint::Prepass: return Zone::FrontEnd;
		case HookPoint::Libplacebo: return Zone::Libplacebo;
		case HookPoint::PreOutput: return Zone::OutputHooks;
		case HookPoint::Output: return Zone::Quantise;
		case HookPoint::Present: return Zone::Present;
		default: return Zone::Host;
		}
	}

	// Domains as bit sets: a slot NEEDS one of the set bits and GIVES one value (0 = unchanged).
	namespace Res { constexpr uint8_t Delivered = 1, Encoded = 2, Processing = 4, Output = 8, Any = 15; }
	namespace Light { constexpr uint8_t Source = 1, Target = 2, Codes = 4, Any = 7; }
	namespace Layout { constexpr uint8_t Subsampled = 1, Full = 2, Any = 3; }

	struct Contract
	{
		uint8_t needRes = Res::Any, needLight = Light::Any, needLayout = Layout::Any;
		uint8_t giveRes = 0, giveLight = 0, giveLayout = 0;
		bool needsVectors = false;   // reads motion vectors (motion.estimation must come first)
		bool givesVectors = false;
		bool needsOriginal = false;  // must see the untouched delivered frame
		bool modifies = false;       // changes the picture
		bool movable = true;         // may move within its zone
		bool stateful = false;                 // holds cross-frame temporal/history state (GAP G19 / SKELETON #90)
		bool frameVaryingParams = false;       // applies frame-varying tone/gain/trim parameters
		bool allowAfterFrameVarying = false;   // documented architectural exception downstream of a frame-varying stage
		const char* statefulExceptionReason = nullptr; // mandatory non-empty rationale when allowAfterFrameVarying is true
	};

	inline Contract ContractOf(Id id)
	{
		Contract c;
		const uint8_t inputRes = Res::Delivered | Res::Encoded;
		switch (id)
		{
		case Id::MotionEstimation:
		c.needsOriginal = true;
		c.givesVectors = true;
		break;
		case Id::ScalingRebase:
		c.needRes = Res::Delivered;
		c.giveRes = Res::Encoded;
		c.modifies = true;
		break;
		case Id::RepairEncoding: // A_motion's vectors are optional (A_single)
		c.needRes = inputRes;
		c.modifies = true;
		break;
		case Id::RepairDeband:
		c.needRes = inputRes;
		c.modifies = true;
		break;
		case Id::RepairTextureRestore:
		c.needRes = inputRes;
		c.needsVectors = true;
		c.modifies = true;
		c.stateful = true;
		break;
		case Id::ScalingRoute4k:
		c.needRes = inputRes;
		c.giveRes = Res::Processing;
		c.modifies = true;
		break;
		case Id::ScalingRefine:
		c.needRes = Res::Processing;
		c.modifies = true;
		break;
		case Id::ScalingChromaUpscale:
		c.needLayout = Layout::Subsampled;
		c.giveLayout = Layout::Full;
		c.modifies = true;
		break;
		case Id::MotionConsumers:
		c.needsVectors = true;
		c.modifies = true;
		c.movable = false;
		c.stateful = true;
		break;
		case Id::ColourSdrToneShape:
			c.needLight = Light::Target;
			c.modifies = true;
			c.frameVaryingParams = true;
			break;
		case Id::ColourAppearance:
			c.needLight = Light::Target;
			c.modifies = true;
			c.frameVaryingParams = true;
			break;
		case Id::DriveLedMeasure:
			c.needLight = Light::Target;
			c.modifies = false;
			c.stateful = true;
			c.allowAfterFrameVarying = true;
			c.statefulExceptionReason = "LED measurement tracks the post-tone/appearance target picture by design to drive the backlight";
			break;
		case Id::DriveLedCompensation:
			c.needLight = Light::Target;
			c.modifies = true;
			c.frameVaryingParams = true;
			break;
		case Id::DriveBlackLevel:
			c.needLight = Light::Target;
			c.modifies = true;
			break;
		// DV display mapping: dm_pre is built (CF-DV P5: post-decode I-only DV debander, fixed in its zone).
		// dm_curve and dm_trims are built (CF-1 P3): they work on target light and change the picture.
		case Id::ColourDmPre:
		c.modifies = true;
		c.movable = false;
		break;
		case Id::ColourDmCurve:
		c.needLight = Light::Target;
		c.modifies = true;
		c.movable = false;
		c.frameVaryingParams = true;
		break;
		case Id::ColourDmTrims:
		c.needLight = Light::Target;
		c.modifies = true;
		c.movable = true;
		c.frameVaryingParams = true;
		break;
		case Id::OutputCalibrationLut:
		c.needLight = Light::Target;
		c.giveLight = Light::Codes;
		c.modifies = true;
		break;
		default:
			// Host, libplacebo-internal, quantiser and presentation slots stay where they are.
			c.movable = false;
			if (id == Id::ColourToneGamut)
				c.frameVaryingParams = true;
			if (id == Id::OutputDither)
			{
				c.stateful = true;
				c.allowAfterFrameVarying = true;
				c.statefulExceptionReason = "sigma-delta temporal dither carries quantisation error across frames at the final output domain by design";
			}
			// Fail safe (net-runner audit 2026-10-24): a slot changes the picture unless it is known
			// not to. Net fingerprints compare only picture-changing upstream slots, so a wrong "no"
			// could hide a changed pipeline; a wrong "yes" only bypasses a net visibly.
			switch (id)
			{
			case Id::InputCapture: case Id::InputSignal: case Id::InputQueueTiming: case Id::InputSourceAnalysis:
			case Id::ScalingShared:   // function-only scaler unit, no caller yet: changes no picture
			case Id::RepairTemporalDetail:   // FP4: the read path only (shadow); the picture pass is not connected, so it changes no picture
			case Id::MotionVectorDelivery: case Id::OutputPresentation: case Id::DriveProjectorControl:
			case Id::ControlNetRuntime: case Id::ControlDiagnostics: case Id::ControlConfig:
				break;
			default:
				c.modifies = true;
				break;
			}
			break;
		}
		return c;
	}

	// Hard precede rules beyond the domains: first must run before second.
	struct Precede { Id first, second; const char* why; };
	inline const std::array<Precede, 5>& HardRules()
	{
		static const std::array<Precede, 5> rules = { {
			{ Id::DriveLedMeasure, Id::DriveLedCompensation, "the LED compensation uses the measurement of the same picture" },
			{ Id::DriveLedCompensation, Id::DriveBlackLevel, "black level corrects the floor after the LED compensation" },
			{ Id::ColourSdrToneShape, Id::ColourAppearance, "Stage 13 adapts the SDR-shaped picture (delta 13 first)" },
			{ Id::ColourDmTrims, Id::ColourAppearance, "the DV display-mapping trims shape the picture before Stage 13 adapts it" },
			{ Id::ColourAppearance, Id::DriveLedMeasure, "Stage 13 changes the picture, so the LED measurement must see its result" },
		} };
		return rules;
	}
}
