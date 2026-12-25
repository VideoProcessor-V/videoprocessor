// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Renderer failure retry, fullscreen teardown, shutdown deadline/watchdog,
// forced exit, LED shutdown restore, Windows session-end handling and bounded
// shutdown worker waits in namespace VpvGui (zero out-of-line Bill methods).
#include "pch.h"

#include "VpvGuiController.h"

#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/gui/RendererRetryPolicy.h>
#include <VP-V/gui/VpvShutdownAndRetry.h>
#include <VP-V/core/lib/GuiLifecyclePolicy.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <VP-V/modules/drive/projector_control/LedShutdownRestore.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace VpvGui
{
void HandleRendererFailureFullscreen(VpvGuiInternal::DialogState& s,
	const char* site,
	const RendererFailureHost& host)
{
	const bool isOriginal = host.originalPathway || Vpv::RunningPathway::Original();
	if (isOriginal)
	{
		ResetRendererFailureRetry(s, "original-pathway");
		s.lastFullscreenIntentBeforeFailure = false;
		return;
	}
	VpvGuiRetry::RetryDecisionState ds;
	ds.keepFullscreenAndAutoRetry = s.rendererFailureKeepFullscreen;
	ds.fullscreenSuspendedByFailure = s.fullscreenSuspendedByRendererFailure;
	ds.lastFullscreenIntentBeforeFailure = s.lastFullscreenIntentBeforeFailure;
	ds.lastObservedState = s.lastObservedRendererState == RendererState::RENDERSTATE_FAILED
		? VpvGuiRetry::ObservedRendererState::Failed
		: VpvGuiRetry::ObservedRendererState::NonFailed;
	ds.attemptsMade = s.rendererFailureRetryAttempt;
	ds.nextRetryTick = s.rendererFailureNextRetryTick;

	VpvGuiRetry::FailureEventInput in;
	in.originalPathway = false;
	in.fullscreenIntent = host.fullscreenIntent;
	in.terminalFailure = host.queueLaunchContractTerminalFailure;
	in.nowTick = GetTickCount64();

	const bool wasSuspended = s.fullscreenSuspendedByRendererFailure;
	const VpvGuiRetry::FailureEventDecision decision =
		VpvGuiRetry::DecideRendererFailureEvent(ds, in);

	s.fullscreenSuspendedByRendererFailure = ds.fullscreenSuspendedByFailure;
	s.rendererFailureRetryAttempt = ds.attemptsMade;
	s.rendererFailureNextRetryTick = ds.nextRetryTick;

	switch (decision.action)
	{
	case VpvGuiRetry::FailureEventAction::IgnoreOriginalPathway:
		return;
	case VpvGuiRetry::FailureEventAction::ClearFullscreenManualOnly:
		if (host.clearFullscreenCheck)
			host.clearFullscreenCheck();
		return;
	case VpvGuiRetry::FailureEventAction::TerminalStop:
		if (host.fullscreenIntent && !wasSuspended)
		{
			DebugLog::Log(
				"Renderer failure fullscreen suspended: site=%s intent=kept "
				"topology=retained host=%p",
				site, host.fullscreenHostHwnd);
		}
		s.rendererRenderingSinceTick = 0;
		return;
	case VpvGuiRetry::FailureEventAction::AlreadyScheduled:
		s.rendererRenderingSinceTick = 0;
		DebugLog::Log(
			"Renderer failure retry already scheduled: site=%s attempt=%u",
			site, decision.attemptNumber);
		return;
	case VpvGuiRetry::FailureEventAction::RetryCapReachedLogOnce:
		s.rendererRenderingSinceTick = 0;
		DebugLog::Log(
			"Renderer failure retry stopped: site=%s after %u automatic attempt(s); "
			"use Restart Renderer",
			site, decision.attemptNumber);
		return;
	case VpvGuiRetry::FailureEventAction::RetryCapExhausted:
		s.rendererRenderingSinceTick = 0;
		return;
	case VpvGuiRetry::FailureEventAction::ScheduleRetry:
		if (host.fullscreenIntent && !wasSuspended)
		{
			DebugLog::Log(
				"Renderer failure fullscreen suspended: site=%s intent=kept "
				"topology=retained host=%p",
				site, host.fullscreenHostHwnd);
		}
		s.rendererRenderingSinceTick = 0;
		DebugLog::Log(
			"Renderer failure retry scheduled: site=%s attempt=%u delay_ms=%u "
			"fullscreen_intent=%d",
			site, decision.attemptNumber, decision.delayMs,
			host.fullscreenIntent ? 1 : 0);
		return;
	}
}

void ResetRendererFailureRetry(VpvGuiInternal::DialogState& s,
	const char* reason)
{
	if (s.rendererFailureRetryAttempt == 0 &&
		s.rendererFailureNextRetryTick == 0 &&
		!s.fullscreenSuspendedByRendererFailure)
		return;
	DebugLog::Log(
		"Renderer failure retry cleared: reason=%s attempts=%u "
		"fullscreen_suspended=%d",
		reason, s.rendererFailureRetryAttempt,
		s.fullscreenSuspendedByRendererFailure ? 1 : 0);
	s.rendererFailureRetryAttempt = 0;
	s.rendererFailureNextRetryTick = 0;
	s.fullscreenSuspendedByRendererFailure = false;
}

void PollRendererFailureRetry(VpvGuiInternal::DialogState& s,
	ULONGLONG now,
	const RetryPollContext& ctx)
{
	const bool isOriginal = ctx.originalPathway || Vpv::RunningPathway::Original();
	if (isOriginal)
	{
		ResetRendererFailureRetry(s, "original-pathway");
		s.lastFullscreenIntentBeforeFailure = false;
		s.rendererRenderingSinceTick = 0;
		return;
	}
	VpvGuiRetry::RetryDecisionState ds;
	ds.keepFullscreenAndAutoRetry = s.rendererFailureKeepFullscreen;
	ds.fullscreenSuspendedByFailure = s.fullscreenSuspendedByRendererFailure;
	ds.lastFullscreenIntentBeforeFailure = s.lastFullscreenIntentBeforeFailure;
	ds.lastObservedState = s.lastObservedRendererState == RendererState::RENDERSTATE_FAILED
		? VpvGuiRetry::ObservedRendererState::Failed
		: VpvGuiRetry::ObservedRendererState::NonFailed;
	ds.attemptsMade = s.rendererFailureRetryAttempt;
	ds.nextRetryTick = s.rendererFailureNextRetryTick;

	VpvGuiRetry::RetryPollInput in;
	in.originalPathway = false;
	in.rendererPresent = ctx.renderer != nullptr;
	in.rendererRendering = ctx.rendererState == RendererState::RENDERSTATE_RENDERING;
	in.rendererFailed = ctx.rendererState == RendererState::RENDERSTATE_FAILED;
	in.wantToTerminate = ctx.wantToTerminate;
	in.terminalFailure = ctx.queueLaunchContractTerminalFailure;
	in.constructionActive = ctx.rendererConstructionActive;
	in.retirementPending = ctx.rendererRetirementPending;
	in.failedRetirement = ctx.hasFailedRendererRetirement;
	in.captureReady = ctx.hasCaptureDevice &&
		ctx.captureDeviceState == CaptureDeviceState::CAPTUREDEVICESTATE_CAPTURING &&
		ctx.captureVideoState != nullptr && ctx.captureVideoState->valid;
	in.fullscreenIntent = ctx.fullscreenIntent;
	in.nowTick = now;
	in.renderingSinceTick = s.rendererRenderingSinceTick;

	const VpvGuiRetry::RetryPollDecision decision =
		VpvGuiRetry::DecideRendererFailureRetryPoll(ds, in);

	s.rendererRenderingSinceTick = decision.nextRenderingSinceTick;
	if (decision.clearRetryForSustainedRendering)
		ResetRendererFailureRetry(s, "renderer-rendering-sustained");
	s.fullscreenSuspendedByRendererFailure = ds.fullscreenSuspendedByFailure;
	s.rendererFailureRetryAttempt = ds.attemptsMade;
	s.rendererFailureNextRetryTick = ds.nextRetryTick;
	if (decision.resetObservedStateToUnknown)
		s.lastObservedRendererState = RendererState::RENDERSTATE_UNKNOWN;
	if (!decision.triggerRestart)
		return;

	DebugLog::Log(
		"Renderer failure automatic retry: attempt=%u fullscreen_intent=%d "
		"fullscreen_suspended=%d fullscreen_restored=%d",
		decision.attemptNumber,
		ctx.fullscreenIntent ? 1 : 0,
		s.fullscreenSuspendedByRendererFailure ? 1 : 0,
		decision.restoreFullscreenCheck ? 1 : 0);
	if (decision.restoreFullscreenCheck && ctx.restoreFullscreenCheck)
		ctx.restoreFullscreenCheck();
	if (ctx.restartRenderer)
		ctx.restartRenderer();
}

void TeardownUnwantedFullscreenHost(const char* site,
	const FullscreenTeardownContext& ctx)
{
	if (ctx.wantToTerminate || ctx.fullscreenChecked ||
		!ctx.hasFullscreenWindow || ctx.preserveForProfileRestart ||
		ctx.hasRenderer || ctx.rendererRetirementPending ||
		ctx.hasFailedRendererRetirement || ctx.rendererConstructionActive ||
		ctx.fullscreenRetargetPending)
		return;
	DebugLog::Log("Fullscreen host removed: site=%s capture_state=%d",
		site, static_cast<int>(ctx.captureDeviceState));
	if (ctx.destroyFullscreenWindow)
		ctx.destroyFullscreenWindow();
	if (ctx.restoreDisplayTopology)
		ctx.restoreDisplayTopology("fullscreen-off");
}

void BringShutdownDeadlineForwardForBlockedRetirement(
	VpvGuiInternal::DialogState& s)
{
	s.shutdownDeadline.BringForward(
		GetTickCount64(), ShutdownBlockedRetirementDeadlineMs);
}

void CancelShutdownWatchdog(VpvGuiInternal::DialogState& s)
{
	if (s.shutdownWatchdog)
	{
		{
			std::lock_guard<std::mutex> lock(s.shutdownWatchdog->mutex);
			s.shutdownWatchdog->cancelled = true;
			s.shutdownWatchdog->onTimeout = nullptr;
		}
		s.shutdownWatchdog->wake.notify_all();
	}
}

void ArmShutdownDeadline(VpvGuiInternal::DialogState& s,
	const char* site,
	const ShutdownRendererSources& rendererSources)
{
	const ULONGLONG now = GetTickCount64();
	if (!s.shutdownDeadline.Arm(now, ShutdownDeadline::ForcedExitDeadlineMs))
		return;
	DebugLog::Log(
		"Application shutdown deadline armed: site=%s deadline_ms=%u "
		"watchdog_ms=%u",
		site, ShutdownDeadline::ForcedExitDeadlineMs,
		ShutdownDeadline::ForcedExitDeadlineMs + ShutdownDeadline::WatchdogGraceMs);

	auto watchdog = std::make_shared<VpvGuiInternal::ShutdownWatchdogState>();
	VpvGuiInternal::DialogState* statePtr = &s;
	watchdog->onTimeout = [statePtr, rendererSources](
		const char* reason, const char* blocking)
	{
		ForceExitProcess(*statePtr, reason, blocking, rendererSources);
	};
	try
	{
		std::thread([watchdog]()
		{
			std::unique_lock<std::mutex> lock(watchdog->mutex);
			if (watchdog->wake.wait_for(lock,
				std::chrono::milliseconds(
					ShutdownDeadline::ForcedExitDeadlineMs +
					ShutdownDeadline::WatchdogGraceMs),
				[&watchdog]() { return watchdog->cancelled; }))
				return;
			auto callback = std::move(watchdog->onTimeout);
			lock.unlock();
			DebugLog::Log(
				"Application shutdown watchdog expired: the UI thread did not "
				"complete or force the exit");
			if (callback)
				callback("shutdown-watchdog", "ui-thread-unresponsive");
		}).detach();
		s.shutdownWatchdog = std::move(watchdog);
	}
	catch (...)
	{
		DebugLog::Log("Application shutdown watchdog could not start; "
			"the UI-timer deadline remains");
	}
}

void PollShutdownDeadline(VpvGuiInternal::DialogState& s,
	ULONGLONG now,
	const ShutdownBlockersContext& ctx)
{
	if (!ctx.wantToTerminate)
		return;
	if (!s.shutdownDeadline.Armed())
		ArmShutdownDeadline(s, "poll", ctx.rendererSources);
	if (ctx.shutdownRendererRetirementBlocked)
		s.shutdownDeadline.BringForward(now, ShutdownBlockedRetirementDeadlineMs);
	if (s.shutdownDeadline.Evaluate(now) != ShutdownDeadline::Decision::Expire)
		return;
	ShutdownDeadline::Blockers blockers;
	blockers.retirementPending = ctx.rendererRetirementPending;
	blockers.failedRetirement = ctx.hasFailedRendererRetirement;
	blockers.retirementShutdownBlocked = ctx.shutdownRendererRetirementBlocked;
	blockers.constructionActive = ctx.rendererConstructionActive;
	blockers.captureStopping = ctx.captureStopInProgress ||
		ctx.captureDeviceState == CaptureDeviceState::CAPTUREDEVICESTATE_STOPPING;
	blockers.rendererPresent = ctx.hasRenderer;
	blockers.capturePresent = ctx.hasCaptureDevice;
	DebugLog::Log(
		"Application shutdown deadline expired: blocking=%s elapsed_ms=%llu "
		"retirement_pending=%d retirement_failed=%d retirement_blocked=%d "
		"construction=%d capture_state=%d capture_stop_in_progress=%d "
		"renderer=%d renderer_state=%d retiring=%S action=forced-exit",
		ShutdownDeadline::Describe(blockers),
		static_cast<unsigned long long>(now - s.shutdownDeadline.ArmedAt()),
		blockers.retirementPending ? 1 : 0, blockers.failedRetirement ? 1 : 0,
		blockers.retirementShutdownBlocked ? 1 : 0,
		blockers.constructionActive ? 1 : 0,
		static_cast<int>(ctx.captureDeviceState),
		ctx.captureStopInProgress ? 1 : 0,
		blockers.rendererPresent ? 1 : 0, static_cast<int>(ctx.rendererState),
		static_cast<LPCTSTR>(ctx.retiringRendererName));
	ForceExitProcess(s, "shutdown-deadline",
		ShutdownDeadline::Describe(blockers), ctx.rendererSources);
}

void ForceExitProcess(VpvGuiInternal::DialogState& s,
	const char* reason,
	const char* blocking,
	const ShutdownRendererSources& rendererSources)
{
	if (s.forcedShutdownStarted.exchange(true))
	{
		Sleep(ShutdownDeadline::WatchdogGraceMs);
		TerminateProcess(GetCurrentProcess(), ShutdownDeadline::ForcedExitCode);
		for (;;)
			Sleep(INFINITE);
	}
	const bool uiThread = ::GetCurrentThreadId() == s.uiThreadId;
	const ShutdownDeadline::ForcedExitPlan plan =
		ShutdownDeadline::PlanForcedExit(ShutdownDeadline::Blockers{});
	DebugLog::Log("Forced shutdown: reason=%s blocking=%s thread=%s",
		reason, blocking, uiThread ? "ui" : "watchdog");
	try
	{
		CrashState::Global().SetValue("exit",
			std::string("forced shutdown: ") + reason + " (" + blocking + ")");
	}
	catch (...) {}

	const bool isOriginal = Vpv::RunningPathway::Original();

	// 0. Cancel running RS-232 test so it restores the projector light (VP-V only).
	if (!isOriginal)
	{
		CancelProjectorTestForExit(s,
			ShutdownDeadline::ProjectorTestCancelTimeoutMs, "forced-shutdown");
	}

	// 1. LED (Dynamic Drive) restore on every reachable renderer (VP-V only).
	if (!isOriginal && plan.restoreLed)
	{
		std::vector<std::shared_ptr<IVideoRenderer>> renderers =
			RestoreLedForExit(s, "Forced shutdown", uiThread, rendererSources);
		// Deliberately leaked: blocked backends must not re-enter destructors.
		for (std::shared_ptr<IVideoRenderer>& renderer : renderers)
			new std::shared_ptr<IVideoRenderer>(std::move(renderer));
	}

	// 2. Bounded target-only display topology restore.
	if (plan.restoreTopology)
	{
		bool skipped = false;
		const bool restored = RestoreDisplayTopologyBounded(s,
			"forced-shutdown", ShutdownDeadline::TopologyLockTimeoutMs, &skipped);
		DebugLog::Log( // VPV-FALLBACK forced-shutdown: watchdog process-termination path, no live renderer FallbackStatus
			"Forced shutdown topology restore: %s",
			restored ? "done-or-not-needed"
				: (skipped ? "skipped (restore mutex busy; kept for the next start)"
					: "pending (kept for the next start)"));
	}

	// 3. Crash state kept: a forced exit is not a clean exit.
	DebugLog::Log(
		"Forced shutdown: terminating process exit_code=%u crash_state=%s",
		ShutdownDeadline::ForcedExitCode, plan.keepCrashState ? "kept" : "deleted");
	Vpv::Diagnostics::GlobalLogSizeGuard().SetEnabled(false);
	CrashState::Global().Stop(!plan.keepCrashState);
	DEBUGLOG_SHUTDOWN();
	TerminateProcess(GetCurrentProcess(), ShutdownDeadline::ForcedExitCode);
	for (;;)
		Sleep(INFINITE);
}

std::vector<std::shared_ptr<IVideoRenderer>> RestoreLedForExit(
	VpvGuiInternal::DialogState& s,
	const char* site,
	bool uiThread,
	const ShutdownRendererSources& rendererSources)
{
	std::vector<std::shared_ptr<IVideoRenderer>> renderers;
	const auto add = [&renderers](std::shared_ptr<IVideoRenderer> renderer)
	{
		if (renderer && std::find(renderers.begin(), renderers.end(),
			renderer) == renderers.end())
			renderers.push_back(std::move(renderer));
	};
	if (rendererSources.currentRenderer)
		add(rendererSources.currentRenderer());
	{
		std::lock_guard<std::mutex> lock(s.shutdownRetiringRendererMutex);
		add(s.shutdownRetiringRenderer.lock());
	}
	if (uiThread && rendererSources.failedRetirementRenderer)
		add(rendererSources.failedRetirementRenderer());
	if (renderers.empty())
	{
		DebugLog::Log("%s LED restore: no renderer reachable "
			"(an exited renderer restored its drive when it stopped)", site);
	}
	for (const std::shared_ptr<IVideoRenderer>& renderer : renderers)
	{
		const LedDrive::BoundedRestoreResult restore = LedDrive::RunBoundedRestore(
			[renderer]() { return VpvCalls::StopLedDriveForShutdown(renderer.get()); },
			ShutdownLedRestoreTimeoutMs);
		DebugLog::Log("%s LED restore: %s (timeout_ms=%u)", site,
			LedDrive::Name(restore), ShutdownLedRestoreTimeoutMs);
	}
	return renderers;
}

bool CancelProjectorTestForExit(VpvGuiInternal::DialogState& s,
	DWORD timeoutMs,
	const char* site)
{
	std::shared_ptr<VpvGuiInternal::ProjectorTestShared> shared;
	{
		std::lock_guard<std::mutex> lock(s.projectorTestSharedMutex);
		shared = s.projectorTestShared;
	}
	if (!shared)
		return true;
	shared->cancel->store(true);
	std::unique_lock<std::mutex> lock(shared->mutex);
	const bool done = shared->doneChanged.wait_for(lock,
		std::chrono::milliseconds(timeoutMs),
		[&shared]() { return shared->done; });
	DebugLog::Log("RS-232 connection test cancelled at %s: %s (timeout_ms=%lu)",
		site, done ? "finished, light put back" : "still running", timeoutMs);
	return done;
}

void HandleDialogCancel(const std::function<void()>& requestClose)
{
	if (ApplicationShutdownPolicy::RoutesCancelThroughClose(IDCANCEL))
	{
		DebugLog::Log("Dialog cancel (IDCANCEL) routed through the close path");
		if (requestClose)
			requestClose();
	}
}

BOOL HandleQueryEndSession(VpvGuiInternal::DialogState& s)
{
	SessionEnd::Steps steps;
	steps.log = [](const char* phase) { DebugLog::Log("Windows %s", phase); };
	const SessionEnd::Outcome outcome =
		SessionEnd::Handle(WM_QUERYENDSESSION, 0, 0, steps, s.sessionEndRan);
	return static_cast<BOOL>(outcome.result);
}

void HandleEndSession(VpvGuiInternal::DialogState& s,
	BOOL ending,
	const ShutdownRendererSources& rendererSources)
{
	SessionEnd::Steps steps;
	steps.log = [](const char* phase) { DebugLog::Log("Windows %s", phase); };
	const bool uiThread = ::GetCurrentThreadId() == s.uiThreadId;
	if (!Vpv::RunningPathway::Original())
	{
		steps.cancelProjectorTest = [&s]()
		{
			CancelProjectorTestForExit(s,
				ShutdownDeadline::ProjectorTestCancelTimeoutMs, "session-end");
		};
		steps.restoreLed = [&s, uiThread, &rendererSources]()
		{
			for (std::shared_ptr<IVideoRenderer>& renderer :
				RestoreLedForExit(s, "Session end", uiThread, rendererSources))
			{
				new std::shared_ptr<IVideoRenderer>(std::move(renderer));
			}
		};
	}
	steps.restoreTopology = [&s]()
	{
		return RestoreDisplayTopologyBounded(s, "session-end",
			ShutdownDeadline::TopologyLockTimeoutMs);
	};
	steps.markCrashState = [](bool clean)
	{
		try { CrashState::Global().SetValue("exit", "Windows session end"); }
		catch (...) {}
		CrashState::Global().Stop(clean);
	};
	steps.finish = [&s]()
	{
		s.forcedShutdownStarted.store(true);
		Vpv::Diagnostics::GlobalLogSizeGuard().SetEnabled(false);
		DebugLog::Log("Windows session end: process exits (exit_code=0)");
		DEBUGLOG_SHUTDOWN();
		TerminateProcess(GetCurrentProcess(), 0);
	};
	SessionEnd::Handle(WM_ENDSESSION, ending ? TRUE : FALSE, 0, steps, s.sessionEndRan);
}

bool WaitForShutdownWorkers(VpvGuiInternal::DialogState& s,
	DWORD timeoutMs,
	const ShutdownWorkersContext& ctx)
{
	const ULONGLONG deadline = GetTickCount64() + timeoutMs;
	const auto waitBounded = [deadline](HANDLE handle)
	{
		if (!handle)
			return true;
		for (;;)
		{
			const ULONGLONG now = GetTickCount64();
			const DWORD remaining = now >= deadline
				? 0
				: static_cast<DWORD>(deadline - now);
			const DWORD waitResult = MsgWaitForMultipleObjectsEx(
				1, &handle, remaining, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
			if (waitResult == WAIT_OBJECT_0)
				return true;
			if (waitResult != WAIT_OBJECT_0 + 1)
				return false;
			MSG message;
			PeekMessage(&message, nullptr, WM_NULL, WM_NULL, PM_NOREMOVE);
		}
	};
	if (ctx.requestRetirementClose)
		ctx.requestRetirementClose();
	const bool retirementDone = waitBounded(ctx.retirementThreadHandle);
	if (retirementDone)
		Vpv::PluginGuard::ShutdownAttachedPlugins();
	bool resetDone = true;
	if (ctx.closeResetCoordinator)
	{
		ctx.closeResetCoordinator();
		resetDone = waitBounded(ctx.resetCoordinatorThreadHandle);
	}
	if (ctx.livenessWatchdogStopEvent)
		SetEvent(ctx.livenessWatchdogStopEvent);
	const bool livenessDone =
		ctx.waitLivenessWatchdog ? ctx.waitLivenessWatchdog(deadline) : true;
	if (ctx.unifiedActionCancelEvent)
		SetEvent(ctx.unifiedActionCancelEvent);
	if (ctx.cancelUnifiedActions)
		ctx.cancelUnifiedActions();
	const bool unifiedDone =
		ctx.waitUnifiedActions ? ctx.waitUnifiedActions(deadline) : true;
	bool projectorTestDone = true;
	{
		const ULONGLONG now = GetTickCount64();
		const DWORD remaining = now >= deadline
			? 0
			: static_cast<DWORD>(deadline - now);
		projectorTestDone = CancelProjectorTestForExit(s,
			(std::max<DWORD>)(remaining,
				ShutdownDeadline::ProjectorTestCancelTimeoutMs), "exit");
	}
	const bool reportDone = s.reportRun.WaitForExit(deadline, timeoutMs);
	if (!retirementDone || !resetDone || !livenessDone ||
		!unifiedDone || !projectorTestDone || !reportDone)
	{
		DebugLog::Log(
			"Application shutdown workers did not finish: retirement_worker=%s "
			"reset_coordinator=%s liveness_watchdog=%s unified_actions=%s "
			"projector_test=%s state_report=%s timeout_ms=%lu",
			retirementDone ? "done" : "blocked",
			resetDone ? "done" : "blocked",
			livenessDone ? "done" : "blocked",
			unifiedDone ? "done" : "blocked",
			projectorTestDone ? "done" : "blocked",
			reportDone ? "done" : "blocked",
			timeoutMs);
		return false;
	}
	return true;
}
} // namespace VpvGui
