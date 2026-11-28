// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Target-only display topology session lifecycle and bounded shutdown restore,
// moved out of Bill's VideoProcessorApp.cpp into compiled VP-V GUI code.
#include <pch.h>

#include "VideoProcessorApp.h"

#include <CaptureDisplayFixes.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayTopologySession.h>
#include <GuiLifecyclePolicy.h>
#include <SessionEndShutdown.h>

#include <mutex>
#include <stdexcept>
#include <string>

namespace
{
	// Bug hunt 2 (2026-10-17): the forced-exit watchdog may restore from its
	// own thread. Bug hunt 3 (SH4): a timed mutex, so that path can give up.
	std::timed_mutex& DisplayTopologyRestoreMutex()
	{
		static std::timed_mutex restoreMutex;
		return restoreMutex;
	}
}

namespace AppBootstrap
{
	bool LoadTargetOnlyDisplaySessionMode()
	{
		ConfigFile config;
		std::string value;
		if (!config.Load())
			return false;
		// Restore switch (post-merge audit 2026-10-17): [general] capture_display_fixes,
		// before the target-only session picks its mode (the dialog re-reads it on Apply).
		bool captureDisplayFixes = true;
		if (config.TryGetBool("general", "capture_display_fixes", captureDisplayFixes))
			CaptureDisplayFixes::Set(captureDisplayFixes);
		if (!config.TryGetString("general",
			"fullscreen_monitor_session_mode", value))
			return false;
		value = ConfigFile::NormalizeName(value);
		if (value.empty() || value == "existing")
			return false;
		if (value == "target-only")
			return true;
		throw std::runtime_error(
			"Invalid fullscreen_monitor_session_mode: expected existing or target-only");
	}

	void RecoverDisplayTopologyAtStartup(const std::string& statePath)
	{
		if (!DisplayTopologySession::HasPendingRecovery(statePath))
			return;
		// audit 2026-10-16: an unrestorable saved topology (e.g. a display is
		// gone) used to exit silently on every start. Fall back, quarantine
		// the record and keep starting.
		bool restored = false;
		bool quarantined = false;
		std::string error;
		if (!DisplayTopologySession::RecoverPendingAtStartup(
			statePath, "startup-recovery", restored,
			quarantined, error))
		{
			DebugLog::Log(
				"Startup display recovery failed: restored=%d quarantined=%d "
				"error=%s action=continue-startup",
				restored ? 1 : 0, quarantined ? 1 : 0, error.c_str());
		}
	}
}

bool CVideoProcessorApp::BeginTargetOnlyDisplaySession(const CString& target,
	const char* reason)
{
	if (m_targetOnlyDisplaySessionActive || !AppBootstrap::LoadTargetOnlyDisplaySessionMode())
		return false;
	std::string error;
	if (DisplayTopologySession::BeginTargetOnly(
		static_cast<LPCTSTR>(target), m_displayRecoveryStatePath, error))
	{
		m_targetOnlyDisplaySessionActive = true;
		DebugLog::Log("Target-only display session entered: reason=%s", reason);
		return true;
	}
	DebugLog::Log("Target-only display session skipped: reason=%s %s; continuing with existing fullscreen fallback", // VPV-FALLBACK target-only-display-session: app-level Win32 SetDisplayConfig fallback before/outside any renderer FallbackStatus
		reason, error.c_str());
	return false;
}

bool CVideoProcessorApp::RestoreDisplayTopology(const char* reason)
{
	std::lock_guard<std::timed_mutex> lock(DisplayTopologyRestoreMutex());
	return RestoreDisplayTopologyLocked(reason);
}

bool CVideoProcessorApp::RestoreDisplayTopologyBounded(const char* reason,
	uint32_t lockTimeoutMs, bool* skipped)
{
	bool wasSkipped = false;
	const bool restored = ShutdownDeadline::RunWithTimedLock(
		DisplayTopologyRestoreMutex(), lockTimeoutMs,
		[this, reason]() { return RestoreDisplayTopologyLocked(reason); }, wasSkipped);
	if (wasSkipped)
		DebugLog::Log("Display topology restore skipped: reason=%s another thread holds the restore " // VPV-FALLBACK display-topology-restore: app-level shutdown/restore mutex busy; pending recovery record retained for next start
			"(timeout_ms=%u); the pending record stays for the next start", reason, lockTimeoutMs);
	if (skipped)
		*skipped = wasSkipped;
	return restored;
}

bool CVideoProcessorApp::RestoreDisplayTopologyLocked(const char* reason)
{
	if (!m_targetOnlyDisplaySessionActive &&
		!DisplayTopologySession::HasPendingRecovery(m_displayRecoveryStatePath))
		return true;
	bool restored = false;
	std::string error;
	const bool success = DisplayTopologySession::RestorePending(
		m_displayRecoveryStatePath, reason, restored, error);
	if (success)
		m_targetOnlyDisplaySessionActive = false;
	else
		DebugLog::Log("Display topology restore remains pending: reason=%s error=%s",
			reason, error.c_str());
	return success;
}
