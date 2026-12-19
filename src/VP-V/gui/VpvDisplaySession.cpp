// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Target-only display topology session lifecycle and bounded shutdown restore
// in namespace VpvGui / AppBootstrap. Bill's CVideoProcessorApp::RestoreDisplayTopology
// lives natively in Bill's untouched v2.0.11-beta VideoProcessorApp.cpp.
#include <pch.h>

#include "VpvGuiController.h"

#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/lib/CaptureDisplayFixes.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayTopologySession.h>
#include <VP-V/core/lib/GuiLifecyclePolicy.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/output/presentation/DisplayTopologyPolicy.h>

#include <mutex>
#include <set>
#include <stdexcept>
#include <string>

namespace
{
	void LogRetiredGeneralKeyOnceAtBootstrap(const ConfigFile& config, const char* key)
	{
		std::string raw;
		if (!config.TryGetString("general", key, raw))
			return;
		const RetiredSettings::Key* retired = RetiredSettings::FindVpvGeneralKey(key);
		if (!retired)
			return;
		static std::mutex sLoggedMutex;
		static std::set<std::string> sLoggedKeys;
		bool first = false;
		{
			std::lock_guard<std::mutex> guard(sLoggedMutex);
			first = sLoggedKeys.insert(key).second;
		}
		if (first)
			DebugLog::Log("%s", RetiredSettings::KeyNote("general", *retired).c_str());
	}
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
		ConfigFile billConfig;
		const bool billLoaded = billConfig.Load(
			ConfigFile::DEFAULT_FILENAME, ConfigFile::ReadPolicy::Fresh);

		ConfigFile vpvConfig;
		bool haveVpvConfig = false;
		if (billLoaded)
		{
			std::string sidecarErr;
			if (Vpv::SidecarConfig::LoadEffective(billConfig, vpvConfig, nullptr, &sidecarErr))
			{
				haveVpvConfig = true;
			}
			else
			{
				// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed (no VideoProcessor.cfg fallback)
				DebugLog::Log("VP-V display session sidecar config rejected (fail-closed): %s",
					sidecarErr.empty() ? "failed to load vpv.cfg" : sidecarErr.c_str());
			}
		}
		else
		{
			const std::string hostHint = !billConfig.GetLoadedPath().empty()
				? billConfig.GetLoadedPath()
				: std::string(ConfigFile::DEFAULT_FILENAME);
			if (Vpv::SidecarConfig::SidecarExistsFor(hostHint))
			{
				const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostHint);
				if (Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(vpvPath, vpvConfig) &&
					vpvConfig.GetWarnings().empty())
				{
					haveVpvConfig = true;
				}
				else
				{
					const std::string detail = !vpvConfig.GetWarnings().empty()
						? vpvConfig.GetWarnings().front()
						: std::string("failed to read file");
					// VPV-FALLBACK vpv-sidecar-load: standalone vpv.cfg load/parse error fails closed
					DebugLog::Log("VP-V display session standalone vpv.cfg rejected (%s, fail-closed): %s",
						vpvPath.c_str(), detail.c_str());
				}
			}
		}

		if (haveVpvConfig)
		{
			const bool originalPathway = OriginalPathwayForConfig(
				[&vpvConfig](const char* section, const char* key, std::string& out)
				{
					return vpvConfig.TryGetString(section, key, out);
				});
			Vpv::RunningPathway::Latch(originalPathway);
			// OD-10: retired [general] keys (Bill's upstream behaviour is in force in both pathways).
			LogRetiredGeneralKeyOnceAtBootstrap(vpvConfig, "magewell_recover_faults");
			LogRetiredGeneralKeyOnceAtBootstrap(vpvConfig, "capture_display_fixes");
			// Restore switch (post-merge audit 2026-10-17): [general] capture_display_fixes,
			// before the target-only session picks its mode (the dialog re-reads it on Apply).
			if (!originalPathway)
			{
				bool captureDisplayFixes = true;
				if (vpvConfig.TryGetBool("general", "capture_display_fixes", captureDisplayFixes))
					CaptureDisplayFixes::Set(captureDisplayFixes);
				else
					CaptureDisplayFixes::Set(true);
			}
		}

		if (!billLoaded)
			return false;

		std::string value;
		if (!billConfig.TryGetString("general",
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
		if (!Vpv::DisplayTopologyPolicy::HasPendingRecovery(statePath))
			return;
		// audit 2026-10-16: an unrestorable saved topology (e.g. a display is
		// gone) used to exit silently on every start. Fall back, quarantine
		// the record and keep starting.
		bool restored = false;
		bool quarantined = false;
		std::string error;
		if (!Vpv::DisplayTopologyPolicy::RecoverPendingAtStartup(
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

namespace VpvGui
{
	bool BeginTargetOnlyDisplaySession(VpvGuiInternal::DialogState& s,
		const CString& target,
		const char* reason)
	{
		if (s.targetOnlyDisplaySessionActive ||
			!AppBootstrap::LoadTargetOnlyDisplaySessionMode())
			return false;
		std::string error;
		if (Vpv::DisplayTopologyPolicy::BeginTargetOnly(
			static_cast<LPCTSTR>(target), s.displayRecoveryStatePath, error))
		{
			s.targetOnlyDisplaySessionActive = true;
			DebugLog::Log("Target-only display session entered: reason=%s", reason);
			return true;
		}
		// VPV-FALLBACK target-only-display-session: app-level Win32 SetDisplayConfig fallback before/outside renderer FallbackStatus
		DebugLog::Log(
			"Target-only display session skipped: reason=%s %s; continuing with existing fullscreen fallback",
			reason, error.c_str());
		return false;
	}

	bool RestoreDisplayTopologyBounded(VpvGuiInternal::DialogState& s,
		const char* reason,
		uint32_t lockTimeoutMs,
		bool* skipped)
	{
		bool wasSkipped = false;
		const bool restored = ShutdownDeadline::RunWithTimedLock(
			DisplayTopologyRestoreMutex(), lockTimeoutMs,
			[&s, reason]() { return RestoreDisplayTopologyLocked(s, reason); },
			wasSkipped);
		if (wasSkipped)
		{
			// VPV-FALLBACK display-topology-restore: shutdown/restore mutex busy; pending recovery record kept for next start
			DebugLog::Log(
				"Display topology restore skipped: reason=%s another thread holds the restore "
				"(timeout_ms=%u); the pending record stays for the next start",
				reason, lockTimeoutMs);
		}
		if (skipped)
			*skipped = wasSkipped;
		return restored;
	}

	bool RestoreDisplayTopologyLocked(VpvGuiInternal::DialogState& s,
		const char* reason)
	{
		if (!s.targetOnlyDisplaySessionActive &&
			!Vpv::DisplayTopologyPolicy::HasPendingRecovery(s.displayRecoveryStatePath))
			return true;
		bool restored = false;
		std::string error;
		const bool success = Vpv::DisplayTopologyPolicy::RestorePending(
			s.displayRecoveryStatePath, reason, restored, error);
		if (success)
			s.targetOnlyDisplaySessionActive = false;
		else
		{
			DebugLog::Log("Display topology restore remains pending: reason=%s error=%s",
				reason, error.c_str());
		}
		return success;
	}
} // namespace VpvGui
