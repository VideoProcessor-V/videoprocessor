// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC W4 T1 (GEM-031 wiring, config-schema MUST-1, owner Q4): VpvRendererSettings::PostLoad itself (compiled into this
// test project) returns the host's chroma_upscaler override: on the Original pathway a saved one of Bill's five filters
// stays (nullptr = keep the host's), an unset / VP-only value becomes bicubic; on the VP-V pathway nothing is overridden.
#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/lib/InvalidChoiceNotice.h>
#include <VP-V/core/lib/RetiredChoiceNotice.h>
#include <VP-V/host/MainSchemaHooks.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <VP-V/modules/control/config/VpvApplyPolicy.h>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	// TD-52: RAII guard resetting InvalidChoice and RetiredChoice session singletons on entry and exit.
	struct ScopedParseNoticeSession
	{
		ScopedParseNoticeSession()
		{
			InvalidChoice::ResetSessionForTests();
			RetiredChoice::ResetSessionForTests();
		}
		ScopedParseNoticeSession(const ScopedParseNoticeSession&) = delete;
		ScopedParseNoticeSession& operator=(const ScopedParseNoticeSession&) = delete;
		~ScopedParseNoticeSession()
		{
			InvalidChoice::ResetSessionForTests();
			RetiredChoice::ResetSessionForTests();
		}
	};
}

namespace VideoProcessorTest
{
	namespace
	{
		const char* OverrideFor(bool originalPathway, const std::string* host)
		{
			VpvRenderer::Fields fields;
			fields.pipelineOriginalPathway = originalPathway;
			return VpvRendererSettings::PostLoad(fields, false, host).chromaUpscaler;
		}
	}

	TEST_CLASS(VpvRendererSettingsPostLoadTests)
	{
	public:
		TEST_METHOD(OriginalKeepsBillsChromaFilterAndMapsTheRestToBicubic)
		{
			for (const char* bills : { "ewa_lanczossharp", "ewa_lanczos", "lanczos", "bicubic", "bilinear" })
			{
				const std::string host(bills);
				Assert::IsNull(OverrideFor(true, &host), (std::wstring(L"Original replaced Bill's filter ") + std::wstring(host.begin(), host.end())).c_str());
			}
			for (const char* vpOnly : { "auto", "catmull_rom", "" })
			{
				const std::string host(vpOnly);
				const char* chosen = OverrideFor(true, &host);
				Assert::IsNotNull(chosen, L"Original kept a VP-only / unset chroma_upscaler");
				Assert::AreEqual(0, std::strcmp(chosen, "bicubic"), L"Original's replacement is not bicubic");
			}
			const char* unknown = OverrideFor(true, nullptr);
			Assert::IsNotNull(unknown, L"Original without a host value kept it");
			Assert::AreEqual(0, std::strcmp(unknown, "bicubic"), L"Original without a host value is not bicubic");
		}

		TEST_METHOD(VpPathwayOverridesNothing)
		{
			for (const char* value : { "ewa_lanczos", "auto", "catmull_rom" })
			{
				const std::string host(value);
				Assert::IsNull(OverrideFor(false, &host), L"the VP-V pathway overrode the host's chroma_upscaler");
			}
			Assert::IsNull(OverrideFor(false, nullptr), L"the VP-V pathway overrode an unknown chroma_upscaler");
		}

		// A2 / colour-output-drive.md HIGH-2 (OD 11-15 12:20 "preserve_extended_range switch REMOVED (BTB/WTW always
		// preserved)"; OD 11-11 15:09): an old file with preserve_extended_range off still loads, the VP-V pathway keeps
		// BTB/WTW, and the Original pathway keeps its internal off (Bill-identical).
		TEST_METHOD(RetiredPreserveExtendedRangeOffStillPreservesOnVpvAndStaysOffOnOriginal)
		{
			VpvTestSupport::ScopedTempFile guard(VpvTestSupport::UniqueTempPath("vpv_a2_retired_per", ".cfg"));
			const std::string& path = guard.path;
			{
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << "[vprenderer]\npreserve_extended_range: off\n";
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(path, ConfigFile::ReadPolicy::Fresh));
			for (const char* value : { "off", "on", "anything" })
			{
				VpvRenderer::Fields vpv;
				ConfigFile one;
				{
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					out << "[vprenderer]\npreserve_extended_range: " << value << "\n";
				}
				Assert::IsTrue(one.Load(path, ConfigFile::ReadPolicy::Fresh));
				VpvRendererSettings::ReadProfile(one, "vprenderer", "default", false, vpv);
				vpv.pipelineOriginalPathway = false;
				VpvRendererSettings::PostLoad(vpv, false, nullptr);
				Assert::IsTrue(vpv.preserveExtendedRange, (std::wstring(L"VP-V pathway: BTB/WTW must stay preserved with preserve_extended_range: ") +
					std::wstring(value, value + std::strlen(value))).c_str());
			}
			VpvRenderer::Fields original;
			VpvRendererSettings::ReadProfile(config, "vprenderer", "default", false, original);
			original.pipelineOriginalPathway = true;
			VpvRendererSettings::PostLoad(original, false, nullptr);
			Assert::IsFalse(original.preserveExtendedRange, L"Original pathway: the internal off stays (Bill-identical)");
		}

		// S4-L1: PostLoad matches pipeline_slots_off case-insensitively and by exact slot token (no substring match).
		// CF-C AMBIENT re-alignment: the observable was ambient_adapt's replacement (ambientAdapt / ambientAdaptReplaced,
		// removed with the retired key); the same PostLoad rule (appearanceRuns) replaces the saturation step, so the slot
		// match is now read through saturationReplaced / saturation (same cases, same strength of check).
		TEST_METHOD(PipelineSlotsOffIsCaseInsensitiveAndExactTokenMatched)
		{
			// Mixed-case disable: Colour.Appearance disables the appearance slot so saturation is NOT replaced.
			{
				VpvRenderer::Fields fields;
				fields.pipelineOriginalPathway = false;
				fields.appearance = true;
				fields.appearanceStrength = 1.0;
				fields.saturation = 20;
				fields.pipelineSlotsOff = "Colour.Appearance";

				VpvRendererSettings::PostLoad(fields, false, nullptr);

				Assert::IsFalse(fields.saturationReplaced,
					L"S4-L1: mixed-case 'Colour.Appearance' in pipeline_slots_off must disable appearance and not replace saturation");
				Assert::AreEqual(20, fields.saturation,
					L"S4-L1: mixed-case 'Colour.Appearance' in pipeline_slots_off must keep the saturation step");
			}

			// Negative control (substring trap): 'colour.appearance_v2' is NOT 'colour.appearance',
			// so appearance still runs and replaces saturation.
			{
				VpvRenderer::Fields fields;
				fields.pipelineOriginalPathway = false;
				fields.appearance = true;
				fields.appearanceStrength = 1.0;
				fields.saturation = 20;
				fields.pipelineSlotsOff = "colour.appearance_v2";

				VpvRendererSettings::PostLoad(fields, false, nullptr);

				Assert::IsTrue(fields.saturationReplaced,
					L"S4-L1 negative control: 'colour.appearance_v2' must NOT match 'colour.appearance' (saturationReplaced must be true)");
				Assert::AreEqual(0, fields.saturation,
					L"S4-L1 negative control: 'colour.appearance_v2' must NOT disable appearance (saturation must be forced 0)");
			}
		}

		// S4-L1: ReadGlobal normalizes pipeline_slots_off and pipeline_order to lowercase.
		TEST_METHOD(ReadGlobalNormalizesPipelineSlotListsToLowercase)
		{
			VpvTestSupport::ScopedTempFile cleanup(VpvTestSupport::UniqueTempPath("vpv_s4_l1_readglobal", ".cfg"));
			const std::string& tempPath = cleanup.path;

			{
				std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"S4-L1: failed to write temporary config fixture");
				out << "[vpv]\n"
					<< "pipeline_slots_off: Colour.Appearance\n"
					<< "pipeline_order: Repair.Encoding\n";
			}

			ConfigFile config;
			Assert::IsTrue(config.Load(tempPath, ConfigFile::ReadPolicy::Fresh),
				L"S4-L1: failed to load temporary config fixture");

			VpvRenderer::Fields fields;
			VpvRendererSettings::ReadGlobal(config, fields);

			Assert::AreEqual(std::string("colour.appearance"), fields.pipelineSlotsOff,
				L"S4-L1: ReadGlobal must normalize pipeline_slots_off to lowercase");
			Assert::AreEqual(std::string("repair.encoding"), fields.pipelineOrder,
				L"S4-L1: ReadGlobal must normalize pipeline_order to lowercase");
		}

		// S5-H2 (W23-CFG-H2): MainConfigSchema::Validate and RendererProfileConfig reject typo [vpv.*] sections
		// ([vpv.camra], [vpv.skelton], [vpv.extra]) and unknown/invalid keys in [vpv], [vpv.camera], [vpv.skeleton],
		// SkeletonSettings::Parse surfaces unknown [vpv.skeleton] keys in laneProblems, and HostOnlyScope passes
		// VP-V sections through unchecked.
		TEST_METHOD(W23CfgH2SchemaRejectsTyposAndSkeletonParseSurfacesUnknownKeys)
		{
			auto loadCfg = [](const char* text, ConfigFile& cfg) {
				VpvTestSupport::ScopedTempFile guard(VpvTestSupport::UniqueTempPath("vpv_w23_cfg_h2", ".cfg"));
				const std::string& path = guard.path;
				{
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open());
					out << text;
				}
				Assert::IsTrue(cfg.Load(path, ConfigFile::ReadPolicy::Fresh));
			};

			// 1. Positive control: valid [vpv], [vpv.camera], and [vpv.skeleton] pass schema + section parsers cleanly.
			{
				ConfigFile validCfg;
				loadCfg(
					"[vpv]\n"
					"pipeline_original_pathway: off\n"
					"[vpv.camera]\n"
					"camera_model: on\n"
					"camera_ahead_fit: on\n"
					"camera_model_overlay: residual\n"
					"[vpv.skeleton]\n"
					"analysis_lane: shadow\n"
					"analysis_lane_chunk_us: 500\n"
					"source_stats_walk: lane\n"
					"camera_link: report\n",
					validCfg);
				std::string err;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(validCfg, err), std::wstring(err.begin(), err.end()).c_str());
				Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::ValidateSections(validCfg, err), std::wstring(err.begin(), err.end()).c_str());
				const Vpv::Skeleton::Settings skel = Vpv::Skeleton::Parse(validCfg);
				Assert::IsTrue(skel.laneProblems.empty(), L"valid [vpv.skeleton] must produce zero laneProblems");
				Assert::IsTrue(skel.lane.walk == VpLaneProducts::WalkSource::Lane, L"B6 L-2: source_stats_walk=lane parsed from cfg");
				const Vpv::Camera::CameraSettings cam = Vpv::Camera::Parse(validCfg);
				Assert::IsTrue(cam.model && cam.aheadFit && cam.problems.empty() && cam.unknownKeys.empty());

				// Negative control: Bill's untouched section-ownership validator rejects [vpv] inside VideoProcessor.cfg.
				std::string billErr;
				Assert::IsFalse(RendererProfileConfig::ValidateOwnedSections(validCfg, billErr),
					L"negative control: Bill's untouched RendererProfileConfig::ValidateOwnedSections must reject [vpv] sections");
				Assert::IsTrue(billErr.find("vpv") != std::string::npos,
					L"negative control: rejected [vpv] error must name the unknown section");
			}

			// 2a. Negative controls (section ownership): typo [vpv.*] sections are rejected by BOTH
			//     Vpv::SidecarConfig::ValidateVpvConfig and ProfileSchemaHooks::ValidateSections.
			const char* const badSections[] = {
				"[vpv.camra]\ncamera_model: on\n",
				"[vpv.skelton]\nanalysis_lane: on\n",
				"[vpv.extra]\nfoo: bar\n"
			};
			for (const char* badSecText : badSections)
			{
				ConfigFile badCfg;
				loadCfg(badSecText, badCfg);
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(badCfg, err),
					L"W23-CFG-H2: typo [vpv.*] section must be rejected by ValidateVpvConfig");
				Assert::IsFalse(err.empty(), L"rejected typo section must report a non-empty error");
				std::string hookErr;
				Assert::IsFalse(RendererProfileConfig::ProfileSchemaHooks::ValidateSections(badCfg, hookErr),
					L"W23-CFG-H2: typo [vpv.*] section must be rejected by ProfileSchemaHooks::ValidateSections");
			}

			// 2b. Negative controls (key/value schema): unknown/invalid keys inside [vpv], [vpv.camera], and [vpv.skeleton]
			//     must fail Vpv::SidecarConfig::ValidateVpvConfig, while HostOnlyScope lets the host-only helper pass ignore VP-V faults.
			const char* const badConfigs[] = {
				"[vpv]\nunknown_key: 1\n",
				"[vpv.camera]\ncamera_modle: on\n",
				"[vpv.camera]\ncamera_model: maybe\n",
				"[vpv.camera]\ncamera_model_overlay: neon\n",
				"[vpv.skeleton]\nanalysis_lnae: on\n",
				"[vpv.skeleton]\nanalysis_lane: turbo\n",
				"[vpv.skeleton]\nanalysis_lane_chunk_us: 9999999\n",
				"[vpv.skeleton]\nsource_stats_walk: bogus\n",
				"[vpv.skeleton]\ncamera_link: invalid_mode\n"
			};
			for (const char* badText : badConfigs)
			{
				ConfigFile badCfg;
				loadCfg(badText, badCfg);
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(badCfg, err),
					L"W23-CFG-H2: unknown/invalid [vpv.*] key must be rejected by ValidateVpvConfig");
				Assert::IsFalse(err.empty(), L"rejected config must report a non-empty schema error");
			}

			// HostOnlyScope pass-through for unknown/invalid keys inside owned [vpv.*] sections:
			{
				ConfigFile vpOnlyFaultCfg;
				loadCfg("[vpv.camera]\ncamera_modle: on\n[vpv.skeleton]\nanalysis_lnae: on\n", vpOnlyFaultCfg);
				std::string hostErr;
				MainConfigSchema::SchemaHooks::HostOnlyScope hostOnly;
				Assert::IsTrue(MainConfigSchema::SchemaHooks::Validate(vpOnlyFaultCfg, hostErr),
					L"HostOnlyScope must suppress VP-V extra-section validation");
			}

			// 3. SkeletonSettings::Parse surfaces unknown [vpv.skeleton] keys visibly in laneProblems.
			{
				ConfigFile skelTypoCfg;
				loadCfg("[vpv.skeleton]\nanalysis_lnae: on\n", skelTypoCfg);
				const Vpv::Skeleton::Settings skel = Vpv::Skeleton::Parse(skelTypoCfg);
				Assert::IsFalse(skel.laneProblems.empty(),
					L"W23-CFG-H2: SkeletonSettings::Parse must surface unknown [vpv.skeleton] key in laneProblems");
				Assert::IsTrue(skel.laneProblems[0].find("analysis_lnae") != std::string::npos,
					L"laneProblems must name the unknown key");
			}
		}

		// S5-H2 (W23-CFG-H1): [vpv.camera] and [vpv.skeleton] snapshots participate in Fingerprint, AppendDelta,
		// CopyLive, and VpvDumpRendererSettings (VideoProcessorLibplaceboSettingsDumpForTest), while case/whitespace/order-only edits canonicalize to the exact same snapshot.
		TEST_METHOD(W23CfgH1LiveCameraAndSkeletonSnapshotsUpdateFingerprintDeltaAndCopyLive)
		{
			auto loadFields = [](const char* text) -> VpvRenderer::Fields {
				VpvTestSupport::ScopedTempFile guard(VpvTestSupport::UniqueTempPath("vpv_w23_cfg_h1", ".cfg"));
				const std::string& path = guard.path;
				{
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open());
					out << text;
				}
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(path, ConfigFile::ReadPolicy::Fresh));
				VpvRenderer::Fields f;
				VpvRendererSettings::ReadBase(cfg, f);
				VpvRendererSettings::ReadGlobal(cfg, f);
				VpvRendererSettings::PostLoad(f, false, nullptr);
				return f;
			};

			const VpvRenderer::Fields base = loadFields(
				"[vpv.camera]\n"
				"camera_model: on\n"
				"camera_ahead_fit: off\n"
				"[vpv.skeleton]\n"
				"analysis_lane: shadow\n"
				"camera_link: off\n");

			// Negative control: reordered keys + mixed case + extra whitespace canonicalize to identical snapshots,
			// identical Fingerprint, and empty AppendDelta (zero spurious live reload).
			const VpvRenderer::Fields canonicalSame = loadFields(
				"[vpv.skeleton]\n"
				"  CAMERA_LINK :  Off  \n"
				"  analysis_lane : SHADOW \n"
				"[vpv.camera]\n"
				"  camera_ahead_fit : OFF \n"
				"  Camera_Model : On \n");
			Assert::AreEqual(base.vpvCameraSnapshot, canonicalSame.vpvCameraSnapshot,
				L"negative control: case/whitespace/order-only [vpv.camera] edits must canonicalize identically");
			Assert::AreEqual(base.vpvSkeletonSnapshot, canonicalSame.vpvSkeletonSnapshot,
				L"negative control: case/whitespace/order-only [vpv.skeleton] edits must canonicalize identically");
			Assert::AreEqual(VpvRendererSettings::Fingerprint(base, true), VpvRendererSettings::Fingerprint(canonicalSame, true),
				L"negative control: canonicalized snapshots must not alter Fingerprint");
			{
				std::vector<const char*> noDelta;
				VpvRendererSettings::AppendDelta(base, canonicalSame, noDelta);
				Assert::IsTrue(noDelta.empty(), L"negative control: canonicalized snapshots must emit zero delta");
			}

			// Live mutation of [vpv.camera] and [vpv.skeleton] alters snapshots, Fingerprint, AppendDelta, CopyLive, and VpvDumpRendererSettings.
			const VpvRenderer::Fields edited = loadFields(
				"[vpv.camera]\n"
				"camera_model: on\n"
				"camera_ahead_fit: on\n"
				"[vpv.skeleton]\n"
				"analysis_lane: on\n"
				"camera_link: report\n");
			Assert::AreNotEqual(base.vpvCameraSnapshot, edited.vpvCameraSnapshot);
			Assert::AreNotEqual(base.vpvSkeletonSnapshot, edited.vpvSkeletonSnapshot);
			Assert::AreNotEqual(VpvRendererSettings::Fingerprint(base, true), VpvRendererSettings::Fingerprint(edited, true),
				L"W23-CFG-H1: live [vpv.camera]/[vpv.skeleton] change must alter live Fingerprint");

			std::vector<const char*> delta;
			VpvRendererSettings::AppendDelta(base, edited, delta);
			Assert::IsTrue(std::find_if(delta.begin(), delta.end(), [](const char* s) { return std::strcmp(s, "vpv.camera") == 0; }) != delta.end(),
				L"AppendDelta must report 'vpv.camera'");
			Assert::IsTrue(std::find_if(delta.begin(), delta.end(), [](const char* s) { return std::strcmp(s, "vpv.skeleton") == 0; }) != delta.end(),
				L"AppendDelta must report 'vpv.skeleton'");

			VpvRenderer::Fields liveCopy = base;
			VpvRendererSettings::CopyLive(liveCopy, edited);
			Assert::AreEqual(edited.vpvCameraSnapshot, liveCopy.vpvCameraSnapshot, L"CopyLive must copy vpvCameraSnapshot");
			Assert::AreEqual(edited.vpvSkeletonSnapshot, liveCopy.vpvSkeletonSnapshot, L"CopyLive must copy vpvSkeletonSnapshot");

			// Direct VpvDumpRendererSettings verification via VideoProcessorLibplaceboSettingsDumpForTest:
			{
				char selfPath[MAX_PATH] = {};
				HMODULE selfMod = nullptr;
				GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(&OverrideFor), &selfMod);
				GetModuleFileNameA(selfMod, selfPath, MAX_PATH);
				const std::string selfStr(selfPath);
				const std::string selfDir = selfStr.substr(0, selfStr.find_last_of("\\/") + 1);
				const bool isDebug = selfDir.find("\\Debug\\") != std::string::npos || selfDir.find("/Debug/") != std::string::npos;
				const std::string cfgSub = isDebug ? "Debug" : "Release";
				const std::vector<std::string> candidates = {
					selfDir + "..\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "..\\..\\..\\VideoProcessor-VPRenderer\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "..\\..\\..\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "..\\..\\..\\..\\x64\\" + cfgSub + "\\vprenderer\\VideoProcessorVPRenderer.dll",
					selfDir + "vprenderer\\VideoProcessorVPRenderer.dll"
				};
				std::string dllPath = candidates.back();
				FILETIME bestTime{};
				bool haveBest = false;
				for (const std::string& cand : candidates)
				{
					WIN32_FILE_ATTRIBUTE_DATA fad{};
					if (GetFileAttributesExA(cand.c_str(), GetFileExInfoStandard, &fad) &&
						(!haveBest || CompareFileTime(&fad.ftLastWriteTime, &bestTime) > 0))
					{
						bestTime = fad.ftLastWriteTime;
						dllPath = cand;
						haveBest = true;
					}
				}
				HMODULE mod = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ mod };
				Assert::IsNotNull(mod, L"VideoProcessorVPRenderer.dll must load for VpvDumpRendererSettings check");

				using DumpExport = int(__cdecl*)(const char*, char*, int);
				DumpExport dumpFn = reinterpret_cast<DumpExport>(GetProcAddress(mod, "VideoProcessorLibplaceboSettingsDumpForTest"));
				Assert::IsNotNull(dumpFn, L"VideoProcessorLibplaceboSettingsDumpForTest export must exist");

				auto dumpFor = [&](const char* vpvBody) -> std::string {
					const std::string dir = VpvTestSupport::UniqueTempPath("vpv_dump_snap_dir", "");
					Assert::IsTrue(CreateDirectoryA(dir.c_str(), nullptr) != FALSE, L"failed to create temp dump dir");
					const std::string hostPath = dir + "\\VideoProcessor.cfg";
					const std::string vpvPath = dir + "\\vpv.cfg";
					struct DirGuard
					{
						std::string d, h, v;
						~DirGuard()
						{
							DeleteFileA(v.c_str());
							DeleteFileA(h.c_str());
							RemoveDirectoryA(d.c_str());
						}
					} guard{ dir, hostPath, vpvPath };
					{
						std::ofstream out(hostPath, std::ios::binary | std::ios::trunc);
						out << "[vprenderer]\nquality: high\n";
					}
					if (vpvBody && *vpvBody)
					{
						std::ofstream out(vpvPath, std::ios::binary | std::ios::trunc);
						out << vpvBody;
					}
					std::vector<char> buf(1 << 20, '\0');
					const int n = dumpFn(hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
					Assert::IsTrue(n > 0, L"VpvDumpRendererSettings export must succeed");
					return std::string(buf.data());
				};

				const std::string baseDump = dumpFor("");
				const std::string editedDump = dumpFor(
					"[vpv.camera]\n"
					"camera_model: on\n"
					"camera_ahead_fit: on\n"
					"[vpv.skeleton]\n"
					"analysis_lane: on\n"
					"camera_link: report\n");
				Assert::IsTrue(baseDump.find("vpvCameraSnapshot=") != std::string::npos &&
					baseDump.find("vpvSkeletonSnapshot=") != std::string::npos,
					L"VpvDumpRendererSettings must emit vpvCameraSnapshot= and vpvSkeletonSnapshot=");
				Assert::IsTrue(baseDump.find("camera_ahead_fit=on") == std::string::npos &&
					baseDump.find("camera_link=report") == std::string::npos,
					L"negative control: default VpvDumpRendererSettings must not report camera_ahead_fit=on or camera_link=report");
				Assert::IsTrue(editedDump.find("vpvCameraSnapshot=" + edited.vpvCameraSnapshot) != std::string::npos &&
					editedDump.find("camera_ahead_fit=on") != std::string::npos,
					L"VpvDumpRendererSettings must emit exact edited vpvCameraSnapshot");
				Assert::IsTrue(editedDump.find("vpvSkeletonSnapshot=" + edited.vpvSkeletonSnapshot) != std::string::npos &&
					editedDump.find("camera_link=report") != std::string::npos,
					L"VpvDumpRendererSettings must emit exact edited vpvSkeletonSnapshot");
			}
		}

		// Slice 4 HIGH-03, Slice 6 HIGH-02, Slice 7 HIGH-02, P8A-04 (B9 M-1):
		// CopyLive must copy EVERY SINGLE ONE of the 169 live-safe fields hashed by Fingerprint(..., false)
		// (verified individually one-by-one so deleting any single CopyLive line fails closed naming that field)
		// while rejecting every one of the 7 VpvSchemaValidation::IsVpvRestartKey fields.
		TEST_METHOD(CopyLiveMatchesFingerprintForAllLiveSafeFieldsAndRejectsSevenRestartKeys)
		{
			VpvRenderer::Fields base;
			(void)VpvRendererSettings::PostLoad(base, false);
			const std::string baseFp = VpvRendererSettings::Fingerprint(base, false);
			const std::string baseFpLive = VpvRendererSettings::Fingerprint(base, true);

			int liveFieldsChecked = 0;
			VpvRenderer::Fields allLiveEdited = base;
			auto checkLiveField = [&](const char* name, std::function<void(VpvRenderer::Fields&)> mutate) {
				++liveFieldsChecked;
				VpvRenderer::Fields candidate = base;
				mutate(candidate);
				mutate(allLiveEdited);
				const std::wstring wname(name, name + std::strlen(name));
				const std::string candFp = VpvRendererSettings::Fingerprint(candidate, false);
				Assert::AreNotEqual(baseFp, candFp,
					(L"Mutation did not change Fingerprint(..., false) for live field: " + wname).c_str());
				VpvRenderer::Fields copied = base;
				VpvRendererSettings::CopyLive(copied, candidate);
				Assert::AreEqual(candFp, VpvRendererSettings::Fingerprint(copied, false),
					(L"CopyLive missed live-safe field: " + wname).c_str());
			};
			// Planner Q4 / W23-CFG-H1: the 3 live-only snapshot fields stay OUT of Fingerprint(..., false) so they
			// never trigger a restart, stay IN Fingerprint(..., true), and are copied by CopyLive.
			auto checkLiveOnlySnapshotField = [&](const char* name, std::function<void(VpvRenderer::Fields&)> mutate) {
				++liveFieldsChecked;
				VpvRenderer::Fields candidate = base;
				mutate(candidate);
				mutate(allLiveEdited);
				const std::wstring wname(name, name + std::strlen(name));
				Assert::AreEqual(baseFp, VpvRendererSettings::Fingerprint(candidate, false),
					(L"Live-only snapshot field must stay out of restart Fingerprint(..., false): " + wname).c_str());
				const std::string candFpLive = VpvRendererSettings::Fingerprint(candidate, true);
				Assert::AreNotEqual(baseFpLive, candFpLive,
					(L"Mutation did not change Fingerprint(..., true) for live-only snapshot field: " + wname).c_str());
				VpvRenderer::Fields copied = base;
				VpvRendererSettings::CopyLive(copied, candidate);
				Assert::AreEqual(candFpLive, VpvRendererSettings::Fingerprint(copied, true),
					(L"CopyLive missed live-only snapshot field: " + wname).c_str());
			};

			// All 169 live-safe fields in VpvRendererSettings::CopyLive, verified one by one:
			checkLiveField("saturation", [](VpvRenderer::Fields& f) { f.saturation = 12; });
			checkLiveField("saturationReplaced", [](VpvRenderer::Fields& f) { f.saturationReplaced = !f.saturationReplaced; });
			checkLiveField("saturationConfigured", [](VpvRenderer::Fields& f) { f.saturationConfigured = 7; });
			checkLiveField("dejudderStrength", [](VpvRenderer::Fields& f) { f.dejudderStrength = 0.65; });
			checkLiveField("dejudderStrengthEven", [](VpvRenderer::Fields& f) { f.dejudderStrengthEven = 0.45; });
			checkLiveField("dejudderEvenIncludes1001", [](VpvRenderer::Fields& f) { f.dejudderEvenIncludes1001 = !f.dejudderEvenIncludes1001; });
			checkLiveField("dejudderMatchTolerance", [](VpvRenderer::Fields& f) { f.dejudderMatchTolerance = 6.25; });
			checkLiveField("dejudderFrameTrust", [](VpvRenderer::Fields& f) { f.dejudderFrameTrust = 0.42; });
			checkLiveField("occlusionMask", [](VpvRenderer::Fields& f) { f.occlusionMask = !f.occlusionMask; });
			checkLiveField("repeatRenderReuse", [](VpvRenderer::Fields& f) { f.repeatRenderReuse = !f.repeatRenderReuse; });
			checkLiveField("dejudderGlobalPrior", [](VpvRenderer::Fields& f) { f.dejudderGlobalPrior = !f.dejudderGlobalPrior; });
			checkLiveField("dejudderMotionScaleLo", [](VpvRenderer::Fields& f) { f.dejudderMotionScaleLo = 0.55; });
			checkLiveField("dejudderMotionScaleHi", [](VpvRenderer::Fields& f) { f.dejudderMotionScaleHi = 2.75; });
			checkLiveField("dejudderVectorSmooth", [](VpvRenderer::Fields& f) { f.dejudderVectorSmooth = !f.dejudderVectorSmooth; });
			checkLiveField("dejudderTrustScale", [](VpvRenderer::Fields& f) { f.dejudderTrustScale = 0.82; });
			checkLiveField("dejudderOcclusionFill", [](VpvRenderer::Fields& f) { f.dejudderOcclusionFill = !f.dejudderOcclusionFill; });
			checkLiveField("dejudderEstCandidates", [](VpvRenderer::Fields& f) { f.dejudderEstCandidates = !f.dejudderEstCandidates; });
			checkLiveField("dejudderEstLambda", [](VpvRenderer::Fields& f) { f.dejudderEstLambda = 0.95; });
			checkLiveField("dejudderEstQpel", [](VpvRenderer::Fields& f) { f.dejudderEstQpel = !f.dejudderEstQpel; });
			checkLiveField("dejudderEstStillZero", [](VpvRenderer::Fields& f) { f.dejudderEstStillZero = !f.dejudderEstStillZero; });
			checkLiveField("dejudderEstGate", [](VpvRenderer::Fields& f) { f.dejudderEstGate = !f.dejudderEstGate; });
			checkLiveField("dejudderEstSplit", [](VpvRenderer::Fields& f) { f.dejudderEstSplit = !f.dejudderEstSplit; });
			checkLiveField("dejudderEstSplitSad", [](VpvRenderer::Fields& f) { f.dejudderEstSplitSad = 3.25; });
			checkLiveField("dejudderMotionRolloff", [](VpvRenderer::Fields& f) { f.dejudderMotionRolloff = !f.dejudderMotionRolloff; });
			checkLiveField("dejudderRollLo", [](VpvRenderer::Fields& f) { f.dejudderRollLo = 10.5; });
			checkLiveField("dejudderRollHi", [](VpvRenderer::Fields& f) { f.dejudderRollHi = 30.5; });
			checkLiveField("dejudderRollFloor", [](VpvRenderer::Fields& f) { f.dejudderRollFloor = 0.4; });
			checkLiveField("dejudderObjectStrength", [](VpvRenderer::Fields& f) { f.dejudderObjectStrength = 0.5; });
			checkLiveField("dejudderTextureTolerance", [](VpvRenderer::Fields& f) { f.dejudderTextureTolerance = 0.45; });
			checkLiveField("dejudderGlobalTwo", [](VpvRenderer::Fields& f) { f.dejudderGlobalTwo = !f.dejudderGlobalTwo; });
			checkLiveField("dejudderRegionalHold", [](VpvRenderer::Fields& f) { f.dejudderRegionalHold = !f.dejudderRegionalHold; });
			checkLiveField("dejudderCutHistogram", [](VpvRenderer::Fields& f) { f.dejudderCutHistogram = 0.48; });
			checkLiveField("dejudderSearchRange", [](VpvRenderer::Fields& f) { f.dejudderSearchRange = 12; });
			checkLiveField("dejudderConsistencyPx", [](VpvRenderer::Fields& f) { f.dejudderConsistencyPx = 3.5; });
			checkLiveField("dejudderFadeMatch", [](VpvRenderer::Fields& f) { f.dejudderFadeMatch = !f.dejudderFadeMatch; });
			checkLiveField("dejudderFadeFloor", [](VpvRenderer::Fields& f) { f.dejudderFadeFloor = 0.45; });
			checkLiveField("dejudderVerify", [](VpvRenderer::Fields& f) { f.dejudderVerify = !f.dejudderVerify; });
			checkLiveField("dejudderVerifyShare", [](VpvRenderer::Fields& f) { f.dejudderVerifyShare = 0.35; });
			checkLiveField("dejudderPixelTrust", [](VpvRenderer::Fields& f) { f.dejudderPixelTrust = !f.dejudderPixelTrust; });
			checkLiveField("dejudderPixelTrustLo", [](VpvRenderer::Fields& f) { f.dejudderPixelTrustLo = 2.2; });
			checkLiveField("dejudderPixelTrustHi", [](VpvRenderer::Fields& f) { f.dejudderPixelTrustHi = 6.4; });
			checkLiveField("dejudderLowRes", [](VpvRenderer::Fields& f) { f.dejudderLowRes = "search"; });
			checkLiveField("dejudderEstimateAhead", [](VpvRenderer::Fields& f) { f.dejudderEstimateAhead = !f.dejudderEstimateAhead; });
			checkLiveField("capturePath", [](VpvRenderer::Fields& f) { f.capturePath = "standard"; });
			checkLiveField("captureUpload", [](VpvRenderer::Fields& f) { f.captureUpload = "render"; });
			checkLiveField("dejudderHoldFeatherPx", [](VpvRenderer::Fields& f) { f.dejudderHoldFeatherPx = 6.0; });
			checkLiveField("dejudderHoldHysteresis", [](VpvRenderer::Fields& f) { f.dejudderHoldHysteresis = 4; });
			checkLiveField("dejudderBlockTaper", [](VpvRenderer::Fields& f) { f.dejudderBlockTaper = !f.dejudderBlockTaper; });
			checkLiveField("dejudderTaperSad", [](VpvRenderer::Fields& f) { f.dejudderTaperSad = 5.5; });
			checkLiveField("ditherGrainToleranceScale", [](VpvRenderer::Fields& f) { f.ditherGrainToleranceScale = 2.25; });
			checkLiveField("fboFloat32", [](VpvRenderer::Fields& f) { f.fboFloat32 = 1; });
			checkLiveField("preserveExtendedRange", [](VpvRenderer::Fields& f) { f.preserveExtendedRange = !f.preserveExtendedRange; });
			checkLiveField("extendedRangeMoreCases", [](VpvRenderer::Fields& f) { f.extendedRangeMoreCases = !f.extendedRangeMoreCases; });
			checkLiveField("sdrTone", [](VpvRenderer::Fields& f) { f.sdrTone.knee = true; f.sdrTone.headroom = 0.2; });
			checkLiveField("dejudderWarpRendered", [](VpvRenderer::Fields& f) { f.dejudderWarpRendered = !f.dejudderWarpRendered; });
			checkLiveField("downscaleLight", [](VpvRenderer::Fields& f) { f.downscaleLight = "gamma"; });
			checkLiveField("adaptiveDownscale", [](VpvRenderer::Fields& f) { f.adaptiveDownscale = !f.adaptiveDownscale; });
			checkLiveField("adaptiveUpscale", [](VpvRenderer::Fields& f) { f.adaptiveUpscale = !f.adaptiveUpscale; });
			checkLiveField("adaptiveUpscaleWBase", [](VpvRenderer::Fields& f) { f.adaptiveUpscaleWBase = 0.65; });
			checkLiveField("adaptiveUpscaleSuperresScale", [](VpvRenderer::Fields& f) { f.adaptiveUpscaleSuperresScale = !f.adaptiveUpscaleSuperresScale; });
			checkLiveField("upscaleLight", [](VpvRenderer::Fields& f) { f.upscaleLight = "gamma"; });
			checkLiveField("upscaleRoute", [](VpvRenderer::Fields& f) { f.upscaleRoute = "always_4k"; });
			checkLiveField("upscaleSharp", [](VpvRenderer::Fields& f) { f.upscaleSharp = "ewa_lanczossharp"; });
			checkLiveField("upscaleSafe", [](VpvRenderer::Fields& f) { f.upscaleSafe = "mitchell"; });
			checkLiveField("upscaleSharpAntiring", [](VpvRenderer::Fields& f) { f.upscaleSharpAntiring = 0.75; });
			checkLiveField("adaptive", [](VpvRenderer::Fields& f) { f.adaptive.wBase = 0.72f; f.adaptive.chromaSsim = true; });
			checkLiveField("debandGrain", [](VpvRenderer::Fields& f) { f.debandGrain = !f.debandGrain; });
			checkLiveField("debandVpExclusive", [](VpvRenderer::Fields& f) { f.debandVpExclusive = !f.debandVpExclusive; });
			checkLiveField("dejudderLandingCheck", [](VpvRenderer::Fields& f) { f.dejudderLandingCheck = !f.dejudderLandingCheck; });
			checkLiveField("dejudderPulldown", [](VpvRenderer::Fields& f) { f.dejudderPulldown = !f.dejudderPulldown; });
			checkLiveField("nativeRgbIngest", [](VpvRenderer::Fields& f) { f.nativeRgbIngest = !f.nativeRgbIngest; });
			checkLiveField("dvTunnelGpuUnpack", [](VpvRenderer::Fields& f) { f.dvTunnelGpuUnpack = !f.dvTunnelGpuUnpack; });
			checkLiveField("dvTrims", [](VpvRenderer::Fields& f) { f.dvTrims = !f.dvTrims; });
			checkLiveField("dvTunnelFixes", [](VpvRenderer::Fields& f) { f.dvTunnelFixes = !f.dvTunnelFixes; });
			checkLiveField("sourceRange", [](VpvRenderer::Fields& f) { f.sourceRange = "full"; });
			checkLiveField("sourceResolution", [](VpvRenderer::Fields& f) { f.sourceResolution = "native"; });
			checkLiveField("dvToneMapping", [](VpvRenderer::Fields& f) { f.dvToneMapping = "dolby_style"; });
			checkLiveField("dvDisplayMapping", [](VpvRenderer::Fields& f) { f.dvDisplayMapping = "original"; });
			checkLiveField("dvPostDecodeDeband", [](VpvRenderer::Fields& f) { f.dvPostDecodeDeband = "auto"; });
			checkLiveField("dvCompareCaptureFolder", [](VpvRenderer::Fields& f) { f.dvCompareCaptureFolder = "C:\\temp\\dv"; });
			checkLiveField("sourceResolutionAutoMinConfidence", [](VpvRenderer::Fields& f) { f.sourceResolutionAutoMinConfidence = 0.88; });
			checkLiveField("sourceResolutionEvidenceShots", [](VpvRenderer::Fields& f) { f.sourceResolutionEvidenceShots = 5; });
			checkLiveField("sourceResolutionEvidenceSeconds", [](VpvRenderer::Fields& f) { f.sourceResolutionEvidenceSeconds = 4.5; });
			checkLiveField("debandVp", [](VpvRenderer::Fields& f) { f.debandVp = "on"; });
			checkLiveField("lowBitrateHandling", [](VpvRenderer::Fields& f) { f.lowBitrateHandling = "on"; });
			checkLiveField("pipelineSlotsOff", [](VpvRenderer::Fields& f) { f.pipelineSlotsOff = "repair.deband"; });
			checkLiveField("calibrationLutStage", [](VpvRenderer::Fields& f) { f.calibrationLutStage = (f.calibrationLutStage == "vp" ? "libplacebo" : "vp"); });
			checkLiveField("calibrationLutStageConfigured", [](VpvRenderer::Fields& f) { f.calibrationLutStageConfigured = (f.calibrationLutStageConfigured == "vp" ? "libplacebo" : "vp"); });
			checkLiveField("ditherNeed", [](VpvRenderer::Fields& f) { f.ditherNeed = (f.ditherNeed == "auto" ? "on" : "auto"); });
			checkLiveField("pipelineSettingsProblems", [](VpvRenderer::Fields& f) { f.pipelineSettingsProblems += "bad_key;"; });
			checkLiveField("hdrInference", [](VpvRenderer::Fields& f) { f.hdrInference = (f.hdrInference == "original" ? "vp" : "original"); });
			checkLiveField("ssimBitrateAware", [](VpvRenderer::Fields& f) { f.ssimBitrateAware = !f.ssimBitrateAware; });
			checkLiveField("ssimBitrateFloor", [](VpvRenderer::Fields& f) { f.ssimBitrateFloor += 0.13; });
			checkLiveField("motionAheadFrames", [](VpvRenderer::Fields& f) { f.motionAheadFrames += 1; });
			checkLiveField("opticalFlow", [](VpvRenderer::Fields& f) { f.opticalFlow = !f.opticalFlow; });
			checkLiveField("opticalFlowGlobal", [](VpvRenderer::Fields& f) { f.opticalFlowGlobal = !f.opticalFlowGlobal; });
			checkLiveField("opticalFlowGlobalFallback", [](VpvRenderer::Fields& f) { f.opticalFlowGlobalFallback = !f.opticalFlowGlobalFallback; });
			checkLiveField("opticalFlowCostTrust", [](VpvRenderer::Fields& f) { f.opticalFlowCostTrust = !f.opticalFlowCostTrust; });
			checkLiveField("opticalFlowFbCheck", [](VpvRenderer::Fields& f) { f.opticalFlowFbCheck = !f.opticalFlowFbCheck; });
			checkLiveField("opticalFlowOnDemand", [](VpvRenderer::Fields& f) { f.opticalFlowOnDemand = (f.opticalFlowOnDemand == "on" ? "off" : "on"); });
			checkLiveField("sceneCameraModel", [](VpvRenderer::Fields& f) { f.sceneCameraModel = !f.sceneCameraModel; });
			checkLiveField("interpolationGrain", [](VpvRenderer::Fields& f) {
				f.interpolationGrain = (f.interpolationGrain == InterpolationPolicy::Grain::Blend
					? InterpolationPolicy::Grain::Preserve : InterpolationPolicy::Grain::Blend);
			});
			checkLiveField("dejudderSourceWarpCatmull", [](VpvRenderer::Fields& f) { f.dejudderSourceWarpCatmull = !f.dejudderSourceWarpCatmull; });
			checkLiveField("nlsSamplingCatmull", [](VpvRenderer::Fields& f) { f.nlsSamplingCatmull = !f.nlsSamplingCatmull; });
			checkLiveField("sourceCodingFixes", [](VpvRenderer::Fields& f) { f.sourceCodingFixes = !f.sourceCodingFixes; });
			checkLiveField("debandVpGrainGuard", [](VpvRenderer::Fields& f) { f.debandVpGrainGuard = !f.debandVpGrainGuard; });
			checkLiveField("debandVpGrainSplit", [](VpvRenderer::Fields& f) { f.debandVpGrainSplit = !f.debandVpGrainSplit; });
			checkLiveField("detailPulseStabilise", [](VpvRenderer::Fields& f) { f.detailPulseStabilise = !f.detailPulseStabilise; });
			checkLiveField("detailPulseCap", [](VpvRenderer::Fields& f) { f.detailPulseCap += 0.25; });
			checkLiveField("detailPulseFast", [](VpvRenderer::Fields& f) { f.detailPulseFast = !f.detailPulseFast; });
			checkLiveField("textureRestore", [](VpvRenderer::Fields& f) { f.textureRestore = !f.textureRestore; });
			checkLiveField("textureRestoreCap", [](VpvRenderer::Fields& f) { f.textureRestoreCap += 0.25; });
			checkLiveField("cutSoftReset", [](VpvRenderer::Fields& f) { f.cutSoftReset = !f.cutSoftReset; });
			checkLiveField("interpolation", [](VpvRenderer::Fields& f) {
				f.interpolation = (f.interpolation == InterpolationPolicy::Mode::Always
					? InterpolationPolicy::Mode::Off : InterpolationPolicy::Mode::Always);
			});
			checkLiveField("interpolationFallback", [](VpvRenderer::Fields& f) {
				f.interpolationFallback = (f.interpolationFallback == InterpolationPolicy::Fallback::Blend
					? InterpolationPolicy::Fallback::Hold : InterpolationPolicy::Fallback::Blend);
			});
			checkLiveField("interpolationFillGaps", [](VpvRenderer::Fields& f) { f.interpolationFillGaps = !f.interpolationFillGaps; });
			checkLiveField("sourceClass", [](VpvRenderer::Fields& f) {
				f.sourceClass = (f.sourceClass == InterpolationPolicy::SourceClass::Measured
					? InterpolationPolicy::SourceClass::Legacy : InterpolationPolicy::SourceClass::Measured);
			});
			checkLiveField("intentContent", [](VpvRenderer::Fields& f) { f.intentContent = !f.intentContent; });
			checkLiveField("intentContentHoldSeconds", [](VpvRenderer::Fields& f) { f.intentContentHoldSeconds += 1.5; });
			checkLiveField("intentMotion", [](VpvRenderer::Fields& f) { f.intentMotion = !f.intentMotion; });
			checkLiveField("intentMotionPolicy", [](VpvRenderer::Fields& f) {
				f.intentMotionPolicy = (f.intentMotionPolicy == MotionIntentPolicy::EaseFast
					? MotionIntentPolicy::Display : MotionIntentPolicy::EaseFast);
			});
			checkLiveField("intentMotionMin", [](VpvRenderer::Fields& f) { f.intentMotionMin += 0.12; });
			checkLiveField("intentMotionMinShotSeconds", [](VpvRenderer::Fields& f) { f.intentMotionMinShotSeconds += 1.5; });
			checkLiveField("intentEaseSeconds", [](VpvRenderer::Fields& f) { f.intentEaseSeconds += 0.75; });
			checkLiveField("ambientScreenReflect", [](VpvRenderer::Fields& f) { f.ambientScreenReflect += 0.015; });
			checkLiveField("ambientMaxBlackNits", [](VpvRenderer::Fields& f) { f.ambientMaxBlackNits += 0.5; });
			checkLiveField("ambientLuxDark", [](VpvRenderer::Fields& f) { f.ambientLuxDark += 2.0; });
			checkLiveField("ambientLuxLit", [](VpvRenderer::Fields& f) { f.ambientLuxLit += 5.0; });
			checkLiveField("ambientTauUpSeconds", [](VpvRenderer::Fields& f) { f.ambientTauUpSeconds += 3.0; });
			checkLiveField("ambientTauDownSeconds", [](VpvRenderer::Fields& f) { f.ambientTauDownSeconds += 10.0; });
			checkLiveField("appearance", [](VpvRenderer::Fields& f) { f.appearance = !f.appearance; });
			checkLiveField("appearanceStrength", [](VpvRenderer::Fields& f) { f.appearanceStrength += 0.15; });
			checkLiveField("appearanceRoom", [](VpvRenderer::Fields& f) { f.appearanceRoom = (f.appearanceRoom == "living_lit" ? "dark" : "living_lit"); });
			checkLiveField("appearanceScreenWhiteNits", [](VpvRenderer::Fields& f) { f.appearanceScreenWhiteNits += 25.0; });
			checkLiveField("appearanceScreenWhiteMeasured", [](VpvRenderer::Fields& f) { f.appearanceScreenWhiteMeasured = !f.appearanceScreenWhiteMeasured; });
			checkLiveField("appearanceHonourL11", [](VpvRenderer::Fields& f) { f.appearanceHonourL11 = !f.appearanceHonourL11; });
			checkLiveField("intentBlack", [](VpvRenderer::Fields& f) {
				f.intentBlack = (f.intentBlack == BlackIntentMode::Report
					? BlackIntentMode::Off : BlackIntentMode::Report);
			});
			checkLiveField("intentDisplay", [](VpvRenderer::Fields& f) { f.intentDisplay = !f.intentDisplay; });
			checkLiveField("temporalDither", [](VpvRenderer::Fields& f) { f.temporalDither = (f.temporalDither == "vp" ? "libplacebo" : "vp"); });
			checkLiveField("rebaseKernelMatch", [](VpvRenderer::Fields& f) { f.rebaseKernelMatch = !f.rebaseKernelMatch; });
			checkLiveField("sourceResolutionTextGuard", [](VpvRenderer::Fields& f) { f.sourceResolutionTextGuard = !f.sourceResolutionTextGuard; });
			checkLiveField("sourceResolutionMixedGuard", [](VpvRenderer::Fields& f) { f.sourceResolutionMixedGuard = !f.sourceResolutionMixedGuard; });
			checkLiveField("sourceResolutionLatchFixes", [](VpvRenderer::Fields& f) { f.sourceResolutionLatchFixes = !f.sourceResolutionLatchFixes; });
			checkLiveField("sourceResolutionCutFixes", [](VpvRenderer::Fields& f) { f.sourceResolutionCutFixes = !f.sourceResolutionCutFixes; });
			checkLiveField("sourceGeometryDetect", [](VpvRenderer::Fields& f) { f.sourceGeometryDetect = (f.sourceGeometryDetect == "conventional" ? "off" : "conventional"); });
			checkLiveField("sourceResolutionFrameBound", [](VpvRenderer::Fields& f) { f.sourceResolutionFrameBound = !f.sourceResolutionFrameBound; });
			checkLiveField("activePictureStartupHold", [](VpvRenderer::Fields& f) { f.activePictureStartupHold = !f.activePictureStartupHold; });
			checkLiveField("sourceResolutionEngageMaxWait", [](VpvRenderer::Fields& f) { f.sourceResolutionEngageMaxWait += 2.0; });
			checkLiveField("sourceResolutionCrossfade", [](VpvRenderer::Fields& f) { f.sourceResolutionCrossfade += 0.5; });
			checkLiveField("sourceResolutionReleaseFade", [](VpvRenderer::Fields& f) { f.sourceResolutionReleaseFade += 0.05; });
			checkLiveField("pulldownFixes", [](VpvRenderer::Fields& f) { f.pulldownFixes = !f.pulldownFixes; });
			checkLiveField("timingContinuityFixes", [](VpvRenderer::Fields& f) { f.timingContinuityFixes = !f.timingContinuityFixes; });
			checkLiveField("cadenceClassFixes", [](VpvRenderer::Fields& f) { f.cadenceClassFixes = !f.cadenceClassFixes; });
			checkLiveField("motionHistoryFixes", [](VpvRenderer::Fields& f) { f.motionHistoryFixes = !f.motionHistoryFixes; });
			checkLiveField("vectorDemand", [](VpvRenderer::Fields& f) { f.vectorDemand = !f.vectorDemand; });
			checkLiveField("engineOffForced", [](VpvRenderer::Fields& f) { f.engineOffForced += "forced;"; });
			checkLiveField("presentEveryVsyncWithheld", [](VpvRenderer::Fields& f) { f.presentEveryVsyncWithheld = !f.presentEveryVsyncWithheld; });
			checkLiveField("queueTimingFixes", [](VpvRenderer::Fields& f) { f.queueTimingFixes = !f.queueTimingFixes; });
			checkLiveField("generalRateFixes", [](VpvRenderer::Fields& f) { f.generalRateFixes = !f.generalRateFixes; });
			checkLiveField("efficiencyFixes", [](VpvRenderer::Fields& f) { f.efficiencyFixes = !f.efficiencyFixes; });
			checkLiveField("renderAhead", [](VpvRenderer::Fields& f) { f.renderAhead = !f.renderAhead; });
			checkLiveField("dejudderGate", [](VpvRenderer::Fields& f) { f.dejudderGate = (f.dejudderGate == "period" ? "off" : "period"); });
			checkLiveField("renderAheadUtilisation", [](VpvRenderer::Fields& f) { f.renderAheadUtilisation += 0.07; });
			checkLiveField("renderAheadQueueCredit", [](VpvRenderer::Fields& f) { f.renderAheadQueueCredit = !f.renderAheadQueueCredit; });
			checkLiveOnlySnapshotField("profileValues", [](VpvRenderer::Fields& f) { f.profileValues += "k=v;"; });
			checkLiveOnlySnapshotField("vpvCameraSnapshot", [](VpvRenderer::Fields& f) { f.vpvCameraSnapshot += "camera_model=on;"; });
			checkLiveOnlySnapshotField("vpvSkeletonSnapshot", [](VpvRenderer::Fields& f) { f.vpvSkeletonSnapshot += "analysis_lane=on;"; });

			// CF-C AMBIENT: 169 - 3 retired fields + 1 sceneCameraModel (owner 28 Dec 2026 camera spec) = 167 live fields.
			Assert::AreEqual(167, liveFieldsChecked, L"Every single one of the 167 CopyLive fields must be checked individually");

			allLiveEdited.dvFidelity = DvFidelity::AllSwitchesOn();
			{
				VpvRenderer::Fields dvCand = base;
				dvCand.dvFidelity = DvFidelity::AllSwitchesOn();
				const std::string dvCandFp = VpvRendererSettings::Fingerprint(dvCand, false);
				Assert::AreNotEqual(baseFp, dvCandFp,
					L"Mutation did not change Fingerprint(..., false) for live field: dvFidelity");
				VpvRenderer::Fields dvCopied = base;
				VpvRendererSettings::CopyLive(dvCopied, dvCand);
				Assert::AreEqual(dvCandFp, VpvRendererSettings::Fingerprint(dvCopied, false),
					L"CopyLive missed live-safe field: dvFidelity");
			}

			VpvRenderer::Fields copiedAll = base;
			VpvRendererSettings::CopyLive(copiedAll, allLiveEdited);
			Assert::AreEqual(VpvRendererSettings::Fingerprint(allLiveEdited, false),
				VpvRendererSettings::Fingerprint(copiedAll, false),
				L"Combined CopyLive of all 169 mutated fields must match Fingerprint(..., false)");
			Assert::AreEqual(VpvRendererSettings::Fingerprint(allLiveEdited, true),
				VpvRendererSettings::Fingerprint(copiedAll, true),
				L"Combined CopyLive of all 169 mutated fields must match Fingerprint(..., true)");

			// Negative control: each of the 7 IsVpvRestartKey fields MUST NOT be copied by CopyLive.
			auto checkRestartKeyNotCopied = [&](const char* name, std::function<void(VpvRenderer::Fields&)> mutate) {
				VpvRenderer::Fields rNext = base;
				mutate(rNext);
				VpvRenderer::Fields rCopy = base;
				VpvRendererSettings::CopyLive(rCopy, rNext);
				Assert::AreNotEqual(VpvRendererSettings::Fingerprint(rNext, false),
					VpvRendererSettings::Fingerprint(rCopy, false),
					(std::wstring(L"Restart key must remain outside CopyLive: ") + std::wstring(name, name + std::strlen(name))).c_str());
			};
			checkRestartKeyNotCopied("pipeline_original_pathway", [](VpvRenderer::Fields& f) { f.pipelineOriginalPathway = !f.pipelineOriginalPathway; });
			checkRestartKeyNotCopied("pipeline_order", [](VpvRenderer::Fields& f) { f.pipelineOrder = "scaling.rebase"; });
			checkRestartKeyNotCopied("pipeline_entrance_once", [](VpvRenderer::Fields& f) { f.pipelineEntranceOnce = !f.pipelineEntranceOnce; });
			checkRestartKeyNotCopied("output_segments_merged", [](VpvRenderer::Fields& f) { f.outputSegmentsMerged = !f.outputSegmentsMerged; });
			checkRestartKeyNotCopied("frame_analysis_store", [](VpvRenderer::Fields& f) { f.frameAnalysisStore = !f.frameAnalysisStore; });
			checkRestartKeyNotCopied("resync_event", [](VpvRenderer::Fields& f) { f.resyncEvent = "on"; });
			checkRestartKeyNotCopied("entrance_gpu_drain", [](VpvRenderer::Fields& f) { f.entranceGpuDrain = "finish"; });
		}

		// C1-AUDIT-FIX HIGH-1: toggling any of the 14 DV metadata fidelity switches must be live-copied
		// by CopyLive so LiveProfileSettingsCompatible stays true (no full renderer restart).
		TEST_METHOD(CopyLiveCopiesEveryDvFidelitySwitchIndependently)
		{
			VpvRenderer::Fields base;
			(void)VpvRendererSettings::PostLoad(base, false);
			const std::string baseFp = VpvRendererSettings::Fingerprint(base, false);
			const DvFidelity::SwitchKey* keys = DvFidelity::SwitchKeys();
			Assert::AreEqual<size_t>(14, DvFidelity::SwitchCount(), L"14 DV fidelity switches");
			for (size_t i = 0; i < DvFidelity::SwitchCount(); ++i)
			{
				VpvRenderer::Fields next = base;
				next.dvFidelity.*(keys[i].member) = true;
				const std::string nextFp = VpvRendererSettings::Fingerprint(next, false);
				Assert::AreNotEqual(baseFp, nextFp,
					(std::wstring(L"Fingerprint must hash DV fidelity switch: ") + std::wstring(keys[i].key, keys[i].key + std::strlen(keys[i].key))).c_str());

				VpvRenderer::Fields copied = base;
				VpvRendererSettings::CopyLive(copied, next);
				Assert::IsTrue(copied.dvFidelity.*(keys[i].member),
					(std::wstring(L"CopyLive must copy DV fidelity switch: ") + std::wstring(keys[i].key, keys[i].key + std::strlen(keys[i].key))).c_str());
				Assert::AreEqual(nextFp, VpvRendererSettings::Fingerprint(copied, false),
					(std::wstring(L"CopyLive must match Fingerprint for DV fidelity switch: ") + std::wstring(keys[i].key, keys[i].key + std::strlen(keys[i].key))).c_str());
			}
		}

		// P-CONFIG D11 (owner 12-05): interpolation_grain=blend and dither_vectors=own are removed. A file that still holds
		// them (never opened in Config) reads exactly as the defaults (preserve / auto): same effective settings, same
		// fingerprint. An invalid value stays a validation fault (negative control).
		TEST_METHOD(D11RetiredBlendAndOwnReadAsTheDefaults)
		{
			auto fingerprintOf = [](const std::string& body)
			{
				VpvTestSupport::ScopedTempFile file(VpvTestSupport::UniqueTempPath("vpv_d11_retired", ".cfg"));
				{
					std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open(), L"D11: failed to write the fixture");
					out << "[vprenderer]\n" << body;
				}
				ConfigFile config;
				Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"D11: the fixture loads");
				VpvRenderer::Fields fields;
				VpvRendererSettings::ReadProfile(config, "vprenderer", "vprenderer", false, fields);
				(void)VpvRendererSettings::PostLoad(fields, false);
				return VpvRendererSettings::Fingerprint(fields, true);
			};
			const std::string defaults = fingerprintOf("");
			Assert::AreEqual(defaults, fingerprintOf("interpolation_grain: preserve\ndither_vectors: auto\n"),
				L"D11: the explicit defaults read as the defaults");
			Assert::AreEqual(defaults, fingerprintOf("interpolation_grain: blend\n"), L"D11: a saved blend must read as preserve");
			Assert::AreEqual(defaults, fingerprintOf("dither_vectors: own\n"), L"D11: a saved own must read as auto");
			Assert::AreNotEqual(defaults, fingerprintOf("dejudder_gate: period\n"),
				L"D11 negative control: a live setting away from its default still changes the fingerprint");
			using RendererProfileConfig::ProfileSchemaHooks::Verdict;
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "interpolation_grain", "foo") == Verdict::Invalid,
				L"D11 negative control: an invalid interpolation_grain value is still a validation fault");
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "dither_vectors", "foo") == Verdict::Invalid,
				L"D11 negative control: an invalid dither_vectors value is still a validation fault");
		}

		// P-CONFIG D11 runtime notice: parsing a file that still holds a removed value raises exactly ONE visible notice per
		// key per session (RetiredChoice, shown through the FallbackCatalog entry "retired setting value"); re-parsing the
		// same profile adds none. Negative controls: the default values and an invalid value raise no notice, and the
		// invalid value is still a validation fault.
		TEST_METHOD(D11RetiredValuesRaiseOneVisibleNoticePerKeyPerSession)
		{
			ScopedParseNoticeSession sessionGuard;
			Assert::IsTrue(RetiredChoice::SessionCount() == 0, L"D11: the session starts with no notice");
			Assert::IsTrue(!!RetiredChoice::Find("interpolation_grain", "blend"), L"D11: blend is a retired interpolation_grain value");
			Assert::IsTrue(!!RetiredChoice::Find("dither_vectors", "own"), L"D11: own is a retired dither_vectors value");
			Assert::IsFalse(!!RetiredChoice::Find("interpolation_grain", "preserve"), L"D11 negative control: the default is not retired");
			Assert::IsFalse(!!RetiredChoice::Find("interpolation_grain", "foo"), L"D11 negative control: an invalid value is not retired");
			auto parse = [](const std::string& body)
			{
				VpvTestSupport::ScopedTempFile file(VpvTestSupport::UniqueTempPath("vpv_d11_notice", ".cfg"));
				{
					std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
					Assert::IsTrue(out.is_open(), L"D11: failed to write the fixture");
					out << "[vprenderer.Cinema]\n" << body;
				}
				ConfigFile config;
				Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"D11: the fixture loads");
				VpvRenderer::Fields fields;
				VpvRendererSettings::ReadProfile(config, "vprenderer.cinema", "Cinema", false, fields);
			};
			parse("interpolation_grain: preserve\ndither_vectors: auto\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 0, L"D11 negative control: the defaults raise a notice");
			parse("interpolation_grain: foo\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 0, L"D11 negative control: an invalid value raises a retired-value notice");
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "interpolation_grain", "foo") ==
				RendererProfileConfig::ProfileSchemaHooks::Verdict::Invalid, L"D11 negative control: foo is still a validation fault");
			parse("interpolation_grain: blend\ndither_vectors: own\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 2, L"D11: one notice per retired key");
			const std::string text = RetiredChoice::SessionText();
			Assert::IsTrue(text.find("interpolation_grain") != std::string::npos && text.find("dither_vectors") != std::string::npos,
				L"D11: the session notice names both keys");
			parse("interpolation_grain: blend\ndither_vectors: own\n");
			Assert::IsTrue(RetiredChoice::SessionCount() == 2, L"D11: re-parsing the same profile raised a second notice");
			Assert::IsTrue(RetiredChoice::SessionText() == text, L"D11: re-parsing changed the session notice");
			Assert::IsFalse(RetiredChoice::Report("vprenderer.cinema", "interpolation_grain", "blend"),
				L"D11: a second report of the same key in the session was not refused");
			const FallbackCatalog::Decision shown = FallbackCatalog::RetiredSettingValues(text);
			Assert::IsTrue(shown.engaged && shown.id == "retired setting value" && shown.reason.find("interpolation_grain") != std::string::npos,
				L"D11: the notice is not the visible \"retired setting value\" entry naming the key");
			Assert::IsFalse(FallbackCatalog::RetiredSettingValues(std::string()).engaged,
				L"D11 negative control: no retired value, no visible entry");
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string("retired setting value")) != ids.end(),
				L"D11: \"retired setting value\" is not in FallbackCatalog::AllIds");
		}
	};

	// X4 A-5 (preflight-fix-spec section X4): the renderer read RetiredChoice::SessionText() (a std::string built under a lock)
	// every frame for a notice that changes at most a few times per session. RetiredChoice::SessionGeneration() lets the host
	// sync on change only (as rateAssumedSynced does): it must change whenever, and only when, the session text changes.
	// Compile-RED at 7f7640ac0 (SessionGeneration does not exist). Order-independent: every check is a delta from a baseline
	// taken after ResetSessionForTests (whether the reset itself moves the generation is not part of the contract).
	TEST_CLASS(RetiredChoiceSessionGenerationTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GenerationChangesOncePerNewRetiredChoiceAndNotOnReadsOrRenotes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GenerationChangesOncePerNewRetiredChoiceAndNotOnReadsOrRenotes)
		{
			ScopedParseNoticeSession sessionGuard;
			const uint64_t g0 = RetiredChoice::SessionGeneration();
			Assert::IsTrue(RetiredChoice::SessionText().empty(), L"precondition: no notice after the reset");
			for (int i = 0; i < 3; ++i)
				Assert::IsTrue(RetiredChoice::SessionText().empty(), L"precondition: reads of an empty session stay empty");
			Assert::IsTrue(RetiredChoice::SessionGeneration() == g0, L"A-5: reading SessionText moved the generation");

			Assert::IsTrue(RetiredChoice::Report("vprenderer.cinema", "interpolation_grain", "blend"), L"precondition: a new notice");
			const uint64_t g1 = RetiredChoice::SessionGeneration();
			Assert::IsTrue(g1 != g0, L"A-5: noting a new retired choice did not change the generation");
			const std::string text1 = RetiredChoice::SessionText();
			// SessionText itself is unchanged by A-5: the same one-line format as at 7f7640ac0.
			Assert::AreEqual(std::string("interpolation_grain: blend -> preserve in [vprenderer.cinema]"), text1,
				L"A-5: SessionText's content changed");
			for (int i = 0; i < 3; ++i)
				Assert::AreEqual(text1, RetiredChoice::SessionText(), L"A-5: repeated reads changed the text");
			Assert::IsTrue(RetiredChoice::SessionGeneration() == g1, L"A-5: repeated SessionText reads moved the generation");

			// A re-note of the same choice (same key, same section) changes neither the text nor the generation.
			Assert::IsFalse(RetiredChoice::Report("vprenderer.cinema", "interpolation_grain", "blend"), L"precondition: not a new notice");
			Assert::AreEqual(text1, RetiredChoice::SessionText(), L"precondition: a re-note keeps the text");
			Assert::IsTrue(RetiredChoice::SessionGeneration() == g1, L"A-5: re-noting the same choice moved the generation");
			// Negative control: a value that is not retired is not a note at all.
			Assert::IsFalse(RetiredChoice::Report("vprenderer.cinema", "interpolation_grain", "preserve"), L"precondition: not retired");
			Assert::IsTrue(RetiredChoice::SessionGeneration() == g1, L"A-5: a non-retired value moved the generation");

			// A second new retired choice: the text changes and the generation changes once more.
			Assert::IsTrue(RetiredChoice::Report("vprenderer.cinema", "dither_vectors", "own"), L"precondition: a second new notice");
			const uint64_t g2 = RetiredChoice::SessionGeneration();
			const std::string text2 = RetiredChoice::SessionText();
			Assert::IsTrue(text2 != text1, L"precondition: the second notice changes the text");
			Assert::IsTrue(g2 != g1 && g2 != g0, L"A-5: the second new retired choice did not give a new generation");
			Assert::AreEqual(text2, RetiredChoice::SessionText(), L"A-5: repeated reads changed the text");
			Assert::IsTrue(RetiredChoice::SessionGeneration() == g2, L"A-5: a read after the second notice moved the generation");
		}

		// "Bumped when the session text changes": the same key reported from another profile section extends the text (the
		// notice names every section), so the host's cached text would go stale if the generation stayed.
		BEGIN_TEST_METHOD_ATTRIBUTE(GenerationChangesWhenAnotherSectionExtendsTheText)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GenerationChangesWhenAnotherSectionExtendsTheText)
		{
			ScopedParseNoticeSession sessionGuard;
			Assert::IsTrue(RetiredChoice::Report("vprenderer.cinema", "interpolation_grain", "blend"), L"precondition: a new notice");
			const uint64_t g1 = RetiredChoice::SessionGeneration();
			const std::string text1 = RetiredChoice::SessionText();
			Assert::IsFalse(RetiredChoice::Report("vprenderer.film", "interpolation_grain", "blend"),
				L"precondition: the same key is not a second notice");
			const std::string text2 = RetiredChoice::SessionText();
			Assert::AreEqual(std::string("interpolation_grain: blend -> preserve in [vprenderer.cinema], [vprenderer.film]"), text2,
				L"precondition: the notice names both sections");
			Assert::IsTrue(RetiredChoice::SessionGeneration() != g1, L"A-5: the text changed but the generation did not");
			const uint64_t g2 = RetiredChoice::SessionGeneration();
			Assert::IsFalse(RetiredChoice::Report("vprenderer.film", "interpolation_grain", "blend"), L"precondition: a re-note");
			Assert::IsTrue(RetiredChoice::SessionGeneration() == g2 && RetiredChoice::SessionText() == text2,
				L"A-5: re-noting a known section moved the generation or the text");
			Assert::IsTrue(text1 != text2, L"negative control: the two texts differ, so the check above is not vacuous");
		}
	};

	TEST_CLASS(VpvConfigThreadSafetyLiveCopyAndRestartPolicyTests)
	{
	public:
		struct DummyModel
		{
			int tag = 0;
		};
		static bool ReadDummyOk(const ConfigFile&, DummyModel& m, std::string&)
		{
			m.tag = 11;
			return true;
		}
		static bool ReadDummyFail(const ConfigFile&, DummyModel&, std::string& err)
		{
			err = "host profile fault";
			return false;
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrentRunReadIsolatesThreadLocalCallbacksAndCleansUpOnExit)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrentRunReadIsolatesThreadLocalCallbacksAndCleansUpOnExit)
		{
			ConfigFile cfg;
			std::atomic<int> failures{ 0 };
			std::vector<std::thread> workers;
			for (int t = 0; t < 6; ++t)
			{
				workers.emplace_back([&, t]() {
					for (int i = 0; i < 80; ++i)
					{
						DummyModel m{};
						std::string err;
						const bool useOk = ((t + i) % 2 == 0);
						const bool res = RendererProfileConfig::ProfileSchemaHooks::RunRead<DummyModel>(
							cfg, m, err, useOk ? &ReadDummyOk : &ReadDummyFail);
						if (useOk && (!res || m.tag != 11))
							failures.fetch_add(1, std::memory_order_relaxed);
						if (!useOk && (res || err != "host profile fault"))
							failures.fetch_add(1, std::memory_order_relaxed);
						if (MainConfigSchema::SchemaHooks::ProfileFault() != nullptr)
							failures.fetch_add(1, std::memory_order_relaxed);
					}
				});
			}
			for (std::thread& th : workers)
				th.join();
			Assert::AreEqual(0, failures.load(), L"RunRead thread_local callbacks must not race or dangle after scope exit");
			Assert::IsTrue(MainConfigSchema::SchemaHooks::ProfileFault() == nullptr);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ApplyOriginalResetsSaturationAndEdgeBlankingAndCopyLivePreservesBlanking)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ApplyOriginalResetsSaturationAndEdgeBlankingAndCopyLivePreservesBlanking)
		{
			VpvRenderer::Fields prev;
			prev.pipelineOriginalPathway = false;
			prev.edgeBlanking = { 0, 0, 0, 0 };

			VpvRenderer::Fields next = prev;
			next.saturation = 30;
			next.edgeBlanking = { 12, 8, 16, 10 };

			// CopyLive must copy edgeBlanking so non-live (restart) fingerprints match on live blank_* edits.
			VpvRenderer::Fields transport = prev;
			VpvRendererSettings::CopyLive(transport, next);
			Assert::AreEqual(12, transport.edgeBlanking.left);
			Assert::AreEqual(8, transport.edgeBlanking.top);
			Assert::AreEqual(16, transport.edgeBlanking.right);
			Assert::AreEqual(10, transport.edgeBlanking.bottom);
			Assert::AreEqual(
				VpvRendererSettings::Fingerprint(next, false),
				VpvRendererSettings::Fingerprint(transport, false),
				L"live edgeBlanking edit must not trigger a false restart fingerprint mismatch");

			// PostLoad on Original pathway must reset both saturation and edgeBlanking to Bill defaults.
			VpvRenderer::Fields orig = next;
			orig.pipelineOriginalPathway = true;
			VpvRendererSettings::PostLoad(orig, false, nullptr);
			Assert::AreEqual(0, orig.saturation, L"Original pathway must reset saturation to 0");
			Assert::AreEqual(0, orig.edgeBlanking.left, L"Original pathway must reset edgeBlanking.left to 0");
			Assert::AreEqual(0, orig.edgeBlanking.top);
			Assert::AreEqual(0, orig.edgeBlanking.right);
			Assert::AreEqual(0, orig.edgeBlanking.bottom);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(IsVpvRestartKeyMatchesAllGlobalDisplaySectionsOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(IsVpvRestartKeyMatchesAllGlobalDisplaySectionsOnly)
		{
			const char* restartKeys[] = {
				"pipeline_original_pathway", "pipeline_order", "pipeline_entrance_once",
				"output_segments_merged", "frame_analysis_store", "resync_event", "entrance_gpu_drain"
			};
			const char* globalSections[] = { "vpv", "vprenderer", "vpvr.display", "display" };
			for (const char* sec : globalSections)
			{
				for (const char* key : restartKeys)
				{
					Assert::IsTrue(Vpv::ApplyPolicyDetail::IsVpvRestartKey(sec, key),
						L"restart key must be classified as restart across all global display sections");
				}
				Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey(sec, "deband_vp"),
					L"negative control: live key must not classify as restart");
			}
			for (const char* key : restartKeys)
			{
				Assert::IsFalse(Vpv::ApplyPolicyDetail::IsVpvRestartKey("vprenderer.cinema", key),
					L"negative control: named profile section is not a global restart section");
			}
		}
	};
}
