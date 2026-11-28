// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Startup configuration/CLI bootstrap, help augmentation, crash-state lifecycle,
// and bounded dialog teardown moved out of Bill's VideoProcessorApp.cpp into
// compiled VP-V GUI code.
#include <pch.h>

#include "VideoProcessorApp.h"
#include "VideoProcessorDlg.h"

#include <ConfigBoolSwitches.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <GuiLifecyclePolicy.h>
#include <QueueConfiguration.h>
#include <SessionEndShutdown.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/modules/input/signal/HdrInferenceChoice.h>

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

		const int requiredLength = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, nullptr, 0);
		if (requiredLength <= 0)
			return std::wstring(value.begin(), value.end());

		std::wstring wideValue(static_cast<size_t>(requiredLength), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, value.c_str(), -1, &wideValue[0], requiredLength);
		wideValue.resize(static_cast<size_t>(requiredLength - 1));
		return wideValue;
	}

	std::string ConfigLocation(const ConfigFile& config)
	{
		return config.GetLoadedPath().empty() ? ConfigFile::DEFAULT_FILENAME : config.GetLoadedPath();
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
				throw std::runtime_error("Invalid boolean value in " + ConfigLocation(config) +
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

	bool ReadBoolOption(const wchar_t* const* arguments, int& index, int argumentCount,
		const wchar_t* option, bool& value)
	{
		if (!IsOption(arguments[index], option))
			return false;
		value = true;
		if (index + 1 < argumentCount && !IsSwitch(arguments[index + 1]))
		{
			if (!TryParseBoolToken(arguments[index + 1], value))
				throw std::runtime_error("Invalid boolean value for " +
					NarrowToken(option) +
					" (expected true/false, yes/no, on/off, or 1/0)");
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

	// Bug hunt 3 (CFG1): the switch for a configured true, and "<switch> false"
	// for a configured false of a default-on key (ConfigBoolSwitches), so such a
	// key can be turned off from the configuration.
	using TryGetConfigBoolFn = bool(*)(const ConfigFile&, std::initializer_list<const char*>, bool&);

	void AppendConfigBoolOption(std::vector<std::wstring>& arguments,
		const ConfigFile& config, const char* key, TryGetConfigBoolFn tryGetBool)
	{
		const ConfigBoolSwitches::Option* option = ConfigBoolSwitches::Find(key);
		if (!option)
			throw std::logic_error(std::string("configuration boolean without a switch: ") + key);
		const TryGetConfigBoolFn reader = tryGetBool ? tryGetBool : &TryGetFirstConfigBool;
		bool enabled = false;
		bool configured = false;
		for (const char* name : option->keys)
			if (name && reader(config, { name }, enabled))
			{
				configured = true;
				break;
			}
		for (std::wstring& token : ConfigBoolSwitches::Tokens(*option, configured, enabled))
			arguments.emplace_back(std::move(token));
	}

	void LoadConfiguredQueueLatencyAndCapacity(const ConfigFile& config,
		const std::string& defaultQueueSection, bool hasDefaultQueue,
		std::vector<std::wstring>& arguments)
	{
		std::string targetLatencyMs;
		if (hasDefaultQueue && config.TryGetString(defaultQueueSection, "target_latency_ms", targetLatencyMs))
		{
			const int milliseconds = std::stoi(targetLatencyMs);
			videoProcessorApp.SetQueueTargetLatencyMs(milliseconds);
			DbgLog((LOG_TRACE, 1,
				TEXT("VideoProcessor: Using [%S] target_latency_ms=%d (target_frames follows the source rate)"),
				defaultQueueSection.c_str(), milliseconds));
		}

		// Hunt 3 (CFG9): [general] queue_size (validated, never read before) is a
		// compatibility fallback after [command_line].
		std::string queueSize, queueSizeSource;
		if (QueueConfiguration::TryGetHardCapacityString(config, queueSize, queueSizeSource))
		{
			arguments.emplace_back(L"/queue_size");
			arguments.emplace_back(StringToWide(queueSize));
			const bool legacyLocation = queueSizeSource == "command_line" || queueSizeSource == "general";
			DbgLog((LOG_TRACE, 1,
				TEXT("VideoProcessor: Renderer queue control selected: hard capacity=%S source=[%S] queue_size%S"),
				queueSize.c_str(), queueSizeSource.c_str(), legacyLocation ? " compatibility fallback" : ""));
			if (legacyLocation)
				DebugLog::Log("queue_size %s read from the legacy [%s] section (Config moves it into [queue])",
					queueSize.c_str(), queueSizeSource.c_str());
		}
	}

	void AppendConfiguredHdrAndTunnelOptions(const ConfigFile& config,
		bool hasGeneralOrCommandLine, std::vector<std::wstring>& arguments)
	{
		if (hasGeneralOrCommandLine)
		{
			AppendConfigBoolOption(arguments, config, "newlldv_sdr_veto", nullptr);
			AppendConfigBoolOption(arguments, config, "dv_tunnel_handoff", nullptr);
		}
		// F-8 ([vpv] hdr_inference; the Original pathway selects Bill's heuristic): HdrInferenceChoice.h.
		arguments.emplace_back(L"/hdr_inference");
		arguments.emplace_back(
			HdrInferenceChoice::FromConfig(config).effective == HdrInferenceChoice::Mode::Original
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

	void ValidateExtraCommandLineOption(const wchar_t* argument, const wchar_t* value)
	{
		if (IsOption(argument, L"/hdr_inference") &&
			_wcsicmp(value, L"vp") != 0 && _wcsicmp(value, L"original") != 0)
			throw std::runtime_error("Invalid /hdr_inference: expected vp or original");
	}

	void ApplyExtraCommandLineOption(CVideoProcessorDlg& dlg, const wchar_t* const* pArgs,
		int& i, int iNumOfArgs, int configuredArgCount)
	{
		bool booleanValue = false;
		if (ReadBoolOption(pArgs, i, iNumOfArgs, L"/newlldv_sdr_veto", booleanValue))
			dlg.EnableHdrInferenceSdrVeto(booleanValue);
		if (wcscmp(pArgs[i], L"/hdr_inference") == 0 && (i + 1) < iNumOfArgs)
		{
			const auto cfg = HdrInferenceChoice::Load();
			dlg.ApplyNewLldvHeuristicChoice(
				_wcsicmp(pArgs[i + 1], L"original") == 0,
				cfg.originalPathway, cfg.problem,
				HdrInferenceChoice::StartupLine(true, cfg),
				HdrInferenceChoice::StartupLine(false, cfg),
				i > configuredArgCount);
		}
		if (ReadBoolOption(pArgs, i, iNumOfArgs, L"/dv_tunnel_handoff", booleanValue))
			dlg.EnableDolbyVisionTunnelHandoff(booleanValue);
	}

	std::string PrepareStartupCrashState(const wchar_t* versionDescribe,
		const wchar_t* versionBranch, const wchar_t* versionUrl, bool versionDirty)
	{
		char fullLog[MAX_PATH] = {};
		const std::string logPath = DebugLog::GetLogFilePath();
		std::string folder = GetFullPathNameA(logPath.c_str(), MAX_PATH, fullLog, nullptr)
			? std::string(fullLog) : logPath;
		folder = folder.substr(0, folder.find_last_of("\\/"));
		for (const std::string& kept : CrashState::PreserveLeftover(folder))
			DebugLog::Log("Crash state: the previous run did not exit cleanly; kept %s in %s",
				kept.c_str(), folder.c_str());
		CrashState::Recorder& recorder = CrashState::Global();
		char build[512];
		snprintf(build, sizeof(build), "%ls (%ls, commit %ls%s)",
			versionDescribe, versionBranch, versionUrl, versionDirty ? ", dirty" : "");
		recorder.SetValue("build", build);
		return folder;
	}

	void FinishStartupCrashState()
	{
		CrashState::Global().InstallCrashHandler();
	}

	bool EvaluateDialogModalExit(CVideoProcessorDlg& dlg, INT_PTR modalResult)
	{
		// Bug hunt 2 (2026-10-17, M1) & Bug hunt 3 (SH3): bound the shutdown
		// worker join; if a worker is still blocked, force exit cleanly.
		if (!dlg.WaitForShutdownWorkers(ShutdownDeadline::WorkerQuiesceTimeoutMs))
			dlg.ForceExitProcess("shutdown-workers-did-not-finish", "worker-join");
		// audit 2026-10-16: only a genuine clean exit deletes the crash state.
		const bool crashStateClean = ShutdownDeadline::CrashStateClean(
			dlg.FatalErrorRaised(), modalResult == -1 || modalResult == IDABORT,
			false, true);
		if (!crashStateClean)
		{
			DebugLog::Log(
				"Crash state kept: dialog ended after fatal_error=%d modal_result=%lld",
				dlg.FatalErrorRaised() ? 1 : 0,
				static_cast<long long>(modalResult));
		}
		return crashStateClean;
	}

	void DestroyDialogBounded(CVideoProcessorApp& app,
		std::unique_ptr<CVideoProcessorDlg>& dialogOwner, CWnd*& mainWnd)
	{
		// Bug hunt 3 (SH3): destroy the dialog under an exit guard before the
		// crash state is marked clean.
		ShutdownDeadline::ExitGuard guard(ShutdownDeadline::DialogDestroyTimeoutMs, [&app]()
		{
			DebugLog::Log("Forced shutdown: reason=dialog-destroy-timeout blocking=dialog-destructor "
				"timeout_ms=%u", ShutdownDeadline::DialogDestroyTimeoutMs);
			try { CrashState::Global().SetValue("exit", "forced shutdown: dialog destructor did not finish"); }
			catch (...) {}
			app.RestoreDisplayTopologyBounded("forced-shutdown", ShutdownDeadline::TopologyLockTimeoutMs);
			DebugLog::Log("Forced shutdown: terminating process exit_code=%u crash_state=kept",
				ShutdownDeadline::ForcedExitCode);
			CrashState::Global().Stop(false);
			DEBUGLOG_SHUTDOWN();
			TerminateProcess(GetCurrentProcess(), ShutdownDeadline::ForcedExitCode);
		});
		mainWnd = nullptr;
		dialogOwner.reset();
		guard.Cancel();
	}

	void StopStartupCrashState(bool crashStateClean)
	{
		if (crashStateClean)
			DebugLog::Log("Application teardown complete: crash state marked clean");
		CrashState::Global().Stop(crashStateClean);
	}
}
