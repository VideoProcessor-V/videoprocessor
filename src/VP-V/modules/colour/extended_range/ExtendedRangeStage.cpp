#include <pch.h>
#include "ExtendedRangeStage.h"

#include <DebugLog.h>
#include <VP-V/core/vprenderer/PassTimerHook.h>

#include <chrono>
#include <cstdlib>
#include <limits>
#include <sstream>

// WP-13: moved from LibplaceboVideoRenderer.cpp (RenderLocked's Stage 10 block, the hook-failure
// scan after the render). Statement order and log text unchanged.
namespace ExtendedRangeStage
{
	ExtendedRange::Settings SettingsFor(const Frame& frame)
	{
		ExtendedRange::Settings settings;
		settings.piecewiseTransfers = settings.wideSourcePrimaries =
			settings.calibrationLut = settings.hdrPassthrough = frame.moreCases;
		settings.hdrDynamicToneMapping = frame.hdrDynamicToneMapping;   // audit 2026-10-16
		return settings;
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
		// frames then get the same label, so no frame is converted twice.
		const bool relabelled = extended.Active();
		// A one-plane RGB source (the subtitle move's composed picture, an RGB capture) takes the
		// carry's texture form (ExtendedRange.cpp).
		ExtendedRange::Prepare(extended, hooks, sourceColor, targetColor, list, frame.singlePlaneRgb);
		// Logged on any change of the description (a LUT attached, a mode change while active).
		const std::string description = ExtendedRange::Describe(extended);
		if (description != described && (frame.preserve || logged >= 0))
		{
			described = description;
			logged = static_cast<int>(extended.reason);
			DebugLog::Log("Extended range (BTB/WTW): %s", description.c_str());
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
		PublishStatus(frame.preserve);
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
		const PassTimerHook::Hook* timers = nullptr;
		{
			std::lock_guard<std::mutex> guard(shownMutex);
			timers = statusTimers;
		}
		std::string line;
		if (preserve)   // off only on the Original pathway (ApplyOriginal): silent there
		{
			const FallbackCatalog::Decision clip = Fallback(true);
			if (!slotRuns)
				line = "off (colour.extended_range switched off in pipeline_slots_off)";
			else if (clip.engaged)
				line = clip.reason;
			else if (!decision.Active())
				line = std::string("not needed: ") + ExtendedRange::Describe(decision);
			else
			{
				if (timers != nullptr)
				{
					const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
					if (now >= costNextSeconds)   // the readout is formatted at most once a second
					{
						costNextSeconds = now + 1.0;
						const std::string fresh = MeasuredCost(*timers);
						if (!fresh.empty())
							costText = fresh;
					}
				}
				line = "kept (" + (costText.empty() ? std::string("cost not measured yet") : costText) + ")";
			}
		}
		if (line != published)
		{
			published = line;
			std::lock_guard<std::mutex> guard(shownMutex);
			shown = line;
		}
	}

	std::string Stage::StatusShown(const PassTimerHook::Hook* timers) const
	{
		std::lock_guard<std::mutex> guard(shownMutex);
		statusTimers = timers;
		return shown;
	}

	void Stage::Release()
	{
		hooks.Release();
		published.clear();
		costText.clear();
		costNextSeconds = 0.0;
		std::lock_guard<std::mutex> guard(shownMutex);
		shown.clear();
		statusTimers = nullptr;
	}

	void Stage::NoteDisabledHooks(const uint64_t* disabled, int count)
	{
		for (int i = 0; !hookFailed && i < count; ++i)
			if (hooks.Owns(disabled[i]))
			{
				hookFailed = true;
				DebugLog::Log("Extended range (BTB/WTW): WARNING libplacebo disabled its hook; off until VP restarts (today's path)");
			}
	}

	FallbackCatalog::Decision Stage::Fallback(bool preserveRequested) const
	{
		return FallbackCatalog::BtbWtw(preserveRequested && slotRuns,
			decision.reason == ExtendedRange::Reason::HookFailed ? FallbackCatalog::BtbWtwClip::HookFailed :
			decision.reason == ExtendedRange::Reason::TemporalMix ? FallbackCatalog::BtbWtwClip::FrameMixing :
			mixClipsBtb ? FallbackCatalog::BtbWtwClip::MixClipsBtb : FallbackCatalog::BtbWtwClip::None);
	}
}
