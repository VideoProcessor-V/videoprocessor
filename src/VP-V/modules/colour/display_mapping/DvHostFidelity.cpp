// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Libplacebo-facing VP-V Dolby Vision fidelity helpers (Tier 1: T1.1, T1.2, T1.4; Tier 2: T2.3, T2.4).
//
// R2-FIX-DVFID (opus audit 2026-11-28; the header is kept to declarations because it is compiled into Bill's renderer TU):
//   FrameInputs: dm / ext = the picture's DM and DV-FID sidecar (null on the Original pathway / dv_display_mapping
//     original); switches = the DV metadata switches (DvFidelitySwitches.h, all off by default); dolbyStyleWanted =
//     dv_tone_mapping dolby_style wanted (T1.4 min_luma); isFreshFrame = not a cadence repeat; temporalActive = Bill's
//     TemporalRenderer mixes / deinterlaces (its history captured the metadata before this point: M3 holds every switch);
//     processingRenderer = the renderer whose cache a scene reset flushes.
//   FrameState: authoritativeDvL1 = L1 replaced peak detection this frame (dv_l1_authority); lastFrameSceneRefresh =
//     a (rate-guarded) scene reset ran this frame; haveLastReset / lastReset / resets / resetsSuppressed = the M2 rate
//     guard and its counters (shown); heldByTemporal = M3 hold (Fallbacks engaged "DV metadata switches"); l9Applied /
//     l9Index / l9Unusable = the L9 primaries written or refused (shown); l5Used = L5 seeded the measurement (cold start).
//   ColorMapSwitchState::filmStrengthZeroWithRecovery = H5 (beta): a configured film_strength 0 is kept although
//     contrast_recovery > 0, so recovery has no effect (shown).
#pragma warning(push)
#pragma warning(disable: 4244)
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <libplacebo/tone_mapping.h>
#pragma warning(pop)
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/Ramp.h>
#include <VP-V/modules/colour/display_mapping/DvDolbyStyle.h>
#include <VP-V/modules/colour/display_mapping/DvTrimSelection.h>
#include <algorithm>
#include <cmath>
#include <string>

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

	void PrepareDvFidelityFrame(FrameState& st, pl_frame& renderImage, const FrameInputs& in)
	{
		st.authoritativeDvL1 = false;
		st.lastFrameSceneRefresh = false;
		st.heldByTemporal = false;
		st.ictcpHueNeedsDolbyStyle = false;
		st.l9Applied = nullptr;
		st.l9Unusable = -1;
		st.l9Index = -1;
		const DvFidelity::Switches& sw = in.switches;
		const VpvDolbyVisionMetadata* dm = in.dm;
		const DvFidelity::FrameExtension* ext = in.ext;
		// CO-36: live DV dynamic metadata sequence mismatch detection (runs on fresh DV frames regardless of experimental switches).
		if (renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION && dm && dm->valid && in.isFreshFrame)
		{
			if (in.hasMetadataSequence)
			{
				NoteDynamicMetadataSequence(st, in.sourceSequence, in.metadataSequence);
			}
			else if (in.sourceSequence != 0)
			{
				const uint64_t inferredMetaSeq = (dm->reusedPreviousDm && st.hasLastMetadataSequence)
					? st.lastMetadataSequence
					: in.sourceSequence;
				NoteDynamicMetadataSequence(st, in.sourceSequence, inferredMetaSeq);
			}
		}
		const bool sceneMin = sw.l3SceneMin && in.dolbyStyleWanted;
		// R2-FIX-DVFID H1: with every switch off nothing here touches the picture (the base's renderImage).
		const bool anyWrite = sw.l1Authority || sw.l9Primaries || sw.sceneRefreshReset || sceneMin;
		// Review M-3: the switches the temporal hold applies to are exactly these plus dv_l1_cie_y (HeldSwitches).
		if (!(anyWrite || sw.l1CieY) || renderImage.repr.sys != PL_COLOR_SYSTEM_DOLBYVISION || !dm || !dm->valid)
		{
			st.hasSceneRefreshSequence = false;
			return;
		}
		// R2-FIX-DVFID M3 (Gemini T1 M1): Bill's TemporalRenderer captures image.color.hdr into its history before this
		// point, so with smooth motion / deinterlace nothing written here reaches the rendered frames. Rather than the
		// mixed state (peak detection removed, L1/L9 never applied), every metadata switch holds off and the host lists it.
		if (in.temporalActive)
		{
			st.heldByTemporal = true;
			st.hasSceneRefreshSequence = false;
			return;
		}
		// T1.2 (dv_l9_primaries): wire L9 mastering display primaries (index or custom 16B CIE xy) into hdr.prim.
		if (sw.l9Primaries && dm->hasL9)
		{
			st.l9Index = dm->l9SourcePrimaryIndex;
			DvFidelity::RawPrimaries l9Prim;
			bool applied = false;
			if (DvFidelity::ResolveL9(*dm, ext, l9Prim) && DvFidelity::ValidPrimaries(l9Prim))
			{
				pl_raw_primaries p = {};
				p.red.x = static_cast<float>(l9Prim.rx); p.red.y = static_cast<float>(l9Prim.ry);
				p.green.x = static_cast<float>(l9Prim.gx); p.green.y = static_cast<float>(l9Prim.gy);
				p.blue.x = static_cast<float>(l9Prim.bx); p.blue.y = static_cast<float>(l9Prim.by);
				p.white.x = static_cast<float>(l9Prim.wx); p.white.y = static_cast<float>(l9Prim.wy);
				if (pl_primaries_valid(&p))
				{
					renderImage.color.hdr.prim = p;
					st.l9Applied = (ext && ext->hasL9CustomPrimaries) ? "custom" : "index";
					applied = true;
				}
			}
			if (!applied)
				st.l9Unusable = dm->l9SourcePrimaryIndex;   // unknown index or imaginary primaries: hdr.prim untouched, shown
		}
		// T1.1 (dv_l1_authority) + T1.4 (dv_l3_scene_min): L1_eff = clamp(L1 [+ L3], 0, 4095); scene_avg + scene_max[0..2]
		// follow it so live peak detection cannot overwrite L1 avg or ratchet tone.input_max above L1 max.
		const DvFidelity::EffectiveL1 eff = DvFidelity::ComputeEffectiveL1(*dm, sw.l3SceneMin ? ext : nullptr);
		const float blackAvgPq = static_cast<float>(DvMath::PqFromNits(PL_COLOR_HDR_BLACK));
		if (sw.l1Authority && eff.valid && eff.maxPq > 0)
		{
			st.authoritativeDvL1 = true;
			renderImage.color.hdr.max_pq_y = static_cast<float>(eff.maxPq) / 4095.0f;
			renderImage.color.hdr.avg_pq_y = eff.avgPq > 0
				? static_cast<float>(eff.avgPq) / 4095.0f : blackAvgPq;
			renderImage.color.hdr.scene_avg = eff.avgPq > 0
				? pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, renderImage.color.hdr.avg_pq_y) : PL_COLOR_HDR_BLACK;
			const float maxNits = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, renderImage.color.hdr.max_pq_y);
			renderImage.color.hdr.scene_max[0] = maxNits;
			renderImage.color.hdr.scene_max[1] = maxNits;
			renderImage.color.hdr.scene_max[2] = maxNits;
		}
		if (sceneMin && eff.valid)
		{
			// HIGH-2: when dv_l3_scene_min is ON alone (dv_l1_authority off), still write L3 max/avg offsets
			// into hdr.max_pq_y / avg_pq_y without setting authoritativeDvL1 or suppressing peak_detect,
			// matching DvDolbyStyle::ForDm and the documented switch behaviour.
			if (!sw.l1Authority && ext && ext->hasL3 && eff.maxPq > 0)
			{
				renderImage.color.hdr.max_pq_y = static_cast<float>(eff.maxPq) / 4095.0f;
				renderImage.color.hdr.avg_pq_y = eff.avgPq > 0
					? static_cast<float>(eff.avgPq) / 4095.0f : blackAvgPq;
			}
			// T1.4: bounded per-scene min_pq into min_luma (capped at the ITU-R BT.2035 0.05-nit floor).
			const double boundedMinPq = DvFidelity::ComputeBoundedSceneMinPq(*dm, ext);
			const float minNits = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS, static_cast<float>(boundedMinPq));
			renderImage.color.hdr.min_luma = minNits > PL_COLOR_HDR_BLACK ? minNits : PL_COLOR_HDR_BLACK;
		}
		// T1.1 (dv_scene_refresh_reset): an authoritative dm[1] scene_refresh_flag == 1 on a fresh picture resets
		// libplacebo's detected peak. R2-FIX-DVFID M2: (a) the flush runs only while peak detection is still in force
		// (with dv_l1_authority the peak state is unused: a flush would be pure cost); (b) at most once per
		// kSceneResetMinSeconds, the suppressed ones counted on the DV line (also the CAM16 cut); (c) no TemporalRenderer
		// history can borrow the flushed cache here (temporal active returned above), so the MotionHostHelpers
		// flush + Clear pairing has no history to clear.
		if (sw.sceneRefreshReset && !dm->reusedPreviousDm && ext && ext->sceneRefreshFlag && in.isFreshFrame &&
			(!st.hasSceneRefreshSequence || in.sourceSequence != st.lastSceneRefreshSequence))
		{
			st.hasSceneRefreshSequence = true;
			st.lastSceneRefreshSequence = in.sourceSequence;
			const auto now = std::chrono::steady_clock::now();
			if (st.haveLastReset && std::chrono::duration<double>(now - st.lastReset).count() < kSceneResetMinSeconds)
				++st.resetsSuppressed;
			else
			{
				st.haveLastReset = true;
				st.lastReset = now;
				++st.resets;
				st.lastFrameSceneRefresh = true;
				if (!st.authoritativeDvL1 && in.processingRenderer)
					pl_renderer_flush_cache(in.processingRenderer);
			}
		}
	}

	// R2-FIX-DVFID H1: the base's L8 per-hue lookup (DvDolbyStyle::ApplyPixelIctcp before T2.2, moved out of the header
	// unchanged): the RGB hexagon of the linear chroma, as the L2 path. The default (dv_trims_ictcp_hue off).
	void RgbHexagonHueEval(const double pos[3], double kr, double kg, double kb, const double sat[6], const double hueDeg[6],
		bool evalSat, bool evalHue, double& outSat, double& outDeltaRad)
	{
		outSat = 1.0;
		outDeltaRad = 0.0;
		const double Y = kr * pos[0] + kg * pos[1] + kb * pos[2];
		double C[3] = { pos[0] - Y, pos[1] - Y, pos[2] - Y }, hx = 0.0, hy = 0.0, degrees = 0.0;
		double turn = 0.0;
		if ((evalSat || evalHue) && DvTrimSelection::HueOf(C, hx, hy, degrees))
		{
			if (evalSat) outSat = DvTrimSelection::HueInterp(sat, degrees);
			if (evalHue) turn = DvTrimSelection::HueInterp(hueDeg, degrees);
		}
		outDeltaRad = turn * DvTrimSelection::kPi / 180.0;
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
			// R2-FIX-DVFID H5 (beta): a configured film_strength is kept as configured, 0 included (never raised to
			// libplacebo's default); a 0 with contrast_recovery > 0 means recovery cannot act, which the DV line says.
			params.film_strength = params.contrast_recovery > 0.0f ? st.configuredFilmStrength : 0.0f;
			st.filmStrengthZeroWithRecovery = params.contrast_recovery > 0.0f && !(st.configuredFilmStrength > 0.0f);
			st.appliedDynamicTarget = params.dynamic_target;
			st.appliedFilmStrength = params.film_strength;
			st.dolbyOverridden = true;
		}
		else if (st.dolbyOverridden)
		{
			params.dynamic_target = st.configuredDynamicTarget;
			params.film_strength = st.configuredFilmStrength;
			st.dolbyOverridden = false;

			st.filmStrengthZeroWithRecovery = false;
		}
#else
		(void)wantDolbyStyle;
#endif
	}

	void ResetColorMapSwitch(ColorMapSwitchState& st, pl_color_map_params* params)
	{
		if (params)
		{
#if defined(VP_LIBPLACEBO_BETA)
			if (st.dolbyOverridden)
			{
				if (params->dynamic_target == st.appliedDynamicTarget)
					params->dynamic_target = st.configuredDynamicTarget;
				if (params->film_strength == st.appliedFilmStrength)
					params->film_strength = st.configuredFilmStrength;
			}
#endif
			if (st.metaOverridden && params->metadata == st.appliedMeta)
				params->metadata = st.configuredMeta;
		}
		st.metaOverridden = false;
		st.dolbyOverridden = false;
		st.filmStrengthZeroWithRecovery = false;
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

	// GEM-016 (Gemini colour-dv-hdr PERF-6): cache kr / kb and output RGB <-> LMS ICtCp parameters by display primaries.
	void RefreshPrimariesCache(PrimariesCache& cache, enum pl_color_primaries primaries, bool ictcp)
	{
		if (cache.valid && cache.primaries == primaries && cache.ictcp == ictcp)
			return;
		const pl_raw_primaries* prim = pl_raw_primaries_get(primaries);
		double kr = LumaCoeff::kBt709Kr;
		double kg = LumaCoeff::kBt709Kg;
		double kb = LumaCoeff::kBt709Kb;
		if (prim)
		{
			const double red[2] = { prim->red.x, prim->red.y };
			const double green[2] = { prim->green.x, prim->green.y };
			const double blue[2] = { prim->blue.x, prim->blue.y };
			const double white[2] = { prim->white.x, prim->white.y };
			DolbyVisionTrims::LuminanceWeights(red, green, blue, white, kr, kg, kb);
		}
		cache.valid = true;
		cache.primaries = primaries;
		cache.ictcp = ictcp;
		cache.kr = kr;
		cache.kb = kb;
		cache.ictcpParams = DvDolbyStyle::ShaderParameters(ictcp, prim);   // dv_space + output RGB -> LMS
	}

	// Pack all DV trims shader parameters in the host's canonical order into the reused buffer.
	void AppendTrimsFrameParams(const TrimsFrameParams& in, std::vector<std::pair<const char*, double>>& out)
	{
		DvTrimSelection::AppendShaderParameters(*in.extParams, out);
		const auto& ictcp = in.primaries->ictcpParams;
		out.insert(out.end(), ictcp.begin(), ictcp.end());
		const double safeGamma = (std::isfinite(in.outputGamma) && in.outputGamma > 0.0) ? in.outputGamma : 2.4;
		const int safeKind = (in.trcKind >= 0 && in.trcKind <= 2) ? in.trcKind : 0;
		const double safeParam = (std::isfinite(in.trcParam) && in.trcParam >= 0.0) ? in.trcParam : 0.0;
		const double safePeak = (std::isfinite(in.peakNits) && in.peakNits > 0.0) ? (std::max)(1.0, (std::min)(10000.0, in.peakNits)) : 100.0;
		out.push_back({ "dv_signal_pq", in.pq ? 1.0 : 0.0 });
		out.push_back({ "dv_gamma", safeGamma });
		out.push_back({ "dv_trc_kind", static_cast<double>(safeKind) });    // GEM-008: 0 power, 1 BT.1886, 2 sRGB
		out.push_back({ "dv_trc_param", safeParam });                       // GEM-008: BT.1886 black offset b
		out.push_back({ "dv_peak_nits", safePeak });
		// GEM-012 (AMEND): per-pixel constants once per frame on the CPU, from the CPU reference's own maths.
		out.push_back({ "dv_peak_pq", DvMath::PqFromNits(safePeak) });
		out.push_back({ "dv_near_black_nits", DvMath::NitsFromPq(DolbyVisionTrims::kNearBlackPq) });
		out.push_back({ "dv_kr", in.primaries->kr });
		out.push_back({ "dv_kb", in.primaries->kb });
		// R2-FIX-DVFID H1: T2.1 / T2.2 shader paths only with their switches (0 = the base's maths).
		AppendToneCurveParams((in.toneChroma && in.toneDolbyRunning) ? in.toneCurve : DvFidelity::ToneCurveParams(), out);
		out.push_back({ "dv_hue_ictcp", in.ictcpHue ? 1.0 : 0.0 });
	}

	// Gate DV host-stage metadata consumers (LED APL L5 bounds, peak_detect L5 analysis_crop) on both
	// !OriginalPathway and dvVpMapping so dv_display_mapping="original" stays 100% untouched.
	const VpvDolbyVisionMetadata* EffectiveDvMetadataForStage(bool originalPathway, bool dvVpMapping,
		const VpvDolbyVisionMetadata* dm)
	{
		return (!originalPathway && dvVpMapping) ? dm : nullptr;
	}

	// T2.3: when peak_detect is active on a DV frame without authoritative L1, seed its analysis_crop
	// immediately from L5 active-area bounds (intersected with trusted picture bounds if available),
	// normalized relative to the active presentation crop (renderImage.crop) and intersected with any
	// pre-existing tighter analysis_crop (e.g. hdrPeakAnalysisPictureOnly top-band subtitle guard).
	// Returns true when L5 active-area bounds actually seeded analysis_crop at cold start (!trustedAvailable).
	bool ApplyL5PeakDetectCrop(bool trustedAvailable, int trustedLeft, int trustedTop, int trustedRight,
		int trustedBottom, const VpvDolbyVisionMetadata* dm, int width, int height,
		pl_peak_detect_params& scratch, pl_render_params& frameParams, const pl_rect2df* imageCrop)
	{
		if (!frameParams.peak_detect_params || !dm || !dm->valid || !dm->hasActiveArea || width <= 0 || height <= 0)
			return false;
		int l = 0, t = 0, r = width, b = height;
		if (!DvFidelity::ResolveActivePictureBounds(trustedAvailable, trustedLeft, trustedTop, trustedRight,
			trustedBottom, dm, width, height, l, t, r, b))
			return false;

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

		const double pw = px1 - px0;
		const double ph = py1 - py0;
		double nx0 = RampMath::Clamp01((static_cast<double>(l) - px0) / pw);
		double ny0 = RampMath::Clamp01((static_cast<double>(t) - py0) / ph);
		double nx1 = RampMath::Clamp01((static_cast<double>(r) - px0) / pw);
		double ny1 = RampMath::Clamp01((static_cast<double>(b) - py0) / ph);
		if (!(nx1 > nx0) || !(ny1 > ny0))
			return false;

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
				return false;
			if (static_cast<float>(nx0) == cur.x0 && static_cast<float>(ny0) == cur.y0 &&
				static_cast<float>(nx1) == cur.x1 && static_cast<float>(ny1) == cur.y1)
				return false;
		}
		else if (nx0 <= 0.0 && ny0 <= 0.0 && nx1 >= 1.0 && ny1 >= 1.0)
		{
			return false;
		}

		scratch = *frameParams.peak_detect_params;
		scratch.analysis_crop.x0 = static_cast<float>(nx0);
		scratch.analysis_crop.y0 = static_cast<float>(ny0);
		scratch.analysis_crop.x1 = static_cast<float>(nx1);
		scratch.analysis_crop.y1 = static_cast<float>(ny1);
		frameParams.peak_detect_params = &scratch;
		return !trustedAvailable;
	}

	// T2.4: clean DV fidelity state relatch on mid-stream VpDvResync FULL / output-settings transitions.
	void OnDvResyncRelatch(FrameState& st, ColorMapSwitchState& sw, pl_renderer processingRenderer,
		pl_color_map_params* colorMapParams)
	{
		st.authoritativeDvL1 = false;
		st.lastFrameSceneRefresh = false;
		st.hasSceneRefreshSequence = false;
		st.lastSceneRefreshSequence = 0;
		st.hasLastMetadataSequence = false;
		st.lastMetadataSequence = 0;
		st.lastMetadataSeqDelta = 0;
		st.metadataSeqMismatchCount = 0;
		st.sceneLatchActive = false;
		st.sceneStartedOnLateTableFallback = false;
		st.hasSceneLatchCounter = false;
		st.lastSceneLatchCounter = 0;
		st.haveLastReset = false;
		ResetColorMapSwitch(sw, colorMapParams);
		if (processingRenderer)
			pl_renderer_flush_cache(processingRenderer);
	}

	// F59 (fix-answers-4.md:14 / B4-CRIT-01): latches late-table fallback at scene start and holds it
	// for the entire scene until the next scene cut/refresh or relatch so trims never jump mid-scene.
	bool UpdateSceneLateTableFallbackLatch(FrameState& st, bool newScene, bool onLateTableFallback)
	{
		if (!st.sceneLatchActive || newScene)
		{
			st.sceneLatchActive = true;
			st.sceneStartedOnLateTableFallback = onLateTableFallback;
		}
		return st.sceneStartedOnLateTableFallback;
	}

	// CO-36: visible +/-1 frame-off dynamic metadata sequence detector.
	void NoteDynamicMetadataSequence(FrameState& st, uint64_t frameSequence, uint64_t metadataSequence)
	{
		const int64_t delta = (metadataSequence >= frameSequence)
			? static_cast<int64_t>(metadataSequence - frameSequence)
			: -static_cast<int64_t>(frameSequence - metadataSequence);
		st.hasLastMetadataSequence = true;
		st.lastMetadataSequence = metadataSequence;
		st.lastMetadataSeqDelta = delta;
		if (delta != 0)
			++st.metadataSeqMismatchCount;
	}

	// Review M-3: the switches the temporal hold really holds (they write the picture's metadata or the colour map, which
	// Bill's TemporalRenderer history does not see); every other switch keeps acting under smooth motion / deinterlace.
	std::string HeldSwitches(const DvFidelity::Switches& sw)
	{
		std::string t;
		const std::pair<bool, const char*> held[] = { { sw.l1Authority, "dv_l1_authority" }, { sw.l1CieY, "dv_l1_cie_y" },
			{ sw.l3SceneMin, "dv_l3_scene_min" }, { sw.l9Primaries, "dv_l9_primaries" }, { sw.sceneRefreshReset, "dv_scene_refresh_reset" } };
		for (const auto& h : held)
			if (h.first)
				t += (t.empty() ? "" : ", ") + std::string(h.second);
		return t;
	}

	std::string StatusText(const DvFidelity::Switches& sw, const FrameState& st, const ColorMapSwitchState& cm)
	{
		if (!sw.Any())
		{
			if (st.metadataSeqMismatchCount > 0)
				return "DV metadata: metadata seq mismatch " + std::to_string(st.metadataSeqMismatchCount) +
					" (last delta " + std::to_string(st.lastMetadataSeqDelta) + ")";
			return std::string();
		}
		std::string t = "DV metadata (under test):";
		const DvFidelity::SwitchKey* keys = DvFidelity::SwitchKeys();
		bool first = true;
		for (size_t i = 0; i < DvFidelity::SwitchCount(); ++i)
		{
			if (!(sw.*(keys[i].member)))
				continue;
			t += first ? " " : ", ";
			first = false;
			t += keys[i].key;
		}
		if (st.heldByTemporal)
			t += "; held off while the temporal renderer (smooth motion / deinterlace) runs: " + HeldSwitches(sw);
		if (sw.l1Authority && st.authoritativeDvL1)
			t += "; L1 replaces peak detection";
		if (sw.l9Primaries && st.l9Applied)
			t += std::string("; L9 primaries ") + st.l9Applied + (st.l9Index >= 0 ? " (index " + std::to_string(st.l9Index) + ")" : std::string());
		if (sw.l9Primaries && st.l9Unusable >= 0)
			t += "; L9 index " + std::to_string(st.l9Unusable) + " not usable (picture primaries kept)";
		if (sw.sceneRefreshReset)
			t += "; scene resets " + std::to_string(st.resets) +
				(st.resetsSuppressed ? " (" + std::to_string(st.resetsSuppressed) + " suppressed by the rate guard)" : std::string());
		if (sw.l5Bounds && st.l5Used)
			t += "; L5 active area seeds the measurement (cold start)";
		if (sw.ictcpHue && st.ictcpHueNeedsDolbyStyle)
			t += "; dv_trims_ictcp_hue inactive (requires dv_tone_mapping: dolby_style)";
		if (cm.filmStrengthZeroWithRecovery)
			t += "; film_strength 0: contrast recovery has no effect";
		if (st.metadataSeqMismatchCount > 0)
			t += "; metadata seq mismatch " + std::to_string(st.metadataSeqMismatchCount) +
				" (last delta " + std::to_string(st.lastMetadataSeqDelta) + ")";
		return t;
	}
}
