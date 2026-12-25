// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Pure (zero-MFC, zero-Windows) decision helpers for VP-V renderer failure
// auto-retry, fullscreen intent preservation/restore, and Original pathway
// gating. Used by VpvShutdownAndRetry.cpp and directly testable without UI.
#pragma once

#include <VP-V/gui/RendererRetryPolicy.h>

#include <atomic>
#include <cstdint>
#include <functional>

namespace VpvGuiRetry
{
	enum class ObservedRendererState : uint8_t
	{
		NonFailed = 0,
		Failed = 1,
	};

	struct RetryDecisionState
	{
		bool keepFullscreenAndAutoRetry = true;
		bool fullscreenSuspendedByFailure = false;
		bool lastFullscreenIntentBeforeFailure = false;
		ObservedRendererState lastObservedState = ObservedRendererState::NonFailed;
		uint32_t attemptsMade = 0;
		uint64_t nextRetryTick = 0;
	};

	struct FailureEventInput
	{
		bool originalPathway = false;
		bool fullscreenIntent = false;
		bool terminalFailure = false;
		uint64_t nowTick = 0;
	};

	enum class FailureEventAction : uint8_t
	{
		IgnoreOriginalPathway = 0,
		ClearFullscreenManualOnly = 1,
		TerminalStop = 2,
		AlreadyScheduled = 3,
		RetryCapReachedLogOnce = 4,
		RetryCapExhausted = 5,
		ScheduleRetry = 6,
	};

	struct FailureEventDecision
	{
		FailureEventAction action = FailureEventAction::ScheduleRetry;
		uint32_t delayMs = 0;
		uint32_t attemptNumber = 0; // 1-based attempt number for logging
	};

	struct RetryPollInput
	{
		bool originalPathway = false;
		bool rendererPresent = false;
		bool rendererRendering = false;
		bool rendererFailed = false;
		bool wantToTerminate = false;
		bool terminalFailure = false;
		bool constructionActive = false;
		bool retirementPending = false;
		bool failedRetirement = false;
		bool captureReady = false;
		bool fullscreenIntent = false;
		uint64_t nowTick = 0;
		uint64_t renderingSinceTick = 0;
	};

	struct RetryPollDecision
	{
		bool clearRetryForOriginal = false;
		bool clearRetryForSustainedRendering = false;
		bool cancelPendingTick = false;
		bool triggerRestart = false;
		bool restoreFullscreenCheck = false;
		bool resetObservedStateToUnknown = false;
		uint32_t attemptNumber = 0; // 1-based attempt number when triggerRestart is true
		uint64_t nextRenderingSinceTick = 0;
	};

	struct RetryTickInput
	{
		bool originalPathway = false;
		bool currentFullscreenChecked = false;
		bool rendererPresent = false;
		bool rendererRendering = false;
		bool rendererFailed = false;
		bool wantToTerminate = false;
		bool terminalFailure = false;
		bool constructionActive = false;
		bool retirementPending = false;
		bool failedRetirement = false;
		bool captureReady = false;
		uint64_t nowTick = 0;
		uint64_t renderingSinceTick = 0;
	};

	struct RetryTickDecision
	{
		bool failureHandled = false;
		FailureEventDecision failure;
		RetryPollDecision poll;
	};

	inline void ResetRetryState(RetryDecisionState& s)
	{
		s.attemptsMade = 0;
		s.nextRetryTick = 0;
		s.fullscreenSuspendedByFailure = false;
	}

	inline FailureEventDecision DecideRendererFailureEvent(
		RetryDecisionState& s,
		const FailureEventInput& in)
	{
		FailureEventDecision out;
		if (in.originalPathway)
		{
			ResetRetryState(s);
			s.lastFullscreenIntentBeforeFailure = false;
			out.action = FailureEventAction::IgnoreOriginalPathway;
			return out;
		}
		if (!s.keepFullscreenAndAutoRetry)
		{
			out.action = FailureEventAction::ClearFullscreenManualOnly;
			return out;
		}
		if (in.fullscreenIntent && !s.fullscreenSuspendedByFailure)
			s.fullscreenSuspendedByFailure = true;
		if (in.terminalFailure)
		{
			s.nextRetryTick = 0;
			out.action = FailureEventAction::TerminalStop;
			return out;
		}
		if (!RendererFailureRetryShouldSchedule(s.nextRetryTick))
		{
			out.action = FailureEventAction::AlreadyScheduled;
			out.attemptNumber = s.attemptsMade + 1u;
			return out;
		}
		if (!RendererFailureRetryAllowed(s.attemptsMade))
		{
			if (s.attemptsMade == RendererFailureRetryMaxAttempts)
			{
				out.attemptNumber = s.attemptsMade;
				++s.attemptsMade;
				out.action = FailureEventAction::RetryCapReachedLogOnce;
			}
			else
			{
				out.action = FailureEventAction::RetryCapExhausted;
			}
			s.nextRetryTick = 0;
			return out;
		}
		const uint32_t delayMs = RendererFailureRetryDelayMs(s.attemptsMade);
		s.nextRetryTick = in.nowTick + delayMs;
		out.action = FailureEventAction::ScheduleRetry;
		out.delayMs = delayMs;
		out.attemptNumber = s.attemptsMade + 1u;
		return out;
	}

	inline RetryPollDecision DecideRendererFailureRetryPoll(
		RetryDecisionState& s,
		const RetryPollInput& in)
	{
		RetryPollDecision out;
		if (in.originalPathway)
		{
			ResetRetryState(s);
			s.lastFullscreenIntentBeforeFailure = false;
			out.clearRetryForOriginal = true;
			out.nextRenderingSinceTick = 0;
			return out;
		}
		const bool rendering = in.rendererPresent && in.rendererRendering;
		if (!rendering)
		{
			out.nextRenderingSinceTick = 0;
		}
		else
		{
			out.nextRenderingSinceTick = in.renderingSinceTick;
			if (RendererFailureRetryShouldClear(
				rendering, in.renderingSinceTick, in.nowTick))
			{
				ResetRetryState(s);
				out.clearRetryForSustainedRendering = true;
			}
		}
		if (s.nextRetryTick == 0 || in.nowTick < s.nextRetryTick)
			return out;
		if (!s.keepFullscreenAndAutoRetry || in.wantToTerminate || in.terminalFailure)
		{
			s.nextRetryTick = 0;
			out.cancelPendingTick = true;
			return out;
		}
		if (!in.rendererFailed)
		{
			s.nextRetryTick = 0;
			out.cancelPendingTick = true;
			return out;
		}
		if (in.rendererPresent || in.constructionActive ||
			in.retirementPending || in.failedRetirement ||
			!in.captureReady)
		{
			return out;
		}
		s.nextRetryTick = 0;
		++s.attemptsMade;
		// Reset observed state so a synchronous FAILED->FAILED restart re-triggers
		// the transition on the next tick and advances through the full backoff.
		s.lastObservedState = ObservedRendererState::NonFailed;
		out.triggerRestart = true;
		out.restoreFullscreenCheck = in.fullscreenIntent;
		out.resetObservedStateToUnknown = true;
		out.attemptNumber = s.attemptsMade;
		return out;
	}

	inline RetryTickDecision StepRendererFailureRetryTick(
		RetryDecisionState& s,
		const RetryTickInput& in)
	{
		RetryTickDecision out;
		if (in.originalPathway)
		{
			ResetRetryState(s);
			s.lastFullscreenIntentBeforeFailure = false;
			s.lastObservedState = in.rendererFailed
				? ObservedRendererState::Failed
				: ObservedRendererState::NonFailed;
			out.poll.clearRetryForOriginal = true;
			out.poll.nextRenderingSinceTick = 0;
			return out;
		}
		if (!in.rendererFailed)
		{
			s.lastFullscreenIntentBeforeFailure = in.currentFullscreenChecked;
		}
		else if (s.lastObservedState != ObservedRendererState::Failed)
		{
			FailureEventInput failIn;
			failIn.originalPathway = false;
			failIn.fullscreenIntent = s.lastFullscreenIntentBeforeFailure;
			failIn.terminalFailure = in.terminalFailure;
			failIn.nowTick = in.nowTick;
			out.failureHandled = true;
			out.failure = DecideRendererFailureEvent(s, failIn);
		}
		s.lastObservedState = in.rendererFailed
			? ObservedRendererState::Failed
			: ObservedRendererState::NonFailed;

		RetryPollInput pollIn;
		pollIn.originalPathway = false;
		pollIn.rendererPresent = in.rendererPresent;
		pollIn.rendererRendering = in.rendererRendering;
		pollIn.rendererFailed = in.rendererFailed;
		pollIn.wantToTerminate = in.wantToTerminate;
		pollIn.terminalFailure = in.terminalFailure;
		pollIn.constructionActive = in.constructionActive;
		pollIn.retirementPending = in.retirementPending;
		pollIn.failedRetirement = in.failedRetirement;
		pollIn.captureReady = in.captureReady;
		pollIn.fullscreenIntent = in.rendererFailed
			? s.lastFullscreenIntentBeforeFailure
			: in.currentFullscreenChecked;
		pollIn.nowTick = in.nowTick;
		pollIn.renderingSinceTick = in.renderingSinceTick;
		out.poll = DecideRendererFailureRetryPoll(s, pollIn);
		return out;
	}

	// F185: Production close-sequence chokepoint called directly by VpvGuiHost::OnClose
	// (and exercisable directly in BugHunt3ShutdownTests without hand-copied close logic).
	struct CloseSequenceHooks
	{
		std::function<void()> disableLogSizeGuard;
		std::function<void()> armShutdownDeadline;
		std::function<void()> restoreLedForExit;
		std::function<void()> cancelProjectorTestForExit;
		std::function<void()> stopVirtualCaptureFeeder;
		std::function<void()> stopSidecarRpc;
		std::function<void()> stopAmbientSensor;
		std::function<void()> shutdownCalibration;
		std::function<void()> waitReportRun;
	};

	inline void RunCloseSequence(
		std::atomic<bool>& closeSafetyRan,
		std::atomic<bool>& closeTeardownRan,
		bool originalPathway,
		const CloseSequenceHooks& hooks) noexcept
	{
		// 1. Crash safety & forced-exit deadline FIRST (once, on BOTH VP-V and Original).
		if (!closeSafetyRan.exchange(true, std::memory_order_acq_rel))
		{
			if (hooks.disableLogSizeGuard) { try { hooks.disableLogSizeGuard(); } catch (...) {} }
			if (hooks.armShutdownDeadline) { try { hooks.armShutdownDeadline(); } catch (...) {} }
		}

		// Original mode stops here: no light, projector, or VP-V teardown commands.
		if (originalPathway)
			return;

		// 2. VP-V close teardown (once, on VP-V ONLY; re-entry returns at once).
		if (closeTeardownRan.exchange(true, std::memory_order_acq_rel))
			return;

		if (hooks.restoreLedForExit) { try { hooks.restoreLedForExit(); } catch (...) {} }
		if (hooks.cancelProjectorTestForExit) { try { hooks.cancelProjectorTestForExit(); } catch (...) {} }
		if (hooks.stopVirtualCaptureFeeder) { try { hooks.stopVirtualCaptureFeeder(); } catch (...) {} }
		if (hooks.stopSidecarRpc) { try { hooks.stopSidecarRpc(); } catch (...) {} }
		if (hooks.stopAmbientSensor) { try { hooks.stopAmbientSensor(); } catch (...) {} }
		if (hooks.shutdownCalibration) { try { hooks.shutdownCalibration(); } catch (...) {} }
		if (hooks.waitReportRun) { try { hooks.waitReportRun(); } catch (...) {} }
	}

	// F110 (R1 L10 / S7): pure (zero-MFC, zero-Windows) automatic problem report
	// trigger decision. Fires on VP-V when auto_report is enabled both on a renderer
	// failure transition AND when the recovery reset counter increments; never fires
	// on Original pathway or initial startup.
	struct AutoReportPollState
	{
		bool initialized = false;
		uint32_t lastRendererGeneration = 0;
		bool lastWasFailed = false;
		uint64_t lastRecoveryResetCount = 0;
	};

	struct AutoReportPollInput
	{
		bool originalPathway = false;
		bool autoReportEnabled = false;
		uint32_t rendererGeneration = 0;
		bool rendererFailed = false;
		uint64_t recoveryResetCount = 0;
		const char* recoveryReason = nullptr;
	};

	struct AutoReportPollDecision
	{
		bool shouldTrigger = false;
		const char* reason = nullptr;
	};

	inline AutoReportPollDecision StepAutoReportTick(
		AutoReportPollState& s,
		const AutoReportPollInput& in) noexcept
	{
		AutoReportPollDecision out;
		if (in.originalPathway)
		{
			s.initialized = true;
			s.lastRendererGeneration = in.rendererGeneration;
			s.lastWasFailed = false;
			s.lastRecoveryResetCount = in.recoveryResetCount;
			return out;
		}
		if (!s.initialized)
		{
			s.initialized = true;
			s.lastRendererGeneration = in.rendererGeneration;
			s.lastWasFailed = in.rendererFailed;
			s.lastRecoveryResetCount = in.recoveryResetCount;
			return out;
		}
		if (!in.autoReportEnabled)
		{
			s.lastRendererGeneration = in.rendererGeneration;
			s.lastWasFailed = in.rendererFailed;
			s.lastRecoveryResetCount = in.recoveryResetCount;
			return out;
		}
		if (in.rendererFailed && !s.lastWasFailed)
		{
			out.shouldTrigger = true;
			out.reason = "renderer-failed";
		}
		else if (in.recoveryResetCount > s.lastRecoveryResetCount)
		{
			out.shouldTrigger = true;
			out.reason = (in.recoveryReason && in.recoveryReason[0] != '\0')
				? in.recoveryReason
				: "recovery-reset";
		}
		s.lastRendererGeneration = in.rendererGeneration;
		s.lastWasFailed = in.rendererFailed;
		s.lastRecoveryResetCount = in.recoveryResetCount;
		return out;
	}
} // namespace VpvGuiRetry
