// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// F7 (GRANT-F7-STARTUP-SPLIT): offers a safe, backup-first split of a mixed
// October single-file config into Bill's file + sibling vpv.cfg BEFORE
// ValidateRendererConfigRules() runs in VideoProcessorApp::InitInstance().
//
// Guarantees:
//  - Never throws (all exceptions caught and logged inside).
//  - Default answer is No; if the user says No, the original file is left
//    untouched and the player still starts, with a clear log message.
//  - Never overwrites an existing sibling vpv.cfg.
//  - Always creates and flushes a backup BEFORE writing either file;
//    a failed backup aborts the split with zero changes.
//  - Rolls back the newly created vpv.cfg if writing the stripped Bill file fails.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include "StartupConfigSplit.h"

#include <ConfigFile.h>
#ifndef VP_CONFIGFILE_STANDALONE
#include <DebugLog.h>
#endif
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <shellapi.h>

// Defined in src/VP-V/core/AtomicFileFlush.cpp.
bool TryFlushAtomicTempFileW(const std::wstring& path, unsigned long* win32ErrorOut = nullptr);

namespace
{
	void LogMessage(const std::string& msg)
	{
#ifndef VP_CONFIGFILE_STANDALONE
		DebugLog::Log("%s", msg.c_str());
#else
		const std::string line = msg + "\n";
		OutputDebugStringA(line.c_str());
#endif
	}

	std::wstring BuildUniqueBackupPathW(const std::wstring& hostPathW)
	{
		SYSTEMTIME st = {};
		GetLocalTime(&st);
		wchar_t stamp[64] = {};
		swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
		std::wstring candidate = hostPathW + L".before-split." + stamp + L".bak";
		for (unsigned int suffix = 1u;
			GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES && suffix != 0u;
			++suffix)
		{
			candidate = hostPathW + L".before-split." + stamp + L"-" + std::to_wstring(suffix) + L".bak";
		}
		return candidate;
	}

	bool DefaultBackupFileW(const std::wstring& hostPathW, const std::wstring& backupPathW, unsigned long& errorOut)
	{
		errorOut = ERROR_SUCCESS;
		if (!CopyFileW(hostPathW.c_str(), backupPathW.c_str(), TRUE))
		{
			errorOut = GetLastError();
			return false;
		}
		unsigned long flushErr = ERROR_SUCCESS;
		if (!TryFlushAtomicTempFileW(backupPathW, &flushErr))
		{
			errorOut = flushErr != ERROR_SUCCESS ? flushErr : ERROR_WRITE_FAULT;
			DeleteFileW(backupPathW.c_str());
			return false;
		}
		return true;
	}

	bool WriteTempAndFlushW(const std::wstring& targetPathW, const std::string& bytes, std::wstring& outTempPathW, unsigned long& errorOut)
	{
		static std::atomic<unsigned int> s_seq{ 0 };
		errorOut = ERROR_SUCCESS;
		outTempPathW = targetPathW + L".split-tmp-" +
			std::to_wstring(GetCurrentProcessId()) + L"-" +
			std::to_wstring(++s_seq);

		const HANDLE file = CreateFileW(
			outTempPathW.c_str(),
			GENERIC_WRITE,
			0,
			nullptr,
			CREATE_NEW,
			FILE_ATTRIBUTE_NORMAL,
			nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			errorOut = GetLastError();
			outTempPathW.clear();
			return false;
		}

		bool ok = true;
		size_t offset = 0;
		while (offset < bytes.size())
		{
			const size_t remaining = bytes.size() - offset;
			const DWORD chunk = remaining > 0x40000000u ? 0x40000000u : static_cast<DWORD>(remaining);
			DWORD written = 0;
			if (!WriteFile(file, bytes.data() + offset, chunk, &written, nullptr) || written != chunk)
			{
				errorOut = GetLastError();
				ok = false;
				break;
			}
			offset += written;
		}
		if (ok && !FlushFileBuffers(file))
		{
			errorOut = GetLastError();
			ok = false;
		}
		CloseHandle(file);

		if (!ok)
		{
			DeleteFileW(outTempPathW.c_str());
			outTempPathW.clear();
			return false;
		}
		return true;
	}

	bool DefaultPromptUserW(const std::wstring& hostPathW, const std::wstring& sidecarPathW)
	{
		const std::wstring text =
			L"Your configuration file contains VP-V settings mixed with VideoProcessor settings:\n\n" +
			hostPathW +
			L"\n\nSplit the VP-V settings into a separate file now?\n\n" +
			sidecarPathW +
			L"\n\nA backup copy will be saved first.\n"
			L"Choose No to leave the original file untouched and continue starting VideoProcessor.";
		const int answer = MessageBoxW(
			nullptr,
			text.c_str(),
			L"VP-V configuration split",
			MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 | MB_SETFOREGROUND);
		return answer == IDYES;
	}
}

namespace Vpv
{
	namespace StartupConfigSplit
	{
		SplitOutcome OfferSplitForConfigPath(
			const std::wstring& hostPathW,
			const PromptFn& prompt,
			const BackupFn& backupFn,
			std::string* messageOut)
		{
			auto emit = [messageOut](const std::string& msg)
			{
				LogMessage(msg);
				if (messageOut)
					*messageOut = msg;
			};

			try
			{
				if (hostPathW.empty())
					return SplitOutcome::NotNeeded;

				// Rule 1 (A7): register the active host configuration path before any ConfigFile::Load.
				Vpv::SidecarConfig::RegisterActiveHostConfigPathW(hostPathW);

				const std::string hostPathUtf8 = Vpv::SidecarConfig::WidePathToUtf8(hostPathW);
				std::string rawBytes;
				if (!Vpv::SidecarConfig::ReadConfigRawBytesW(hostPathW, rawBytes))
				{
					emit("vpv.cfg: startup split skipped; could not read '" + hostPathUtf8 + "'.");
					return SplitOutcome::ReadFailed;
				}

				std::string billText;
				std::string vpvText;
				Vpv::SidecarConfig::SplitMixedConfigText(rawBytes, billText, vpvText);
				if (vpvText.empty())
					return SplitOutcome::NotNeeded;

				if (Vpv::SidecarConfig::SidecarExistsForW(hostPathW))
				{
					emit("vpv.cfg: startup split skipped for '" + hostPathUtf8 + "' because sibling vpv.cfg already exists.");
					return SplitOutcome::SidecarAlreadyExists;
				}

				const std::wstring sidecarPathW = Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPathW);
				const bool accepted = prompt
					? prompt(hostPathW, sidecarPathW)
					: DefaultPromptUserW(hostPathW, sidecarPathW);
				if (!accepted)
				{
					emit("vpv.cfg: startup split declined for '" + hostPathUtf8 +
						"'; original file left untouched and player starting normally.");
					return SplitOutcome::Declined;
				}

				const std::wstring backupPathW = BuildUniqueBackupPathW(hostPathW);
				unsigned long backupErr = ERROR_SUCCESS;
				const bool backedUp = backupFn
					? backupFn(hostPathW, backupPathW, backupErr)
					: DefaultBackupFileW(hostPathW, backupPathW, backupErr);
				if (!backedUp)
				{
					emit("vpv.cfg: startup split aborted for '" + hostPathUtf8 +
						"' because backup failed (Win32 error " + std::to_string(backupErr) +
						"); original file left untouched.");
					return SplitOutcome::BackupFailed;
				}

				// Match CRLF line endings if the original file used CRLF.
				auto normalizeLineEndings = [&rawBytes](const std::string& in) -> std::string
				{
					if (rawBytes.find("\r\n") == std::string::npos)
						return in;
					std::string out;
					out.reserve(in.size() + 64);
					for (size_t i = 0; i < in.size(); ++i)
					{
						if (in[i] == '\n' && (i == 0 || in[i - 1] != '\r'))
							out.push_back('\r');
						out.push_back(in[i]);
					}
					return out;
				};
				const std::string billBytes = normalizeLineEndings(billText);
				const std::string vpvBytes = normalizeLineEndings(vpvText);

				std::wstring tmpVpvW;
				std::wstring tmpBillW;
				unsigned long writeErr = ERROR_SUCCESS;
				if (!WriteTempAndFlushW(sidecarPathW, vpvBytes, tmpVpvW, writeErr))
				{
					emit("vpv.cfg: startup split failed creating temporary vpv.cfg (Win32 error " +
						std::to_string(writeErr) + "); original file left untouched.");
					return SplitOutcome::WriteFailed;
				}
				if (!WriteTempAndFlushW(hostPathW, billBytes, tmpBillW, writeErr))
				{
					DeleteFileW(tmpVpvW.c_str());
					emit("vpv.cfg: startup split failed creating temporary host config (Win32 error " +
						std::to_string(writeErr) + "); original file left untouched.");
					return SplitOutcome::WriteFailed;
				}

				// Never overwrite a sibling vpv.cfg created concurrently.
				if (!MoveFileExW(tmpVpvW.c_str(), sidecarPathW.c_str(), MOVEFILE_WRITE_THROUGH))
				{
					writeErr = GetLastError();
					DeleteFileW(tmpVpvW.c_str());
					DeleteFileW(tmpBillW.c_str());
					emit("vpv.cfg: startup split failed placing vpv.cfg (Win32 error " +
						std::to_string(writeErr) + "); original file left untouched.");
					return SplitOutcome::WriteFailed;
				}

				if (!MoveFileExW(tmpBillW.c_str(), hostPathW.c_str(),
					MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
				{
					writeErr = GetLastError();
					DeleteFileW(tmpBillW.c_str());
					// Roll back newly created vpv.cfg so the folder stays consistently single-file.
					DeleteFileW(sidecarPathW.c_str());
					emit("vpv.cfg: startup split failed updating '" + hostPathUtf8 +
						"' (Win32 error " + std::to_string(writeErr) +
						"); rolled back vpv.cfg and kept backup.");
					return SplitOutcome::WriteFailed;
				}

				const std::string backupUtf8 = Vpv::SidecarConfig::WidePathToUtf8(backupPathW);
				emit("vpv.cfg: startup mixed-config split completed for '" + hostPathUtf8 +
					"' (backup saved to '" + backupUtf8 + "').");
				return SplitOutcome::Completed;
			}
			catch (...)
			{
				emit("vpv.cfg: startup split caught an unexpected error; continuing startup without modifying config.");
				return SplitOutcome::WriteFailed;
			}
		}

	bool MatchCliConfigOptionW(const wchar_t* arg, const wchar_t* switchName, std::wstring& outInlineValue)
	{
		outInlineValue.clear();
		if (!arg || !switchName)
			return false;
		const size_t nameLen = wcslen(switchName);
		// Accept --<name>, /<name>, and inline =<val> or :<val> (for /<name>).
		if (arg[0] == L'-' && arg[1] == L'-')
		{
			if (_wcsnicmp(arg + 2, switchName, nameLen) != 0)
				return false;
			const wchar_t next = arg[2 + nameLen];
			if (next == L'\0')
				return true;
			if (next == L'=')
			{
				outInlineValue = arg + 2 + nameLen + 1;
				return true;
			}
			return false;
		}
		if (arg[0] == L'/')
		{
			if (_wcsnicmp(arg + 1, switchName, nameLen) != 0)
				return false;
			const wchar_t next = arg[1 + nameLen];
			if (next == L'\0')
				return true;
			if (next == L'=' || next == L':')
			{
				outInlineValue = arg + 1 + nameLen + 1;
				return true;
			}
			return false;
		}
		return false;
	}

	std::wstring ResolveAbsolutePathW(const std::wstring& rawPath)
	{
		if (rawPath.empty())
			return std::wstring();
		const DWORD needed = GetFullPathNameW(rawPath.c_str(), 0, nullptr, nullptr);
		if (needed == 0)
			return rawPath;
		std::wstring buf(static_cast<size_t>(needed), L'\0');
		const DWORD written = GetFullPathNameW(rawPath.c_str(), needed, &buf[0], nullptr);
		if (written == 0 || written >= needed)
			return rawPath;
		buf.resize(static_cast<size_t>(written));
		return buf;
	}

	void CollectCliConfigPathsW(std::wstring& outMainPathW, std::wstring& outRendererPathW)
	{
		outMainPathW.clear();
		outRendererPathW.clear();
		int argc = 0;
		LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
		if (!argv)
			return;
		for (int i = 1; i < argc; ++i)
		{
			std::wstring inlineVal;
			if (MatchCliConfigOptionW(argv[i], L"config", inlineVal))
			{
				if (!inlineVal.empty())
					outMainPathW = ResolveAbsolutePathW(inlineVal);
				else if (i + 1 < argc)
					outMainPathW = ResolveAbsolutePathW(argv[++i]);
			}
			else if (MatchCliConfigOptionW(argv[i], L"vr_config", inlineVal))
			{
				if (!inlineVal.empty())
					outRendererPathW = ResolveAbsolutePathW(inlineVal);
				else if (i + 1 < argc)
					outRendererPathW = ResolveAbsolutePathW(argv[++i]);
			}
		}
		LocalFree(argv);
	}

		std::wstring ResolveDefaultConfigCandidateW(const wchar_t* filename)
		{
			if (!filename || !*filename)
				return std::wstring();
			const std::wstring cwdPath = ResolveAbsolutePathW(filename);
			if (!cwdPath.empty())
			{
				const DWORD attrs = GetFileAttributesW(cwdPath.c_str());
				if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
					return cwdPath;
			}
			wchar_t modulePath[MAX_PATH] = {};
			const DWORD moduleLen = GetModuleFileNameW(nullptr, modulePath, ARRAYSIZE(modulePath));
			if (moduleLen != 0 && moduleLen < ARRAYSIZE(modulePath))
			{
				std::wstring dir(modulePath, moduleLen);
				for (int i = 0; i < 3; ++i)
				{
					const size_t slash = dir.find_last_of(L"\\/");
					if (slash == std::wstring::npos)
						break;
					dir.resize(slash);
					const std::wstring candidate = dir + L"\\" + filename;
					const DWORD attrs = GetFileAttributesW(candidate.c_str());
					if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
						return candidate;
				}
			}
			return std::wstring();
		}

		// Host entry point called from VideoProcessorApp::InitInstance() right before
		// ValidateRendererConfigRules(). Never throws.
		bool OfferSplitBeforeValidation() noexcept
		{
			try
			{
				// F7: honor /config <path>, /config=<path>, /config:<path>, --config, and /vr_config/--vr_config overrides.
				std::wstring cliMainW;
				std::wstring cliRendererW;
				CollectCliConfigPathsW(cliMainW, cliRendererW);
				if (!cliMainW.empty())
				{
					if (OfferSplitForConfigPath(cliMainW) == SplitOutcome::Completed)
						return true;
				}
				else
				{
					const std::wstring resolvedMainW = ResolveDefaultConfigCandidateW(L"VideoProcessor.cfg");
					if (!resolvedMainW.empty())
					{
						if (OfferSplitForConfigPath(resolvedMainW) == SplitOutcome::Completed)
							return true;
					}
					else
					{
						ConfigFile mainConfig;
						if (mainConfig.Load())
						{
							const std::string mainPath = mainConfig.GetLoadedPath();
							if (!mainPath.empty())
							{
								const std::wstring mainPathW = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(mainPath);
								if (OfferSplitForConfigPath(mainPathW) == SplitOutcome::Completed)
									return true;
							}
						}
					}
				}

				if (!cliRendererW.empty())
				{
					if (OfferSplitForConfigPath(cliRendererW) == SplitOutcome::Completed)
						return true;
				}
				else
				{
					const std::wstring rendererFilenameW = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(ConfigFile::RENDERER_FILENAME);
					const std::wstring resolvedRendererW = ResolveDefaultConfigCandidateW(rendererFilenameW.c_str());
					if (!resolvedRendererW.empty())
					{
						if (OfferSplitForConfigPath(resolvedRendererW) == SplitOutcome::Completed)
							return true;
					}
					else
					{
						ConfigFile rendererConfig;
						if (rendererConfig.Load(ConfigFile::RENDERER_FILENAME))
						{
							const std::string rendererPath = rendererConfig.GetLoadedPath();
							if (!rendererPath.empty())
							{
								const std::wstring rendererPathW = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(rendererPath);
								if (OfferSplitForConfigPath(rendererPathW) == SplitOutcome::Completed)
									return true;
							}
						}
					}
				}
			}
			catch (...)
			{
				LogMessage("vpv.cfg: startup split check caught an unexpected error; continuing startup.");
			}
			return false;
		}
	}
}
