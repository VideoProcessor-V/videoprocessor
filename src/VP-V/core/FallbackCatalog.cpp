// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line FallbackCatalog decision builders and trackers (see FallbackCatalog.h).
#include <VP-V/core/FallbackCatalog.h>
#include <VideoFrameEncoding.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace FallbackCatalog
{
	Decision SourceResolutionHeld(const std::string& note)
	{
		if (note.empty())
			return Released("source resolution held");
		return Engaged("source resolution held", note + "; the native size is rendered");
	}

	Decision SourceResolutionGpu(const std::string& error)
	{
		if (error.empty())
			return Released("source resolution GPU");
		return Engaged("source resolution GPU", "the source-resolution monitor's GPU step failed (" + error +
			"); no new reading for about a minute, then it tries again");
	}

	Decision GeometryDetectUnknown(const std::string& unknownIds)
	{
		if (unknownIds.empty())
			return Released("source geometry detect");
		return Engaged("source geometry detect", "source_geometry_detect: unknown entries ignored (" + unknownIds + ")");
	}

	Decision RetiredSettingValues(const std::string& sessionText)
	{
		if (sessionText.empty())
			return Released("retired setting value");
		return Engaged("retired setting value", "a removed choice in the saved settings runs as its default: " + sessionText);
	}

	Decision InvalidSettingValues(const std::string& sessionText)
	{
		if (sessionText.empty())
			return Released("invalid setting value");
		return Engaged("invalid setting value", "a saved value is not recognised, so the setting keeps its previous value: " + sessionText);
	}

	Decision SceneCutU7Unknown(bool persistent, const std::string& why)
	{
		const char* const id = "input.scene_cut_u7_unknown";
		if (!persistent)
			return Released(id);
		return Engaged(id, "scene cuts: U7 has no answer (" + why +
			"); NLS / crop / subtitle resets see no cuts; Bill's scene analysis is not run on the VP-V pathway");
	}

	Decision DitherNeed(bool requested, const std::string& missing)
	{
		if (!requested || missing.empty())
			return Released("dither need");
		return Engaged("dither need", "Dither need: unavailable (" + missing + "); sigma-delta at its base amplitude");
	}

	Decision DitherNeedInactive(bool requested, const std::string& reason)
	{
		if (!requested || reason.empty())
			return Released("dither need");
		return Engaged("dither need", "Dither need: inactive (" + reason + "); no extra dither is added");
	}

	Decision Dither(bool requested, DitherDrop drop, const std::string& detail)
	{
		if (!requested || drop == DitherDrop::None)
			return Released("dither");
		const char* why = drop == DitherDrop::UnsupportedDomain ? "not an 8- or 10-bit code domain" :
			drop == DitherDrop::ShaderNotLoaded ? "the shader did not load" : "disabled by libplacebo";
		return Engaged("dither", std::string("libplacebo dither; sigma-delta dropped: ") + why +
			(detail.empty() ? std::string() : ": " + detail));
	}

	Decision OutputEncodingRepairDisabled(bool disabled)
	{
		const char* const id = "output.encoding_repair";
		if (!disabled)
			return Released(id);
		return Engaged(id, "output encoding repair disabled by libplacebo");
	}

	Decision DitherVectorsMatcherField(bool recent)
	{
		if (!recent)
			return Released("dither vectors matcher");
		return Engaged("dither vectors matcher", "sigma-delta vectors from the matcher's field of this frame (no verified shared pair)");
	}

	Decision DitherVectorsOnDemand(bool recent)
	{
		if (!recent)
			return Released("dither vectors on demand");
		return Engaged("dither vectors on demand", "sigma-delta vectors from an on-demand optical-flow pair (none computed ahead)");
	}

	Decision DitherVectorsOwnSearch(bool recent, const std::string& why)
	{
		if (!recent)
			return Released("dither vectors own search");
		return Engaged("dither vectors own search", "sigma-delta searched the presented picture itself" +
			(why.empty() ? std::string() : " (" + why + ")"));
	}

	Decision DitherVectorsUnvalidated(bool recent)
	{
		if (!recent)
			return Released("dither vectors unvalidated");
		return Engaged("dither vectors unvalidated", "sigma-delta vectors reused on the epoch check only (no resync stamps: resync_event off)");
	}

	Decision DitherMotionCompensationOff(bool recent, const std::string& why)
	{
		if (!recent)
			return Released("dither motion compensation");
		return Engaged("dither motion compensation", "dither: motion compensation off: " + (why.empty() ? std::string("vectors not valid") : why) +
			" (the plain motion gate carries the residual)");
	}

	Decision BtbWtw(bool preserveRequested, BtbWtwClip clip, const std::string& detail)
	{
		if (!preserveRequested || clip == BtbWtwClip::None)
			return Released("BTB/WTW");
		if (clip == BtbWtwClip::Refused)
			return Engaged("BTB/WTW", detail.empty() ? std::string("not kept") : "not kept: " + detail);
		const char* why = clip == BtbWtwClip::HookFailed ? "clipped: the carry hook was disabled by libplacebo" :
			clip == BtbWtwClip::FrameMixing ? "clipped: libplacebo's frame mix" :
			"BTB clipped on mixed refreshes (libplacebo smooth motion; VP's motion engine keeps both)";
		return Engaged("BTB/WTW", std::string(why) + (detail.empty() ? std::string() : " (" + detail + ")"));
	}

	RebaseFactors EffectiveRebaseFactors(bool rebaseRuns, double factorX, double factorY)
	{
		RebaseFactors f;
		if (rebaseRuns)
		{
			f.x = factorX > 0.0 ? factorX : 1.0;
			f.y = factorY > 0.0 ? factorY : 1.0;
		}
		return f;
	}

	Decision RebasePaused(bool paused, double pauseSeconds, const std::string& error)
	{
		if (!paused)
			return Released("re-base");
		char buffer[64];
		std::snprintf(buffer, sizeof(buffer), "%.0f s", pauseSeconds);
		return Engaged("re-base", std::string("paused after a failure: native frames for ") + buffer +
			(error.empty() ? std::string() : " (" + error + ")"));
	}

	Decision RebaseForcedToOne(bool rebaseWanted, bool forced, const std::string& cause)
	{
		if (!rebaseWanted || !forced)
			return Released("re-base factor");
		return Engaged("re-base factor", "not applied while " + cause + " runs (the picture keeps its native size)");
	}

	Decision RebaseExtraNative(const std::string& error)
	{
		return Engaged("re-base", std::string("extra picture: native frame") +
			(error.empty() ? std::string() : " (" + error + ")"));
	}

	Decision DetailPulseFailed(bool failed, const std::string& error)
	{
		return failed ? Engaged("detail pulse", "not applied" + (error.empty() ? std::string() : " (" + error + ")") +
			"; the frame is rendered without it") : Released("detail pulse");
	}

	Decision TextureRestoreFailed(bool failed, const std::string& error)
	{
		return failed ? Engaged("texture restore", "not applied" + (error.empty() ? std::string() : " (" + error + ")") +
			"; the frame is rendered without it") : Released("texture restore");
	}

	Decision SceneJudgeUnavailable(const char* module, bool unavailable, const std::string& why)
	{
		const std::string id = std::string(module) + " scene judge";
		return unavailable ? Engaged(id.c_str(), "scene judge unavailable (" + why + "); references restart every frame") :
			Released(id.c_str());
	}

	Decision CustomHooksNotLoaded(const std::vector<std::string>& names)
	{
		if (names.empty()) return Released("custom hooks");
		constexpr size_t kListed = 3;
		std::string list;
		for (size_t i = 0; i < names.size() && i < kListed; ++i)
			list += (i ? ", " : "") + names[i];
		if (names.size() > kListed)
			list += " +" + std::to_string(names.size() - kListed) + " more";
		return Engaged("custom hooks", "not loaded: " + list + " (the picture renders without them)");
	}

	DebandPlan PlanDeband(bool vpRequested, bool slotRuns, bool vpFailed, bool dvTunnelPicture,
		const std::string& error)
	{
		DebandPlan plan;
		plan.libplaceboYields = vpRequested;
		plan.fallback = Released("deband");
		if (vpRequested && slotRuns && vpFailed && !dvTunnelPicture)
		{
			plan.libplaceboYields = false;
			plan.fallback = Engaged("deband", "libplacebo deband (VP debander failed" +
				(error.empty() ? std::string() : ": " + error) + ")");
		}
		return plan;
	}

	Decision VpDeband(bool vpActive, bool libplaceboYieldsToVp, bool slotRuns, bool vpFailed,
		bool dvTunnelPicture, const std::string& error, bool hdrSource)
	{
		// S5: HDR deband gating is a rule surfaced as status text (HdrDebandStatusText), not a permanent fallback failure.
		if (hdrSource)
			return Released("vp deband");
		if (vpActive && !libplaceboYieldsToVp && slotRuns && vpFailed && !dvTunnelPicture)
			return Engaged("vp deband", "rendered without VP deband (VP debander failed" +
				(error.empty() ? std::string() : ": " + error) + ")");
		return Released("vp deband");
	}

	std::string HdrDebandStatusText(bool hdrSource, bool billDebandExplicit, bool vpDebandRequested)
	{
		if (!hdrSource)
			return std::string();
		if (!billDebandExplicit)
		{
			return vpDebandRequested
				? "HDR deband: off (VP and libplacebo automatic deband disabled on HDR)"
				: "HDR deband: off (libplacebo automatic deband disabled on HDR)";
		}
		if (vpDebandRequested)
			return "HDR deband: VP deband off on HDR (explicit player deband kept)";
		return std::string();
	}

	const char* NoPairNote(NoPairCause cause)
	{
		switch (cause)
		{
		case NoPairCause::Deliberate: return "no optical-flow look-ahead by setting (motion_ahead_frames 0 or the low-latency path): the block searches run";
		case NoPairCause::ProducerNotRunning: return "matcher only (the optical-flow look-ahead producer is not running";
		case NoPairCause::SizeMismatch: return "matcher only (the pair computed ahead does not fit the matcher's search size";
		case NoPairCause::Missing: return "matcher only (no optical-flow pair computed ahead for these frames";
		case NoPairCause::OnDemandLate: return "matcher only (the on-demand optical-flow pair was not ready within the frame budget";
		case NoPairCause::OnDemandUnavailable: return "matcher only (the on-demand optical-flow pair could not be made";
		case NoPairCause::OnDemandNoBudget: return "matcher only (no time left in the frame for an on-demand optical-flow pair";
		case NoPairCause::OnDemandUncached: return "matcher only (the frames were not analysed yet when the on-demand optical-flow pair would have been asked";
		default: return "";
		}
	}

	Decision Motion(bool opticalFlowRequested, bool engineFailed, bool aheadProducerStopped,
		const std::string& error, NoPairCause noPair)
	{
		const bool noPairEngaged = noPair != NoPairCause::None && noPair != NoPairCause::Deliberate;
		if (!opticalFlowRequested || (!engineFailed && !aheadProducerStopped && !noPairEngaged))
			return Released("motion");
		std::string reason = engineFailed ? "matcher only (optical flow failed" :
			aheadProducerStopped ? "no optical-flow look-ahead (producer stopped" : NoPairNote(noPair);
		return Engaged("motion", reason + (error.empty() ? std::string() : ": " + error) + ")");
	}

	std::string BillChoiceReplacedText(const std::string& billValue, const std::string& vpvValue)
	{
		return billValue + " replaced by " + vpvValue + " (VP-V)";
	}

	Decision BillChoicesReplaced(const std::string& replacements)
	{
		if (replacements.empty())
			return Released("bill settings replaced");
		return Engaged("bill settings replaced", replacements);
	}

	// Built from the state, never a fixed string: the shared stream's hints (the everyday setting, de-judder / interpolation / statistics,
	// also while the camera fit is on) and the camera stream's own state (own session, unhinted / hinted by the diagnostic / unavailable).
	std::string NvofTemporalHintsText(bool cameraActive, bool inForce, bool cameraOn, bool otherOn, bool cameraUnavailable,
		double cameraMsPerPair)
	{
		std::string s = std::string("NVOF temporal hints ") + (inForce ? "ON" : "OFF") + " for the shared pair stream (de-judder, interpolation and "
			"every other consumer; the everyday setting governs it, also while the camera fit is on); ";
		if (!cameraActive)
			s += "camera fit inactive, no second session";
		else if (cameraUnavailable)
			s += "camera fit active: its own optical-flow stream is unavailable (the second session could not open)";
		else
			s += std::string("camera fit active: its own optical-flow session, ") + (cameraOn ? "hinted by the diagnostic setting" : "unhinted");
		if (cameraActive && !cameraUnavailable && cameraMsPerPair > 0.0)
		{
			char cost[48];
			std::snprintf(cost, sizeof(cost), "; camera stream: %.1f ms/pair", cameraMsPerPair);
			s += cost;   // MO-22: the +1 pair cost of the camera stream, from the state
		}
		s += std::string(" (settings: camera fit ") + (cameraOn ? "ON" : "off") + ", everyday " + (otherOn ? "ON" : "off") +
			"; defaults camera off, everyday ON; VP_NVOF_TEMPORAL_HINTS=1 is the camera diagnostic opt-in)";
		return s;
	}

	Decision NvofTemporalHints(bool cameraActive, bool inForce, bool cameraOn, bool otherOn, bool cameraUnavailable,
		double cameraMsPerPair)
	{
		if (!cameraActive && inForce && !cameraOn && otherOn)
			return Released("nvof temporal hints");
		return Engaged("nvof temporal hints", "motion engine: " + NvofTemporalHintsText(cameraActive, inForce, cameraOn, otherOn, cameraUnavailable,
			cameraMsPerPair));
	}

	Decision NvofCameraSession(bool wanted, bool open, const std::string& error)
	{
		if (!wanted || open)
			return Released("nvof camera session");
		return Engaged("nvof camera session", "camera fit needs its own optical-flow session: " + (error.empty() ? std::string("it is not open") : error) +
			"; the camera fit gets no input from it and never reads the shared, hinted stream; the other motion consumers are unaffected");
	}

	Decision MotionEnginePressure(bool pressured)
	{
		if (!pressured)
			return Released("motion engine pressure");
		return Engaged("motion engine pressure", "video memory pressure: the idle motion engine was released, so the de-judder's standing "
			"optical-flow demand is dropped (the block searches run) until the pressure eases");
	}

	Decision MotionEngine(const VectorDemand::MotionEngineStatus& st)
	{
		using R = VectorDemand::MotionEngineReason;
		const unsigned deliberate = 1u << static_cast<int>(R::OpticalFlowOff);
		if (st.state == VectorDemand::MotionEngineState::On || st.affected == 0 ||
			(st.state == VectorDemand::MotionEngineState::Degraded && (st.reasons & ~deliberate) == 0))
			return Released("motion engine");
		std::string why = VectorDemand::ReasonWords(st.reason);
		for (int i = 0; i < VectorDemand::kMotionEngineReasonCount; ++i)
		{
			const R r = static_cast<R>(i);
			if (r != st.reason && st.Has(r) && r != R::None)
				why += std::string(", ") + VectorDemand::ReasonWords(r);
		}
		const bool off = st.state == VectorDemand::MotionEngineState::Off;
		// Degraded: what the served consumers get instead. Without optical-flow pairs (the producer did not start or recovers) they
		// read the matcher's block searches; in low latency (ForwardShallow) only the frames already queued; in a resync window
		// nothing until the next valid pair.
		const char* instead = off ? " take their non-motion path"
			: (st.Has(R::NvofUnavailable) || st.Has(R::ProducerRecovering)) ? " use the block searches without optical-flow pairs"
			: st.Has(R::LowLatency) ? " use only the frames already queued (low latency)"
			: st.Has(R::Resync) ? " take their non-motion path until the next valid pair"
			: " use the block searches without optical-flow pairs";
		return Engaged("motion engine", std::string("motion engine ") + VectorDemand::StateWord(st.state) + ": " + why + "; " +
			VectorDemand::NamesOf(st.affected) + instead);
	}

	const Decision& MotionEngineEntry::For(const VectorDemand::MotionEngineStatus& st)
	{
		if (!valid || st.state != state || st.reason != reason || st.reasons != reasons || st.affected != affected)
		{
			decision = MotionEngine(st);
			state = st.state;
			reason = st.reason;
			reasons = st.reasons;
			affected = st.affected;
			valid = true;
		}
		return decision;
	}

	Decision SnapshotLeaseNotes::Note(unsigned long long nowMs, unsigned long long reads, unsigned long long holdMs)
	{
		if (reads > seenReads)
		{
			seenReads = reads;
			lastLostMs = nowMs;
		}
		if (seenReads == 0 || nowMs - lastLostMs >= holdMs)
			return Released("motion snapshot");
		return Engaged("motion snapshot", "the shared motion snapshot was replaced or invalidated before the extras used it (" +
			std::to_string(seenReads) + " read(s) so far): the matcher's own copy answers, which may belong to a later pair");
	}

	Decision NvofSessions(int mostOnOneGpu, unsigned long long violations)
	{
		if (mostOnOneGpu <= 1)
			return Released("nvof sessions");
		return Engaged("nvof sessions", std::to_string(mostOnOneGpu) + " optical-flow engine sessions are open on one GPU (" +
			std::to_string(violations) + " second-session open(s) so far); the vector engine's look-ahead producer should hold the only one");
	}

	Decision MotionLookaheadCapped(bool capped, int cap, int asked)
	{
		if (!capped)
			return Released("motion_lookahead_capped");
		return Engaged("motion_lookahead_capped", "optical flow runs " + std::to_string(cap) +
			" frames ahead, fewer than its look-ahead depth asks" + (asked > cap ? " (" + std::to_string(asked) + ")" : std::string()) +
			" (the ahead-compute ceiling); later frames get their pairs as they come within " + std::to_string(cap));
	}

	Decision VectorProducer(bool wanted, bool recovering, unsigned stops, const std::string& error)
	{
		if (!wanted || !recovering)
			return Released("vector producer");
		return Engaged("vector producer", "render-time motion estimate; the look-ahead stopped" +
			(error.empty() ? std::string() : ": " + error) + "; restarting with back-off (stop " + std::to_string(stops) + ")");
	}

	Decision VectorProducerBehind(bool wanted, bool behind, double serviceMs, double periodMs, unsigned long long lateSkips)
	{
		if (!wanted || !behind)
			return Released("vector producer behind");
		char buf[192];
		if (lateSkips > 0)
			std::snprintf(buf, sizeof(buf), "vector producer: behind (service %.1f ms > period %.1f ms; %llu late skipped, luma kept)",
				serviceMs, periodMs, lateSkips);
		else
			std::snprintf(buf, sizeof(buf), "vector producer: behind (service %.1f ms > period %.1f ms)", serviceMs, periodMs);
		return Engaged("vector producer behind", buf);
	}

	Decision MotionAheadP1Deferral(bool bypassed, uint64_t seq, unsigned long long passes)
	{
		if (!bypassed)
			return Released("motion ahead P1");
		return Engaged("motion ahead P1", "NVOF look-ahead stopped waiting for shared P1 at frame " +
			std::to_string(seq) + " after " + std::to_string(passes) +
			" pass(es); skipping frame so ahead vectors do not stall or decode privately");
	}

	Decision LookAheadFailures::Note(bool failed, const std::string& whatIn, unsigned releaseAfterGood)
	{
		if (failed)
		{
			++failures;
			goodSince = 0;
			engaged = true;
			what = whatIn;
		}
		else if (engaged && ++goodSince >= releaseAfterGood)
			engaged = false;
		if (!engaged)
			return Released(id);
		return Engaged(id, std::string(without) + " (" + cause + (what.empty() ? std::string() : ": " + what) +
			(showCount ? "; " + std::to_string(failures) + " so far" : std::string()) + "); " + retry);
	}

	LookAheadFailures MotionAheadWorker() { return LookAheadFailures("motion look-ahead", "no optical-flow look-ahead for some frames"); }
	LookAheadFailures SourceResolutionWorker() { return LookAheadFailures("source resolution look-ahead", "resolution judged on arrival only"); }
	LookAheadFailures PreEstimateHookFailures() { return LookAheadFailures("vector_engine_hook", "camera guidance skipped for some pairs"); }

	LookAheadFailures DejudderPairUnpackFailures()
	{
		LookAheadFailures f("de-judder pair unpack", "de-judder pair unpack failed: frames shown without the GPU pair");
		f.cause = "GPU unpack failed";
		f.retry = "each pair is tried again";
		f.showCount = true;
		return f;
	}

	Decision DiagnosticOverrides(const std::vector<std::string>& names)
	{
		if (names.empty())
			return Released("diagnostic override");
		std::string list;
		for (size_t i = 0; i < names.size(); ++i)
			list += (i ? ", " : "") + names[i];
		return Engaged("diagnostic override", "active: " + list);
	}

	bool IsMotionConsumerGpuFailure(const char* failure)
	{
		if (!failure) return false;
		const std::string f(failure);
		return f == "warp failed" || f == "rendered warp failed" || f == "interpolation failed" ||
			f == "rendered picture cache failed (using source warp)" || f == "occlusion / grain map hook failed";
	}

	Decision MotionConsumerFailures::Note(unsigned long long nowMs, const char* failure, unsigned long long holdMs)
	{
		if (IsMotionConsumerGpuFailure(failure))
		{
			++count;
			lastFailureMs = nowMs;
			what = failure;
		}
		return Current(nowMs, holdMs);
	}

	Decision MotionConsumerFailures::Current(unsigned long long nowMs, unsigned long long holdMs) const
	{
		if (count == 0 || nowMs - lastFailureMs >= holdMs)
			return Released("motion consumers");
		return Engaged("motion consumers", what + ": the source frame is shown instead");
	}

	Decision Presentation(bool openLoop, bool dejudderHeldNoDisplayRate, const std::string& detail)
	{
		if (!openLoop && !dejudderHeldNoDisplayRate)
			return Released("presentation");
		std::string reason = openLoop ? "open loop: no display statistics, estimated rate" :
			"de-judder held: display rate not known";
		return Engaged("presentation", reason + (detail.empty() ? std::string() : " (" + detail + ")"));
	}

	Decision RefreshRate(bool switchWanted, double inputHz, double keptHz, const std::string& why)
	{
		if (!switchWanted || !(inputHz > 0.0) || !(keptHz > 0.0))
			return Released("refresh rate");
		char buffer[96];
		std::snprintf(buffer, sizeof(buffer), "kept %.3f Hz for %.3f Hz input", keptHz, inputHz);
		return Engaged("refresh rate", std::string(buffer) + (why.empty() ? std::string() : ": " + why));
	}

	Decision CalibrationLutDropped(bool dropped, const std::string& error)
	{
		return dropped ? Engaged("calibration LUT", "dropped after a render error" +
			(error.empty() ? std::string() : ": " + error) + "; no projector LUT for this renderer") :
			Released("calibration LUT");
	}

	Decision CalibrationPatchFullField(bool fullField, const std::string& why)
	{
		return fullField ? Engaged("calibration patch", "full field (window unavailable" +
			(why.empty() ? std::string() : ": " + why) + "); LCD/OLED readings are affected") :
			Released("calibration patch");
	}

	Decision OcclusionMaskDisabled(bool disabled)
	{
		return disabled ? Engaged("occlusion mask", "disabled by libplacebo; the sigma-delta runs without the mask and the grain map") :
			Released("occlusion mask");
	}

	Decision HiccupRepairUnavailable(bool unavailable, const std::string& reason)
	{
		return unavailable
			? Engaged("hiccup repair", reason.empty() ? "cannot act on 10-bit P010 or P210 video playback yet" : reason)
			: Released("hiccup repair");
	}

	Decision HiccupRepairNotice::Note(unsigned long long nowMs, bool unavailableNow, unsigned long long holdMs)
	{
		if (unavailableNow)
		{
			hasLastTrigger = true;
			lastTriggerMs = nowMs;
			return HiccupRepairUnavailable(true);
		}
		if (hasLastTrigger && nowMs >= lastTriggerMs && (nowMs - lastTriggerMs) < holdMs)
			return HiccupRepairUnavailable(true);
		hasLastTrigger = false;
		return HiccupRepairUnavailable(false);
	}

	Decision DejudderUnavailable(bool unavailable, const std::string& reason)
	{
		return unavailable
			? Engaged("de-judder", reason.empty() ? "cannot show in-between pictures for this capture source or 10-bit P010 video playback yet" : reason)
			: Released("de-judder");
	}

	Decision OutputRangeComposed(bool composed, const std::string& reason)
	{
		return composed ? Engaged("output range", "AUTO Limited unavailable: composed Full/sRGB swapchain" +
			(reason.empty() ? std::string() : " (" + reason + ")")) : Released("output range");
	}

	Decision OutputRequestRejected(bool rejected, const std::string& requested, const std::string& reason)
	{
		return rejected ? Engaged("output request", (requested.empty() ? std::string("the request") : requested) +
			" rejected: Full/sRGB" + (reason.empty() ? std::string() : " (" + reason + ")")) : Released("output request");
	}

	Decision GeometrySafeFit(bool safeFit)
	{
		return safeFit ? Engaged("geometry", "NLS safe fit (hook failure)") : Released("geometry");
	}

	Decision SubtitleDetection(SubtitleLoss loss)
	{
		switch (loss)
		{
		case SubtitleLoss::CueDropped: return Engaged("subtitle detection", "worker late: cue dropped");
		case SubtitleLoss::JobsDropped: return Engaged("subtitle detection", "worker behind: measurement jobs dropped");
		case SubtitleLoss::WorkerError: return Engaged("subtitle detection", "worker error: measurement skipped");
		default: return Released("subtitle detection");
		}
	}

	Decision SdrToneShape(bool requested, bool applied, const std::string& why)
	{
		return requested && !applied ? Engaged("SDR tone shape", "not applied" +
			(why.empty() ? std::string() : " (" + why + ")")) : Released("SDR tone shape");
	}

	Decision CalibrationLutDisplayMapping(bool vpStageForMapping)
	{
		return vpStageForMapping ? Engaged("calibration LUT: display mapping", "VP applies the calibration LUT as its last colour step (the display mapping acts before it)")
		                         : Released("calibration LUT: display mapping");
	}

	Decision DvDisplayMappingContainer(bool unsupported, const std::string& container)
	{
		return unsupported ? Engaged("DV display mapping: container", "unsupported capture container" + (container.empty() ? std::string() : " (" + container + ")") + ": libplacebo's mapping runs")
		                   : Released("DV display mapping: container");
	}

	Decision AppearanceShader(bool missing, const std::string& path)
	{
		return missing ? Engaged("Colour appearance", path + " did not load") : Released("Colour appearance");
	}

	Decision RoomLightSensor(bool held, bool decaying, bool missing)
	{
		if (!held && !decaying && !missing)
			return Released("room light sensor");
		return Engaged("room light sensor", missing ? "no reading, dark assumed" : decaying ? "sensor lost, value decaying toward dark" : "sensor lost, last value held");
	}

	Decision AppearanceL11Reference(bool ignored)
	{
		return ignored ? Engaged("appearance: L11 reference mode", "room light ignored: reference room (dim, no veil)") : Released("appearance: L11 reference mode");
	}

	Decision GammaBoostReplaced(bool replaced)
	{
		return replaced ? Engaged("gamma boost: replaced by appearance", "gamma_boost is not applied while appearance is on (one owner of the screen-brightness correction)")
		                : Released("gamma boost: replaced by appearance");
	}

	Decision SaturationReplaced(bool replaced, int configured)
	{
		return replaced ? Engaged("saturation: replaced by appearance", "saturation " + std::string(configured > 0 ? "+" : "") + std::to_string(configured) +
		                      " is not applied while appearance is on (one owner of the colourfulness correction)")
		                : Released("saturation: replaced by appearance");
	}

	Decision AppearanceCalibrationLut(bool conflict)
	{
		return conflict ? Engaged("appearance: calibration LUT", "off: the calibration LUT runs before it (set calibration_lut_stage to auto or vp)") : Released("appearance: calibration LUT");
	}

	Decision AppearanceOutputTransfer(bool unsupported)
	{
		return unsupported ? Engaged("appearance: output transfer", "off: unsupported output transfer (PQ, gamma, BT.1886 or sRGB outputs only)") : Released("appearance: output transfer");
	}

	Decision AppearanceLut(bool fallback, const std::string& reason)
	{
		return fallback ? Engaged("appearance: 3D LUT", reason.empty() ? "using analytic path (3D LUT unavailable)" : reason) : Released("appearance: 3D LUT");
	}

	Decision OutputScaling(bool adaptiveRequested, unsigned long long newFailures, bool ssimShaderMissing)
	{
		if (!adaptiveRequested || (newFailures == 0 && !ssimShaderMissing))
			return Released("output scaling");
		if (ssimShaderMissing)
			return Engaged("output scaling", "libplacebo downscaler (SSimDownscaler not in the shader list)");
		return Engaged("output scaling: GPU failure", "plain SSIM (adaptive downscale failed on the GPU)");
	}

	Decision OutputScalingUpscale(bool requested, bool failureHeld, const std::string& scalerError, bool motionFloor,
		const std::string& motionCause)
	{
		if (!requested)
			return Released("output scaling");
		if (failureHeld)
			return Engaged("output scaling: GPU failure", "libplacebo main scaler alone (adaptive upscale failed on the GPU" +
				(scalerError.empty() ? std::string() : ": alias-safe ScalerPass: " + scalerError) + ")");
		if (motionFloor)
			return Engaged("output scaling: missing input", "adaptive upscale: no vectors, alias-safe weight (" +
				(motionCause.empty() ? std::string("no motion map") : motionCause) + ")");
		return Released("output scaling");
	}

	Decision NativeReadback(unsigned liveWithoutFence, unsigned long long copiesIssuedLate, unsigned long long signalsRefused,
		unsigned long long framesNotEnded)
	{
		if (liveWithoutFence == 0 && copiesIssuedLate == 0 && signalsRefused == 0 && framesNotEnded == 0)
			return Released("native readback");
		std::string reason;
		if (liveWithoutFence > 0)
			reason = "no D3D11 fence on this device, " + std::to_string(liveWithoutFence) + " readback(s) poll a non-waiting map instead";
		if (copiesIssuedLate > 0)
			reason += std::string(reason.empty() ? "" : " and ") + std::to_string(copiesIssuedLate) +
				" readback copy(ies) were issued a frame late (the post-frame flush did not run)";
		if (signalsRefused > 0)
			reason += std::string(reason.empty() ? "" : " and ") + "the driver refused " + std::to_string(signalsRefused) +
				" fence signal(s), so those readbacks poll a non-waiting map instead";
		if (framesNotEnded > 0)
			reason += std::string(reason.empty() ? "" : " and ") + std::to_string(framesNotEnded) +
				" frame(s) skipped the post-frame end, so their end ran at the start of the next frame";
		return Engaged("native readback", reason);
	}

	Decision EarlyUpload(bool requested, bool open, const std::string& error)
	{
		return requested && !open ? Engaged("early upload", "the render upload" +
			(error.empty() ? std::string() : " (" + error + ")")) : Released("early upload");
	}

	Decision EarlyUploadPoolFull(unsigned long long framesWithoutSlot)
	{
		if (framesWithoutSlot == 0)
			return Released("early upload pool full");
		return Engaged("early upload pool full", std::to_string(framesWithoutSlot) +
			" frame(s) found every early-upload slot busy and took the render upload");
	}

	Decision EarlyUploadReaderDetach(unsigned long long timeouts)
	{
		return timeouts > 0 ? Engaged("early upload reader detach",
			"early upload: reader detach timed out (" + std::to_string(timeouts) + ")") : Released("early upload reader detach");
	}

	Decision EarlyUploadRenderUploads::Note(unsigned long long nowMs, bool isLate, bool isNoSlot, bool isWaited, unsigned long long windowMs)
	{
		if (!started)
		{
			started = true;
			windowStartMs = nowMs;
		}
		lastNoteMs = nowMs;
		++frames;
		late += isLate ? 1 : 0;
		noSlot += isNoSlot ? 1 : 0;
		waited += isWaited ? 1 : 0;
		if (nowMs - windowStartMs >= windowMs)
		{
			const unsigned long long render = late + noSlot;
			if (render >= kMinFrames && static_cast<double>(render) > kShare * static_cast<double>(frames))
			{
				char text[200];
				std::snprintf(text, sizeof(text), "%llu of %llu frames took the render upload (%llu before the early upload "
					"started, %llu no slot), %llu waited for a running upload", render, frames, late, noSlot, waited);
				last = Engaged("early upload frames", text);
			}
			else
				last = Released("early upload frames");
			windowStartMs = nowMs;
			frames = late = noSlot = waited = 0;
		}
		return last;
	}

	Decision EarlyUploadRenderUploads::Current(unsigned long long nowMs, unsigned long long windowMs)
	{
		if (started && nowMs - lastNoteMs >= 2 * windowMs)
			*this = EarlyUploadRenderUploads();
		return last;
	}

	Decision VectorEngine(const VectorDemand::Decision& demand)
	{
		// Statistics consumers unserved only because the pairs are deliberately off (optical flow off / motion_ahead_frames 0) are a
		// setting, like OpticalFlowOff: named in Ctrl+I (UnservedText / StatusLine), not a Fallbacks entry. A producer fault stays one.
		// CFA-2: reuse-only consumers waiting for a vector user are the designed idle state (Ctrl+I status line), never an entry.
		const unsigned u = demand.unserved & ~demand.reuseOnly & ~(demand.pairsDeliberatelyOff ? demand.noPairs : 0u);
		if (u == 0)
			return Released("vector_engine");
		VectorDemand::Decision failing = demand;
		failing.unserved = demand.unserved & ~demand.reuseOnly;   // the idle reuse consumers are named by the status line only
		return Engaged("vector_engine", VectorDemand::UnservedText(failing));
	}

	Decision VectorEngineProducer(bool sizeSkipSustained)
	{
		return sizeSkipSustained ? Engaged("vector_engine_producer",
			"Vector engine look-ahead stores nothing for this size (render-time estimate runs)") :
			Released("vector_engine_producer");
	}

	Decision VectorEngineGlobal(bool sustainedMiss)
	{
		return sustainedMiss ? Engaged("vector_engine_global",
			"source monitor fast-pan / intent without whole-frame motion (vector engine pair missed)") :
			Released("vector_engine_global");
	}

	Decision ResyncSeal(unsigned long long frameMisses, unsigned lateProviders, unsigned rejectedReaders)
	{
		if (frameMisses == 0 && lateProviders == 0 && rejectedReaders == 0)
			return Released("resync_seal");
		std::string reason;
		if (frameMisses != 0)
			reason += std::to_string(frameMisses) + " frames reached the analysis lane without the shared seal";
		if (lateProviders != 0)
			reason += std::string(reason.empty() ? "" : "; ") + std::to_string(lateProviders) +
				" resync reader provider(s) added after the first frame (not registered on this era)";
		if (rejectedReaders != 0)
			reason += std::string(reason.empty() ? "" : "; ") + std::to_string(rejectedReaders) +
				" resync reader(s) refused by the Indicator (registered after its first frame: they never act)";
		return Engaged("resync_seal", reason);
	}

	Decision ResyncStorm(bool held, int fullCount)
	{
		if (!held)
			return Released("resync_storm");
		return Engaged("resync_storm", "Input unstable: " + std::to_string(fullCount < 0 ? 0 : fullCount) +
			" resyncs in 10 s - processing held at safe settings");
	}

	std::string JoinNames(const std::vector<std::string>& names)
	{
		std::string out;
		for (size_t i = 0; i < names.size(); ++i)
			out += (i ? ", " : "") + names[i];
		return out;
	}

	Decision AnalysisLane(const std::vector<std::string>& dropped, const std::vector<std::string>& forcedLive,
		bool pinnedAtMinimum, bool t0InRender)
	{
		if (dropped.empty() && forcedLive.empty() && !pinnedAtMinimum && !t0InRender)
			return Released("analysis_lane");
		std::string reason;
		auto add = [&reason](const std::string& part) { reason += (reason.empty() ? std::string() : "; ") + part; };
		if (!dropped.empty())
			add("reduced: " + JoinNames(dropped) + " off (dropped)");
		if (!forcedLive.empty())
			add("forced live: " + JoinNames(forcedLive));
		if (t0InRender)
			add("core analysis runs in the render");
		if (pinnedAtMinimum)
			add("analysis at minimum");
		return Engaged("analysis_lane", reason);
	}

	Decision AnalysisLaneDeterminism(unsigned long long missedBounds)
	{
		if (missedBounds == 0)
			return Released("analysis_lane_determinism");
		return Engaged("analysis_lane_determinism", "deterministic playback: " + std::to_string(missedBounds) +
			" frames missed the bounded wait (vector engine fallback used; this run is not reproducible)");
	}

	Decision SourceStatsWalk(bool laneRequested, bool laneUnavailable)
	{
		return laneRequested && laneUnavailable ? Engaged("source_stats_walk",
			"active-picture walk uses Bill's original walk (lane source stats unavailable)") :
			Released("source_stats_walk");
	}

	Decision SkeletonLane(const std::string& waiting)
	{
		return waiting.empty() ? Released("skeleton_lane") : Engaged("skeleton_lane", waiting);
	}

	Decision SkeletonGpuDevice(bool missing)
	{
		return missing ? Engaged("skeleton_gpu_device", "GPU products: no render device (P10 grain split, P11 region stats and P12 light level are not made; their readers use their own computation)")
		               : Released("skeleton_gpu_device");
	}

	Decision SkeletonGpuShadow(bool shadow)
	{
		return shadow ? Engaged("skeleton_gpu_shadow", "shadow: GPU products skipped (no GPU dispatcher, no GPU work)") : Released("skeleton_gpu_shadow");
	}

	Decision SkeletonGpuLive(bool waiting)
	{
		return waiting ? Engaged("skeleton_gpu_live", "live: waits for the Entrance phase (M2 P4)") : Released("skeleton_gpu_live");
	}

	Decision SkeletonGpuGapAhead(bool ahead)
	{
		return ahead ? Engaged("skeleton_gpu_gap", "GPU lane work runs ahead of the present") : Released("skeleton_gpu_gap");
	}

	Decision SkeletonGpuGapOff(bool off)
	{
		return off ? Engaged("skeleton_gpu_gap_off", "GPU lane work off (skeleton_gpu_gap = off): the GPU products are not made ahead")
		           : Released("skeleton_gpu_gap_off");
	}

	Decision SkeletonGpuShed(const std::string& products)
	{
		return products.empty() ? Released("skeleton_gpu_shed")
		                        : Engaged("skeleton_gpu_shed", "VRAM shed: " + products + " lost the lane ring (not enough free video memory); made in the render only");
	}

	Decision SkeletonOverload(bool engaged, const std::string& line)
	{
		return !engaged || line.empty() ? Released("skeleton_overload")
		                                : Engaged("skeleton_overload", line);
	}

	Decision SkeletonGpuMemory(const std::string& why)
	{
		return why.empty() ? Released("skeleton_gpu_memory") : Engaged("skeleton_gpu_memory", why);
	}

	Decision SkeletonGpuFailed(uint64_t failures, const std::string& lastError)
	{
		return failures == 0 ? Released("skeleton_gpu_failed")
		                     : Engaged("skeleton_gpu_failed", "dispatch failed " + std::to_string(failures) + " time(s): " + (lastError.empty() ? std::string("no reason recorded") : lastError));
	}

	Decision SkeletonGpuLightPending(uint64_t count)
	{
		return count == 0 ? Released("skeleton_gpu_light_pending")
		                  : Engaged("skeleton_gpu_light_pending", "light level: pending (G6 not wired): the previous P12 frame was read as not made " + std::to_string(count) + " time(s); the smoothing restarted");
	}

	Decision SkeletonGpuChroma(bool declined)
	{
		return declined ? Engaged("skeleton_gpu_chroma", "P10c declined: chroma needs the source ring (M2 P10)") : Released("skeleton_gpu_chroma");
	}

	Decision SkeletonTapSource(const std::string& note)
	{
		return note.empty() ? Released("skeleton_tap_source") : Engaged("skeleton_tap_source", note);
	}

	Decision SkeletonHistoryCapped(const std::string& note)
	{
		return note.empty() ? Released("skeleton_history") : Engaged("skeleton_history", note);
	}

	Decision SkeletonQueueNotWired(const std::string& unwired)
	{
		return unwired.empty() ? Released("skeleton_queue")
		                       : Engaged("skeleton_queue", "record history: queue not yet wired (" + unwired + "); floors in use");
	}

	Decision SkeletonQueueStarve(unsigned lead, unsigned peak, const std::string& reduced, uint64_t events)
	{
		if (!(lead < peak))
			return Released("skeleton_queue_starve");
		return Engaged("skeleton_queue_starve", "queue starve: lane lead " + std::to_string(lead) + " (was " + std::to_string(peak) + "), " +
			std::to_string(events) + " fall(s); look-ahead products reduced: " + (reduced.empty() ? std::string("none in this graph") : reduced));
	}

	Decision SkeletonLaneLeadCapped(const std::string& note)
	{
		return note.empty() ? Released("skeleton_lane_lead") : Engaged("skeleton_lane_lead", note);
	}

	Decision FramePatternLeadReduced(uint64_t reducedRecords, int leadUsed, int leadWanted)
	{
		if (reducedRecords == 0)
			return Released("frame_pattern_lead_reduced");
		return Engaged("frame_pattern_lead_reduced", "frame-role detection looked " + std::to_string(leadUsed) + " frame(s) ahead where " +
			std::to_string(leadWanted) + " are needed (" + std::to_string(reducedRecords) + " record(s)); roles are provisional");
	}

	Decision SkeletonRegulatorInput(bool derived, uint64_t noted, double lastNotedMs)
	{
		if (!derived)
			return Released("skeleton_regulator");
		if (noted == 0)
			return Engaged("skeleton_regulator", "regulator input: observe only, slack derived from the Begin..AfterRender span (includes waits); render-only time not measured, shedding off");
		char text[200];
		std::snprintf(text, sizeof(text), "regulator input: observe only (gate): %llu host-measured render-only frame(s) recorded, last %.2f ms; not fed, shedding off",
			static_cast<unsigned long long>(noted), lastNotedMs);
		return Engaged("skeleton_regulator", text);
	}

	Decision SkeletonVramUsers(const std::string& names)
	{
		return names.empty() ? Released("skeleton_vram_users")
		                     : Engaged("skeleton_vram_users", "VRAM not declared to the governor: " + names + " (its memory is not in the budget)");
	}

	Decision SkeletonEngineFeed(bool noEngine)
	{
		return noEngine ? Engaged("skeleton_engine_feed", "no vector engine for this renderer: the pair and field slots (P2m, P3) are not published; their readers fall back")
		                : Released("skeleton_engine_feed");
	}

	Decision SkeletonSceneVeto(const std::string& why)
	{
		return why.empty() ? Released("skeleton_scene_veto")
		                   : Engaged("skeleton_scene_veto", "vector cut veto off: " + why + "; vector pairs across a scene cut are not refused by the scene");
	}

	Decision SkeletonSceneNoGrid(uint64_t verdicts)
	{
		return verdicts == 0 ? Released("skeleton_scene_no_grid")
		                     : Engaged("skeleton_scene_no_grid", "scene cut law: " + std::to_string(verdicts) +
		                           " verdict(s) without the 32 x 18 cell grid (picture plane too small) used the v1 pair law");
	}

	Decision SkeletonVramKnown(const std::string& names)
	{
		return names.empty() ? Released("skeleton_vram_known")
		                     : Engaged("skeleton_vram_known", "VRAM not yet declared to the governor (known gaps): " + names + "; the budget does not count their memory");
	}

	Decision SkeletonLeadChain(const std::string& note)
	{
		return note.empty() ? Released("skeleton_lead_chain") : Engaged("skeleton_lead_chain", note);
	}

	Decision AnalysisSealLagZero(const std::vector<std::string>& products)
	{
		if (products.empty())
			return Released("analysis_seal_lag_zero");
		return Engaged("analysis_seal_lag_zero", JoinNames(products) +
			" run at seal lag 0 in this mode (competitive low latency or no lane lead): sealed on time or absent, no final seal");
	}

	Decision SkeletonKeys(const std::string& problems)
	{
		return problems.empty() ? Released("skeleton_settings") : Engaged("skeleton_settings", problems);
	}

	Decision CameraLinkReport(const std::string& problem)
	{
		return problem.empty() ? Released("camera_link") : Engaged("camera_link", problem);
	}

	const ProductEntry* ProductEntries(size_t* count)
	{
		static const ProductEntry kEntries[] = {
			{ "product.unit_version", "a shared product was made by another unit version: the reader runs its own reduced form" },
			{ "product.detail_pulse", "detail pulse measures its own bands and tiles (shared split / block statistics unavailable)" },
			{ "product.texture_restore", "texture restore: inactive (neutral gain; shared P11 unavailable)" },
			{ "product.detail_pulse.crop", "detail pulse reads a crop product without grain-split bands for the active picture" },
			{ "product.debander.crop", "debander reads a crop product without grain-split bands for the active picture" },
			{ "product.debander", "debander ran without a shared product (grain split, block statistics, light level or edge map unavailable)" },
			{ "product.debander.extra", "debander on the de-judder extra frame ran without a shared product (products for that frame unavailable)" },
			{ "product.adaptive_downscale", "adaptive downscale computes its own edge, grain and cut terms (shared products unavailable)" },
			{ "product.sigma_delta", "output dither runs its own vector search (shared analysis field unavailable)" },
			{ "product.led_lookahead", "LED look-ahead measures the queued frames itself (shared source statistics unavailable)" },
			{ "product.hdr_inference", "HDR inference reads its own grid (shared source statistics unavailable)" },
			{ "product.source_resolution", "source-resolution monitor judges its own cuts (shared source statistics unavailable)" },
			{ "product.source_id", "source identification reads the monitor snapshot only (shared tiles unavailable)" },
			{ "product.source_quality", "source quality consumers use the classical bitrate quality (source identity record unavailable, stale or not yet latched)" },
			{ "product.interpolator", "interpolator builds its own grain bands and uses the render-time field (shared products unavailable)" },
			{ "product.temporal_detail", "temporal detail runs a lower memory tier or its own split (shared split / store unavailable)" },
			{ "product.chroma_cfl", "chroma upscale runs a lower tier without the grain guard (chroma split unavailable)" },
			{ "product.entrance", "entrance stages run in the render with no work done ahead (entrance output unavailable)" },
			{ "product.motion_warp", "motion warp builds its own half-resolution pyramids (shared half luma unavailable)" },
			{ "product.nvof_producer", "optical-flow producer builds its own 8-bit half luma (shared half luma unavailable)" },
			{ "product.region_evidence", "regional repairs use their own local statistics (shared split / light level unavailable)" },
			{ "product.contrast_recovery", "contrast recovery uses the classical bitrate quality for its need test (source identity unavailable)" },
			{ "product.dither_need", "dither need uses the classical bitrate quality (source identity unavailable)" },
			{ "product.light_level", "light-level users use the global level only (per-block light level unavailable)" },
			{ "product.vector_demand", "vector consumer runs without vectors (the vector engine product is unavailable)" },
			{ "product.camera", "camera consumer runs causal / without the camera model (camera products unavailable or short queue)" },
			{ "product.td_engine", "temporal-detail engine products are not produced: repairs run their classical forms (engine reserved, not built)" },
			{ "product.quality_pattern", "frame pattern record unavailable, stale or of another unit version: temporal detail and dither need show it as not produced and use their classical forms" },
			{ "product.source_geometry", "source geometry record unavailable, stale or of another unit version: readers use the delivered raster and their classical forms" },
			{ "product.composed_vectors", "composed vectors unavailable or short of the asked frames: readers use their single-frame forms (grain level) or their causal substitute (neighbour warp)" },
			{ "product.band_memo_unavailable", "grain band memo (low band) could not be computed: the readers that asked (interpolator, debander, detail pulse, texture restore, temporal detail) run their feature-off forms for the frame" },
			{ "product.room_light", "room light record unavailable or sensor lost: the appearance stage holds the last value, then assumes a dark room, shown on its status line" },
			{ "product.focus_map", "focus map unavailable for this frame (an input product was not served): readers act as without a focus map" },
			{ "product.face_mask", "Faces: not detected (<reason>): readers that asked for the face mask run without face protection" },
		};
		if (count) *count = sizeof(kEntries) / sizeof(kEntries[0]);
		return kEntries;
	}

	const ProductEntry* FindProductEntry(const char* id)
	{
		if (!id)
			return nullptr;
		size_t n = 0;
		const ProductEntry* e = ProductEntries(&n);
		for (size_t i = 0; i < n; ++i)
			if (std::string(e[i].id) == id)
				return &e[i];
		return nullptr;
	}

	Decision CaptureUnbound(bool unbound)
	{
		if (!unbound)
			return Released("capture extension");
		return Engaged("capture extension", "capture routes off for this renderer (no extension slot): the CPU formatters "
			"and the render upload");
	}

	Decision RateAssumed(const std::vector<GeneralRate::AssumedRate>& assumed)
	{
		if (assumed.empty())
			return Released("rate assumed");
		std::vector<GeneralRate::AssumedRate> sorted(assumed);
		std::stable_sort(sorted.begin(), sorted.end(),
			[](const GeneralRate::AssumedRate& a, const GeneralRate::AssumedRate& b) { return a.site < b.site; });
		std::string reason;
		for (const GeneralRate::AssumedRate& rate : sorted)
		{
			char hz[32];
			std::snprintf(hz, sizeof(hz), "%.3f", rate.hz);
			if (!reason.empty())
				reason += "; ";
			reason += std::string("assuming ") + hz + " Hz for " + rate.site;
		}
		return Engaged("rate assumed", reason);
	}

	Decision TemporalDetailNotWired(bool settingOn)
	{
		if (!settingOn)
			return Released("repair.temporal_detail.unwired");
		return Engaged("repair.temporal_detail.unwired", "temporal detail: not wired in this build");
	}

	std::string GrainSepRepeatStatus(bool keyOff, int offered, int blockTestRuns, int droppedByBlockTest)
	{
		if (keyOff || offered <= 0 || blockTestRuns <= 0)
			return std::string();
		return "grain separation: repeat facts unavailable: block test (" + std::to_string(droppedByBlockTest) + " repeated neighbour frame(s) dropped)";
	}

	std::string GrainSepRepeatDiagLine(bool keyOff, int offered, int droppedByFacts, int droppedByBlockTest, int blockTestRuns)
	{
		if (keyOff) return "grain separation repeat gate: off";
		const char* source = offered <= 0 ? "no neighbours" : blockTestRuns <= 0 ? "capture bit" : droppedByFacts <= 0 ? "block test" : "block test + capture bit";
		return std::string("grain separation repeat gate: source ") + source + ", droppedByFacts " + std::to_string(droppedByFacts) +
			", droppedByBlockTest " + std::to_string(droppedByBlockTest) + ", blockTestRuns " + std::to_string(blockTestRuns);
	}

	Decision ProductFallback(const char* id, const std::string& why)
	{
		const ProductEntry* e = FindProductEntry(id);
		return Engaged(id, (e ? std::string(e->text) : std::string("reduced form")) + ": " + why);
	}

	Decision LedShadowCapNoRoomLight(bool noReading)
	{
		return noReading ? Engaged("room-light: LED shadow cap", "LED shadow cap: no room light reading, no ambient raise") : Released("room-light: LED shadow cap");
	}

	Decision PairGlobalUnavailable(bool unavailable, const std::string& detail)
	{
		return unavailable ? Engaged("motion.pair_global_unavailable", "pair global unavailable" + (detail.empty() ? std::string() : ": " + detail) + "; motion estimation aborted for this frame") : Released("motion.pair_global_unavailable");
	}

	Decision MotionFieldAhead(bool degraded, const std::string& reason)
	{
		return degraded ? Engaged("motion_field_ahead", reason.empty() ? std::string("ahead field ring degraded") : reason) : Released("motion_field_ahead");
	}

	Decision DebandGrainProductsMissing(const std::string& reason)
	{
		if (reason.empty())
			return Released("deband.grain_products_missing");
		return Engaged("deband.grain_products_missing", "VP debanding paused on this picture: the shared grain measurements are not available (" + reason + ")");
	}

	Decision DvPostDecodeDeband(bool engaged, const std::string& reason)
	{
		return engaged ? Engaged("DV deband", reason.empty() ? std::string("off (fallback)") : reason) : Released("DV deband");
	}

	Decision HdrVetoUnsupported(bool unsupported, const std::string& encoding)
	{
		if (!unsupported)
			return Released("input.hdr_veto_unsupported");
		return Engaged("input.hdr_veto_unsupported",
			"HDR SDR veto: picture statistics unavailable for " + encoding + "; the veto cannot act");
	}

	Decision HdrVetoCutLaw(bool engaged, unsigned long long count, const std::string& why)
	{
		if (!engaged)
			return Released("input.hdr_veto_cut_law");
		return Engaged("input.hdr_veto_cut_law", "HDR SDR veto: the shot-cut check used its local law " + std::to_string(count) +
			" time(s) in this episode (" + (why.empty() ? std::string("no reason given") : why) + "); the shared scene verdict was not read");
	}

	Decision HdrVetoDiffuse(bool blocked, unsigned diffuseWhiteCode, unsigned cutCode)
	{
		if (!blocked)
			return Released("input.hdr_veto_diffuse");
		return Engaged("input.hdr_veto_diffuse", "SDR veto disarmed: diffuse white p95 " + std::to_string(diffuseWhiteCode) +
			" below the SDR cut " + std::to_string(cutCode) + " (PQ grade)");
	}

	Decision CrossfadeMix(bool vpMixFailed, bool frameMixerFailed, unsigned long long failures)
	{
		if (!vpMixFailed)
			return Released("crossfade mix");
		if (frameMixerFailed)
			return Engaged("crossfade mix", "source-resolution change shown at once (no crossfade)");
		std::string reason = "libplacebo frame mixer during the source-resolution crossfade: "
			"below-black/above-white clipped while the fade runs";
		if (failures)
			reason += " (" + std::to_string(failures) + " failures)";
		return Engaged("crossfade mix", reason);
	}

	Decision SourceRangeOverride(bool notApplied, const std::string& setting, VideoFrameEncoding encoding,
		bool nativeRgbIngestOn, bool gpuFailed)
	{
		if (!notApplied)
			return Released("source range override");
		const char* const name = encoding == VideoFrameEncoding::R210 ? "r210"
			: encoding == VideoFrameEncoding::R10b ? "R10b"
			: encoding == VideoFrameEncoding::R10l ? "R10l"
			: encoding == VideoFrameEncoding::R12B ? "R12B"
			: encoding == VideoFrameEncoding::R12L ? "R12L"
			: encoding == VideoFrameEncoding::ARGB_8BIT ? "ARGB" : "BGRA";
		std::string reason = "source_range " + setting + " is not applied: " + name +
			" is converted on the CPU to 10-bit 4:2:0 with the format's own range";
		if (!nativeRgbIngestOn)
			reason += "; turn native_rgb_ingest on to apply it";
		else if (gpuFailed)
			reason += "; the GPU unpack failed this session";
		return Engaged("source range override", reason);
	}

	std::vector<std::string> AllIds()
	{
		static const char* const kIds[] = {
			"analysis_lane",
			"analysis_lane_determinism",
			"analysis_seal_lag_zero",
			"appearance: 3D LUT",
			"appearance: calibration LUT",
			"appearance: L11 reference mode",
			"appearance: output transfer",
			"bill settings replaced",
			"BTB/WTW",
			"calibration LUT",
			"calibration LUT stage",
			"calibration LUT: display mapping",
			"calibration patch",
			"camera_link",
			"capture extension",
			"Colour appearance",
			"contrast recovery warm-up",
			"crossfade mix",
			"custom hooks",
			"deband",
			"deband.grain_products_missing",
			"detail pulse",
			"detail pulse scene judge",
			"diagnostic override",
			"dither",
			"dither motion compensation",
			"dither need",
			"dither vectors matcher",
			"dither vectors on demand",
			"dither vectors own search",
			"dither vectors unvalidated",
			"DV deband",
			"DV display mapping: container",
			"early upload",
			"early upload frames",
			"early upload pool full",
			"early upload reader detach",
			"frame_pattern_lead_reduced",
			"gamma boost: replaced by appearance",
			"geometry",
			"grain_separation_d_owner",
			"invalid setting value",
			"input.hdr_veto_cut_law",
			"input.hdr_veto_diffuse",
			"input.hdr_veto_unsupported",
			"input.scene_cut_u7_unknown",
			"motion",
			"motion ahead P1",
			"motion consumers",
			"motion engine",
			"motion engine pressure",
			"motion look-ahead",
			"motion snapshot",
			"motion.grain_level",
			"motion.pair_global_unavailable",
			"motion_field_ahead",
			"motion_lookahead_capped",
			"native readback",
			"native RGB CPU conversion",
			"nvof camera session",
			"nvof sessions",
			"nvof temporal hints",
			"occlusion mask",
			"output range",
			"output request",
			"output scaling",
			"output scaling: GPU failure",
			"output scaling: missing input",
			"output.encoding_repair",
			"presentation",
			"re-base",
			"re-base factor",
			"refresh rate",
			"repair.temporal_detail.unwired",
			"resync_seal",
			"resync_storm",
			"retired setting value",
			"room light sensor",
			"room-light: LED shadow cap",
			"saturation: replaced by appearance",
			"SDR tone shape",
			"shader warm-up teardown",
			"skeleton_engine_feed",
			"skeleton_gpu_chroma",
			"skeleton_gpu_device",
			"skeleton_gpu_failed",
			"skeleton_gpu_gap",
			"skeleton_gpu_gap_off",
			"skeleton_gpu_light_pending",
			"skeleton_gpu_live",
			"skeleton_gpu_memory",
			"skeleton_gpu_shadow",
			"skeleton_gpu_shed",
			"skeleton_history",
			"skeleton_lane",
			"skeleton_lane_lead",
			"skeleton_lead_chain",
			"skeleton_overload",
			"skeleton_queue",
			"skeleton_queue_starve",
			"skeleton_regulator",
			"skeleton_scene_no_grid",
			"skeleton_scene_veto",
			"skeleton_settings",
			"skeleton_tap_source",
			"skeleton_vram_known",
			"skeleton_vram_users",
			"source geometry detect",
			"source range override",
			"source resolution GPU",
			"source resolution held",
			"source resolution look-ahead",
			"source_stats_walk",
			"subtitle detection",
			"texture restore",
			"texture restore scene judge",
			"vector producer",
			"vector producer behind",
			"vector_engine",
			"vector_engine_global",
			"vector_engine_hook",
			"vector_engine_producer",
			"vp deband",
			"de-judder",
			"de-judder pair unpack",
			"hiccup repair",
			"skeleton tap ring",
			"4K route",
			"S2 placeholder stage",
			"calibration LUT BTB/WTW",
			"entrance GPU drain",
			"grain split fill",
			"grain split storage",
			"grain split unit6",
			"libplacebo errors",
			"light_level_display",
			"light_level_frame",
			"light_level_smoothing",
			"motion long pair",
			"motion refinement",
			"motion warm-up",
			"motion.u7_scene",
			"picture precision",
			"pipeline order",
			"pipeline settings",
			"product textures",
			"rate assumed",
			"re-base warm-up",
			"region_stats_bands",
			"region_stats_display",
			"region_stats_source_bits",
			"scratch_arena",
			"skeleton_gpu"
		};
		std::vector<std::string> out;
		out.reserve(sizeof(kIds) / sizeof(kIds[0]));
		for (const char* id : kIds)
			out.emplace_back(id);
		return out;
	}
}
