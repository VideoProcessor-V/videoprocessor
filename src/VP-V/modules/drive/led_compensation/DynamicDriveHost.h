// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// WP-15 (integration batch 1): the Dynamic Drive host adapter, outer-renderer side.
//
// Everything the renderer host (LibplaceboVideoRenderer, Bill's file) used to do for the LED
// drive outside the render thread lives here: the module's lifetime across settings applies
// ([projector.default], [led_drive.default] or its alias [dynamic_drive.default], the LED
// profile file), the RS-232 connection test's suspend / resume, the calibration patterns'
// suspend / resume, the forced shutdown's stop, the file host's hold-over park, and the
// "Dynamic Drive" status line. The host keeps one call per hook point
// (docs/design/wp15-led-callsites.md). The render-thread side is DynamicDriveFrame.
//
// Threading: the methods run on the threads the host called them on before (settings apply,
// the GUI / RPC threads, the shutdown watchdog). The ones that took the renderer's state lock
// take the same lock here (the reference given at construction), with the same scope.
// VP-only (not upstreamable): it is VP's feature.

#include <VP-V/core/lib/QueuedFrameStatistics.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

class ConfigFile;

namespace LedDrive
{
	class ISerialPort;
	class LedDriveModule;

	// The compensation hook's parameters from [led_drive] that apply with or without a running
	// module (gamma_boost and its toe, the gain's knee and EOTF, the BTB/WTW passthroughs and the
	// adaptive-gamma shadow lift). Defaults are the hook's built-in values.
	struct DynamicDriveParams
	{
		double gammaBoost = 0.0;          // gamma_boost (0 = off)
		double compensationEotf = 2.41;
		double knee = 0.08;
		double boostKnee = 0.0;           // delta 11
		double boostKneeWidth = 0.05;
		bool wtwPassthrough = true;       // led_wtw_passthrough
		bool btbPassthrough = true;       // led_btb_passthrough
		double shadowLift = 0.0;          // shadow_lift_ansi while adaptive_gamma is on, else 0
	};

	// What the outer host publishes to the render side (the renderer's Impl): the module, its
	// look-ahead observer on the queued-frame walk and the hook parameters. Any thread (atomics).
	// DynamicDriveFrame (render side, libplacebo) derives from it; this part has no GPU types, so
	// the outer host (VideoProcessor-Lib) and its tests need no libplacebo.
	class DynamicDriveShared
	{
	public:
		// walkObserver: the Impl's statistics observer of the queued-frame walk (the LED's
		// look-ahead is its only producer).
		explicit DynamicDriveShared(std::shared_ptr<QueuedFrameStatistics::IObserver>& walkObserver);
		virtual ~DynamicDriveShared() = default;
		DynamicDriveShared(const DynamicDriveShared&) = delete;
		DynamicDriveShared& operator=(const DynamicDriveShared&) = delete;

		void PublishModule(const std::shared_ptr<LedDriveModule>& module);
		// The module's look-ahead watches the queued-frame walk while it wants predictions (the
		// aliasing pointer keeps the module alive while the walk holds it). onlyWhenWanted: a
		// module that wants none leaves the observer as it is (else it is cleared).
		void PublishObserver(const std::shared_ptr<LedDriveModule>& module, bool onlyWhenWanted);
		// No module: both cleared.
		void Clear();
		void PublishParams(const DynamicDriveParams& params);
		DynamicDriveParams PublishedParams() const;
		// Bug hunt 31 H1: the reason the configuration was rejected ("" = accepted). The render
		// side shows it as the "Dynamic Drive" fallback entry (module and gamma boost off).
		void PublishRejection(const std::string& reason);
		std::string PublishedRejection() const;
		uint64_t RejectionGeneration() const { return rejectionGeneration.load(std::memory_order_acquire); }
		// D4 #4: broken/missing [led_drive.Default] profile_file reason ("" = valid/unused).
		// The render side shows it as the "Dynamic Drive profile" fallback entry.
		void PublishProfileProblem(const std::string& reason);
		std::string PublishedProfileProblem() const;
		uint64_t ProfileProblemGeneration() const { return profileProblemGeneration.load(std::memory_order_acquire); }
		std::shared_ptr<LedDriveModule> Module() const;
		// F181: monotonic generation bumped whenever the published LedDriveModule instance changes.
		uint64_t ModuleGeneration() const { return moduleGeneration.load(std::memory_order_acquire); }
		// led_lookahead_ms: the LED's own walk depth (0 without a module or an observer).
		size_t WantedLookaheadFrames() const;
		// F20: read-only access to the published queued-frame look-ahead observer (atomic load).
		std::shared_ptr<QueuedFrameStatistics::IObserver> WalkObserver() const;
		// F20: Feeds a host snapshot of queued ahead frames into the published look-ahead observer
		// (BeginWalk -> WantsFrame -> ObserveFrame, oldest-first, capped by WantedLookaheadFrames()).
		// Returns the future frame count reported to BeginWalk (0 when no observer is active).
		struct AheadWalkEntry
		{
			uint64_t sourceSequence = 0;
			const VpvAnalysisLumaSource* luma = nullptr;
			QueuedFrameStatistics::PictureRect activePicture{};
		};
		size_t RunLookaheadWalk(const AheadWalkEntry* entries, size_t count, size_t firstFramesAhead = 1u) const;

	protected:
		std::shared_ptr<QueuedFrameStatistics::IObserver>& walkObserver;
		std::shared_ptr<LedDriveModule> module;   // atomic access only
		std::atomic<uint64_t> moduleGeneration{ 0 };
		std::atomic<double> gammaBoost{ 0.0 };
		std::atomic<double> compensationEotf{ 2.41 };
		std::atomic<double> knee{ 0.08 };
		std::atomic<double> boostKnee{ 0.0 };
		std::atomic<double> boostKneeWidth{ 0.05 };
		std::atomic<bool> wtwPassthrough{ true };
		std::atomic<bool> btbPassthrough{ true };
		std::atomic<double> shadowLift{ 0.0 };
		mutable std::mutex rejectionMutex;
		std::string rejection;                            // rejectionMutex
		std::atomic<uint64_t> rejectionGeneration{ 0 };   // bumped when the reason changes
		std::string profileProblem;                       // rejectionMutex
		std::atomic<uint64_t> profileProblemGeneration{ 0 }; // bumped when profileProblem changes
	};

	// What the host knows that the adapter needs; built by the host per call (cheap).
	struct HostContext
	{
		// The render side inside the renderer's Impl (its DynamicDriveFrame); null while there
		// is no Impl.
		DynamicDriveShared* frame = nullptr;
		// Slot drive.projector_control runs (off in the Original pathway, ADR-0019, or in
		// pipeline_slots_off): the RS-232 LED/CNTR drive may be started. True without an Impl.
		bool projectorAllowed = true;
		// True once Impl::Initialize has resolved pipelineSlots; false during Build() before Initialize().
		bool implInitialized = true;
		// GetTickCount64() of the last libplacebo render start (0 = none): the connection
		// test's "video is playing" check when no module runs.
		uint64_t lastRenderStartedTick = 0;
		// Keeps the owning ImplState alive while `frame` is accessed across threads.
		std::shared_ptr<const void> ownerKeepAlive;
		// F131: optional host callback invoked when the idle-restore timer fires so the host
		// renders one neutral non-video repaint BEFORE the projector light is raised.
		std::function<void()> requestIdleNeutralRepaint;
	};

	class DynamicDriveHost
	{
	public:
		explicit DynamicDriveHost(std::mutex& rendererStateMutex);
		~DynamicDriveHost();
		DynamicDriveHost(const DynamicDriveHost&) = delete;
		DynamicDriveHost& operator=(const DynamicDriveHost&) = delete;

		// Settings snapshot applied (the host passes the snapshot's "source" variable; "file" is
		// the DirectShow filter's FileHost, the only place the drive is parked between files).
		void ApplySnapshot(const std::shared_ptr<const ConfigFile>& configuration,
			const std::string& sourceKind, const HostContext& context, bool deferUntilAttach = false);
		// W23-NEON-H1 / W23-REG-H3: sync running pathway and apply/defer snapshot once accepted (caller holds stateMutex).
		void ApplyAcceptedSnapshot(const void* rendererHost, const ConfigFile* candidateConfig,
			bool hasExplicitPathway, bool explicitOriginalPathway,
			const std::shared_ptr<const ConfigFile>& snapshotConfig, const std::string& sourceKind,
			const HostContext& context, bool rebuilding, bool implInitialized, bool candidateProjectorAllowedIn = true);

		// A new Impl was built: publish the module, its look-ahead observer and the hook's
		// parameters to the render side.
		void Attach(const HostContext& context);

		// Renderer destruction (before the Impl goes): in the filter process the running drive
		// is parked for the next graph instead of returning the projector to full light.
		void ParkForHoldover(const HostContext& context);

		// RS-232 connection test (IVideoRenderer::SuspendLedDriveForTest / ResumeLedDriveAfterTest).
		bool SuspendForTest(const HostContext& context, std::string& reason);
		void ResumeAfterTest(const HostContext& context);

		// The forced shutdown's LED stop (IVideoRenderer::StopLedDriveForShutdown). Never waits
		// for the state lock: reads the render side's copy or the host's lockless atomic copy,
		// plus any module active or queued on lifecycleWorker.
		bool StopForShutdown(const HostContext& context);

		// Calibration patterns: the drive stops at full light while patterns show; returns true
		// when a running module was stopped. ResumeAfterCalibration restarts it (no-op when the
		// patterns did not stop one).
		bool SuspendForCalibration(const HostContext& context);
		void ResumeAfterCalibration(const HostContext& context);

		// The "Dynamic Drive" status line (IVideoRenderer::GetLedDriveStatus): "off" without a module.
		std::string StatusText() const;

		// F131: registers the host callback that requests one neutral non-video repaint when
		// led_idle_restore_s expires so the projector light raises strictly AFTER neutral output is shown.
		// Takes stateMutex; persists across module recreations.
		void SetIdleRepaintCallback(std::function<void()> callback);

		// Tests.
		// Overrides the serial-port factory used when Update() constructs a new LedDriveModule
		// (empty = production ArbitratedSerialPortFactory()). Takes stateMutex.
		void SetPortFactoryForTest(std::function<std::unique_ptr<ISerialPort>()> factory);
		std::shared_ptr<LedDriveModule> Module() const;
		bool Suspended() const { return suspended; }
		uint32_t HoldoverMs() const { return holdoverMs; }
		const DynamicDriveParams& Params() const { return params; }
		const std::string& Rejection() const { return rejection; }
		const std::string& ProfileProblem() const { return profileProblem; }

	private:
		struct LifecycleWorker;
		void Update(const ConfigFile& configuration, const HostContext& context);
		// Takes the module out of the host and the render side (the caller holds the state lock).
		std::shared_ptr<LedDriveModule> DetachLocked(const HostContext& context);

		std::mutex& stateMutex;
		// The module lives here rather than in the Impl, so internal renderer resets neither
		// restart it nor return the projector to full light. Recreated only when its
		// configuration sections change. Atomic access only (GEM-188: lockless StatusText / shutdown).
		std::shared_ptr<LedDriveModule> module;
		std::string signature;
		std::string aliasConflict;   // [led_drive*] and [dynamic_drive*] both present (logged once)
		// RS-232 connection test: the configuration the drive is restarted from, and whether it
		// is stopped for a test.
		std::shared_ptr<const ConfigFile> configuration;
		bool suspended = false;
		// W23-REG-H3: a snapshot deferred while an outgoing Original/uninitialized Impl awaits rebuild.
		bool deferredSnapshot = false;
		// W23-C2-S2-H3: authoritative pathway & drive.projector_control allowance from ApplyAcceptedSnapshot (atomic; written under stateMutex).
		std::atomic<bool> explicitOriginal;
		std::atomic<bool> candidateProjectorAllowed;
		// file_led_holdover_ms while the applied snapshot says source=file; 0 for the capture
		// app, whose drive is never parked (LedDriveHoldover.h).
		uint32_t holdoverMs = 0;
		// gamma_boost (and the hook's knee/EOTF) as last published, for new Impls.
		DynamicDriveParams params;
		// The calibration patterns stopped the drive (restarted when they end).
		bool calibrationSuspended = false;
		// Bug hunt 31 H1: the last validation error ("" = valid), published to the render side.
		std::string rejection;
		// GEM-188: atomic snapshot of rejection for lockless StatusText() reads.
		std::shared_ptr<const std::string> statusRejection;
		// D4 #4: broken/missing LED profile_file warning ("" = valid/unused), surfaced in fallback & StatusText().
		std::string profileProblem;
		std::shared_ptr<const std::string> statusProfileProblem;
		// GEM-190: single background worker for non-blocking Stop()/ordered Start() handoff under stateMutex.
		std::unique_ptr<LifecycleWorker> lifecycleWorker;
		// Test-only serial-port factory override (empty in production -> ArbitratedSerialPortFactory()).
		std::function<std::unique_ptr<ISerialPort>()> portFactoryForTest;
		// F131: host callback requesting one neutral non-video repaint before idle light restore.
		std::function<void()> idleRepaintCallback;
	};
}
