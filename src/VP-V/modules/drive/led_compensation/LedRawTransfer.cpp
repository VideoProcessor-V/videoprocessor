// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "LedRawTransfer.h"

#include <VP-V/modules/colour/display_mapping/DvMath.h>
#include <libplacebo/tone_mapping.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace LedDrive
{
	namespace
	{
		double GammaOf(pl_color_transfer transfer)
		{
			switch (transfer)
			{
			case PL_COLOR_TRC_LINEAR: return 1.0;
			case PL_COLOR_TRC_GAMMA18:
			case PL_COLOR_TRC_PRO_PHOTO: return 1.8;
			case PL_COLOR_TRC_GAMMA20: return 2.0;
			case PL_COLOR_TRC_GAMMA22: return 2.2;
			case PL_COLOR_TRC_GAMMA26:
			case PL_COLOR_TRC_ST428: return 2.6;
			case PL_COLOR_TRC_GAMMA28: return 2.8;
			default: return 2.4; // BT.1886 and anything unlisted
			}
		}

		// SDR signal (0..1) to nits between the space's black and white, as
		// libplacebo does: BT.1886 with its black offset, the others scaled
		// from black to white.
		double SdrToNits(pl_color_transfer transfer, double x, double black, double white)
		{
			if (transfer == PL_COLOR_TRC_BT_1886)
			{
				const double lw = std::pow(std::max(white, 0.0), 1.0 / 2.4), lb = std::pow(std::max(black, 0.0), 1.0 / 2.4);
				const double span = std::max(lw - lb, 1e-6);
				const double a = std::pow(span, 2.4), b = lb / span;
				return a * std::pow(std::max(x + b, 0.0), 2.4);
			}
			const double relative = transfer == PL_COLOR_TRC_SRGB ?
				(x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4)) :
				std::pow(x, GammaOf(transfer));
			return black + (white - black) * relative;
		}

		double PqToNits(double x)
		{
			return DvMath::NitsFromPq(x);
		}

		double NitsToPq(double nits)
		{
			// Preserve [0, 10000] nit clamping (including NaN -> 0 and +Inf -> 10000) before DvMath::PqFromNits.
			const double clamped = !(nits > 0.0) ? 0.0 : (nits > 10000.0 ? 10000.0 : nits);
			return DvMath::PqFromNits(clamped);
		}

		// ITU-R BT.2100-2 Table 5 Note 5f system gamma + libplacebo pl_signal_black lift:
		// gamma = 1.2 * 1.111^log2(L_W / 1000), reducing identically to 1.2 at L_W = 1000 nits.
		void HlgSystemParams(double black, double white, double& outPeak, double& outGamma, double& outBeta)
		{
			outPeak = (std::isfinite(white) && white > 1e-6) ? white : static_cast<double>(PL_COLOR_HLG_PEAK);
			outGamma = 1.2 * std::pow(1.111, std::log2(std::max(outPeak, 1.0) / static_cast<double>(PL_COLOR_HLG_PEAK)));
			const double sigBlack = (std::isfinite(black) && black > static_cast<double>(PL_COLOR_HDR_BLACK)) ? black : 0.0;
			outBeta = (sigBlack > 0.0 && sigBlack < outPeak)
				? std::sqrt(3.0 * std::pow(sigBlack / outPeak, 1.0 / outGamma))
				: 0.0;
		}

		double HlgToNits(double x, double black, double white)
		{
			const double a = 0.17883277, b = 0.28466892, c = 0.55991073;
			double peak = 1000.0, gamma = 1.2, beta = 0.0;
			HlgSystemParams(black, white, peak, gamma, beta);
			const double xb = (1.0 - beta) * std::max(x, 0.0) + beta;
			const double scene = xb <= 0.5 ? (xb * xb / 3.0) : ((std::exp((xb - c) / a) + b) / 12.0);
			return peak * std::pow(std::max(scene, 0.0), gamma);
		}

		// Exact inverse of HlgToNits for arbitrary (black, white) display bounds (ITU-R BT.2100 Note 5f).
		double NitsToHlg(double nits, double black, double white)
		{
			const double a = 0.17883277, b = 0.28466892, c = 0.55991073;
			double peak = 1000.0, gamma = 1.2, beta = 0.0;
			HlgSystemParams(black, white, peak, gamma, beta);
			const double norm = !(nits > 0.0) ? 0.0 : std::min(nits / peak, 1.0);
			const double scene = std::pow(norm, 1.0 / gamma);
			const double raw = scene <= (1.0 / 12.0) ? std::sqrt(3.0 * scene) : (a * std::log(12.0 * scene - b) + c);
			return beta < (1.0 - 1e-9) ? std::max(0.0, std::min((raw - beta) / (1.0 - beta), 1.0)) : 0.0;
		}

		// Nits back to the target signal, the inverse of the transfer functions above.
		double NitsToSignal(pl_color_transfer transfer, double nits, double black, double white)
		{
			if (transfer == PL_COLOR_TRC_PQ)
				return NitsToPq(nits);
			if (transfer == PL_COLOR_TRC_HLG)
				return NitsToHlg(nits, black, white);
			if (transfer == PL_COLOR_TRC_BT_1886)
			{
				const double lw = std::pow(std::max(white, 0.0), 1.0 / 2.4), lb = std::pow(std::max(black, 0.0), 1.0 / 2.4);
				const double span = std::max(lw - lb, 1e-6);
				const double a = std::pow(span, 2.4), b = lb / span;
				return std::max(0.0, std::min(std::pow(std::max(nits, 0.0) / a, 1.0 / 2.4) - b, 1.0));
			}
			const double v = std::max(0.0, std::min((nits - black) / std::max(white - black, 1e-9), 1.0));
			if (transfer == PL_COLOR_TRC_SRGB)
				return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
			return std::pow(v, 1.0 / GammaOf(transfer));
		}

		float LegacyToneMapParam(const pl_color_map_params* colorMap)
		{
			if (!colorMap)
				return 0.0f;
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4996)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
			const float p = colorMap->tone_mapping_param;
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
			return std::isfinite(p) ? p : 0.0f;
		}

		void SetLegacyToneMapParam(pl_tone_map_params& toneMap, float param)
		{
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4996)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
			toneMap.param = param;
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
		}

		void Infer(const pl_color_space& sourceIn, const pl_color_space& targetIn,
			const pl_color_map_params* colorMap,
			pl_color_space& source, pl_color_space& target,
			float range[4], float& outInputAvg, float srcEotfRange[2])
		{
			source = sourceIn;
			target = targetIn;
			pl_color_space_infer_map(&source, &target);

			// Tone-map nominal bounds follow pl_shader_color_map_ex: source uses colorMap->metadata
			// (with out_avg populated for scene_avg / DV L1 avg_pq_y), target uses PL_HDR_METADATA_HDR10.
			pl_nominal_luma_params srcLuma{};
			srcLuma.metadata = colorMap ? colorMap->metadata : PL_HDR_METADATA_ANY;
			srcLuma.scaling = PL_HDR_NITS;
			srcLuma.color = &source;
			srcLuma.out_min = &range[0];
			srcLuma.out_max = &range[1];
			outInputAvg = 0.0f;
			srcLuma.out_avg = &outInputAvg;
			pl_color_space_nominal_luma_ex(&srcLuma);

			// EOTF nominal bounds follow pl_color_linearize (PL_HDR_METADATA_HDR10 static mastering bounds).
			pl_nominal_luma_params srcEotf{};
			srcEotf.metadata = PL_HDR_METADATA_HDR10;
			srcEotf.scaling = PL_HDR_NITS;
			srcEotf.color = &source;
			srcEotf.out_min = &srcEotfRange[0];
			srcEotf.out_max = &srcEotfRange[1];
			pl_color_space_nominal_luma_ex(&srcEotf);

			pl_nominal_luma_params dstLuma{};
			dstLuma.metadata = PL_HDR_METADATA_HDR10;
			dstLuma.scaling = PL_HDR_NITS;
			dstLuma.color = &target;
			dstLuma.out_min = &range[2];
			dstLuma.out_max = &range[3];
			pl_color_space_nominal_luma_ex(&dstLuma);
		}

		void Hash(uint64_t& hash, const void* data, size_t size)
		{
			const unsigned char* bytes = static_cast<const unsigned char*>(data);
			for (size_t i = 0; i < size; ++i)
			{
				hash ^= bytes[i];
				hash *= 1099511628211ull;
			}
		}

		// Hash all value fields of pl_hdr_metadata explicitly so struct padding
		// (e.g. after pl_hdr_bezier::num_anchors) never enters the signature.
		void HashHdrMetadata(uint64_t& hash, const pl_hdr_metadata& hdr)
		{
			const float prim[8] = {
				hdr.prim.red.x, hdr.prim.red.y,
				hdr.prim.green.x, hdr.prim.green.y,
				hdr.prim.blue.x, hdr.prim.blue.y,
				hdr.prim.white.x, hdr.prim.white.y
			};
			Hash(hash, prim, sizeof(prim));
			const float luma[4] = { hdr.min_luma, hdr.max_luma, hdr.max_cll, hdr.max_fall };
			Hash(hash, luma, sizeof(luma));
			Hash(hash, hdr.scene_max, sizeof(hdr.scene_max));
			Hash(hash, &hdr.scene_avg, sizeof(hdr.scene_avg));
			const float ootfScalar[3] = { hdr.ootf.target_luma, hdr.ootf.knee_x, hdr.ootf.knee_y };
			Hash(hash, ootfScalar, sizeof(ootfScalar));
			Hash(hash, hdr.ootf.anchors, sizeof(hdr.ootf.anchors));
			Hash(hash, &hdr.ootf.num_anchors, sizeof(hdr.ootf.num_anchors));
			const float cieY[2] = { hdr.max_pq_y, hdr.avg_pq_y };
			Hash(hash, cieY, sizeof(cieY));
		}
	}

	RawTransfer BuildRawTransfer(const pl_color_space& sourceIn, const pl_color_space& targetIn,
		const pl_color_map_params* colorMap)
	{
		pl_color_space source{}, target{};
		float range[4] = {};
		float inputAvg = 0.0f;
		float srcEotfRange[2] = {};
		Infer(sourceIn, targetIn, colorMap, source, target, range, inputAvg, srcEotfRange);
		pl_tone_map_params toneMap{};
		toneMap.function = colorMap && colorMap->tone_mapping_function ?
			colorMap->tone_mapping_function : &pl_tone_map_spline;
		toneMap.constants = colorMap ? colorMap->tone_constants : pl_color_map_default_params.tone_constants;
		SetLegacyToneMapParam(toneMap, LegacyToneMapParam(colorMap));
		toneMap.input_scaling = PL_HDR_NITS;
		toneMap.output_scaling = PL_HDR_NITS;
		toneMap.input_min = range[0];
		toneMap.input_max = range[1];
		toneMap.input_avg = inputAvg;
		toneMap.output_min = range[2];
		toneMap.output_max = range[3];
		toneMap.hdr = source.hdr;
		pl_tone_map_params_infer(&toneMap);
		const bool noop = pl_tone_map_params_noop(&toneMap);

		RawTransfer transfer(RAW_TRANSFER_SIZE);
		for (int i = 0; i < RAW_TRANSFER_SIZE; ++i)
		{
			const double x = static_cast<double>(i) / (RAW_TRANSFER_SIZE - 1);
			double nits;
			if (source.transfer == PL_COLOR_TRC_PQ) nits = PqToNits(x);
			else if (source.transfer == PL_COLOR_TRC_HLG) nits = HlgToNits(x, srcEotfRange[0], srcEotfRange[1]);
			else nits = SdrToNits(source.transfer, x, srcEotfRange[0], srcEotfRange[1]);
			const double mapped = noop ? nits : pl_tone_map_sample(static_cast<float>(nits), &toneMap);
			transfer[i] = static_cast<float>(NitsToSignal(target.transfer, mapped, range[2], range[3]));
		}
		return transfer;
	}

	uint64_t RawTransferSignature(const pl_color_space& sourceIn, const pl_color_space& targetIn,
		const pl_color_map_params* colorMap)
	{
		pl_color_space source{}, target{};
		float range[4] = {};
		float inputAvg = 0.0f;
		float srcEotfRange[2] = {};
		Infer(sourceIn, targetIn, colorMap, source, target, range, inputAvg, srcEotfRange);
		uint64_t hash = 14695981039346656037ull;
		const int transfers[2] = { static_cast<int>(source.transfer), static_cast<int>(target.transfer) };
		Hash(hash, transfers, sizeof(transfers));
		Hash(hash, range, sizeof(range));
		Hash(hash, &inputAvg, sizeof(inputAvg));
		Hash(hash, srcEotfRange, sizeof(srcEotfRange));
		HashHdrMetadata(hash, source.hdr);
		const void* function = colorMap ? colorMap->tone_mapping_function : nullptr;
		Hash(hash, &function, sizeof(function));
		const int metaType = static_cast<int>(colorMap ? colorMap->metadata : PL_HDR_METADATA_ANY);
		Hash(hash, &metaType, sizeof(metaType));
		const float legacyParam = LegacyToneMapParam(colorMap);
		Hash(hash, &legacyParam, sizeof(legacyParam));
		if (colorMap) Hash(hash, &colorMap->tone_constants, sizeof(colorMap->tone_constants));
		return hash;
	}

	ToneCurveSamples SampleToneCurve(const pl_color_space& sourceIn, const pl_color_space& targetIn,
		const pl_color_map_params* colorMap, int count)
	{
		ToneCurveSamples out;
		pl_color_space source{}, target{};
		float range[4] = {};
		float inputAvg = 0.0f;
		float srcEotfRange[2] = {};
		Infer(sourceIn, targetIn, colorMap, source, target, range, inputAvg, srcEotfRange);
		pl_tone_map_params toneMap{};
		toneMap.function = colorMap && colorMap->tone_mapping_function ?
			colorMap->tone_mapping_function : &pl_tone_map_spline;
		toneMap.constants = colorMap ? colorMap->tone_constants : pl_color_map_default_params.tone_constants;
		SetLegacyToneMapParam(toneMap, LegacyToneMapParam(colorMap));
		toneMap.input_scaling = PL_HDR_NITS;
		toneMap.output_scaling = PL_HDR_NITS;
		toneMap.input_min = range[0];
		toneMap.input_max = range[1];
		toneMap.input_avg = inputAvg;
		toneMap.output_min = range[2];
		toneMap.output_max = range[3];
		toneMap.hdr = source.hdr;
		pl_tone_map_params_infer(&toneMap);
		const bool noop = pl_tone_map_params_noop(&toneMap);
		out.sourceBlack = range[0];
		out.sourcePeak = range[1];
		out.targetBlack = range[2];
		out.targetPeak = range[3];
		out.active = !noop;
		out.function = toneMap.function && toneMap.function->name ? toneMap.function->name : "";
		const int n = std::max(2, std::min(count, 64));
		const double lo = 0.005, hi = std::max(static_cast<double>(range[1]), 0.01);
		for (int i = 0; i < n; ++i)
		{
			// Evenly spaced in PQ: dense where tone curves bend (the shoulder).
			const double nits = PqToNits(NitsToPq(lo) + (NitsToPq(hi) - NitsToPq(lo)) * i / (n - 1));
			out.sourceNits[i] = static_cast<float>(nits);
			out.outputNits[i] = noop ? static_cast<float>(nits) : pl_tone_map_sample(static_cast<float>(nits), &toneMap);
		}
		out.count = n;
		return out;
	}
}
