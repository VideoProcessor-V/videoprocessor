// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <ConfigFile.h>
#include <ConfigSchema.h>
#include <DisplayRuleExpression.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

// Configuration for the LED drive module (brief Stage 7,
// docs/VP-led-drive-module.md and docs/VP-led-drive-answers-1.md).
// [projector.<name>] configures the transport, [led_drive.<name>] the
// controller. Plain application sections: only the "default" name is used.
namespace LedDrive
{
	constexpr const char* PROJECTOR_SECTION = "projector.default";
	constexpr const char* LED_DRIVE_SECTION = "led_drive.default";
	// "Dynamic Drive" (owner 2026-10-17) is the feature's name; [led_drive*]
	// stays the section VP has always read and the Config app writes for a
	// fresh file. [dynamic_drive] / [dynamic_drive.<name>] is accepted as an
	// alias wherever sections are recognised. Precedence: when a file holds
	// both spellings of one section, [led_drive.<name>] is used and the
	// [dynamic_drive.<name>] copy is ignored (logged by the renderer, see
	// LedDriveAliasConflict); both are still validated strictly.
	constexpr const char* DYNAMIC_DRIVE_SECTION = "dynamic_drive.default";

	inline bool IsLedDriveSection(const std::string& section)
	{
		return section == "led_drive" || section.rfind("led_drive.", 0) == 0 ||
			section == "dynamic_drive" || section.rfind("dynamic_drive.", 0) == 0;
	}

	inline bool IsProjectorSection(const std::string& section)
	{
		return section == "projector" || section.rfind("projector.", 0) == 0;
	}

	inline bool OwnsSection(const std::string& section)
	{
		return IsProjectorSection(section) || IsLedDriveSection(section);
	}

	// The other spelling of an [led_drive*] / [dynamic_drive*] name (normalised,
	// lower case); "" for any other section.
	std::string LedDriveSectionAlias(const std::string& section);

	// The section that holds an [led_drive.<name>]'s settings in `config`:
	// [led_drive.<name>] when present (it wins over the alias), otherwise
	// [dynamic_drive.<name>] when present, otherwise [led_drive.<name>].
	std::string ResolveLedDriveSection(const ConfigFile& config,
		const std::string& section = LED_DRIVE_SECTION);
	std::string ResolveProjectorSection(const ConfigFile& config,
		const std::string& section = PROJECTOR_SECTION);

	// A warning when a file holds both spellings of a section ("" when not):
	// the [dynamic_drive*] copy is ignored.
	std::string LedDriveAliasConflict(const ConfigFile& config);

	// "distance threshold : step", evaluated from the largest threshold down.
	struct StepTable
	{
		std::vector<std::pair<int, int>> rows;

		int StepFor(int distance) const
		{
			for (const auto& row : rows)
				if (distance >= row.first) return row.second;
			return 0;
		}
	};

	struct CurvePoint
	{
		double apl = 0.0;
		double level = 0.0;
	};

	// PictureOnly (delta 12): the statistics and the picture-side terms
	// (shadow lift, boost toe) as in compensate, the compensation gain exactly
	// 1, and the RS-232 port never opened (owner 2026-10-13: the port stays
	// free). Like log_only it runs on the
	// dry-run driver; leaving compensate for it rebuilds the module, whose
	// exit restores full light before the port is released.
	// The Python script source (mode: listen, command_source: python) was
	// removed (owner 2026-10-15): it was only ever a validator of VP's copy,
	// which now matches it (tools\led_script_sim.py, LedScriptCorrelationTests).
	// Older files naming it run mode: script.
	enum class Mode { Compensate, Script, LogOnly, PictureOnly };

	enum class Terminator { Auto, Cr, LiteralCr, Script };

	struct ProjectorConfig
	{
		std::string protocol = "none";
		std::string port = "COM1";
		int baud = 19200;
		// -1 = query the projector (?N / ?M).
		int lightMin = -1;
		int lightMax = -1;
		int ackTimeoutMs = 300;
		// Never two commands closer than this. Barco documents at least 500 ms;
		// the old script ran 200 ms gaps for years without a lost command.
		int minCommandGapMs = 200;
		// Largest LPW1 drop in one command, so the black floor never falls in
		// big steps (later commands continue the ramp); 0 = no limit.
		int maxLevelsPerCommand = 12;
		// Optional pause after every burstCommands commands (Barco: 5 s after
		// 20); 0 = no pause.
		int burstCommands = 0;
		int burstPauseMs = 5000;
		// Off: send only, never wait for or ask the projector anything (the
		// old script's way). On: wait for each reply, query range and state.
		bool readBack = false;
		bool echo = true;
		Terminator terminator = Terminator::Auto;
		// Command transmission plus projector response, as pure dead time: the
		// LED is modelled as reaching a commanded level this long after the
		// command (whole output frames). Measured once with a camera.
		int ledLatencyMs = 80;
		// After the dead time, the LED's light settles towards the new level
		// as a first-order lag with this time constant (63% after
		// led_settle_ms; control policy 6, 7c-1). 0 = dead time only (the
		// model before 7c-1). Fast-biased until measured: the gain divides by
		// the modelled light, so a model faster than the real LED errs dark.
		int ledSettleMs = 300;
		// The same for CNTR: the projector's contrast changes this long after
		// the command. mode: script's smoothing times VP's gain with it, and
		// mode: compensate models CNTR with it (7c-1).
		int cntrLatencyMs = 80;
		int cntrSettleMs = 0;
		// The highest CNTR that still adds light (light-meter step, control
		// policy 6): the most mode: compensate's CNTR assist may use.
		int cntrMaxUsable = 74;
		// The CNTR at which code 235 reaches the DMD's maximum at full LED.
		// 59 until the fixed-LED white sweep measures it (owner correction:
		// the script's crush above about 60; the equal-white light-meter table
		// does not establish the clip point). Above it more CNTR adds no
		// highlight light: the highlight floor and the assist (when the scene
		// has highlights) stop there, and the fade-up's ceiling shrinks.
		// -1 = cntr_max_usable.
		int dmdClipCntr = 59;
		// lpw : relative flux, ascending lpw; empty = flux proportional to lpw.
		std::vector<std::pair<double, double>> fluxTable;
	};

	// Experimental deeper fade to black with the projector's custom LED dim
	// (LDMM 1 + LDCR / LDCG / LDCB): off, all three colours at once, or the
	// colours taking turns in small steps.
	enum class FtbCustomDim { Off, Together, Turns };

	struct LedDriveConfig
	{
		bool enabled = false;
		Mode mode = Mode::LogOnly;
		// mode: script only; mode: compensate runs per output frame.
		int tickMs = 400;
		// Lowest LED level when the look-ahead covers the LED's response time
		// (led_floor), and when it does not (led_floor_reactive: reactive
		// mode cannot see a bright scene coming, so it stays higher; the
		// higher of the two applies).
		int ledFloor = 100;
		int ledFloorReactive = 100;
		int ledFloorBlack = 60;
		int ledCeiling = 255;
		std::vector<CurvePoint> curve = {
			{ 0, 100 }, { 20, 100 }, { 40, 200 }, { 70, 230 }, { 100, 255 }, { 255, 255 } };
		StepTable stepsUpDark{ { { 100, 7 }, { 50, 5 }, { 25, 4 }, { 10, 1 }, { 0, 1 } } };
		StepTable stepsUpBright{ { { 100, 7 }, { 50, 4 }, { 25, 2 }, { 10, 1 }, { 0, 1 } } };
		int stepsUpSplitApl = 40;
		StepTable stepsDown{ { { 100, 5 }, { 50, 3 }, { 25, 2 }, { 10, 1 }, { 0, 1 } } };
		// R, G, B. The script's effective weights (BGR2GRAY on an RGB array).
		double aplWeights[3] = { 0.114, 0.587, 0.299 };
		double highlightPercentile = 99.5;
		int highlightPersistMs = 250;
		// The window for the sustained APL that mode: compensate aims the LED
		// at (flash rejection); a cut uses the new scene's APL at once.
		int aplPersistMs = 100;
		double highlightToleranceStops = 0.33;
		double knee = 0.08;
		int antiPumpBand = 3;
		// mode: script's highlightdetect (the script used max >= 215).
		int scriptHighlightCode = 215;
		// Fix under test (owner 2026-10-15): script_pacing: script - the
		// internal script copy keeps the script's own rhythm instead of a
		// tick_ms loop: each loop takes script_measure_ms (the script's
		// screenshot) before it acts, each command costs script_echo_ms (its
		// cmd echo; an LPW1 two, the second to its console), its sleeps as
		// modelled, and the next loop starts at once (the script has no loop
		// floor). The correlation harness (LedScriptCorrelationTests) measures
		// it against the real script. Default (owner 2026-10-15); tick = the
		// tick_ms loop.
		bool scriptPacing = true;
		int scriptMeasureMs = 150;
		int scriptEchoMs = 30;
		// script_lookahead (owner 2026-10-17, default on): the internal script
		// copy decides from the queued frame that will be on screen when its
		// command lands (now + its send time + led_latency_ms; a rise from the
		// frame where it will have settled, + led_settle_ms), with the
		// script's own bands, steps, CNTR logic and rhythm. A cut to a brighter
		// scene seen in the queue gets the scene's targets landing on its first
		// frame; black before it allows a pre-lift up to black_prelift_max
		// (preposition_black_only's black). With the look-ahead covering
		// led_latency_ms + led_settle_ms the lowest level is led_floor (the
		// script's bottom band continues its curve down to it), else
		// led_floor_reactive. A queue short of the landing frame: its last
		// frame (the nearest there is; a cut in it still jumps, at once). No
		// queued frames (Low Latency): the frame on screen, as before. Off: the
		// script's decisions on the frame on screen and led_floor, exactly as
		// before.
		bool scriptLookahead = true;
		// mode: compensate ramps: levels per second, and no movement while
		// |target - current| <= deadband. early_ramp lets the ramp start ahead
		// of a cut the lookahead has seen.
		double rateUp = 400.0;
		double rateDown = 120.0;
		int deadband = 3;
		// Rate law (control policy 3.2, 7c-1): a ramp runs at
		// clamp(rate_gain x |distance|, rate_min, rate_max) levels per second,
		// fast while far from its target and settling as it arrives.
		// rate_gain 0 = the fixed rate_up / rate_down (before 7c-1);
		// rate_max 0 = rate_up / rate_down.
		// Defaults match the script's step tables (planner's 7c-1 answer 2;
		// one step per 400 ms tick): up 17.5 levels/s at distance >= 100
		// (7 per tick), 12.5 at 50, ~6 at 25, 2.5 near the target; down 12.5
		// at >= 100 (5 per tick), 7.5 at 50, 2.5 near the target.
		// rate_preset: compensated is the faster set to try by eye once
		// compensation is on (RatePreset).
		double rateGainUp = 0.25;
		double rateGainDown = 0.15;
		double rateMinUp = 2.5;
		double rateMinDown = 2.5;
		double rateMaxUp = 17.5;
		double rateMaxDown = 12.5;
		// CNTR assist (control policy 2, 3.1, 3.2; 7c-1): CNTR moves paired
		// with the LED for the part of the compensation VP's gain cannot do
		// without compressing highlights beyond highlight_tolerance_stops.
		// Off = no CNTR (a feature switch; the regression recipe for the
		// previous compensate is cntr_assist off, led_settle_ms 0 and
		// rate_gain_up/down 0). software_first off: CNTR takes the
		// compensation first and VP's gain only the remainder.
		bool cntrAssist = true;
		bool softwareFirst = true;
		// Delta 8 R2: where the Stage 8 grain map exists, grainy blocks enter
		// the highlight percentile as the mean of the 3x3 blocks around them
		// (grain averages out, a real highlight survives). APL and the block
		// maximum (script mode) unchanged. Off = the plain statistics.
		bool highlightGrainSuppress = true;
		// Fix under test (audit 2026-10-16): the look-ahead's correction ratio
		// is smoothed by the time since its last update (it updates once per
		// new source frame). Off = the earlier weight, one output frame period
		// per update (slower to converge when source frames repeat).
		bool correctionWeightByTime = true;
		// audit 2026-10-16: led_idle_restore_s - after this many seconds with
		// no video frame (pause, stop), the LED goes back to led_ceiling and
		// CNTR to 50 (and LDMM 0 when the custom dim is configured or engaged),
		// and internal_script stops acting on the last frame's statistics until
		// frames return. 0 = off (the projector stays where it was, as before).
		int idleRestoreS = 10;
		// The LED core (owner 2026-10-14): one place that holds the port,
		// sends and logs, fed by a selectable command source -
		// command_source: internal_script (VP's copy of the script's rules),
		// compensate (VP's own controller), none (no LED commands); python
		// (retired 2026-10-15) runs internal_script. It sets `mode` (which older configurations still
		// name directly). Two switches on the core:
		// adaptive_gamma (default off with command_source; older `mode`
		// configurations keep it on): VP's picture adapts to the LED - the
		// gain across each step (script smoothing for the script sources, the
		// compensation gain for compensate) and the ANSI shadow lift (its
		// strength still shadow_lift_ansi). lookahead (default on): compensate's
		// queued-frame look-ahead; off = reactive. The script copy has its own
		// switch, script_lookahead. Both look through every frame the active
		// queue profile has queued (owner 2026-10-17: queue = look-ahead; Low
		// Latency queues nothing, so it is reactive), capped by led_lookahead_ms.
		std::string commandSource;
		int adaptiveGammaSetting = -1;   // adaptive_gamma as read: -1 not named
		bool modeNamed = false;          // the file names `mode` (an older file)
		bool adaptiveGamma = true;
		bool lookahead = true;
		// The file named the retired Python source (command_source: python or
		// mode: listen): it runs internal_script, logged once.
		bool pythonSourceRetired = false;
		// The highest CNTR the assist may use. 7c-1 capped it at 62 until the
		// bright-cut dump existed; 7c-2 lifts it (planner's 7c-1 answer 3):
		// 100 = no cap beyond cntr_max_usable. The lower of the two applies.
		int cntrAssistMax = 100;
		// Bright cut (control policy 3.3, 7c-2): CNTR dumps to cutCntrLevel on the cut (default dmd_clip_cntr, 59; see below)
		// (partially only when a full dump would start the fade-up below
		// max_cut_dip); off = CNTR held through the cut, descending paired.
		bool cutCntrDump = true;
		// The fade-up after a bright cut follows the rate law in displayed
		// light under the LED's climb: VP's gain = min(the new scene's
		// headroom, ramp / (LED x CNTR light)). Off = full compensation at
		// once, the knee containing the rest (before 7c-2).
		bool shapedRecovery = true;
		// The darkest start of a fade-up after a bright cut the owner accepts
		// (policy 4): sets a scene floor, the higher of it and led_floor
		// applies. 0 = no floor from it.
		double maxCutDip = 0.5;
		// A partial dump's residual CNTR descends paired, biased this much to
		// the bright side (VP's gain trims the excess).
		double recoveryBiasPct = 3.0;
		// Owner correction (2026-10-11): on a bright cut CNTR goes to this
		// level, never to 50 because of the cut (VP's gain cannot add
		// absolute light; only CNTR's headroom can while the LED is low). -1 =
		// dmd_clip_cntr (59: where the script's highlight dump ends).
		int cutCntrLevel = -1;
		// Exit from black (7c-3; policy 3.5 and the owner's black-frames
		// note): while the picture is black or very dark and the look-ahead
		// shows a bright scene, the LED goes at once to at most this level
		// (the black given up for a shorter fade-up), CNTR to cut_cntr_level.
		// 60 = no pre-lift; 255 = no cap and no pre-positioning (before 7c-3).
		int blackPreliftMax = 120;
		// Fix under test (compensate review 2026-10-17, "Before deploy" 2):
		// preposition_black_only - the exit-from-black CNTR hold and the LED
		// pre-lift apply only while the frame the LED lands on is truly black
		// (IsTrueBlack: APL < 17 and highlight < 20, the custom dim's black),
		// so a visible fade-in never carries CNTR at cut_cntr_level and its
		// release step. Off = while black or very dark (APL < 20), as before.
		// Note: black_prelift_max has an effect only when the look-ahead
		// reaches further than one command gap plus led_latency_ms (the cut's
		// own jump replaces the pre-lift before it is sent otherwise).
		bool prepositionBlackOnly = true;
		// Fix under test (review 2026-10-17, "Before deploy" 3):
		// led_landing_ms - each LPW1 / CNTR lands led_latency_ms /
		// cntr_latency_ms after the moment the driver wrote it (the driver's
		// timestamp, mapped onto the frame clock), at the nearest frame. Off =
		// the send is credited to the frame during which it was written and
		// lands the latency (in whole frames) later, as before.
		bool ledLandingMs = true;
		// Experimental (review 2026-10-17, "Before deploy" 4), default off:
		// cut_lead: window - a bright cut seen in the look-ahead window gets
		// its LED jump as soon as it enters the window (not at the command
		// latency ahead of it); until the cut the LED holds there and CNTR
		// does not rise (port reserve for the cut's own commands; CNTR may
		// still descend: never above need). The exit-from-black pre-lift keeps
		// its cap. off = as before.
		bool cutLeadWindow = false;
		// LED look-ahead cap in time (review 2026-10-17; time-based, owner rule):
		// 0 = every frame queued under the active queue profile (owner
		// 2026-10-17: queue = look-ahead, independent of
		// active_picture_lookahead_frames). Above 0 the LED looks at most this
		// far ahead, in source frames at the measured rate (never past what is
		// queued). LedDriveModule::WantedLookaheadFrames() asks the renderer's
		// walk for that depth; the frames beyond the active picture's own
		// look-ahead feed the LED only.
		int ledLookaheadMs = 0;
		// Restore switch (bug hunt 2026-10-17, default on): led_wtw_passthrough -
		// under a boost (gain > 1) whiter-than-white keeps its own value in the
		// LED compensation shader. Off = rolled under white with the boosted
		// picture, as before.
		bool wtwPassthrough = true;
		// Restore switch (bug hunt 2 2026-10-17, default on): led_btb_passthrough -
		// below black leaves the LED compensation shader exactly as it came in
		// (no boost, lift or gain; both gain domains), so the gain no longer
		// pushes BTB past the encode floor. Off = boosted and gained with the
		// picture (sign-preserving), as before.
		bool btbPassthrough = true;
		// Restore switch (bug hunt 2 2026-10-17, owner decision, default on):
		// led_peak_full_coverage - the peak (mode: script's highlight test) is
		// the largest area mean over boxes tiling the whole measured picture,
		// each the share of the screen of the script's 854x480 INTER_AREA
		// downscale, so every pixel counts. Off = the brightest 3x3 sample
		// block of the sparse grid, as before.
		bool peakFullCoverage = true;
		// Restore switch (bug hunt 2 2026-10-17, owner decision, default on):
		// led_picture_only - the renderer's detected subtitle box (and a moved
		// subtitle's place) is left out of every LED statistic (peak, APL,
		// histogram, cut cells). Unmasked while nothing is detected. Off =
		// subtitles inside the picture count, as before.
		bool pictureOnly = true;
		// Restore switch (bug hunt 2026-10-17, default on): script_resend_failed_writes
		// - internal_script re-sends a failed LPW1 / CNTR write at the next tick
		// (only a command that tick does not send itself). Off = the pure script
		// stream: a failed write is not repeated.
		bool scriptResendFailedWrites = true;
		// Post-merge audit 2026-10-17 (owner rule: CNTR above need is a defect):
		// cntr_pair_predict - compensate's CNTR pairs against the LED where it will be
		// when the CNTR lands (cntr_latency_ms ahead: the LPW1s in flight and the
		// settle), not the LED now, so CNTR is never above the need when it lands
		// (an LED rising from a dark scene). cntr-cut fix 2026-10-18, same switch: during a
		// bright cut's fade-up the software share it credits is at most the fade-up's gain
		// ceiling (VP's gain cannot go higher then), and CNTR never rises (its ceiling follows
		// each descent), so CNTR no longer drops to 50 on the previous scene's highlight and
		// rises again. Off = paired against the LED now with vpHeadroom and the dump point
		// only, as before.
		bool cntrPairPredict = true;
		// The fade-up's displayed-light ramp for the shortfall LED x CNTR x
		// gain cannot yet reach: fast, bounded by the modelled light (the
		// paired LED / CNTR move itself keeps the script-matched rates).
		double recoveryRateGain = 4.0;
		double recoveryRateMin = 20.0;
		double recoveryRateMax = 400.0;
		bool earlyRamp = true;
		// A cut the look-ahead has seen: one jump to the new scene's level,
		// timed to land on the cut frame (both directions; the cut hides it).
		bool cutJump = true;
		// A dark-to-bright cut it has not seen: straight up in one command,
		// like the old script's contrast dump, instead of ramping.
		bool brightCutDump = true;
		// mode: script (step 7b) sends the script's LPW1 and CNTR exactly. On:
		// VP's gain also bridges each whole CNTR step (never brighter than the
		// projector's own value), so contrast changes look continuous.
		bool scriptSmoothing = false;
		// The projector's light exponent on the final (boosted) code: the
		// light-meter fit, 2.41 on the reference projector (delta 4). Used once, at the end,
		// for the gain in linear light and the highlight-linear calculation.
		double compensationEotf = 2.41;
		// "Encode as if for this display gamma" on VP's output gamma: the old
		// output_gamma 2.4 lift on VP's 2.2 output, applied by the module
		// whether or not it drives the LED. 0 = off. Its exponent is
		// output gamma / gamma_boost (BoostExponent), independent of
		// compensation_eotf (delta 4).
		double gammaBoost = 0.0;
		// Delta 11 (docs/VP-delta-11-shadow-boost.md): the boost's toe (below
		// gamma_boost_knee of the encoded range the boost blends into the
		// identity over gamma_boost_knee_width; 0 = the global boost), and the
		// ANSI branch: a scene-adaptive lift of the darks, shadow_lift_ansi x
		// the veil estimate (the highlight level x area through the ramp
		// shadow_lift_ansi_ramp_lo..hi, slewed, reset on a cut). 0 = off.
		double gammaBoostKnee = 0.0;
		double gammaBoostKneeWidth = 0.05;
		double shadowLiftAnsi = 0.0;
		double shadowLiftAnsiRampLo = 0.01;
		double shadowLiftAnsiRampHi = 0.10;
		double shadowLiftAnsiRate = 1.0;   // the veil's slew, per second (a cut resets at once)
		// mode: compensate's highlight policy: below highlight_area_small the
		// knee absorbs sustained highlights, above highlight_area_large the
		// global gain makes room; blended in between. Protection relaxes over
		// highlight_release_ms (it engages over highlight_persist_ms).
		double highlightAreaSmall = 0.005;
		double highlightAreaLarge = 0.05;
		int highlightReleaseMs = 2000;
		// Retired (B8 M-1, OD 11-21 09:24): fade detection moved to the shared U7 scene judge
		// (CutFadeJudge over P4 records). fade_ms / fade_min_slope / fade_frames / fade_min_step
		// are accepted in config files and ignored; default values kept only for ConfigEditorWindowTests
		// parity until that test is pure-moved out of Bill's test file.
		int fadeMs = 250;
		double fadeMinSlope = 12.0;
		int fadeFrames = 0;
		double fadeMinStepPerFrame = -1.0;
		double EffectiveFadeMs(double sourcePeriodMs) const
		{
			return fadeFrames > 0 && sourcePeriodMs > 0.0 ? fadeFrames * sourcePeriodMs : static_cast<double>(fadeMs);
		}
		double EffectiveFadeMinSlope(double sourcePeriodMs) const
		{
			return fadeMinStepPerFrame >= 0.0 && sourcePeriodMs > 0.0 ? fadeMinStepPerFrame * 1000.0 / sourcePeriodMs : fadeMinSlope;
		}
		double cutThreshold = 24.0;
		// B8 M-2 (OD 11-23 / 1048): gate for P7 camera pan-energy damping in CompensateController.
		// Default OFF pending camera acceptance measurement on pan clips.
		bool cameraUseDrive = false;
		// Experimental (owner 2026-10-10): once the picture has been black for
		// ftb_black_ms with the LED at led_floor_black, switch to the custom
		// LED dim and step from ftb_custom_start down to ftb_custom_floor. The
		// reference projector's custom values run 0-40 (40 is about
		// 40/255, below LPW1's minimum of 60, and 0 turns that LED off), so
		// entering is a small step down from 60/255 and the floor can be true
		// black;
		// one command every ftb_step_ms; back up and off at the first light.
		FtbCustomDim ftbCustomDim = FtbCustomDim::Off;
		int ftbStepMs = 100;
		int ftbCustomStart = 40;
		int ftbCustomFloor = 0;
		int ftbTurnStep = 2;
		int ftbBlackMs = 500;
	};

	// Thresholds must be distinct whole numbers, written largest first, and end
	// at 0 so every distance has a step. Every step moves at least one level
	// (audit 2026-10-16: a step of 0 would never reach its target).
	bool ParseStepTable(const std::string& text, StepTable& table);

	// APL (code units) : light level, ascending APL, at least two points.
	bool ParseCurve(const std::string& text, std::vector<CurvePoint>& curve);

	// lpw : relative flux pairs, lpw ascending (0-255), flux positive and
	// rising with lpw (audit 2026-10-16: the model inverts flux to a level, so
	// a flat or falling flux has no answer).
	bool ParseFluxTable(const std::string& text, std::vector<std::pair<double, double>>& table);

	bool ParseWeights(const std::string& text, double weights[3]);

	ConfigSchema::KeyRule Custom(const char* key, ConfigSchema::Validator validator,
		const char* expected);

	// dmd_clip_cntr: -1 (= cntr_max_usable) or 50-100 (audit 2026-10-16: the
	// documented -1 was rejected).
	bool ParseDmdClipCntr(const std::string& text, int& value);

	std::vector<ConfigSchema::KeyRule> ProjectorRules();

	// rate_preset (planner's 7c-1 answer 2): "script" matches the script's
	// step tables (the defaults); "compensated" is the faster set from the
	// earlier answers (400 / 120 levels per second at large distances).
	// It sets both rate families (recovery-rate answers): the within-scene
	// rate_* as above, and recovery_rate_* to its fast defaults in either
	// preset (the fade-up after a cut is always fast). Individual rate_* and
	// recovery_rate_* keys override the preset.
	void ApplyRatePreset(LedDriveConfig& config, bool compensated);

	std::vector<ConfigSchema::KeyRule> LedDriveRules();

	// Strict validation of every [projector*] / [led_drive*] section, plus the
	// cross-key rules (floors within the ceiling).
	std::string LedProfilePath(const ConfigFile& config);
	std::string LedProfileSection(const ConfigFile& profile);
	LedDriveConfig ReadLedDriveConfig(const ConfigFile& config);
	void ApplyLedDriveSection(const ConfigFile& config, const std::string& section, LedDriveConfig& result);

	// audit 2026-10-16: a speed's minimum above its maximum ("" when fine).
	std::string RateOrderError(const LedDriveConfig& config);

	bool Validate(const ConfigFile& config, std::string& error);
	// Runtime validation per Owner rule (2026-12-24): unknown or retired keys
	// (led_response_ms, lead_ms) emit a warning and continue instead of refusing the file.
	bool ValidateForRuntime(const ConfigFile& config, std::vector<std::string>& warnings, std::string& error);

	// The LED profile file on its own (audit round 2): a missing or invalid
	// profile never invalidates the configuration - VP still starts and the
	// LED drive runs on the built-in values plus the main settings. This
	// reports the problem for the log and the Config app.
	LedDriveConfig ReadLedDriveConfigWith(const ConfigFile& config, bool useProfile);
	// The profile file by itself: readable, an [led_drive.Default] section,
	// only LED tuning keys with valid values.
	bool ValidateLedProfileFile(const std::string& profilePath, std::string& error);

	bool ValidateLedProfile(const ConfigFile& config, std::string& error);

	Terminator ParseTerminator(const std::string& value);

	// Reads [projector.default]; absent keys keep their defaults. Call Validate
	// first: this reader assumes valid values.
	ProjectorConfig ReadProjectorConfig(const ConfigFile& config);

	// command_source and its switches onto the mode and settings the module
	// runs (see commandSource). Without command_source nothing changes.
	void ApplyCommandSource(LedDriveConfig& led);

	// Exponent the compensation hook (and the measurement) apply to the
	// encoded signal for gamma_boost: displayGamma / gamma_boost, where
	// displayGamma is the gamma VP's output is encoded for (output_gamma; the
	// renderer passes the frame's real output transfer). 1 = off. Before
	// delta 4 this was compensation_eotf / gamma_boost, which only worked
	// while compensation_eotf was 2.2.
	inline double BoostExponent(double gammaBoost, double displayGamma)
	{
		return gammaBoost > 0.0 && displayGamma > 0.0 ? displayGamma / gammaBoost : 1.0;
	}

	// FIX1 MUST 6 (doc 115 B15, one owner per correction): while colour.appearance runs it replaces the gamma boost, so the
	// exponent is 1 (the caller lists "gamma boost: replaced by appearance" when a boost was configured).
	inline double BoostExponentUnderAppearance(double gammaBoost, double displayGamma, bool appearanceActive)
	{
		return appearanceActive ? 1.0 : BoostExponent(gammaBoost, displayGamma);
	}

	inline double BoostExponent(const LedDriveConfig& led, double displayGamma = 2.2)
	{
		return BoostExponent(led.gammaBoost, displayGamma);
	}

	// The module talks to the projector only when it is enabled and not in
	// log_only mode; otherwise it uses the dry-run "none" driver.
	inline std::string EffectiveProtocol(const ProjectorConfig& projector,
		const LedDriveConfig& led)
	{
		if (!led.enabled || led.mode == Mode::LogOnly || led.mode == Mode::PictureOnly)
			return "none";
		return projector.protocol;
	}
}
