// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Delta 6 startup, staging, and live-publish runtime dialog settings in
// namespace VpvGui. Bill's two display refresh-rate override methods
// (LoadDisplayRefreshRateOverrides, TryGetDisplayRefreshRateOverride) live
// natively in Bill's untouched v2.0.11-beta VideoProcessorDlg.cpp.

#include <pch.h>

#include "VpvGuiController.h"

#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/core/lib/CaptureDisplayFixes.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <MainConfigSchema.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/modules/output/calibration_lut/calibration/LedRun.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>

#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <tuple>

namespace
{
void LogRetiredGeneralKeyOnce(const ConfigFile& config, const char* key)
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
	const char* section = "general";
	if (!config.TryGetString("general", key, raw))
	{
		if (!config.TryGetString("command_line", key, raw))
			return true;
		section = "command_line";
	}
	if (config.TryGetBool(section, key, value))
		return true;
	value = fallback;
	error = std::string("unsupported value for ") + section + "." + key + ": " + raw;
	return false;
}
} // namespace

namespace VpvGui
{
std::string SidecarPathForBillConfig(const std::string& billConfigPath)
{
	return Vpv::SidecarConfig::ResolveVpvConfigPath(billConfigPath);
}

bool LoadEffectiveVpvConfig(ConfigFile& outConfig,
	std::string* billPathOut,
	std::string* effectivePathOut,
	bool* usingSidecarOut)
{
	if (billPathOut)
		billPathOut->clear();
	if (effectivePathOut)
		effectivePathOut->clear();
	if (usingSidecarOut)
		*usingSidecarOut = false;

	const std::string configuredBillPath = ConfigFile::GetRendererConfigurationPath();
	const std::string targetBillPath = configuredBillPath.empty()
		? std::string(ConfigFile::DEFAULT_FILENAME)
		: configuredBillPath;
	ConfigFile billConfig;
	const bool billLoaded = billConfig.Load(
		targetBillPath.c_str(), ConfigFile::ReadPolicy::Fresh);
	const std::string billPath = billLoaded ? billConfig.GetLoadedPath() : std::string();
	if (billPathOut)
		*billPathOut = billPath;

	if (billLoaded)
	{
		bool usedLegacyFallback = false;
		std::string sidecarError;
		if (!Vpv::SidecarConfig::LoadEffective(
			billConfig, outConfig, &usedLegacyFallback, &sidecarError))
		{
			outConfig = ConfigFile();
			if (effectivePathOut)
				*effectivePathOut = Vpv::SidecarConfig::ResolveVpvConfigPath(billPath);
			if (usingSidecarOut)
				*usingSidecarOut = true;
			// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed (no VideoProcessor.cfg fallback)
			DebugLog::Log("VP-V sidecar config rejected (fail-closed): %s",
				sidecarError.empty() ? "failed to load vpv.cfg" : sidecarError.c_str());
			return false;
		}
		const bool usingSidecar = !usedLegacyFallback;
		if (effectivePathOut)
		{
			*effectivePathOut = outConfig.GetLoadedPath().empty()
				? (usingSidecar ? Vpv::SidecarConfig::ResolveVpvConfigPath(billPath) : billPath)
				: outConfig.GetLoadedPath();
		}
		if (usingSidecarOut)
			*usingSidecarOut = usingSidecar;
		return true;
	}

	const std::string sidecarPath = Vpv::SidecarConfig::ResolveVpvConfigPath(configuredBillPath);
	if (Vpv::SidecarConfig::SidecarExistsFor(configuredBillPath))
	{
		ConfigFile loaded;
		if (!Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(sidecarPath, loaded) ||
			!loaded.GetWarnings().empty())
		{
			const std::string detail = !loaded.GetWarnings().empty()
				? loaded.GetWarnings().front()
				: std::string("failed to read file");
			outConfig = ConfigFile();
			if (effectivePathOut)
				*effectivePathOut = sidecarPath;
			if (usingSidecarOut)
				*usingSidecarOut = true;
			// VPV-FALLBACK vpv-sidecar-load: standalone vpv.cfg load/parse error fails closed
			DebugLog::Log("VP-V sidecar config rejected (%s, fail-closed): %s",
				sidecarPath.c_str(), detail.c_str());
			return false;
		}
		outConfig = loaded;
		if (effectivePathOut)
		{
			*effectivePathOut = outConfig.GetLoadedPath().empty()
				? sidecarPath
				: outConfig.GetLoadedPath();
		}
		if (usingSidecarOut)
			*usingSidecarOut = true;
		return true;
	}

	return false;
}

void LoadStartupDialogSettings(VpvGuiInternal::DialogState& s,
	const ConfigFile& profileConfig,
	bool& statsOverlayRequestedVisibleOut,
	const std::shared_ptr<IVideoRenderer>& liveRenderer)
{
	std::string stateReportError;
	if (!StateReportSettings::Read(profileConfig, s.stateReportSettings, stateReportError))
	{
		DebugLog::Log("Problem report settings retained defaults: %s",
			stateReportError.c_str());
	}
	std::string delta6Error;
	if (!ReadShortcutsGlobalHotkeys(profileConfig, s.shortcutsGlobalHotkeys, delta6Error))
	{
		DebugLog::Log("Shortcut global policy retained default: %s",
			delta6Error.c_str());
	}
	delta6Error.clear();
	if (!ReadShortcutsGlobalActions(profileConfig, s.shortcutsGlobalActions, delta6Error))
	{
		DebugLog::Log("Shortcut global actions retained default (none): %s",
			delta6Error.c_str());
	}
	const std::tuple<const char*, bool, bool*> entries[] = {
		std::make_tuple("stats_overlay", false, &s.statsOverlayConfigured),
		std::make_tuple("use_frame_queue", true, &s.useFrameQueueConfigured),
		std::make_tuple("queue_auto_reset", true, &s.queueAutoResetConfigured),
		std::make_tuple("renderer_failure_keep_fullscreen", true, &s.rendererFailureKeepFullscreen)
	};
	for (const auto& entry : entries)
	{
		delta6Error.clear();
		if (!ReadGeneralBoolean(profileConfig, std::get<0>(entry), std::get<1>(entry),
			*std::get<2>(entry), delta6Error))
		{
			DebugLog::Log("Startup setting retained default: %s", delta6Error.c_str());
		}
	}
	bool newlldvSdrVeto = true;
	delta6Error.clear();
	if (!ReadGeneralBoolean(profileConfig, "newlldv_sdr_veto", true, newlldvSdrVeto, delta6Error))
		DebugLog::Log("Startup setting retained default: %s", delta6Error.c_str());
	EnableHdrInferenceSdrVeto(s, newlldvSdrVeto);

	bool dvTunnelHandoff = true;
	delta6Error.clear();
	if (!ReadGeneralBoolean(profileConfig, "dv_tunnel_handoff", true, dvTunnelHandoff, delta6Error))
		DebugLog::Log("Startup setting retained default: %s", delta6Error.c_str());
	EnableDolbyVisionTunnelHandoff(s, dvTunnelHandoff);

	const bool originalPathway = HdrInferenceChoice::FromConfig(profileConfig).originalPathway;
	// F79 (Owner 2026-12-24): Original mode is Bill's; do not override Bill's stats overlay request.
	if (!originalPathway)
	{
		std::string rawStats;
		if (profileConfig.TryGetString("general", "stats_overlay", rawStats) ||
			profileConfig.TryGetString("command_line", "stats_overlay", rawStats))
		{
			statsOverlayRequestedVisibleOut = s.statsOverlayConfigured;
		}
	}
	s.dvTunnelOriginalPathway.store(originalPathway, std::memory_order_release);
	{
		std::string ambientError;
		if (!Ambient::Read(profileConfig, s.ambientConfigured, ambientError))
			DebugLog::Log("Room lights retained defaults: %s", ambientError.c_str());
		s.ambientState.Configure(s.ambientConfigured);
		ConfigureAmbientSensor(s);
		s.ambientValue = originalPathway ? std::string() : CurrentAmbientValue(s);
		if (!originalPathway && s.ambientConfigured.mode != Ambient::Mode::Off)
		{
			DebugLog::Log("Room lights: %s (%s)",
				s.ambientValue.c_str(), Ambient::Name(s.ambientConfigured.mode));
		}
	}
	{
		std::string toastError;
		if (!ReadActivityToastConfig(profileConfig, s.activityToastConfigured, toastError))
			DebugLog::Log("Activity toast settings retained defaults: %s", toastError.c_str());
		s.activityToast.ApplyConfigured(
			s.activityToastConfigured, originalPathway, liveRenderer, true);
		bool recoverFaults = true;
		delta6Error.clear();
		if (!ReadGeneralBoolean(profileConfig, "magewell_recover_faults", true, recoverFaults, delta6Error))
			DebugLog::Log("Startup setting retained default: %s", delta6Error.c_str());
		Vpv::Diagnostics::GlobalLogSizeGuard().SetOriginalPathway(originalPathway);
		// P-LOST A14 / OD-10: Bill's Magewell recovery is in force; magewell_recover_faults is retired.
		LogRetiredGeneralKeyOnce(profileConfig, "magewell_recover_faults");
		if (!recoverFaults)
			DebugLog::Log("Magewell recovery: Bill's in force; magewell_recover_faults ignored");
		bool captureDisplayFixes = true;
		delta6Error.clear();
		if (!ReadGeneralBoolean(profileConfig, "capture_display_fixes", true, captureDisplayFixes, delta6Error))
			DebugLog::Log("Startup setting retained default: %s", delta6Error.c_str());
		// Upstream Bill DeckLink translation and display topology selection remain untouched in both pathways.
		LogRetiredGeneralKeyOnce(profileConfig, "capture_display_fixes");
		if (!captureDisplayFixes)
			DebugLog::Log("Capture/display fixes: Bill's in force; capture_display_fixes ignored");
	}
	{
		std::string configFolder = profileConfig.GetLoadedPath();
		const size_t slash = configFolder.find_last_of("\\/");
		configFolder = slash == std::string::npos
			? std::string(".")
			: configFolder.substr(0, slash);
		const std::string recovered = Calibration::RecoverInterruptedLedRun(
			configFolder,
			LedDrive::ReadProjectorConfig(profileConfig),
			LedDrive::ReadLedDriveConfig(profileConfig).ledCeiling,
			[] { return LedDrive::CreateWin32SerialPort(); });
		if (!recovered.empty())
			DebugLog::Log("%s", recovered.c_str());
	}
}

bool StageDelta6RuntimeSettings(VpvGuiInternal::DialogState& s,
	const ConfigFile& config,
	std::string& error)
{
	if (!StateReportSettings::Read(config, s.stagedStateReport, error))
		return false;
	if (!ReadShortcutsGlobalHotkeys(config, s.stagedDelta6.shortcutsGlobalHotkeys, error))
		return false;
	if (!ReadShortcutsGlobalActions(config, s.stagedDelta6.shortcutsGlobalActions, error))
		return false;
	if (!ReadGeneralBoolean(config, "stats_overlay", false, s.stagedDelta6.statsOverlay, error) ||
		!ReadGeneralBoolean(config, "use_frame_queue", true, s.stagedDelta6.useFrameQueue, error) ||
		!ReadGeneralBoolean(config, "queue_auto_reset", true, s.stagedDelta6.queueAutoReset, error) ||
		!ReadGeneralBoolean(config, "renderer_failure_keep_fullscreen", true,
			s.stagedDelta6.rendererFailureKeepFullscreen, error) ||
		!ReadGeneralBoolean(config, "magewell_recover_faults", true,
			s.stagedDelta6.magewellRecoverFaults, error) ||
		!ReadGeneralBoolean(config, "capture_display_fixes", true,
			s.stagedDelta6.captureDisplayFixes, error) ||
		!ReadGeneralBoolean(config, "newlldv_sdr_veto", true,
			s.stagedDelta6.newlldvSdrVeto, error) ||
		!ReadGeneralBoolean(config, "dv_tunnel_handoff", true,
			s.stagedDelta6.dvTunnelHandoff, error))
		return false;
	if (!Ambient::Read(config, s.stagedAmbient, error))
		return false;
	if (!ReadActivityToastConfig(config, s.stagedActivityToast, error))
		return false;
	return true;
}

void PublishDelta6RuntimeSettings(VpvGuiInternal::DialogState& s,
	const Delta6PublishHost& host)
{
	s.shortcutsGlobalHotkeys = s.stagedDelta6.shortcutsGlobalHotkeys;
	s.shortcutsGlobalActions = s.stagedDelta6.shortcutsGlobalActions;

	// Delta 6: a saved value that changed takes effect now and ends any key
	// override of it; an unchanged one leaves a live key override alone.
	// F78/F79 (Owner 2026-12-24): resolve the staged pathway FIRST (never use stale
	// RunningPathway::Load()), never push vpv.cfg keys on Original, never let an absent
	// vpv.cfg key override Bill's value, and restore Bill's saved values on VP-V -> Original.
	const bool prevOriginalPath = s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
	if (host.stagedConfiguration)
	{
		const auto hc = HdrInferenceChoice::FromConfig(*host.stagedConfiguration);
		ApplyNewLldvHeuristicChoice(s,
			hc.effective == HdrInferenceChoice::Mode::Original,
			hc.originalPathway, hc.problem,
			HdrInferenceChoice::StartupLine(true, hc),
			HdrInferenceChoice::StartupLine(false, hc), false, host.liveRenderer);
	}
	if (s.stagedDelta6.newlldvSdrVeto != s.hdrInferenceSdrVeto)
		EnableHdrInferenceSdrVeto(s, s.stagedDelta6.newlldvSdrVeto);
	if (s.stagedDelta6.dvTunnelHandoff != s.dvTunnelHandoffEnabled)
		EnableDolbyVisionTunnelHandoff(s, s.stagedDelta6.dvTunnelHandoff);
	const bool originalPath = s.dvTunnelOriginalPathway.load(std::memory_order_acquire);
	const bool switchedToOriginal = !prevOriginalPath && originalPath;
	const bool switchedToVpv = prevOriginalPath && !originalPath;
	const auto isKeyExplicit = [&host](const char* key) -> bool
	{
		if (!host.stagedConfiguration)
			return true;
		std::string raw;
		return host.stagedConfiguration->TryGetString("general", key, raw) ||
			host.stagedConfiguration->TryGetString("command_line", key, raw);
	};
	if (switchedToOriginal)
	{
		if (s.hasBillDialogDefaults)
		{
			if (host.statsOverlayActive &&
				host.statsOverlayRequestedVisible != s.billStatsOverlayRequested &&
				host.toggleStatsOverlay)
			{
				host.toggleStatsOverlay();
			}
			if (host.syncUseFrameQueueCheck &&
				host.syncUseFrameQueueCheck(s.billUseFrameQueue) &&
				host.requestRendererRestart)
			{
				host.requestRendererRestart();
			}
			if (host.syncQueueAutoResetCheck)
				host.syncQueueAutoResetCheck(s.billQueueAutoReset);
		}
		s.keyOverrides.erase("stats overlay");
	}
	else if (!originalPath)
	{
		if (isKeyExplicit("stats_overlay") &&
			(s.stagedDelta6.statsOverlay != s.statsOverlayConfigured || switchedToVpv))
		{
			s.statsOverlayConfigured = s.stagedDelta6.statsOverlay;
			if (host.statsOverlayActive &&
				host.statsOverlayRequestedVisible != s.statsOverlayConfigured &&
				host.toggleStatsOverlay)
			{
				host.toggleStatsOverlay();
			}
			s.keyOverrides.erase("stats overlay");
		}
		if (isKeyExplicit("use_frame_queue") &&
			(s.stagedDelta6.useFrameQueue != s.useFrameQueueConfigured || switchedToVpv))
		{
			s.useFrameQueueConfigured = s.stagedDelta6.useFrameQueue;
			if (host.syncUseFrameQueueCheck &&
				host.syncUseFrameQueueCheck(s.useFrameQueueConfigured) &&
				host.requestRendererRestart)
			{
				host.requestRendererRestart();
			}
		}
	}
	// Stage 9: a changed [ambient] takes effect now and ends the room_lights
	// key override (after pathway update so Original never starts the sensor).
	if (!(s.stagedAmbient == s.ambientConfigured))
	{
		s.ambientConfigured = s.stagedAmbient;
		s.ambientState.Configure(s.ambientConfigured);
		ConfigureAmbientSensor(s);
		s.ambientOverride = false;
		s.keyOverrides.erase("room lights");
		if (!originalPath)
			UpdateAmbient(s, "ambient-settings", host.refreshProfiles);
		else
			s.ambientValue.clear();
	}
	else
	{
		ConfigureAmbientSensor(s);
		if (originalPath)
			s.ambientValue.clear();
		else if (s.ambientValue.empty() && s.ambientConfigured.mode != Ambient::Mode::Off)
			UpdateAmbient(s, "ambient-settings", host.refreshProfiles);
	}
	if (!originalPath && isKeyExplicit("queue_auto_reset") &&
		(s.stagedDelta6.queueAutoReset != s.queueAutoResetConfigured || switchedToVpv))
	{
		s.queueAutoResetConfigured = s.stagedDelta6.queueAutoReset;
		if (host.syncQueueAutoResetCheck)
			host.syncQueueAutoResetCheck(s.queueAutoResetConfigured);
	}
	if (s.stagedActivityToast != s.activityToastConfigured)
	{
		const bool modeChanged = s.stagedActivityToast.mode != s.activityToastConfigured.mode;
		s.activityToastConfigured = s.stagedActivityToast;
		if (modeChanged || originalPath)
			s.keyOverrides.erase("activity toast");
		s.activityToast.ApplyConfigured(
			s.activityToastConfigured, originalPath, host.liveRenderer, modeChanged);
		DebugLog::Log("Activity toast applied live: mode=%s corner=%s seconds=%d",
			VpvActivityToast::ModeName(s.activityToastConfigured.mode),
			VpvActivityToast::CornerName(s.activityToastConfigured.corner),
			s.activityToastConfigured.displaySeconds);
	}
	else
	{
		if (originalPath)
			s.keyOverrides.erase("activity toast");
		s.activityToast.SetOriginalPathway(originalPath, host.liveRenderer);
	}
	Vpv::Diagnostics::GlobalLogSizeGuard().SetOriginalPathway(originalPath);
	// [general] capture_display_fixes: inactive while upstream Bill DeckLink/DisplayTopology files remain untouched.
	if (CaptureDisplayFixes::Set(s.stagedDelta6.captureDisplayFixes))
	{
		DebugLog::Log(
			"Capture/display fixes: Bill's in force; capture_display_fixes (%s) ignored",
			s.stagedDelta6.captureDisplayFixes ? "on" : "off");
	}
	// Bug hunt 2026-10-17: [general] renderer_failure_keep_fullscreen.
	if (s.stagedDelta6.rendererFailureKeepFullscreen != s.rendererFailureKeepFullscreen)
	{
		s.rendererFailureKeepFullscreen = s.stagedDelta6.rendererFailureKeepFullscreen;
		DebugLog::Log("Renderer failure policy: keep_fullscreen=%d retry=%s",
			s.rendererFailureKeepFullscreen ? 1 : 0,
			s.rendererFailureKeepFullscreen ? "2s,5s,10s,then-30s,at-most-10" : "manual");
		if (!s.rendererFailureKeepFullscreen)
			ResetRendererFailureRetry(s, "policy-disabled");
	}
	if (s.stateReportSettings.autoReport != s.stagedStateReport.autoReport ||
		s.stateReportSettings.thumbnail != s.stagedStateReport.thumbnail)
	{
		DebugLog::Log(
			"Problem report settings applied live: auto_report=%d report_thumbnail=%d",
			s.stagedStateReport.autoReport ? 1 : 0,
			s.stagedStateReport.thumbnail ? 1 : 0);
	}
	s.stateReportSettings = s.stagedStateReport;
	// Applying settings replaces these session choices.
	for (const char* replaced :
		{ "video conversion", "transfer (DirectShow)", "capture device" })
	{
		s.keyOverrides.erase(replaced);
	}
}
} // namespace VpvGui
