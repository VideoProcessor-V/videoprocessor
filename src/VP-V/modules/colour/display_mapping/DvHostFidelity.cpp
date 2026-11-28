// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Libplacebo-facing VP-V Dolby Vision fidelity helpers (Tier 1: T1.1, T1.2, T1.4; Tier 2: T2.3, T2.4).
#pragma warning(push)
#pragma warning(disable: 4244)
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#pragma warning(pop)
#include <algorithm>
#include <cmath>

namespace DvHostFidelity
{
	DvFidelity::GamutClass GamutFromPlPrimaries(enum pl_color_primaries prim)
	{
		switch (prim)
		{
		case PL_COLOR_PRIM_BT_709: return DvFidelity::GamutClass::Bt709;
		case PL_COLOR_PRIM_DISPLAY_P3:
		case PL_COLOR_PRIM_DCI_P3: return DvFidelity::GamutClass::DciP3;
		case PL_COLOR_PRIM_BT_2020: return DvFidelity::GamutClass::Bt2020;
		default: return DvFidelity::GamutClass::Unknown;
		}
	}

	void PrepareDvFidelityFrame(FrameState& st, pl_frame& renderImage, const DolbyVisionTunnelFrameMetadata* dm,
		const DvFidelity::FrameExtension* ext, bool dolbyStyleWanted, bool isFreshFrame,
		uint64_t sourceSequence, pl_renderer processingRenderer)
	{
		st.authoritativeDvL1 = false;
		st.lastFrameSceneRefresh = false;
		if (renderImage.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION || !dm || !dm->valid)
		{
			st.hasSceneRefreshSequence = false;
			return;
		}
		// T1.2: wire L9 mastering display primaries (index or custom 16B CIE xy) into hdr.prim.
		DvFidelity::RawPrimaries l9Prim;
		if (DvFidelity::ResolveL9(*dm, ext, l9Prim))
		{
			pl_raw_primaries p = {};
			p.red.x = static_cast<float>(l9Prim.rx); p.red.y = static_cast<float>(l9Prim.ry);
			p.green.x = static_cast<float>(l9Prim.gx); p.green.y = static_cast<float>(l9Prim.gy);
			p.blue.x = static_cast<float>(l9Prim.bx); p.blue.y = static_cast<float>(l9Prim.by);
			p.white.x = static_cast<float>(l9Prim.wx); p.white.y = static_cast<float>(l9Prim.wy);
			if (pl_primaries_valid(&p))
				renderImage.color.hdr.prim = p;
		}
		// T1.1 + T1.4: apply L1_eff = clamp(L1 + L3, 0, 4095) and sync scene_avg + scene_max[0..2]
		// so live peak_detect cannot overwrite L1 avg or ratchet tone.input_max above L1 max.
		const DvFidelity::EffectiveL1 eff = DvFidelity::ComputeEffectiveL1(*dm, ext);
		if (eff.valid)
		{
			st.authoritativeDvL1 = true;
			renderImage.color.hdr.max_pq_y = static_cast<float>(eff.maxPq) / 4095.0f;
			renderImage.color.hdr.avg_pq_y = static_cast<float>(eff.avgPq) / 4095.0f;
			renderImage.color.hdr.scene_avg = eff.avgPq > 0
				? pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, renderImage.color.hdr.avg_pq_y) : 0.0f;
			const float maxNits = eff.maxPq > 0
				? pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, renderImage.color.hdr.max_pq_y) : 0.0f;
			renderImage.color.hdr.scene_max[0] = maxNits;
			renderImage.color.hdr.scene_max[1] = maxNits;
			renderImage.color.hdr.scene_max[2] = maxNits;
			if (dolbyStyleWanted)
			{
				// T1.4: bounded per-scene min_pq into min_luma (capped at ITU-R BT.2035 0.05 nits floor).
				const double boundedMinPq = DvFidelity::ComputeBoundedSceneMinPq(*dm, ext);
				const float minNits = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, static_cast<float>(boundedMinPq));
				renderImage.color.hdr.min_luma = minNits > PL_COLOR_HDR_BLACK ? minNits : PL_COLOR_HDR_BLACK;
			}
		}
		// T1.1: authoritative dm[1] scene_refresh_flag == 1 resets libplacebo's detected peak on fresh shots.
		if (!dm->reusedPreviousDm && ext && ext->sceneRefreshFlag && isFreshFrame &&
			(!st.hasSceneRefreshSequence || sourceSequence != st.lastSceneRefreshSequence))
		{
			st.hasSceneRefreshSequence = true;
			st.lastSceneRefreshSequence = sourceSequence;
			st.lastFrameSceneRefresh = true;
			if (processingRenderer)
				pl_renderer_flush_cache(processingRenderer);
		}
	}

	void ApplyColorMapSwitch(ColorMapSwitchState& st, pl_color_map_params& params,
		bool wantCieY, bool wantDolbyStyle)
	{
		if (!st.metaOverridden || params.metadata != st.appliedMeta)
			st.configuredMeta = params.metadata;
		if (wantCieY)
		{
			params.metadata = PL_HDR_METADATA_CIE_Y;
			st.appliedMeta = params.metadata;
			st.metaOverridden = true;
		}
		else if (st.metaOverridden)
		{
			params.metadata = st.configuredMeta;
			st.metaOverridden = false;
		}
#if defined(VP_LIBPLACEBO_BETA)
		if (!st.dolbyOverridden || params.dynamic_target != st.appliedDynamicTarget)
			st.configuredDynamicTarget = params.dynamic_target;
		if (!st.dolbyOverridden || params.film_strength != st.appliedFilmStrength)
			st.configuredFilmStrength = params.film_strength;
		if (wantDolbyStyle)
		{
			params.dynamic_target = false;
			// H1 (libplacebo-388 colorspace.c:2360-2409): contrast_recovery (use_cr) is evaluated only inside the
			// per-cone tm_o branch blended by film_strength; zeroing film_strength while contrast_recovery > 0
			// discards T1.5 ms_weight detail recovery while running 2 dead feature-map FBO passes. Zero
			// film_strength only when contrast_recovery <= 0; otherwise preserve configured (or default) strength.
			params.film_strength = params.contrast_recovery > 0.0f
				? (st.configuredFilmStrength > 0.0f ? st.configuredFilmStrength : pl_color_map_default_params.film_strength)
				: 0.0f;
			st.appliedDynamicTarget = params.dynamic_target;
			st.appliedFilmStrength = params.film_strength;
			st.dolbyOverridden = true;
		}
		else if (st.dolbyOverridden)
		{
			params.dynamic_target = st.configuredDynamicTarget;
			params.film_strength = st.configuredFilmStrength;
			st.dolbyOverridden = false;
		}
#else
		(void)wantDolbyStyle;
#endif
	}

	void ResetColorMapSwitch(ColorMapSwitchState& st)
	{
		st.metaOverridden = false;
		st.dolbyOverridden = false;
	}

	// T2.1: pass the active ST 2094-10 rational curve parameters to shaders/DV trims.glsl so
	// dv_inv_tone_map(I1) recovers exact I_source for true combined I_out / I_source chroma_weight.
	void AppendToneCurveParams(const DvFidelity::ToneCurveParams& tc,
		std::vector<std::pair<const char*, double>>& out)
	{
		out.emplace_back("dv_tm_active", tc.active ? 1.0 : 0.0);
		if (!tc.active)
			return;
		out.emplace_back("dv_tm_c1", tc.c1);
		out.emplace_back("dv_tm_c2", tc.c2);
		out.emplace_back("dv_tm_c3", tc.c3);
		out.emplace_back("dv_tm_smin", tc.sMin);
		out.emplace_back("dv_tm_smax", tc.sMax);
		out.emplace_back("dv_tm_tmin", tc.tMin);
		out.emplace_back("dv_tm_tmax", tc.tMax);
		out.emplace_back("dv_tm_slope_min", tc.slopeMin);
		out.emplace_back("dv_tm_slope_max", tc.slopeMax);
	}

	// Gate DV host-stage metadata consumers (LED APL L5 bounds, peak_detect L5 analysis_crop) on both
	// !OriginalPathway and dvVpMapping so dv_display_mapping="original" stays 100% untouched.
	const DolbyVisionTunnelFrameMetadata* EffectiveDvMetadataForStage(bool originalPathway, bool dvVpMapping,
		const DolbyVisionTunnelFrameMetadata* dm)
	{
		return (!originalPathway && dvVpMapping) ? dm : nullptr;
	}

	// T2.3: when peak_detect is active on a DV frame without authoritative L1, seed its analysis_crop
	// immediately from L5 active-area bounds (intersected with trusted picture bounds if available),
	// normalized relative to the active presentation crop (renderImage.crop) and intersected with any
	// pre-existing tighter analysis_crop (e.g. hdrPeakAnalysisPictureOnly top-band subtitle guard).
	void ApplyL5PeakDetectCrop(bool trustedAvailable, int trustedLeft, int trustedTop, int trustedRight,
		int trustedBottom, const DolbyVisionTunnelFrameMetadata* dm, int width, int height,
		pl_peak_detect_params& scratch, pl_render_params& frameParams, const pl_rect2df* imageCrop)
	{
		if (!frameParams.peak_detect_params || !dm || !dm->valid || !dm->hasActiveArea || width <= 0 || height <= 0)
			return;
		int l = 0, t = 0, r = width, b = height;
		if (!DvFidelity::ResolveActivePictureBounds(trustedAvailable, trustedLeft, trustedTop, trustedRight,
			trustedBottom, dm, width, height, l, t, r, b))
			return;

		double px0 = 0.0, py0 = 0.0;
		double px1 = static_cast<double>(width), py1 = static_cast<double>(height);
		if (imageCrop &&
			std::isfinite(imageCrop->x0) && std::isfinite(imageCrop->y0) &&
			std::isfinite(imageCrop->x1) && std::isfinite(imageCrop->y1) &&
			imageCrop->x1 > imageCrop->x0 && imageCrop->y1 > imageCrop->y0)
		{
			px0 = static_cast<double>(imageCrop->x0);
			py0 = static_cast<double>(imageCrop->y0);
			px1 = static_cast<double>(imageCrop->x1);
			py1 = static_cast<double>(imageCrop->y1);
		}

		const auto clamp01 = [](double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); };
		const double pw = px1 - px0;
		const double ph = py1 - py0;
		double nx0 = clamp01((static_cast<double>(l) - px0) / pw);
		double ny0 = clamp01((static_cast<double>(t) - py0) / ph);
		double nx1 = clamp01((static_cast<double>(r) - px0) / pw);
		double ny1 = clamp01((static_cast<double>(b) - py0) / ph);
		if (!(nx1 > nx0) || !(ny1 > ny0))
			return;

		const pl_rect2df cur = frameParams.peak_detect_params->analysis_crop;
		const bool curFinite = std::isfinite(cur.x0) && std::isfinite(cur.y0) &&
			std::isfinite(cur.x1) && std::isfinite(cur.y1);
		const bool hasExisting = curFinite &&
			cur.x0 >= 0.0f && cur.y0 >= 0.0f && cur.x1 <= 1.0f && cur.y1 <= 1.0f &&
			cur.x1 > cur.x0 && cur.y1 > cur.y0;
		if (hasExisting)
		{
			nx0 = (std::max)(nx0, static_cast<double>(cur.x0));
			ny0 = (std::max)(ny0, static_cast<double>(cur.y0));
			nx1 = (std::min)(nx1, static_cast<double>(cur.x1));
			ny1 = (std::min)(ny1, static_cast<double>(cur.y1));
			if (!(nx1 > nx0) || !(ny1 > ny0))
				return;
			if (static_cast<float>(nx0) == cur.x0 && static_cast<float>(ny0) == cur.y0 &&
				static_cast<float>(nx1) == cur.x1 && static_cast<float>(ny1) == cur.y1)
				return;
		}
		else if (nx0 <= 0.0 && ny0 <= 0.0 && nx1 >= 1.0 && ny1 >= 1.0)
		{
			return;
		}

		scratch = *frameParams.peak_detect_params;
		scratch.analysis_crop.x0 = static_cast<float>(nx0);
		scratch.analysis_crop.y0 = static_cast<float>(ny0);
		scratch.analysis_crop.x1 = static_cast<float>(nx1);
		scratch.analysis_crop.y1 = static_cast<float>(ny1);
		frameParams.peak_detect_params = &scratch;
	}

	// T2.4: clean DV fidelity state relatch on mid-stream VpDvResync FULL / output-settings transitions.
	void OnDvResyncRelatch(FrameState& st, ColorMapSwitchState& sw, pl_renderer processingRenderer)
	{
		st.authoritativeDvL1 = false;
		st.lastFrameSceneRefresh = false;
		st.hasSceneRefreshSequence = false;
		st.lastSceneRefreshSequence = 0;
		ResetColorMapSwitch(sw);
		if (processingRenderer)
			pl_renderer_flush_cache(processingRenderer);
	}
}
