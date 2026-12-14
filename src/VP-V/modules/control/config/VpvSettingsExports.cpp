// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VpvRendererSettings.h"

#include <VP-V/core/VramUsers.h>

#include <algorithm>
#include <cstring>
#include <ostream>
#include <string>

namespace VpvRendererSettings
{
	void PutDvFidelity(std::ostream& o, const DvFidelity::Switches& f)
	{
		o << "dvFidelity.l1Authority=" << (f.l1Authority ? 1 : 0) << '\n';
		o << "dvFidelity.l1CieY=" << (f.l1CieY ? 1 : 0) << '\n';
		o << "dvFidelity.l3SceneMin=" << (f.l3SceneMin ? 1 : 0) << '\n';
		o << "dvFidelity.l9Primaries=" << (f.l9Primaries ? 1 : 0) << '\n';
		o << "dvFidelity.sceneRefreshReset=" << (f.sceneRefreshReset ? 1 : 0) << '\n';
		o << "dvFidelity.l5Bounds=" << (f.l5Bounds ? 1 : 0) << '\n';
		o << "dvFidelity.msWeight=" << (f.msWeight ? 1 : 0) << '\n';
		o << "dvFidelity.l8Targets=" << (f.l8Targets ? 1 : 0) << '\n';
		o << "dvFidelity.l8GamutMatch=" << (f.l8GamutMatch ? 1 : 0) << '\n';
		o << "dvFidelity.l254Level=" << (f.l254Level ? 1 : 0) << '\n';
		o << "dvFidelity.ictcpHue=" << (f.ictcpHue ? 1 : 0) << '\n';
		o << "dvFidelity.toneChroma=" << (f.toneChroma ? 1 : 0) << '\n';
		o << "dvFidelity.l11Whitepoint=" << (f.l11Whitepoint ? 1 : 0) << '\n';
		o << "dvFidelity.resyncRelatch=" << (f.resyncRelatch ? 1 : 0) << '\n';
	}
}

// Tests only: defined in LibplaceboVideoRenderer.cpp, which alone can see the
// renderer's settings struct.
std::string LibplaceboRendererSettingsDumpForTest(const char* configPath);
std::string LibplaceboRendererSettingsFingerprintForTest(const char* configPath);
bool LibplaceboRendererDescribeSettingsForTest(const char* configPath, std::string& out);

// The settings dump of a configuration file (every field of RendererSettings, then both effective
// fingerprints) for RendererSettingsIdentityTests; returns its length (0 = not loaded), copying at
// most size - 1 characters.
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboSettingsDumpForTest(const char* configPath, char* out, int size)
{
	try
	{
		const std::string dump = LibplaceboRendererSettingsDumpForTest(configPath);
		if (out && size > 0)
		{
			const size_t n = (std::min)(dump.size(), static_cast<size_t>(size - 1));
			memcpy(out, dump.data(), n);
			out[n] = 0;
		}
		return static_cast<int>(dump.size());
	}
	catch (...)
	{
		if (out && size > 0)
			out[0] = 0;
		return 0;
	}
}

// Tests only (planner Q4): the effective-settings fingerprint of a configuration file;
// returns its length (0 = not loaded), copying at most size - 1 characters.
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboSettingsFingerprintForTest(const char* configPath, char* out, int size)
{
	// Bug hunt 2026-10-17: no C++ exception may cross the DLL's C ABI.
	try
	{
		const std::string fingerprint = LibplaceboRendererSettingsFingerprintForTest(configPath);
		if (out && size > 0)
		{
			const size_t n = (std::min)(fingerprint.size(), static_cast<size_t>(size - 1));
			memcpy(out, fingerprint.data(), n);
			out[n] = 0;
		}
		return static_cast<int>(fingerprint.size());
	}
	catch (...)
	{
		if (out && size > 0)
			out[0] = 0;
		return 0;
	}
}

// Tests (owner 2026-10-14: the settings a configuration really activates):
// loads `configPath` through the renderer's own loader for an unknown source
// (the first profile applies) and writes key=value lines of the resulting
// settings - the renderer's and the de-judder matcher's (matcher.*). Returns the length, or -1.
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboDescribeSettingsForTest(const char* configPath, char* out, int outSize)
{
	try
	{
		std::string text;
		if (!LibplaceboRendererDescribeSettingsForTest(configPath, text))
			return -1;
		if (out && outSize > 0)
		{
			const size_t n = (std::min)(text.size(), static_cast<size_t>(outSize - 1));
			memcpy(out, text.data(), n);
			out[n] = '\0';
		}
		return static_cast<int>(text.size());
	}
	catch (...)
	{
		if (out && outSize > 0)
			out[0] = '\0';
		return -1;
	}
}

// Tests only: reads the renderer DLL's own VramUsers singleton counts so test-DLL callers
// observe the real renderer ledger rather than the test-DLL's separate static-lib copy.
// Returns 1 on success, 0 on null output pointers or error.
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboVramUsersCountsForTest(size_t* outUsers, size_t* outUnpopulated)
{
	if (!outUsers || !outUnpopulated)
		return 0;
	try
	{
		const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
		*outUsers = snap.users.size();
		*outUnpopulated = snap.unpopulated.size();
		return 1;
	}
	catch (...)
	{
		*outUsers = 0;
		*outUnpopulated = 0;
		return 0;
	}
}
