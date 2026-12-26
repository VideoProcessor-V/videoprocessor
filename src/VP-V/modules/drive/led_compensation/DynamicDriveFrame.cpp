// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "DynamicDriveFrame.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/input/signal/DvFidelityMetadata.h>
#include <VP-V/modules/drive/led_compensation/LedDriveModule.h>
#include <VP-V/modules/drive/led_compensation/LedResyncPolicy.h>
#include <VP-V/modules/drive/led_compensation/LedRawTransfer.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/modules/colour/display_mapping/DolbyVisionTrims.h>
#include <DebugLog.h>
#include <DisplayRefreshRatePolicy.h>
#include <VP-V/core/RateBounds.h>

#include <Windows.h>

#include <algorithm>
#include <cmath>

namespace LedDrive
{
	DynamicDriveFrame::DynamicDriveFrame(std::shared_ptr<QueuedFrameStatistics::IObserver>& walkObserverIn,
		FallbackStatus::Registry& fallbacksIn, CustomHookChain::Loader loader) :
		DynamicDriveShared(walkObserverIn), fallbacks(fallbacksIn), compensation(std::move(loader))
	{
	}

	bool DynamicDriveFrame::SendIntentLimits(double shadowMinimumShare, double ambientBlackNits, double displayBlackNits)
	{
		const std::shared_ptr<LedDriveModule> led = std::atomic_load(&module);
		if (!led)
			return false;
		// The display black at full drive lets the LED drive derive the ambient share floor
		// (LedDriveModule::SetIntentLimits).
		led->SetIntentLimits(shadowMinimumShare, ambientBlackNits, displayBlackNits);
		DebugLog::Log("Intent interpreter: LED intent limits shadow minimum share %.3f, ambient black %.5f nits, display black %.5f nits",
			shadowMinimumShare, ambientBlackNits, displayBlackNits);
		return true;
	}

	int DynamicDriveFrame::PictureOnlyMasks(const DynamicDriveFrameInputs& in, MeasurementRect* masks,
		PixelRect* sourceMasks)
	{
		// Bug hunt 2 (owner 2026-10-17, led_picture_only): measure the PICTURE ONLY. The detected
		// subtitle (padded box and card), and a moved subtitle's place, cover and cleanup fill,
		// are left out of every LED statistic. Detection runs only with a subtitle style that
		// moves cues (Black / Generated gray) or the box test; with no detection nothing is
		// masked. VP's own overlays (stats, OSD, profile panel, the subtitle test box) are target
		// overlays libplacebo draws after the output pass, so this PRE_OUTPUT measurement never
		// sees them.
		const pl_rect2df& crop = in.image->crop;
		std::vector<SubtitleBoxRect> boxes;
		if (in.subtitle && in.subtitle->detected && in.subtitle->bounds.Valid())
		{
			boxes.push_back(ExpandSubtitleBox(in.subtitle->bounds, in.sourceWidth, in.sourceHeight, in.subtitlePadding));
			boxes.push_back(in.subtitle->sourcePanel);
		}
		if (in.subtitleComposed && in.relocatedSubtitle)
			for (const SubtitleBoxRect& r : { in.relocatedSubtitle->destination, in.relocatedSubtitle->layoutCoverage,
				in.relocatedSubtitle->generatedCleanup, in.relocatedSubtitle->source })
				boxes.push_back(r);
		// NLS warps the picture before the scaler: a box follows the NLS map (the shader's
		// output-to-source curve, inverted per edge). An NLS shader whose map is not known masks
		// the box's rows across the whole width, a little taller.
		const NlsMaskMapping::Mapping nls = in.nlsSubmitted && in.nlsMapping ? in.nlsMapping() : NlsMaskMapping::Mapping();
		auto outputOf = [&](double source, bool vertical)
		{
			const double scale = vertical ? nls.yScale : nls.xScale;
			const double protect = vertical ? nls.yProtect : nls.xProtect;
			double lo = 0.0, hi = 1.0;
			for (int i = 0; i < 40; ++i)
			{
				const double mid = 0.5 * (lo + hi);
				if (NlsMaskMapping::MapCoordinate(mid, scale, nls.curve, nls.geometry, protect) < source)
					lo = mid;
				else
					hi = mid;
			}
			return 0.5 * (lo + hi);
		};
		int count = 0;
		for (const SubtitleBoxRect& box : boxes)
		{
			if (!box.Valid() || count >= MAX_MASK_RECTS) continue;
			MeasurementRect m = SourceRectInCrop(box.left, box.top, box.right, box.bottom,
				crop.x0, crop.y0, crop.x1, crop.y1);
			if (Empty(m)) continue;
			sourceMasks[count] = { static_cast<double>(box.left), static_cast<double>(box.top),
				static_cast<double>(box.right), static_cast<double>(box.bottom) };
			if (in.nlsSubmitted && nls.valid)
				m = { outputOf(m.x0, false), outputOf(m.y0, true), outputOf(m.x1, false), outputOf(m.y1, true) };
			else if (in.nlsSubmitted)
				m = { 0.0, (std::max)(0.0, m.y0 - 0.02), 1.0, (std::min)(1.0, m.y1 + 0.02) };
			masks[count++] = m;
		}
		return count;
	}

	namespace
	{
		template <typename HookT>
		auto ForwardGrainNls(HookT& hook, const NlsMaskMapping::Mapping& nls, int)
			-> decltype(hook.SetGrainNls(nls), void())
		{
			hook.SetGrainNls(nls);
		}
		template <typename HookT>
		void ForwardGrainNls(HookT&, const NlsMaskMapping::Mapping&, long) {}
	}

	std::string DynamicDriveFrame::CompensationUnavailable(bool slotRuns, size_t collected, bool runtimeDisabled)
	{
		if (slotRuns && runtimeDisabled)
			return LedDriveModule::CompensationUnavailableReason(true, true, false);
		if (collected > 0)
			return std::string();
		// Nothing was collected: either the slot is off, or (slot on) the chain's one entry was
		// disabled by libplacebo after loading, or it never loaded.
		const bool shaderLoaded = runtimeDisabled;    // read only when the slot runs
		const bool shaderEnabled = !runtimeDisabled;
		return LedDriveModule::CompensationUnavailableReason(slotRuns, shaderLoaded, shaderEnabled);
	}

	std::string DynamicDriveFrame::MeasurementUnavailable(bool slotRuns, bool passDisabled)
	{
		if (!slotRuns)
			return "slot drive.led_measure is off";
		if (passDisabled)
			return "the measurement pass is disabled by libplacebo";
		return std::string();
	}

	std::string DynamicDriveFrame::RejectionReason(const std::string& validationError)
	{
		return validationError.empty() ? std::string() :
			"configuration rejected: " + validationError + "; LED drive and gamma boost off";
	}

	std::string DynamicDriveFrame::ProfileProblemReason(const std::string& problem)
	{
		return problem.empty() ? std::string() :
			"LED profile ignored (" + problem + "); using built-in values";
	}

	void DynamicDriveFrame::DecideFrame(const DynamicDriveFrameInputs& in, OutputSegments::ColourFrame& colour)
	{
		// Bug hunt 31 H1: the host rejected the configuration (module and boost off): visible. Only
		// on a change of the published reason (no registry call on an ordinary frame).
		const uint64_t rejectionGeneration = RejectionGeneration();
		if (rejectionGeneration != rejectionSeen)
		{
			rejectionSeen = rejectionGeneration;
			const std::string reason = RejectionReason(PublishedRejection());
			if (reason.empty())
				ReleaseFallback(kConfigFallbackId);
			else
				Engage(kConfigFallbackId, reason);
		}
		// D4 #4: a broken/missing LED profile_file is surfaced visibly on change.
		const uint64_t profileGeneration = ProfileProblemGeneration();
		if (profileGeneration != profileProblemSeen)
		{
			profileProblemSeen = profileGeneration;
			const std::string reason = ProfileProblemReason(PublishedProfileProblem());
			if (reason.empty())
				ReleaseFallback(kProfileFallbackId);
			else
				Engage(kProfileFallbackId, reason);
		}
		const pl_frame& image = *in.image;
		const pl_frame& target = *in.target;
		const pl_frame& screen = *in.screen;
		// LED drive, gain in: measurement first (it must see the picture before the gain), then
		// the compensation hook with this frame's parameters.
		const std::shared_ptr<LedDriveModule> led = std::atomic_load(&module);
		// The gamma boost's base is the gamma this frame's output is encoded for (delta 4), not
		// the projector's compensation_eotf.
		const double displayGamma = in.displayGamma;
		if (led)
		{
			led->SetDisplayGamma(displayGamma);
			led->SetBoostReplaced(in.appearanceActive);
		}
		const double configuredBoost = gammaBoost.load(std::memory_order_acquire);
		const double boostExponent = BoostExponentUnderAppearance(configuredBoost, displayGamma, in.appearanceActive);
		{   // FIX1 MUST 6: appearance replaces the gamma boost, visibly
			const FallbackCatalog::Decision replaced = FallbackCatalog::GammaBoostReplaced(
				in.appearanceActive && BoostExponent(configuredBoost, displayGamma) != 1.0);
			// VPV-FALLBACK gamma boost: replaced by appearance
			if (replaced.engaged) Engage(replaced.id.c_str(), replaced.reason); else ReleaseFallback(replaced.id.c_str());
		}
		if (boostExponent != lastLoggedBoostExponent)
		{
			lastLoggedBoostExponent = boostExponent;
			DebugLog::Log("Dynamic Drive: gamma boost %s (exponent %.4f on output gamma %.2f)",
				boostExponent != 1.0 ? "on" : "off", boostExponent, displayGamma);
		}
		if (boostExponent == 1.0 && boostEngaged)
		{
			ReleaseFallback(kBoostFallbackId);
			boostEngaged = false;
		}
		frameModule = led;
		frameBoostExponent = boostExponent;
		frameUsedL5 = false;
		frameCompletesIdleNeutralRedraw = false;
		// F137 (fix-answers-4.md:21): assumed projector HDR curve is ST 2084 PQ EOTF with
		// 203-nit BT.2408 diffuse white (DvMath::NitsFromPq). Without a measured projector HDR
		// curve, hold BOTH the physical projector LED at full light and picture gain at 1.0.
		const bool hdrOutput = (led != nullptr) &&
			(target.color.transfer == PL_COLOR_TRC_PQ || target.color.transfer == PL_COLOR_TRC_HLG);
		frameBlock = led || boostExponent != 1.0 || shadowLift.load(std::memory_order_acquire) > 0.0;
		if (!frameBlock)
		{
			ReleaseFallback("HDR output");
			return;
		}
		// Slot drive.led_compensation off (pipeline_slots_off, Original pathway): no hook state is
		// built at all (modularity sweep: off = no state change).
		if (in.compensationSlotRuns && !compensationConfigured)
		{
			ConfiguredShaderRule compensationRule;
			compensationRule.name = "led_compensation";
			compensationRule.filename = "LED compensation.glsl";
			compensation.Configure({ compensationRule });
			compensationConfigured = true;
		}
		if (in.compensationSlotRuns)
			compensation.Ensure(*in.hookTemplates);
		CompensationGain gain;
		gain.knee = knee.load(std::memory_order_acquire);
		gain.eotf = compensationEotf.load(std::memory_order_acquire);
		if (led)
		{
			// F137: engage/release physical LED full-light hold BEFORE BeginFrame steps the controller.
			constexpr bool hasMeasuredProjectorHdrCurve = false;
			led->SetHdrHold(hdrOutput && !hasMeasuredProjectorHdrCurve);
			// F131: non-video redraws (pause menu redraw or idle-restore neutral repaint) must NOT
			// call BeginFrame (so they never reset the led_idle_restore_s timer or step the controller)
			// and do not measure or disturb the active picture settler. When an idle neutral repaint is
			// awaiting presentation, this frame emits neutral gain = 1.0 and completes the deferred
			// projector light raise strictly AFTER the neutral frame is shown (NotifyNeutralRedrawShown /
			// CollectMeasurements). Real video frames (including resume after idle restore) never force
			// a gain = 1.0 frame, so a restored level < ceiling resumes immediately at its real gain.
			if (in.nonVideoRedraw)
			{
				gain = led->BeginNonVideoRedraw();
				frameCompletesIdleNeutralRedraw = led->IdleRestoreAwaitingNeutralRedraw();
				colour.ledMeasure = false;
			}
			else
			{
				// The look-ahead reads the captured frame: its range as the picture's.
				led->SetSourceRange(*in.sourceRange == "full" ? 1 : *in.sourceRange == "limited" ? 0 : -1);
				// Integration 2026-10-17 (owner: measured, not nominal): the source rate the LED
				// look-ahead converts led_lookahead_ms with is the measured one (the film rate when
				// pulldown is locked, else the measured capture rate); nominal only when nothing is
				// measured yet.
				const double sourceRateHz = CaptureRateBounds::Accepts(in.captureRateHz) ?
					in.captureRateHz : in.nominalSourceRateHz;
				// Render-ahead (design step 6): this frame is rendered ahead of its display, so the
				// gain and the projector drive use the planned refresh it lands on (the chain's next
				// refresh) instead of the wall clock.
				double aheadMs = 0.0;
				if (in.renderAheadActive)
				{
					LARGE_INTEGER qpcFrequency{};
					LARGE_INTEGER qpcNow{};
					if (QueryPerformanceFrequency(&qpcFrequency) && qpcFrequency.QuadPart > 0)
					{
						const int64_t now = QueryPerformanceCounter(&qpcNow) ? qpcNow.QuadPart : 0;
						aheadMs = (in.renderAheadNextVsyncSeconds - static_cast<double>(now) /
							static_cast<double>(qpcFrequency.QuadPart)) * 1000.0;
					}
				}
				gain = aheadMs > 0.0 && aheadMs < 1000.0 ?
					led->BeginFrameAhead(in.sourceSequence, aheadMs, sourceRateHz) :
					led->BeginFrame(in.sourceSequence, sourceRateHz);
				if (led->WantsPredictions())
				{
					// The look-ahead's raw-to-output transfer follows this frame's colour mapping;
					// rebuilt only when that changes.
					const pl_color_map_params* colorMap = in.params->color_map_params ?
						in.params->color_map_params : &pl_color_map_default_params;
					const uint64_t transferSignature = RawTransferSignature(image.color, target.color, colorMap);
					if (transferSignature != rawTransferSignature)
					{
						rawTransferSignature = transferSignature;
						led->SetRawTransfer(std::make_shared<const RawTransfer>(
							BuildRawTransfer(image.color, target.color, colorMap)));
					}
				}
				const HdrPeakAnalysisCrop::TrustedPicture& trusted = *in.trustedPicture;
				// T2.3: seed cold-start / aspect-cut active picture bounds from DV L5 before optical crop settles.
				int actL = trusted.left, actT = trusted.top, actR = trusted.right, actB = trusted.bottom;
				const bool actValid = DvFidelity::ResolveActivePictureBounds(trusted.available,
					trusted.left, trusted.top, trusted.right, trusted.bottom,
					in.dvMetadata, in.sourceWidth, in.sourceHeight, actL, actT, actR, actB);
				frameUsedL5 = actValid && !trusted.available && in.dvMetadata != nullptr
					&& in.dvMetadata->valid && in.dvMetadata->hasActiveArea;
				// Delta 8 R2 / POD1 HIGH-1: pass actual source luma raster dimensions so grainPitch never
				// relies on the symmetric (crop.x0 + crop.x1) heuristic under asymmetric/zoomed crops.
				const pl_tex srcPlane0 = image.num_planes > 0 ? image.planes[0].texture : nullptr;
				// Audit C S1: settle the active measurement rectangle temporally (3 agreeing frames or
				// confirmed cut; hold last valid rect through unreadable/dark frames) so dark night
				// scenes never move the bar rect and pump projector light. DV L5 bitstream metadata
				// adopts immediately on cold start (forceImmediate = frameUsedL5).
				const int rasterW = trusted.rasterWidth > 0 ? trusted.rasterWidth
					: (in.sourceWidth > 0 ? in.sourceWidth
					: (srcPlane0 ? srcPlane0->params.w : static_cast<int>(std::lround(image.crop.x1 - image.crop.x0))));
				const int rasterH = trusted.rasterHeight > 0 ? trusted.rasterHeight
					: (in.sourceHeight > 0 ? in.sourceHeight
					: (srcPlane0 ? srcPlane0->params.h : static_cast<int>(std::lround(image.crop.y1 - image.crop.y0))));
				const VpUnit::SourceStats::ValidatedActivePicture settledPic = activeRectSettler.Update(
					actValid, actL, actT, actR, actB, rasterW, rasterH, in.sceneCut, frameUsedL5,
					in.readableNoBars && !actValid);
				// GEM-201 (PERF-4): POD measurement settings instead of deep-copying LedDriveConfig's vectors/strings every frame.
				const LedDriveModule::MeasurementSettings config = led->MeasurementConfig();
				measurement.SetFrame(ActivePictureRect(settledPic.valid, settledPic.left, settledPic.top,
					settledPic.right, settledPic.bottom,
					image.crop.x0, image.crop.y0, image.crop.x1, image.crop.y1), config.aplWeights,
					boostExponent, in.sourceSequence,
					boostKnee.load(std::memory_order_acquire),
					boostKneeWidth.load(std::memory_order_acquire));
				// Bug hunt 2 (owner 2026-10-17, led_peak_full_coverage): the peak over every pixel, in
				// boxes the share of the screen of the script's full-screen downscale. The screen is
				// the whole output (the script's screenshot).
				const double screenW = screen.crop.x1 - screen.crop.x0;
				const double screenH = screen.crop.y1 - screen.crop.y0;
				measurement.SetPeak(config.peakFullCoverage, screenW, screenH);
				MeasurementRect masks[MAX_MASK_RECTS];
				PixelRect sourceMasks[MAX_MASK_RECTS];
				const int maskCount = config.pictureOnly ? PictureOnlyMasks(in, masks, sourceMasks) : 0;
				measurement.SetMask(masks, maskCount);
				// The look-ahead measures queued raw frames (source raster): the screen in source
				// pixels for the box size, and the current subtitle for their masks.
				{
					const double cropW = image.crop.x1 - image.crop.x0;
					const double cropH = image.crop.y1 - image.crop.y0;
					const double shownW = target.crop.x1 - target.crop.x0;
					const double shownH = target.crop.y1 - target.crop.y0;
					static_cast<LookaheadObserver&>(led->Lookahead()).SetPictureGeometry(
						shownW > 0.0 && cropW > 0.0 ? screenW * cropW / shownW : 0.0,
						shownH > 0.0 && cropH > 0.0 ? screenH * cropH / shownH : 0.0,
						sourceMasks, maskCount);
				}
				// W4-SEAL-FIX (M-3): feed actual active/frame width to LedDriveModule so P7/P9 pan damping never assumes 1920.0.
				const double srcCropW = image.crop.x1 - image.crop.x0;
				const int activeW = (settledPic.valid && settledPic.right > settledPic.left) ? (settledPic.right - settledPic.left)
					: (srcCropW > 0.0 ? static_cast<int>(std::lround(srcCropW)) : (srcPlane0 ? srcPlane0->params.w : 0));
				led->SetSourceFrameWidth(activeW);
				measurement.SetGrain(config.highlightGrainSuppress ? in.grainMap : nullptr, in.grainFloor, image.crop,
					srcPlane0 ? srcPlane0->params.w : 0, srcPlane0 ? srcPlane0->params.h : 0);
				if (config.highlightGrainSuppress && in.grainMap != nullptr && in.nlsSubmitted && in.nlsMapping)
					ForwardGrainNls(measurement, in.nlsMapping(), 0);
				// S2 pushes the measurement hook (and tags it) when its slot runs.
				colour.ledMeasure = in.measureSlotRuns;
			}
		}
		// S2's compensation stage collects the chain (when its slot runs) with these parameters;
		// it is the only emitter of both LED hooks (merge audit C1).
		colour.ledBlock = true;
		colour.ledCompensation = in.compensationSlotRuns;
		OutputSegments::CompensationParams& p = colour.compensation;
		constexpr bool hasMeasuredProjectorHdrCurve = false;
		if (hdrOutput && !hasMeasuredProjectorHdrCurve)
		{
			Engage("HDR output", "HDR output: holding full light");
			p.gain = 1.0;
		}
		else
		{
			ReleaseFallback("HDR output");
			p.gain = gain.active ? gain.gain : 1.0;
		}
		p.knee = gain.knee;
		p.gainDomain = gain.domain == GainDomain::Linear ? 1.0 : 0.0;
		p.eotf = gain.eotf;
		p.boost = boostExponent;
		p.boostKnee = boostKnee.load(std::memory_order_acquire);
		p.boostKneeWidth = boostKneeWidth.load(std::memory_order_acquire);
		p.shadowLift = shadowLift.load(std::memory_order_acquire);
		p.veil = gain.veil;
		p.wtwPassthrough = wtwPassthrough.load(std::memory_order_acquire) ? 1.0 : 0.0;
		p.btbPassthrough = btbPassthrough.load(std::memory_order_acquire) ? 1.0 : 0.0;
		// GEM-LED-EXTRANGE-HOST: full-range output encodes [0, 1] directly (clamping excursions prevents
		// per-channel encode clipping / hue tilt); limited-range output keeps exact SDI/HDMI legal
		// extended codes [4, 1019] over [64, 940] -> [-60/876, 955/876] (unchanged defaults).
		const bool outputFullRange = pl_color_levels_guess(&target.repr) == PL_COLOR_LEVELS_FULL;
		p.extendedFloor = outputFullRange ? 0.0 : (-60.0 / 876.0);
		p.extendedCeiling = outputFullRange ? 1.0 : (955.0 / 876.0);
		// SCO-O-3 (HELD): the surviving codes depend on the colour depth (8-bit: 1..254, not 4..1019), so
		// a WTW excursion cannot clip one channel alone. Codes -> signal: (code - black) / (white - black),
		// black 16 and white 235 scaled by 2^(n-8) when limited, 0 and 2^n - 1 when full. At 10 bits the
		// integer-valued doubles give exactly -60/876 and 955/876 (and 0, 1 when full), as above.
		const SigmaDeltaDomain::Domain outputDomain =
			SigmaDeltaDomain::FromTarget(target.repr, in.resolvedOutputBitDepth);
		// Unsupported/float depths other than 12-bit fall back to 10-bit span (matching LED compensation.glsl default 876.0).
		const bool exactDomain = outputDomain.supported || outputDomain.color == 12;
		const int spanBits = exactDomain ? outputDomain.color : 10;
		const SigmaDeltaDomain::CodeLimits spanCodes = SigmaDeltaDomain::Limits(spanBits, outputFullRange);
		if (exactDomain)
		{
			const double whiteCode = spanCodes.White();
			p.extendedFloor = (spanCodes.min - spanCodes.black) / (whiteCode - spanCodes.black);
			p.extendedCeiling = (spanCodes.max - spanCodes.black) / (whiteCode - spanCodes.black);
		}
		p.codeSpan = (std::max)(spanCodes.White() - spanCodes.Black(), 2.0);
		p.lumaKr = LumaCoeff::kBt709Kr;
		p.lumaKb = LumaCoeff::kBt709Kb;
		if (const pl_raw_primaries* outPrim = pl_raw_primaries_get(target.color.primaries))
		{
			const double r[2] = { outPrim->red.x, outPrim->red.y };
			const double g[2] = { outPrim->green.x, outPrim->green.y };
			const double b[2] = { outPrim->blue.x, outPrim->blue.y };
			const double w[2] = { outPrim->white.x, outPrim->white.y };
			double kr = LumaCoeff::kBt709Kr, kg = LumaCoeff::kBt709Kg, kb = LumaCoeff::kBt709Kb;
			DolbyVisionTrims::LuminanceWeights(r, g, b, w, kr, kg, kb);
			p.lumaKr = kr;
			p.lumaKb = kb;
		}
		frameCompensationIdentity = p.gain == 1.0 && p.boost == 1.0 && !(p.shadowLift * p.veil > 0.0);
	}

	void DynamicDriveFrame::AfterCollect(const DynamicDriveFrameInputs& in, size_t compensationHooks, size_t compensationLoaded)
	{
		const std::shared_ptr<LedDriveModule> led = std::move(frameModule);
		frameModule.reset();
		const double boostExponent = frameBoostExponent;
		const bool identity = frameCompensationIdentity;
		frameCompensationIdentity = false;
		if (!frameBlock)
		{
			MergeModuleFallbacks(led);
			return;
		}
		// GEM-200 (PERF-3): an identity frame intentionally skips pushing the hook when loaded;
		// preserve missing-shader detection by checking compensationLoaded (or SubmittedCount for 2-arg callers).
		const size_t effectiveHooks = compensationHooks > 0 ? compensationHooks :
			(identity && in.compensationSlotRuns && !compensationRuntimeDisabled ?
				(compensationLoaded > 0 ? compensationLoaded : compensation.SubmittedCount(false)) : 0);
		// Module findings 2026-10-24 item 1: compensate dims the LED only because this hook
		// brightens the picture by the same amount. When it does not run this frame (slot off,
		// shader not loaded, or disabled by libplacebo) the module holds full drive and shows
		// "Fallbacks engaged: LED drive (held at full: ...)"; cheap when unchanged. Also when the
		// hook is skipped, not only when it is pushed.
		const std::string unavailable = CompensationUnavailable(in.compensationSlotRuns,
			effectiveHooks, compensationRuntimeDisabled);
		if (led)
		{
			led->SetCompensationAvailable(unavailable.empty(), unavailable);
			// Owner decision 2026-10-25: compensate holds full drive while its measurement is off.
			const std::string measurementOff = MeasurementUnavailable(in.measureSlotRuns, measurementDisabledLogged);
			led->SetMeasurementAvailable(measurementOff.empty(), measurementOff);
		}
		if (boostExponent != 1.0 && compensationHooks == 0)
		{
			if (!boostMissingLogged)
				DebugLog::Log("Dynamic Drive: WARNING gamma boost NOT applied - shaders\\LED compensation.glsl did not load or was disabled; the picture is plain output_gamma (exponent %.4f missing)",
					boostExponent);
			boostMissingLogged = true;
			// No silent fallbacks (owner rule): the boost's loss is visible, not log-only. A slot the
			// user switched off is a choice, not a fallback: log only (modularity sweep).
			if (in.compensationSlotRuns)
			{
				Engage(kBoostFallbackId, "not applied: " + unavailable + "; the picture is plain output_gamma");
				boostEngaged = true;
			}
			else if (boostEngaged)
			{
				ReleaseFallback(kBoostFallbackId);
				boostEngaged = false;
			}
		}
		else if (compensationHooks > 0)
		{
			if (boostMissingLogged)
				DebugLog::Log("Dynamic Drive: gamma boost applied again (compensation hook running)");
			boostMissingLogged = false;
			ReleaseFallback(kBoostFallbackId);
			boostEngaged = false;
		}
		MergeModuleFallbacks(led);
	}

	void DynamicDriveFrame::OnHookErrors(const uint64_t* disabledSignatures, int count)
	{
		// The chain latches its own entry; the adapter remembers it for the hold's reason.
		if (compensation.MarkRuntimeFailures(disabledSignatures, count))
			compensationRuntimeDisabled = true;
		const std::shared_ptr<LedDriveModule> led = std::atomic_load(&module);
		for (int i = 0; led && !measurementDisabledLogged && i < count; ++i)
			if (disabledSignatures[i] == measurement.Hook()->signature)
			{
				DebugLog::Log("Dynamic Drive: WARNING libplacebo disabled the measurement pass; the LED keeps its last statistics");
				measurementDisabledLogged = true;
				UpdateMeasurementFallback();
			}
	}

	void DynamicDriveFrame::CollectMeasurements()
	{
		LedDrive::DeferredCopies& deferred = LedDrive::DeferredCopies::ForThisThread();
		if (deferred.Armed() && deferred.Defer(collectAlive, this, -1, &DynamicDriveFrame::CollectDeferredThunk))
			return;   // runs at the frame's end, after the submit
		CollectMeasurementsNow();
	}

	void DynamicDriveFrame::CollectDeferredThunk(void* self, int)
	{
		static_cast<DynamicDriveFrame*>(self)->CollectMeasurementsNow();
	}

	void DynamicDriveFrame::NotifyNeutralRedrawShown()
	{
		if (!frameCompletesIdleNeutralRedraw)
			return;
		frameCompletesIdleNeutralRedraw = false;
		const std::shared_ptr<LedDriveModule> led = std::atomic_load(&module);
		if (led)
			led->NotifyNeutralRedrawShown();
	}

	void DynamicDriveFrame::CollectMeasurementsNow()
	{
		// F131: runs after frame submit/present — complete any deferred idle light raise now that
		// the neutral non-video repaint has been shown on screen.
		NotifyNeutralRedrawShown();
		const std::shared_ptr<LedDriveModule> led = std::atomic_load(&module);
		if (!led)
			return;
		std::vector<RawMeasurement> measured;
		std::vector<uint64_t> measuredSequences;
		measurement.Collect(measured, 0, &measuredSequences);
		for (size_t i = 0; i < measured.size(); ++i)
			led->SubmitMeasurement(measured[i], measuredSequences[i]);
		// Module findings item 7 / silent-fallbacks batch part 3 #1: results arriving more than
		// MeasurementHook::LATE_FRAMES late, or frames not measured (the readback ring's note),
		// mean the LED follows old statistics: visible, never log-only. The entry stays until no
		// note has come for two seconds, and its text carries no counts, so an intermittent
		// note neither flaps the heading nor rewrites it every frame.
		const std::string note = measurement.LateNote();
		const uint64_t now = GetTickCount64();
		if (!note.empty())
		{
			lateNoteTick = now;
			readbacksReason = note.rfind("readbacks late", 0) == 0 ? note :
				std::string("readbacks behind: frames not measured; the LED follows the last statistics");
		}
		const bool losing = lateNoteTick != 0 && now - lateNoteTick < 2000;
		const bool downgraded = measurement.NativeReadbackFailed();
		if (losing != readbacksLosing || (losing && readbacksReason != readbacksEngagedReason) || downgraded != readbackDowngraded)
		{
			readbacksLosing = losing;
			readbacksEngagedReason = losing ? readbacksReason : std::string();
			readbackDowngraded = downgraded;
			UpdateMeasurementFallback();
		}
	}

	void DynamicDriveFrame::UpdateMeasurementFallback()
	{
		if (measurementDisabledLogged)
			Engage(kMeasurementFallbackId, "libplacebo disabled the measurement pass; the LED follows the last statistics");
		else if (readbacksLosing)
			Engage(kMeasurementFallbackId, readbacksEngagedReason);
		else if (readbackDowngraded)   // bug hunt 31 M1: a latency downgrade, visible even while results keep up
			Engage(kMeasurementFallbackId, "libplacebo readback for the session (the non-blocking readback failed)");
		else
			ReleaseFallback(kMeasurementFallbackId);
	}

	void DynamicDriveFrame::Release()
	{
		measurement.Release();
		compensation.Clear();
		compensationConfigured = false;
		// A new renderer reloads both hooks: their libplacebo state starts over.
		compensationRuntimeDisabled = false;
		measurementDisabledLogged = false;
		readbacksLosing = false;
		readbackDowngraded = false;
		lateNoteTick = 0;
		readbacksEngagedReason.clear();
		frameCompletesIdleNeutralRedraw = false;
		activeRectSettler.Reset();
		UpdateMeasurementFallback();
		if (boostEngaged)
		{
			ReleaseFallback(kBoostFallbackId);
			boostEngaged = false;
		}
		ReleaseFallback(kConfigFallbackId);
		ReleaseFallback(kProfileFallbackId);
		ReleaseFallback("HDR output");
		rejectionSeen = 0;
		profileProblemSeen = 0;
		for (const std::string& prevId : mergedModuleFallbackIds)
			ReleaseFallback(prevId.c_str());
		mergedModuleFallbackIds.clear();
	}

	void DynamicDriveFrame::Engage(const char* id, const std::string& reason)
	{
		if (fallbacks.Engage(id, reason))
			DebugLog::Log("%s", fallbacks.Heading().c_str());
	}

	void DynamicDriveFrame::ReleaseFallback(const char* id)
	{
		if (fallbacks.Release(id))
			DebugLog::Log("%s", fallbacks.Heading().c_str());
	}

	void DynamicDriveFrame::MergeModuleFallbacks(const std::shared_ptr<LedDriveModule>& led)
	{
		// Module findings items 1 and 2 + GEM-185: every entry the module publishes ("LED drive",
		// "projector", cut-judge fallbacks, "projector framing", etc.) joins the renderer's heading;
		// released when the module clears it or goes away. Engage/Release return at once when unchanged.
		// Audit N1: with no module and nothing engaged, no registry calls (the LED-off frame).
		if (!led && mergedModuleFallbackIds.empty())
			return;
		// POD1-M7: reuse hoisted scratch buffers across frames (zero steady-state per-frame allocation).
		scratchModuleEntries.clear();
		if (led)
			led->FallbackEntriesInto(scratchModuleEntries);
		scratchModuleIds.clear();
		for (const FallbackStatus::Entry& entry : scratchModuleEntries)
		{
			Engage(entry.id.c_str(), entry.reason);
			if (std::find(scratchModuleIds.begin(), scratchModuleIds.end(), entry.id) == scratchModuleIds.end())
				scratchModuleIds.push_back(entry.id);
		}
		for (const std::string& prevId : mergedModuleFallbackIds)
		{
			if (std::find(scratchModuleIds.begin(), scratchModuleIds.end(), prevId) == scratchModuleIds.end())
				ReleaseFallback(prevId.c_str());
		}
		mergedModuleFallbackIds.swap(scratchModuleIds);
	}

	bool DynamicDriveFrame::OnResync(bool full, bool timing, uint64_t sourceSequence, double sourceRateHz)
	{
		if (full)
			activeRectSettler.Reset();
		const std::shared_ptr<LedDriveModule> led = Module();
		if (!led)
			return false;
		VpIndicator::CounterMask mask = 0;
		if (full)
			mask |= VpIndicator::Bit(VpIndicator::kFull);
		if (timing)
			mask |= VpIndicator::Bit(VpIndicator::kTiming);
		return VpResync::ApplyToLed(*led, mask, sourceSequence, sourceRateHz) != VpResync::ResyncAction::None;
	}

	// F140: Decoupled seek scene-jump hook so Dynamic Drive restarts even when resync_event is off.
	bool DynamicDriveFrame::OnSeekSceneJump(uint64_t sourceSequence, double sourceRateHz)
	{
		activeRectSettler.Reset();
		const std::shared_ptr<LedDriveModule> led = Module();
		if (!led)
			return false;
		led->OnSourceRestart(sourceSequence, sourceRateHz);
		return true;
	}
}
