// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <VP-V/modules/output/presentation/DisplayTopologyPolicy.h>
#include <VP-V/core/lib/CaptureDisplayFixes.h>
#include <DebugLog.h>

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace
{
	constexpr const char* kDisplayRecoveryKey = "display_recovery.v1";

	bool QueryTargetNativeSize(
		const DISPLAYCONFIG_PATH_INFO& path, uint32_t& width, uint32_t& height)
	{
		DISPLAYCONFIG_TARGET_PREFERRED_MODE preferred = {};
		preferred.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
		preferred.header.size = sizeof(preferred);
		preferred.header.adapterId = path.targetInfo.adapterId;
		preferred.header.id = path.targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&preferred.header) != ERROR_SUCCESS ||
			preferred.width == 0 || preferred.height == 0)
			return false;
		width = preferred.width;
		height = preferred.height;
		return true;
	}

	bool IsAsciiPath(const std::string& path)
	{
		for (char ch : path)
		{
			if (static_cast<unsigned char>(ch) >= 0x80u)
				return false;
		}
		return true;
	}

	std::string TrimStateField(const std::string& value)
	{
		size_t first = 0;
		while (first < value.size() &&
			std::isspace(static_cast<unsigned char>(value[first])))
			++first;
		size_t last = value.size();
		while (last > first &&
			std::isspace(static_cast<unsigned char>(value[last - 1])))
			--last;
		return value.substr(first, last - first);
	}

	bool ReadStateEntry(const std::string& line, std::string& key, std::string& value)
	{
		const size_t colon = line.find(':');
		if (colon == std::string::npos)
			return false;
		key = TrimStateField(line.substr(0, colon));
		value = TrimStateField(line.substr(colon + 1));
		return !key.empty();
	}

#ifdef _WIN32
	std::wstring Utf8PathToWide(const std::string& utf8)
	{
		if (utf8.empty() || utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
			return std::wstring();
		UINT codePage = CP_UTF8;
		DWORD flags = MB_ERR_INVALID_CHARS;
		int needed = ::MultiByteToWideChar(codePage, flags,
			utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
		if (needed <= 0)
		{
			codePage = CP_ACP;
			flags = 0;
			needed = ::MultiByteToWideChar(codePage, flags,
				utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
		}
		if (needed <= 0)
			return std::wstring();
		std::wstring wide(static_cast<size_t>(needed), L'\0');
		if (::MultiByteToWideChar(codePage, flags,
			utf8.data(), static_cast<int>(utf8.size()), &wide[0], needed) != needed)
			return std::wstring();
		return wide;
	}

	bool WideToAsciiIfPure(const std::wstring& wide, std::string& asciiOut)
	{
		asciiOut.clear();
		if (wide.empty())
			return false;
		asciiOut.reserve(wide.size());
		for (wchar_t wc : wide)
		{
			if (wc == 0 || static_cast<unsigned int>(wc) >= 0x80u)
			{
				asciiOut.clear();
				return false;
			}
			asciiOut.push_back(static_cast<char>(wc));
		}
		return true;
	}

	bool SplitWideParentAndLeaf(
		const std::wstring& widePath,
		std::wstring& wideParent,
		std::wstring& wideLeaf)
	{
		wideParent.clear();
		wideLeaf.clear();
		const size_t sep = widePath.find_last_of(L"\\/");
		if (sep == std::wstring::npos || sep + 1 >= widePath.size())
			return false;
		wideLeaf = widePath.substr(sep + 1);
		if (wideLeaf == L"." || wideLeaf == L"..")
			return false;
		if (sep == 0)
			wideParent = widePath.substr(0, 1);
		else if (sep == 2 && widePath[1] == L':')
			wideParent = widePath.substr(0, 3);
		else
			wideParent = widePath.substr(0, sep);
		return !wideParent.empty() && !wideLeaf.empty();
	}

	bool TryShortAsciiDir(const std::wstring& wideDir, std::string& asciiDir)
	{
		asciiDir.clear();
		if (wideDir.empty())
			return false;
		const DWORD needed = ::GetShortPathNameW(wideDir.c_str(), nullptr, 0);
		if (needed == 0)
			return false;
		std::vector<wchar_t> buf(static_cast<size_t>(needed) + 1u, L'\0');
		const DWORD written = ::GetShortPathNameW(wideDir.c_str(), buf.data(), needed);
		if (written == 0 || written >= needed)
			return false;
		const std::wstring shortWide(buf.data(), static_cast<size_t>(written));
		return WideToAsciiIfPure(shortWide, asciiDir);
	}
#endif

	std::string JoinAsciiPath(const std::string& dir, const std::string& leaf)
	{
		if (dir.empty())
			return leaf;
		const char back = dir.back();
#ifdef _WIN32
		const char sep = '\\';
#else
		const char sep = '/';
#endif
		if (back == '\\' || back == '/')
			return dir + leaf;
		return dir + sep + leaf;
	}

	bool TryMakeInPlaceAsciiPath(const std::string& statePath, std::string& asciiInPlace)
	{
		asciiInPlace.clear();
#ifdef _WIN32
		const std::wstring widePath = Utf8PathToWide(statePath);
		std::wstring wideParent;
		std::wstring wideLeaf;
		if (!SplitWideParentAndLeaf(widePath, wideParent, wideLeaf))
			return false;
		std::string asciiLeaf;
		if (!WideToAsciiIfPure(wideLeaf, asciiLeaf))
			return false;
		std::string asciiParentShort;
		if (!TryShortAsciiDir(wideParent, asciiParentShort))
			return false;
		const std::string candidate = JoinAsciiPath(asciiParentShort, asciiLeaf);
		if (candidate.size() + 16u >= MAX_PATH)
			return false;
		asciiInPlace = candidate;
		return true;
#else
		(void)statePath;
		return false;
#endif
	}

	void OpenUtf8Input(std::ifstream& in, const std::string& path)
	{
#if defined(_WIN32) && defined(_MSC_VER)
		const std::wstring wide = Utf8PathToWide(path);
		if (!wide.empty())
			in.open(wide.c_str(), std::ios::in);
#else
		in.open(path.c_str(), std::ios::in);
#endif
	}

	void OpenUtf8BinaryInput(std::ifstream& in, const std::string& path)
	{
#if defined(_WIN32) && defined(_MSC_VER)
		const std::wstring wide = Utf8PathToWide(path);
		if (!wide.empty())
			in.open(wide.c_str(), std::ios::in | std::ios::binary);
#else
		in.open(path.c_str(), std::ios::in | std::ios::binary);
#endif
	}

	void OpenUtf8OutputTrunc(std::ofstream& out, const std::string& path)
	{
#if defined(_WIN32) && defined(_MSC_VER)
		const std::wstring wide = Utf8PathToWide(path);
		if (!wide.empty())
			out.open(wide.c_str(), std::ios::out | std::ios::trunc);
#else
		out.open(path.c_str(), std::ios::out | std::ios::trunc);
#endif
	}

	void OpenUtf8BinaryOutputTrunc(std::ofstream& out, const std::string& path)
	{
#if defined(_WIN32) && defined(_MSC_VER)
		const std::wstring wide = Utf8PathToWide(path);
		if (!wide.empty())
			out.open(wide.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
#else
		out.open(path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
#endif
	}

	void DeleteUtf8File(const std::string& path)
	{
#ifdef _WIN32
		const std::wstring wide = Utf8PathToWide(path);
		if (!wide.empty())
			::DeleteFileW(wide.c_str());
#else
		std::remove(path.c_str());
#endif
	}

	bool Utf8FileExists(const std::string& path)
	{
#ifdef _WIN32
		const std::wstring wide = Utf8PathToWide(path);
		if (wide.empty())
			return false;
		const DWORD attrs = ::GetFileAttributesW(wide.c_str());
		return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
		std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
		return in.is_open();
#endif
	}

	bool ReplaceUtf8File(const std::string& tmpPath, const std::string& dstPath)
	{
#ifdef _WIN32
		const std::wstring wideTmp = Utf8PathToWide(tmpPath);
		const std::wstring wideDst = Utf8PathToWide(dstPath);
		if (wideTmp.empty() || wideDst.empty())
			return false;
		if (!::MoveFileExW(wideTmp.c_str(), wideDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			const DWORD err = ::GetLastError();
			::DeleteFileW(wideTmp.c_str());
			::SetLastError(err);
			return false;
		}
		return true;
#else
		if (std::rename(tmpPath.c_str(), dstPath.c_str()) != 0)
		{
			std::remove(tmpPath.c_str());
			return false;
		}
		return true;
#endif
	}

	bool ReadStreamBytes(std::ifstream& in, std::vector<char>& bytes)
	{
		bytes.clear();
		if (!in.is_open())
			return false;
		char chunk[4096];
		while (in.read(chunk, sizeof(chunk)) || in.gcount() > 0)
		{
			const std::streamsize got = in.gcount();
			if (got > 0)
				bytes.insert(bytes.end(), chunk, chunk + static_cast<size_t>(got));
			if (in.eof())
				break;
			if (in.bad())
				return false;
		}
		return !in.bad();
	}

	bool ReadBytesUtf8(const std::string& path, std::vector<char>& bytes)
	{
		std::ifstream in;
		OpenUtf8BinaryInput(in, path);
		return ReadStreamBytes(in, bytes);
	}

	bool WriteBytesUtf8Atomic(
		const std::string& statePath,
		const std::vector<char>& bytes,
		std::string& error)
	{
		const std::string temporaryPath = statePath + ".display.tmp";
		std::ofstream output;
		OpenUtf8BinaryOutputTrunc(output, temporaryPath);
		if (!output.is_open() || !output.good())
		{
			error = "cannot open display recovery temporary state '" +
				temporaryPath + "'";
			return false;
		}
		if (!bytes.empty())
			output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		output.flush();
		const bool flushed = output.good();
		output.close();
		if (!flushed || !output)
		{
			DeleteUtf8File(temporaryPath);
			error = "cannot write display recovery state '" + temporaryPath + "'";
			return false;
		}
		if (!ReplaceUtf8File(temporaryPath, statePath))
		{
#ifdef _WIN32
			const DWORD code = ::GetLastError();
			error = "cannot commit display recovery state (Windows error " +
				std::to_string(code) + ")";
#else
			error = "cannot commit display recovery state";
#endif
			return false;
		}
		return true;
	}

	void DeleteAsciiFile(const std::string& path)
	{
#ifdef _WIN32
		::DeleteFileA(path.c_str());
#else
		std::remove(path.c_str());
#endif
	}

	bool AsciiFileExists(const std::string& path)
	{
#ifdef _WIN32
		const DWORD attrs = ::GetFileAttributesA(path.c_str());
		return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
		std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
		return in.is_open();
#endif
	}

	bool ReadAsciiFileBytes(const std::string& path, std::vector<char>& bytes)
	{
		std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
		return ReadStreamBytes(in, bytes);
	}

	bool WriteAsciiFileBytes(const std::string& path, const std::vector<char>& bytes)
	{
		std::ofstream out(path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
		if (!out.is_open() || !out.good())
			return false;
		if (!bytes.empty())
			out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
		out.flush();
		const bool ok = out.good();
		out.close();
		return ok && !out.fail();
	}

	struct StagingFileGuard
	{
		std::string path;
		~StagingFileGuard()
		{
			if (path.empty())
				return;
			const std::string tmpPath = path + ".display.tmp";
			DeleteAsciiFile(path);
			DeleteAsciiFile(tmpPath);
		}
	};

	bool ChooseAsciiStagingPath(const std::string& statePath, std::string& stagePath)
	{
		stagePath.clear();
		static std::atomic<uint64_t> s_stageSeq{ 0 };
		const uint64_t seq = s_stageSeq.fetch_add(1, std::memory_order_relaxed) + 1u;
#ifdef _WIN32
		const unsigned long pid = static_cast<unsigned long>(::GetCurrentProcessId());
#else
		const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
		const std::string leaf = "vp-disp-stage-" + std::to_string(pid) + "-" +
			std::to_string(seq) + ".state";

		std::vector<std::string> candidateDirs;
#ifdef _WIN32
		auto addCandidate = [&](const std::string& dir) {
			if (dir.empty() || !IsAsciiPath(dir))
				return;
			for (const std::string& existing : candidateDirs)
			{
				if (existing == dir)
					return;
			}
			candidateDirs.push_back(dir);
		};

		const std::wstring widePath = Utf8PathToWide(statePath);
		std::wstring wideParent;
		std::wstring wideLeaf;
		if (SplitWideParentAndLeaf(widePath, wideParent, wideLeaf))
		{
			std::string shortParent;
			if (TryShortAsciiDir(wideParent, shortParent))
				addCandidate(shortParent);
		}

		wchar_t tempBuf[MAX_PATH + 1] = {};
		const DWORD tempLen = ::GetTempPathW(MAX_PATH + 1, tempBuf);
		if (tempLen > 0 && tempLen <= MAX_PATH)
		{
			const std::wstring wideTemp(tempBuf, static_cast<size_t>(tempLen));
			std::string shortTemp;
			if (TryShortAsciiDir(wideTemp, shortTemp) || WideToAsciiIfPure(wideTemp, shortTemp))
				addCandidate(shortTemp);
		}

		wchar_t winBuf[MAX_PATH + 1] = {};
		const UINT winLen = ::GetWindowsDirectoryW(winBuf, MAX_PATH + 1);
		if (winLen > 0 && winLen <= MAX_PATH)
		{
			std::wstring wideWinTemp(winBuf, static_cast<size_t>(winLen));
			if (!wideWinTemp.empty() && wideWinTemp.back() != L'\\' && wideWinTemp.back() != L'/')
				wideWinTemp.push_back(L'\\');
			wideWinTemp += L"Temp";
			std::string asciiWinTemp;
			if (TryShortAsciiDir(wideWinTemp, asciiWinTemp) || WideToAsciiIfPure(wideWinTemp, asciiWinTemp))
				addCandidate(asciiWinTemp);
		}
#else
		(void)statePath;
		candidateDirs.push_back("/tmp");
#endif

		for (const std::string& dir : candidateDirs)
		{
			const std::string candidate = JoinAsciiPath(dir, leaf);
			if (!IsAsciiPath(candidate))
				continue;
#ifdef _WIN32
			if (candidate.size() + 16u >= MAX_PATH)
				continue;
#endif
			const std::string probeTmp = candidate + ".display.tmp";
			std::ofstream probe(probeTmp.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
			if (!probe.is_open() || !probe.good())
				continue;
			probe.close();
			DeleteAsciiFile(probeTmp);
			DeleteAsciiFile(candidate);
			stagePath = candidate;
			return true;
		}
		return false;
	}

	bool ReadRecoveryUtf8(const std::string& statePath, std::string& encoded)
	{
		encoded.clear();
		std::ifstream in;
		OpenUtf8Input(in, statePath);
		if (!in.is_open())
			return false;
		std::string line;
		while (std::getline(in, line))
		{
			std::string key;
			std::string value;
			if (ReadStateEntry(line, key, value) && key == kDisplayRecoveryKey && !value.empty())
			{
				encoded = value;
				return true;
			}
		}
		return false;
	}
}

namespace Vpv
{
	namespace DisplayTopologyPolicy
	{
		double CanonicalRefreshRateHz(double rate)
		{
			if (!(rate > 0.0) || !std::isfinite(rate))
				return rate;
			const double n = std::floor(rate * 1.001 + 0.5);
			if (n < 11.0)
				return rate;
			const double fractional = n * 1000.0 / 1001.0;
			if (std::abs(rate - fractional) >= 0.01)
				return rate;
			return std::floor(fractional * 1000.0 + 0.5) / 1000.0;
		}

		bool IsMaximumModeCandidate(const DisplayModeCandidate& mode, bool fixes)
		{
			return mode.bitsPerPixel >= 32 && mode.width != 0 && mode.height != 0 &&
				mode.refreshHz != 0 && (!fixes || !mode.interlaced);
		}

		bool DisplayModeRanksAbove(
			const DisplayModeCandidate& candidate,
			const DisplayModeCandidate& best,
			bool fixes)
		{
			const uint64_t area = static_cast<uint64_t>(candidate.width) * candidate.height;
			const uint64_t bestArea = static_cast<uint64_t>(best.width) * best.height;
			if (!fixes)
			{
				return candidate.refreshHz > best.refreshHz ||
					(candidate.refreshHz == best.refreshHz && area > bestArea);
			}
			return area > bestArea ||
				(area == bestArea && candidate.refreshHz > best.refreshHz);
		}

		bool FitsNativeMode(
			const DisplayModeCandidate& mode,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes)
		{
			if (!fixes || nativeWidth == 0 || nativeHeight == 0)
				return true;
			return mode.width <= nativeWidth && mode.height <= nativeHeight;
		}

		bool DisplayModeRanksAboveNative(
			const DisplayModeCandidate& candidate,
			const DisplayModeCandidate& best,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes)
		{
			if (fixes && nativeWidth != 0 && nativeHeight != 0)
			{
				const bool candidateNative =
					candidate.width == nativeWidth && candidate.height == nativeHeight;
				const bool bestNative =
					best.width == nativeWidth && best.height == nativeHeight;
				if (candidateNative != bestNative)
					return candidateNative;
			}
			return DisplayModeRanksAbove(candidate, best, fixes);
		}

		int ChooseMaximumMode(
			const std::vector<DisplayModeCandidate>& modes,
			uint32_t nativeWidth,
			uint32_t nativeHeight,
			bool fixes)
		{
			for (int pass = 0; pass < 2; ++pass)
			{
				const bool restrict = pass == 0;
				int bestIndex = -1;
				for (size_t i = 0; i < modes.size(); ++i)
				{
					const DisplayModeCandidate& mode = modes[i];
					if (!IsMaximumModeCandidate(mode, fixes))
						continue;
					if (restrict && !FitsNativeMode(mode, nativeWidth, nativeHeight, fixes))
						continue;
					if (bestIndex < 0 || DisplayModeRanksAboveNative(
						mode,
						modes[static_cast<size_t>(bestIndex)],
						restrict ? nativeWidth : 0u,
						restrict ? nativeHeight : 0u,
						fixes))
					{
						bestIndex = static_cast<int>(i);
					}
				}
				if (bestIndex >= 0 || !fixes || nativeWidth == 0 || nativeHeight == 0)
					return bestIndex;
			}
			return -1;
		}

		bool ApplyMaximumDisplayModePolicy(
			const DISPLAYCONFIG_PATH_INFO& path,
			const std::wstring& device,
			std::string& error)
		{
			const bool fixes = CaptureDisplayFixes::Enabled();
			std::vector<DEVMODEW> enumerated;
			std::vector<DisplayModeCandidate> candidates;
			for (DWORD index = 0;; ++index)
			{
				DEVMODEW candidate = {};
				candidate.dmSize = sizeof(candidate);
				if (!EnumDisplaySettingsExW(device.c_str(), index, &candidate, 0))
					break;
				enumerated.push_back(candidate);
				DisplayModeCandidate described;
				described.width = candidate.dmPelsWidth;
				described.height = candidate.dmPelsHeight;
				described.refreshHz = candidate.dmDisplayFrequency;
				described.bitsPerPixel = candidate.dmBitsPerPel;
				described.interlaced = (candidate.dmDisplayFlags & DM_INTERLACED) != 0;
				candidates.push_back(described);
			}
			uint32_t nativeWidth = 0;
			uint32_t nativeHeight = 0;
			const bool nativeKnown =
				fixes && QueryTargetNativeSize(path, nativeWidth, nativeHeight);
			if (!nativeKnown)
				nativeWidth = nativeHeight = 0;
			const int chosen = ChooseMaximumMode(candidates, nativeWidth, nativeHeight, fixes);
			const bool found = chosen >= 0;
			DEVMODEW best = found ? enumerated[static_cast<size_t>(chosen)] : DEVMODEW{};
			if (!found ||
				ChangeDisplaySettingsExW(device.c_str(), &best, nullptr, CDS_TEST, nullptr) !=
					DISP_CHANGE_SUCCESSFUL ||
				ChangeDisplaySettingsExW(device.c_str(), &best, nullptr, 0, nullptr) !=
					DISP_CHANGE_SUCCESSFUL)
			{
				error = "cannot apply maximum compatible display mode";
				return false;
			}
			DebugLog::Log(
				"Display maximum mode applied: device=%S resolution=%lux%lu refresh=%luHz "
				"native=%ux%u%s",
				device.c_str(), best.dmPelsWidth, best.dmPelsHeight,
				best.dmDisplayFrequency, nativeWidth, nativeHeight,
				nativeKnown ? "" : " (unknown)");
			return true;
		}

		bool HasPendingRecovery(const std::string& statePath)
		{
			std::string encoded;
			return ReadRecoveryUtf8(statePath, encoded);
		}

		bool RestorePending(
			const std::string& statePath,
			const char* reason,
			bool& restored,
			std::string& error)
		{
			restored = false;
			error.clear();
			const char* const safeReason = reason ? reason : "unspecified";
			if (!HasPendingRecovery(statePath))
				return true;
			if (IsAsciiPath(statePath))
				return DisplayTopologySession::RestorePending(statePath, safeReason, restored, error);

			std::string asciiInPlace;
			if (TryMakeInPlaceAsciiPath(statePath, asciiInPlace))
				return DisplayTopologySession::RestorePending(asciiInPlace, safeReason, restored, error);

			std::vector<char> originalBytes;
			if (!ReadBytesUtf8(statePath, originalBytes))
			{
				error = "cannot read display recovery state '" + statePath + "'";
				return false;
			}

			std::string stagePath;
			if (!ChooseAsciiStagingPath(statePath, stagePath))
			{
				error = "cannot allocate ASCII staging path for display recovery state";
				return false;
			}
			StagingFileGuard stageGuard{ stagePath };
			if (!WriteAsciiFileBytes(stagePath, originalBytes))
			{
				error = "cannot write display recovery staging state '" + stagePath + "'";
				return false;
			}

			const bool ok = DisplayTopologySession::RestorePending(stagePath, safeReason, restored, error);
			if (ok && restored)
			{
				std::vector<char> updatedBytes;
				if (!ReadAsciiFileBytes(stagePath, updatedBytes))
				{
					error = "cannot read updated display recovery staging state";
					restored = false;
					return false;
				}
				if (!WriteBytesUtf8Atomic(statePath, updatedBytes, error))
				{
					restored = false;
					return false;
				}
			}
			return ok;
		}

		bool BeginTargetOnly(
			const std::wstring& friendlyName,
			const std::string& statePath,
			std::string& error)
		{
			error.clear();
			if (friendlyName.empty())
			{
				error = "target-only display session requires fullscreen_monitor_name";
				return false;
			}
			if (IsAsciiPath(statePath))
				return DisplayTopologySession::BeginTargetOnly(friendlyName, statePath, error);

			const std::string probeTmpPath = statePath + ".display.tmp";
			{
				std::ofstream probe;
				OpenUtf8BinaryOutputTrunc(probe, probeTmpPath);
				if (!probe.is_open() || !probe.good())
				{
					error = "cannot open display recovery temporary state '" + probeTmpPath + "'";
					return false;
				}
				probe.flush();
				const bool probeOk = probe.good();
				probe.close();
				DeleteUtf8File(probeTmpPath);
				if (!probeOk)
				{
					error = "cannot open display recovery temporary state '" + probeTmpPath + "'";
					return false;
				}
			}

			std::string asciiInPlace;
			if (TryMakeInPlaceAsciiPath(statePath, asciiInPlace))
				return DisplayTopologySession::BeginTargetOnly(friendlyName, asciiInPlace, error);

			const bool hadExistingState = Utf8FileExists(statePath);
			std::vector<char> initialBytes;
			if (hadExistingState && !ReadBytesUtf8(statePath, initialBytes))
			{
				error = "cannot read display recovery state '" + statePath + "'";
				return false;
			}

			std::string stagePath;
			if (!ChooseAsciiStagingPath(statePath, stagePath))
			{
				error = "cannot allocate ASCII staging path for display recovery state";
				return false;
			}
			StagingFileGuard stageGuard{ stagePath };
			if (hadExistingState && !WriteAsciiFileBytes(stagePath, initialBytes))
			{
				error = "cannot write display recovery staging state '" + stagePath + "'";
				return false;
			}

			const bool ok = DisplayTopologySession::BeginTargetOnly(friendlyName, stagePath, error);
			const bool stageExists = AsciiFileExists(stagePath);
			std::vector<char> stagedBytes;
			const bool stageReadOk = stageExists && ReadAsciiFileBytes(stagePath, stagedBytes);
			const bool stageChanged = stageReadOk && (!hadExistingState || stagedBytes != initialBytes);

			if (ok || stageChanged)
			{
				if (!stageReadOk)
				{
					const std::string readErr = "cannot read display recovery staging state";
					if (ok)
					{
						bool rollbackRestored = false;
						std::string rollbackError;
						DisplayTopologySession::RestorePending(
							stagePath, "target-only-state-commit-failure", rollbackRestored, rollbackError);
						error = rollbackError.empty() ? readErr : (readErr + "; restore: " + rollbackError);
						return false;
					}
					error = error.empty() ? readErr : (error + "; " + readErr);
					return false;
				}

				std::string commitError;
				if (!WriteBytesUtf8Atomic(statePath, stagedBytes, commitError))
				{
					if (ok)
					{
						bool rollbackRestored = false;
						std::string rollbackError;
						DisplayTopologySession::RestorePending(
							stagePath, "target-only-state-commit-failure", rollbackRestored, rollbackError);
						error = rollbackError.empty() ? commitError : (commitError + "; restore: " + rollbackError);
						return false;
					}
					error = error.empty() ? commitError : (error + "; " + commitError);
					return false;
				}
			}
			return ok;
		}

		bool RecoverDisplayTopologyStartupPolicy(
			const std::string& statePath,
			const char* reason,
			const char* recoveryKey,
			const std::function<bool(std::string&)>& readRecovery,
			const std::function<bool(const std::string&, std::string&, LONG&)>& tryAllowChanges,
			const std::function<bool(const std::string&, std::string&)>& quarantineRecord,
			bool& restored,
			bool& quarantined,
			std::string& error)
		{
			restored = false;
			quarantined = false;
			error.clear();
			std::string exactError;
			if (Vpv::DisplayTopologyPolicy::RestorePending(statePath, reason, restored, exactError) && restored)
				return true;

			std::string encoded;
			if (!readRecovery(encoded))
			{
				if (exactError.empty())
					return true;
				error = exactError;
				return false;
			}

			std::string fallback = "none";
			std::string decodeError;
			LONG result = ERROR_SUCCESS;
			if (tryAllowChanges(encoded, decodeError, result))
			{
				fallback = "allow-changes";
			}
			else if (decodeError.empty())
			{
				// VPV-FALLBACK display-topology-recovery: pre-renderer startup Win32 DisplayConfig recovery diagnostic
				DebugLog::Log(
					"Display topology startup fallback: allow-changes failed windows_error=%ld",
					result);
				result = SetDisplayConfig(
					0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
				if (result == ERROR_SUCCESS)
					fallback = "extend";
				else
					// VPV-FALLBACK display-topology-recovery: pre-renderer startup Win32 DisplayConfig recovery diagnostic
					DebugLog::Log(
						"Display topology startup fallback: extend failed windows_error=%ld",
						result);
			}

			SYSTEMTIME now = {};
			GetLocalTime(&now);
			char stamp[32];
			snprintf(stamp, sizeof(stamp), "%04u%02u%02u-%02u%02u%02u",
				now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
			const std::string quarantineKey =
				std::string(recoveryKey) + ".quarantined-" + stamp;
			std::string quarantineError;
			quarantined = quarantineRecord(quarantineKey, quarantineError);
			restored = fallback != "none";
			error = exactError;
			if (!decodeError.empty())
				error = error.empty() ? decodeError : (error + "; " + decodeError);
			if (!quarantineError.empty())
				error = error.empty() ? ("quarantine: " + quarantineError) : (error + "; quarantine: " + quarantineError);
			// VPV-FALLBACK display-topology-recovery: pre-renderer startup Win32 DisplayConfig recovery diagnostic
			DebugLog::Log(
				"Display topology startup recovery: reason=%s exact=failed fallback=%s "
				"quarantined=%d key=%s error=%s",
				reason, fallback.c_str(), quarantined ? 1 : 0,
				quarantineKey.c_str(), error.c_str());
			return restored;
		}

		bool RecoverPendingAtStartup(
			const std::string& statePath,
			const char* reason,
			bool& restored,
			bool& quarantined,
			std::string& error)
		{
			auto readRecovery = [&](std::string& encoded) {
				return ReadRecoveryUtf8(statePath, encoded);
			};
			auto tryAllowChanges = [](const std::string& encoded, std::string& decErr, LONG& status) {
				decErr.clear();
				status = ERROR_SUCCESS;
				// Wire format matches DisplayTopologySession.cpp (display_recovery.v1, VPR1 + FNV-1a checksum).
				constexpr uint32_t kRecoveryMagic = 0x31525056u; // "VPR1"
				struct RecoveryHeader
				{
					uint32_t magic;
					uint32_t version;
					uint32_t pathSize;
					uint32_t modeSize;
					uint32_t pathCount;
					uint32_t modeCount;
					uint32_t checksum;
				};
				auto hexDigit = [](char c) -> int {
					if (c >= '0' && c <= '9') return c - '0';
					if (c >= 'a' && c <= 'f') return c - 'a' + 10;
					if (c >= 'A' && c <= 'F') return c - 'A' + 10;
					return -1;
				};
				if (encoded.empty() || (encoded.size() % 2) != 0)
				{
					decErr = "display recovery record is not valid hexadecimal data";
					return false;
				}
				std::vector<uint8_t> bytes(encoded.size() / 2);
				for (size_t i = 0; i < bytes.size(); ++i)
				{
					const int hi = hexDigit(encoded[i * 2]);
					const int lo = hexDigit(encoded[i * 2 + 1]);
					if (hi < 0 || lo < 0)
					{
						decErr = "display recovery record is not valid hexadecimal data";
						return false;
					}
					bytes[i] = static_cast<uint8_t>((hi << 4) | lo);
				}
				if (bytes.size() < sizeof(RecoveryHeader))
				{
					decErr = "display recovery record is truncated";
					return false;
				}
				RecoveryHeader header{};
				std::memcpy(&header, bytes.data(), sizeof(header));
				if (header.magic != kRecoveryMagic || header.version != 1 ||
					header.pathSize != sizeof(DISPLAYCONFIG_PATH_INFO) ||
					header.modeSize != sizeof(DISPLAYCONFIG_MODE_INFO))
				{
					decErr = "display recovery record version or structure size is incompatible";
					return false;
				}
				const size_t payloadAvail = bytes.size() - sizeof(header);
				if (header.pathCount == 0 ||
					header.pathCount > payloadAvail / header.pathSize ||
					header.modeCount > payloadAvail / header.modeSize)
				{
					decErr = "display recovery record length is invalid";
					return false;
				}
				const size_t pathBytes = static_cast<size_t>(header.pathCount) * header.pathSize;
				const size_t modeBytes = static_cast<size_t>(header.modeCount) * header.modeSize;
				if (pathBytes > payloadAvail || modeBytes > payloadAvail - pathBytes ||
					pathBytes + modeBytes != payloadAvail)
				{
					decErr = "display recovery record length is invalid";
					return false;
				}
				// FNV-1a 32-bit checksum over the payload matching DisplayTopologySession::Checksum.
				uint32_t hash = 2166136261u;
				const uint8_t* const payload = bytes.data() + sizeof(header);
				for (size_t i = 0; i < payloadAvail; ++i)
				{
					hash ^= payload[i];
					hash *= 16777619u;
				}
				if (hash != header.checksum)
				{
					decErr = "display recovery record checksum failed";
					return false;
				}
				std::vector<DISPLAYCONFIG_PATH_INFO> paths(header.pathCount);
				std::vector<DISPLAYCONFIG_MODE_INFO> modes(header.modeCount);
				std::memcpy(paths.data(), payload, pathBytes);
				if (modeBytes > 0)
					std::memcpy(modes.data(), payload + pathBytes, modeBytes);
				// Decode succeeded: leave decErr empty so RecoverDisplayTopologyStartupPolicy
				// falls through to SDC_TOPOLOGY_EXTEND if SDC_ALLOW_CHANGES fails.
				status = SetDisplayConfig(
					static_cast<UINT32>(paths.size()),
					paths.data(),
					static_cast<UINT32>(modes.size()),
					modes.empty() ? nullptr : modes.data(),
					SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
				return status == ERROR_SUCCESS;
			};
			auto quarantineRecord = [&](const std::string& qKey, std::string& qErr) {
				std::vector<std::string> lines;
				std::string quarantinedValue;
				{
					std::ifstream in;
					OpenUtf8Input(in, statePath);
					std::string line;
					while (std::getline(in, line))
					{
						std::string k, v;
						if (ReadStateEntry(line, k, v) && k == kDisplayRecoveryKey)
						{
							quarantinedValue = v;
							continue;
						}
						lines.push_back(line);
					}
				}
				if (lines.empty())
					lines.push_back("# Managed by VideoProcessor.");
				if (!quarantinedValue.empty())
					lines.push_back(qKey + ": " + quarantinedValue);
				const std::string tmpPath = statePath + ".tmp";
				{
					std::ofstream out;
					OpenUtf8OutputTrunc(out, tmpPath);
					if (!out)
					{
						qErr = "cannot write quarantined state file";
						return false;
					}
					for (const std::string& l : lines)
						out << l << "\n";
					out.flush();
					if (!out)
					{
						out.close();
						DeleteUtf8File(tmpPath);
						qErr = "cannot flush quarantined state file";
						return false;
					}
				}
				if (!ReplaceUtf8File(tmpPath, statePath))
				{
					DeleteUtf8File(tmpPath);
					qErr = "cannot replace state file during quarantine";
					return false;
				}
				return true;
			};
			return RecoverDisplayTopologyStartupPolicy(
				statePath,
				reason,
				kDisplayRecoveryKey,
				readRecovery,
				tryAllowChanges,
				quarantineRecord,
				restored,
				quarantined,
				error);
		}

		bool ActivateInactiveDisplayTargetPolicy(
			const DISPLAYCONFIG_PATH_INFO& selected,
			const std::wstring& friendlyName,
			const std::string& statePath,
			const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, LONG&)>& applyFallback,
			const std::function<bool()>& waitForOnlyTarget,
			const std::function<bool(DISPLAYCONFIG_PATH_INFO&)>& querySingleActivePath,
			const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, std::string&)>& applyMaximumMode,
			std::string& error)
		{
			DISPLAYCONFIG_PATH_INFO path = selected;
			path.flags |= DISPLAYCONFIG_PATH_ACTIVE;
			path.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
			path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
			LONG result = ERROR_SUCCESS;
			const UINT32 supplied = SDC_TOPOLOGY_SUPPLIED | SDC_ALLOW_PATH_ORDER_CHANGES;
			bool applied = SetDisplayConfig(1, &path, 0, nullptr,
				SDC_VALIDATE | supplied) == ERROR_SUCCESS &&
				(result = SetDisplayConfig(1, &path, 0, nullptr,
					SDC_APPLY | supplied)) == ERROR_SUCCESS;
			if (!applied)
				applied = applyFallback(path, result);
			if (!applied || !waitForOnlyTarget())
			{
				error = applied ?
					"configured inactive target did not become the only active display" :
					"SetDisplayConfig could not activate the inactive target (Windows error " +
						std::to_string(result) + ")";
				bool restored = false;
				std::string restoreError;
				Vpv::DisplayTopologyPolicy::RestorePending(
					statePath, "target-only-inactive-activation-failure", restored, restoreError);
				if (!restoreError.empty())
					error += "; restore: " + restoreError;
				return false;
			}
			DISPLAYCONFIG_PATH_INFO activatedPath = {};
			if (!querySingleActivePath(activatedPath))
			{
				error = "cannot read the activated target's display path";
				bool restored = false;
				std::string restoreError;
				Vpv::DisplayTopologyPolicy::RestorePending(
					statePath, "target-only-inactive-query-failure", restored, restoreError);
				if (!restoreError.empty())
					error += "; restore: " + restoreError;
				return false;
			}
			std::string maximumModeError;
			if (!applyMaximumMode(activatedPath, maximumModeError))
			{
				error = maximumModeError;
				bool restored = false;
				std::string restoreError;
				Vpv::DisplayTopologyPolicy::RestorePending(
					statePath, "target-only-maximum-mode-failure", restored, restoreError);
				if (!restoreError.empty())
					error += "; restore: " + restoreError;
				return false;
			}
			DebugLog::Log("Target-only display topology active: target='%S' "
				"activated_from_inactive=1 recovery_pending=1", friendlyName.c_str());
			return true;
		}
	}
}
