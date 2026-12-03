// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V tests split out of Bill's ConfigEditorCoreTests.cpp by tools/m2/move_tests.py.
#include "pch.h"

#include <ConfigEditorCore.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/drive/led_compensation/VpvDynamicDriveSection.h>
#include <ConfigFile.h>
#include <ConfigurationIdentity.h>
#include <ConfigurationApplyPolicy.h>
#include <RendererResetPolicy.h>
#include "CppUnitTest.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	std::wstring MakeTemporaryConfigPath(const wchar_t* prefix)
	{
		wchar_t directory[MAX_PATH] = {};
		if (GetTempPathW(ARRAYSIZE(directory), directory) == 0)
			return {};
		wchar_t path[MAX_PATH] = {};
		if (GetTempFileNameW(directory, prefix, 0, path) == 0)
			return {};
		DeleteFileW(path);
		return path;
	}

	struct ScopedTempDirW
	{
		std::wstring dir;
		explicit ScopedTempDirW(const wchar_t* prefix)
		{
			dir = MakeTemporaryConfigPath(prefix);
			Assert::IsFalse(dir.empty());
			Assert::IsTrue(CreateDirectoryW(dir.c_str(), nullptr) != FALSE);
		}
		~ScopedTempDirW()
		{
			WIN32_FIND_DATAW fd{};
			HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
			if (h != INVALID_HANDLE_VALUE)
			{
				do
				{
					if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0)
						DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
				} while (FindNextFileW(h, &fd));
				FindClose(h);
			}
			RemoveDirectoryW(dir.c_str());
		}
		std::wstring Child(const wchar_t* name) const { return dir + L"\\" + name; }
	};

	void WriteBytes(const std::wstring& path, const std::string& text)
	{
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		output.write(text.data(), static_cast<std::streamsize>(text.size()));
	}

	std::string ReadBytes(const std::wstring& path)
	{
		std::ifstream input(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(input),
			std::istreambuf_iterator<char>());
	}

	std::wstring ToWide(const std::string& s)
	{
		return std::wstring(s.begin(), s.end());
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(ConfigEditorCoreTestsVpv)
	{
	public:

		// Bug hunt 2 2026-10-17 ("Dynamic Drive"): a file that spells the LED
		// section [dynamic_drive.*] is read and edited there - never migrated
		// to, or duplicated as, [led_drive.*]. A fresh file gets
		// [led_drive.default]; with both present [led_drive.*] is used (VP's
		// precedence). In Stage C, [dynamic_drive.*] lives in sibling vpv.cfg
		// and saves via Vpv::SidecarConfig::SaveDocument while Bill's SaveSafely
		// stays strictly pure Bill.
		TEST_METHOD(DynamicDriveAliasSectionIsEditedInPlace)
		{
			const std::wstring targetPath = L"Z:\\target-only\\vpv.cfg";
			{
				ScopedTempDirW tmp(L"vdd");
				const std::wstring path = tmp.Child(L"vpv.cfg");
				WriteBytes(path, "[Dynamic_Drive.Default]\r\nenabled: true # mine\r\n"
					"[projector.Default]\r\nport: COM1\r\n");
				ConfigEditorCore::ConfigDocument document;
				std::wstring werror;
				Assert::IsTrue(document.Load(path, werror), werror.c_str());
				const std::string stored = Vpv::ConfigAlias::StoredSection(document, "led_drive.default");
				Assert::AreEqual(std::string("dynamic_drive.default"), stored);
				Assert::AreEqual(std::string("true"), document.Get(stored.c_str(), "enabled"));
				Assert::IsTrue(document.SetKnown(stored, "enabled", "false"));
				Assert::IsTrue(document.SetKnown(stored, "led_btb_passthrough", "false"));
				Assert::IsFalse(document.AddSection(stored), L"the alias section already exists");
				Assert::IsTrue(document.RemoveKnown(stored, "led_btb_passthrough"));
				Assert::IsTrue(document.SetKnown(stored, "led_btb_passthrough", "false"));
				const std::string saved = document.Serialize();
				Assert::IsTrue(saved.find("[led_drive") == std::string::npos, L"no [led_drive] section was added");
				Assert::IsTrue(saved.find("[Dynamic_Drive.Default]\r\nenabled: false # mine\r\nled_btb_passthrough: false\r\n"
					"[projector.Default]") != std::string::npos, L"edited in place, in the alias section");

				// Negative control: Bill's untouched ConfigEditorCore::ValidateCandidate rejects [Dynamic_Drive.Default].
				std::wstring billErr;
				Assert::IsFalse(ConfigEditorCore::ValidateCandidate(document, billErr),
					L"negative control: Bill's untouched ConfigEditorCore must reject VP-V [Dynamic_Drive.Default]");

				std::string saveErr;
				Assert::IsTrue(Vpv::SidecarConfig::SaveDocument(document, saveErr), ToWide(saveErr).c_str());
				Assert::AreEqual(saved, ReadBytes(path));
				// Other sections are untouched by the alias.
				Assert::AreEqual(std::string("projector.default"), Vpv::ConfigAlias::StoredSection(document, "projector.default"));
			}
			{
				ConfigEditorCore::ConfigDocument document;
				document.LoadBytes(targetPath, "[vpv]\r\npipeline_original_pathway: off\r\n");
				const std::string stored = Vpv::ConfigAlias::StoredSection(document, "led_drive.default");
				Assert::AreEqual(std::string("led_drive.default"), stored);
				Assert::IsTrue(document.SetKnown(stored, "enabled", "true"));
				const std::string saved = document.Serialize();
				Assert::IsTrue(saved.find("[led_drive.default]\r\nenabled: true") != std::string::npos,
					L"a fresh file gets [led_drive.default]");
				Assert::IsTrue(saved.find("dynamic_drive") == std::string::npos);
			}
			{
				ConfigEditorCore::ConfigDocument document;
				document.LoadBytes(targetPath,
					"[led_drive.Default]\r\nenabled: false\r\n[dynamic_drive.Default]\r\nenabled: true\r\n");
				const std::string stored = Vpv::ConfigAlias::StoredSection(document, "led_drive.default");
				Assert::AreEqual(std::string("led_drive.default"), stored);
				Assert::AreEqual(std::string("false"), document.Get(stored.c_str(), "enabled"),
					L"[led_drive.*] takes precedence");
				Assert::IsTrue(document.SetKnown(stored, "led_floor", "90"));
				Assert::AreEqual(std::string("[led_drive.Default]\r\nenabled: false\r\nled_floor: 90\r\n"
					"[dynamic_drive.Default]\r\nenabled: true\r\n"), document.Serialize());
			}
		}

		// Stage C spec §7: sibling vpv.cfg round-trip via Bill's ConfigDocument + ConfigFile::Load,
		// non-destructive legacy migration leaving VideoProcessor.cfg byte-identical, single-authority
		// negative control, and invalid-value refusal preserving existing valid vpv.cfg untouched on disk.
		TEST_METHOD(SidecarVpvCfgMigrationRoundTripAndInvalidRejectionNegativeControls)
		{
			ScopedTempDirW tmp(L"vpvs");
			const std::wstring hostPathW = tmp.Child(L"VideoProcessor.cfg");
			const std::wstring vpvPathW = tmp.Child(L"vpv.cfg");
			const std::string hostPathA(hostPathW.begin(), hostPathW.end());
			const std::string vpvPathA(vpvPathW.begin(), vpvPathW.end());
			Assert::AreEqual(vpvPathW, Vpv::SidecarConfig::ResolveVpvConfigPathW(hostPathW));
			Assert::AreEqual(vpvPathA, Vpv::SidecarConfig::ResolveVpvConfigPath(hostPathA));

			const std::string legacyHostBytes =
				"[general]\r\n"
				"renderer: VP Renderer\r\n"
				"dv_tunnel_handoff: false\r\n"
				"[vpv]\r\n"
				"pipeline_original_pathway: off\r\n"
				"activity_toast: brief\r\n"
				"[ambient]\r\n"
				"mode: manual\r\n"
				"room: lit\r\n"
				"[led_drive.default]\r\n"
				"enabled: true\r\n"
				"led_floor: 95\r\n"
				"[calibration]\r\n"
				"settle_ms: 650\r\n"
				"[queue.Normal]\r\n"
				"queue_size: 32\r\n"
				"target_latency_ms: 250\r\n"
				"[vprenderer.Cinema]\r\n"
				"quality: high\r\n"
				"dejudder_strength: 0.35\r\n";
			WriteBytes(hostPathW, legacyHostBytes);

			// 1. Before vpv.cfg exists: LoadEffective falls back non-destructively to hostConfig.
			ConfigFile hostCfg;
			Assert::IsTrue(hostCfg.Load(hostPathA, ConfigFile::ReadPolicy::Fresh));
			ConfigFile effectiveBefore;
			bool usedFallback = false;
			std::string loadErr;
			Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(hostCfg, effectiveBefore, &usedFallback, &loadErr),
				ToWide(loadErr).c_str());
			Assert::IsTrue(usedFallback, L"LoadEffective must report legacy fallback when vpv.cfg is absent");
			std::string val;
			Assert::IsTrue(effectiveBefore.TryGetString("vprenderer.Cinema", "dejudder_strength", val) && val == "0.35");

			// 2. Non-destructive migration from VideoProcessor.cfg -> vpv.cfg via ConfigDocument + SaveDocument.
			ConfigEditorCore::ConfigDocument hostDoc;
			std::wstring docErr;
			Assert::IsTrue(hostDoc.Load(hostPathW, docErr), docErr.c_str());
			ConfigEditorCore::ConfigDocument vpvDoc;
			Assert::IsTrue(Vpv::SidecarConfig::MigrateFromHostDocument(hostDoc, vpvDoc),
				L"MigrateFromHostDocument must extract VP-V sections and keys");
			Assert::AreEqual(vpvPathW, vpvDoc.path);
			std::string saveErr;
			Assert::IsTrue(Vpv::SidecarConfig::SaveDocument(vpvDoc, saveErr), ToWide(saveErr).c_str());

			// VideoProcessor.cfg MUST remain 100% byte-identical (non-destructive).
			Assert::AreEqual(legacyHostBytes, ReadBytes(hostPathW),
				L"migration to vpv.cfg must never mutate VideoProcessor.cfg");
			const std::string savedVpvBytes = ReadBytes(vpvPathW);
			Assert::IsFalse(savedVpvBytes.empty());
			// Pure Bill keys (renderer, quality, queue_size) must NOT be copied into vpv.cfg.
			Assert::IsTrue(savedVpvBytes.find("quality:") == std::string::npos);
			Assert::IsTrue(savedVpvBytes.find("queue_size:") == std::string::npos);

			// Reload via Bill's untouched ConfigFile::Load and validate via Vpv::SidecarConfig::ValidateVpvConfig.
			ConfigFile reloadedVpv;
			Assert::IsTrue(reloadedVpv.Load(vpvPathA, ConfigFile::ReadPolicy::Fresh));
			std::string valErr;
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(reloadedVpv, valErr), ToWide(valErr).c_str());
			Assert::IsTrue(reloadedVpv.TryGetString("vpv", "activity_toast", val) && val == "brief");
			Assert::IsTrue(reloadedVpv.TryGetString("ambient", "room", val) && val == "lit");
			Assert::IsTrue(reloadedVpv.TryGetString("led_drive.default", "led_floor", val) && val == "95");
			Assert::IsTrue(reloadedVpv.TryGetString("calibration", "settle_ms", val) && val == "650");
			Assert::IsTrue(reloadedVpv.TryGetString("queue.Normal", "target_latency_ms", val) && val == "250");
			Assert::IsTrue(reloadedVpv.TryGetString("vprenderer.Cinema", "dejudder_strength", val) && val == "0.35");

			// 3. Single-authority negative control: mutate stale VP-V key in VideoProcessor.cfg after vpv.cfg exists.
			std::string mutatedHost = legacyHostBytes;
			const size_t pos = mutatedHost.find("dejudder_strength: 0.35");
			Assert::IsTrue(pos != std::string::npos);
			mutatedHost.replace(pos, 23, "dejudder_strength: 0.99");
			WriteBytes(hostPathW, mutatedHost);
			ConfigFile mutatedHostCfg;
			Assert::IsTrue(mutatedHostCfg.Load(hostPathA, ConfigFile::ReadPolicy::Fresh));
			ConfigFile effectiveAfter;
			usedFallback = true;
			Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(mutatedHostCfg, effectiveAfter, &usedFallback, &loadErr),
				ToWide(loadErr).c_str());
			Assert::IsFalse(usedFallback, L"once vpv.cfg exists, LoadEffective must not use legacy fallback");
			Assert::IsTrue(effectiveAfter.TryGetString("vprenderer.Cinema", "dejudder_strength", val) && val == "0.35",
				L"single-authority negative control: stale VideoProcessor.cfg edit must not override vpv.cfg");

			// 4. Invalid-value rejection negative controls: invalid saves MUST fail and leave valid vpv.cfg untouched on disk.
			const char* const invalidCandidates[] = {
				"[vpv]\nactivity_toast: bogus\n",
				"[vpv.camera]\ncamera_model: maybe\n",
				"[vpv.camra]\ncamera_model: on\n",
				"[ambient]\nmode: dim\n",
				"[led_drive.default]\nled_floor: 9999\n",
				"[calibration]\nsettle_ms: -5\n",
				"[vprenderer.Default]\ndejudder_strength: 2.5\n"
			};
			for (const char* badText : invalidCandidates)
			{
				ConfigEditorCore::ConfigDocument badDoc;
				badDoc.LoadBytes(vpvPathW, badText);
				std::string rejectErr;
				Assert::IsFalse(Vpv::SidecarConfig::SaveDocument(badDoc, rejectErr),
					(L"invalid vpv.cfg candidate must be rejected: " + ToWide(badText)).c_str());
				Assert::IsFalse(rejectErr.empty(), L"rejected SaveDocument must surface a non-empty error");
				Assert::AreEqual(savedVpvBytes, ReadBytes(vpvPathW),
					L"failed SaveDocument must leave pre-existing valid vpv.cfg bytes 100% untouched");
			}
		}
	};
}
