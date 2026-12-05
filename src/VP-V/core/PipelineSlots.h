// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// The pipeline SLOT TABLE (design freeze 2026-10-24; barrier scan R2): every slot's id, name,
// designed order, hook point, status and origin. SlotRegistry.h builds the one registry on it;
// SlotContracts.h / OrderValidator.h add the reorder rules (see core/README.md).
//
// docs/design/slots.json is the authoritative slot list; this table mirrors its ids, order,
// hook point and status, and tools/check_module_manifests.py fails when the two disagree. Each
// slot's module doc is src/VP-V/modules/<unit>/<slot>/README.md.
//
// Why a table + registry: the order of VP's stages used to be implied by where code happened to run
// (three copies of the front-end chain, the output hook list assembled in four places). With
// one table, the order is data, the re-base/repair order can be swapped in one place once the
// round-2 A diagnostic decides it (ADR-0005), and "off" has one meaning everywhere:
//
//   A slot that is off, or that has no component yet (a placeholder), RUNS NO PASS and
//   REGISTERS NO HOOK. Its output is byte-identical to the slot not existing, at zero cost.
//   (A registered no-op libplacebo hook still forces pass boundaries, so it is not free.)
//
// Header-only and pure (no libplacebo, no Windows), C++14 (the test project): shared by the
// renderer and the tests.
namespace PipelineSlots
{
	enum class Side : uint8_t { Input, Processing, Output, Control };

	// Where a slot runs. Prepass = VP's own GPU passes on the source planes before libplacebo
	// samples them; PreOutput/Output = VP hooks handed to libplacebo at those stages.
	enum class HookPoint : uint8_t { Capture, Host, Prepass, Libplacebo, PreOutput, Output, Present };

	// Built = a real component exists; Partial = part of it exists; Placeholder = no component.
	enum class Status : uint8_t { Built, Partial, Placeholder };

	// Where the slot comes from, for the ORIGINAL PATHWAY baseline (ADR-0019): Upstream = Bill's
	// pathway as it was; Mixed = the slot exists upstream but VP added options inside it (it runs
	// in its UPSTREAM FORM in the baseline); Vp = a VP addition (bypassed in the baseline).
	enum class Origin : uint8_t { Upstream, Mixed, Vp };

	enum class Id : uint8_t
	{
		InputCapture, InputSignal, InputQueueTiming, InputSourceAnalysis, MotionEstimation,
		ScalingRebase, RepairEncoding, RepairDeband, RepairTextureRestore, ScalingRoute4k,
		ScalingRefine, ScalingChromaUpscale, MotionVectorDelivery, MotionConsumers, ScalingGeometry,
		ScalingOutput, ColourToneGamut, ColourExtendedRange, ColourSdrToneShape, ColourAppearance,
		DriveLedMeasure, DriveLedCompensation, DriveBlackLevel, OutputCalibrationLut, OutputDither,
		OutputPresentation, DriveProjectorControl, ControlNetRuntime, ControlDiagnostics, ControlConfig,
		// Appended (ids are append-only: StageAfter keys use uint8(slot id)); their pipeline position is `order`.
		ColourDmPre, ColourDmCurve, ColourDmTrims,
		ScalingShared,
		RepairTemporalDetail,   // FP4: the temporal-detail read path (order 75, before deband); the picture pass is not connected
		Count
	};

	struct Info
	{
		Id id;
		const char* name;   // slots.json id, "<unit>.<slot>"
		Side side;
		int order;          // pixel-path order; gaps of 10; >= 900 = outside the pixel path
		HookPoint hook;
		Status status;
		Origin origin;
	};

	// Keep one entry per line in this exact form: the drift check parses it.
	constexpr size_t kCount = static_cast<size_t>(Id::Count);

	inline const std::array<Info, kCount>& Slots()
	{
		static const std::array<Info, kCount> kSlots = { {
		{ Id::InputCapture, "input.capture", Side::Input, 10, HookPoint::Capture, Status::Built, Origin::Mixed },
		{ Id::InputSignal, "input.signal", Side::Input, 20, HookPoint::Host, Status::Built, Origin::Mixed },
		{ Id::InputQueueTiming, "input.queue_timing", Side::Input, 30, HookPoint::Host, Status::Built, Origin::Mixed },
		{ Id::InputSourceAnalysis, "input.source_analysis", Side::Input, 40, HookPoint::Host, Status::Partial, Origin::Mixed },
		{ Id::MotionEstimation, "motion.estimation", Side::Input, 50, HookPoint::Prepass, Status::Built, Origin::Vp },
		{ Id::ScalingRebase, "scaling.rebase", Side::Input, 60, HookPoint::Prepass, Status::Built, Origin::Vp },
		{ Id::RepairEncoding, "repair.encoding", Side::Input, 70, HookPoint::Prepass, Status::Placeholder, Origin::Vp },
		{ Id::RepairDeband, "repair.deband", Side::Input, 80, HookPoint::Prepass, Status::Built, Origin::Vp },
		{ Id::RepairTextureRestore, "repair.texture_restore", Side::Input, 90, HookPoint::Prepass, Status::Built, Origin::Vp },
		{ Id::ScalingRoute4k, "scaling.route_4k", Side::Input, 125, HookPoint::Prepass, Status::Built, Origin::Vp },
		{ Id::ScalingRefine, "scaling.refine", Side::Input, 127, HookPoint::Prepass, Status::Placeholder, Origin::Vp },
		{ Id::ScalingChromaUpscale, "scaling.chroma_upscale", Side::Input, 120, HookPoint::Prepass, Status::Placeholder, Origin::Vp },
		{ Id::MotionVectorDelivery, "motion.vector_delivery", Side::Processing, 130, HookPoint::Host, Status::Partial, Origin::Vp },
		{ Id::MotionConsumers, "motion.consumers", Side::Processing, 140, HookPoint::Prepass, Status::Built, Origin::Vp },
		{ Id::ScalingGeometry, "scaling.geometry", Side::Processing, 150, HookPoint::Libplacebo, Status::Built, Origin::Mixed },
		{ Id::ScalingOutput, "scaling.output", Side::Processing, 160, HookPoint::Libplacebo, Status::Partial, Origin::Mixed },
		{ Id::ColourToneGamut, "colour.tone_gamut", Side::Processing, 170, HookPoint::Libplacebo, Status::Built, Origin::Upstream },
		{ Id::ColourExtendedRange, "colour.extended_range", Side::Processing, 175, HookPoint::Libplacebo, Status::Built, Origin::Vp },
		{ Id::ColourSdrToneShape, "colour.sdr_tone_shape", Side::Output, 200, HookPoint::PreOutput, Status::Built, Origin::Vp },
		{ Id::ColourAppearance, "colour.appearance", Side::Output, 210, HookPoint::PreOutput, Status::Built, Origin::Vp },
		{ Id::DriveLedMeasure, "drive.led_measure", Side::Output, 220, HookPoint::PreOutput, Status::Built, Origin::Vp },
		{ Id::DriveLedCompensation, "drive.led_compensation", Side::Output, 230, HookPoint::PreOutput, Status::Built, Origin::Vp },
		{ Id::DriveBlackLevel, "drive.black_level", Side::Output, 240, HookPoint::PreOutput, Status::Placeholder, Origin::Vp },
		{ Id::OutputCalibrationLut, "output.calibration_lut", Side::Output, 250, HookPoint::PreOutput, Status::Partial, Origin::Mixed },
		{ Id::OutputDither, "output.dither", Side::Output, 260, HookPoint::Output, Status::Built, Origin::Mixed },
		{ Id::OutputPresentation, "output.presentation", Side::Output, 270, HookPoint::Present, Status::Built, Origin::Mixed },
		{ Id::DriveProjectorControl, "drive.projector_control", Side::Control, 900, HookPoint::Host, Status::Built, Origin::Vp },
		{ Id::ControlNetRuntime, "control.net_runtime", Side::Control, 910, HookPoint::Host, Status::Placeholder, Origin::Vp },
		{ Id::ControlDiagnostics, "control.diagnostics", Side::Control, 920, HookPoint::Host, Status::Partial, Origin::Mixed },
		{ Id::ControlConfig, "control.config", Side::Control, 930, HookPoint::Host, Status::Partial, Origin::Mixed },
		{ Id::ColourDmPre, "colour.dm_pre", Side::Input, 85, HookPoint::Host, Status::Built, Origin::Vp },
		{ Id::ColourDmCurve, "colour.dm_curve", Side::Processing, 172, HookPoint::Libplacebo, Status::Built, Origin::Vp },
		{ Id::ColourDmTrims, "colour.dm_trims", Side::Output, 205, HookPoint::PreOutput, Status::Built, Origin::Vp },
		{ Id::ScalingShared, "scaling.shared", Side::Input, 129, HookPoint::Host, Status::Placeholder, Origin::Vp },
		{ Id::RepairTemporalDetail, "repair.temporal_detail", Side::Input, 75, HookPoint::Prepass, Status::Placeholder, Origin::Vp },
		} };
		return kSlots;
	}


	inline const Info& Get(Id id) { return Slots()[static_cast<size_t>(id)]; }

	// Id::Count when the name is not a slot.
	inline Id FromName(const char* name)
	{
		for (const Info& info : Slots())
			if (name && std::strcmp(name, info.name) == 0)
				return info.id;
		return Id::Count;
	}

	// The input-side slots that transform the picture once per source frame (barrier B3): the
	// entrance stage list runs exactly these, in effective order.
	inline bool IsEntranceStage(Id id)
	{
		const Info& info = Get(id);
		return info.side == Side::Input && info.hook == HookPoint::Prepass && id != Id::MotionEstimation;
	}

	inline std::vector<Id> DefaultOrder()
	{
		std::vector<Id> order;
		for (const Info& info : Slots())
			order.push_back(info.id);
		// Ids are append-only, so the designed order is the `order` field, not the table position.
		std::stable_sort(order.begin(), order.end(), [](Id a, Id b) { return Get(a).order < Get(b).order; });
		return order;
	}
}
