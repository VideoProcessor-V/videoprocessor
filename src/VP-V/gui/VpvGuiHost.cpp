// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <commctrl.h>

#include <VP-V/gui/VpvGuiHost.h>
#include <VP-V/gui/VpvDialogState.h>
#include <VP-V/gui/VpvGuiController.h>
#include <VP-V/gui/VpvShutdownAndRetry.h>
#include <VP-V/gui/HostFallbacks.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/gui/VpvShortcutPolicy.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/core/lib/SourceRuleVariable.h>
#include <VP-V/host/CaptureDeliveryHook.h>
#include <VP-V/host/DialogExtension.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/control/config/VpvSidecarRpcWire.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <blackmagic_decklink/BlackMagicDeckLinkTranslate.h>
#include <VP-V/modules/input/queue_timing/QueueLookahead.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>

#include "VideoProcessorApp.h"
#include "VideoProcessorDlg.h"

#include <ConfigFile.h>
#include <ConfigurationLiveApply.h>
#include <ConfigurationRpcProtocol.h>
#include <DebugLog.h>
#include <StateVariables.h>
#include <VP-V/gui/VpvRpcSidecarPolicy.h>
#include <QueueConfiguration.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <locale>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "Comctl32.lib")

namespace DialogShortcuts
{
	bool TryGetCompiledDefault(const char* configKey, const char*& chord, bool& rendererSpecific);
	bool TryParseShortcut(const std::string& value, ACCEL& accelerator);
	void StartObserverForDialog(
		HWND target,
		bool modernInterface,
		bool hideUi,
		bool foregroundOnly,
		bool globalHotkeys,
		const std::set<std::string>& globalActions,
		const std::vector<ACCEL>& configuredAccelerators,
		HWND (*findConfigEditor)());
	void StopObserverForDialog();
}

namespace DialogTelemetry
{
	void RecordCaptureIngressFrame(const VideoFrame& frame, uint32_t rendererGeneration,
		std::atomic<uint64_t>& capturedCounter);
	void RecordRawCardState(const CaptureDeviceCardState& cardState);
	void RecordRawFrame(const VideoFrame& frame);
}

namespace
{
	constexpr UINT_PTR kVpvSubclassId = 0x56505631u;
	constexpr UINT_PTR kVpvOneSecondTimerId = 0x5650u;

	thread_local HHOOK t_threadKeyHook = nullptr;
	thread_local HWND t_hookDialogHwnd = nullptr;
	thread_local CVideoProcessorDlg* t_hookDialog = nullptr;

	struct LookaheadSyncState
	{
		const IVideoRenderer* renderer = nullptr;
		bool synced = false;
		bool automatic = false;
		size_t frames = 0;
	};

	std::map<const VpvGuiInternal::DialogState*, LookaheadSyncState>& LookaheadSyncStates()
	{
		static std::map<const VpvGuiInternal::DialogState*, LookaheadSyncState> states;
		return states;
	}

	struct BillDeckLinkBaseline
	{
		bool hasPrefs = false;
		bool vpvOverrideActive = false;
		DeckLinkCaptureFormatPreferences prefs;
	};

	std::map<const VpvGuiInternal::DialogState*, BillDeckLinkBaseline>& DeckLinkBaselines()
	{
		static std::map<const VpvGuiInternal::DialogState*, BillDeckLinkBaseline> baselines;
		return baselines;
	}

	// S7 (F110 / R1 L10): per-dialog recovery-reset & auto-report tracker (zero Bill edits).
	struct AutoReportTracker
	{
		VpvGuiRetry::AutoReportPollState pollState;
		uint64_t lastSeenCoordinatorAcceptedCount = 0;
		uint64_t observedRecoveryResetCount = 0;
		bool lastDirectShowRecoveryRebuild = false;
		const char* lastRecoveryReason = "recovery-reset";
	};

	std::map<const VpvGuiInternal::DialogState*, AutoReportTracker>& AutoReportTrackers()
	{
		static std::map<const VpvGuiInternal::DialogState*, AutoReportTracker> trackers;
		return trackers;
	}

	// 2A.10 / CT-40: per-dialog remote control (sidecar RPC) status tracker for visible UI status.
	struct RemoteStatusTracker
	{
		bool started = false;
		bool allowLan = false;
		bool invalidAllowLan = false;
		uint16_t port = 0;
		uint32_t lastRefusedPeers = 0;
		std::string invalidAllowLanRaw;
	};

	std::map<const VpvGuiInternal::DialogState*, RemoteStatusTracker>& RemoteStatusTrackers()
	{
		static std::map<const VpvGuiInternal::DialogState*, RemoteStatusTracker> trackers;
		return trackers;
	}

	constexpr const char* kUncopiedHostKeysFallbackId = "vpv.cfg uncopied host keys";
	constexpr const char* kRemoteControlFallbackId = "remote control";

	const char* RecoveryResetReasonText(RendererResetReason reason) noexcept
	{
		switch (reason)
		{
		case RendererResetReason::LivenessRecovery: return "liveness-recovery";
		case RendererResetReason::SourceGapRecovery: return "source-gap-recovery";
		case RendererResetReason::QueuePressure: return "queue-pressure";
		case RendererResetReason::QueueCapacity: return "queue-capacity";
		default: return nullptr;
		}
	}

	bool ParseLookaheadValue(const std::string& raw, bool& configuredOut, size_t& valueOut)
	{
		const std::string trimmed = ConfigFile::Trim(raw);
		if (trimmed.empty())
			return false;
		const std::string norm = ConfigFile::NormalizeName(trimmed);
		if (norm == "auto")
		{
			configuredOut = false;
			valueOut = 0;
			return true;
		}
		char* end = nullptr;
		const long parsed = std::strtol(trimmed.c_str(), &end, 10);
		if (end == trimmed.c_str() || *end != '\0')
			return false;
		if (parsed == -1)
		{
			configuredOut = false;
			valueOut = 0;
			return true;
		}
		if (parsed < 0 || parsed > static_cast<long>(QueueLookahead::kMaxActivePictureLookahead))
			return false;
		configuredOut = true;
		valueOut = static_cast<size_t>(parsed);
		return true;
	}

	void ReadLookaheadFromConfig(const ConfigFile& config,
		const std::string& profileName,
		bool& configuredOut,
		size_t& valueOut)
	{
		configuredOut = false;
		valueOut = 0;
		auto applySection = [&](const std::string& sec)
		{
			if (sec.empty() || !config.HasSection(sec))
				return;
			std::string raw;
			if (config.TryGetString(sec, "active_picture_lookahead_frames", raw))
				ParseLookaheadValue(raw, configuredOut, valueOut);
		};
		applySection("vprenderer");
		std::string defaultQueueSec;
		if (QueueConfiguration::ResolveDefaultSection(config, defaultQueueSec))
			applySection(defaultQueueSec);
		const std::string normProfile = ConfigFile::NormalizeName(profileName);
		if (!normProfile.empty())
		{
			const std::string directSec = "queue." + normProfile;
			const std::string legacySec = "profiles.queue." + normProfile;
			if (config.HasSection(directSec))
				applySection(directSec);
			else if (config.HasSection(legacySec))
				applySection(legacySec);
		}
	}

	bool StatFileStamp(const std::string& path, uint64_t& writeTimeOut, uint64_t& fileSizeOut)
	{
		writeTimeOut = 0;
		fileSizeOut = 0;
		if (path.empty())
			return false;
		const std::wstring widePath = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(path);
		if (widePath.empty())
			return false;
		WIN32_FILE_ATTRIBUTE_DATA data{};
		if (!::GetFileAttributesExW(widePath.c_str(), GetFileExInfoStandard, &data))
			return false;
		if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
			return false;
		writeTimeOut = (static_cast<uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) |
			static_cast<uint64_t>(data.ftLastWriteTime.dwLowDateTime);
		fileSizeOut = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) |
			static_cast<uint64_t>(data.nFileSizeLow);
		return true;
	}

	LRESULT CALLBACK ThreadGetMessageHookProc(int code, WPARAM wParam, LPARAM lParam)
	{
		if (code == HC_ACTION && wParam == PM_REMOVE && lParam != 0 &&
			t_hookDialogHwnd != nullptr && t_hookDialog != nullptr)
		{
			auto* msg = reinterpret_cast<MSG*>(lParam);
			const bool keyDown = msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN;
			const bool repeat = (static_cast<ULONG_PTR>(msg->lParam) & (1ull << 30)) != 0;
			if (keyDown && !repeat && msg->hwnd != nullptr &&
				(msg->hwnd == t_hookDialogHwnd ||
				 ::IsChild(t_hookDialogHwnd, msg->hwnd) ||
				 ::GetWindow(msg->hwnd, GW_OWNER) == t_hookDialogHwnd))
			{
				if (const auto state = VpvGuiInternal::FindState(t_hookDialog))
				{
					if (!state->vpvAccelerators.empty())
					{
						const WORD virtualKey = static_cast<WORD>(msg->wParam);
						const bool control = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
						const bool leftAlt = (::GetKeyState(VK_LMENU) & 0x8000) != 0;
						const bool rightAlt = (::GetKeyState(VK_RMENU) & 0x8000) != 0;
						const bool alt = leftAlt || rightAlt || (::GetKeyState(VK_MENU) & 0x8000) != 0;
						const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
						for (const ACCEL& accel : state->vpvAccelerators)
						{
							if (accel.key == virtualKey &&
								ConfigurationLiveApply::KeyboardShortcutMatches(
									(accel.fVirt & FCONTROL) != 0,
									(accel.fVirt & FALT) != 0,
									(accel.fVirt & FSHIFT) != 0,
									control, leftAlt || (alt && !rightAlt), rightAlt, shift))
							{
								::PostMessageW(t_hookDialogHwnd, WM_COMMAND, MAKEWPARAM(accel.cmd, 0), 0);
								msg->message = WM_NULL;
								break;
							}
						}
					}
				}
			}
		}
		return ::CallNextHookEx(t_threadKeyHook, code, wParam, lParam);
	}

	void UninstallThreadShortcutHook(VpvGuiInternal::DialogState* state)
	{
		const HHOOK hook = (state && state->threadKeyHook) ? state->threadKeyHook : t_threadKeyHook;
		if (hook)
			::UnhookWindowsHookEx(hook);
		if (state)
			state->threadKeyHook = nullptr;
		if (t_threadKeyHook == hook)
		{
			t_threadKeyHook = nullptr;
			t_hookDialogHwnd = nullptr;
			t_hookDialog = nullptr;
		}
	}

	void InstallThreadShortcutHook(HWND hwnd, CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state)
	{
		UninstallThreadShortcutHook(&state);
		if (!hwnd)
			return;
		t_hookDialogHwnd = hwnd;
		t_hookDialog = &dlg;
		t_threadKeyHook = ::SetWindowsHookExW(
			WH_GETMESSAGE, &ThreadGetMessageHookProc, nullptr, ::GetCurrentThreadId());
		state.threadKeyHook = t_threadKeyHook;
		if (!t_threadKeyHook)
		{
			t_hookDialogHwnd = nullptr;
			t_hookDialog = nullptr;
			// VPV-FALLBACK vpv-gui-subclass-hook: thread shortcut hook install failure logged; main dialog shortcuts continue
			DebugLog::Log("VP-V thread shortcut hook unavailable: error=%lu", ::GetLastError());
		}
	}
} // namespace

// Nested struct of friend struct VpvGuiHost so every helper inherits full access to
// CVideoProcessorDlg's protected members under MSVC /permissive-.
struct VpvGuiHost::Detail
{
	static void ObserveRecoveryResetFromCoordinator(
		const CVideoProcessorDlg& dlg,
		AutoReportTracker& tracker) noexcept
	{
		if (!dlg.m_rendererResetCoordinator)
			return;
		const auto diag = dlg.m_rendererResetCoordinator->GetDiagnostics();
		if (diag.acceptedRequestCount > tracker.lastSeenCoordinatorAcceptedCount)
		{
			tracker.lastSeenCoordinatorAcceptedCount = diag.acceptedRequestCount;
			const char* reason = diag.hasPending ? RecoveryResetReasonText(diag.pendingReason) : "recovery-reset";
			if (reason)
			{
				++tracker.observedRecoveryResetCount;
				tracker.lastRecoveryReason = reason;
			}
		}
	}

	static void RestartDeckLinkDiscoverer(CVideoProcessorDlg& dlg,
		const DeckLinkCaptureFormatPreferences& prefs,
		const char* logLabel)
	{
		if (dlg.m_blackMagicDeviceDiscoverer)
		{
			try { dlg.m_blackMagicDeviceDiscoverer->Stop(); }
			catch (const std::exception& ex) { DebugLog::Log("DeckLink discoverer stop failed: %s", ex.what()); }
			dlg.m_blackMagicDeviceDiscoverer.Release();
		}
		dlg.m_blackMagicDeviceDiscoverer = new BlackMagicDeckLinkCaptureDeviceDiscoverer(dlg, prefs);
		try { dlg.m_blackMagicDeviceDiscoverer->Start(); }
		// VPV-FALLBACK none: DeckLink runtime absent or discoverer start failed; other capture devices continue
		catch (const std::exception& ex) { DebugLog::Log("DeckLink discovery unavailable: %s", ex.what()); }
		DebugLog::Log("%s: rgb8=%s rgb10=%s rgb12=%s",
			logLabel,
			DeckLinkPixelFormatName(prefs.rgb8),
			DeckLinkPixelFormatName(prefs.rgb10),
			DeckLinkPixelFormatName(prefs.rgb12));
	}

	static HWND FindVisibleConfigEditorWindow()
	{
		HWND found = nullptr;
		::EnumWindows(
			[](HWND hwnd, LPARAM lParam) -> BOOL
			{
				if (!::IsWindowVisible(hwnd))
					return TRUE;
				wchar_t className[128] = {};
				wchar_t title[512] = {};
				if (::GetClassNameW(hwnd, className, ARRAYSIZE(className)) > 0 &&
					_wcsnicmp(className, L"Qt", 2) == 0 &&
					::GetWindowTextW(hwnd, title, ARRAYSIZE(title)) > 0 &&
					ConfigurationLiveApply::IsConfigurationEditorTitle(title))
				{
					*reinterpret_cast<HWND*>(lParam) = hwnd;
					return FALSE;
				}
				return TRUE;
			},
			reinterpret_cast<LPARAM>(&found));
		return found;
	}

	static std::shared_ptr<IVideoRenderer> LoadLiveRenderer(CVideoProcessorDlg& dlg)
	{
		return std::atomic_load_explicit(&dlg.m_videoRenderer, std::memory_order_acquire);
	}

	static void ReloadVpvAccelerators(const ConfigFile& config, std::vector<ACCEL>& out)
	{
		out.clear();
		struct Entry
		{
			const char* key;
			WORD cmd;
		};
		static constexpr Entry kEntries[] = {
			{ "room_lights", ID_COMMAND_ROOM_LIGHTS },
			{ "state_report", ID_COMMAND_STATE_REPORT },
			{ "raw_capture", ID_COMMAND_RAW_CAPTURE_TOGGLE },
			{ "dv_compare_capture", ID_COMMAND_DV_COMPARE_CAPTURE },
			{ "toggle_activity_toast", ID_COMMAND_ACTIVITY_TOAST_TOGGLE },
		};
		for (const Entry& entry : kEntries)
		{
			std::string configured;
			std::string chord;
			if (config.TryGetString("shortcuts", entry.key, configured))
			{
				chord = ConfigFile::Trim(configured);
				if (chord.empty() || ConfigFile::NormalizeName(chord) == "none")
					continue;
			}
			else
			{
				const char* compiled = nullptr;
				bool rendererSpecific = false;
				if (!DialogShortcuts::TryGetCompiledDefault(entry.key, compiled, rendererSpecific) ||
					!compiled || !compiled[0])
				{
					continue;
				}
				chord = compiled;
			}
			ACCEL accel = {};
			if (!DialogShortcuts::TryParseShortcut(chord, accel))
			{
				const char* compiled = nullptr;
				bool rendererSpecific = false;
				if (!DialogShortcuts::TryGetCompiledDefault(entry.key, compiled, rendererSpecific) ||
					!compiled || !DialogShortcuts::TryParseShortcut(compiled, accel))
				{
					continue;
				}
			}
			accel.cmd = entry.cmd;
			out.push_back(accel);
		}
	}

	static Vpv::ProfileRules::RuleVariables BuildRuleVariables(const VpvGuiInternal::DialogState& state)
	{
		Vpv::ProfileRules::RuleVariables vars;
		vars.source = SourceRuleVariable::kCapture;
		vars.ambient = state.ambientValue;
		vars.content = state.contentValue;
		vars.hasHdrInferred = true;
		vars.hdrInferred = state.hdrInferredApplied;
		return vars;
	}

	static bool SyncRuleVariablesToRenderer(VpvGuiInternal::DialogState& state, IVideoRenderer* renderer)
	{
		const Vpv::ProfileRules::RuleVariables vars = BuildRuleVariables(state);
		Vpv::ProfileRules::SetActiveRuleVariables(vars);
		const std::string serialized = Vpv::ProfileRules::SerializeRuleVariables(vars);
		if (!renderer)
		{
			state.lastSyncedRuleVarsRenderer = nullptr;
			state.lastSyncedRuleVarsSerialized.clear();
			return false;
		}
		if (state.lastSyncedRuleVarsRenderer == renderer &&
			state.lastSyncedRuleVarsSerialized == serialized)
		{
			return false;
		}
		CString reply;
		const std::string cmd = "set " + serialized;
		if (!VpvCalls::InvokeModuleCommand(renderer, "vpv_rule_vars", cmd.c_str(), reply))
		{
			state.lastSyncedRuleVarsRenderer = nullptr;
			state.lastSyncedRuleVarsSerialized.clear();
			return false;
		}
		state.lastSyncedRuleVarsRenderer = renderer;
		state.lastSyncedRuleVarsSerialized = serialized;
		return true;
	}

	static void ApplySnapshotToRenderer(CVideoProcessorDlg& dlg,
		IVideoRenderer* liveRenderer,
		const UnifiedProfileRuntime::Snapshot& snapshot,
		const char* tag,
		bool restartAlreadyRequested)
	{
		if (!liveRenderer || dlg.m_wantToTerminate)
			return;
		CString activeState;
		bool rendererRestartRequired = false;
		bool liveResetRequired = false;
		const bool applied = liveRenderer->ApplyApplicationState(
			snapshot, activeState, rendererRestartRequired, liveResetRequired);
		const CStringA activeText(activeState);
		if (!applied)
		{
			DebugLog::Log("VP-V live config apply (%s): renderer did not apply update (%s)",
				tag, activeText.GetString());
			return;
		}
		if (rendererRestartRequired)
		{
			DebugLog::Log("VP-V live config apply (%s): renderer restart required (%s)",
				tag, activeText.GetString());
			if (!restartAlreadyRequested && !dlg.m_wantToRestartRenderer)
			{
				if (::IsWindow(dlg.m_rendererFullscreenCheck.GetSafeHwnd()) &&
					dlg.m_rendererFullscreenCheck.GetCheck() == BST_CHECKED &&
					dlg.m_fullScreenVideoWindow &&
					::IsWindow(dlg.m_fullScreenVideoWindow->GetHWND()))
				{
					dlg.m_preserveFullscreenHostForProfileRestart = true;
				}
				dlg.OnCommandRendererRestart();
			}
		}
		else if (liveResetRequired)
		{
			DebugLog::Log("VP-V live config apply (%s): live queue reset requested (%s)",
				tag, activeText.GetString());
			liveRenderer->ResetLiveQueue();
		}
		else
		{
			DebugLog::Log("VP-V live config apply (%s): applied live to renderer (%s)",
				tag, activeText.GetString());
		}
	}

	static void SyncVpvGlobalShortcuts(CVideoProcessorDlg& dlg, VpvGuiInternal::DialogState& state)
	{
		const HWND hwnd = dlg.GetSafeHwnd();
		const bool originalPathway = state.dvTunnelOriginalPathway.load(std::memory_order_acquire);
		if (!hwnd || originalPathway)
		{
			DialogShortcuts::StopObserverForDialog();
			state.lastShortcutObserverSignature.clear();
			if (originalPathway && state.vpvStoppedBillShortcutObserver && hwnd)
			{
				state.vpvStoppedBillShortcutObserver = false;
				dlg.StartGlobalShortcutObserver();
			}
			return;
		}

		// VP-V pathway: stop Bill's duplicate WH_KEYBOARD_LL observer so global_hotkeys=false
		// is strictly respected and every host + VP-V action runs through one observer.
		dlg.StopGlobalShortcutObserver();
		state.vpvStoppedBillShortcutObserver = true;

		std::vector<ACCEL> merged = dlg.m_configuredAccelerators;
		std::set<WORD> existingCmds;
		for (const ACCEL& a : merged)
			existingCmds.insert(a.cmd);
		for (const ACCEL& a : state.vpvAccelerators)
		{
			if (existingCmds.insert(a.cmd).second)
				merged.push_back(a);
		}

		if (!state.startupHideUiLatched)
		{
			state.startupHideUi = dlg.m_hideUI;
			state.startupHideUiLatched = true;
		}
		const bool hideUi = state.startupHideUi;

		std::ostringstream sig;
		sig << reinterpret_cast<uintptr_t>(hwnd) << '|'
			<< (dlg.m_interfaceMode == ApplicationInterface::Mode::Modern ? 1 : 0) << '|'
			<< (hideUi ? 1 : 0) << '|'
			<< (dlg.m_shortcutsForegroundOnly ? 1 : 0) << '|'
			<< (state.shortcutsGlobalHotkeys ? 1 : 0) << '|';
		for (const std::string& act : state.shortcutsGlobalActions)
			sig << act << ',';
		sig << '|';
		for (const ACCEL& a : merged)
			sig << static_cast<unsigned>(a.fVirt) << ':' << static_cast<unsigned>(a.key)
				<< ':' << static_cast<unsigned>(a.cmd) << ';';
		const std::string signature = sig.str();
		if (signature == state.lastShortcutObserverSignature)
			return;
		state.lastShortcutObserverSignature = signature;

		DialogShortcuts::StartObserverForDialog(
			hwnd,
			dlg.m_interfaceMode == ApplicationInterface::Mode::Modern,
			hideUi,
			dlg.m_shortcutsForegroundOnly,
			state.shortcutsGlobalHotkeys,
			state.shortcutsGlobalActions,
			merged,
			&Detail::FindVisibleConfigEditorWindow);
	}

	static double ResolveSourceRateHz(CVideoProcessorDlg& dlg, const UnifiedProfileRuntime::Snapshot* snapshot)
	{
		auto parseRateHz = [](const std::string& text, double& hz) -> bool {
			std::istringstream iss(text);
			iss.imbue(std::locale::classic());
			double value = 0.0;
			if ((iss >> value) && (iss >> std::ws).eof() && std::isfinite(value) && value > 0.0)
			{
				hz = value;
				return true;
			}
			return false;
		};
		if (snapshot)
		{
			std::string text;
			double hz = 0.0;
			if ((snapshot->LookupVariable("source_rate", text) || snapshot->LookupVariable("cadence", text)) &&
				parseRateHz(text, hz))
				return hz;
		}
		if (dlg.m_captureDeviceVideoState)
		{
			const auto lookup = StateVariables::VideoStateLookup(dlg.m_captureDeviceVideoState);
			std::string text;
			double hz = 0.0;
			if (lookup && (lookup("source_rate", text) || lookup("cadence", text)) &&
				parseRateHz(text, hz))
				return hz;
		}
		return 0.0;
	}

	static void SyncQueueDelayBudget(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		IVideoRenderer* renderer,
		const ConfigFile* explicitEffectiveConfig = nullptr)
	{
		if (!renderer)
		{
			state.lastSyncedQueueDelayRenderer = nullptr;
			state.lastSyncedQueueDelayBudgetMs = -1;
			LookaheadSyncStates().erase(&state);
			return;
		}
		bool originalPathway = state.dvTunnelOriginalPathway.load(std::memory_order_acquire);
		const auto snapshot = dlg.m_profileRuntime.GetSnapshot();
		Vpv::ProfileQueueAdvice::SnapshotAdvice advice;
		bool hasAdvice = false;
		if (!originalPathway)
		{
			const Vpv::ProfileRules::RuleVariables ruleVars = BuildRuleVariables(state);
			Vpv::ProfileRules::SetActiveRuleVariables(ruleVars);
			if (snapshot)
			{
				const ConfigFile* retainedCfg =
					(state.liveReload.Engaged() && state.hasLastAcceptedVpvConfig)
						? &state.lastAcceptedVpvConfig
						: nullptr;
				advice = Vpv::ProfileQueueAdvice::ForSnapshot(
					*snapshot, &ruleVars, retainedCfg, !state.lastAcceptedUsingSidecar);
				hasAdvice = true;
				if (advice.originalPathway)
					originalPathway = true;
			}
		}
		// A5 / F100: signed tri-state (-1 = not set, 0 = explicit off, > 0 = ms) across all senders.
		int desiredBudgetMs = -1;
		if (!originalPathway && hasAdvice)
		{
			if (advice.queue.lowLatencyPath)
			{
				desiredBudgetMs = 0;
			}
			else if (advice.queue.hasTargetLatencyMs && advice.queue.targetLatencyMs > 0)
			{
				desiredBudgetMs = advice.queue.targetLatencyMs;
			}
			else if (advice.queue.latencyDecided ||
				(advice.queue.hasTargetLatencyMs && advice.queue.targetLatencyMs == 0))
			{
				desiredBudgetMs = 0;
			}
		}
		if (originalPathway)
		{
			if (state.lastSyncedQueueDelayRenderer == renderer &&
				state.lastSyncedQueueDelayBudgetMs >= 0)
			{
				VpvCalls::SetQueueDelayBudget(renderer, -1);
			}
			state.lastSyncedQueueDelayRenderer = renderer;
			state.lastSyncedQueueDelayBudgetMs = -1;
		}
		else
		{
			const bool budgetChanged = state.lastSyncedQueueDelayRenderer != renderer ||
				state.lastSyncedQueueDelayBudgetMs != desiredBudgetMs;
			if (budgetChanged)
			{
				VpvCalls::SetQueueDelayBudget(renderer, desiredBudgetMs);
				// CFB-LAT: say where the delay came from (the default standard, or a [queue] section's own value).
				if (desiredBudgetMs > 0)
				{
					DebugLog::Log("Queue: delay budget %d ms (source: %s)", desiredBudgetMs,
						advice.queue.latencyIsStandardDefault ? "default standard" : "[queue] section");
				}
				state.lastSyncedQueueDelayRenderer = renderer;
				state.lastSyncedQueueDelayBudgetMs = desiredBudgetMs;
			}
		}

		LookaheadSyncState& lookSync = LookaheadSyncStates()[&state];
		if (originalPathway)
		{
			// Original pathway: keep Bill's active_picture_lookahead_frames 100% inert.
			// Clear automatic look-ahead only if this renderer previously enabled it on VP-V.
			if (lookSync.renderer == renderer && lookSync.synced && lookSync.automatic)
				VpvCalls::SetActivePictureLookaheadAutomatic(renderer, false);
			state.activePictureLookaheadConfigured = false;
			state.activePictureLookaheadAutomatic = false;
			lookSync.renderer = renderer;
			lookSync.synced = false;
			lookSync.automatic = false;
			lookSync.frames = 0;
			return;
		}

		// VP-V pathway: enforce strict vpv.cfg single-authority for active_picture_lookahead_frames.
		bool lookaheadConfigured = false;
		size_t configuredLookahead = 0;
		const std::string profileName = (hasAdvice && !advice.effectiveQueueProfile.empty())
			? advice.effectiveQueueProfile
			: (snapshot ? snapshot->queue.profile : std::string());
		const std::string hostConfigPath = (snapshot && snapshot->configuration &&
			!snapshot->configuration->GetLoadedPath().empty())
			? snapshot->configuration->GetLoadedPath()
			: state.watchedConfig.billPath;
		const bool sidecarExists = Vpv::SidecarConfig::SidecarExistsFor(hostConfigPath);

		if (hasAdvice && snapshot->configuration && !snapshot->configuration->GetLoadedPath().empty())
		{
			lookaheadConfigured = advice.hasActivePictureLookaheadFrames;
			configuredLookahead = advice.activePictureLookaheadFrames;
			// Only when no vpv.cfg exists on disk (legacy fallback) may base [queue] in
			// VideoProcessor.cfg supply a default when the named profile omits the key.
			if (!sidecarExists && !lookaheadConfigured)
			{
				ReadLookaheadFromConfig(*snapshot->configuration, profileName,
					lookaheadConfigured, configuredLookahead);
			}
		}
		else if (explicitEffectiveConfig)
		{
			ReadLookaheadFromConfig(*explicitEffectiveConfig, profileName,
				lookaheadConfigured, configuredLookahead);
		}
		else if (state.liveReload.Engaged() && state.hasLastAcceptedVpvConfig)
		{
			ReadLookaheadFromConfig(state.lastAcceptedVpvConfig, profileName,
				lookaheadConfigured, configuredLookahead);
		}
		else
		{
			ConfigFile effectiveCfg;
			std::string effectivePath;
			bool usingSidecar = false;
			if (VpvGui::LoadEffectiveVpvConfig(effectiveCfg, nullptr, &effectivePath, &usingSidecar))
			{
				ReadLookaheadFromConfig(effectiveCfg, profileName,
					lookaheadConfigured, configuredLookahead);
			}
			else if (usingSidecar)
			{
				// F6 (Owner 2026-12-24): damaged vpv.cfg stays on VP-V with last good settings
				// (never drops silently onto Original or zeroes the delay budget).
				// VPV-FALLBACK vpv-sidecar-load: corrupt/unreadable vpv.cfg keeps last good VP-V settings
				DebugLog::Log(
					"vpv.cfg: SyncQueueDelayBudget rejected corrupt sidecar '%s'; keeping last good VP-V settings",
					effectivePath.c_str());
				return;
			}
		}

		const bool lowLatencyPath = hasAdvice ? advice.queue.lowLatencyPath : false;
		size_t queueCapacity = dlg.GetSafeHwnd()
			? dlg.GetRendererVideoFrameQueueSizeMax()
			: dlg.m_profileBaseQueueCapacity;
		if (snapshot && snapshot->queue.hasQueueSize)
			queueCapacity = snapshot->queue.queueSize;
		if (queueCapacity == 0)
			queueCapacity = dlg.m_profileBaseQueueCapacity;

		if (snapshot && hasAdvice)
		{
			VpvGui::QueuePolicyRequest req;
			req.hasTargetLatencyMs = advice.queue.hasTargetLatencyMs;
			req.targetLatencyMs = advice.queue.targetLatencyMs;
			req.lowLatencyPath = lowLatencyPath;
			req.generalRateFixes = advice.generalRateFixes;
			req.lookAheadQueueFrames = advice.lookAheadQueueFrames;
			req.profileBaseTargetFrames = dlg.m_profileBaseTargetFrames;
			req.profileBaseStartupPrerollFrames = dlg.m_profileBaseStartupPrerollFrames;
			req.profileBaseActivePictureLookaheadFrames = dlg.m_profileBaseActivePictureLookaheadFrames;
			req.queueCapacity = queueCapacity;
			req.sourceRateHz = ResolveSourceRateHz(dlg, snapshot.get());
			req.capacityChanged = (lookSync.renderer != renderer || !lookSync.synced);
			req.hasExplicitLookahead = true;
			req.explicitLookaheadConfigured = lookaheadConfigured;
			req.explicitLookaheadFrames = configuredLookahead;
			state.activePictureLookaheadConfigured = lookaheadConfigured;
			bool policyChanged = false;
			VpvGui::ApplyUnifiedQueueTargetAndLookahead(
				state, videoProcessorApp, renderer, *snapshot, req, policyChanged);
			VpvGui::LogQueueTargetFromTimeIfNeeded(state, policyChanged);
			lookSync.renderer = renderer;
			lookSync.synced = true;
			lookSync.automatic = state.activePictureLookaheadAutomatic;
			lookSync.frames = videoProcessorApp.GetActivePictureLookaheadFrames();
			return;
		}

		const size_t targetFrames = (snapshot && snapshot->queue.hasTargetFrames)
			? snapshot->queue.targetFrames
			: videoProcessorApp.GetQueueSteadyReserveFrames();
		const size_t desiredLookahead = QueueLookahead::ResolveActivePictureLookahead(
			lookaheadConfigured, configuredLookahead, lowLatencyPath,
			targetFrames, queueCapacity);
		const bool automatic = !lookaheadConfigured;

		state.activePictureLookaheadConfigured = lookaheadConfigured;
		state.activePictureLookaheadAutomatic = automatic;

		if (lookSync.renderer != renderer ||
			!lookSync.synced ||
			lookSync.automatic != automatic ||
			lookSync.frames != desiredLookahead ||
			videoProcessorApp.GetActivePictureLookaheadFrames() != desiredLookahead)
		{
			if (lookSync.renderer != renderer ||
				!lookSync.synced ||
				lookSync.frames != desiredLookahead ||
				lookaheadConfigured != state.activePictureLookaheadLoggedConfigured)
			{
				DebugLog::Log(
					"Queue: active_picture_lookahead_frames=%zu (%s; profile=%s target=%zu queue_size=%zu low_latency=%d)",
					desiredLookahead,
					lookaheadConfigured ? "configured" : "auto",
					profileName.c_str(),
					targetFrames,
					queueCapacity,
					lowLatencyPath ? 1 : 0);
				state.activePictureLookaheadLoggedConfigured = lookaheadConfigured;
			}
			VpvCalls::SetActivePictureLookaheadAutomatic(renderer, automatic);
			videoProcessorApp.SetActivePictureLookaheadFrames(desiredLookahead);
			renderer->SetActivePictureLookaheadFrames(desiredLookahead);
			lookSync.renderer = renderer;
			lookSync.synced = true;
			lookSync.automatic = automatic;
			lookSync.frames = desiredLookahead;
		}
	}

	static void RefreshProfilesForRuleVariables(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		const char* reason)
	{
		const auto liveRenderer = LoadLiveRenderer(dlg);
		if (state.dvTunnelOriginalPathway.load(std::memory_order_acquire))
		{
			dlg.RefreshUnifiedProfilesForRuleContext(reason);
			SyncQueueDelayBudget(dlg, state, liveRenderer.get());
			return;
		}
		SyncRuleVariablesToRenderer(state, liveRenderer.get());
		dlg.RefreshUnifiedProfilesForRuleContext(reason);
		SyncQueueDelayBudget(dlg, state, liveRenderer.get());
		if (liveRenderer && !dlg.m_wantToTerminate)
		{
			if (const auto snapshot = dlg.m_profileRuntime.GetSnapshot())
			{
				const char* tag = (reason && reason[0]) ? reason : "vpv-rule-context";
				ApplySnapshotToRenderer(dlg, liveRenderer.get(), *snapshot, tag, false);
			}
		}
	}

	static ConfigurationRpcProtocol::Frame MakeRpcError(uint16_t operation, const std::string& message)
	{
		ConfigurationRpcProtocol::Frame response;
		response.operation = static_cast<uint16_t>(
			operation | ConfigurationRpcProtocol::ResponseFlag | ConfigurationRpcProtocol::ErrorFlag);
		ConfigurationRpcProtocol::WriteString(response.payload, message);
		return response;
	}

	static VpvGui::FallbackNoticeHost BuildFallbackHost(CVideoProcessorDlg& dlg)
	{
		VpvGui::FallbackNoticeHost host;
		host.profileChangeDisplaySeconds = dlg.m_profileChangeDisplaySeconds;
		host.rendererGeneration = dlg.m_rendererGeneration.load(std::memory_order_acquire);
		host.showDetail = [&dlg](const CString& text, uint32_t gen)
		{
			dlg.OnRendererDetailString(text, gen);
		};
		host.showOverlay = [&dlg](const std::vector<ProfileChangeOverlay::Item>& items,
			bool replaceExisting, const char* reason)
		{
			dlg.ShowProfileOverlayItems(items, replaceExisting, reason);
		};
		host.publishProfileStatus = [&dlg]()
		{
			dlg.PublishActiveProfileStatus();
		};
		return host;
	}

	static VpvGui::StateReportContext BuildStateReportContext(CVideoProcessorDlg& dlg)
	{
		VpvGui::StateReportContext ctx;
		ctx.notifyHwnd = dlg.GetSafeHwnd();
		ctx.liveRenderer = LoadLiveRenderer(dlg);
		ctx.renderer = ctx.liveRenderer.get();
		ctx.activeRendererIsDirectShow = dlg.m_activeRendererIsDirectShow;
		ctx.rendererGeneration = dlg.m_rendererGeneration.load(std::memory_order_acquire);
		ctx.rendererState = dlg.m_rendererState;
		ctx.fullscreenWindowActive = dlg.m_fullScreenVideoWindow != nullptr &&
			::IsWindow(dlg.m_fullScreenVideoWindow->GetHWND());
		ctx.hideUi = dlg.m_hideUI;
		ctx.statsOverlayVisible = dlg.m_statsOverlay != nullptr &&
			dlg.m_statsOverlayRequestedVisible;
		ctx.profileChangeDisplaySeconds = dlg.m_profileChangeDisplaySeconds;
		ctx.shortcutsForegroundOnly = dlg.m_shortcutsForegroundOnly;
		ctx.captureVideoState = dlg.m_captureDeviceVideoState.p;
		ctx.profileSnapshot = dlg.m_profileRuntime.GetSnapshot();
		ctx.toastHost = BuildFallbackHost(dlg);
		return ctx;
	}

	static VpvGui::HdrInferenceContext BuildHdrContext(CVideoProcessorDlg& dlg,
		const VpvGuiInternal::DialogState& state)
	{
		VpvGui::HdrInferenceContext ctx;
		ctx.captureState = dlg.m_captureDeviceVideoState.p;
		ctx.liveRenderer = LoadLiveRenderer(dlg);
		ctx.useNewLldvHeuristic = dlg.m_useNewLldvHeuristic;
		ctx.captureInputBitDepth = state.captureInputBitDepth;
		ctx.enableDolbyVisionTunnel = dlg.m_enableDolbyVisionTunnel;
		ctx.profileDolbyVisionTunnelOverride = dlg.m_profileDolbyVisionTunnelOverride;
		ctx.isLibplaceboRenderer = dlg.IsAlphaRendererSelected();
		ctx.hdrColorspaceRec709 =
			dlg.m_vpRendererHDRColorSpaceOption == HdrColorspaceOptions::HDR_COLORSPACE_REC709;
		ctx.containerOverride = dlg.m_vpRendererContainerColorSpace;
		ctx.lldvModesSelected = dlg.IsNewLldvModeSelected();
		ctx.originalPathway = state.dvTunnelOriginalPathway.load(std::memory_order_acquire);
		return ctx;
	}

	static bool IsBillNewLldvCandidateSignal(const VideoState* capture)
	{
		return capture != nullptr &&
			capture->valid &&
			!capture->exactSignal &&
			capture->colorspace == ColorSpace::BT_2020 &&
			capture->eotf == EOTF::SDR &&
			!capture->hdrData;
	}

	static void SuppressBillLldvConfirmationIfNeeded(CVideoProcessorDlg& dlg,
		const VpvGuiInternal::DialogState& state)
	{
		if (state.dvTunnelOriginalPathway.load(std::memory_order_acquire) ||
			!dlg.m_useNewLldvHeuristic ||
			state.hdrInference.IsInferredPq())
		{
			return;
		}
		// Prevent Bill's independent 1.5s LLDV timer/video-state handler from overriding
		// VP-V's eligibility gates or SDR picture veto while VP-V owns inference, without
		// fabricating a candidate on non-candidate signals.
		dlg.m_newLldvCandidateConfirmed = false;
		if (IsBillNewLldvCandidateSignal(dlg.m_captureDeviceVideoState.p))
		{
			dlg.m_newLldvCandidateActive = true;
			dlg.m_newLldvCandidateSince = ::GetTickCount();
		}
		else
		{
			dlg.m_newLldvCandidateActive = false;
			dlg.m_newLldvCandidateSince = 0;
		}
	}

	static bool ReconcileHdrInferenceAndTunnel(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		bool callBuildPushFirst,
		bool allowLldvRestart,
		bool* stateAdjustedOut = nullptr)
	{
		const VideoState* const capture = dlg.m_captureDeviceVideoState.p;
		const bool originalPath = state.dvTunnelOriginalPathway.load(std::memory_order_acquire);
		const bool tunnelSwitchOn = dlg.m_profileDolbyVisionTunnelOverride >= 0
			? dlg.m_profileDolbyVisionTunnelOverride != 0
			: dlg.m_enableDolbyVisionTunnel;
		const bool isLibplacebo = dlg.IsAlphaRendererSelected();
		const std::string rawEotf = capture && capture->valid
			? std::string(CStringA(ToString(capture->eotf)).GetString())
			: std::string("unknown");
		const std::string rawColorspace = capture && capture->valid
			? std::string(CStringA(ToString(capture->colorspace)).GetString())
			: std::string("unknown");
		const auto showOverlay = [&dlg](const std::vector<ProfileChangeOverlay::Item>& items,
			bool replaceExisting, const char* reason)
		{
			dlg.ShowProfileOverlayItems(items, replaceExisting, reason);
		};

		if (originalPath)
		{
			VideoState dummy;
			VpvGui::EvaluateAndApplyDolbyVisionTunnel(
				state, capture, dummy, tunnelSwitchOn, isLibplacebo);
			VpvGui::UpdateHdrInferredTransitionState(
				state, nullptr, false, rawEotf, rawColorspace, showOverlay);
			return callBuildPushFirst && capture != nullptr ? dlg.BuildPushVideoState() : true;
		}

		const auto hdrCtx = BuildHdrContext(dlg, state);
		const bool vpInferredPq = capture != nullptr && capture->valid &&
			!capture->exactSignal &&
			hdrCtx.useNewLldvHeuristic &&
			state.hdrInference.IsInferredPq() &&
			VpvGui::HdrModesPermitInference(state, hdrCtx) &&
			!VpvGui::ProfileTunnelClaimsSignal(state, hdrCtx.profileDolbyVisionTunnelOverride, capture);

		// Align Bill's m_newLldvCandidateConfirmed with VP-V's authoritative tracker BEFORE
		// BuildPushVideoState so an SDR-vetoed or ineligible epoch cannot re-assert EOTF::PQ.
		if (vpInferredPq)
		{
			dlg.m_newLldvCandidateActive = true;
			dlg.m_newLldvCandidateConfirmed = true;
		}
		else
		{
			dlg.m_newLldvCandidateConfirmed = false;
			if (IsBillNewLldvCandidateSignal(capture))
			{
				dlg.m_newLldvCandidateActive = true;
				dlg.m_newLldvCandidateSince = ::GetTickCount();
			}
			else
			{
				dlg.m_newLldvCandidateActive = false;
				dlg.m_newLldvCandidateSince = 0;
			}
		}

		bool rendererAccepted = true;
		if (callBuildPushFirst && capture != nullptr)
			rendererAccepted = dlg.BuildPushVideoState();

		if (!capture || !capture->valid || !dlg.m_builtVideoState || !dlg.m_builtVideoState->valid)
		{
			VideoState dummy;
			VpvGui::EvaluateAndApplyDolbyVisionTunnel(
				state, capture, dummy, tunnelSwitchOn, isLibplacebo);
			VpvGui::UpdateHdrInferredTransitionState(
				state, nullptr, false, rawEotf, rawColorspace, showOverlay);
			return rendererAccepted;
		}

		// Bill's VideoState::VideoState(const VideoState&) leaves m_refCount uninitialized
		// until CComPtr assignment calls AddRef() — never use CComPtr::Attach here.
		VideoStateComPtr adjusted = new VideoState(*dlg.m_builtVideoState);
		const bool billHadTunnel = dlg.m_builtVideoState->dolbyVisionTunnel;
		VpvGui::EvaluateAndApplyDolbyVisionTunnel(
			state, capture, *adjusted, tunnelSwitchOn, isLibplacebo);

		bool needsPush = false;
		if (billHadTunnel && !adjusted->dolbyVisionTunnel)
		{
			// Tunnel handed off to the normal path: undo Bill's tunnel PQ/BT.2020 synthesis.
			adjusted->eotf = capture->eotf;
			adjusted->colorspace = capture->colorspace;
			if (::IsWindow(dlg.m_colorspaceContainerCombo.GetSafeHwnd()))
			{
				const int sel = dlg.m_colorspaceContainerCombo.GetCurSel();
				if (sel >= 0)
				{
					const ColorSpace containerOverride =
						static_cast<ColorSpace>(dlg.m_colorspaceContainerCombo.GetItemData(sel));
					if (containerOverride != ColorSpace::UNKNOWN)
						adjusted->colorspace = containerOverride;
				}
			}
			adjusted->hdrData = capture->hdrData
				? std::make_shared<HDRData>(*capture->hdrData)
				: nullptr;
			needsPush = true;
		}
		else if (!billHadTunnel && adjusted->dolbyVisionTunnel)
		{
			needsPush = true;
		}

		const bool effectiveInferredPq = vpInferredPq && !adjusted->dolbyVisionTunnel;
		if (effectiveInferredPq && adjusted->eotf != EOTF::PQ)
		{
			adjusted->eotf = EOTF::PQ;
			if (!adjusted->hdrData)
			{
				adjusted->hdrData = std::make_shared<HDRData>();
				adjusted->hdrData->displayPrimaryRedX = ColorSpaceToCie1931RedX(ColorSpace::BT_2020);
				adjusted->hdrData->displayPrimaryRedY = ColorSpaceToCie1931RedY(ColorSpace::BT_2020);
				adjusted->hdrData->displayPrimaryGreenX = ColorSpaceToCie1931GreenX(ColorSpace::BT_2020);
				adjusted->hdrData->displayPrimaryGreenY = ColorSpaceToCie1931GreenY(ColorSpace::BT_2020);
				adjusted->hdrData->displayPrimaryBlueX = ColorSpaceToCie1931BlueX(ColorSpace::BT_2020);
				adjusted->hdrData->displayPrimaryBlueY = ColorSpaceToCie1931BlueY(ColorSpace::BT_2020);
				adjusted->hdrData->whitePointX = ColorSpaceToCie1931WpX(ColorSpace::BT_2020);
				adjusted->hdrData->whitePointY = ColorSpaceToCie1931WpY(ColorSpace::BT_2020);
				adjusted->hdrData->primariesFilledByVp = true;
				VpvGui::LldvMetadataContext metaCtx;
				metaCtx.useNewLldvHeuristic = dlg.m_useNewLldvHeuristic;
				metaCtx.profileSnapshot = dlg.m_profileRuntime.GetSnapshot();
				metaCtx.cliMaxCll = dlg.m_lldvMaxCllOverride;
				metaCtx.cliMaxFall = dlg.m_lldvMaxFallOverride;
				metaCtx.cliMasteringMin = dlg.m_lldvMasteringMinLuminanceOverride;
				metaCtx.cliMasteringMax = dlg.m_lldvMasteringMaxLuminanceOverride;
				VpvGui::ApplyLldvStaticMetadataToState(metaCtx, *adjusted->hdrData);
			}
			needsPush = true;
		}
		else if (!effectiveInferredPq && !adjusted->dolbyVisionTunnel &&
			capture->eotf == EOTF::SDR && adjusted->eotf == EOTF::PQ)
		{
			// VP-V vetoed or rejected PQ inference on an SDR capture: restore SDR.
			adjusted->eotf = EOTF::SDR;
			adjusted->hdrData = capture->hdrData
				? std::make_shared<HDRData>(*capture->hdrData)
				: nullptr;
			needsPush = true;
		}

		if (needsPush)
		{
			const bool videoStateChanged =
				adjusted->eotf != dlg.m_builtVideoState->eotf ||
				adjusted->colorspace != dlg.m_builtVideoState->colorspace ||
				adjusted->dolbyVisionTunnel != dlg.m_builtVideoState->dolbyVisionTunnel;
			if (stateAdjustedOut && videoStateChanged)
				*stateAdjustedOut = true;
			dlg.m_builtVideoState = adjusted;
			dlg.m_lastEffectiveEotf = adjusted->eotf;
			if (::IsWindow(dlg.m_videoEotfText.GetSafeHwnd()))
			{
				dlg.m_videoEotfText.SetWindowText(
					effectiveInferredPq ? VpvGui::InferredEotfDisplayText(state) : ToString(adjusted->eotf));
			}
			rendererAccepted = dlg.PushRendererVideoState();
		}
		else if (effectiveInferredPq && ::IsWindow(dlg.m_videoEotfText.GetSafeHwnd()))
		{
			dlg.m_videoEotfText.SetWindowText(VpvGui::InferredEotfDisplayText(state));
		}

		VpvGui::UpdateHdrInferredTransitionState(
			state, dlg.m_builtVideoState.p, effectiveInferredPq, rawEotf, rawColorspace, showOverlay);
		// B16: record LLDV decision diagnostics with Bill's exact Vertex2 custom HDR signature.
		const HDRData* const rawHdrData = (capture != nullptr && capture->valid) ? capture->hdrData.get() : nullptr;
		const bool hasRawHdr = rawHdrData != nullptr;
		const bool hasVertex2Hdr = rawHdrData != nullptr &&
			rawHdrData->maxCll == 1000.0 &&
			rawHdrData->maxFall == 1000.0 &&
			rawHdrData->masteringDisplayMinLuminance == 0.0 &&
			rawHdrData->masteringDisplayMaxLuminance == 1000.0;
		const bool isLegacyLldv = !hdrCtx.useNewLldvHeuristic && capture != nullptr && capture->valid &&
			capture->colorspace == ColorSpace::BT_2020 && capture->eotf == EOTF::PQ &&
			(!hasRawHdr || hasVertex2Hdr);
		const bool isLldv = effectiveInferredPq || isLegacyLldv ||
			(dlg.m_builtVideoState != nullptr && dlg.m_builtVideoState->dolbyVisionTunnel);
		VpvGui::LogLldvDecisionAndRecordNote(
			state, hdrCtx, isLldv, isLegacyLldv, hasVertex2Hdr, hasRawHdr,
			tunnelSwitchOn, rawEotf, rawColorspace);

		if (allowLldvRestart && effectiveInferredPq)
		{
			const auto liveRenderer = LoadLiveRenderer(dlg);
			if (!liveRenderer || !liveRenderer->SupportsDynamicVideoState() || !rendererAccepted)
				dlg.ScheduleNewLldvRendererRestart();
		}

		return rendererAccepted;
	}

	static VpvGui::HdrVetoUiCallbacks BuildHdrCallbacks(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		const std::shared_ptr<IVideoRenderer>& liveRenderer,
		bool* stateAdjustedOut = nullptr)
	{
		VpvGui::HdrVetoUiCallbacks cb;
		cb.renderer = liveRenderer.get();
		cb.rendererState = dlg.m_rendererState;
		cb.buildPushVideoState = [&dlg, &state, stateAdjustedOut]()
		{
			return Detail::ReconcileHdrInferenceAndTunnel(dlg, state, true, false, stateAdjustedOut);
		};
		cb.buildHdrVetoSdrState = [&dlg]() -> VideoStateComPtr
		{
			if (!dlg.m_builtVideoState)
				return nullptr;
			// Bill's VideoState::VideoState(const VideoState&) leaves m_refCount uninitialized
			// until CComPtr assignment calls AddRef() — never use CComPtr::Attach here.
			VideoStateComPtr sdr = new VideoState(*dlg.m_builtVideoState);
			sdr->eotf = EOTF::SDR;
			if (!dlg.m_captureDeviceVideoState || !dlg.m_captureDeviceVideoState->hdrData)
				sdr->hdrData.reset();
			return sdr;
		};
		cb.cancelLldvRestartTimer = [&dlg]()
		{
			if (dlg.GetSafeHwnd())
				dlg.KillTimer(LLDV_CHANGE_RESTART_TIMER_ID);
			dlg.m_lldvChangeRestartDelaySeconds = -1;
			dlg.m_lldvRestartPending = false;
		};
		cb.requestRendererRestart = [&dlg]()
		{
			dlg.OnCommandRendererRestart();
		};
		cb.showOverlay = [&dlg](const std::vector<ProfileChangeOverlay::Item>& items,
			bool replaceExisting, const char* reason)
		{
			dlg.ShowProfileOverlayItems(items, replaceExisting, reason);
		};
		return cb;
	}

	static VpvGui::ShutdownRendererSources BuildShutdownRendererSources(CVideoProcessorDlg& dlg)
	{
		VpvGui::ShutdownRendererSources sources;
		sources.currentRenderer = [&dlg]()
		{
			return LoadLiveRenderer(dlg);
		};
		sources.failedRetirementRenderer = [&dlg]()
		{
			return dlg.m_failedRendererRetirement;
		};
		return sources;
	}

	static bool DispatchVpCommandOnDialog(CVideoProcessorDlg& dlg, UINT commandId)
	{
		if (!VpvShortcuts::IsVpCommand(commandId))
			return false;
		const auto state = VpvGuiInternal::GetOrCreateState(&dlg);
		if (commandId == ID_COMMAND_DV_COMPARE_CAPTURE)
		{
			const auto liveRenderer = LoadLiveRenderer(dlg);
			const uint32_t gen = dlg.m_rendererGeneration.load(std::memory_order_acquire);
			VpvGui::OnCommandDvCompareCapture(liveRenderer.get(), gen,
				[&dlg](const CString& text, uint32_t g)
				{
					dlg.OnRendererDetailString(text, g);
				});
			return true;
		}
		const auto reportCtx = BuildStateReportContext(dlg);
		VpvGui::DispatchVpCommand(*state, commandId, reportCtx,
			[&dlg, state](const char* reason)
			{
				RefreshProfilesForRuleVariables(dlg, *state, reason);
			});
		return true;
	}

	static void HandleSidecarRpcRequest(CVideoProcessorDlg& dlg, uint64_t requestId)
	{
		const auto state = VpvGuiInternal::FindState(&dlg);
		if (!state)
			return;
		const auto pending = state->sidecarRpcServer.TakePending(requestId);
		if (!pending)
			return;
		const uint16_t op = pending->request.operation;
		if (op != VpvGui::kRpcOpProjectorTest && op != VpvGui::kRpcOpCalibration)
		{
			pending->response = MakeRpcError(op, "Unsupported VP-V sidecar RPC operation.");
			state->sidecarRpcServer.Complete(pending);
			return;
		}
		if (dlg.m_wantToTerminate)
		{
			pending->response = MakeRpcError(op, "VideoProcessor is stopping.");
			state->sidecarRpcServer.Complete(pending);
			return;
		}
		if (pending->request.payload.size() < 2 ||
			ConfigurationRpcProtocol::Read16(pending->request.payload.data()) !=
				ConfigurationRpcProtocol::ConfigurationCompatibilityVersion)
		{
			pending->response = MakeRpcError(op,
				"This Config UI uses an incompatible configuration model. Update VP and Config UI together.");
			state->sidecarRpcServer.Complete(pending);
			return;
		}
		if (op == VpvGui::kRpcOpProjectorTest)
		{
			const auto liveRenderer = LoadLiveRenderer(dlg);
			VpvGui::StartProjectorTest(*state, dlg.GetSafeHwnd(), liveRenderer.get(),
				state->sidecarRpcServer, pending);
			return;
		}
		pending->response = VpvGui::HandleCalibrationRpc(*state, dlg.GetSafeHwnd(),
			[&dlg]() { return LoadLiveRenderer(dlg); },
			pending->request);
		state->sidecarRpcServer.Complete(pending);
	}

	static void OnCardState(CVideoProcessorDlg& dlg, const CaptureDeviceCardState& cardState)
	{
		if (const auto state = VpvGuiInternal::FindState(&dlg))
		{
			const bool depthChanged = state->captureInputBitDepth != cardState.inputBitDepth;
			state->captureInputBitDepth = cardState.inputBitDepth;
			if (depthChanged && !state->dvTunnelOriginalPathway.load(std::memory_order_acquire))
			{
				const bool hdrBefore = state->hdrInferredApplied;
				bool stateAdjusted = false;
				const auto hdrCtx = BuildHdrContext(dlg, *state);
				bool effectiveChanged = false;
				const int eventCode = VpvGui::RefreshNewLldvCandidateEvent(*state, hdrCtx, &effectiveChanged);
				const bool newlyInferred =
					IsNewlyInferredPqEvent(
						static_cast<HdrInferenceEvent>(eventCode), effectiveChanged, state->hdrInference.IsInferredPq()) &&
					VpvGui::HdrModesPermitInference(*state, hdrCtx);
				ReconcileHdrInferenceAndTunnel(dlg, *state, false, newlyInferred, &stateAdjusted);
				if (state->hdrInferredApplied != hdrBefore)
					RefreshProfilesForRuleVariables(dlg, *state, "hdr-inferred");
				else if (stateAdjusted)
				{
					dlg.RefreshUnifiedProfilesForRuleContext("hdr-tunnel-reconcile");
					const auto liveRenderer = LoadLiveRenderer(dlg);
					SyncQueueDelayBudget(dlg, *state, liveRenderer.get());
				}
			}
		}
		DialogTelemetry::RecordRawCardState(cardState);
	}

	static void OnDestroyVideoRenderer(VpvGuiInternal::DialogState& state)
	{
		state.lastSyncedQueueDelayRenderer = nullptr;
		state.lastSyncedQueueDelayBudgetMs = -1;
		state.lastSyncedRuleVarsRenderer = nullptr;
		state.lastSyncedRuleVarsSerialized.clear();
		LookaheadSyncStates().erase(&state);
		VpvGui::NotifyCalibrationRendererGoing(state);
		state.activityToast.DetachRenderer();
	}

	static void PublishLiveVpvConfig(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		const ConfigFile& config,
		const char* reason)
	{
		bool restartRequested = false;
		VpvGui::Delta6PublishHost host;
		host.stagedConfiguration = &config;
		host.liveRenderer = LoadLiveRenderer(dlg);
		host.statsOverlayActive = dlg.m_statsOverlay != nullptr;
		host.statsOverlayRequestedVisible = dlg.m_statsOverlayRequestedVisible;
		host.toggleStatsOverlay = [&dlg]()
		{
			dlg.OnCommandToggleStatsOverlay();
		};
		host.syncUseFrameQueueCheck = [&dlg](bool checked) -> bool
		{
			if (!::IsWindow(dlg.m_rendererVideoFrameUseQeueueCheck.GetSafeHwnd()))
				return false;
			const bool was = dlg.m_rendererVideoFrameUseQeueueCheck.GetCheck() == BST_CHECKED;
			if (was == checked)
				return false;
			dlg.m_rendererVideoFrameUseQeueueCheck.SetCheck(checked ? BST_CHECKED : BST_UNCHECKED);
			return true;
		};
		host.syncQueueAutoResetCheck = [&dlg](bool checked)
		{
			if (::IsWindow(dlg.m_rendererResetAutoCheck.GetSafeHwnd()))
				dlg.m_rendererResetAutoCheck.SetCheck(checked ? BST_CHECKED : BST_UNCHECKED);
		};
		host.requestRendererRestart = [&dlg, &restartRequested]()
		{
			restartRequested = true;
			dlg.OnCommandRendererRestart();
		};
		host.refreshProfiles = [&dlg, &state](const char* refreshReason)
		{
			RefreshProfilesForRuleVariables(dlg, state, refreshReason);
		};
		const bool prevOriginalPath = state.dvTunnelOriginalPathway.load(std::memory_order_acquire);
		VpvGui::PublishDelta6RuntimeSettings(state, host);
		const bool nextOriginalPath = state.dvTunnelOriginalPathway.load(std::memory_order_acquire);
		// F78/F79: keep bounded_invalid_capture_recovery and DeckLink packing synced on live pathway switches.
		if (!prevOriginalPath && nextOriginalPath)
		{
			VpvGui::ResetRendererFailureRetry(state, "switched-to-original");
			state.lastFullscreenIntentBeforeFailure = false;
			if (state.hasBillBoundedRecovery)
				dlg.EnableBoundedInvalidCaptureRecovery(state.billBoundedInvalidCaptureRecovery);
			auto& dlBase = DeckLinkBaselines()[&state];
			if (dlBase.vpvOverrideActive && dlBase.hasPrefs)
			{
				RestartDeckLinkDiscoverer(dlg, dlBase.prefs,
					"Original pathway restored Bill DeckLink capture preferences");
				dlBase.vpvOverrideActive = false;
			}
		}
		else if (prevOriginalPath && !nextOriginalPath)
		{
			std::string rawBoundedRecovery;
			if (!state.watchedConfig.usingSidecar ||
				config.TryGetString("general", "bounded_invalid_capture_recovery", rawBoundedRecovery))
			{
				dlg.EnableBoundedInvalidCaptureRecovery(
					MainConfigSchema::BoundedInvalidCaptureRecoveryEnabled(config));
			}
			if (config.HasSection("decklink"))
			{
				DeckLinkCaptureFormatPreferences vpvPrefs;
				std::string deckLinkErr;
				if (ReadDeckLinkCaptureFormatPreferences(config, vpvPrefs, deckLinkErr))
				{
					std::string rawRgb8, rawRgb10, rawRgb12;
					const bool hasRgb8 = config.TryGetString("decklink", "rgb_8bit_packing", rawRgb8);
					const bool hasRgb10 = config.TryGetString("decklink", "rgb_10bit_packing", rawRgb10);
					const bool hasRgb12 = config.TryGetString("decklink", "rgb_12bit_packing", rawRgb12);
					if (state.watchedConfig.usingSidecar && (hasRgb8 || hasRgb10 || hasRgb12))
					{
						DeckLinkCaptureFormatPreferences effectivePrefs = DeckLinkBaselines()[&state].prefs;
						if (hasRgb8) effectivePrefs.rgb8 = vpvPrefs.rgb8;
						if (hasRgb10) effectivePrefs.rgb10 = vpvPrefs.rgb10;
						if (hasRgb12) effectivePrefs.rgb12 = vpvPrefs.rgb12;
						Detail::RestartDeckLinkDiscoverer(dlg, effectivePrefs,
							"VP-V DeckLink capture preferences applied");
						DeckLinkBaselines()[&state].vpvOverrideActive = true;
					}
				}
			}
		}
		VpvGui::UpdateHdrVetoMeasurement(state, BuildHdrContext(dlg, state));
		bool stateAdjusted = false;
		ReconcileHdrInferenceAndTunnel(dlg, state, false, false, &stateAdjusted);
		if (stateAdjusted)
			dlg.RefreshUnifiedProfilesForRuleContext("hdr-tunnel-reconcile");
		ReloadVpvAccelerators(config, state.vpvAccelerators);
		SyncVpvGlobalShortcuts(dlg, state);
		if (!state.dvTunnelOriginalPathway.load(std::memory_order_acquire))
		{
			SyncRuleVariablesToRenderer(state, host.liveRenderer.get());
		}
		else
		{
			state.lastSyncedRuleVarsRenderer = nullptr;
			state.lastSyncedRuleVarsSerialized.clear();
		}
		SyncQueueDelayBudget(dlg, state, host.liveRenderer.get(), &config);
		VpvGuiInternal::ClearStagedExtensionSettings(state);

		const auto liveRenderer = LoadLiveRenderer(dlg);
		if (!liveRenderer || dlg.m_wantToTerminate)
			return;
		const char* tag = (reason && reason[0]) ? reason : "vpv.cfg";
		const auto snapshot = dlg.m_profileRuntime.GetSnapshot();
		if (!snapshot)
		{
			DebugLog::Log("VP-V live config apply (%s): profile runtime snapshot not ready; renderer update deferred",
				tag);
			return;
		}
		ApplySnapshotToRenderer(dlg, liveRenderer.get(), *snapshot, tag, restartRequested);
	}

	// CB-D-3: a rejected live reload keeps the old settings; the status line (Fallbacks line: Config status, Ctrl+I) shows it
	// until the next accepted load, with one notice per rejection episode.
	static void NoteLiveReloadRejected(CVideoProcessorDlg& dlg, VpvGuiInternal::DialogState& state, const std::string& reason)
	{
		state.liveReload.NoteRejected(reason);
		// The session-wide one-time notice of the Fallbacks machinery is spent here, so only the per-episode notice below speaks.
		state.fallbackNotices.Take(FallbackStatus::Format({ { Vpv::Gui::LiveReloadStatus::kId, std::string() } }));
		HostFallbacks::Registry().Engage(Vpv::Gui::LiveReloadStatus::kId, state.liveReload.Line());
		std::string notice;
		if (state.liveReload.TakeNotice(&notice))
		{
			DebugLog::Log("VP-V live configuration reload notice: %s", notice.c_str());
			const VpvGui::FallbackNoticeHost host = BuildFallbackHost(dlg);
			if (host.profileChangeDisplaySeconds == 0)
			{
				if (host.showDetail)
					host.showDetail(CString(CStringA(("Fallback engaged: " + notice).c_str())), host.rendererGeneration);
			}
			else if (host.showOverlay)
			{
				ProfileChangeOverlay::Item item;
				item.group = "fallback";
				item.label = "Fallback engaged";
				item.value = notice;
				host.showOverlay({ item }, false, "fallback");
			}
		}
		dlg.PublishActiveProfileStatus();
	}

	static void NoteStartupConfigIgnored(CVideoProcessorDlg& dlg, VpvGuiInternal::DialogState& state, const std::string& detail)
	{
		// S3: startup cleaned/ignored keys while vpv.cfg remains in use -> "vpv.cfg: ignored ..."
		// (never "vpv.cfg live reload rejected: ...").
		state.liveReload.NoteStartupIgnored(detail);
		state.fallbackNotices.Take(FallbackStatus::Format({ { Vpv::Gui::LiveReloadStatus::kId, std::string() } }));
		HostFallbacks::Registry().Engage(Vpv::Gui::LiveReloadStatus::kId, state.liveReload.Line());
		std::string notice;
		if (state.liveReload.TakeNotice(&notice))
		{
			DebugLog::Log("VP-V startup configuration notice: %s", notice.c_str());
			const VpvGui::FallbackNoticeHost host = BuildFallbackHost(dlg);
			if (host.profileChangeDisplaySeconds == 0)
			{
				if (host.showDetail)
					host.showDetail(CString(CStringA(notice.c_str())), host.rendererGeneration);
			}
			else if (host.showOverlay)
			{
				ProfileChangeOverlay::Item item;
				item.group = "fallback";
				item.label = "Configuration notice";
				item.value = notice;
				host.showOverlay({ item }, false, "fallback");
			}
		}
		dlg.PublishActiveProfileStatus();
	}

	static void SyncUncopiedHostKeysFallback(CVideoProcessorDlg& dlg,
		const std::string& billPath,
		bool usingSidecar,
		bool refreshFromDisk)
	{
		if (!usingSidecar || billPath.empty())
		{
			HostFallbacks::Registry().Release(kUncopiedHostKeysFallbackId);
			return;
		}
		if (refreshFromDisk)
		{
			ConfigFile hostCfg;
			if (hostCfg.Load(billPath, ConfigFile::ReadPolicy::Fresh))
			{
				ConfigFile unusedOut;
				(void)Vpv::SidecarConfig::LoadEffective(hostCfg, unusedOut);
			}
		}
		// S4 (F107): surface the uncopied-host-keys warning recorded by Vpv::SidecarConfig::LoadEffective
		// on the same on-screen Fallbacks line.
		const std::string warning = Vpv::SidecarConfig::GetLastUncopiedKeyWarning(billPath);
		if (!warning.empty())
			HostFallbacks::Registry().Engage(kUncopiedHostKeysFallbackId, warning);
		else
			HostFallbacks::Registry().Release(kUncopiedHostKeysFallbackId);
		dlg.PublishActiveProfileStatus();
	}

	static void SyncRemoteControlStatusFallback(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		RemoteStatusTracker& remote)
	{
		if (!remote.started)
			return;
		const bool allowLan = state.sidecarRpcServer.AllowLan();
		const uint32_t refused = state.sidecarRpcServer.RefusedPeerCount();
		if (refused == remote.lastRefusedPeers && allowLan == remote.allowLan)
			return;
		remote.lastRefusedPeers = refused;
		remote.allowLan = allowLan;
		std::string text;
		if (remote.invalidAllowLan)
		{
			text = "invalid rpc_sidecar_allow_lan '" + remote.invalidAllowLanRaw +
				"'; listening on this PC only (TCP port " + std::to_string(remote.port) + ")";
		}
		else if (allowLan)
		{
			text = "listening on LAN (private IPv4 peers), TCP port " + std::to_string(remote.port);
		}
		if (refused > 0)
		{
			if (text.empty())
				text = "listening on this PC only (TCP port " + std::to_string(remote.port) + ")";
			text += "; refused " + std::to_string(refused) +
				(refused == 1u ? " non-allowed peer" : " non-allowed peers");
		}
		if (!text.empty())
		{
			HostFallbacks::Registry().Engage(kRemoteControlFallbackId, text);
			dlg.PublishActiveProfileStatus();
		}
	}

	static void NoteLiveReloadAccepted(CVideoProcessorDlg& dlg, VpvGuiInternal::DialogState& state)
	{
		if (!state.liveReload.Engaged())
			return;
		state.liveReload.NoteAccepted();
		HostFallbacks::Registry().Release(Vpv::Gui::LiveReloadStatus::kId);
		dlg.PublishActiveProfileStatus();
	}

	static bool ReloadAndApplyVpvConfig(CVideoProcessorDlg& dlg,
		VpvGuiInternal::DialogState& state,
		const std::string& targetPath,
		bool usingSidecar,
		const char* reason)
	{
		ConfigFile fresh;
		if (!fresh.Load(targetPath, ConfigFile::ReadPolicy::Fresh))
		{
			DebugLog::Log("VP-V live configuration reload failed to read %s", targetPath.c_str());
			NoteLiveReloadRejected(dlg, state, "could not read " + targetPath);
			return false;
		}
		if (!fresh.GetWarnings().empty())
		{
			DebugLog::Log("VP-V live configuration reload rejected (%s): parse warning: %s",
				targetPath.c_str(), fresh.GetWarnings().front().c_str());
			NoteLiveReloadRejected(dlg, state, "parse warning: " + fresh.GetWarnings().front());
			return false;
		}
		if (!usingSidecar)
		{
			ConfigFile effective;
			Vpv::SidecarConfig::LoadEffective(fresh, effective);
			fresh = std::move(effective);
		}
		if (usingSidecar)
		{
			ConfigFile cleaned;
			std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
			const bool valid = Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(fresh, cleaned, issues);
			const std::string formatted = issues.empty()
				? std::string()
				: Vpv::SidecarConfig::FormatRuntimeConfigIssues(issues);
			if (!valid)
			{
				DebugLog::Log("VP-V live configuration reload rejected (%s): %s",
					targetPath.c_str(), formatted.c_str());
				NoteLiveReloadRejected(dlg, state, formatted.empty() ? std::string("invalid configuration") : formatted);
				return false;
			}
			fresh = std::move(cleaned);
			if (!formatted.empty())
			{
				DebugLog::Log("VP-V live configuration reload warning (%s): %s",
					targetPath.c_str(), formatted.c_str());
				const VpvGui::FallbackNoticeHost host = BuildFallbackHost(dlg);
				if (host.showDetail)
					host.showDetail(CString(CStringA(("vpv.cfg warning: " + formatted).c_str())), host.rendererGeneration);
			}
		}
		std::string error;
		if (!VpvGui::StageDelta6RuntimeSettings(state, fresh, error))
		{
			DebugLog::Log("VP-V live configuration reload rejected (%s): %s",
				targetPath.c_str(), error.c_str());
			VpvGuiInternal::ClearStagedExtensionSettings(state);
			NoteLiveReloadRejected(dlg, state, error);
			return false;
		}
		state.lastAcceptedVpvConfig = fresh;
		state.hasLastAcceptedVpvConfig = true;
		state.lastAcceptedUsingSidecar = usingSidecar;
		if (!state.watchedConfig.billPath.empty())
			Vpv::SidecarConfig::StoreAcceptedRuntimeConfig(state.watchedConfig.billPath, fresh, !usingSidecar);
		PublishLiveVpvConfig(dlg, state, fresh, reason);
		NoteLiveReloadAccepted(dlg, state);
		SyncUncopiedHostKeysFallback(dlg, state.watchedConfig.billPath, usingSidecar, true);
		return true;
	}

	static bool ApplyLiveVpvConfigNow(CVideoProcessorDlg& dlg, const char* reason)
	{
		const auto state = VpvGuiInternal::FindState(&dlg);
		if (!state)
			return false;
		const std::string sidecarPath =
			Vpv::SidecarConfig::ResolveVpvConfigPath(state->watchedConfig.billPath);
		uint64_t writeTime = 0;
		uint64_t fileSize = 0;
		bool usingSidecar = false;
		std::string targetPath;
		if (StatFileStamp(sidecarPath, writeTime, fileSize))
		{
			usingSidecar = true;
			targetPath = sidecarPath;
		}
		else if (StatFileStamp(state->watchedConfig.billPath, writeTime, fileSize))
		{
			usingSidecar = false;
			targetPath = state->watchedConfig.billPath;
		}
		else
		{
			return false;
		}
		state->watchedConfig.initialized = true;
		state->watchedConfig.usingSidecar = usingSidecar;
		state->watchedConfig.watchedPath = targetPath;
		state->watchedConfig.writeTime = writeTime;
		state->watchedConfig.fileSize = fileSize;
		return ReloadAndApplyVpvConfig(dlg, *state, targetPath, usingSidecar, reason);
	}

	static void PollWatchedVpvConfig(CVideoProcessorDlg& dlg, VpvGuiInternal::DialogState& state)
	{
		if (!state.watchedConfig.initialized)
			return;
		const std::string sidecarPath =
			Vpv::SidecarConfig::ResolveVpvConfigPath(state.watchedConfig.billPath);
		uint64_t writeTime = 0;
		uint64_t fileSize = 0;
		bool usingSidecar = false;
		std::string targetPath;
		if (StatFileStamp(sidecarPath, writeTime, fileSize))
		{
			usingSidecar = true;
			targetPath = sidecarPath;
		}
		else if (StatFileStamp(state.watchedConfig.billPath, writeTime, fileSize))
		{
			usingSidecar = false;
			targetPath = state.watchedConfig.billPath;
		}
		else
		{
			return;
		}

		if (usingSidecar == state.watchedConfig.usingSidecar &&
			targetPath == state.watchedConfig.watchedPath &&
			writeTime == state.watchedConfig.writeTime &&
			fileSize == state.watchedConfig.fileSize)
		{
			return;
		}

		state.watchedConfig.usingSidecar = usingSidecar;
		state.watchedConfig.watchedPath = targetPath;
		state.watchedConfig.writeTime = writeTime;
		state.watchedConfig.fileSize = fileSize;

		ReloadAndApplyVpvConfig(dlg, state, targetPath, usingSidecar, "watched-config");
	}

	static void OnOneSecondTimer(CVideoProcessorDlg& dlg)
	{
		DialogExtension::OnTimer();
		const auto state = VpvGuiInternal::FindState(&dlg);
		if (!state)
			return;

		const auto liveRenderer = LoadLiveRenderer(dlg);
		const uint32_t currentGen = dlg.m_rendererGeneration.load(std::memory_order_acquire);
		if (state->observedLiveRenderer != nullptr &&
			(state->observedLiveRenderer != liveRenderer.get() ||
			 state->observedRendererGeneration != currentGen))
		{
			OnDestroyVideoRenderer(*state);
		}
		state->observedLiveRenderer = liveRenderer.get();
		state->observedRendererGeneration = currentGen;

		PollWatchedVpvConfig(dlg, *state);
		const bool originalPath = state->dvTunnelOriginalPathway.load(std::memory_order_acquire);
		// F2: wait until the renderer reaches RENDERSTATE_RENDERING before syncing rule vars
		// or applying a snapshot, eliminating the extra startup restart during Initialize().
		const bool rendererReady = liveRenderer &&
			dlg.m_rendererState == RendererState::RENDERSTATE_RENDERING;
		bool ruleVarsSynced = false;
		if (!originalPath && rendererReady)
		{
			ruleVarsSynced = SyncRuleVariablesToRenderer(*state, liveRenderer.get());
		}
		else if (originalPath)
		{
			state->lastSyncedRuleVarsRenderer = nullptr;
			state->lastSyncedRuleVarsSerialized.clear();
		}
		SyncQueueDelayBudget(dlg, *state, liveRenderer.get());
		if (ruleVarsSynced && rendererReady && !dlg.m_wantToTerminate)
		{
			if (const auto snapshot = dlg.m_profileRuntime.GetSnapshot())
				ApplySnapshotToRenderer(dlg, liveRenderer.get(), *snapshot, "vpv-rule-vars-sync", false);
		}

		const ULONGLONG now = GetTickCount64();
		const auto refreshProfiles = [&dlg, state](const char* reason)
		{
			RefreshProfilesForRuleVariables(dlg, *state, reason);
		};
		if (!originalPath)
		{
			VpvGui::PollAmbientSensorOnTimer(*state, refreshProfiles);
			VpvGui::UpdateContentIntent(*state, liveRenderer.get(), dlg.m_rendererState,
				"timer", refreshProfiles);
			VpvGui::UpdateIntentInterpreter(*state, liveRenderer.get(), dlg.m_rendererState);

			const bool hdrInferredBefore = state->hdrInferredApplied;
			bool stateAdjusted = false;
			const auto hdrCtx = BuildHdrContext(dlg, *state);
			const auto hdrCb = BuildHdrCallbacks(dlg, *state, liveRenderer, &stateAdjusted);
			const bool newlyInferred =
				VpvGui::PollHdrInferenceCandidateOnTimer(*state, hdrCtx, hdrCb);
			ReconcileHdrInferenceAndTunnel(dlg, *state, newlyInferred, newlyInferred, &stateAdjusted);
			if (state->hdrInferredApplied != hdrInferredBefore)
				RefreshProfilesForRuleVariables(dlg, *state, "hdr-inferred");
			else if (stateAdjusted)
			{
				dlg.RefreshUnifiedProfilesForRuleContext("hdr-tunnel-reconcile");
				SyncQueueDelayBudget(dlg, *state, liveRenderer.get());
			}
		}
		else
		{
			state->contentStatus = ContentIntentStatus();
			state->contentValue.clear();
			state->intentStatus = IntentStatus();
			if (state->hdrVetoMeasure.load(std::memory_order_acquire) ||
				state->hdrInferredApplied ||
				state->dvTunnelHandoffProbe.load(std::memory_order_acquire))
			{
				VpvGui::UpdateHdrVetoMeasurement(*state, BuildHdrContext(dlg, *state));
				ReconcileHdrInferenceAndTunnel(dlg, *state, false, false);
			}
		}

		VpvGui::StatusPollContext statusCtx;
		statusCtx.renderer = liveRenderer.get();
		statusCtx.liveRenderer = liveRenderer;
		statusCtx.captureState = dlg.m_captureDeviceVideoState.p;
		statusCtx.activeRendererIsDirectShow = dlg.m_activeRendererIsDirectShow;
		statusCtx.refreshRateHz = dlg.m_lastKnownRefreshRate;
		statusCtx.processCpuPercent = dlg.m_processCpuUsage.Valid()
			? dlg.m_processCpuUsage.CurrentPercent() : 0.0;
		statusCtx.rendererGeneration = currentGen;
		statusCtx.profileSnapshot = dlg.m_profileRuntime.GetSnapshot();
		statusCtx.fallbackHost = BuildFallbackHost(dlg);
		VpvGui::PollDialogStatusAndRecordCrashState(*state, statusCtx);
		// F110 (R1 L10 / S7): never fire on Original pathway or normal startup/format changes;
		// trigger both on renderer failure edges AND when the recovery reset counter increments.
		const bool isFailed = dlg.m_rendererState == RendererState::RENDERSTATE_FAILED;
		auto& autoTracker = AutoReportTrackers()[state.get()];
		ObserveRecoveryResetFromCoordinator(dlg, autoTracker);
		const bool directShowRebuildNow = dlg.m_directShowRecoveryRebuildRequested ||
			dlg.m_nextRendererIsRecoveryRecreation;
		if (directShowRebuildNow && !autoTracker.lastDirectShowRecoveryRebuild)
		{
			++autoTracker.observedRecoveryResetCount;
			autoTracker.lastRecoveryReason = "directshow-recovery";
		}
		autoTracker.lastDirectShowRecoveryRebuild = directShowRebuildNow;

		VpvGuiRetry::AutoReportPollInput autoIn;
		autoIn.originalPathway = originalPath;
		autoIn.autoReportEnabled = state->stateReportSettings.autoReport;
		autoIn.rendererGeneration = currentGen;
		autoIn.rendererFailed = isFailed;
		autoIn.recoveryResetCount = autoTracker.observedRecoveryResetCount;
		autoIn.recoveryReason = autoTracker.lastRecoveryReason;
		const VpvGuiRetry::AutoReportPollDecision autoDec =
			VpvGuiRetry::StepAutoReportTick(autoTracker.pollState, autoIn);
		state->lastAutoReportRendererGeneration = autoTracker.pollState.lastRendererGeneration;
		state->lastAutoReportWasFailed = autoTracker.pollState.lastWasFailed;
		if (autoDec.shouldTrigger)
		{
			VpvGui::MaybeAutoReport(*state, autoDec.reason, BuildStateReportContext(dlg));
		}

		// 2A.10 / CT-40: poll sidecar RPC server for refused peer count updates.
		const auto remoteIt = RemoteStatusTrackers().find(state.get());
		if (remoteIt != RemoteStatusTrackers().end())
		{
			SyncRemoteControlStatusFallback(dlg, *state, remoteIt->second);
		}

		const bool currentFullscreenCheck = ::IsWindow(dlg.m_rendererFullscreenCheck.GetSafeHwnd()) &&
			dlg.m_rendererFullscreenCheck.GetCheck() == BST_CHECKED;
		// F5 (M4/M5/S1): VP-V-only renderer-failure auto-retry & fullscreen restore driven
		// through the single pure helper StepRendererFailureRetryTick.
		VpvGuiRetry::RetryDecisionState ds;
		ds.keepFullscreenAndAutoRetry = state->rendererFailureKeepFullscreen;
		ds.fullscreenSuspendedByFailure = state->fullscreenSuspendedByRendererFailure;
		ds.lastFullscreenIntentBeforeFailure = state->lastFullscreenIntentBeforeFailure;
		ds.lastObservedState = state->lastObservedRendererState == RendererState::RENDERSTATE_FAILED
			? VpvGuiRetry::ObservedRendererState::Failed
			: VpvGuiRetry::ObservedRendererState::NonFailed;
		ds.attemptsMade = state->rendererFailureRetryAttempt;
		ds.nextRetryTick = state->rendererFailureNextRetryTick;

		VpvGuiRetry::RetryTickInput tickIn;
		tickIn.originalPathway = originalPath;
		tickIn.currentFullscreenChecked = currentFullscreenCheck;
		tickIn.rendererPresent = liveRenderer != nullptr;
		tickIn.rendererRendering = dlg.m_rendererState == RendererState::RENDERSTATE_RENDERING;
		tickIn.rendererFailed = dlg.m_rendererState == RendererState::RENDERSTATE_FAILED;
		tickIn.wantToTerminate = dlg.m_wantToTerminate;
		tickIn.terminalFailure = dlg.m_queueLaunchContractTerminalFailure;
		tickIn.constructionActive = dlg.m_rendererConstructionActive;
		tickIn.retirementPending = dlg.m_rendererRetirementPending;
		tickIn.failedRetirement = dlg.m_failedRendererRetirement != nullptr;
		tickIn.captureReady = dlg.m_captureDevice != nullptr &&
			dlg.m_captureDeviceState == CaptureDeviceState::CAPTUREDEVICESTATE_CAPTURING &&
			dlg.m_captureDeviceVideoState.p != nullptr && dlg.m_captureDeviceVideoState.p->valid;
		tickIn.nowTick = now;
		tickIn.renderingSinceTick = state->rendererRenderingSinceTick;

		const VpvGuiRetry::RetryTickDecision tickDec =
			VpvGuiRetry::StepRendererFailureRetryTick(ds, tickIn);
		if (tickDec.poll.clearRetryForOriginal)
		{
			VpvGui::ResetRendererFailureRetry(*state, "original-pathway");
			state->lastFullscreenIntentBeforeFailure = false;
			state->rendererRenderingSinceTick = 0;
			state->lastObservedRendererState = dlg.m_rendererState;
		}
		else
		{
			if (tickDec.failureHandled)
			{
				if (tickDec.failure.action == VpvGuiRetry::FailureEventAction::ClearFullscreenManualOnly)
				{
					if (::IsWindow(dlg.m_rendererFullscreenCheck.GetSafeHwnd()))
						dlg.m_rendererFullscreenCheck.SetCheck(BST_UNCHECKED);
				}
				else if (tickDec.failure.action == VpvGuiRetry::FailureEventAction::TerminalStop ||
					tickDec.failure.action == VpvGuiRetry::FailureEventAction::AlreadyScheduled ||
					tickDec.failure.action == VpvGuiRetry::FailureEventAction::RetryCapReachedLogOnce ||
					tickDec.failure.action == VpvGuiRetry::FailureEventAction::ScheduleRetry)
				{
					DebugLog::Log("Renderer failure event: action=%u attempt=%u delay_ms=%u",
						static_cast<unsigned>(tickDec.failure.action),
						tickDec.failure.attemptNumber,
						tickDec.failure.delayMs);
				}
			}
			state->lastFullscreenIntentBeforeFailure = ds.lastFullscreenIntentBeforeFailure;
			state->fullscreenSuspendedByRendererFailure = ds.fullscreenSuspendedByFailure;
			state->rendererFailureRetryAttempt = ds.attemptsMade;
			state->rendererFailureNextRetryTick = ds.nextRetryTick;
			state->rendererRenderingSinceTick = tickDec.poll.nextRenderingSinceTick;
			if (tickDec.poll.clearRetryForSustainedRendering)
				VpvGui::ResetRendererFailureRetry(*state, "renderer-rendering-sustained");
			state->lastObservedRendererState = tickDec.poll.resetObservedStateToUnknown
				? RendererState::RENDERSTATE_UNKNOWN
				: dlg.m_rendererState;
			if (tickDec.poll.triggerRestart)
			{
				DebugLog::Log(
					"Renderer failure automatic retry: attempt=%u fullscreen_intent=%d "
					"fullscreen_suspended=%d fullscreen_restored=%d",
					tickDec.poll.attemptNumber,
					tickIn.currentFullscreenChecked ? 1 : 0,
					state->fullscreenSuspendedByRendererFailure ? 1 : 0,
					tickDec.poll.restoreFullscreenCheck ? 1 : 0);
				if (tickDec.poll.restoreFullscreenCheck &&
					::IsWindow(dlg.m_rendererFullscreenCheck.GetSafeHwnd()))
				{
					dlg.m_rendererFullscreenCheck.SetCheck(BST_CHECKED);
				}
				dlg.OnCommandRendererRestart();
			}
		}

		if (dlg.m_wantToTerminate)
		{
			VpvGui::ShutdownBlockersContext shutdownCtx;
			shutdownCtx.wantToTerminate = dlg.m_wantToTerminate;
			shutdownCtx.rendererRetirementPending = dlg.m_rendererRetirementPending;
			shutdownCtx.hasFailedRendererRetirement = dlg.m_failedRendererRetirement != nullptr;
			shutdownCtx.shutdownRendererRetirementBlocked = dlg.m_shutdownRendererRetirementBlocked;
			shutdownCtx.rendererConstructionActive = dlg.m_rendererConstructionActive;
			shutdownCtx.captureStopInProgress =
				dlg.m_captureDeviceState == CaptureDeviceState::CAPTUREDEVICESTATE_STOPPING;
			shutdownCtx.captureDeviceState = dlg.m_captureDeviceState;
			shutdownCtx.hasRenderer = liveRenderer != nullptr;
			shutdownCtx.hasCaptureDevice = dlg.m_captureDevice != nullptr;
			shutdownCtx.rendererState = dlg.m_rendererState;
			shutdownCtx.retiringRendererName = dlg.m_retiringRendererName;
			shutdownCtx.rendererSources = BuildShutdownRendererSources(dlg);
			VpvGui::PollShutdownDeadline(*state, now, shutdownCtx);
		}
	}

	static void OnWindowDestroy(HWND hwnd, CVideoProcessorDlg& dlg)
	{
		Vpv::Diagnostics::GlobalLogSizeGuard().SetEnabled(false);
		DialogShortcuts::StopObserverForDialog();
		if (const auto state = VpvGuiInternal::FindState(&dlg))
		{
			if (state->vpvTimerActive && hwnd)
				::KillTimer(hwnd, kVpvOneSecondTimerId);
			state->vpvTimerActive = false;
			UninstallThreadShortcutHook(state.get());
			VpvGui::ShutdownRendererSources sources;
			bool haveSources = false;
			try
			{
				sources = BuildShutdownRendererSources(dlg);
				haveSources = true;
			}
			catch (...) {}
			// F185: arm forced-exit deadline on destroy as well (covers _FatalError without renderer
			// and VideoProcessorApp shutdown routes that skip OnClose), on BOTH VP-V and Original.
			if (!state->closeSafetyRan.exchange(true, std::memory_order_acq_rel))
			{
				try
				{
					VpvGui::ArmShutdownDeadline(*state, "on-destroy", sources);
				}
				catch (...) {}
			}
			if (!Vpv::RunningPathway::Original() && !state->closeTeardownRan.exchange(true, std::memory_order_acq_rel))
			{
				try
				{
					if (haveSources)
						VpvGui::RestoreLedForExit(*state, "on-destroy", true, sources);
				}
				catch (...) {}
				try
				{
					VpvGui::CancelProjectorTestForExit(*state,
						ShutdownDeadline::ProjectorTestCancelTimeoutMs, "on-destroy");
				}
				catch (...) {}
			}
			state->sidecarRpcServer.Stop();
			state->ambientSensor.Stop();
			VpvGui::ShutdownCalibrationController(*state);
			state->reportRun.WaitForExit(
				GetTickCount64() + ShutdownDeadline::WorkerQuiesceTimeoutMs,
				ShutdownDeadline::WorkerQuiesceTimeoutMs);
			state->activityToast.Shutdown();
		}
		else
		{
			UninstallThreadShortcutHook(nullptr);
		}
	}

	// B9: run after Bill's WM_DESTROY handler finishes (and idempotently on WM_NCDESTROY)
	// so EvaluateDialogModalExit -> WaitForShutdownWorkers -> ShutdownAttachedPlugins
	// executes live during dialog teardown with zero Bill file edits.
	static void OnWindowPostDestroy(CVideoProcessorDlg& dlg)
	{
		const auto state = VpvGuiInternal::FindState(&dlg);
		if (!state)
			return;
		if (!state->closeWorkersRan.exchange(true, std::memory_order_acq_rel))
		{
			VpvGui::ShutdownRendererSources sources;
			try
			{
				sources = BuildShutdownRendererSources(dlg);
			}
			catch (...) {}

			auto waitThreadHandleBounded = [](std::thread& t, ULONGLONG deadline) -> bool
			{
				if (!t.joinable())
					return true;
				HANDLE h = static_cast<HANDLE>(t.native_handle());
				if (!h)
					return true;
				for (;;)
				{
					const ULONGLONG now = GetTickCount64();
					const DWORD remaining = now >= deadline
						? 0
						: static_cast<DWORD>(deadline - now);
					const DWORD waitResult = ::MsgWaitForMultipleObjectsEx(
						1, &h, remaining, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE);
					if (waitResult == WAIT_OBJECT_0)
					{
						t.join();
						return true;
					}
					if (waitResult != WAIT_OBJECT_0 + 1)
						return false;
					MSG message;
					::PeekMessage(&message, nullptr, WM_NULL, WM_NULL, PM_NOREMOVE);
				}
			};

			VpvGui::ShutdownWorkersContext workersCtx;
			workersCtx.requestRetirementClose = [&dlg]()
			{
				dlg.m_rendererRetirementService.RequestClose();
			};
			workersCtx.retirementThreadHandle =
				dlg.m_rendererRetirementService.NativeThreadHandle();
			// Bill's RendererResetCoordinator keeps m_worker private (no NativeThreadHandle());
			// Close() signals stop here and ~CVideoProcessorDlg() joins it after capture release.
			workersCtx.closeResetCoordinator = [&dlg]()
			{
				if (dlg.m_rendererResetCoordinator)
					dlg.m_rendererResetCoordinator->Close();
			};
			workersCtx.livenessWatchdogStopEvent = dlg.m_livenessWatchdogStopEvent;
			workersCtx.waitLivenessWatchdog = [&dlg, waitThreadHandleBounded](ULONGLONG deadline) -> bool
			{
				return waitThreadHandleBounded(dlg.m_livenessWatchdogThread, deadline);
			};
			workersCtx.unifiedActionCancelEvent = dlg.m_unifiedActionCancelEvent;
			workersCtx.cancelUnifiedActions = [&dlg]()
			{
				dlg.m_unifiedActionCoalescer.CancelAll();
			};
			workersCtx.waitUnifiedActions = [&dlg, waitThreadHandleBounded](ULONGLONG deadline) -> bool
			{
				bool allDone = true;
				for (std::thread& worker : dlg.m_unifiedActionWorkers)
				{
					if (!waitThreadHandleBounded(worker, deadline))
						allDone = false;
				}
				return allDone;
			};
			try
			{
				(void)AppBootstrap::EvaluateDialogModalExit(
					dlg, IDOK, false, workersCtx, sources);
			}
			catch (...) {}
		}
		// S4 (F185): cancel forced-exit watchdog last, after calibration & worker quiesce.
		VpvGui::CancelShutdownWatchdog(*state);
	}

	static void OnWindowNcDestroy(HWND hwnd, CVideoProcessorDlg& dlg)
	{
		OnWindowDestroy(hwnd, dlg);
		OnWindowPostDestroy(dlg);
		if (const auto state = VpvGuiInternal::FindState(&dlg))
		{
			LookaheadSyncStates().erase(state.get());
			DeckLinkBaselines().erase(state.get());
			AutoReportTrackers().erase(state.get());
			RemoteStatusTrackers().erase(state.get());
			HostFallbacks::Registry().Release(kUncopiedHostKeysFallbackId);
			HostFallbacks::Registry().Release(kRemoteControlFallbackId);
			state->subclassedHwnd = nullptr;
		}
		VpvGuiInternal::EraseState(&dlg);
	}

	// 2A.10: app-defined WM_SYSCOMMAND ID strictly < 0xF000 (after Bill's 0x1F00 at VideoProcessorDlg.cpp:92).
	static constexpr UINT kSaveProblemReportSysCommand = 0x1F10;

	static LRESULT CALLBACK SubclassProc(
		HWND hwnd,
		UINT message,
		WPARAM wParam,
		LPARAM lParam,
		UINT_PTR uIdSubclass,
		DWORD_PTR dwRefData)
	{
		auto* dlg = reinterpret_cast<CVideoProcessorDlg*>(dwRefData);
		if (!dlg)
		{
			if (message == WM_NCDESTROY)
				::RemoveWindowSubclass(hwnd, &Detail::SubclassProc, uIdSubclass);
			return ::DefSubclassProc(hwnd, message, wParam, lParam);
		}

		switch (message)
		{
		case WM_COMMAND:
		{
			const UINT cmd = LOWORD(wParam);
			// F62 (Owner 2026-12-24): Original mode is Bill's; only route Cancel/Escape through
			// close on the VP-V pathway. Session-end, crash reports, and forced exit remain on both.
			if (!Vpv::RunningPathway::Original() &&
				ApplicationShutdownPolicy::RoutesCancelThroughClose(cmd))
			{
				VpvGui::HandleDialogCancel([hwnd]()
				{
					if (hwnd && ::IsWindow(hwnd))
						::PostMessageW(hwnd, WM_CLOSE, 0, 0);
				});
				return 0;
			}
			if (VpvShortcuts::IsVpCommand(cmd))
			{
				DispatchVpCommandOnDialog(*dlg, cmd);
				return 0;
			}
			break;
		}
		case WM_MESSAGE_RENDERER_RESET_REQUEST:
		{
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				auto& tracker = AutoReportTrackers()[state.get()];
				ObserveRecoveryResetFromCoordinator(*dlg, tracker);
			}
			break;
		}
		case WM_MESSAGE_CONFIGURATION_RPC_REQUEST:
		{
			const LRESULT res = ::DefSubclassProc(hwnd, message, wParam, lParam);
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				PollWatchedVpvConfig(*dlg, *state);
				SyncVpvGlobalShortcuts(*dlg, *state);
			}
			return res;
		}
		case VpvGui::kWmSidecarRpcRequest:
			HandleSidecarRpcRequest(*dlg, static_cast<uint64_t>(wParam));
			return 0;
		case VpvGui::kWmProjectorTestDone:
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				const auto liveRenderer = LoadLiveRenderer(*dlg);
				return VpvGui::HandleProjectorTestDoneMessage(*state, liveRenderer.get(),
					dlg->m_wantToTerminate, state->sidecarRpcServer,
					static_cast<uint32_t>(wParam));
			}
			return 0;
		case VpvGui::kWmCalibrationApplied:
			return VpvGui::HandleCalibrationAppliedMessage(
				[dlg]() {
					const bool billApplied = dlg->ApplySavedConfiguration();
					const bool vpvApplied = Detail::ApplyLiveVpvConfigNow(*dlg, "calibration-applied");
					if (const auto liveRenderer = Detail::LoadLiveRenderer(*dlg))
						liveRenderer->RequestCalibrationLutReload();
					if (const auto state = VpvGuiInternal::FindState(dlg))
						Detail::SyncVpvGlobalShortcuts(*dlg, *state);
					return billApplied || vpvApplied;
				});
		case VpvGui::kWmStateReportDone:
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				return VpvGui::HandleStateReportDoneMessage(*state, lParam,
					BuildFallbackHost(*dlg));
			}
			return 0;
		case VpvGui::kWmHdrInferencePicture:
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				const bool hdrBefore = state->hdrInferredApplied;
				bool stateAdjusted = false;
				const auto liveRenderer = LoadLiveRenderer(*dlg);
				const LRESULT res = VpvGui::HandleHdrInferencePictureMessage(*state, wParam,
					BuildHdrContext(*dlg, *state),
					BuildHdrCallbacks(*dlg, *state, liveRenderer, &stateAdjusted));
				if (state->hdrInferredApplied != hdrBefore)
					RefreshProfilesForRuleVariables(*dlg, *state, "hdr-inferred");
				else if (stateAdjusted)
				{
					dlg->RefreshUnifiedProfilesForRuleContext("hdr-tunnel-reconcile");
					SyncQueueDelayBudget(*dlg, *state, liveRenderer.get());
				}
				return res;
			}
			return 0;
		case VpvGui::kWmDvTunnelHandoff:
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				const bool hdrBefore = state->hdrInferredApplied;
				bool stateAdjusted = false;
				const auto liveRenderer = LoadLiveRenderer(*dlg);
				const LRESULT res = VpvGui::HandleDvTunnelHandoffMessage(*state, wParam,
					BuildHdrContext(*dlg, *state),
					BuildHdrCallbacks(*dlg, *state, liveRenderer, &stateAdjusted));
				if (state->hdrInferredApplied != hdrBefore)
					RefreshProfilesForRuleVariables(*dlg, *state, "hdr-inferred");
				else if (stateAdjusted)
				{
					dlg->RefreshUnifiedProfilesForRuleContext("hdr-tunnel-reconcile");
					SyncQueueDelayBudget(*dlg, *state, liveRenderer.get());
				}
				return res;
			}
			return 0;
		case WM_QUERYENDSESSION:
			if (const auto state = VpvGuiInternal::FindState(dlg))
				return VpvGui::HandleQueryEndSession(*state);
			break;
		case WM_ENDSESSION:
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				VpvGui::HandleEndSession(*state, wParam != 0 ? TRUE : FALSE,
					BuildShutdownRendererSources(*dlg));
				return 0;
			}
			break;
		case WM_TIMER:
			if (wParam == kVpvOneSecondTimerId)
			{
				OnOneSecondTimer(*dlg);
				return 0;
			}
			if (wParam == TIMER_ID_1SECOND)
			{
				if (const auto state = VpvGuiInternal::FindState(dlg))
					SuppressBillLldvConfirmationIfNeeded(*dlg, *state);
				break;
			}
			if (wParam == CONFIGURATION_LIVE_APPLY_TIMER_ID)
			{
				const LRESULT res = ::DefSubclassProc(hwnd, message, wParam, lParam);
				if (const auto state = VpvGuiInternal::FindState(dlg))
				{
					PollWatchedVpvConfig(*dlg, *state);
					SyncVpvGlobalShortcuts(*dlg, *state);
				}
				return res;
			}
			break;
		case WM_SYSCOMMAND:
			if ((wParam & 0xFFF0) == kSaveProblemReportSysCommand)
			{
				if (const auto state = VpvGuiInternal::FindState(dlg))
				{
					const VpvGui::StateReportContext ctx = BuildStateReportContext(*dlg);
					VpvGui::SaveStateReport(*state, "menu", ctx);
				}
				return 0;
			}
			break;
		case WM_MESSAGE_CAPTURE_DEVICE_VIDEO_STATE_CHANGE:
		{
			if (const auto state = VpvGuiInternal::FindState(dlg))
				SuppressBillLldvConfirmationIfNeeded(*dlg, *state);
			const LRESULT result = ::DefSubclassProc(hwnd, message, wParam, lParam);
			if (const auto state = VpvGuiInternal::FindState(dlg))
			{
				const bool hdrBefore = state->hdrInferredApplied;
				bool stateAdjusted = false;
				const auto hdrCtx = BuildHdrContext(*dlg, *state);
				bool effectiveChanged = false;
				const int eventCode = VpvGui::RefreshNewLldvCandidateEvent(*state, hdrCtx, &effectiveChanged);
				const bool newlyInferred =
					IsNewlyInferredPqEvent(
						static_cast<HdrInferenceEvent>(eventCode), effectiveChanged, state->hdrInference.IsInferredPq()) &&
					VpvGui::HdrModesPermitInference(*state, hdrCtx);
				ReconcileHdrInferenceAndTunnel(*dlg, *state, false, newlyInferred, &stateAdjusted);
				if (state->hdrInferredApplied != hdrBefore)
					RefreshProfilesForRuleVariables(*dlg, *state, "hdr-inferred");
				else if (stateAdjusted)
				{
					dlg->RefreshUnifiedProfilesForRuleContext("hdr-tunnel-reconcile");
					const auto liveRenderer = LoadLiveRenderer(*dlg);
					SyncQueueDelayBudget(*dlg, *state, liveRenderer.get());
				}
			}
			return result;
		}
		case WM_MESSAGE_CAPTURE_DEVICE_CARD_STATE_CHANGE:
		{
			// AddRef BEFORE DefSubclassProc because Bill's handler takes ownership via
			// CComPtr::Attach and releases the posted reference before returning.
			CaptureDeviceCardStateComPtr retained(
				reinterpret_cast<CaptureDeviceCardState*>(wParam));
			const LRESULT result = ::DefSubclassProc(hwnd, message, wParam, lParam);
			if (retained)
				OnCardState(*dlg, *retained);
			return result;
		}
		case WM_DESTROY:
		{
			OnWindowDestroy(hwnd, *dlg);
			const LRESULT destroyResult = ::DefSubclassProc(hwnd, message, wParam, lParam);
			OnWindowPostDestroy(*dlg);
			return destroyResult;
		}
		case WM_NCDESTROY:
			// COR-05 mandatory safety cleanup: always remove subclass before teardown completes.
			::RemoveWindowSubclass(hwnd, &Detail::SubclassProc, uIdSubclass);
			OnWindowNcDestroy(hwnd, *dlg);
			return ::DefSubclassProc(hwnd, message, wParam, lParam);
		default:
			break;
		}
		return ::DefSubclassProc(hwnd, message, wParam, lParam);
	}
};

void VpvGuiHost::OnInitDialog(CVideoProcessorDlg& dlg)
{
	const auto state = VpvGuiInternal::GetOrCreateState(&dlg);
	state->activityToast.SetRendererProvider([&dlg]()
	{
		return Detail::LoadLiveRenderer(dlg);
	});

	ConfigFile startupConfig;
	std::string billPath;
	std::string effectivePath;
	bool usingSidecar = false;
	const bool startupConfigLoaded = VpvGui::LoadEffectiveVpvConfig(
		startupConfig, &billPath, &effectivePath, &usingSidecar);
	state->watchedConfig.initialized = true;
	state->watchedConfig.billPath = billPath;
	state->watchedConfig.watchedPath = effectivePath;
	state->watchedConfig.usingSidecar = usingSidecar;
	StatFileStamp(effectivePath, state->watchedConfig.writeTime, state->watchedConfig.fileSize);
	std::string startupIssueText;
	if (startupConfigLoaded && usingSidecar)
	{
		// MUST-FIX #2: at startup, drop individual bad keys while keeping the rest of vpv.cfg active,
		// store the cleaned config as last-accepted, and surface every dropped/unknown key on screen.
		ConfigFile cleanedStartup;
		std::vector<Vpv::Schema::RuntimeConfigIssue> startupIssues;
		const bool valid = Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(
			startupConfig, cleanedStartup, startupIssues);
		startupConfig = std::move(cleanedStartup);
		if (!startupIssues.empty())
		{
			startupIssueText = Vpv::SidecarConfig::FormatRuntimeConfigIssues(startupIssues);
			DebugLog::Log(valid ? "vpv.cfg startup warning (%s): %s" : "vpv.cfg startup cleaned invalid entries (%s): %s",
				effectivePath.c_str(), startupIssueText.c_str());
		}
	}
	if (startupConfigLoaded)
	{
		state->lastAcceptedVpvConfig = startupConfig;
		state->hasLastAcceptedVpvConfig = true;
		state->lastAcceptedUsingSidecar = usingSidecar;
		if (!billPath.empty())
			Vpv::SidecarConfig::StoreAcceptedRuntimeConfig(billPath, startupConfig, !usingSidecar);
	}
	state->startupHideUi = dlg.m_hideUI;
	state->startupHideUiLatched = true;

	const auto liveRenderer = Detail::LoadLiveRenderer(dlg);
	state->observedLiveRenderer = liveRenderer.get();
	state->observedRendererGeneration = dlg.m_rendererGeneration.load(std::memory_order_acquire);
	state->lastAutoReportRendererGeneration = state->observedRendererGeneration;

	// F78/F79: capture Bill's VideoProcessor.cfg baseline BEFORE VP-V applies startup settings.
	state->hasBillDialogDefaults = true;
	state->billStatsOverlayRequested = dlg.m_statsOverlayRequestedVisible;
	state->billUseFrameQueue = ::IsWindow(dlg.m_rendererVideoFrameUseQeueueCheck.GetSafeHwnd()) &&
		dlg.m_rendererVideoFrameUseQeueueCheck.GetCheck() == BST_CHECKED;
	state->billQueueAutoReset = ::IsWindow(dlg.m_rendererResetAutoCheck.GetSafeHwnd()) &&
		dlg.m_rendererResetAutoCheck.GetCheck() == BST_CHECKED;
	{
		auto& dlBase = DeckLinkBaselines()[state.get()];
		dlBase.hasPrefs = false;
		dlBase.vpvOverrideActive = false;
		if (!billPath.empty())
		{
			ConfigFile baseCfg;
			std::string baseErr;
			if (baseCfg.Load(billPath, ConfigFile::ReadPolicy::Fresh))
			{
				state->billBoundedInvalidCaptureRecovery =
					MainConfigSchema::BoundedInvalidCaptureRecoveryEnabled(baseCfg);
				state->hasBillBoundedRecovery = true;
				(void)ReadDeckLinkCaptureFormatPreferences(baseCfg, dlBase.prefs, baseErr);
				dlBase.hasPrefs = true;
			}
		}
	}

	HdrInferenceChoice::Resolved hc = HdrInferenceChoice::FromConfig(startupConfig);
	if (!startupConfigLoaded && usingSidecar)
	{
		// F6 (Owner 2026-12-24): corrupt/unreadable vpv.cfg at startup STAYS IN VP-V with
		// VP-V defaults (never drops silently to Original) and names the exact bad line.
		std::string exactErr;
		if (!billPath.empty())
		{
			ConfigFile billCfg;
			if (billCfg.Load(billPath, ConfigFile::ReadPolicy::Fresh))
			{
				ConfigFile unusedOut;
				(void)Vpv::SidecarConfig::LoadEffective(billCfg, unusedOut, nullptr, &exactErr);
			}
		}
		if (exactErr.empty())
			exactErr = "vpv.cfg load/parse failed at '" + effectivePath + "'";
		DebugLog::Log(
			"vpv.cfg: OnInitDialog rejected corrupt sidecar '%s'; staying in VP-V with defaults: %s",
			effectivePath.c_str(), exactErr.c_str());
		Vpv::RunningPathway::Store(false);
		hc.originalPathway = false;
		hc.effective = HdrInferenceChoice::Mode::Vp;
		Detail::NoteLiveReloadRejected(dlg, *state, exactErr + " (staying in VP-V with defaults)");
	}
	else if (!startupIssueText.empty())
	{
		Detail::NoteStartupConfigIgnored(dlg, *state, startupIssueText);
	}
	if (startupConfigLoaded && usingSidecar)
	{
		Detail::SyncUncopiedHostKeysFallback(dlg, billPath, usingSidecar, false);
	}

	VpvGui::LoadStartupDialogSettings(*state, startupConfig,
		dlg.m_statsOverlayRequestedVisible, liveRenderer);
	// F79 (Owner 2026-12-24): Original mode is Bill's; do not start VP-V stats overlay timer on Original.
	if (!hc.originalPathway && dlg.m_statsOverlayRequestedVisible)
	{
		dlg.SetTimer(ASPECT_OSD_TIMER_ID, 150, nullptr);
		dlg.ApplyStatsOverlayForActiveRenderer();
	}
	if (HMENU sysMenu = ::GetSystemMenu(dlg.GetSafeHwnd(), FALSE))
	{
		::AppendMenuW(sysMenu, MF_STRING, Detail::kSaveProblemReportSysCommand, L"Save problem report");
	}
	if (startupConfigLoaded)
	{
		// F78: On Original pathway, always use Bill's VideoProcessor.cfg value.
		// On VP-V pathway, only override Bill's value when vpv.cfg explicitly sets the key.
		if (!hc.originalPathway)
		{
			std::string rawBoundedRecovery;
			if (!usingSidecar ||
				startupConfig.TryGetString("general", "bounded_invalid_capture_recovery", rawBoundedRecovery))
			{
				dlg.EnableBoundedInvalidCaptureRecovery(
					MainConfigSchema::BoundedInvalidCaptureRecoveryEnabled(startupConfig));
			}
		}
		else if (state->hasBillBoundedRecovery)
		{
			dlg.EnableBoundedInvalidCaptureRecovery(state->billBoundedInvalidCaptureRecovery);
		}
		// F79 (Owner 2026-12-24): do not override Bill's queue checkboxes or DeckLink packing on Original.
		if (!hc.originalPathway)
		{
			std::string rawUseQueue;
			if ((!usingSidecar ||
				 startupConfig.TryGetString("general", "use_frame_queue", rawUseQueue) ||
				 startupConfig.TryGetString("command_line", "use_frame_queue", rawUseQueue)) &&
				::IsWindow(dlg.m_rendererVideoFrameUseQeueueCheck.GetSafeHwnd()))
			{
				dlg.m_rendererVideoFrameUseQeueueCheck.SetCheck(
					state->useFrameQueueConfigured ? BST_CHECKED : BST_UNCHECKED);
			}
			std::string rawAutoReset;
			if ((!usingSidecar ||
				 startupConfig.TryGetString("general", "queue_auto_reset", rawAutoReset) ||
				 startupConfig.TryGetString("command_line", "queue_auto_reset", rawAutoReset)) &&
				::IsWindow(dlg.m_rendererResetAutoCheck.GetSafeHwnd()))
			{
				dlg.m_rendererResetAutoCheck.SetCheck(
					state->queueAutoResetConfigured ? BST_CHECKED : BST_UNCHECKED);
			}
			if (startupConfig.HasSection("decklink"))
			{
				DeckLinkCaptureFormatPreferences vpvDeckLinkPrefs;
				const char* ycbcr12Name = "v210";
				std::string deckLinkErr;
				std::string rawYcbcr12;
				bool ycbcr12Ok = true;
				if (startupConfig.TryGetString("decklink", "ycbcr_12bit_capture", rawYcbcr12))
				{
					const std::string normYcc = ConfigFile::NormalizeName(rawYcbcr12);
					if (normYcc == "auto" || normYcc == "v210")
						ycbcr12Name = "v210";
					else if (normYcc == "rgb12")
						ycbcr12Name = "rgb12";
					else if (normYcc == "off")
						ycbcr12Name = "off";
					else
					{
						ycbcr12Ok = false;
						deckLinkErr = "Invalid [decklink] ycbcr_12bit_capture='" + rawYcbcr12 + "'";
					}
				}
				if (ycbcr12Ok && ReadDeckLinkCaptureFormatPreferences(startupConfig, vpvDeckLinkPrefs, deckLinkErr))
				{
					std::string rawRgb8, rawRgb10, rawRgb12;
					const bool hasRgb8 = startupConfig.TryGetString("decklink", "rgb_8bit_packing", rawRgb8);
					const bool hasRgb10 = startupConfig.TryGetString("decklink", "rgb_10bit_packing", rawRgb10);
					const bool hasRgb12 = startupConfig.TryGetString("decklink", "rgb_12bit_packing", rawRgb12);
					// F78/F79: override VideoProcessor.cfg only on VP-V and only when explicitly set in vpv.cfg.
					if (usingSidecar && (hasRgb8 || hasRgb10 || hasRgb12))
					{
						DeckLinkCaptureFormatPreferences effectivePrefs = DeckLinkBaselines()[state.get()].prefs;
						if (hasRgb8) effectivePrefs.rgb8 = vpvDeckLinkPrefs.rgb8;
						if (hasRgb10) effectivePrefs.rgb10 = vpvDeckLinkPrefs.rgb10;
						if (hasRgb12) effectivePrefs.rgb12 = vpvDeckLinkPrefs.rgb12;
						Detail::RestartDeckLinkDiscoverer(dlg, effectivePrefs,
							"VP-V DeckLink capture preferences applied");
						DeckLinkBaselines()[state.get()].vpvOverrideActive = true;
						DebugLog::Log("VP-V DeckLink 12-bit YCbCr preference: ycbcr12=%s", ycbcr12Name);
					}
					else
					{
						DebugLog::Log(
							"VP-V DeckLink 12-bit YCbCr preference applied: ycbcr12=%s",
							ycbcr12Name);
					}
				}
				else if (!deckLinkErr.empty())
				{
					DebugLog::Log("DeckLink capture packing preferences retained defaults: %s", deckLinkErr.c_str());
				}
			}
		}
	}
	VpvGui::ApplyNewLldvHeuristicChoice(*state,
		hc.effective == HdrInferenceChoice::Mode::Original,
		hc.originalPathway, hc.problem,
		HdrInferenceChoice::StartupLine(true, hc),
		HdrInferenceChoice::StartupLine(false, hc), false, liveRenderer);
	Detail::ReloadVpvAccelerators(startupConfig, state->vpvAccelerators);
	Detail::SyncVpvGlobalShortcuts(dlg, *state);
	if (!state->dvTunnelOriginalPathway.load(std::memory_order_acquire))
	{
		if (Detail::SyncRuleVariablesToRenderer(*state, liveRenderer.get()))
		{
			if (const auto snapshot = dlg.m_profileRuntime.GetSnapshot())
				Detail::ApplySnapshotToRenderer(dlg, liveRenderer.get(), *snapshot, "vpv-init-rule-vars", false);
		}
	}
	Detail::SyncQueueDelayBudget(dlg, *state, liveRenderer.get(),
		startupConfigLoaded ? &startupConfig : nullptr);

	const HWND hwnd = dlg.GetSafeHwnd();
	if (hwnd)
	{
		if (::SetWindowSubclass(hwnd, &Detail::SubclassProc, kVpvSubclassId,
			reinterpret_cast<DWORD_PTR>(&dlg)))
		{
			state->subclassedHwnd = hwnd;
		}
		else
		{
			DebugLog::Log("VP-V dialog subclass install failed: hwnd=%p", hwnd);
		}
		if (::SetTimer(hwnd, kVpvOneSecondTimerId, 1000, nullptr) != 0)
		{
			state->vpvTimerActive = true;
		}
		else
		{
			DebugLog::Log("VP-V 1-second timer install failed: error=%lu", ::GetLastError());
		}
		InstallThreadShortcutHook(hwnd, dlg, *state);

		const uint16_t billPort = dlg.m_configurationRpcServer.BoundTcpPort()
			? dlg.m_configurationRpcServer.BoundTcpPort()
			: ConfigurationRpcServer::Port;
		const uint16_t sidecarPort = VpvSidecarRpc::SidecarPortFor(billPort);
		std::string rpcError;
		// [vpv] rpc_sidecar_allow_lan (default off), read as the start-up configuration has it; an unreadable
		// value keeps the loopback-only default and says so.
		bool allowLan = VpvSidecarRpc::kAllowLanDefault;
		bool invalidAllowLan = false;
		std::string allowLanRaw;
		if (startupConfigLoaded &&
			startupConfig.TryGetString(VpvSidecarRpc::kAllowLanSection, VpvSidecarRpc::kAllowLanKey, allowLanRaw) &&
			!startupConfig.TryGetBool(VpvSidecarRpc::kAllowLanSection, VpvSidecarRpc::kAllowLanKey, allowLan))
		{
			allowLan = VpvSidecarRpc::kAllowLanDefault;
			invalidAllowLan = true;
			DebugLog::Log("VP-V sidecar RPC: unsupported value for vpv.rpc_sidecar_allow_lan: %s; this PC only",
				allowLanRaw.c_str());
		}
		auto& remoteTracker = RemoteStatusTrackers()[state.get()];
		remoteTracker = RemoteStatusTracker{};
		remoteTracker.invalidAllowLan = invalidAllowLan;
		remoteTracker.invalidAllowLanRaw = allowLanRaw;
		if (state->sidecarRpcServer.Start(hwnd, VpvGui::kWmSidecarRpcRequest, sidecarPort, rpcError, allowLan))
		{
			const uint16_t boundPort = state->sidecarRpcServer.BoundTcpPort();
			const bool activeAllowLan = state->sidecarRpcServer.AllowLan();
			remoteTracker.started = true;
			remoteTracker.allowLan = activeAllowLan;
			remoteTracker.port = boundPort;
			remoteTracker.lastRefusedPeers = state->sidecarRpcServer.RefusedPeerCount();
			DebugLog::Log("VP-V sidecar RPC listening on %s, TCP port %u",
				activeAllowLan ? "private IPv4 peers (rpc_sidecar_allow_lan on)" : "this PC only (loopback)",
				static_cast<unsigned>(boundPort));
			// 2A.10 / CT-40: surface non-default remote control state visibly in UI/status text.
			if (invalidAllowLan)
			{
				HostFallbacks::Registry().Engage(kRemoteControlFallbackId,
					"invalid rpc_sidecar_allow_lan '" + allowLanRaw +
					"'; listening on this PC only (TCP port " + std::to_string(boundPort) + ")");
				dlg.PublishActiveProfileStatus();
			}
			else if (activeAllowLan)
			{
				HostFallbacks::Registry().Engage(kRemoteControlFallbackId,
					"listening on LAN (private IPv4 peers), TCP port " + std::to_string(boundPort));
				dlg.PublishActiveProfileStatus();
			}
			else
			{
				HostFallbacks::Registry().Release(kRemoteControlFallbackId);
			}
		}
		else
		{
			// VPV-FALLBACK vpv-sidecar-rpc: sidecar RPC port bind failure logged and surfaced in remote control status
			DebugLog::Log("VP-V sidecar RPC unavailable on port %u: %s",
				static_cast<unsigned>(sidecarPort), rpcError.c_str());
			HostFallbacks::Registry().Engage(kRemoteControlFallbackId,
				"unavailable on TCP port " + std::to_string(sidecarPort) +
				(rpcError.empty() ? std::string() : ": " + rpcError));
			dlg.PublishActiveProfileStatus();
		}
	}
}

VpvGuiHost::CaptureFrameScope::CaptureFrameScope(CaptureFrameScope&& other) noexcept
	: dlg(other.dlg)
	, renderer(other.renderer)
	, videoFrame(other.videoFrame)
	, captureState(other.captureState)
	, tunnelGen(other.tunnelGen)
	, vetoGenOut(other.vetoGenOut)
	, allowRender(other.allowRender)
	, active(other.active)
	, probeTunnel(other.probeTunnel)
	, probedOut(other.probedOut)
	, measureVeto(other.measureVeto)
	, vetoBeforeOut(other.vetoBeforeOut)
{
	other.dlg = nullptr;
	other.renderer = nullptr;
	other.videoFrame = nullptr;
	other.captureState = nullptr;
	other.active = false;
}

namespace
{
	void LogPostRenderHookFault(const char* what) noexcept
	{
		static std::atomic<uint64_t> s_postRenderHookFaults(0);
		const uint64_t n = s_postRenderHookFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VpvGuiHost: HandleCapturePostRenderHooks exception (count=%llu): %s",
					static_cast<unsigned long long>(n),
					what ? what : "unknown");
			}
			catch (...) {}
		}
	}
}

VpvGuiHost::CaptureFrameScope::~CaptureFrameScope() noexcept
{
	VideoStateComPtr ownedState;
	if (captureState)
	{
		ownedState.Attach(captureState);
		captureState = nullptr;
	}
#if defined(__cpp_lib_uncaught_exceptions) && __cpp_lib_uncaught_exceptions >= 201411L
	const bool unwinding = std::uncaught_exceptions() != 0;
#else
	const bool unwinding = std::uncaught_exception();
#endif
	if (!active || !dlg || !videoFrame || unwinding)
		return;
	try
	{
		if (const auto state = VpvGuiInternal::FindState(dlg))
		{
			VpvGui::HandleCapturePostRenderHooks(
				*state,
				dlg->GetSafeHwnd(),
				probeTunnel,
				probedOut,
				ownedState,
				tunnelGen,
				measureVeto,
				vetoBeforeOut,
				ownedState,
				vetoGenOut,
				*videoFrame,
				renderer);
		}
	}
	catch (const std::exception& e)
	{
		LogPostRenderHookFault(e.what());
	}
	catch (...)
	{
		LogPostRenderHookFault("unknown");
	}
}

VpvGuiHost::CaptureFrameScope VpvGuiHost::EnterCaptureFrame(CVideoProcessorDlg& dlg,
	IVideoRenderer* renderer,
	VideoFrame& videoFrame)
{
	CaptureFrameScope scope;

	VideoStateComPtr captureState;
	{
		std::lock_guard<std::mutex> lock(dlg.m_captureVideoStateNotificationMutex);
		captureState = dlg.m_lastPublishedValidCaptureVideoState;
	}
	DialogTelemetry::RecordRawFrame(videoFrame);
	CaptureDeliveryHook::FrameData(videoFrame, captureState.p);

	const auto state = VpvGuiInternal::FindState(&dlg);
	if (!state)
		return scope;

	const uint32_t gen = dlg.m_rendererGeneration.load(std::memory_order_acquire);
	DialogTelemetry::RecordCaptureIngressFrame(videoFrame, gen, state->diagnosticCapturedFrames);

	const bool probeTunnel = state->dvTunnelHandoffProbe.load(std::memory_order_acquire);
	const uint64_t tunnelGen = probeTunnel
		? state->dvTunnelHandoffGeneration.load(std::memory_order_acquire)
		: 0;
	const bool measureVeto = state->hdrVetoMeasure.load(std::memory_order_acquire);
	bool probedOut = false;
	uint64_t vetoGenOut = 0;
	bool vetoBeforeOut = false;
	if (!VpvGui::HandleCapturePreRenderGuards(
		*state,
		dlg.GetSafeHwnd(),
		renderer,
		probeTunnel,
		captureState,
		tunnelGen,
		probedOut,
		measureVeto,
		captureState,
		vetoGenOut,
		vetoBeforeOut,
		videoFrame))
	{
		scope.allowRender = false;
		return scope;
	}
	scope.dlg = &dlg;
	scope.renderer = renderer;
	scope.videoFrame = &videoFrame;
	scope.captureState = captureState.Detach();
	scope.tunnelGen = tunnelGen;
	scope.vetoGenOut = vetoGenOut;
	scope.active = true;
	scope.probeTunnel = probeTunnel;
	scope.probedOut = probedOut;
	scope.measureVeto = measureVeto;
	scope.vetoBeforeOut = vetoBeforeOut;
	return scope;
}

// F185 single-chokepoint close hook called as the first statement of
// CVideoProcessorDlg::OnClose() (covers WM_CLOSE, X/Alt+F4 via OnSysCommand,
// menu exit, video-window WM_CLOSE, VP-V Cancel/Escape, and _FatalError with
// a renderer). Never throws; every step is isolated in catch (...).
//
// Strict ordering:
//   1. Forced-exit deadline & crash safety FIRST (closeSafetyRan, both pathways)
//   2. Light restore (closeTeardownRan, VP-V ONLY)
//   3. Projector test cancel, Soak V3 feeder slot, and remaining VP-V teardown
//
// Longest explicit bounded hold time in this hook (derived from existing
// named constants; zero invented magic numbers):
//   - Original mode: 0 ms (arms ShutdownDeadline only; no light/projector/VP-V waits).
//   - VP-V mode (1 reachable renderer):
//       ShutdownLedRestoreTimeoutMs (3000) +
//       ShutdownDeadline::ProjectorTestCancelTimeoutMs (4000) +
//       ShutdownDeadline::WorkerQuiesceTimeoutMs (5000) = 12000 ms.
//   - VP-V mode (worst case, all 3 renderer slots distinct: current, retiring, failed):
//       3 * ShutdownLedRestoreTimeoutMs (9000) +
//       ShutdownDeadline::ProjectorTestCancelTimeoutMs (4000) +
//       ShutdownDeadline::WorkerQuiesceTimeoutMs (5000) = 18000 ms.
//   Both remain under ShutdownDeadline::ForcedExitDeadlineMs (20000 ms).
//   If any helper wait (e.g. RPC/sensor/calibration join) stalls past expiry,
//   the watchdog armed in step 1 force-exits the process at
//   ForcedExitDeadlineMs + WatchdogGraceMs (35000 ms).
void VpvGuiHost::OnClose(CVideoProcessorDlg& dlg) noexcept
{
	std::shared_ptr<VpvGuiInternal::DialogState> state;
	try
	{
		state = VpvGuiInternal::FindState(&dlg);
	}
	catch (...)
	{
		return;
	}
	if (!state)
		return;

	VpvGui::ShutdownRendererSources sources;
	bool haveSources = false;
	try
	{
		sources = Detail::BuildShutdownRendererSources(dlg);
		haveSources = true;
	}
	catch (...) {}

	VpvGuiRetry::CloseSequenceHooks hooks;
	hooks.disableLogSizeGuard = []() { Vpv::Diagnostics::GlobalLogSizeGuard().SetEnabled(false); };
	hooks.armShutdownDeadline = [&]() { VpvGui::ArmShutdownDeadline(*state, "on-close", sources); };
	if (haveSources)
		hooks.restoreLedForExit = [&]() { VpvGui::RestoreLedForExit(*state, "on-close", true, sources); };
	hooks.cancelProjectorTestForExit = [&]() {
		VpvGui::CancelProjectorTestForExit(*state, ShutdownDeadline::ProjectorTestCancelTimeoutMs, "on-close");
	};
	// Soak V3 slot: stopVirtualCaptureFeeder hook runs here before tearing down
	// sidecar/ambient/calibration/report/toast workers.
	hooks.stopSidecarRpc = [&]() { state->sidecarRpcServer.Stop(); };
	hooks.stopAmbientSensor = [&]() { state->ambientSensor.Stop(); };
	hooks.shutdownCalibration = [&]() { VpvGui::ShutdownCalibrationController(*state); };
	hooks.waitReportRun = [&]() {
		state->reportRun.WaitForExit(
			GetTickCount64() + ShutdownDeadline::WorkerQuiesceTimeoutMs,
			ShutdownDeadline::WorkerQuiesceTimeoutMs);
	};
	VpvGuiRetry::RunCloseSequence(
		state->closeSafetyRan,
		state->closeTeardownRan,
		Vpv::RunningPathway::Original(),
		hooks);
	try { state->activityToast.DetachRenderer(); } catch (...) {}
}
