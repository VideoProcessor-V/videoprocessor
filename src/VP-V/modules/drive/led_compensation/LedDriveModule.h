// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <atomic>

#include <VP-V/modules/drive/projector_control/LedClock.h>
#include <VP-V/modules/drive/led_compensation/LedController.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/drive/led_measure/LedLookahead.h>
#include <VP-V/modules/drive/led_measure/LedMeasurement.h>
#include <VP-V/modules/drive/projector_control/ProjectorDriver.h>
#include <VP-V/core/FallbackStatus.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// The LED drive module at runtime: owns the projector driver and the
// controllers. The renderer touches it at three points (plus the
// compensation hook-chain entry): BeginFrame() before each frame (gain in;
// mode: compensate also steps its controller here, once per frame),
// SubmitMeasurement() after a frame (exact stats out), and the queued-frame
// walk, through Lookahead() (raw-frame predictions). mode: script runs on the
// module's own thread every tick_ms. It never stalls the renderer: every
// renderer call only takes a short lock, and serial commands are queued to
// the driver's own thread.
namespace LedDrive
{
	struct CompensationGain
	{
		// False: the compensation hook leaves the picture untouched.
		bool active = false;
		double gain = 1.0;
		GainDomain domain = GainDomain::Encoded;
		double knee = 0.08;
		double eotf = 2.2;
		// Delta 11: the scatter-veil estimate of the latest statistics (0-1;
		// the highlight level x area through shadow_lift_ansi's ramp, slewed
		// at shadow_lift_ansi_rate per second, reset on a cut). Independent of
		// `active`.
		double veil = 0.0;
	};

	class LedDriveModule : public IPredictionSink
	{
	public:
		LedDriveModule(const ProjectorConfig& projector, const LedDriveConfig& led,
			SerialPortFactory portFactory = [] { return CreateWin32SerialPort(); },
			ClockPtr clock = SteadyClock());
		~LedDriveModule();
		LedDriveModule(const LedDriveModule&) = delete;
		LedDriveModule& operator=(const LedDriveModule&) = delete;

		void Start();
		// Restores full light (when it was driving the projector) and stops the
		// thread. Called by the destructor. Safe for concurrent callers (bug
		// hunt 2 2026-10-17): only the first joins the thread, later ones wait
		// until it has stopped. Returns whether the exit restore was confirmed
		// (light, and LDMM / CNTR when sent); true when there was nothing to
		// restore or the module was not running.
		bool Stop();

		// Render thread, before each output frame: the source sequence of the
		// frame about to be rendered and the source frame rate (0 = unknown;
		// output frames are then assumed to be source frames). Returns the gain
		// for that frame.
		CompensationGain BeginFrame(uint64_t sequence, double sourceFps = 0.0);
		// The same with an explicit clock (tests).
		CompensationGain BeginFrameAt(uint64_t sequence, double timeMs, double sourceFps = 0.0);
		// Render-ahead (docs/VP-render-ahead-design.md step 6): a frame rendered aheadMs
		// before it is displayed; its time is the predicted display time (now + aheadMs)
		// and the sends' landing (led_landing_ms) stays on the wall clock.
		CompensationGain BeginFrameAhead(uint64_t sequence, double aheadMs, double sourceFps = 0.0);
		// Render thread, after a frame: the GPU pass's counts for a frame
		// (sequence 0 when unknown).
		void SubmitMeasurement(const RawMeasurement& raw, uint64_t sequence = 0);
		// Delta 11 (tests): the veil estimate without a frame step.
		double Veil() const { std::lock_guard<std::mutex> guard(mutex); return gain.veil; }
		// The gain BeginFrame last returned, without stepping anything.
		CompensationGain CurrentGain() const;

		// Lookahead (mode: compensate only). The renderer subscribes Lookahead()
		// to its queued-frame walk and hands over the raw-to-output transfer
		// whenever its colour mapping changes.
		QueuedFrameStatistics::IObserver& Lookahead() { return lookahead; }
		bool WantsPredictions() const override;
		void SetRawTransfer(std::shared_ptr<const RawTransfer> transfer);
		std::shared_ptr<const RawTransfer> CurrentRawTransfer() const override;
		void SetLookaheadDepth(size_t futureFrames) override;
		// Render thread: the captured signal's range as the picture uses it
		// (source_range: 1 full, 0 limited, -1 from the format), for the
		// look-ahead's reading of the captured frame.
		void SetSourceRange(int range) { sourceRange.store(range, std::memory_order_relaxed); }
		int SourceRange() const override { return sourceRange.load(std::memory_order_relaxed); }
		// W4-SEAL-FIX (M-3): actual active/source picture width (px) for P7/P9 pan-velocity normalisation when camera picture rect is empty.
		void SetSourceFrameWidth(int width) { sourceFrameWidth.store(width > 0 ? width : 0, std::memory_order_relaxed); }
		int SourceFrameWidth() const { return sourceFrameWidth.load(std::memory_order_relaxed); }
		// B8 M-2: camera_use_drive gate (default OFF) and visible pan-damping telemetry for Ctrl+I status.
		void SetCameraUseDrive(bool enabled);
		double LastPanDamping() const;
		// W4-SEAL-FIX (H-2): visible P11 look-ahead hit / fallback diagnostics for DynamicDriveHost::StatusText.
		unsigned long long P11LookaheadHits() const { return lookahead.P11LookaheadHits(); }
		unsigned long long P11LookaheadFallbacks() const { return lookahead.P11LookaheadFallbacks(); }
		// 12-05: CNTR commands sent on a bright cut's frame whose landing falls after that frame's display (the queue
		// is shorter than cntr_latency_ms). Shown in the Dynamic Drive status as "CNTR pre-position late: N".
		unsigned long long CntrPrepositionLate() const { return cntrPrepositionLate.load(std::memory_order_relaxed); }
		std::string LastP11LookaheadFallback() const { return lookahead.LastP11LookaheadFallback(); }
		void SubmitPrediction(uint64_t sequence, const FrameStats& predicted) override;
		// FIX-LED-CUT-U7: the scene-cut reader of this module's measured and look-ahead builders (empty = the default get-or-compute reader
		// of the skeleton's scene product). Tests inject one here (per module, never a global). Any thread.
		void SetSceneReaderForTesting(SceneCutFn reader);
		SceneCutFn SceneReader() const override;
		void SetSceneVerdictReaderForTesting(SceneVerdictFn reader);
		SceneVerdictFn SceneVerdictReader() const override;
		// W4-T3C-FIX (B-1): live skeleton P11 block-mean lookahead and P9/P7 camera pan-speed readers.
		bool ReadP11Blocks(uint64_t sourceSequence, P11BlockStats& out, std::vector<float>& scratchMean, std::vector<float>& scratchMax, std::vector<float>& scratchCov) const override;
		bool ReadPanSpeed(uint64_t sourceSequence, float& panSpeedPxPerFrame, int& frameWidth) const override;
		// Hunt 3 (LED2): a new stream starts on this module (a hold-over drive
		// adopted by the next file, whose source sequence restarts): the
		// predictions by sequence are dropped and the look-ahead observer
		// starts over (sequence, persistence windows, clock) at its next frame,
		// so the new file is looked ahead from its first frame. Called by the
		// adopting renderer; BeginFrame also calls it when the source sequence
		// goes backwards. Any thread.
		void ResetLookahead();
		uint64_t LookaheadEpoch() const override { return lookaheadEpoch.load(std::memory_order_acquire); }
		// R3 (resync_event on), render thread, before the frame's BeginFrame. A FULL resync at the
		// source frame `sequence`: the look-ahead starts over (ResetLookahead); the gain is held at
		// its last value until the new source's first measurement (compensate does not step without
		// statistics); CNTR goes to its safe baseline (50, no black raise) at once and the CNTR
		// assist's ceiling, bias, hold and cut recovery are dropped, so the old source's CNTR is never
		// held above the new source's need (owner rule); the frame-period smoothing restarts at the
		// source rate (0 = unknown: from the next frame's interval). Compensate only: the script
		// thread owns CNTR in internal_script. Any thread (takes the module lock).
		void OnSourceRestart(uint64_t sequence, double sourceFps);
		// R3: a timing event (a measured-rate step): the frame-period smoothing restarts at the new
		// rate (0 = unknown: from the next frame's interval).
		void ResetPeriodSmoothing(double sourceFps);
		// Tests: the smoothed frame period and whether compensate has statistics.
		double FramePeriodMsForTest() const { std::lock_guard<std::mutex> guard(mutex); return framePeriodMs; }
		bool HaveStatsForTest() const { std::lock_guard<std::mutex> guard(mutex); return haveStats; }
		int PairedContrastForTest() const;
		// Tests: the stored prediction for a source sequence (uncorrected).
		bool PredictionFor(uint64_t sequence, FrameStats& out) const;
		// Hunt 3: the most predictions kept (sequence 0 never prunes them).
		static constexpr size_t MAX_PREDICTIONS = 4096;

		// Diagnostics and tests.
		// True while the experimental custom-dim fade to black is engaged.
		bool CustomDimEngaged() const;
		bool DrivingProjector() const;
		// F129: true when projector read-back is enabled; when false on a driving projector,
		// DynamicDriveHost::StatusText() surfaces "unverified light (read-back off)".
		bool ReadBackEnabled() const;
		// LE-06: most recent look-ahead status/warning message (empty before first evaluation).
		std::string LookaheadWarning() const;
		// F132: true while the module is retrying a missing serial port at startup with exponential back-off.
		bool RetryingPortOpen() const { return startupRetryingPort.load(std::memory_order_acquire); }
		// F131: register host callback invoked when led_idle_restore_s expires so the host renders one
		// neutral non-video repaint BEFORE the projector light is raised.
		using IdleRepaintCallback = std::function<void()>;
		void SetIdleRepaintCallback(IdleRepaintCallback callback);
		// F131: called by DynamicDriveFrame::DecideFrame on non-video redraws (currently wired for
		// idle-restore neutral repaint; host menu redraw is not connected). Does NOT reset
		// lastFrameWallMs (idle timer) and emits gain = 1.0 when an idle neutral repaint is pending or active.
		CompensationGain BeginNonVideoRedraw();
		// S5 (F131): lock-free check for whether led_idle_restore_s is enabled (> 0).
		bool IdleRestoreEnabled() const { return idleRestoreEnabledAtomic.load(std::memory_order_acquire); }
		// Must-Fix #3 (F131): record whether the last rendered frame used identity compensation
		// (gain == 1, boost == 1, shadowLift * veil == 0). When already neutral, idle restore must
		// NOT repaint/clear the paused picture to black.
		void NoteLastFrameNeutral(bool neutral) { lastFrameNeutral.store(neutral, std::memory_order_release); }
		bool LastFrameWasNeutral() const { return lastFrameNeutral.load(std::memory_order_acquire); }
		// F131: true after led_idle_restore_s expired and requested a neutral non-video repaint, until
		// NotifyNeutralRedrawShown() completes the deferred projector light raise (or video resumes).
		bool IdleRestoreAwaitingNeutralRedraw() const;
		// F131: called after the neutral non-video repaint has been rendered/shown to raise the projector
		// light (LPW1 + CNTR 50 + LDMM 0) strictly AFTER neutral output is on screen.
		void NotifyNeutralRedrawShown();
		// Milliseconds since the last BeginFrame (a video frame), on the
		// module's own clock; very large before the first. The RS-232 test is
		// refused while video plays; led_idle_restore_s acts on it.
		double MsSinceLastFrame() const;
		DriverStatus ProjectorStatus() const;
		// SCO-D-6 / RA2-L4: "" while the restore returns to the pre-VP level unclamped (or has not run);
		// "restored to led_ceiling (pre-VP level unknown)" when the projector could not report one;
		// "idle restore clamped to led_ceiling (pre-VP level above ceiling)" when an idle restore clamped.
		// Also engaged as the "LED restore" entry of FallbackEntries(). Any thread.
		std::string RestoreStatus() const;
		int Ticks() const;
		// Settings changed while running: applies them to the running module
		// (the LED and both controllers carry on from where they are) and
		// returns true; false when the change needs a new module - the
		// connection settings differ, or the module would start or stop
		// driving the projector (enabled, log_only).
		bool Reconfigure(const ProjectorConfig& projector, const LedDriveConfig& led);
		// Increases with every Reconfigure().
		uint64_t ConfigGeneration() const override;
		// The settings in force. led_peak_full_coverage is reported on only in the modes that read
		// the full-coverage peak (FrameStats::maximum: the script controllers, PeakConsumed), so
		// callers configuring the measurement (the renderer's GPU hook, the look-ahead observer)
		// skip a peak nobody uses (module findings 2026-10-24, part 3 item 3: 2-3 ms CPU per new 4K
		// frame plus a GPU pass in compensate). ConfiguredSettings() returns them unmodified.
		LedDriveConfig Config() const override;
		LedDriveConfig ConfiguredSettings() const;
		// GEM-201 (PERF-4): POD measurement subset read every frame by DynamicDriveFrame::DecideFrame
		// without copying LedDriveConfig's vectors/strings (peakFullCoverage matches Config()).
		struct MeasurementSettings
		{
			double aplWeights[3] = { 0.299, 0.587, 0.114 };
			bool peakFullCoverage = true;
			bool pictureOnly = true;
			bool highlightGrainSuppress = false;
		};
		MeasurementSettings MeasurementConfig() const;
		static bool PeakConsumed(Mode mode) { return mode == Mode::Script || mode == Mode::LogOnly; }
		// The gamma VP's output is encoded for (the renderer sets it from the
		// frame's output transfer): the gamma boost's base (delta 4).
		void SetDisplayGamma(double gamma) { displayGamma.store(gamma, std::memory_order_release); }
		double DisplayGamma() const override { return displayGamma.load(std::memory_order_acquire); }
		// FIX1 MUST 6: the renderer says when colour.appearance replaces the gamma boost (the picture then carries none).
		void SetBoostReplaced(bool replaced) { boostReplaced.store(replaced, std::memory_order_release); }
		bool BoostReplaced() const override { return boostReplaced.load(std::memory_order_acquire); }
		// Real-time length of one source frame (the output frame period when the
		// source rate is unknown).
		double SourceFramePeriodMs() const override;
		// The LED level the gain is following: the last level the driver
		// actually wrote to the port that has had led_latency_ms (whole frames)
		// to land, then settling with led_settle_ms (7c-1; 0 = dead time only),
		// as the equivalent (fractional) level. Targets the driver skipped (it
		// keeps to min_command_gap_ms) never count.
		double ModelledLight() const;
		// mode: compensate's CNTR assist (7c-1): the CNTR value it last asked
		// for, and the modelled CNTR light ((CNTR / 50)^E, after
		// cntr_latency_ms and cntr_settle_ms) the gain divides by.
		int AssistContrast() const;
		double ModelledContrastLight() const;
		// 7c-2: the bright cut's fade-up is running, and its displayed light.
		bool Recovering() const;
		double RecoveryDisplayed() const;
		double FramePeriodMs() const;
		int LatencyFrames() const;
		// Bug hunt 2 (render-ahead): the source frames after the current one that a
		// command written now lands on (led_latency_ms less the frame's lead).
		int CommandLatencySourceFrames() const;
		size_t LookaheadDepth() const;
		// led_lookahead_ms (review 2026-10-17) in source frames at the measured
		// rate; 0 = the queue walk's own depth (active_picture_lookahead_frames).
		// For the renderer: how far its queued-frame walk would have to reach
		// for the LED alone (wired 2026-10-17: the walk visits max(active picture, this),
		// the frames beyond the active picture feed the LED only).
		// Owner 2026-10-17 (queue = look-ahead): WHOLE_QUEUE (every queued frame)
		// whenever the LED looks ahead (compensate with lookahead, internal_script
		// with script_lookahead), or led_lookahead_ms's frames when set; 0 otherwise.
		size_t WantedLookaheadFrames() const;
		static constexpr size_t WHOLE_QUEUE = static_cast<size_t>(-1);
		// The smoothed exact / predicted ratio applied to predictions.
		double CorrectionRatio() const;

		// Intent interpreter (2026-10-17; docs/VP-intent-interpreter-design.md
		// sections 2 and 4). Thread-safe; any thread. Limits on how far the LED
		// may dim, applied in compensate (every controller target, per output
		// frame) and internal_script (the script's light targets and its cut /
		// pre-lift jumps, per tick); log_only / picture_only send nothing, so
		// nothing changes there. The peak drive is never raised: the floor is a
		// lower bound only and never exceeds led_ceiling. 0 / 0 = no effect: the
		// command stream is exactly as without the call.
		// shadowMinimumShare (0..1, BlackIntent::LedMinimumShare, led_protect):
		//   the LED's light share (flux(level) / flux(led_ceiling)) never goes
		//   below it.
		// ambientBlackNits (> displayBlackNits; ambient adaptation's effective
		//   black B_eff): the share floor below which dimming cannot be seen
		//   through the room's veil V = B_eff - B (IntentFloorShare). Needs the
		//   display black B at full drive (the 3-argument form, or a value given
		//   earlier); without it (B <= 0) the ambient floor is not applied.
		// While a floor is in force the custom-dim fade to black does not
		// engage (it would dim below the floor) and leaves if engaged.
		void SetIntentLimits(double shadowMinimumShare, double ambientBlackNits);
		void SetIntentLimits(double shadowMinimumShare, double ambientBlackNits, double displayBlackNits);
		// The combined share floor: max(shadow share, ambient share) with the
		// ambient share = min(1, (2^(1/6) - 1) x (B_eff - B) / B): the drive
		// models the projector's black as B x s (the DMD's leakage scales with
		// the LED's flux, so the native contrast stays fixed); the visible
		// black is s x B + V and dimming further from that share lowers it by
		// less than one 1/6-stop step (ambient adaptation's own step) against
		// the best possible black V. 0 when there is no floor.
		static double IntentFloorShare(double shadowMinimumShare, double ambientBlackNits, double displayBlackNits);
		// The floor as an LPW1 level (flux_table; 0 = none) and as a share. The level
		// includes the hold at full drive below (led_ceiling while it holds).
		int IntentFloorLevel() const;
		double IntentFloorShareNow() const;

		// Picture compensation availability (slots.json drive.led_compensation: "Failure ->
		// drive held at full"; module findings 2026-10-24, item 1). mode: compensate dims the
		// LED only because the compensation hook brightens the picture by the same amount.
		// When that hook cannot run (the LED compensation shader failed to load or libplacebo
		// disabled it, or the drive.led_compensation slot is switched off in
		// pipeline_slots_off) the renderer reports it here, and compensate holds the LED at
		// led_ceiling (full drive) until it is available again: the projector never dims a
		// picture that nothing brightens. The hold is the intent floor at led_ceiling, so it
		// reaches every controller target, the cut jumps and the custom-dim fade (which does
		// not engage under a floor). mode: script is not held: its dimming is paired with
		// the projector's own CNTR, and only its script_smoothing gain is lost. Engages the
		// "LED drive" fallback entry while it holds. Any thread; available by default, so a
		// renderer that never calls it behaves exactly as before.
		void SetCompensationAvailable(bool available, const std::string& reason = std::string());
		bool CompensationAvailable() const;
		// True while compensate is holding the LED at full drive for that reason.
		bool HoldingFullForCompensation() const;
		// Owner decision 2026-10-25: compensate also holds full drive while its measurement is
		// unavailable (slot drive.led_measure off, or the pass disabled by libplacebo): without
		// exact statistics the LED would act on stale ones. Same hold, same jump, same "LED drive"
		// entry, reason "held at full: measurement off (<reason>)". Script mode is not held. Any
		// thread; available by default.
		void SetMeasurementAvailable(bool available, const std::string& reason = std::string());
		bool MeasurementAvailable() const;
		// F137 (fix-answers-4.md:21): HDR output (PQ/HLG) without a measured projector HDR curve
		// holds the physical projector LED at full drive (ledCeiling) via intent floor + jump.
		void SetHdrHold(bool hold);
		bool HdrHoldActive() const;
		// The reason for SetCompensationAvailable(false, ...) from the renderer's facts; empty
		// when the compensation can run.
		static std::string CompensationUnavailableReason(bool slotOn, bool shaderLoaded, bool shaderEnabled);
		// The module's "Fallbacks engaged" entries (FallbackStatus): "LED drive" while the
		// hold above is in force, "projector" while the port could not be opened and the
		// module runs as a dry run (the LED is not driven, the picture is not compensated).
		// The renderer adds them to the heading it publishes (GetFallbacksStatus).
		std::vector<FallbackStatus::Entry> FallbackEntries() const;
		void FallbackEntriesInto(std::vector<FallbackStatus::Entry>& out) const;
		static constexpr const char* kHoldFallbackId = "LED drive";
		static constexpr const char* kDryRunFallbackId = "projector";
		// FIX-LED-CUT-U7: engaged while the measured frame has no readable shared scene record (no cut is judged then).
		static constexpr const char* kCutJudgeFallbackId = "LED cut judge";
		// The same for the look-ahead walk: engaged while a walked (ahead) frame's scene could not be got-or-computed (genuine failure only).
		static constexpr const char* kCutJudgeAheadFallbackId = "LED look-ahead cut judge";
		// GEM-192: engaged when terminator: auto received no reply and downgraded to unacknowledged script bytes.
		static constexpr const char* kFramingFallbackId = "projector framing";
		static constexpr const char* kLinkFallbackId = "projector connection";
		// SCO-D-6 / RA2-L4: engaged when a restore went to led_ceiling (pre-VP unknown, or idle restore clamped).
		static constexpr const char* kRestoreFallbackId = "LED restore";

	private:
		std::atomic<double> displayGamma{ 2.2 };
		std::atomic<bool> boostReplaced{ false };
		void Run();
		bool WaitUntil(std::chrono::steady_clock::time_point when);
		// The same, also ending (false) as soon as the settings change from
		// `generation`, so mode: script stops its tick at once.
		bool WaitUntil(std::chrono::steady_clock::time_point when, uint64_t generation);
		// F137 / F131: also wakes immediately on hdrHold toggle or deferred Script idle restore.
		bool WaitUntilScript(std::chrono::steady_clock::time_point when, uint64_t generation, bool expectedHdrHold);
		double NowMs() const;
		int LatencyFramesLocked() const;
		int LatencySourceFramesLocked() const;
		// Bug hunt 2: a queued, not yet written LPW1's landing, in ms from the
		// current frame (the driver's next send slot + led_latency_ms - the lead).
		double QueuedLightLandingMsLocked(const DriverStatus& status) const;
		CompensationGain GainLocked() const;
		double CompensationGainForLightLevelLocked(int level, const ControllerOutput& out) const;
		double CompensationGainForLightLevelLocked(int level) const;
		void RecordInFlightLightLocked(int targetLevel, const ControllerOutput* out, const DriverStatus* frameStatus);
		void ConfigureModelsLocked();
		double LedFractionLocked(double level) const;
		int LatencyFramesForLocked(int ms) const;
		FrameStats Corrected(const FrameStats& predicted) const;
		void StepCompensateLocked(uint64_t sequence, double elapsedMs, const DriverStatus* frameStatus, bool isRepeatDraw = false);
		void StepFadeToBlackLocked(uint64_t sequence, double timeMs, const DriverStatus* frameStatus);
		// audit 2026-10-16: led_idle_restore_s.
		double MsSinceLastFrameLocked() const;
		void RestoreIdleCompensateLocked();

		// The module's and its driver's time source (the steady clock; a manual
		// clock in tests). Declared before `created`, which reads it.
		const ClockPtr clock;
		ProjectorConfig projector;
		LedDriveConfig led;
		SerialPortFactory portFactory;
		FluxModel flux;

		mutable std::mutex mutex;
		std::condition_variable wake;
		std::thread thread;
		bool stopping = false;
		bool started = false;
		// Stop() (bug hunt 2): signalled when the joining caller has finished,
		// for concurrent callers; the exit restore's result, written by the
		// module's thread before it ends.
		std::condition_variable stopped;
		bool restoreConfirmed = true;
		uint64_t stopGeneration = 0;     // completed Stop()s
		bool stoppedConfirmed = true;    // restoreConfirmed as the last Stop() saw it
		int preVpLight = -1;             // SCO-D-6: the LED level the projector reported at takeover (-1 unknown)
		std::string restoreStatus;       // SCO-D-6: see RestoreStatus()
		RestoreChoice NoteRestoreChoiceLocked();   // SCO-D-6 / RA2-L4: clamped idle restore level + status (mutex held)

		uint64_t configGeneration = 0;
		StatsBuilder statsBuilder;
		uint64_t lastMeasuredSequence = 0;
		// R3: the source frame of the last OnSourceRestart (0 = none): measurements of older frames
		// (readbacks still in flight from the old source) are not the new source's first measurement.
		// Cleared with the look-ahead (a sequence restart).
		uint64_t restartSequence = 0;
		bool haveStats = false;
		FrameStats latest;
		bool veilValid = false;   // delta 11: the veil estimate has a value
		bool pendingCut = false;
		bool pendingFade = false;
		// F133: fade verdict latched for the currently displayed source frame so cadence/pause repeat
		// draws of the same sourceSequence do not drop the fade hold.
		bool currentFrameFade = false;

		std::unique_ptr<IProjectorDriver> driver;
		IProjectorDriver* openingDriver = nullptr;
		bool live = false;
		CompensationGain gain;
		int ticks = 0;

		const std::chrono::steady_clock::time_point created;
		// Hunt 3 (LED5): written under the mutex, but also read without it on the
		// LED thread (smoothing, the dry-run logs): atomic, so no read races a write.
		std::atomic<bool> compensating{ false };
		std::atomic<bool> applyGain{ false };
		CompensateController compensator;
		ControllerOutput policy;
		bool holding = false;
		double heldGain = 1.0;
		// F138: contrastModel.Value() and contrastModel * heldGain product at fade-hold entry so
		// downward-only CNTR steps during an ordinary fade adjust heldGain continuously.
		double heldContrastLight = 1.0;
		double heldGainProduct = 1.0;
		bool wasInFadeHold = false;
		// F130 (fix-answers-4.md:19): track both confirmed-written and in-flight light gains so
		// mid-command link loss takes the LOWER of the two (never flashes ~2.5x too bright).
		// Update lastConfirmedGain on confirmed projector ACK and inFlightGain before issuing a write.
		mutable double lastConfirmedGain = 1.0;
		mutable double inFlightGain = 1.0;
		// F131: host callback requesting one neutral non-video repaint before raising projector light.
		// S1: retry once after 2 control-loop ticks if unshown, then raise light anyway with a log line.
		static constexpr int kMaxNeutralRedrawAttempts = 2; // initial request + 1 retry
		static constexpr int kNeutralRedrawRetryTicks = 2;  // 2 control-loop ticks round-trip wait
		IdleRepaintCallback idleRepaintCallback;
		bool idleRestoreAwaitingNeutralRedraw = false;
		double neutralRedrawRequestWallMs = -1.0;
		int neutralRedrawAttempts = 0;
		bool scriptIdleRestorePending = false;
		// S5 (F131): lock-free mirror of (led.idleRestoreS > 0) so the host skips pre-comp capture when off.
		std::atomic<bool> idleRestoreEnabledAtomic{ false };
		// Must-Fix #3 (F131): true when the last rendered frame had identity compensation (no gain/boost/lift).
		std::atomic<bool> lastFrameNeutral{ false };
		// F132: true while retrying a port missing at startup with exponential back-off.
		std::atomic<bool> startupRetryingPort{ false };

		// Per-frame clock and the dead-time model: levels written to the port,
		// by the frame during which they were written.
		uint64_t frameIndex = 0;
		double lastFrameMs = -1.0;
		// audit 2026-10-16: NowMs() at the last BeginFrame (-1 before any),
		// and the idle restore (led_idle_restore_s) done since it.
		double lastFrameWallMs = -1.0;
		// Render-ahead: how far ahead of the wall clock the next / the last / the
		// previous frame's time is (0 = rendered when displayed, as before).
		double nextFrameAheadMs = 0.0;
		double frameAheadMs = 0.0;
		double previousFrameAheadMs = 0.0;
		bool idleRestored = false;
		double framePeriodMs = 1000.0 / 60.0;
		double sourceFps = 0.0;
		// landMs (led_landing_ms, review 2026-10-17): when it lands on the
		// frame clock (the driver's write time + led_latency_ms); -1 = by
		// frames (the switch off, or no write time from the driver).
		struct Command { uint64_t frame; int level; double landMs; };
		std::deque<Command> commands;
		int seenSends = 0;
		// Bug hunt 2: the LPW1 target last queued to the driver and not yet seen
		// written (-1 none); a landing in LedLandingsLocked until it is written.
		int queuedLight = -1;
		int modelledLevel;
		// 7c-1: the LED's light after the dead time, settling (as a fraction
		// of the ceiling's flux), and the same for CNTR (its light factor).
		SettleModel ledModel;
		struct ContrastCommand { uint64_t frame; int value; double landMs; };
		std::deque<ContrastCommand> contrastCommands;
		int seenContrastSends = 0;
		SettleModel contrastModel;
		CntrPairing pairing;
		// Compensate has sent a CNTR other than 50: the exit, or a switch to
		// another mode, puts it back to 50.
		bool assistContrastDriven = false;
		// The pairing was allowed to command CNTR on the previous frame.
		bool assistAllowed = false;
		// 7c-2: the gain-shaped fade-up after a bright cut, its start (the
		// cut frame's source sequence; 0 = at once) and this frame's limit.
		CutRecovery recovery;
		bool pendingRecovery = false;
		uint64_t pendingRecoverySequence = 0;
		double pendingRecoveryCeiling = 1.0;
		double recoveryLimit = 1e9;
		uint64_t lastBrightCutSequence = 0;
		uint64_t pendingBrightCutSequence = 0;   // R4b.1: bright-cut CNTR pre-position deferred until cutAheadMs <= cntrLeadMs
		double pendingBrightCutCeiling = 1e9;
		std::atomic<unsigned long long> cntrPrepositionLate{0};
		int DmdClipLocked() const;
		int CutLevelLocked() const;
		// cntr_pair_predict (post-merge audit 2026-10-17) + GEM-206 (MISS-dynamic-drive-2 AMEND):
		// fills a reusable scratch vector (clear + reserve; commands is an unbounded deque) with the
		// LPW1s still to land in time order, reusing the frame's DriverStatus snapshot when provided.
		void FillLedLandingsLocked(int pendingLevel, std::vector<std::pair<double, double>>& out,
			const DriverStatus* frameStatus = nullptr) const;
		mutable std::vector<std::pair<double, double>> landingsScratch;
		void HoldContrastLocked();
		void ResetPeriodSmoothingLocked(double sourceFps);
		// mode: script with script_smoothing: on (step 7b): VP's gain bridging
		// the projector's whole CNTR steps; smoothing is set by the script
		// thread while it applies.
		ScriptSmoother smoother;
		bool smoothing = false;
		// A live switch from script to compensate: compensate waits (picture
		// untouched, no LPW1) until the script thread has put CNTR back to 50
		// (audit stage7-step7ab, Should fix 6).
		bool awaitingContrastReset = false;

		// Lookahead predictions by source sequence, and the correction.
		LookaheadObserver lookahead;
		std::shared_ptr<const RawTransfer> rawTransfer;
		std::map<uint64_t, FrameStats> predictions;
		std::atomic<uint64_t> lookaheadEpoch{ 0 };
		void ResetLookaheadLocked();
		std::atomic<int> sourceRange{ -1 };
		std::atomic<int> sourceFrameWidth{ 0 };
		size_t lookaheadDepth = 0;
		// Review 2026-10-17: NowMs() of the last walk (SetLookaheadDepth; -1
		// before any), and the depth-0 warning's state (-1 not yet decided,
		// 0 depth available, 1 warned), logged by the module's thread.
		double lastWalkWallMs = -1.0;
		// LE-06 / D-S4: NowMs() when look-ahead first became wanted with no walk yet (-1 = not waiting);
		// waits 1.0 s before firing "look-ahead never started" to eliminate startup false alarms.
		double lookaheadWaitStartWallMs = -1.0;
		int lookaheadWarnState = -1;
		// Owner 2026-10-17: NowMs() of the last prediction (-1 before any).
		double lastPredictionWallMs = -1.0;
		// The source sequence of the last BeginFrame (lastFrameMs is its time).
		uint64_t lastFrameSequence = 0;
		// The LED looks ahead in the current mode (compensate: lookahead;
		// internal_script: script_lookahead).
		bool LookaheadWantedLocked() const;
		// The walk's future frames the LED may use now: 0 when no walk came for a
		// second (Low Latency queues nothing), capped by led_lookahead_ms.
		size_t LookaheadDepthLocked() const;
		// The once-per-change look-ahead log (pendingWarning): a warning only for a
		// real fault - frames queued and walked but no statistics from them.
		void UpdateLookaheadWarningLocked();
		std::string pendingWarning;
		std::string lastLookaheadWarning;
		size_t LedLookaheadFramesLocked() const;
		// led_landing_ms: the frame-clock time a send written at `sentAt`
		// lands (+latencyMs), or -1 when it lands by frames.
		double LandingMsLocked(std::chrono::steady_clock::time_point sentAt, int latencyMs,
			double timeMs, double previousFrameMs, double previousWallMs) const;
		bool LandsLocked(uint64_t frame, double landMs, int latencyFrames, double timeMs) const;
		double correction = 1.0;
		bool correctionSeeded = false;
		// The output frame of the last correction update (audit 2026-10-16).
		uint64_t lastCorrectionFrame = 0;

		std::string pendingLog;
		bool pendingLogSent = false;

		// Experimental custom-dim fade to black: Normal, Deep (custom dim on
		// or going down), Leaving (back up and off). LPW1 commands wait while
		// it is not Normal.
		enum class FadeToBlack { Normal, Deep, Leaving };
		FadeToBlack fadeToBlack = FadeToBlack::Normal;
		double blackSinceMs = -1.0;
		// The look-ahead reached the frame the last command lands on.
		bool lookaheadCovers = false;

		// Intent limits (SetIntentLimits) and the floor level they give.
		void ApplyIntentLimitsLocked();
		double intentShadowShare = 0.0;
		double intentAmbientBlackNits = 0.0;
		double intentDisplayBlackNits = 0.0;
		double intentFloorShare = 0.0;
		int intentFloorLevel = 0;

		// SetCompensationAvailable: the hold at full drive and the module's fallback entries.
		bool compensationAvailable = true;
		std::string compensationUnavailableReason;
		bool measurementAvailable = true;
		std::string measurementUnavailableReason;
		bool hdrHold = false;
		bool holdingFull = false;
		bool driverWasLinkLost = false;
		mutable FallbackStatus::Registry fallbacks;
		void UpdateHoldFallbackLocked();
		void SyncDriverFallbacks(bool framingDowngraded) const;
		void UpdateCutJudgeFallbackLocked(bool known, const char* why);
		void UpdateCutJudgeAheadFallbackLocked(bool known, const char* why);
		// The look-ahead entry is judged once per walk: a walk with any failing frame engages it (first cause kept); it is released
		// only after a whole walk (with predictions) was known, at the next BeginWalk. Guarded by `mutex`.
		bool walkHadPredictions = false;
		bool walkFailed = false;
		// C-4: the P4 demand (lag 0 + lag 1) on the skeleton, declared with the module and withdrawn when it stops. One entry per
		// (host, owner = this); demandHost = the renderer key it was declared on (null = not declared).
		static constexpr uint16_t kSceneConsumerId = 0x0600;
		std::atomic<const void*> demandHost{ nullptr };
		// The registration generation of demandHost at declaration: the skeleton erases the demand when that renderer goes away, so a
		// changed host or generation means the declaration is gone and is made again (never per frame: a declaration re-graphs the lane).
		std::atomic<uint64_t> demandGen{ 0 };
		// GF-P2b S3: IExternalDemand::ExternalErasures(demandHost) at declaration. A GPU-only reset of the same renderer erases the demand
		// without moving the registration generation; a moved count re-declares. Under `mutex` (DeclareSceneDemand).
		uint64_t demandErasures = 0;
		// GF-P3 (lead ruling): the aheadDepth of the declaration on demandHost, and the held walk depth (SetLookaheadDepth: raised at
		// once, lowered after the hold window; reset by ResetLookaheadLocked). S-P3-1: walkLowSinceMs = since when the walks are shallower
		// (NowMs(), -1 = not lower), walkLowMax = the deepest walk in that window (the next held depth). All guarded by `mutex`.
		uint8_t demandAhead = 0;
		size_t walkAheadSeen = 0;
		double walkLowSinceMs = -1.0;
		size_t walkLowMax = 0;
		uint8_t AheadNeedLocked() const;
		double LookaheadHoldMsLocked() const;
		void DeclareSceneDemand();
		void WithdrawSceneDemand();
		// Its own small lock (not `mutex`): the walk thread reads it per frame while the module's thread may hold `mutex` across a measure.
		mutable std::mutex sceneReaderMutex;
		SceneCutFn sceneReader_;
		SceneVerdictFn sceneVerdictReader_;
		std::atomic<bool> cameraUseDriveAtomic{ false };
		void StartHoldJumpLocked(bool wasHolding);
	};
}
