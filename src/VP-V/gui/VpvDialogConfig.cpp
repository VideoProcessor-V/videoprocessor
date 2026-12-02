// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

#include <AmbientConfig.h>
#include <CaptureDisplayFixes.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRefreshRatePolicy.h>
#include <GeneralRate.h>
#include <MainConfigSchema.h>
#include <RefreshKey.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/modules/output/calibration_lut/calibration/LedRun.h>
#include <led/LedDriveConfig.h>
#include <magewell/MagewellBackend.h>

#include <cmath>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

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

void CVideoProcessorDlg::LoadDisplayRefreshRateOverrides()
{
	m_displayRefreshRateOverridesHz.clear();

	ConfigFile config;
	if (!config.Load() || !config.HasSection("display_refresh_rate_override"))
		return;

	const auto* values = config.GetSectionValues("display_refresh_rate_override");
	if (!values)
		return;

	for (const auto& setting : *values)
	{
		try
		{
			// Fixed-constant batch B7 (2026-10-18): one refresh-key convention (RefreshKey) - an
			// integer, decimal (59.94) or ratio key; saved band keys (59) were migrated at load.
			double nominalRate = 0.0;
			if (!RefreshKey::Parse(setting.first, nominalRate) || nominalRate > 1000.0)
			{
				throw std::runtime_error("out of range");
			}

			if (ConfigFile::NormalizeName(setting.second) == "auto")
			{
				// Match [ppm_correction]: AUTO explicitly selects normal automatic
				// measurement for this nominal rate rather than an override.
				m_displayRefreshRateOverridesHz[nominalRate] = 0.0;
				DebugLog::Log(
					"Display timing override loaded: nominal %s Hz = AUTO (measurement enabled)",
					setting.first.c_str());
				continue;
			}

			size_t valueLength = 0;
			const double overrideRate = std::stod(setting.second, &valueLength);
			if (valueLength != setting.second.length() ||
				!std::isfinite(overrideRate) ||
				!DisplayRefreshBounds::Accepts(overrideRate))   // bug hunt 2 (L2)
			{
				throw std::runtime_error("out of range");
			}

			m_displayRefreshRateOverridesHz[nominalRate] = overrideRate;
			DebugLog::Log(
				"Display timing override loaded: nominal %s Hz = %.6f Hz",
				setting.first.c_str(), overrideRate);
		}
		catch (const std::exception&)
		{
			DebugLog::Log(
				"Display timing override ignored: invalid entry %s=%s "
				"(expected a nominal rate up to 1000 (60, 59.94, 60000/1001) = rate %.1f-%.1f or AUTO)", // GENERAL-REF: diagnostic usage examples in format string, not hardcoded rate policy
				setting.first.c_str(), setting.second.c_str(),
				DisplayRefreshBounds::kMinimumHz, DisplayRefreshBounds::kMaximumHz);
		}
	}
}

bool CVideoProcessorDlg::TryGetDisplayRefreshRateOverride(
	double nominalRateHz, double& overrideRateHz, int& matchedNominalRate) const
{
	overrideRateHz = 0.0;
	matchedNominalRate = 0;
	if (m_displayRefreshRateOverridesHz.empty())
		return false;

	// Fixed-constant batch B7 (2026-10-18): the shared refresh-key lookup (RefreshKey::Find:
	// exact, then the integer band, then the nearest within 0.5 Hz; off = truncate, then nearest).
	std::vector<double> keys;
	for (const auto& entry : m_displayRefreshRateOverridesHz)
		keys.push_back(entry.first);
	const int index = RefreshKey::Find(keys, nominalRateHz, GeneralRate::ProcessEnabled());
	if (index < 0)
		return false;
	const auto overrideIt = m_displayRefreshRateOverridesHz.find(keys[static_cast<size_t>(index)]);

	overrideRateHz = overrideIt->second;
	matchedNominalRate = RefreshKey::LegacyKey(overrideIt->first);
	return overrideRateHz > 0.0;
}

void CVideoProcessorDlg::LoadStartupDialogSettings(const ConfigFile& profileConfig)
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	std::string stateReportError;
	if (!StateReportSettings::Read(profileConfig, s.stateReportSettings, stateReportError))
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
		if (!Ambient::Read(profileConfig, s.ambientConfigured, ambientError))
			DebugLog::Log("Room lights retained defaults: %s", ambientError.c_str());
		s.ambientState.Configure(s.ambientConfigured);
		ConfigureAmbientSensor();
		s.ambientValue = CurrentAmbientValue();
		if (s.ambientConfigured.mode != Ambient::Mode::Off)
			DebugLog::Log("Room lights: %s (%s)", s.ambientValue.c_str(), Ambient::Name(s.ambientConfigured.mode));
	}
	{
		std::string toastError;
		if (!VpvGui::ReadActivityToastConfig(profileConfig, s.activityToastConfigured, toastError))
			DebugLog::Log("Activity toast settings retained defaults: %s", toastError.c_str());
		const bool originalPathway = HdrInferenceChoice::FromConfig(profileConfig).originalPathway;
		s.activityToast.ApplyConfigured(s.activityToastConfigured, originalPathway,
			std::atomic_load_explicit(&m_videoRenderer, std::memory_order_acquire), true);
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
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	if (!StateReportSettings::Read(config, s.stagedStateReport, error))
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
	if (!Ambient::Read(config, s.stagedAmbient, error))
		return false;
	if (!VpvGui::ReadActivityToastConfig(config, s.stagedActivityToast, error))
		return false;
	return true;
}

void CVideoProcessorDlg::PublishDelta6RuntimeSettings()
{
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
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
	if (!(s.stagedAmbient == s.ambientConfigured))
	{
		s.ambientConfigured = s.stagedAmbient;
		s.ambientState.Configure(s.ambientConfigured);
		ConfigureAmbientSensor();
		s.ambientOverride = false;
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
		ApplyNewLldvHeuristicChoice(hc.effective == HdrInferenceChoice::Mode::Original,
			hc.originalPathway, hc.problem,
			HdrInferenceChoice::StartupLine(true, hc),
			HdrInferenceChoice::StartupLine(false, hc), false);
	}
	const std::shared_ptr<IVideoRenderer> liveRenderer = std::atomic_load_explicit(&m_videoRenderer, std::memory_order_acquire);
	if (s.stagedActivityToast != s.activityToastConfigured)
	{
		const bool modeChanged = s.stagedActivityToast.mode != s.activityToastConfigured.mode;
		s.activityToastConfigured = s.stagedActivityToast;
		if (modeChanged || s.dvTunnelOriginalPathway)
			m_keyOverrides.erase("activity toast");
		s.activityToast.ApplyConfigured(s.activityToastConfigured, s.dvTunnelOriginalPathway, liveRenderer, modeChanged);
		DebugLog::Log("Activity toast applied live: mode=%s corner=%s seconds=%d",
			VpvActivityToast::ModeName(s.activityToastConfigured.mode),
			VpvActivityToast::CornerName(s.activityToastConfigured.corner),
			s.activityToastConfigured.displaySeconds);
	}
	else
	{
		if (s.dvTunnelOriginalPathway)
			m_keyOverrides.erase("activity toast");
		s.activityToast.SetOriginalPathway(s.dvTunnelOriginalPathway, liveRenderer);
	}
	MagewellBackend::SetRecoverFaults(s.dvTunnelOriginalPathway ? false : m_stagedRuntimeSettings.magewellRecoverFaults);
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
	if (s.stateReportSettings.autoReport != s.stagedStateReport.autoReport ||
		s.stateReportSettings.thumbnail != s.stagedStateReport.thumbnail)
		DebugLog::Log("Problem report settings applied live: auto_report=%d report_thumbnail=%d",
			s.stagedStateReport.autoReport ? 1 : 0,
			s.stagedStateReport.thumbnail ? 1 : 0);
	s.stateReportSettings = s.stagedStateReport;
	// Applying settings replaces these session choices (survey: video
	// conversion, the DirectShow transfer box and the capture device).
	for (const char* replaced : { "video conversion", "transfer (DirectShow)", "capture device" })
		m_keyOverrides.erase(replaced);
}
