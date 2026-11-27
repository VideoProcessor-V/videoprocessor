#pragma once

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

// The "Fallbacks engaged" entries of the renderer's automatic downgrades, built in ONE place
// (module findings 2026-10-24, the silent-fallbacks batch; ADR-0001 no silent fallbacks).
//
// Why: the review of the blocked modules found the sigma-delta drop, BTB/WTW clipping, the
// debander failing, the optical-flow engine failing, open-loop presentation, a failed refresh
// switch and more reaching only the log. The rule "host = call sites only" keeps the renderer to
// one line per site: it passes the facts it already has to a builder here and hands the result
// to Sync(), which engages or releases the entry. The wording, the stable ids and the decision
// of WHEN an entry is engaged live here and are CPU-tested (src/VP-V/tests/FallbackCatalogTests.cpp).
//
// Each builder returns a Decision for exactly one id: engaged with a reason, or released. Ids are
// stable short names (the GUI's one-time notice keys on them); reasons say what runs instead.
// Header-only, pure, C++14 (no Windows, no clock): shared by the renderer DLL, the EXE and tests.
namespace FallbackCatalog
{
	struct Decision
	{
		std::string id;
		bool engaged = false;
		std::string reason;
	};

	inline Decision Released(const char* id) { Decision d; d.id = id; return d; }
	inline Decision Engaged(const char* id, const std::string& reason)
	{
		Decision d;
		d.id = id;
		d.engaged = true;
		d.reason = reason;
		return d;
	}

	// Applies a decision; true when the heading changed (the caller logs the new heading once).
	inline bool Sync(FallbackStatus::Registry& registry, const Decision& decision)
	{
		return decision.engaged ? registry.Engage(decision.id, decision.reason) : registry.Release(decision.id);
	}

	// ---- input.source_resolution: a held re-base (SID r2) ----------------------------------------
	// source_resolution auto read a single-axis or non-standard size: held (never applied), the native frame
	// is rendered. note = SourceResolutionMonitor::ConventionNote() ("" = nothing held).
	inline Decision SourceResolutionHeld(const std::string& note)
	{
		if (note.empty())
			return Released("source resolution held");
		return Engaged("source resolution held", note + "; the native size is rendered");
	}

	// ---- input.source_analysis: source_geometry_detect named unknown entries (SID r2) -----------
	// The unknown ids are ignored (the known ones and the default still detect); shown, never silent.
	inline Decision GeometryDetectUnknown(const std::string& unknownIds)
	{
		if (unknownIds.empty())
			return Released("source geometry detect");
		return Engaged("source geometry detect", "source_geometry_detect: unknown entries ignored (" + unknownIds + ")");
	}

	// ---- output.dither: dither need (dither_need = auto) ----------------------------------------
	// The per-region extra dither amplitude was asked for but an input is missing (grain split, region
	// precursors, light-level LUT, supported domain): the sigma-delta runs at its base amplitude.
	// `missing` is DitherNeed::MissingText; empty = nothing missing.
	inline Decision DitherNeed(bool requested, const std::string& missing)
	{
		if (!requested || missing.empty())
			return Released("dither need");
		return Engaged("dither need", "Dither need: unavailable (" + missing + "); sigma-delta at its base amplitude");
	}

	// dither_need = auto but the sigma-delta is not running by configuration (not selected, or output.dither switched
	// off): the setting has no effect. Same id as DitherNeed, so one decision per frame is synced.
	inline Decision DitherNeedInactive(bool requested, const std::string& reason)
	{
		if (!requested || reason.empty())
			return Released("dither need");
		return Engaged("dither need", "Dither need: inactive (" + reason + "); no extra dither is added");
	}

	// ---- output.dither --------------------------------------------------------------------------
	// The sigma-delta was asked for (temporal_dither = sigma_delta, or the shader is in the list)
	// but does not run: libplacebo's own dither quantises the output instead.
	enum class DitherDrop
	{
		None,                // the sigma-delta runs
		UnsupportedDomain,   // the target is not an 8- or 10-bit code domain (hook removed)
		ShaderNotLoaded,     // the shader file did not load or parse
		DisabledByLibplacebo // libplacebo disabled the hook at runtime
	};
	inline Decision Dither(bool requested, DitherDrop drop, const std::string& detail = std::string())
	{
		if (!requested || drop == DitherDrop::None)
			return Released("dither");
		const char* why = drop == DitherDrop::UnsupportedDomain ? "not an 8- or 10-bit code domain" :
			drop == DitherDrop::ShaderNotLoaded ? "the shader did not load" : "disabled by libplacebo";
		return Engaged("dither", std::string("libplacebo dither; sigma-delta dropped: ") + why +
			(detail.empty() ? std::string() : ": " + detail));
	}

	// ---- output.dither: where the sigma-delta's block vectors come from (W2-C8) -----------------------
	// The chain of motion.estimation DitherVectorSource.h (shared pair -> matcher field -> on-demand pair -> own search -> static).
	// The shared pair is the intended path and has no entry; each automatic step down has one, held while recent (the Tracker).
	// Step 5 (static: the rule's motion_compensation 0) is a configuration - the shipped default - so it is a status line only.
	inline Decision DitherVectorsMatcherField(bool recent)
	{
		if (!recent)
			return Released("dither vectors matcher");
		return Engaged("dither vectors matcher", "sigma-delta vectors from the matcher's field of this frame (no verified shared pair)");
	}
	inline Decision DitherVectorsOnDemand(bool recent)
	{
		if (!recent)
			return Released("dither vectors on demand");
		return Engaged("dither vectors on demand", "sigma-delta vectors from an on-demand optical-flow pair (none computed ahead)");
	}
	inline Decision DitherVectorsOwnSearch(bool recent, const std::string& why)
	{
		if (!recent)
			return Released("dither vectors own search");
		return Engaged("dither vectors own search", "sigma-delta searched the presented picture itself" +
			(why.empty() ? std::string() : " (" + why + ")"));
	}
	// Coordinator 2026-11-11 (C8 Q1): a reuse whose span the Indicator could not stamp (resync_event off: the epoch form only).
	inline Decision DitherVectorsUnvalidated(bool recent)
	{
		if (!recent)
			return Released("dither vectors unvalidated");
		return Engaged("dither vectors unvalidated", "sigma-delta vectors reused on the epoch check only (no resync stamps: resync_event off)");
	}

	// Owner 2026-11-11 22:39 (doc 91:108): the sigma-delta's motion compensation (default on) is off for a frame whose pair is not
	// valid (discontinuity, drop, refused stamps) or while the motion engine is off; held while recent (the Tracker).
	inline Decision DitherMotionCompensationOff(bool recent, const std::string& why)
	{
		if (!recent)
			return Released("dither motion compensation");
		return Engaged("dither motion compensation", "dither: motion compensation off: " + (why.empty() ? std::string("vectors not valid") : why) +
			" (the plain motion gate carries the residual)");
	}

	// ---- colour.extended_range (ADR-0002) -------------------------------------------------------
	enum class BtbWtwClip
	{
		None,           // BTB and WTW both carried
		HookFailed,     // libplacebo disabled the carry hook (latched for the session)
		FrameMixing,    // a late restore cannot follow libplacebo's frame mix (ForTemporal)
		MixClipsBtb     // libplacebo smooth motion: mixed refreshes clip BTB (WTW kept)
	};
	inline Decision BtbWtw(bool preserveRequested, BtbWtwClip clip, const std::string& detail = std::string())
	{
		if (!preserveRequested || clip == BtbWtwClip::None)
			return Released("BTB/WTW");
		const char* why = clip == BtbWtwClip::HookFailed ? "clipped: the carry hook was disabled by libplacebo" :
			clip == BtbWtwClip::FrameMixing ? "clipped: libplacebo's frame mix" :
			"BTB clipped on mixed refreshes (libplacebo smooth motion; VP's motion engine keeps both)";
		return Engaged("BTB/WTW", std::string(why) + (detail.empty() ? std::string() : " (" + detail + ")"));
	}

	// ---- scaling.rebase -------------------------------------------------------------------------
	// Not a fallback: the factors every downstream stage uses (debander field / radius scale,
	// detail pulse, texture restore, adaptive upscale). A re-base that does not run (slot off in
	// pipeline_slots_off, or the stage paused) leaves the planes native, so the factors are 1.
	struct RebaseFactors { double x = 1.0; double y = 1.0; };
	inline RebaseFactors EffectiveRebaseFactors(bool rebaseRuns, double factorX, double factorY)
	{
		RebaseFactors f;
		if (rebaseRuns)
		{
			f.x = factorX > 0.0 ? factorX : 1.0;
			f.y = factorY > 0.0 ? factorY : 1.0;
		}
		return f;
	}
	// A failed re-base pauses for `pauseSeconds` (native frames); released when a pass succeeds.
	inline Decision RebasePaused(bool paused, double pauseSeconds, const std::string& error)
	{
		if (!paused)
			return Released("re-base");
		char buffer[64];
		std::snprintf(buffer, sizeof(buffer), "%.0f s", pauseSeconds);
		return Engaged("re-base", std::string("paused after a failure: native frames for ") + buffer +
			(error.empty() ? std::string() : " (" + error + ")"));
	}
	// A failed re-base on the EXTRA path (the de-judder's extra pictures): the extra shows the native
	// frame. Same id as RebasePaused ("re-base"): the renderer's next RebasePaused sync (the failure
	// count moved, so a pause follows) takes the entry over and releases it with the pause.
	inline Decision RebaseExtraNative(const std::string& error)
	{
		return Engaged("re-base", std::string("extra picture: native frame") +
			(error.empty() ? std::string() : " (" + error + ")"));
	}
	// Detail pulse stabilise / texture restore: a failed pass renders the frame without it.
	inline Decision DetailPulseFailed(bool failed, const std::string& error)
	{
		return failed ? Engaged("detail pulse", "not applied" + (error.empty() ? std::string() : " (" + error + ")") +
			"; the frame is rendered without it") : Released("detail pulse");
	}
	inline Decision TextureRestoreFailed(bool failed, const std::string& error)
	{
		return failed ? Engaged("texture restore", "not applied" + (error.empty() ? std::string() : " (" + error + ")") +
			"; the frame is rendered without it") : Released("texture restore");
	}

	// Detail pulse / texture restore with no scene record for the frame (registered fix D8: no private fallback, the frame
	// restarts the references, gain 1). `module` = "detail pulse" or "texture restore". Visible, never silent.
	inline Decision SceneJudgeUnavailable(const char* module, bool unavailable, const std::string& why)
	{
		const std::string id = std::string(module) + " scene judge";
		return unavailable ? Engaged(id.c_str(), "scene judge unavailable (" + why + "); references restart every frame") :
			Released(id.c_str());
	}

	// Custom GLSL hooks that did not load (read, template, libplacebo rejection, no known
	// //!HOOK stage) or that libplacebo disabled at runtime; the picture renders without them.
	// Quantiser failures are reported by the dither entry instead. Lists at most 3 names.
	inline Decision CustomHooksNotLoaded(const std::vector<std::string>& names)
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

	// ---- repair.deband --------------------------------------------------------------------------
	// libplacebo's automatic deband yields to VP's debander (deband_vp_exclusive). Before this, a
	// FAILED VP debander left the picture with no deband at all; now libplacebo's deband stands in
	// for it, visibly. Only a failure is a fallback:
	//  - the repair.deband slot switched off (pipeline_slots_off, the Original pathway) is a
	//    choice: no substitute, no entry; libplacebo's deband follows the user's own settings as
	//    before (still yielded when deband_vp_exclusive says so);
	//  - Dolby Vision tunnel pictures: no substitute (feat/dv-l8 runs neither debander on them).
	struct DebandPlan
	{
		bool libplaceboYields = false;   // keep libplacebo's deband off for this frame (as configured)
		Decision fallback;
	};
	// vpRequested: libplacebo yields to VP by the settings (LibplaceboDebandYieldsToVp).
	inline DebandPlan PlanDeband(bool vpRequested, bool slotRuns, bool vpFailed, bool dvTunnelPicture,
		const std::string& error = std::string())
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

	// Visible reporting when VP deband itself runs (without libplacebo yielding to it) and fails
	// (e.g. "no dummy weight texture" on a non-main slot): keeps "deband" for libplacebo yield
	// substitution while ensuring a VP debander failure is never silent under any deband_vp setting.
	inline Decision VpDeband(bool vpActive, bool libplaceboYieldsToVp, bool slotRuns, bool vpFailed,
		bool dvTunnelPicture, const std::string& error = std::string())
	{
		if (vpActive && !libplaceboYieldsToVp && slotRuns && vpFailed && !dvTunnelPicture)
			return Engaged("vp deband", "rendered without VP deband (VP debander failed" +
				(error.empty() ? std::string() : ": " + error) + ")");
		return Released("vp deband");
	}

	// ---- motion.estimation ----------------------------------------------------------------------
	// SK-MV (doc 83): why an estimate had no pair from the one NVOF source (the look-ahead producer), so the block searches (the P2m
	// path) ran. Deliberate is a CHOICE (motion_ahead_frames 0, the low-latency path): informational, never an engaged fallback.
	enum class NoPairCause : unsigned char
	{
		None,
		Deliberate,            // motion_ahead_frames is 0 or the low-latency path runs without look-ahead
		ProducerNotRunning,    // wanted but not started / stopped: `error` carries the producer's real reason
		SizeMismatch,          // a pair was computed but not at the matcher's search size
		Missing,               // the producer runs but had no pair for these frames (short queue, a gap, a resync)
		// W2-C5b: the on-demand request (VectorEngine::RequestPair / AwaitPair; OnDemandEstimate.h) did not deliver a pair in time.
		OnDemandLate,          // asked, but not answered within the frame budget (or the asker gave up): the matcher ran instead
		OnDemandUnavailable,   // asked, but the producer was not running / stopping / restarting, or the request was refused or failed
		OnDemandNoBudget,      // not asked: no time left in this frame for an engine run
		OnDemandUncached,      // not asked: a frame's luma analysis was not cached at the dequeue (the hook never decodes; low latency)
	};
	inline const char* NoPairNote(NoPairCause cause)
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
	inline Decision Motion(bool opticalFlowRequested, bool engineFailed, bool aheadProducerStopped,
		const std::string& error = std::string(), NoPairCause noPair = NoPairCause::None)
	{
		const bool noPairEngaged = noPair != NoPairCause::None && noPair != NoPairCause::Deliberate;
		if (!opticalFlowRequested || (!engineFailed && !aheadProducerStopped && !noPairEngaged))
			return Released("motion");
		std::string reason = engineFailed ? "matcher only (optical flow failed" :
			aheadProducerStopped ? "no optical-flow look-ahead (producer stopped" : NoPairNote(noPair);
		return Engaged("motion", reason + (error.empty() ? std::string() : ": " + error) + ")");
	}

	// SK-MV MV5: TemporalDetail's shared motion source (TemporalDetail::SharedMotionSource) answered "absent" for a sustained run: TD runs its
	// causal substitute. `why` is the last absent answer's plain reason. Released as soon as a pair is served.
	inline Decision TdMotionSource(bool sustainedAbsent, const std::string& why)
	{
		if (!sustainedAbsent)
			return Released("td motion");
		return Engaged("td motion", "temporal detail has no shared motion pair (" + (why.empty() ? std::string("absent") : why) +
			"): its causal substitute runs");
	}

	// ECV (composed per-pixel vectors, modules/motion/estimation/composed): the chain could not reach the offsets the readers ask for because a pair is
	// absent or stale, or the reverse pair is missing (the trust of that plane is then the pair trust only), or a byte budget refused a plane. `text` is
	// VpComposed::Product::CurrentStatus().text. Released as soon as the last Prepare reached the whole plan.
	inline Decision ComposedVectors(bool engaged, const std::string& text)
	{
		if (!engaged)
			return Released("composed vectors");
		return Engaged("composed vectors", text.empty() ? std::string("composed vectors reach fewer frames than asked") : text);
	}

	// Camfix R1 + audit 55ec5b497 MUST 1: the NVOF pair stream is computed ONCE and shared by every consumer (rule 21), so the
	// temporal-hint state is per STREAM, not per consumer. Two settings (MotionAhead::Producer::HintConsumer): Camera (default OFF,
	// owner 2026-11-12 04:52; VP_NVOF_TEMPORAL_HINTS=1 is the diagnostic opt-in) and Other = everyday (default ON). While the camera
	// fit is active (consumes the stream) the Camera setting governs ALL pairs, de-judder, interpolation and every reuse consumer
	// included; otherwise the everyday setting does. `inForce` is MotionAhead::Producer::HintsInForce(), the state HintsApply uses.
	// Released only in today's everyday state (camera fit inactive, both settings at their defaults: hints ON for all consumers);
	// every other state is engaged and names the state in force and why, never log-only.
	inline std::string NvofTemporalHintsText(bool cameraActive, bool inForce, bool cameraOn, bool otherOn)
	{
		std::string s = std::string("NVOF temporal hints ") + (inForce ? "ON" : "OFF") + " for the whole shared pair stream (all consumers): ";
		s += cameraActive ? "camera fit active, its setting governs every pair, de-judder and interpolation included"
			: "camera fit inactive, the everyday setting governs";
		s += std::string(" (settings: camera fit ") + (cameraOn ? "ON" : "off") + ", everyday " + (otherOn ? "ON" : "off") +
			"; defaults camera off, everyday ON; VP_NVOF_TEMPORAL_HINTS=1 is the camera diagnostic opt-in)";
		return s;
	}
	inline Decision NvofTemporalHints(bool cameraActive, bool inForce, bool cameraOn, bool otherOn)
	{
		if (!cameraActive && inForce && !cameraOn && otherOn)
			return Released("nvof temporal hints");
		return Engaged("nvof temporal hints", "motion engine: " + NvofTemporalHintsText(cameraActive, inForce, cameraOn, otherOn));
	}

	// SK-MV warm engine (protected tier): MotionEngineIdle released the matcher under video-memory pressure, which drops the de-judder's
	// standing optical-flow demand until the pressure eases. Never silent.
	inline Decision MotionEnginePressure(bool pressured)
	{
		if (!pressured)
			return Released("motion engine pressure");
		return Engaged("motion engine pressure", "video memory pressure: the idle motion engine was released, so the de-judder's standing "
			"optical-flow demand is dropped (the block searches run) until the pressure eases");
	}

	// W2-C1 (B9): the motion engine's one state (VectorDemand::MotionEngineStatus, VectorEngine::State()). Engaged while a consumer
	// that wants vectors is without full motion: the engine is off (a hard absence: smooth motion, video memory pressure, ...) or
	// degraded (the consumers run the block searches without optical-flow pairs). Batch B: the engine is one switch and any registered
	// want runs it; the deliberate "motion engine off (setting)" line is NOT an entry (Q2: a user's choice, not a fallback; it is the
	// Ctrl+I / Config status line). Released when on, when nothing wants vectors, and when the only cause
	// is a deliberate setting (optical_flow off) or the producer's own first frames (reason None; the "motion" entry covers a
	// producer that never runs). It absorbs the reason part of "motion engine pressure" (that id stays one release as an alias).
	inline Decision MotionEngine(const VectorDemand::MotionEngineStatus& st)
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

	// W2-C1: the entry synced every frame, rebuilt only when what it says changes (state, reasons, leading reason, affected).
	struct MotionEngineEntry
	{
		const Decision& For(const VectorDemand::MotionEngineStatus& st)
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
		Decision decision;
		VectorDemand::MotionEngineState state = VectorDemand::MotionEngineState::Off;
		VectorDemand::MotionEngineReason reason = VectorDemand::MotionEngineReason::None;
		unsigned reasons = 0, affected = 0;
		bool valid = false;
	};

	// SK-MV pass-through (TEMPORARY until P5c): the renderer read the matcher's snapshot (SnapField / SnapFrameTrust / SnapSubField) after
	// the shared view's snapshot lease was lost (the matcher replaced or invalidated its copies since the view captured them). The read is
	// answered by the matcher's own copy exactly as before, but it may not be the pair the view captured: never silent. `reads` is the
	// running count of such reads; the entry is engaged while one is recent (holdMs) and released after, like MotionConsumerFailures.
	struct SnapshotLeaseNotes
	{
		unsigned long long seenReads = 0;
		unsigned long long lastLostMs = 0;
		Decision Note(unsigned long long nowMs, unsigned long long reads, unsigned long long holdMs = 5000)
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
	};

	// SK-MV runtime one-engine guard (NvOpticalFlow::Sessions): shown while more than one NvOpticalFlow::Engine session is open on one
	// GPU (the producer owns the only one). `mostOnOneGpu` = the highest open count on any GPU, `violations` = second opens so far.
	inline Decision NvofSessions(int mostOnOneGpu, unsigned long long violations)
	{
		if (mostOnOneGpu <= 1)
			return Released("nvof sessions");
		return Engaged("nvof sessions", std::to_string(mostOnOneGpu) + " optical-flow engine sessions are open on one GPU (" +
			std::to_string(violations) + " second-session open(s) so far); the vector engine's look-ahead producer should hold the only one");
	}

	// ---- motion.estimation: the vector producer's restarts (bug hunt 35 #1) -----------------------
	// The look-ahead producer stopped after three failed jobs in a row and restarts itself with a
	// back-off (MotionAhead::ProducerRecovery). Engaged while it is wanted and waiting to restart,
	// for every vector consumer (the "motion" entry above covers only the de-judder's view).
	// ---- motion.estimation: the look-ahead lead cap (refs/109 F1, AUDIT-R) ---------------------------
	// The lead (frames computed ahead) is held at MotionAhead::kMaxLead (the ahead-compute ceiling, core/AheadCeiling.h, OD 11-14;
	// was the 16-pair P2 ring minus the 3 kept behind). R3 (lead 12): held there while MORE frames are queued (60p with the standard
	// 250 ms queue) is the DESIGNED state, shown on the Ctrl+I line only, never this entry. Engaged only while the consumer gets LESS
	// than it asks: its depth (`asked`, 120p's 8, 240p's 16) is above the ceiling, sustained. The frames beyond the lead get their pairs
	// as they come within it (no matcher stand-in). `asked` 0 = not known (the words then leave the number out).
	inline Decision MotionLookaheadCapped(bool capped, int cap, int asked = 0)
	{
		if (!capped)
			return Released("motion_lookahead_capped");
		return Engaged("motion_lookahead_capped", "optical flow runs " + std::to_string(cap) +
			" frames ahead, fewer than its look-ahead depth asks" + (asked > cap ? " (" + std::to_string(asked) + ")" : std::string()) +
			" (the ahead-compute ceiling); later frames get their pairs as they come within " + std::to_string(cap));
	}

	inline Decision VectorProducer(bool wanted, bool recovering, unsigned stops, const std::string& error = std::string())
	{
		if (!wanted || !recovering)
			return Released("vector producer");
		return Engaged("vector producer", "render-time motion estimate; the look-ahead stopped" +
			(error.empty() ? std::string() : ": " + error) + "; restarting with back-off (stop " + std::to_string(stops) + ")");
	}

	// Slice 16 D1 (refs/105 s3.4): the optical-flow producer is sustained behind the measured source period
	// (late > 0 with service EMA > period). Visible on Ctrl+I, Config status, Ctrl+Alt+D, and one-time notice;
	// never silent and never steps down the NVOF preset (doc 91 C 07:45).
	inline Decision VectorProducerBehind(bool wanted, bool behind, double serviceMs, double periodMs, unsigned long long lateSkips = 0)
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

	// ---- look-ahead workers (bug hunt 31 H3) ----------------------------------------------------
	// A look-ahead batch threw (the motion-ahead hand-off, the source-resolution look-ahead): its
	// frames went without that work. Engaged at the failure with the exception text, released after
	// `releaseAfterGood` batches in a row without one (the next batches retry on their own).
	struct LookAheadFailures
	{
		const char* id = "look-ahead";
		const char* without = "frames skipped";
		unsigned long long failures = 0;
		unsigned goodSince = 0;
		bool engaged = false;
		std::string what;
		LookAheadFailures(const char* idIn, const char* withoutIn) : id(idIn), without(withoutIn) {}
		Decision Note(bool failed, const std::string& whatIn = std::string(), unsigned releaseAfterGood = 8)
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
			return Engaged(id, std::string(without) + " (worker exception" + (what.empty() ? std::string() : ": " + what) +
				"); retrying each batch");
		}
	};
	inline LookAheadFailures MotionAheadWorker() { return LookAheadFailures("motion look-ahead", "no optical-flow look-ahead for some frames"); }
	inline LookAheadFailures SourceResolutionWorker() { return LookAheadFailures("source resolution look-ahead", "resolution judged on arrival only"); }
	// motion.estimation (M2 P5a-5): the K4 pre-estimate hook (camera-guided matching) threw; those pairs were estimated
	// without camera guidance.
	inline LookAheadFailures PreEstimateHookFailures() { return LookAheadFailures("vector_engine_hook", "camera guidance skipped for some pairs"); }

	// ---- control.diagnostics: diagnostic overrides (bug hunt 39 #6) -----------------------------
	// Test / debug switches set in the environment outside a test harness
	// (VpDiagnostics::OverridesToShow). Engaged while any is set; the names only, never values.
	inline Decision DiagnosticOverrides(const std::vector<std::string>& names)
	{
		if (names.empty())
			return Released("diagnostic override");
		std::string list;
		for (size_t i = 0; i < names.size(); ++i)
			list += (i ? ", " : "") + names[i];
		return Engaged("diagnostic override", "active: " + list);
	}

	// ---- motion.consumers -----------------------------------------------------------------------
	// A picture between frames could not be made on the GPU (the de-judder warp, the rendered warp
	// or the interpolation failed): the source frame is shown instead (the de-judder holds). Engaged
	// while such failures are recent (one id, so the heading changes only when it engages/releases),
	// released after holdMs without one (group D audit D3, owner rule vp-no-silent-fallbacks).
	inline bool IsMotionConsumerGpuFailure(const char* failure)
	{
		if (!failure) return false;
		const std::string f(failure);
		return f == "warp failed" || f == "rendered warp failed" || f == "interpolation failed" ||
			f == "rendered picture cache failed (using source warp)" || f == "occlusion / grain map hook failed";
	}
	struct MotionConsumerFailures
	{
		unsigned long long count = 0;
		unsigned long long lastFailureMs = 0;
		std::string what;
		// Every attempt (extras run, picture between frames): `failure` null or a non-GPU reason
		// (too late, no backbuffer: timing, not a failed pass) only re-evaluates the hold.
		Decision Note(unsigned long long nowMs, const char* failure, unsigned long long holdMs = 5000)
		{
			if (IsMotionConsumerGpuFailure(failure))
			{
				++count;
				lastFailureMs = nowMs;
				what = failure;
			}
			return Current(nowMs, holdMs);
		}
		Decision Current(unsigned long long nowMs, unsigned long long holdMs = 5000) const
		{
			if (count == 0 || nowMs - lastFailureMs >= holdMs)
				return Released("motion consumers");
			return Engaged("motion consumers", what + ": the source frame is shown instead");
		}
	};

	// ---- output.presentation --------------------------------------------------------------------
	// Without DXGI frame statistics render-ahead runs open loop on an estimated rate, and with
	// render-ahead off the de-judder holds every frame (judder) until a display rate is known.
	inline Decision Presentation(bool openLoop, bool dejudderHeldNoDisplayRate, const std::string& detail = std::string())
	{
		if (!openLoop && !dejudderHeldNoDisplayRate)
			return Released("presentation");
		std::string reason = openLoop ? "open loop: no display statistics, estimated rate" :
			"de-judder held: display rate not known";
		return Engaged("presentation", reason + (detail.empty() ? std::string() : " (" + detail + ")"));
	}

	// ---- output.presentation: the display refresh switch ----------------------------------------
	// A switch was wanted for the input rate but the display kept another rate.
	inline Decision RefreshRate(bool switchWanted, double inputHz, double keptHz, const std::string& why)
	{
		if (!switchWanted || !(inputHz > 0.0) || !(keptHz > 0.0))
			return Released("refresh rate");
		char buffer[96];
		std::snprintf(buffer, sizeof(buffer), "kept %.3f Hz for %.3f Hz input", keptHz, inputHz);
		return Engaged("refresh rate", std::string(buffer) + (why.empty() ? std::string() : ": " + why));
	}

	// ---- the handed-off log-only sites (module findings 2026-10-24, part 1 item 2) ---------------
	inline Decision CalibrationLutDropped(bool dropped, const std::string& error)
	{
		return dropped ? Engaged("calibration LUT", "dropped after a render error" +
			(error.empty() ? std::string() : ": " + error) + "; no projector LUT for this renderer") :
			Released("calibration LUT");
	}
	inline Decision CalibrationPatchFullField(bool fullField, const std::string& why)
	{
		return fullField ? Engaged("calibration patch", "full field (window unavailable" +
			(why.empty() ? std::string() : ": " + why) + "); LCD/OLED readings are affected") :
			Released("calibration patch");
	}
	// GEM-025(a) (sigma-delta MUST-8): libplacebo disabled the occlusion mask hook; the mask and the grain map are off.
	inline Decision OcclusionMaskDisabled(bool disabled)
	{
		return disabled ? Engaged("occlusion mask", "disabled by libplacebo; the sigma-delta runs without the mask and the grain map") :
			Released("occlusion mask");
	}
	inline Decision OutputRangeComposed(bool composed, const std::string& reason)
	{
		return composed ? Engaged("output range", "AUTO Limited unavailable: composed Full/sRGB swapchain" +
			(reason.empty() ? std::string() : " (" + reason + ")")) : Released("output range");
	}
	inline Decision OutputRequestRejected(bool rejected, const std::string& requested, const std::string& reason)
	{
		return rejected ? Engaged("output request", (requested.empty() ? std::string("the request") : requested) +
			" rejected: Full/sRGB" + (reason.empty() ? std::string() : " (" + reason + ")")) : Released("output request");
	}
	inline Decision GeometrySafeFit(bool safeFit)
	{
		return safeFit ? Engaged("geometry", "NLS safe fit (hook failure)") : Released("geometry");
	}
	enum class SubtitleLoss { None, CueDropped, JobsDropped, WorkerError };
	inline Decision SubtitleDetection(SubtitleLoss loss)
	{
		switch (loss)
		{
		case SubtitleLoss::CueDropped: return Engaged("subtitle detection", "worker late: cue dropped");
		case SubtitleLoss::JobsDropped: return Engaged("subtitle detection", "worker behind: measurement jobs dropped");
		case SubtitleLoss::WorkerError: return Engaged("subtitle detection", "worker error: measurement skipped");
		default: return Released("subtitle detection");
		}
	}
	inline Decision SdrToneShape(bool requested, bool applied, const std::string& why)
	{
		return requested && !applied ? Engaged("SDR tone shape", "not applied" +
			(why.empty() ? std::string() : " (" + why + ")")) : Released("SDR tone shape");
	}
	// CF-1 P3: the calibration LUT runs as VP's last colour step because the display mapping's trims (or Stage 13) must act
	// after it (calibration_lut_stage = auto). Engaged while that substitution lasts: the LUT is not libplacebo's.
	inline Decision CalibrationLutDisplayMapping(bool vpStageForMapping)
	{
		return vpStageForMapping ? Engaged("calibration LUT: display mapping", "VP applies the calibration LUT as its last colour step (the display mapping acts before it)")
		                         : Released("calibration LUT: display mapping");
	}
	// CF-1 P3: the DV display mapping cannot read this capture container (R12B / R12L RGB containers carry no DV payload path):
	// libplacebo's own mapping runs.
	inline Decision DvDisplayMappingContainer(bool unsupported, const std::string& container)
	{
		return unsupported ? Engaged("DV display mapping: container", "unsupported capture container" + (container.empty() ? std::string() : " (" + container + ")") + ": libplacebo's mapping runs")
		                   : Released("DV display mapping: container");
	}
	// CF-1 CAM-4 (colour.appearance): every state in which the appearance pass is on but not doing its full job is listed.
	inline Decision AppearanceShader(bool missing, const std::string& path = "shaders\\vp_cam16_appearance.glsl")
	{
		return missing ? Engaged("Colour appearance", path + " did not load") : Released("Colour appearance");
	}
	inline Decision RoomLightSensor(bool held, bool decaying, bool missing)
	{
		if (!held && !decaying && !missing)
			return Released("room light sensor");
		return Engaged("room light sensor", missing ? "no reading, dark assumed" : decaying ? "sensor lost, value decaying toward dark" : "sensor lost, last value held");
	}
	inline Decision AppearanceL11Reference(bool ignored)
	{
		return ignored ? Engaged("appearance: L11 reference mode", "room light ignored: reference room (dim, no veil)") : Released("appearance: L11 reference mode");
	}
	inline Decision AmbientAdaptReplaced(bool replaced)
	{
		return replaced ? Engaged("ambient_adapt: replaced by appearance", "ambient_adapt is off while appearance is on (one owner of the room-light correction)")
		                : Released("ambient_adapt: replaced by appearance");
	}
	// CF-1 FIX1 MUST 6: appearance replaces the gamma boost and the saturation step (doc 115 B15: one owner per correction).
	inline Decision GammaBoostReplaced(bool replaced)
	{
		return replaced ? Engaged("gamma boost: replaced by appearance", "gamma_boost is not applied while appearance is on (one owner of the screen-brightness correction)")
		                : Released("gamma boost: replaced by appearance");
	}
	inline Decision SaturationReplaced(bool replaced, int configured)
	{
		return replaced ? Engaged("saturation: replaced by appearance", "saturation " + std::string(configured > 0 ? "+" : "") + std::to_string(configured) +
		                      " is not applied while appearance is on (one owner of the colourfulness correction)")
		                : Released("saturation: replaced by appearance");
	}
	// CF-1 FIX1 MUST 2: appearance on, but libplacebo applies the calibration LUT before it (calibration_lut_stage libplacebo): off.
	inline Decision AppearanceCalibrationLut(bool conflict)
	{
		return conflict ? Engaged("appearance: calibration LUT", "off: the calibration LUT runs before it (set calibration_lut_stage to auto or vp)") : Released("appearance: calibration LUT");
	}
	inline Decision AppearanceOutputTransfer(bool unsupported) { return unsupported ? Engaged("appearance: output transfer", "off: unsupported output transfer (PQ, gamma, BT.1886 or sRGB outputs only)") : Released("appearance: output transfer"); } inline Decision AppearanceLut(bool fallback, const std::string& reason = std::string()) { return fallback ? Engaged("appearance: 3D LUT", reason.empty() ? "using analytic path (3D LUT unavailable)" : reason) : Released("appearance: 3D LUT"); }
	// Adaptive downscale: GPU failures leave plain SSIM (w = 1); a missing SSimDownscaler leaves
	// libplacebo's downscaler.
	inline Decision OutputScaling(bool adaptiveRequested, unsigned long long newFailures, bool ssimShaderMissing)
	{
		if (!adaptiveRequested || (newFailures == 0 && !ssimShaderMissing))
			return Released("output scaling");
		return Engaged("output scaling", ssimShaderMissing ?
			"libplacebo downscaler (SSimDownscaler not in the shader list)" :
			"plain SSIM (adaptive downscale failed on the GPU)");
	}
	// CF-2 B1 (refs/123 N1.4): the adaptive upscale (hybrid) form. A GPU failure (the alias-safe ScalerPass or the blend) leaves
	// libplacebo's main scaler alone (the hooks hand the picture back); no usable vectors with adaptive_motion on leaves the motion
	// floor (the alias-safe lean). Both are named with the cause; the failure first.
	inline Decision OutputScalingUpscale(bool requested, bool failureHeld, const std::string& scalerError, bool motionFloor,
		const std::string& motionCause)
	{
		if (!requested)
			return Released("output scaling");
		if (failureHeld)
			return Engaged("output scaling", "libplacebo main scaler alone (adaptive upscale failed on the GPU" +
				(scalerError.empty() ? std::string() : ": alias-safe ScalerPass: " + scalerError) + ")");
		if (motionFloor)
			return Engaged("output scaling", "adaptive upscale: no vectors, alias-safe weight (" +
				(motionCause.empty() ? std::string("no motion map") : motionCause) + ")");
		return Released("output scaling");
	}
	// Native GPU readbacks (drive/led_measure/NativeReadback.h, fx/dv-frame-quiet): a device without a D3D11
	// fence polls the staging copy with a non-waiting map instead (the readiness is less exact), and a copy
	// issued by a LATER frame's flush than its own (the host's post-frame flush did not run) arrives a frame
	// late. Both are named; neither is log-only.
	// framesNotEnded (C1 gate SHOULD-4): frames whose post-frame end (the AfterPresent seam) never ran, ended at the next frame's
	// start instead; named apart from late copies, since such a frame may have had no copy at all.
	inline Decision NativeReadback(unsigned liveWithoutFence, unsigned long long copiesIssuedLate, unsigned long long signalsRefused = 0,
		unsigned long long framesNotEnded = 0)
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
	inline Decision EarlyUpload(bool requested, bool open, const std::string& error)
	{
		return requested && !open ? Engaged("early upload", "the render upload" +
			(error.empty() ? std::string() : " (" + error + ")")) : Released("early upload");
	}

	// The early upload is open but frames still take the render upload: the render reached the
	// payload before the conversion thread started its upload (late), or the slot was missing /
	// refused (no free slot, failed). Noted once per early-eligible payload (its first draw) and
	// evaluated per window of windowMs: engaged while a window's render-upload share is above
	// kShare with at least kMinFrames such frames; released after a window at or below it, or
	// when no eligible payload arrived for two windows. Waits on a running upload are reported.
	struct EarlyUploadRenderUploads
	{
		static constexpr double kShare = 0.05;
		static constexpr unsigned long long kMinFrames = 2;
		unsigned long long windowStartMs = 0, lastNoteMs = 0;
		unsigned long long frames = 0, late = 0, noSlot = 0, waited = 0;   // the current window
		bool started = false;
		Decision last = Released("early upload frames");
		Decision Note(unsigned long long nowMs, bool isLate, bool isNoSlot, bool isWaited, unsigned long long windowMs = 2000)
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
		// No eligible payload for two windows (another route, paused, pool closed): released.
		Decision Current(unsigned long long nowMs, unsigned long long windowMs = 2000)
		{
			if (started && nowMs - lastNoteMs >= 2 * windowMs)
				*this = EarlyUploadRenderUploads();
			return last;
		}
	};
	// ---- motion.estimation: Vector engine on demand ---------------------------------------------
	// Engaged while a wanted consumer goes without vectors; the reason names each and why.
	inline Decision VectorEngine(const VectorDemand::Decision& demand)
	{
		// Statistics consumers unserved only because the pairs are deliberately off (optical flow off / motion_ahead_frames 0) are a
		// setting, like OpticalFlowOff: named in Ctrl+I (UnservedText / StatusLine), not a Fallbacks entry. A producer fault stays one.
		const unsigned u = demand.unserved & ~(demand.pairsDeliberatelyOff ? demand.noPairs : 0u);
		if (u == 0)
			return Released("vector_engine");
		return Engaged("vector_engine", VectorDemand::UnservedText(demand));
	}
	inline Decision VectorEngineProducer(bool sizeSkipSustained)
	{
		return sizeSkipSustained ? Engaged("vector_engine_producer",
			"Vector engine look-ahead stores nothing for this size (render-time estimate runs)") :
			Released("vector_engine_producer");
	}
	inline Decision VectorEngineGlobal(bool sustainedMiss)
	{
		return sustainedMiss ? Engaged("vector_engine_global",
			"source monitor fast-pan / intent without whole-frame motion (vector engine pair missed)") :
			Released("vector_engine_global");
	}
	// ---- core: the shared seal (FrameSeal / AnalysisLane external-seal mode) ----------------------
	// Engaged when the one-seal-owner wiring is wrong: a frame reached the lane without the shared seal
	// (it is NOT sealed twice; its analysis falls back to the in-render form), or a provider was added
	// after the first frame (its readers are not registered on the current era until the next one).
	inline Decision ResyncSeal(unsigned long long frameMisses, unsigned lateProviders, unsigned rejectedReaders = 0)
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

	// ---- input.signal: resync storm hold (G8 / D4) ----------------------------------------------
	// Engaged while the resync storm hold is in force (On mode only): more than 3 FULL resyncs in
	// 10 s hold lane T0, native re-base and the vector engine at safe settings.
	inline Decision ResyncStorm(bool held, int fullCount)
	{
		if (!held)
			return Released("resync_storm");
		return Engaged("resync_storm", "Input unstable: " + std::to_string(fullCount < 0 ? 0 : fullCount) +
			" resyncs in 10 s - processing held at safe settings");
	}

	// ---- skeleton analysis lane -----------------------------------------------------------------
	// The regulator reduced the lane's work (dropped products, forced live fills, T0 in the render,
	// pinned at the minimum; REG-1: there is no optical-flow input step-down any more), or the lane is
	// not available for the source stats. The lists hold plain-language product names (the host maps ids
	// to names).
	inline std::string JoinNames(const std::vector<std::string>& names)
	{
		std::string out;
		for (size_t i = 0; i < names.size(); ++i)
			out += (i ? ", " : "") + names[i];
		return out;
	}
	inline Decision AnalysisLane(const std::vector<std::string>& dropped, const std::vector<std::string>& forcedLive,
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
	inline Decision AnalysisLaneDeterminism(unsigned long long missedBounds)
	{
		if (missedBounds == 0)
			return Released("analysis_lane_determinism");
		return Engaged("analysis_lane_determinism", "deterministic playback: " + std::to_string(missedBounds) +
			" frames missed the bounded wait (vector engine fallback used; this run is not reproducible)");
	}
	inline Decision SourceStatsWalk(bool laneRequested, bool laneUnavailable)
	{
		return laneRequested && laneUnavailable ? Engaged("source_stats_walk",
			"active-picture walk uses Bill's original walk (lane source stats unavailable)") :
			Released("source_stats_walk");
	}

	// ---- skeleton activation (modules/control/skeleton, modules/motion/estimation/global_model/link) ----
	// analysis_lane was asked for but the lane cannot run (yet): the reason says what it waits for
	// (resync_event=on for the one shared seal, frame_analysis_store=on for the source frames, ...).
	inline Decision SkeletonLane(const std::string& waiting)
	{
		return waiting.empty() ? Released("skeleton_lane") : Engaged("skeleton_lane", waiting);
	}
	// 70b G5: the GPU products of the lane (P10 grain split, P11 region stats, P12 light level). Each entry is Released
	// when it does not apply; the skeleton lists the engaged ones (Ctrl+I line, Ctrl+Alt+D, Config status).
	// No render device (pl_gpu) was handed to the module: the three products are not made, their readers compute their own.
	inline Decision SkeletonGpuDevice(bool missing)
	{
		return missing ? Engaged("skeleton_gpu_device", "GPU products: no render device (P10 grain split, P11 region stats and P12 light level are not made; their readers use their own computation)")
		               : Released("skeleton_gpu_device");
	}
	// Shadow mode runs the CPU lane only.
	inline Decision SkeletonGpuShadow(bool shadow)
	{
		return shadow ? Engaged("skeleton_gpu_shadow", "shadow: GPU products skipped (no GPU dispatcher, no GPU work)") : Released("skeleton_gpu_shadow");
	}
	// The GPU products' in-render (live) form needs the Entrance phase, which the hub does not offer yet.
	inline Decision SkeletonGpuLive(bool waiting)
	{
		return waiting ? Engaged("skeleton_gpu_live", "live: waits for the Entrance phase (M2 P4)") : Released("skeleton_gpu_live");
	}
	// skeleton_gpu_gap = after_render: the lane's GPU work runs before the frame is presented.
	inline Decision SkeletonGpuGapAhead(bool ahead)
	{
		return ahead ? Engaged("skeleton_gpu_gap", "GPU lane work runs ahead of the present") : Released("skeleton_gpu_gap");
	}
	// skeleton_gpu_gap = off (default) while the dispatcher exists: the GPU products have no lane work yet.
	inline Decision SkeletonGpuGapOff(bool off)
	{
		return off ? Engaged("skeleton_gpu_gap_off", "GPU lane work off (skeleton_gpu_gap = off): the GPU products are not made ahead")
		           : Released("skeleton_gpu_gap_off");
	}
	// The VRAM governor took the lane ring of GPU products away (tier): they are made in the render only.
	inline Decision SkeletonGpuShed(const std::string& products)
	{
		return products.empty() ? Released("skeleton_gpu_shed")
		                        : Engaged("skeleton_gpu_shed", "VRAM shed: " + products + " lost the lane ring (not enough free video memory); made in the render only");
	}
	// S-3a admission (core/AdmissionTable.h Result::consumerDowngrade; owner answer 2026-11-15 via lead 18, S3A-COMP): a consumer demands
	// TD products the latency mode does not make (competitive: no slot work; games with TD off: optional fill, games runs none), so it runs
	// without them. `note` is the admission's text; empty = no such consumer.
	inline Decision SkeletonAdmission(const std::string& note)
	{
		return note.empty() ? Released("skeleton_admission") : Engaged("skeleton_admission", note);
	}
	// W4-1 / AG-code (IC-2 R7, OD:612): the ONE OverloadArbiter stepped down optional fill, TD tier, or de-judder extras.
	inline Decision SkeletonOverload(bool engaged, const std::string& line)
	{
		return !engaged || line.empty() ? Released("skeleton_overload")
		                                : Engaged("skeleton_overload", line);
	}
	// The GPU products' private working memory (tap ring, grain-split working textures: not shed by the governor) does not
	// fit in the free video memory: the GPU products are not made at all (the consumers keep their own computation).
	inline Decision SkeletonGpuMemory(const std::string& why)
	{
		return why.empty() ? Released("skeleton_gpu_memory") : Engaged("skeleton_gpu_memory", why);
	}
	// A GPU dispatch failed (counted); `lastError` is the dispatcher's last reason.
	inline Decision SkeletonGpuFailed(uint64_t failures, const std::string& lastError)
	{
		return failures == 0 ? Released("skeleton_gpu_failed")
		                     : Engaged("skeleton_gpu_failed", "dispatch failed " + std::to_string(failures) + " time(s): " + (lastError.empty() ? std::string("no reason recorded") : lastError));
	}
	// P12's begin gate read a previous frame that is still Pending (a live fill recorded for the Entrance phase, which nothing runs
	// before G6) as "not made": P12(N) started without a previous frame and the one-pole smoothing restarted. Engaged from the
	// first such read; `count` is how many times it happened.
	inline Decision SkeletonGpuLightPending(uint64_t count)
	{
		return count == 0 ? Released("skeleton_gpu_light_pending")
		                  : Engaged("skeleton_gpu_light_pending", "light level: pending (G6 not wired): the previous P12 frame was read as not made " + std::to_string(count) + " time(s); the smoothing restarted");
	}
	// P10c (the chroma planes of the grain split) is not made until the source ring exists.
	inline Decision SkeletonGpuChroma(bool declined)
	{
		return declined ? Engaged("skeleton_gpu_chroma", "P10c declined: chroma needs the source ring (M2 P10)") : Released("skeleton_gpu_chroma");
	}
	// P10 D5 (refs/118): the lane tap read the CPU tap for some frames although lane_tap_source = auto asked for the GPU source
	// (cause counts in `note`, from Vpv::TapSource::Describe); released while every frame took the GPU source or none fell back.
	inline Decision SkeletonTapSource(const std::string& note)
	{
		return note.empty() ? Released("skeleton_tap_source") : Engaged("skeleton_tap_source", note);
	}
	// A record history (quality pattern, td trail summary) the measured source rate asked deeper than the slot counts allow; the note
	// is VpSkeleton::RecordHistoryCapNote (plain text with the cap and the rate where it starts). Never capped silently.
	inline Decision SkeletonHistoryCapped(const std::string& note)
	{
		return note.empty() ? Released("skeleton_history") : Engaged("skeleton_history", note);
	}
	// The record histories (quality pattern, td trail summary) are derived from the configured queue (render-ahead + lane lead +
	// look-ahead), but some of those values are not delivered to the skeleton yet: it sizes them at their floors. `unwired` names the
	// values (empty = all delivered, nothing to show).
	inline Decision SkeletonQueueNotWired(const std::string& unwired)
	{
		return unwired.empty() ? Released("skeleton_queue")
		                       : Engaged("skeleton_queue", "record history: queue not yet wired (" + unwired + "); floors in use");
	}
	// The lane lead the host's queue fed is lower than the lead the graph held at its best (owner decision 2026-11-07: lane lead = frames
	// actually queued ahead of output, measured live). `lead` is the lead in use, `peak` the highest since the lane was built, `reduced`
	// names the look-ahead products that lost their lead (empty: none in this graph), `events` counts the falls so far. Engaged while the
	// lead is below its peak; released (automatically) when the queue recovers. Never log-only.
	inline Decision SkeletonQueueStarve(unsigned lead, unsigned peak, const std::string& reduced, uint64_t events)
	{
		if (!(lead < peak))
			return Released("skeleton_queue_starve");
		return Engaged("skeleton_queue_starve", "queue starve: lane lead " + std::to_string(lead) + " (was " + std::to_string(peak) + "), " +
			std::to_string(events) + " fall(s); look-ahead products reduced: " + (reduced.empty() ? std::string("none in this graph") : reduced));
	}
	// The render-ahead depth and/or lane lead the queue fed do not fit the ring slots (render-ahead + lane lead + the record history must
	// fit the 255-slot rings; Products.h kRingHeadroomFrames): the lane uses the capped values. `note` says which ("lane lead capped at 21
	// (queue holds 255; ring slot budget)"); empty = no cap bites.
	inline Decision SkeletonLaneLeadCapped(const std::string& note)
	{
		return note.empty() ? Released("skeleton_lane_lead") : Engaged("skeleton_lane_lead", note);
	}
	// S5 regulator input. The hub delivers no presentation facts and no measured render-only span yet: the module can only observe
	// Begin..AfterRender (which includes lock waits and pacing sleeps), so it records the derived slack and shows it but does NOT feed
	// the regulator with it (nothing is shed on that number). The regulator acts only on a span the host measured
	// (SkeletonModule::NoteRenderOnlyMs). Engaged while observing.
	// B4 S2: `noted` host-measured spans recorded under the observe gate (not fed) are shown with the last one.
	inline Decision SkeletonRegulatorInput(bool derived, uint64_t noted = 0, double lastNotedMs = 0.0)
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
	// MV7: a module that holds video memory is active but declared none of it to the VRAM governor (VramUsers.h), so its memory is
	// invisible to the budget and the lane products may be granted memory it already holds. `names` lists the modules (empty = none).
	inline Decision SkeletonVramUsers(const std::string& names)
	{
		return names.empty() ? Released("skeleton_vram_users")
		                     : Engaged("skeleton_vram_users", "VRAM not declared to the governor: " + names + " (its memory is not in the budget)");
	}
	// SK-W stage D: the graph holds P2m / P3 for an external consumer (the camera link) but this renderer has no vector engine to publish
	// them from: their slots stay empty and every reader falls back to its own form. Engaged only while that is so.
	inline Decision SkeletonEngineFeed(bool noEngine)
	{
		return noEngine ? Engaged("skeleton_engine_feed", "no vector engine for this renderer: the pair and field slots (P2m, P3) are not published; their readers fall back")
		                : Released("skeleton_engine_feed");
	}
	// U7-accuracy (owner ruling Q5): vector pairs are refused at CONFIRMED scene cuts through the scene seam, which reads the one
	// registered frame-analysis store. `why` says why that veto cannot work here ("frame-analysis store off", "more than one renderer
	// (the seam carries no renderer key)"); empty = the veto is on. Engaged while off: pairs across a cut are then refused only by the
	// motion facade's own continuity rules.
	inline Decision SkeletonSceneVeto(const std::string& why)
	{
		return why.empty() ? Released("skeleton_scene_veto")
		                   : Engaged("skeleton_scene_veto", "vector cut veto off: " + why + "; vector pairs across a scene cut are not refused by the scene");
	}
	// U7 v2: frames whose P4 record has no 32 x 18 cell grid (a plane under 32 x 18) are judged by the v1 pair law (ClassifyEvents) instead
	// of the sequence law. Engaged once any verdict took that fallback (counted on "Skeleton scene:").
	inline Decision SkeletonSceneNoGrid(uint64_t verdicts)
	{
		return verdicts == 0 ? Released("skeleton_scene_no_grid")
		                     : Engaged("skeleton_scene_no_grid", "scene cut law: " + std::to_string(verdicts) +
		                           " verdict(s) without the 32 x 18 cell grid (picture plane too small) used the v1 pair law");
	}
	// MV7 standing gap: these users hold video memory and do not declare it to the governor (core/VramUsers.h KnownUndeclaredVramUsers), so the
	// budget does not see their memory. Engaged while the lane runs, until each module declares.
	inline Decision SkeletonVramKnown(const std::string& names)
	{
		return names.empty() ? Released("skeleton_vram_known")
		                     : Engaged("skeleton_vram_known", "VRAM not yet declared to the governor (known gaps): " + names + "; the budget does not count their memory");
	}
	// A lead read of an ordered-chain product is in THIS graph (WARNING level: nothing is rejected). The reader cannot be sealed ahead,
	// so it live-fills its reduced form; the note is Graph::leadChainWarning ("<reader> -> <chain> (lead N): lead read of an ordered chain:
	// reader live-fills its reduced form"). Engaged only while such a read is in the graph (none in the catalog since 15d J5: coding_evidence
	// is no longer a chain).
	inline Decision SkeletonLeadChain(const std::string& note)
	{
		return note.empty() ? Released("skeleton_lead_chain") : Engaged("skeleton_lead_chain", note);
	}
	// B3 X1: lagged-seal products run at seal lag 0 in this mode (competitive low latency, no lane lead): sealed at N only.
	inline Decision AnalysisSealLagZero(const std::vector<std::string>& products)
	{
		if (products.empty())
			return Released("analysis_seal_lag_zero");
		return Engaged("analysis_seal_lag_zero", JoinNames(products) +
			" run at seal lag 0 in this mode (competitive low latency or no lane lead): sealed on time or absent, no final seal");
	}
	// A [vpv.skeleton] key that could not be read (kept at its default).
	inline Decision SkeletonKeys(const std::string& problems)
	{
		return problems.empty() ? Released("skeleton_settings") : Engaged("skeleton_settings", problems);
	}
	// camera_link = report was asked for but the camera link cannot report (no store, no seal, ...).
	inline Decision CameraLinkReport(const std::string& problem)
	{
		return problem.empty() ? Released("camera_link") : Engaged("camera_link", problem);
	}

	// ---- product graph (core/ProductCatalog.h) ----------------------------------------------------
	// Every consumer of a shared product states what it does when the product is missing, stale, shed or its unit
	// version differs from the one the reader expects. These are the ids the catalog rows name; the GUI's one-time
	// notice keys on them like any other entry. `text` says what runs instead.
	struct ProductEntry
	{
		const char* id;
		const char* text;
	};
	inline const ProductEntry* ProductEntries(size_t* count)
	{
		static const ProductEntry kEntries[] = {
			{ "product.unit_version", "a shared product was made by another unit version: the reader runs its own reduced form" },
			{ "product.detail_pulse", "detail pulse measures its own bands and tiles (shared split / block statistics unavailable)" },
			{ "product.texture_restore", "texture restore measures its own bands and noise (shared split / block statistics unavailable)" },
			{ "product.debander", "debander uses its own half split and tensor (shared split / block statistics unavailable)" },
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
			// Temporal-detail engine (doc 72; repair/temporal_detail/products; the engine itself is built in reset 2). The consumers of its
			// products (adaptive scaling, dither need, sigma-delta, chroma upscale, debander) keep their OWN entries above for the classical
			// form; this one is the engine's own: its products are not produced, so repairs run their classical forms.
			{ "product.td_engine", "temporal-detail engine products are not produced: repairs run their classical forms (engine reserved, not built)" },
			// Source geometry (P14g, doc 78; input/source_analysis/identity/SourceGeometryProduct.h): the held-state record is absent, stale or of
			// another unit version, so every reader keeps the delivered raster / its classical form (the grid-free evidence of the frame pattern,
			// the delivered coded raster of temporal detail, today's scaler and chroma behaviour).
			// Frame pattern (P15 / P15c, quality_pattern; input/source_analysis/identity/quality_pattern/QualityPatternView.h): no producer is
			// registered yet (declaration only), so every reader shows "frame pattern: not produced"; no behaviour reads the role.
			{ "product.quality_pattern", "frame pattern record unavailable, stale or of another unit version: temporal detail and dither need show it as not produced and use their classical forms" },
			{ "product.source_geometry", "source geometry record unavailable, stale or of another unit version: readers use the delivered raster and their classical forms" },
			// ECV composed vectors (motion/estimation/composed): not produced or short of the asked offsets: the grain level and the neighbour warp use their single-frame / causal forms.
			{ "product.composed_vectors", "composed vectors unavailable or short of the asked frames: readers use their single-frame forms (grain level) or their causal substitute (neighbour warp)" },
			// Band memo (P30, repair/grain_split/BandMemoFill.h; C8 slice 8): the low band of a key could not be computed (no float format, allocation
			// failure, or the fill declined), so the reader that asked takes its existing feature-off path for that frame.
			{ "product.band_memo_unavailable", "grain band memo (low band) could not be computed: the readers that asked (interpolator, debander, detail pulse, texture restore, temporal detail) run their feature-off forms for the frame" },
			// Room light (CF-1 FIX1 SHOULD 6; colour/appearance/RoomLight.h): the held record is absent or the sensor is lost, so the appearance
			// stage holds, then decays toward a dark room, and says so on its status line.
			{ "product.room_light", "room light record unavailable or sensor lost: the appearance stage holds the last value, then assumes a dark room, shown on its status line" },
			// Focus map (P17, job #1 L-FOCUS; input/source_analysis/focus_map): the per-region defocus / focus-change record could not be made for
			// this frame (an input product was unavailable): readers act as without a focus map (temporal detail keeps its classical form).
			{ "product.focus_map", "focus map unavailable for this frame (an input product was not served): readers act as without a focus map" },
		};
		if (count) *count = sizeof(kEntries) / sizeof(kEntries[0]);
		return kEntries;
	}
	inline const ProductEntry* FindProductEntry(const char* id)
	{
		size_t n = 0;
		const ProductEntry* e = ProductEntries(&n);
		for (size_t i = 0; i < n; ++i)
			if (std::string(e[i].id) == id)
				return &e[i];
		return nullptr;
	}
	// ---- input.capture: the capture extension's renderer binding (M2 P10) ------------------------
	// The renderer could not register with the capture extension (its host slot table is full): the capture routes
	// (capture_path gpu, native_rgb_ingest, dv_tunnel_gpu_unpack, early upload) are off for that renderer and the
	// CPU formatters and the render upload run instead.
	inline Decision CaptureUnbound(bool unbound)
	{
		if (!unbound)
			return Released("capture extension");
		return Engaged("capture extension", "capture routes off for this renderer (no extension slot): the CPU formatters "
			"and the render upload");
	}

	// P10g C8 repeated-frame gate (grain separation, S-3a-GS names): Engaged when grain_sep_repeat_gate = off, or when the gate had
	// neighbours to judge but no signal (none of them could be judged). Then paused / duplicated frames are NOT removed from B's set
	// and their own grain can be averaged into the clean picture. Released otherwise. `offered` = neighbours offered to the gate.
	inline Decision GrainSepRepeatGateOff(bool keyOff, int offered, int judged)
	{
		if (keyOff)
			return Engaged("grain_sep.repeat_gate_off", "grain separation: repeated-frame gate is off (grain_sep_repeat_gate = off); paused or duplicated frames are not removed from the neighbour window");
		if (offered > 0 && judged <= 0)
			return Engaged("grain_sep.repeat_gate_off", "grain separation: repeated-frame gate has no signal (no neighbour could be judged); paused or duplicated frames are not removed from the neighbour window");
		return Released("grain_sep.repeat_gate_off");
	}

	// P10g C8 status text for Config status and Ctrl+I (NOT a registry entry: the registry announces every entry once, and this is the
	// DEFAULT state while no producer repeat fact exists). Empty when the gate is off (its entry covers that), nothing was offered, or the
	// producer facts decided every neighbour; otherwise "repeat facts unavailable: block test" with the number of repeats it dropped.
	// The block test is primary (OD:744) and now also runs for Distinct neighbours, so NeighbourResult::blockTestRuns no longer means
	// "facts unavailable": the S-3a-GS caller (102b C8-VISIBILITY-TO-S3A-GS) must pass the runs for neighbours WITHOUT a bit fact.
	inline std::string GrainSepRepeatStatus(bool keyOff, int offered, int blockTestRuns, int droppedByBlockTest)
	{
		if (keyOff || offered <= 0 || blockTestRuns <= 0)
			return std::string();
		return "grain separation: repeat facts unavailable: block test (" + std::to_string(droppedByBlockTest) + " repeated neighbour frame(s) dropped)";
	}

	// C8-PROD Ctrl+Alt+D line: which detector dropped the repeats and what each dropped. The block test is the PRIMARY detector (owner
	// OD:744): it runs for every offered neighbour the capture bit does not name a Repeat (a Distinct bit never vetoes it); the bit only
	// adds drops. source: block test = the block test judged every offered neighbour (no bit named a Repeat), block test + capture bit =
	// the bit named some repeats and the block test judged the rest, capture bit = the bit named every offered neighbour a Repeat.
	inline std::string GrainSepRepeatDiagLine(bool keyOff, int offered, int droppedByFacts, int droppedByBlockTest, int blockTestRuns)
	{
		if (keyOff) return "grain separation repeat gate: off";
		const char* source = offered <= 0 ? "no neighbours" : blockTestRuns <= 0 ? "capture bit" : droppedByFacts <= 0 ? "block test" : "block test + capture bit";
		return std::string("grain separation repeat gate: source ") + source + ", droppedByFacts " + std::to_string(droppedByFacts) +
			", droppedByBlockTest " + std::to_string(droppedByBlockTest) + ", blockTestRuns " + std::to_string(blockTestRuns);
	}

	inline Decision ProductFallback(const char* id, const std::string& why)
	{
		const ProductEntry* e = FindProductEntry(id);
		return Engaged(id, (e ? std::string(e->text) : std::string("reduced form")) + ": " + why);
	}
	// CF1-G7b residual (gate G1 MUST-5): on a frame where appearance does not act, ambient_adapt is given back to the
	// render black and the SDR lift, but the host's LED intent evaluation is gated on the SAVED ambient_adapt (off while
	// appearance is configured), so the LED shadow cap's ambient term is not refreshed. Listed while that lasts.
	inline Decision AmbientAdaptLedShadowCapSaved(bool stale) { return stale ? Engaged("room-light: LED shadow cap", "room-light: LED shadow cap uses saved ambient_adapt (off) while ambient_adapt is given back") : Released("room-light: LED shadow cap"); }
	// U10 C1: pair-global estimation failed; motion estimation aborts for this frame (visible, never log-only).
	inline Decision PairGlobalUnavailable(bool unavailable, const std::string& detail = std::string()) { return unavailable ? Engaged("motion.pair_global_unavailable", "pair global unavailable" + (detail.empty() ? std::string() : ": " + detail) + "; motion estimation aborted for this frame") : Released("motion.pair_global_unavailable"); }
	// Z3 (N#5): motion ahead field ring degraded (ahead pairs overwritten or abandoned before publish).
	inline Decision MotionFieldAhead(bool degraded, const std::string& reason = std::string()) {
		return degraded ? Engaged("motion_field_ahead", reason.empty() ? std::string("ahead field ring degraded") : reason) : Released("motion_field_ahead"); }
	// CF-DV P5 (colour.dm_pre): post-decode I-only DV debander requested (dv_post_decode_deband = auto) but cannot act.
	inline Decision DvPostDecodeDeband(bool engaged, const std::string& reason = std::string()) { return engaged ? Engaged("DV deband", reason.empty() ? std::string("off (fallback)") : reason) : Released("DV deband"); }
}
