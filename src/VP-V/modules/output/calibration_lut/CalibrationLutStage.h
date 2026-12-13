// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/lut.h>

// The projector calibration LUT applied BY VP as its last colour op (design freeze 2026-10-24;
// ADR-0013; barrier R1; slot output.calibration_lut).
//
// Why: libplacebo applies a normalized target LUT during colour management, BEFORE its
// PRE_OUTPUT hooks (renderer.c pass_output_target), so VP's LED measurement and compensation see
// projector codes instead of target light. The agreed order is ... LED measurement -> LED
// compensation -> black level -> calibration LUT -> dither. With calibration_lut_stage = vp the
// renderer stops handing the LUT to libplacebo and appends this hook as the last colour hook at
// PRE_OUTPUT. Its place after the user shaders and before the de-judder rendered-picture cache
// (so the de-judder extras show the LUT-mapped picture too) comes from the order the render path
// pushes the hooks; the registry's OrderSlotsInPlace only orders the slot hooks among themselves,
// so a pipeline_order that moves this (movable) slot can put it ahead of LED compensation.
//
// The LUT itself is applied with libplacebo's own pl_shader_custom_lut (the same sampling as
// libplacebo's target-LUT path). Values outside 0..1 (BTB/WTW carried by ExtendedRange, owner
// rule ADR-0002) are LUT-mapped at the clamped point and the excess is added through the LUT's
// edge slope per axis (bug hunt 2026-10-31 F2): the same extrapolation as libplacebo's path with
// ExtendedRange's late restore (LutExtrapolate), from a VP-owned copy of the LUT as a 3D texture.
// A LUT that cannot be carried (ExtendedRange::LutCarryable: shaper matrices, a side over 256) or
// a GPU without that texture keeps the excess unchanged (slope 1), counted in SlopeFallbacks().
//
// The default is calibration_lut_stage = auto (CF-1 FIX1 MUST 1): vp while the Dolby Vision trims or appearance
// run (they must act before the LUT), or while Dynamic Drive measures (CF-C LUT), else libplacebo (byte-identical to before).
namespace CalibrationLutStage
{
	class Hook
	{
	public:
		Hook();
		~Hook();
		Hook(const Hook&) = delete;
		Hook& operator=(const Hook&) = delete;

		// The LUT for this frame (nullptr = the hook does nothing and is not submitted).
		void SetLut(const pl_custom_lut* value);
		const pl_custom_lut* Lut() const { return lut; }
		const pl_hook* Get() const { return &hook; }
		unsigned long long Applied() const;
		unsigned long long Failures() const;
		// Frames whose BTB/WTW went through the LUT's edge slope / stayed at slope 1 (a LUT that
		// cannot be carried; the renderer can show it as a fallback).
		unsigned long long SlopeApplied() const;
		unsigned long long SlopeFallbacks() const;
		bool SlopeFallbackActive() const;
		size_t ClampedBoundarySlopes() const;
		// Frees the LUT texture (with the renderer's other GPU resources, before the GPU goes).
		void Release();
		void Release(pl_gpu liveGpu);

	private:
		static pl_hook_res Run(void* priv, const pl_hook_params* params);
		pl_hook_res Apply(const pl_hook_params* params);
		bool EnsureSlopeTexture(pl_gpu g);

		pl_hook hook{};
		const pl_custom_lut* lut = nullptr;
		pl_shader_obj state = nullptr;
		unsigned long long applied = 0;
		unsigned long long failures = 0;
		pl_gpu gpu = nullptr;
		pl_tex slopeTex = nullptr;           // the LUT as rgba32f 3D (its edge slope)
		const pl_custom_lut* slopeLut = nullptr;
		const float* slopeData = nullptr;
		uint64_t slopeSignature = 0;
		unsigned long long slopeApplied = 0;
		unsigned long long slopeFallbacks = 0;
		bool slopeFallbackActive = false; size_t clampedBoundarySlopes = 0;
	};
}
