// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include "ExtendedRangeStage.h"

#include <DebugLog.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <utility>

// WP-13: moved from LibplaceboVideoRenderer.cpp (RenderLocked's Stage 10 block, the hook-failure
// scan after the render). Statement order and log text unchanged.
namespace ExtendedRangeStage
{
	namespace
	{
		bool SameFloatBits(float a, float b)
		{
			return std::memcmp(&a, &b, sizeof(float)) == 0;
		}

		// Matches every field read by ExtendedRange::Describe() (ExtendedRange.cpp).
		bool SameDescribeInputs(const ExtendedRange::Decision& a, const ExtendedRange::Decision& b)
		{
			if (a.reason != b.reason || a.hdrToSdr != b.hdrToSdr ||
				a.hdrRemainderSpace != b.hdrRemainderSpace || a.hdrRgbFloatOnly != b.hdrRgbFloatOnly)
				return false;
			if (!a.Active())
				return true;
			return a.source.kind == b.source.kind &&
				SameFloatBits(a.source.param, b.source.param) &&
				a.output.kind == b.output.kind &&
				SameFloatBits(a.output.param, b.output.param) &&
				a.convertGamma == b.convertGamma &&
				a.sourcePrimaries == b.sourcePrimaries &&
				a.convertPrimaries == b.convertPrimaries &&
				a.libplaceboMapsPrimaries == b.libplaceboMapsPrimaries &&
				a.gamutClip == b.gamutClip &&
				a.hdrPassthrough == b.hdrPassthrough &&
				(a.lut != nullptr) == (b.lut != nullptr);
		}

		// SCO-C-6: the reasons where a BTB/WTW carry is possible in principle but is refused (a switch, an
		// unsupported transfer/LUT/primaries pairing, HDR mapping): the picture is clipped there, so it is a
		// visible "not kept". Off, HdrSource and HdrOutput are design exclusions ("not needed", released).
		bool IsRefusal(ExtendedRange::Reason reason)
		{
			switch (reason)
			{
			case ExtendedRange::Reason::CalibrationLut:
			case ExtendedRange::Reason::SourceTransfer:
			case ExtendedRange::Reason::OutputTransfer:
			case ExtendedRange::Reason::SourcePrimaries:
			case ExtendedRange::Reason::OutputPrimaries:
			case ExtendedRange::Reason::HdrMapped:
			case ExtendedRange::Reason::LutUnsupported:
				return true;
			default:
				return false;
			}
		}

		FallbackCatalog::BtbWtwClip BtbWtwClipKind(const ExtendedRange::Decision& d, bool mixClipsBtb)
		{
			return d.reason == ExtendedRange::Reason::HookFailed ? FallbackCatalog::BtbWtwClip::HookFailed :
				d.reason == ExtendedRange::Reason::TemporalMix ? FallbackCatalog::BtbWtwClip::FrameMixing :
				IsRefusal(d.reason) ? FallbackCatalog::BtbWtwClip::Refused :
				mixClipsBtb ? FallbackCatalog::BtbWtwClip::MixClipsBtb : FallbackCatalog::BtbWtwClip::None;
		}
	}
	ExtendedRange::Settings SettingsFor(const Frame& frame)
	{
		ExtendedRange::Settings settings;
		settings.piecewiseTransfers = settings.wideSourcePrimaries =
			settings.calibrationLut = settings.hdrPassthrough = frame.moreCases;
		settings.hdrDynamicToneMapping = frame.hdrDynamicToneMapping;   // audit 2026-10-16
		settings.hdrToSdr = frame.hdrToSdr;
		settings.hdrRemainderSpace = frame.hdrRemainderSpace;
		settings.hdrSourceIsFloat = frame.hdrSourceIsFloat;
		return settings;
	}

	void PopulateHdrToSdrFacts(Frame& frame, const pl_frame& sourceFrame, const pl_color_space& targetColor)
	{
		frame.hdrToSdr = false;
		frame.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::None;
		frame.hdrSourceIsFloat = false;
		if (!pl_color_transfer_is_hdr(sourceFrame.color.transfer) ||
			pl_color_transfer_is_hdr(targetColor.transfer))
		{
			return;
		}
		bool allPlanesFloat = sourceFrame.num_planes > 0;
		for (int i = 0; i < sourceFrame.num_planes; ++i)
		{
			const pl_tex tex = sourceFrame.planes[i].texture;
			if (!tex || !tex->params.format || tex->params.format->type != PL_FMT_FLOAT)
			{
				allPlanesFloat = false;
				break;
			}
		}
		frame.hdrSourceIsFloat = allPlanesFloat;

		if (sourceFrame.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION)
		{
			frame.hdrToSdr = true;
			frame.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::DvPostReshape;
			return;
		}
		if (pl_color_system_is_ycbcr_like(sourceFrame.repr.sys))
		{
			const enum pl_color_levels levels = pl_color_levels_guess(&sourceFrame.repr);
			if (levels == PL_COLOR_LEVELS_LIMITED || frame.hdrSourceIsFloat)
			{
				frame.hdrToSdr = true;
				frame.hdrRemainderSpace = ExtendedRange::HdrRemainderSpace::YCbCrLimited;
			}
			return;
		}
		if (sourceFrame.repr.sys == PL_COLOR_SYSTEM_RGB ||
			(sourceFrame.repr.sys == PL_COLOR_SYSTEM_UNKNOWN && sourceFrame.num_planes == 1))
		{
			const enum pl_color_levels levels = pl_color_levels_guess(&sourceFrame.repr);
			frame.hdrToSdr = true;
			frame.hdrRemainderSpace = (levels == PL_COLOR_LEVELS_LIMITED)
				? ExtendedRange::HdrRemainderSpace::YCbCrLimited
				: ExtendedRange::HdrRemainderSpace::RgbFullRange;
		}
	}

	Frame BuildHostFrame(bool preserve, bool moreCases, bool hdrDynamicToneMapping,
		bool temporalActive, bool temporalMixing,
		const pl_frame& sourceFrame, const pl_frame& targetFrame, bool slotRuns)
	{
		Frame frame;
		frame.preserve = preserve;
		frame.moreCases = moreCases;
		frame.hdrDynamicToneMapping = hdrDynamicToneMapping;
		frame.temporalActive = temporalActive;
		frame.temporalMixing = temporalMixing;
		frame.singlePlaneRgb = sourceFrame.num_planes == 1;
		frame.targetLut = targetFrame.lut;
		frame.targetLutType = targetFrame.lut ? targetFrame.lut_type : PL_LUT_UNKNOWN;
		frame.slotRuns = slotRuns;
		PopulateHdrToSdrFacts(frame, sourceFrame, targetFrame.color);
		return frame;
	}

	// Stage 10: BTB/WTW through libplacebo for SDR. Decided on this frame's source and target;
	// libplacebo is then told the source is in the target's colour space and VP's hooks do the
	// conversion.
	bool Stage::Prepare(const Frame& frame, pl_color_space& sourceColor, const pl_color_space& targetColor,
		std::vector<const pl_hook*>& list)
	{
		slotRuns = frame.slotRuns;
		ExtendedRange::Decision extended = ExtendedRange::Decide(frame.preserve && frame.slotRuns, SettingsFor(frame),
			sourceColor, targetColor, frame.targetLut, frame.targetLutType);
		if (extended.Active() && hookFailed)
			extended = ExtendedRange::Decision{ ExtendedRange::Reason::HookFailed };
		// Hunt 2 (08 #1): a late restore cannot follow libplacebo's frame mix.
		if (frame.temporalActive)
			extended = ExtendedRange::ForTemporal(extended, frame.temporalMixing);
		// Hunt 2 (08 #1): true when Prepare relabels sourceColor; the temporal renderer's retained
		// frames then get the same label, so no frame is converted twice. (F53 HDR->SDR does not relabel.)
		const bool relabelled = extended.Active() && !extended.hdrToSdr;
		// A one-plane RGB source (the subtitle move's composed picture, an RGB capture) takes the
		// carry's texture form (ExtendedRange.cpp).
		ExtendedRange::Prepare(extended, hooks, sourceColor, targetColor, list, frame.singlePlaneRgb);
		// Logged on any change of the description (a LUT attached, a mode change while active).
		if (!hasDescribedDecision || !SameDescribeInputs(extended, lastDescribeDecision))
		{
			cachedDescription = ExtendedRange::Describe(extended);
			lastDescribeDecision = extended;
			hasDescribedDecision = true;
		}
		if ((frame.preserve || logged >= 0) && cachedDescription != described)
		{
			described = cachedDescription;
			logged = static_cast<int>(extended.reason);
			DebugLog::Log("Extended range (BTB/WTW): %s", cachedDescription.c_str());
		}
		// Hunt 2 (08 #2): libplacebo's frame mixer linearises each frame with a clamp at 0 (no
		// fork): mixed refreshes lose BTB, WTW is kept.
		mixClipsBtb = extended.Active() && frame.temporalMixing;
		if (mixClipsBtb != mixLogged)
		{
			mixLogged = mixClipsBtb;
			if (mixClipsBtb)
				DebugLog::Log("Extended range (BTB/WTW): libplacebo smooth motion (frame mixing) clips BTB on mixed refreshes "
					"(libplacebo limitation; WTW kept); VP's own motion engine keeps both");
		}
		if (extended.lut != nullptr && (extended.lut != scannedLut || extended.lut->signature != scannedLutSignature))
		{
			scannedLut = extended.lut;
			scannedLutSignature = extended.lut->signature;
			const size_t clamped = ExtendedRange::CountNonPositiveBoundarySlopes(extended.lut);
			if (clamped > 0)
				// VPV-FALLBACK lut_boundary_clamp: external .cube outer-cell white/black ceiling protection (input-table clamp, not a stage downgrade)
				DebugLog::Log("Extended range (BTB/WTW): calibration LUT (%dx%dx%d) has %zu non-positive outer-cell boundary slopes; BTB/WTW extrapolation clamps those boundaries flat to prevent inversion",
					extended.lut->size[0], extended.lut->size[1], extended.lut->size[2], clamped);
		}
		else if (extended.lut == nullptr)
		{
			scannedLut = nullptr;
			scannedLutSignature = 0;
		}
		decision = extended;
		// F53: only HDR/DV to SDR (HdrSource && !outputHdr) should be labelled as "not kept in this build (HDR/DV to SDR)".
		// Handle it before PublishStatus so SDR->HDR (HdrOutput) and HDR passthrough-off never get mislabelled and shown is written once.
		if (frame.preserve && slotRuns && decision.reason == ExtendedRange::Reason::HdrSource &&
			!pl_color_transfer_is_hdr(targetColor.transfer))
		{
			const FallbackCatalog::BtbWtwClip clipKind = BtbWtwClipKind(decision, mixClipsBtb);
			std::string line = (decision.hdrToSdr && decision.hdrRgbFloatOnly && decision.hdrRgbStatusNote != nullptr)
				? std::string(decision.hdrRgbStatusNote)
				: (std::string("not kept in this build (HDR/DV to SDR): ") +
					(hasDescribedDecision ? cachedDescription : ExtendedRange::Describe(decision)));
			statusPublishedValid = true;
			publishedPreserve = frame.preserve;
			publishedSlotRuns = slotRuns;
			publishedClip = clipKind;
			publishedReason = decision.reason;
			if (line != published)
			{
				published = std::move(line);
				std::lock_guard<std::mutex> guard(shownMutex);
				shown = published;
			}
		}
		else
		{
			PublishStatus(frame.preserve);
		}
		return relabelled;
	}

	namespace
	{
		// The measured GPU cost of colour.extended_range from the renderer's ONE pass timer (PassTimerHook, sampled 1 in
		// N refreshes): the sum of the mean ms of every timed GPU pass whose libplacebo description carries a
		// "VP extended range:" shader (the same attribution rule as GpuAttribution's extended_range owner). The timer's
		// own readout is the only public view of its statistics, so its rows are read back. Empty = no sample yet.
		std::string MeasuredCost(const PassTimerHook::Hook& timers)
		{
			const uint32_t everyN = timers.sampler.EveryN();
			std::istringstream rows(timers.acc.Readout(everyN, std::numeric_limits<size_t>::max()));
			std::string row;
			double totalMs = 0.0;
			int passes = 0;
			bool gpuSection = false;
			while (std::getline(rows, row))
			{
				if (row.rfind("  GPU pass total", 0) == 0) { gpuSection = true; continue; }
				if (row.rfind("  ", 0) == 0 && row.rfind("    ", 0) != 0) { gpuSection = false; continue; }   // next kind
				if (!gpuSection || row.find("VP extended range:") == std::string::npos)
					continue;
				char* end = nullptr;
				const double meanMs = std::strtod(row.c_str(), &end);
				if (end != row.c_str() && meanMs > 0.0) { totalMs += meanMs; ++passes; }
			}
			if (passes == 0)
				return std::string();
			char text[160];
			std::snprintf(text, sizeof(text), "GPU %.3f ms avg per timed frame over %d pass%s, 1 in %u sampled", totalMs, passes,
				passes == 1 ? "" : "es", everyN ? everyN : 1);
			return text;
		}
	}

	void Stage::PublishStatus(bool preserve)
	{
		const PassTimerHook::Hook* const timers = statusTimers.load(std::memory_order_acquire);
		const FallbackCatalog::BtbWtwClip clipKind = BtbWtwClipKind(decision, mixClipsBtb);
		const bool activeKept = preserve && slotRuns && clipKind == FallbackCatalog::BtbWtwClip::None && decision.Active();
		bool costChanged = false;
		if (activeKept && timers != nullptr)
		{
			const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
			if (now >= costNextSeconds)   // the readout is formatted at most once a second
			{
				costNextSeconds = now + 1.0;
				const std::string fresh = MeasuredCost(*timers);
				if (!fresh.empty() && fresh != costText)
				{
					costText = fresh;
					costChanged = true;
				}
			}
		}
		if (statusPublishedValid && !costChanged &&
			preserve == publishedPreserve &&
			slotRuns == publishedSlotRuns &&
			clipKind == publishedClip &&
			decision.reason == publishedReason)
		{
			return;
		}
		std::string line;
		if (preserve)   // off only on the Original pathway (ApplyOriginal): silent there
		{
			if (!slotRuns)
				line = "off (colour.extended_range switched off in pipeline_slots_off)";
			else
			{
				const FallbackCatalog::Decision clip = Fallback(true);
				if (clip.engaged)
					line = clip.reason;
				else if (!decision.Active())
					line = std::string("not needed: ") + (hasDescribedDecision ? cachedDescription : ExtendedRange::Describe(decision));
				else
					line = "kept (" + (costText.empty() ? std::string("cost not measured yet") : costText) + ")";
			}
		}
		statusPublishedValid = true;
		publishedPreserve = preserve;
		publishedSlotRuns = slotRuns;
		publishedClip = clipKind;
		publishedReason = decision.reason;
		if (line != published)
		{
			published = std::move(line);
			std::lock_guard<std::mutex> guard(shownMutex);
			shown = published;
		}
	}

	std::string Stage::StatusShown(const PassTimerHook::Hook* timers) const
	{
		std::lock_guard<std::mutex> guard(shownMutex);
		statusTimers.store(timers, std::memory_order_release);
		return shown;
	}

	void Stage::Release()
	{
		hooks.Release();
		decision = ExtendedRange::Decision{};
		hookFailed = false;   // SCO-C-5: a rebuilt hook set starts clean (the next Prepare re-decides)
		mixLogged = false;
		mixClipsBtb = false;
		slotRuns = true;
		scannedLut = nullptr;
		scannedLutSignature = 0;
		hasDescribedDecision = false;
		lastDescribeDecision = ExtendedRange::Decision{};
		cachedDescription.clear();
		statusPublishedValid = false;
		publishedPreserve = false;
		publishedSlotRuns = false;
		publishedClip = FallbackCatalog::BtbWtwClip::None;
		publishedReason = ExtendedRange::Reason::Off;
		published.clear();
		costText.clear();
		costNextSeconds = 0.0;
		std::lock_guard<std::mutex> guard(shownMutex);
		shown.clear();
		statusTimers.store(nullptr, std::memory_order_release);
	}

	void Stage::NoteDisabledHooks(const uint64_t* disabled, int count)
	{
		for (int i = 0; !hookFailed && disabled && i < count; ++i)
			if (hooks.Owns(disabled[i]))
			{
				hookFailed = true;
				decision = ExtendedRange::Decision{ ExtendedRange::Reason::HookFailed };
				// VPV-FALLBACK colour.btb_wtw_clipped (published via Stage::Fallback -> FallbackCatalog::BtbWtw HookFailed)
				DebugLog::Log("Extended range (BTB/WTW): WARNING libplacebo disabled its hook; off until the hooks are rebuilt (today's path)");
				PublishStatus(publishedPreserve);
			}
	}

	FallbackCatalog::Decision Stage::Fallback(bool preserveRequested) const
	{
		const FallbackCatalog::BtbWtwClip clipKind = BtbWtwClipKind(decision, mixClipsBtb);
		const std::string detail = clipKind != FallbackCatalog::BtbWtwClip::Refused ? std::string() :
			hasDescribedDecision ? cachedDescription : ExtendedRange::Describe(decision);
		return FallbackCatalog::BtbWtw(preserveRequested && slotRuns, clipKind, detail);
	}
}
