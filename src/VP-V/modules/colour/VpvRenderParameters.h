// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <vprenderer/LibplaceboRenderParameters.h>
#include <libplacebo/renderer.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <string>

namespace Vpv
{
	namespace RenderParameters
	{
		// VP-V post-build projection overrides layered on top of Bill's untouched
		// LibplaceboRenderParameters::Build and ApplyDisplayBitDepth. Inactive
		// (active == false) or Original pathway (originalPathway == true) leaves
		// Bill's output 100% byte-identical to upstream v2.0.11-beta.
		struct Overrides
		{
			bool active = false;
			bool originalPathway = false;
			int saturation = 0;
			bool debandGrain = false;
			pl_color_adjustment* colorAdjustmentStorage = nullptr;
		};

		// Mirrors upstream LibplaceboRenderParameters Upscaler() mapping so VP-V can
		// project chroma_upscaler onto pl_render_params::plane_upscaler without
		// modifying Bill's LibplaceboRenderParameters.cpp.
		inline const char* BillChromaUpscalerExport(const std::string& upscaler) noexcept
		{
			if (upscaler == "none") return nullptr;
			if (upscaler == "nearest") return "pl_filter_nearest";
			if (upscaler == "oversample") return "pl_filter_oversample";
			if (upscaler == "gaussian") return "pl_filter_gaussian";
			if (upscaler == "catmull_rom") return "pl_filter_catmull_rom";
			if (upscaler == "lanczos") return "pl_filter_lanczos";
			if (upscaler == "ewa_lanczos") return "pl_filter_ewa_lanczos";
			if (upscaler == "ewa_lanczos4sharpest") return "pl_filter_ewa_lanczos4sharpest";
			if (upscaler == "bicubic") return "pl_filter_bicubic";
			if (upscaler == "bilinear") return "pl_filter_bilinear";
			return "pl_filter_ewa_lanczossharp";
		}

		inline const pl_filter_config* ReadLibplaceboFilter(
			const char* exportName,
			std::string& error)
		{
			if (!exportName)
				return nullptr;
#if defined(VP_LIBPLACEBO_BETA)
			HMODULE module = GetModuleHandleW(L"libplacebo-388.dll");
#else
			HMODULE module = GetModuleHandleW(L"libplacebo-360.dll");
#endif
			if (!module)
			{
				error = "libplacebo runtime was not preloaded";
				return nullptr;
			}
			const pl_filter_config* value = reinterpret_cast<const pl_filter_config*>(
				GetProcAddress(module, exportName));
			if (!value)
			{
				error = std::string("libplacebo runtime is missing data export ") + exportName;
				return nullptr;
			}
			return value;
		}

		inline bool ApplyBillChromaUpscaler(
			const std::string& billChromaUpscaler,
			pl_render_params& renderParams,
			std::string& error)
		{
			if (billChromaUpscaler == "none")
			{
				renderParams.plane_upscaler = nullptr;
				return true;
			}
			const char* chromaExport = BillChromaUpscalerExport(billChromaUpscaler);
			if (!chromaExport)
			{
				error = "libplacebo runtime is missing data export (null chroma upscaler)";
				return false;
			}
			renderParams.plane_upscaler = ReadLibplaceboFilter(chromaExport, error);
			return renderParams.plane_upscaler != nullptr;
		}

		// VP-V saturation projection onto pl_color_adjustment (moved off Bill's
		// LibplaceboRenderParameters::Settings/Projection so Bill's header stays untouched).
		inline void ApplySaturation(
			int saturation,
			pl_color_adjustment& adjustment,
			pl_render_params& renderParams)
		{
			if (saturation == 0)
			{
				renderParams.color_adjustment = nullptr;
				return;
			}
			adjustment = pl_color_adjustment_neutral;
			adjustment.saturation = 1.0f + static_cast<float>(saturation) / 100.0f;
			renderParams.color_adjustment = &adjustment;
		}

		// A 16-bit (or deeper) display surface on D3D11 is floating point (R16G16B16A16_FLOAT):
		// no integer codes to dither to, so VP-V preserves its full bit encoding instead of
		// quantizing it to display_bit_depth (e.g. 8-bit or 10-bit). Call on VP-V pathway only.
		inline void ApplyDisplayBitDepthOverride(
			const std::string& displayBitDepth,
			pl_color_repr& targetRepresentation) noexcept
		{
			if (displayBitDepth != "8" && displayBitDepth != "10")
				return;
			const int sampleDepth = targetRepresentation.bits.sample_depth;
			if (sampleDepth >= 16)
			{
				targetRepresentation.bits.color_depth = sampleDepth;
				targetRepresentation.bits.bit_shift = 0;
			}
		}

		// Applies a resolved output bit depth (from OutputDepthPolicy::Resolve) to a libplacebo
		// target representation on the VP-V pathway while preserving:
		//  1. Float / >= 16-bit surfaces (R16G16B16A16_FLOAT) are never quantized to 8/10/12-bit.
		//  2. Integer surfaces enforce color_depth <= sample_depth (SigmaDeltaDomain contract)
		//     with MSB-aligned bit_shift = sample_depth - color_depth (matching libplacebo).
		inline void ApplyResolvedOutputDepth(
			int resolvedColorBits,
			pl_color_repr& targetRepresentation) noexcept
		{
			const int sampleDepth = targetRepresentation.bits.sample_depth;
			if (sampleDepth <= 0)
				return;
			if (sampleDepth >= 16)
			{
				targetRepresentation.bits.color_depth = sampleDepth;
				targetRepresentation.bits.bit_shift = 0;
				return;
			}
			if (resolvedColorBits <= 0)
				return;
			const int effectiveDepth = resolvedColorBits < sampleDepth
				? resolvedColorBits
				: sampleDepth;
			targetRepresentation.bits.color_depth = effectiveDepth;
			targetRepresentation.bits.bit_shift = sampleDepth - effectiveDepth;
		}

		// Applies VP-V's 4 pl_render_params post-build overrides (plane_upscaler,
		// Beta output_fbo_float32, deband grain zeroing, and saturation color_adjustment).
		// Returns true with zero mutations when !ov.active || ov.originalPathway.
		inline bool ApplyPostBuild(
			const std::string& chromaUpscaler,
			const Overrides& ov,
			pl_render_params& renderParams,
			pl_deband_params& debandParams,
			std::string& error)
		{
			if (!ov.active || ov.originalPathway)
				return true;
			const char* chromaExport = (chromaUpscaler == "upscaler" || chromaUpscaler == "none")
				? nullptr
				: (chromaUpscaler == "auto"
					? "pl_filter_catmull_rom"
					: BillChromaUpscalerExport(chromaUpscaler));
			renderParams.plane_upscaler =
				chromaExport ? ReadLibplaceboFilter(chromaExport, error) : nullptr;
			if (chromaExport && !renderParams.plane_upscaler)
				return false;
#if defined(VP_LIBPLACEBO_BETA)
			renderParams.output_fbo_float32 = true;
#endif
			if (!ov.debandGrain && renderParams.deband_params)
			{
				if (renderParams.deband_params != &debandParams)
					debandParams = *renderParams.deband_params;
				debandParams.grain = 0.0f;
				renderParams.deband_params = &debandParams;
			}
			if (ov.saturation != 0)
			{
				// SCO-O-7: no thread_local fallback (renderParams would point into another thread's TLS).
				if (!ov.colorAdjustmentStorage)
				{
					error = "saturation needs colour adjustment storage";
					return false;
				}
				ApplySaturation(ov.saturation, *ov.colorAdjustmentStorage, renderParams);
			}
			else
			{
				renderParams.color_adjustment = nullptr;
			}
			return true;
		}

		// Runs Bill's untouched LibplaceboRenderParameters::Build followed by ApplyPostBuild.
		// Handles VP-V's chromaUpscaler=="none" cleanly without mutating Bill's Build.
		inline bool BuildWithOverrides(
			const LibplaceboRenderParameters::Settings& settings,
			bool hasDisplayLut,
			const Overrides& ov,
			LibplaceboRenderParameters::Projection& projection,
			std::string& error)
		{
			const bool vpvActive = ov.active && !ov.originalPathway;
			if (vpvActive && settings.chromaUpscaler == "none")
			{
				LibplaceboRenderParameters::Settings billSettings = settings;
				billSettings.chromaUpscaler = "auto";
				if (!LibplaceboRenderParameters::Build(billSettings, hasDisplayLut, projection, error))
					return false;
			}
			else
			{
				if (!LibplaceboRenderParameters::Build(settings, hasDisplayLut, projection, error))
					return false;
			}
			return ApplyPostBuild(
				settings.chromaUpscaler,
				ov,
				projection.renderParams,
				projection.debandParams,
				error);
		}
	}
}
