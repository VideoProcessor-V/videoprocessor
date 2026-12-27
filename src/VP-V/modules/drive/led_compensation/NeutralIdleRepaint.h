// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/colorspace.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/colorspace.h>
#include <libplacebo/shaders/dithering.h>
#include <libplacebo/shaders/sampling.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace LedDrive
{
	struct NeutralIdleRepaintResult
	{
		bool paintedPicture = false;
		bool clearedBlack = false;
		int dstX0 = 0;
		int dstY0 = 0;
		int dstX1 = 0;
		int dstY1 = 0;
		std::string fallbackReason;
	};

	// Must-Fix #3 (F131): Repaint the cached pre-compensation picture (captured at PL_HOOK_PRE_OUTPUT,
	// before range encoding and dithering) strictly into the stored target crop on a black backbuffer,
	// applying target range encoding (e.g. limited 16..235 / 64..940) and integer-target dithering.
	// Never stretches across letterbox/pillarbox bars or 16:10 output.
	inline NeutralIdleRepaintResult PaintNeutralIdleTarget(
		pl_gpu gpu,
		pl_tex srcTex,
		bool srcValid,
		pl_gpu srcGpu,
		const pl_rect2df& targetCrop,
		const pl_color_repr& targetRepr,
		bool targetValid,
		pl_tex dstTex,
		pl_frame& target)
	{
		NeutralIdleRepaintResult out;
		if (!gpu || !dstTex)
		{
			out.fallbackReason = "gpu or target texture missing";
			return out;
		}

		// Must-Fix #3 (F131): validate ALL source/target/crop/shader preconditions strictly BEFORE
		// clearing the target so a missing/invalid pre-comp picture never wipes a paused frame to black.
		if (!srcValid || !srcTex || srcGpu != gpu || !targetValid ||
			!srcTex->params.sampleable || !srcTex->params.format ||
			srcTex->params.w <= 0 || srcTex->params.h <= 0 ||
			!dstTex->params.renderable || !dstTex->params.format ||
			dstTex->params.w <= 0 || dstTex->params.h <= 0)
		{
			out.fallbackReason = "pre-comp picture or target metadata unavailable for encoded crop repaint";
			return out;
		}
		if (!std::isfinite(targetCrop.x0) || !std::isfinite(targetCrop.y0) ||
			!std::isfinite(targetCrop.x1) || !std::isfinite(targetCrop.y1))
		{
			out.fallbackReason = "stored target crop is non-finite";
			return out;
		}

		const int dstW = dstTex->params.w;
		const int dstH = dstTex->params.h;
		const int x0 = (std::max)(0, (std::min)(dstW, static_cast<int>(std::lround((std::min)(targetCrop.x0, targetCrop.x1)))));
		const int y0 = (std::max)(0, (std::min)(dstH, static_cast<int>(std::lround((std::min)(targetCrop.y0, targetCrop.y1)))));
		const int x1 = (std::max)(0, (std::min)(dstW, static_cast<int>(std::lround((std::max)(targetCrop.x0, targetCrop.x1)))));
		const int y1 = (std::max)(0, (std::min)(dstH, static_cast<int>(std::lround((std::max)(targetCrop.y0, targetCrop.y1)))));
		if (x1 <= x0 || y1 <= y0)
		{
			out.fallbackReason = "stored target crop is empty after clamping";
			return out;
		}

		pl_dispatch dp = pl_dispatch_create(gpu->log, gpu);
		if (!dp)
		{
			out.fallbackReason = "pl_dispatch_create failed for neutral idle repaint";
			return out;
		}

		pl_shader sh = pl_dispatch_begin(dp);
		if (!sh)
		{
			pl_dispatch_destroy(&dp);
			out.fallbackReason = "pl_dispatch_begin failed for neutral idle repaint";
			return out;
		}

		pl_sample_src ssrc{};
		ssrc.tex = srcTex;
		ssrc.rect = { 0.0f, 0.0f, static_cast<float>(srcTex->params.w), static_cast<float>(srcTex->params.h) };
		ssrc.components = (std::min)((std::max)(srcTex->params.format->num_components, 1), 4);
		ssrc.new_w = x1 - x0;
		ssrc.new_h = y1 - y0;

		const bool sameSize = (srcTex->params.w == (x1 - x0)) && (srcTex->params.h == (y1 - y0));
		const bool canLinear = (srcTex->params.format->caps & PL_FMT_CAP_LINEAR) != 0;
		const bool sampled = (sameSize || !canLinear)
			? pl_shader_sample_nearest(sh, &ssrc)
			: pl_shader_sample_bilinear(sh, &ssrc);
		if (!sampled)
		{
			pl_dispatch_abort(dp, &sh);
			pl_dispatch_destroy(&dp);
			out.fallbackReason = "pl_shader_sample failed for neutral idle repaint";
			return out;
		}

		const int fmtBits = (dstTex->params.format && dstTex->params.format->component_depth[0] > 0)
			? dstTex->params.format->component_depth[0]
			: 8;
		const int sampleBits = targetRepr.bits.sample_depth > 0 ? targetRepr.bits.sample_depth : fmtBits;
		const int colorBits = targetRepr.bits.color_depth > 0 ? targetRepr.bits.color_depth : sampleBits;

		pl_color_repr encRepr = targetRepr;
		pl_color_repr_normalize(&encRepr);
		if (ssrc.components < 4)
			encRepr.alpha = PL_ALPHA_NONE;
		pl_shader_encode_color(sh, &encRepr);

		const bool dstIsFloat = dstTex->params.format->type == PL_FMT_FLOAT;
		if (!dstIsFloat && colorBits >= 1 && colorBits <= 16)
		{
			// Fixed-function ordered dither requires no LUT allocation or slow blue-noise build on an idle event.
			pl_dither_params ditherParams = pl_dither_default_params;
			ditherParams.method = PL_DITHER_ORDERED_FIXED;
			ditherParams.temporal = false;
			pl_shader_dither(sh, colorBits, nullptr, &ditherParams);
		}

		// Must-Fix #4 (F131): the swapchain target's repr is full or PL_COLOR_LEVELS_UNKNOWN (empty).
		// Copy targetRepr into target.repr BEFORE pl_frame_clear so bars encode to limited black (16)
		// instead of full black (0) when target output is limited range.
		// pl_frame_clear adjusts the clear color for target.repr (including PL_COLOR_LEVELS_LIMITED,
		// color_depth, sample_depth, and bit_shift); pass nominal full-range black to avoid double-encoding
		// limited-range black (16/255 -> ~30/255).
		target.repr = targetRepr;
		const float black[3] = { 0.0f, 0.0f, 0.0f };
		pl_frame_clear(gpu, &target, black);
		out.clearedBlack = true;
		out.dstX0 = x0;
		out.dstY0 = y0;
		out.dstX1 = x1;
		out.dstY1 = y1;

		pl_dispatch_params dpParams{};
		dpParams.shader = &sh;
		dpParams.target = dstTex;
		dpParams.rect = { x0, y0, x1, y1 };
		const bool ok = pl_dispatch_finish(dp, &dpParams);
		pl_dispatch_destroy(&dp);
		if (!ok)
		{
			out.fallbackReason = "pl_dispatch_finish failed for neutral idle repaint";
			return out;
		}
		out.paintedPicture = true;
		return out;
	}
}
