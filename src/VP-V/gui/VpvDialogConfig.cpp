// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"

#include <AmbientConfig.h>
#include <CaptureDisplayFixes.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <MainConfigSchema.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>
#include <VP-V/modules/output/calibration_lut/calibration/LedRun.h>
#include <led/LedDriveConfig.h>
#include <magewell/MagewellBackend.h>

#include <set>
#include <sstream>
#include <string>
#include <tuple>

namespace
{
bool ReadShortcutsGlobalHotkeys(const ConfigFile& config, bool& enabled,
	std::string& error)
{
	enabled = false;
	std::string raw;
	if (!config.TryGetString("shortcuts", "global_hotkeys", raw))
		return true;
	if (config.TryGetBool("shortcuts", "global_hotkeys", enabled))
		return true;
	error = "unsupported value for shortcuts.global_hotkeys: " + raw;
	return false;
}

// Bug hunt 3 (SH6): [shortcuts] global_actions - the [shortcuts] action keys
// that act while another application has focus. Empty (none) by default.
bool ReadShortcutsGlobalActions(const ConfigFile& config, std::set<std::string>& actions,
	std::string& error)
{
	actions.clear();
	std::string raw;
	if (!config.TryGetString("shortcuts", "global_actions", raw))
		return true;
	std::string unknown;
	if (!MainConfigSchema::ShortcutGlobalActionsValid(raw, unknown))
	{
		error = "unsupported action in shortcuts.global_actions: " + unknown;
		return false;
	}
	std::istringstream stream(raw);
	std::string item;
	while (std::getline(stream, item, ','))
	{
		item = ConfigFile::NormalizeName(ConfigFile::Trim(item));
		if (!item.empty())
			actions.insert(item);
	}
	return true;
}

// Delta 6: a [general] Boolean with a default; an invalid value keeps the
// default (logged by the caller through error).
bool ReadGeneralBoolean(const ConfigFile& config, const char* key, bool fallback,
	bool& value, std::string& error)
{
	value = fallback;
	std::string raw;
	if (!config.TryGetString("general", key, raw))
		return true;
	if (config.TryGetBool("general", key, value))
		return true;
	value = fallback;
	error = std::string("unsupported value for general.") + key + ": " + raw;
	return false;
}
} // namespace

void CVideoProcessorDlg::LoadStartupDialogSettings(const ConfigFile& profileConfig)
{
	std::string stateReportError;
	if (!StateReportSettings::Read(profileConfig, m_stateReportSettings, stateReportError))
		DebugLog::Log("Problem report settings retained defaults: %s", stateReportError.c_str());
	std::string delta6Error;
	if (!ReadShortcutsGlobalHotkeys(profileConfig, m_shortcutsGlobalHotkeys, delta6Error))
		DebugLog::Log("Shortcut global policy retained default: %s", delta6Error.c_str());
	delta6Error.clear();
	if (!ReadShortcutsGlobalActions(profileConfig, m_shortcutsGlobalActions, delta6Error))
		DebugLog::Log("Shortcut global actions retained default (none): %s", delta6Error.c_str());
	for (const auto& entry : { std::make_tuple("stats_overlay", false, &m_statsOverlayConfigured),
		std::make_tuple("use_frame_queue", true, &m_useFrameQueueConfigured),
		std::make_tuple("queue_auto_reset", true, &m_queueAutoResetConfigured) })
	{
		delta6Error.clear();
		if (!ReadGeneralBoolean(profileConfig, std::get<0>(entry), std::get<1>(entry),
			*std::get<2>(entry), delta6Error))
			DebugLog::Log("Startup setting retained default: %s", delta6Error.c_str());
	}
	m_statsOverlayRequestedVisible = m_statsOverlayConfigured;
	{
		std::string ambientError;
		if (!Ambient::Read(profileConfig, m_ambientConfigured, ambientError))
			DebugLog::Log("Room lights retained defaults: %s", ambientError.c_str());
		m_ambientState.Configure(m_ambientConfigured);
		ConfigureAmbientSensor();
		m_ambientValue = CurrentAmbientValue();
		if (m_ambientConfigured.mode != Ambient::Mode::Off)
			DebugLog::Log("Room lights: %s (%s)", m_ambientValue.c_str(), Ambient::Name(m_ambientConfigured.mode));
	}
	{
		std::string configFolder = profileConfig.GetLoadedPath();
		const size_t slash = configFolder.find_last_of("\\/");
		configFolder = slash == std::string::npos ? std::string(".") : configFolder.substr(0, slash);
		const std::string recovered = Calibration::RecoverInterruptedLedRun(configFolder, LedDrive::ReadProjectorConfig(profileConfig), LedDrive::ReadLedDriveConfig(profileConfig).ledCeiling, [] { return LedDrive::CreateWin32SerialPort(); });
		if (!recovered.empty()) DebugLog::Log("%s", recovered.c_str());
	}
}

bool CVideoProcessorDlg::StageDelta6RuntimeSettings(const ConfigFile& config, std::string& error)
{
	if (!StateReportSettings::Read(config, m_stagedRuntimeSettings.stateReport, error))
		return false;
	if (!ReadShortcutsGlobalHotkeys(config,
		m_stagedRuntimeSettings.shortcutsGlobalHotkeys, error))
		return false;
	if (!ReadShortcutsGlobalActions(config,
		m_stagedRuntimeSettings.shortcutsGlobalActions, error))
		return false;
	if (!ReadGeneralBoolean(config, "stats_overlay", false, m_stagedRuntimeSettings.statsOverlay, error) ||
		!ReadGeneralBoolean(config, "use_frame_queue", true, m_stagedRuntimeSettings.useFrameQueue, error) ||
		!ReadGeneralBoolean(config, "queue_auto_reset", true, m_stagedRuntimeSettings.queueAutoReset, error) ||
		!ReadGeneralBoolean(config, "renderer_failure_keep_fullscreen", true,
			m_stagedRuntimeSettings.rendererFailureKeepFullscreen, error) ||   // Bug hunt 2026-10-17
		!ReadGeneralBoolean(config, "magewell_recover_faults", true,
			m_stagedRuntimeSettings.magewellRecoverFaults, error) ||   // restore switch 2026-10-17
		!ReadGeneralBoolean(config, "capture_display_fixes", true,
			m_stagedRuntimeSettings.captureDisplayFixes, error))   // post-merge audit 2026-10-17
		return false;
	if (!Ambient::Read(config, m_stagedRuntimeSettings.ambient, error))
		return false;
	return true;
}

void CVideoProcessorDlg::PublishDelta6RuntimeSettings()
{
	// Delta 6: a saved value that changed takes effect now and ends any key
	// override of it; an unchanged one leaves a live key override alone.
	if (m_stagedRuntimeSettings.statsOverlay != m_statsOverlayConfigured)
	{
		m_statsOverlayConfigured = m_stagedRuntimeSettings.statsOverlay;
		if (m_statsOverlay && m_statsOverlayRequestedVisible != m_statsOverlayConfigured)
			OnCommandToggleStatsOverlay();
		m_keyOverrides.erase("stats overlay");
	}
	if (m_stagedRuntimeSettings.useFrameQueue != m_useFrameQueueConfigured)
	{
		m_useFrameQueueConfigured = m_stagedRuntimeSettings.useFrameQueue;
		if (m_rendererVideoFrameUseQeueueCheck.GetSafeHwnd() &&
			(m_rendererVideoFrameUseQeueueCheck.GetCheck() == BST_CHECKED) != m_useFrameQueueConfigured)
		{
			m_rendererVideoFrameUseQeueueCheck.SetCheck(m_useFrameQueueConfigured ? BST_CHECKED : BST_UNCHECKED);
			// As the check box's own handler: the renderer takes the queue mode
			// when it restarts (audit delta6 item 1).
			m_wantToRestartRenderer = true;
			UpdateState();
		}
	}
	// Stage 9: a changed [ambient] takes effect now and ends the room_lights
	// key override.
	if (!(m_stagedRuntimeSettings.ambient == m_ambientConfigured))
	{
		m_ambientConfigured = m_stagedRuntimeSettings.ambient;
		m_ambientState.Configure(m_ambientConfigured);
		ConfigureAmbientSensor();
		m_ambientOverride = false;
		m_keyOverrides.erase("room lights");
		UpdateAmbient("ambient-settings");
	}
	if (m_stagedRuntimeSettings.queueAutoReset != m_queueAutoResetConfigured)
	{
		m_queueAutoResetConfigured = m_stagedRuntimeSettings.queueAutoReset;
		if (m_rendererResetAutoCheck.GetSafeHwnd())
			m_rendererResetAutoCheck.SetCheck(m_queueAutoResetConfigured ? BST_CHECKED : BST_UNCHECKED);
	}
	if (m_stagedConfiguration)
	{
		const auto hc = HdrInferenceChoice::FromConfig(*m_stagedConfiguration);
		SelectOriginalNewLldvHeuristic(hc.effective == HdrInferenceChoice::Mode::Original, hc);
	}
	MagewellBackend::SetRecoverFaults(m_dvTunnelOriginalPathway ? false : m_stagedRuntimeSettings.magewellRecoverFaults);
	// Restore switch (post-merge audit 2026-10-17): [general] capture_display_fixes.
	if (CaptureDisplayFixes::Set(m_stagedRuntimeSettings.captureDisplayFixes))
		DebugLog::Log("capture_display_fixes: %s (display mode ranking, DeckLink Rec.601 lines)",
			m_stagedRuntimeSettings.captureDisplayFixes ? "on" : "off (the earlier behaviour)");
	// Bug hunt 2026-10-17: [general] renderer_failure_keep_fullscreen.
	if (m_stagedRuntimeSettings.rendererFailureKeepFullscreen !=
		m_rendererFailureKeepFullscreen)
	{
		m_rendererFailureKeepFullscreen =
			m_stagedRuntimeSettings.rendererFailureKeepFullscreen;
		DebugLog::Log("Renderer failure policy: keep_fullscreen=%d retry=%s",
			m_rendererFailureKeepFullscreen ? 1 : 0,
			m_rendererFailureKeepFullscreen ? "2s,5s,10s,then-30s,at-most-10" : "manual");
		if (!m_rendererFailureKeepFullscreen)
			ResetRendererFailureRetry("policy-disabled");
	}
	// Applying settings replaces these session choices (survey: video
	// conversion, the DirectShow transfer box and the capture device).
	for (const char* replaced : { "video conversion", "transfer (DirectShow)", "capture device" })
		m_keyOverrides.erase(replaced);
}
