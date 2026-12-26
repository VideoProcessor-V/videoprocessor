// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Startup configuration/CLI bootstrap, help augmentation, crash-state lifecycle,
// and bounded dialog teardown in namespace AppBootstrap (zero out-of-line Bill
// methods, zero private Bill member accesses).
#include <pch.h>

#include "VpvGuiController.h"
#include "VideoProcessorApp.h"
#include "VideoProcessorDlg.h"

#include <VP-V/core/lib/ConfigBoolSwitches.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/core/lib/GuiLifecyclePolicy.h>
#include <QueueConfiguration.h>
#include <VP-V/modules/input/queue_timing/QueueHardCapacity.h>
#include <VP-V/core/lib/SessionEndShutdown.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <cstdio>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
	std::wstring StringToWide(const std::string& value)
	{
		if (value.empty())
			return {};

		const int requiredLength = MultiByteToWideChar(
			CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
		if (requiredLength <= 0)
			return std::wstring(value.begin(), value.end());

		std::wstring wideValue(static_cast<size_t>(requiredLength), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1,
			&wideValue[0], requiredLength);
		wideValue.resize(static_cast<size_t>(requiredLength - 1));
		return wideValue;
	}

	std::string ConfigLocation(const ConfigFile& config)
	{
		return config.GetLoadedPath().empty()
			? ConfigFile::DEFAULT_FILENAME
			: config.GetLoadedPath();
	}

	bool TryGetFirstConfigBool(const ConfigFile& config,
		const std::initializer_list<const char*> keys, bool& value)
	{
		for (const char* key : keys)
		{
			std::string rawValue;
			for (const char* section : { "general", "command_line" })
			{
				if (!config.TryGetString(section, key, rawValue))
					continue;
				if (config.TryGetBool(section, key, value))
					return true;
				throw std::runtime_error(
					"Invalid boolean value in " + ConfigLocation(config) +
					" [" + section + "] for " + key + ": " + rawValue +
					" (expected true/false, yes/no, on/off, or 1/0)");
			}
		}
		return false;
	}

	bool IsOption(const wchar_t* argument, const wchar_t* option)
	{
		return argument != nullptr && _wcsicmp(argument, option) == 0;
	}

	bool IsSwitch(const wchar_t* argument)
	{
		return argument != nullptr && (argument[0] == L'/' || argument[0] == L'-');
	}

	bool TryParseBoolToken(const wchar_t* argument, bool& value)
	{
		if (argument == nullptr)
			return false;
		if (_wcsicmp(argument, L"true") == 0 || _wcsicmp(argument, L"yes") == 0 ||
			_wcsicmp(argument, L"on") == 0 || wcscmp(argument, L"1") == 0)
		{
			value = true;
			return true;
		}
		if (_wcsicmp(argument, L"false") == 0 || _wcsicmp(argument, L"no") == 0 ||
			_wcsicmp(argument, L"off") == 0 || wcscmp(argument, L"0") == 0)
		{
			value = false;
			return true;
		}
		return false;
	}

	std::string NarrowToken(const wchar_t* value)
	{
		std::string result;
		for (; value != nullptr && *value != L'\0'; ++value)
			result.push_back(static_cast<char>(*value));
		return result;
	}

	bool ReadBoolOption(const wchar_t* const* arguments, int& index,
		int argumentCount, const wchar_t* option, bool& value)
	{
		if (!IsOption(arguments[index], option))
			return false;
		value = true;
		if (index + 1 < argumentCount && !IsSwitch(arguments[index + 1]))
		{
			if (!TryParseBoolToken(arguments[index + 1], value))
			{
				throw std::runtime_error("Invalid boolean value for " +
					NarrowToken(option) +
					" (expected true/false, yes/no, on/off, or 1/0)");
			}
			++index;
		}
		return true;
	}
}

namespace AppBootstrap
{
	std::wstring BuildCommandLineHelp(const wchar_t* baseHelp)
	{
		std::wstring text = baseHelp ? baseHelp : L"";
		const std::wstring needle =
			L"  /newlldv\n"
			L"      Enable the opt-in BT.2020 + SDR LLDV heuristic (requires both LLDV follow modes).";
		const std::wstring replacement =
			L"  /newlldv\n"
			L"      Treat BT.2020 without an HDR flag as HDR (LLDV/HDR10): a BT.2020, 10/12-bit\n"
			L"      signal without an HDR InfoFrame is treated as PQ after 1.5 s, with\n"
			L"      [lldv.*] profile metadata.\n"
			L"\n"
			L"  /newlldv_sdr_veto\n"
			L"      With /newlldv, return real SDR sent as BT.2020 to SDR from picture\n"
			L"      statistics (at a cut, after SDR evidence in two shots). Default on;\n"
			L"      /newlldv_sdr_veto false (or newlldv_sdr_veto: false) turns it off.\n"
			L"\n"
			L"  /hdr_inference <vp|original>\n"
			L"      Which decision /newlldv uses: vp (default; VP's inference with its\n"
			L"      bit-depth, DV-tunnel and settings gates and the SDR veto) or original\n"
			L"      (Bill's candidate decision: BT.2020 + SDR + no InfoFrame, used while both\n"
			L"      HDR modes are Follow input (LLDV)). Built from [vpv] hdr_inference; the\n"
			L"      Original pathway always selects original.\n"
			L"\n"
			L"  /dv_tunnel_handoff\n"
			L"      With the DV tunnel on, hand a signal that is not a tunnel (10-bit RGB,\n"
			L"      or BT.2020 RGB without a tunnel header: LLDV / HDR10 as RGB) to the\n"
			L"      normal path, where newlldv can infer PQ. Default on.";
		const size_t pos = text.find(needle);
		if (pos != std::wstring::npos)
			text.replace(pos, needle.size(), replacement);
		return text;
	}

	using TryGetConfigBoolFn = bool(*)(const ConfigFile&,
		std::initializer_list<const char*>, bool&);

	void AppendConfigBoolOption(std::vector<std::wstring>& arguments,
		const ConfigFile& config, const char* key, TryGetConfigBoolFn tryGetBool)
	{
		const ConfigBoolSwitches::Option* option = ConfigBoolSwitches::Find(key);
		if (!option)
		{
			throw std::logic_error(
				std::string("configuration boolean without a switch: ") + key);
		}
		const TryGetConfigBoolFn reader =
			tryGetBool ? tryGetBool : &TryGetFirstConfigBool;
		bool enabled = false;
		bool configured = false;
		for (const char* name : option->keys)
		{
			if (name && reader(config, { name }, enabled))
			{
				configured = true;
				break;
			}
		}
		for (std::wstring& token :
			ConfigBoolSwitches::Tokens(*option, configured, enabled))
		{
			arguments.emplace_back(std::move(token));
		}
	}

	void LoadConfiguredQueueLatencyAndCapacity(const ConfigFile& config,
		const std::string& defaultQueueSection, bool hasDefaultQueue,
		std::vector<std::wstring>& arguments)
	{
		if (!config.GetLoadedPath().empty())
			Vpv::SidecarConfig::RegisterActiveHostConfigPath(config.GetLoadedPath());
		ConfigFile effectiveCfg;
		std::string sidecarErr;
		const bool effectiveOk = Vpv::SidecarConfig::LoadEffective(config, effectiveCfg, nullptr, &sidecarErr);
		const std::string queueSection = !defaultQueueSection.empty()
			? defaultQueueSection
			: std::string("queue");
		std::string targetLatencyMs;
		if (!effectiveOk)
		{
			DebugLog::Log("Startup vpv.cfg rejected (%s); keeping VP-V default queue delay",
				sidecarErr.empty() ? "failed to load vpv.cfg" : sidecarErr.c_str());
		}
		else if ((hasDefaultQueue || effectiveCfg.HasSection(queueSection)) &&
			effectiveCfg.TryGetString(queueSection, "target_latency_ms", targetLatencyMs))
		{
			try
			{
				const std::string trimmed = ConfigFile::Trim(targetLatencyMs);
				size_t consumed = 0;
				const long parsed = trimmed.empty() ? -1L : std::stol(trimmed, &consumed);
				if (consumed != trimmed.size() || parsed < 0 || parsed > 1000)
					throw std::out_of_range("target_latency_ms out of range 0..1000");
				const int milliseconds = static_cast<int>(parsed);
				const auto appState = VpvGuiInternal::GetOrCreateState(&videoProcessorApp);
				appState->queueTargetLatencyMs = milliseconds;
				DbgLog((LOG_TRACE, 1,
					TEXT("VideoProcessor: Using [%S] target_latency_ms=%d (target_frames follows the source rate)"),
					queueSection.c_str(), milliseconds));
			}
			catch (const std::exception&)
			{
				DebugLog::Log("Startup [%s] target_latency_ms '%s' invalid (must be 0..1000); ignoring",
					queueSection.c_str(), targetLatencyMs.c_str());
			}
		}

		std::string queueSize;
		std::string queueSizeSource;
		if (QueueConfiguration::TryGetHardCapacityString(
			config, queueSize, queueSizeSource))
		{
			arguments.emplace_back(L"/queue_size");
			arguments.emplace_back(StringToWide(queueSize));
			const bool legacyLocation =
				queueSizeSource == "command_line" || queueSizeSource == "general";
			DbgLog((LOG_TRACE, 1,
				TEXT("VideoProcessor: Renderer queue control selected: hard capacity=%S source=[%S] queue_size%S"),
				queueSize.c_str(), queueSizeSource.c_str(),
				legacyLocation ? " compatibility fallback" : ""));
			if (legacyLocation)
			{
				DebugLog::Log(
					"queue_size %s read from the legacy [%s] section (Config moves it into [queue])",
					queueSize.c_str(), queueSizeSource.c_str());
			}
		}
	}

	void AppendConfiguredHdrAndTunnelOptions(const ConfigFile& config,
		bool hasGeneralOrCommandLine, std::vector<std::wstring>& arguments)
	{
		if (!config.GetLoadedPath().empty())
			Vpv::SidecarConfig::RegisterActiveHostConfigPath(config.GetLoadedPath());
		ConfigFile effectiveCfg;
		std::string sidecarErr;
		const bool effectiveOk = Vpv::SidecarConfig::LoadEffective(config, effectiveCfg, nullptr, &sidecarErr);
		if (effectiveOk)
		{
			if (hasGeneralOrCommandLine || effectiveCfg.HasSection("general") || effectiveCfg.HasSection("command_line"))
			{
				AppendConfigBoolOption(arguments, effectiveCfg, "newlldv_sdr_veto", nullptr);
				AppendConfigBoolOption(arguments, effectiveCfg, "dv_tunnel_handoff", nullptr);
			}
		}
		else
		{
			DebugLog::Log("Startup vpv.cfg rejected (%s); staying on VP-V defaults for HDR inference and tunnel options",
				sidecarErr.empty() ? "failed to load vpv.cfg" : sidecarErr.c_str());
		}
		const HdrInferenceChoice::Resolved hc = effectiveOk
			? HdrInferenceChoice::FromConfig(effectiveCfg)
			: HdrInferenceChoice::Resolved{ HdrInferenceChoice::Mode::Vp,
				HdrInferenceChoice::Mode::Vp, false, sidecarErr };
		arguments.emplace_back(L"/hdr_inference");
		arguments.emplace_back(
			hc.effective == HdrInferenceChoice::Mode::Original
				? L"original" : L"vp");
	}

	bool RequiresExtraCommandLineValue(const wchar_t* argument)
	{
		return IsOption(argument, L"/hdr_inference");
	}

	bool IsExtraBooleanCommandLineOption(const wchar_t* argument)
	{
		return IsOption(argument, L"/newlldv_sdr_veto") ||
			IsOption(argument, L"/dv_tunnel_handoff");
	}

	void ValidateExtraCommandLineOption(const wchar_t* argument,
		const wchar_t* value)
	{
		if (IsOption(argument, L"/hdr_inference") &&
			_wcsicmp(value, L"vp") != 0 && _wcsicmp(value, L"original") != 0)
		{
			throw std::runtime_error(
				"Invalid /hdr_inference: expected vp or original");
		}
	}

	void ApplyExtraCommandLineOption(CVideoProcessorDlg& dlg,
		const wchar_t* const* pArgs,
		int& i, int iNumOfArgs, int configuredArgCount)
	{
		const auto state = VpvGuiInternal::GetOrCreateState(&dlg);
		bool booleanValue = false;
		if (ReadBoolOption(pArgs, i, iNumOfArgs, L"/newlldv_sdr_veto", booleanValue))
			VpvGui::EnableHdrInferenceSdrVeto(*state, booleanValue);
		if (IsOption(pArgs[i], L"/hdr_inference") && (i + 1) < iNumOfArgs)
		{
			const auto cfg = HdrInferenceChoice::Load();
			VpvGui::ApplyNewLldvHeuristicChoice(*state,
				_wcsicmp(pArgs[i + 1], L"original") == 0,
				cfg.originalPathway, cfg.problem,
				HdrInferenceChoice::StartupLine(true, cfg),
				HdrInferenceChoice::StartupLine(false, cfg),
				i > configuredArgCount);
			++i;
		}
		if (ReadBoolOption(pArgs, i, iNumOfArgs, L"/dv_tunnel_handoff", booleanValue))
			VpvGui::EnableDolbyVisionTunnelHandoff(*state, booleanValue);
	}

	std::string PrepareStartupCrashState(const wchar_t* versionDescribe,
		const wchar_t* versionBranch, const wchar_t* versionUrl, bool versionDirty)
	{
		char fullLog[MAX_PATH] = {};
		const std::string logPath = DebugLog::GetLogFilePath();
		std::string folder = GetFullPathNameA(logPath.c_str(), MAX_PATH, fullLog, nullptr)
			? std::string(fullLog)
			: logPath;
		folder = folder.substr(0, folder.find_last_of("\\/"));
		for (const std::string& kept : CrashState::PreserveLeftover(folder))
		{
			DebugLog::Log(
				"Crash state: the previous run did not exit cleanly; kept %s in %s",
				kept.c_str(), folder.c_str());
		}
		CrashState::Recorder& recorder = CrashState::Global();
		char build[512];
		snprintf(build, sizeof(build), "%ls (%ls, commit %ls%s)",
			versionDescribe, versionBranch, versionUrl,
			versionDirty ? ", dirty" : "");
		recorder.SetValue("build", build);
		return folder;
	}

	void FinishStartupCrashState()
	{
		CrashState::Global().InstallCrashHandler();
	}

	bool EvaluateDialogModalExit(CVideoProcessorDlg& dlg,
		INT_PTR modalResult,
		bool fatalErrorRaised,
		const VpvGui::ShutdownWorkersContext& workersCtx,
		const VpvGui::ShutdownRendererSources& rendererSources)
	{
		const auto state = VpvGuiInternal::GetOrCreateState(&dlg);
		if (!VpvGui::WaitForShutdownWorkers(*state,
			ShutdownDeadline::WorkerQuiesceTimeoutMs, workersCtx))
		{
			VpvGui::ForceExitProcess(*state,
				"shutdown-workers-did-not-finish", "worker-join", rendererSources);
		}
		const bool crashStateClean = ShutdownDeadline::CrashStateClean(
			fatalErrorRaised, modalResult == -1 || modalResult == IDABORT,
			false, true);
		if (!crashStateClean)
		{
			DebugLog::Log(
				"Crash state kept: dialog ended after fatal_error=%d modal_result=%lld",
				fatalErrorRaised ? 1 : 0,
				static_cast<long long>(modalResult));
		}
		return crashStateClean;
	}

	void DestroyDialogBounded(CVideoProcessorApp& app,
		std::unique_ptr<CVideoProcessorDlg>& dialogOwner, CWnd*& mainWnd)
	{
		const auto appState = VpvGuiInternal::GetOrCreateState(&app);
		ShutdownDeadline::ExitGuard guard(
			ShutdownDeadline::DialogDestroyTimeoutMs, [appState]()
		{
			DebugLog::Log(
				"Forced shutdown: reason=dialog-destroy-timeout blocking=dialog-destructor "
				"timeout_ms=%u", ShutdownDeadline::DialogDestroyTimeoutMs);
			try
			{
				CrashState::Global().SetValue("exit",
					"forced shutdown: dialog destructor did not finish");
			}
			catch (...) {}
			VpvGui::RestoreDisplayTopologyBounded(*appState,
				"forced-shutdown", ShutdownDeadline::TopologyLockTimeoutMs);
			DebugLog::Log(
				"Forced shutdown: terminating process exit_code=%u crash_state=kept",
				ShutdownDeadline::ForcedExitCode);
			Vpv::Diagnostics::GlobalLogSizeGuard().SetEnabled(false);
			CrashState::Global().Stop(false);
			DEBUGLOG_SHUTDOWN();
			TerminateProcess(GetCurrentProcess(), ShutdownDeadline::ForcedExitCode);
		});
		const void* ownerKey = dialogOwner.get();
		mainWnd = nullptr;
		dialogOwner.reset();
		VpvGuiInternal::EraseState(ownerKey);
		guard.Cancel();
	}

	void StopStartupCrashState(bool crashStateClean)
	{
		Vpv::Diagnostics::GlobalLogSizeGuard().SetEnabled(false);
		if (crashStateClean)
			DebugLog::Log("Application teardown complete: crash state marked clean");
		CrashState::Global().Stop(crashStateClean);
	}
}
