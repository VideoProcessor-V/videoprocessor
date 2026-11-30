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
#include <VP-V/modules/control/config/VpvRendererSettings.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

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
			char tempDir[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
			const std::string path = std::string(tempDir) + "vpv_a2_retired_per_" + std::to_string(GetCurrentProcessId()) + ".cfg";
			struct RemoveGuard { std::string p; ~RemoveGuard() { DeleteFileA(p.c_str()); } } guard{ path };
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
		TEST_METHOD(PipelineSlotsOffIsCaseInsensitiveAndExactTokenMatched)
		{
			// Mixed-case disable: Colour.Appearance disables the appearance slot so ambient_adapt is NOT replaced.
			{
				VpvRenderer::Fields fields;
				fields.pipelineOriginalPathway = false;
				fields.appearance = true;
				fields.appearanceStrength = 1.0;
				fields.ambientAdapt = true;
				fields.pipelineSlotsOff = "Colour.Appearance";

				VpvRendererSettings::PostLoad(fields, false, nullptr);

				Assert::IsFalse(fields.ambientAdaptReplaced,
					L"S4-L1: mixed-case 'Colour.Appearance' in pipeline_slots_off must disable appearance and not replace ambient_adapt");
				Assert::IsTrue(fields.ambientAdapt,
					L"S4-L1: mixed-case 'Colour.Appearance' in pipeline_slots_off must keep ambient_adapt enabled");
			}

			// Negative control (substring trap): 'colour.appearance_v2' is NOT 'colour.appearance',
			// so appearance still runs and replaces ambient_adapt.
			{
				VpvRenderer::Fields fields;
				fields.pipelineOriginalPathway = false;
				fields.appearance = true;
				fields.appearanceStrength = 1.0;
				fields.ambientAdapt = true;
				fields.pipelineSlotsOff = "colour.appearance_v2";

				VpvRendererSettings::PostLoad(fields, false, nullptr);

				Assert::IsTrue(fields.ambientAdaptReplaced,
					L"S4-L1 negative control: 'colour.appearance_v2' must NOT match 'colour.appearance' (ambientAdaptReplaced must be true)");
				Assert::IsFalse(fields.ambientAdapt,
					L"S4-L1 negative control: 'colour.appearance_v2' must NOT disable appearance (ambientAdapt must be forced false)");
			}
		}

		// S4-L1: ReadGlobal normalizes pipeline_slots_off and pipeline_order to lowercase.
		TEST_METHOD(ReadGlobalNormalizesPipelineSlotListsToLowercase)
		{
			static std::atomic<unsigned> seq{ 0 };
			const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
			char tempDir[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0, L"S4-L1: GetTempPathA failed");
			const std::string tempPath = std::string(tempDir) +
				"vpv_s4_l1_readglobal_" + std::to_string(stamp) + "_" + std::to_string(seq.fetch_add(1)) + ".cfg";
			struct RemoveOnExit
			{
				std::string p;
				~RemoveOnExit()
				{
					DeleteFileA(p.c_str());
				}
			} cleanup{ tempPath };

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
				static std::atomic<unsigned> seq{ 0 };
				const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
				char tempDir[MAX_PATH] = {};
				Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
				const std::string path = std::string(tempDir) + "vpv_w23_cfg_h2_" +
					std::to_string(stamp) + "_" + std::to_string(seq.fetch_add(1)) + ".cfg";
				struct RemoveGuard { std::string p; ~RemoveGuard() { DeleteFileA(p.c_str()); } } guard{ path };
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
					"camera_link: report\n",
					validCfg);
				std::string err;
				Assert::IsTrue(MainConfigSchema::Validate(validCfg, err), std::wstring(err.begin(), err.end()).c_str());
				Assert::IsTrue(RendererProfileConfig::ValidateOwnedSections(validCfg, err), std::wstring(err.begin(), err.end()).c_str());
				Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::ValidateSections(validCfg, err));
				const Vpv::Skeleton::Settings skel = Vpv::Skeleton::Parse(validCfg);
				Assert::IsTrue(skel.laneProblems.empty(), L"valid [vpv.skeleton] must produce zero laneProblems");
				const Vpv::Camera::CameraSettings cam = Vpv::Camera::Parse(validCfg);
				Assert::IsTrue(cam.model && cam.aheadFit && cam.problems.empty() && cam.unknownKeys.empty());
			}

			// 2a. Negative controls (section ownership): typo [vpv.*] sections are owned by RendererProfileConfig
			//     and rejected by RendererProfileConfig::ValidateOwnedSections.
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
				Assert::IsFalse(RendererProfileConfig::ValidateOwnedSections(badCfg, err),
					L"W23-CFG-H2: typo [vpv.*] section must be rejected by RendererProfileConfig::ValidateOwnedSections");
				Assert::IsFalse(err.empty(), L"rejected typo section must report a non-empty error");
			}

			// 2b. Negative controls (key/value schema): unknown/invalid keys inside [vpv], [vpv.camera], and [vpv.skeleton]
			//     must fail MainConfigSchema::Validate, while HostOnlyScope lets the host-only validation pass ignore VP-V faults.
			const char* const badConfigs[] = {
				"[vpv]\nunknown_key: 1\n",
				"[vpv.camera]\ncamera_modle: on\n",
				"[vpv.camera]\ncamera_model: maybe\n",
				"[vpv.camera]\ncamera_model_overlay: neon\n",
				"[vpv.skeleton]\nanalysis_lnae: on\n",
				"[vpv.skeleton]\nanalysis_lane: turbo\n",
				"[vpv.skeleton]\nanalysis_lane_chunk_us: 9999999\n",
				"[vpv.skeleton]\ncamera_link: invalid_mode\n"
			};
			for (const char* badText : badConfigs)
			{
				ConfigFile badCfg;
				loadCfg(badText, badCfg);
				std::string err;
				Assert::IsFalse(MainConfigSchema::Validate(badCfg, err),
					L"W23-CFG-H2: unknown/invalid [vpv.*] key must be rejected by MainConfigSchema::Validate");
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
				static std::atomic<unsigned> seq{ 0 };
				const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
				char tempDir[MAX_PATH] = {};
				Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
				const std::string path = std::string(tempDir) + "vpv_w23_cfg_h1_" +
					std::to_string(stamp) + "_" + std::to_string(seq.fetch_add(1)) + ".cfg";
				struct RemoveGuard { std::string p; ~RemoveGuard() { DeleteFileA(p.c_str()); } } guard{ path };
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

				auto dumpFor = [&](const char* cfgBody) -> std::string {
					static std::atomic<unsigned> dumpSeq{ 0 };
					const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
					char tempDir[MAX_PATH] = {};
					Assert::IsTrue(GetTempPathA(MAX_PATH, tempDir) != 0);
					const std::string p = std::string(tempDir) + "vpv_dump_snap_" +
						std::to_string(stamp) + "_" + std::to_string(dumpSeq.fetch_add(1)) + ".cfg";
					struct RmGuard { std::string path; ~RmGuard() { DeleteFileA(path.c_str()); } } rm{ p };
					{
						std::ofstream out(p, std::ios::binary | std::ios::trunc);
						out << "[vprenderer]\n" << cfgBody;
					}
					std::vector<char> buf(1 << 20, '\0');
					const int n = dumpFn(p.c_str(), buf.data(), static_cast<int>(buf.size()));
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

		// Slice 4 HIGH-03, Slice 6 HIGH-02, Slice 7 HIGH-02: CopyLive must copy EVERY non-restart
		// field hashed by Fingerprint(..., false) so LiveProfileSettingsCompatible agrees 100% with
		// Vpv::ApplyPolicy::IsVpvRestartKey (and every one of the 7 restart keys must remain incompatible).
		TEST_METHOD(CopyLiveMatchesFingerprintForAllLiveSafeFieldsAndRejectsSevenRestartKeys)
		{
			VpvRenderer::Fields base;
			(void)VpvRendererSettings::PostLoad(base, false);

			VpvRenderer::Fields liveEdited = base;
			liveEdited.dejudderLandingCheck = !base.dejudderLandingCheck;
			liveEdited.dejudderPulldown = !base.dejudderPulldown;
			liveEdited.nativeRgbIngest = !base.nativeRgbIngest;
			liveEdited.dvTunnelGpuUnpack = !base.dvTunnelGpuUnpack;
			liveEdited.dvTrims = !base.dvTrims;
			liveEdited.dvTunnelFixes = !base.dvTunnelFixes;
			liveEdited.sourceRange = "full";
			liveEdited.sourceResolution = "auto";
			liveEdited.dvToneMapping = "vp";
			liveEdited.dvDisplayMapping = "on";
			liveEdited.dvPostDecodeDeband = "on";
			liveEdited.dvCompareCaptureFolder = "C:\\temp\\dv";
			liveEdited.sourceResolutionAutoMinConfidence = 0.88;
			liveEdited.sourceResolutionEvidenceShots = 5;
			liveEdited.sourceResolutionEvidenceSeconds = 4.5;
			liveEdited.debandVp = "medium";
			liveEdited.lowBitrateHandling = "on";
			liveEdited.pipelineSlotsOff = "repair.deband";
			liveEdited.calibrationLutStage = "vp";
			liveEdited.calibrationLutStageConfigured = "vp";
			liveEdited.ditherNeed = "on";
			liveEdited.hdrInference = "on";
			liveEdited.ssimBitrateAware = !base.ssimBitrateAware;
			liveEdited.ssimBitrateFloor = 0.42f;
			liveEdited.motionAheadFrames = 3;
			liveEdited.opticalFlow = !base.opticalFlow;
			liveEdited.opticalFlowGlobal = !base.opticalFlowGlobal;
			liveEdited.opticalFlowGlobalFallback = !base.opticalFlowGlobalFallback;
			liveEdited.opticalFlowCostTrust = !base.opticalFlowCostTrust;
			liveEdited.opticalFlowFbCheck = !base.opticalFlowFbCheck;
			liveEdited.opticalFlowOnDemand = "on";
			liveEdited.debandVpGrainGuard = !base.debandVpGrainGuard;
			liveEdited.debandVpGrainSplit = !base.debandVpGrainSplit;
			liveEdited.detailPulseStabilise = !base.detailPulseStabilise;
			liveEdited.detailPulseCap = 1.75;
			liveEdited.detailPulseFast = !base.detailPulseFast;
			liveEdited.textureRestore = !base.textureRestore;
			liveEdited.textureRestoreCap = 2.25;
			liveEdited.cutSoftReset = !base.cutSoftReset;
			liveEdited.interpolation = InterpolationPolicy::Mode::Always;
			liveEdited.intentContent = !base.intentContent;
			liveEdited.ambientAdapt = !base.ambientAdapt;
			liveEdited.appearance = !base.appearance;
			liveEdited.temporalDither = "auto";
			liveEdited.rebaseKernelMatch = !base.rebaseKernelMatch;
			liveEdited.pulldownFixes = !base.pulldownFixes;
			liveEdited.timingContinuityFixes = !base.timingContinuityFixes;
			liveEdited.cadenceClassFixes = !base.cadenceClassFixes;
			liveEdited.motionHistoryFixes = !base.motionHistoryFixes;
			liveEdited.vectorDemand = !base.vectorDemand;
			liveEdited.queueTimingFixes = !base.queueTimingFixes;
			liveEdited.generalRateFixes = !base.generalRateFixes;
			liveEdited.efficiencyFixes = !base.efficiencyFixes;
			liveEdited.renderAhead = !base.renderAhead;
			liveEdited.dejudderGate = "strict";
			liveEdited.renderAheadUtilisation = 0.72;
			liveEdited.renderAheadQueueCredit = !base.renderAheadQueueCredit;

			VpvRenderer::Fields copied = base;
			VpvRendererSettings::CopyLive(copied, liveEdited);
			Assert::AreEqual(VpvRendererSettings::Fingerprint(liveEdited, false),
				VpvRendererSettings::Fingerprint(copied, false),
				L"Every live-safe field hashed in Fingerprint(..., false) must be copied by CopyLive");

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
	};
}
