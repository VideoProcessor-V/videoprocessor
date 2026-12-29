// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CORE-3 COMPILE-ONLY reds (spec: core2-3-spec.md, "Red tests" T4-T6; T7 below). This file uses API that does not
// exist on c9a7edae8, so it does NOT compile there: EXCLUDE IT from the c9a7 red run (the runtime reds are in
// Core3AppliedSettingsTests.cpp). After the fix every test here must pass.
//
//   T4  applied sections beat the file (S2): SettingsApplied carrying the renderer's [vpv.skeleton] / [vpv.camera] maps is applied
//       from the maps, with no loader call
//   T5  parser round trip: ParseSection(GetSectionValues(cfg)) equals Parse(cfg) field by field, for every known key of both sections,
//       mixed case, leading '-', invalid values and an unknown key (guards against a regression to the lossy snapshot strings)
//   T6  Original unchanged: SettingsApplied code 1 with sections asking for the lane and the camera link builds neither, reads no file
//   T7  the production feed: VpvRendererSettings::ReadBase fills vpvSkeletonValues / vpvCameraValues with the loaded file's verbatim
//       GetSectionValues maps (empty when the section is absent): the maps the SettingsApplied emitter hands to the modules
//
// ASSUMED SIGNATURES (the spec's "Chosen fix" 2 and 3; written against the most natural shape):
//   namespace RendererExtension {
//     struct AppliedVpvSections { const std::map<std::string, std::string>* skeleton; const std::map<std::string, std::string>* camera; };
//     struct LifecycleFacts : Context { ...; const void* appliedSections = nullptr; };   // points at an AppliedVpvSections
//   }
//   Vpv::Skeleton::Settings Vpv::Skeleton::ParseSection(const std::map<std::string, std::string>* values);   // SkeletonSettings.h
//   Vpv::Camera::CameraSettings Vpv::Camera::ParseSection(const std::map<std::string, std::string>* values);  // CameraSettings.h
//   VpvRenderer::Fields { ...; std::map<std::string, std::string> vpvSkeletonValues, vpvCameraValues; };   // spec fix 1 (VpvRendererFields.h)
// A null map pointer means "section absent" (defaults), exactly as Parse(cfg) without the section.

#include "Core3AppliedSettingsRig.h"

#include <VP-V/modules/control/config/VpvRendererSettings.h>

#include <map>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Core3AppliedSectionsTestsNs
{
	using namespace Core3Rig;
	using Section = std::map<std::string, std::string>;

	// SettingsApplied with the renderer's applied sections (the stack object lives for the synchronous call, as at the emitter).
	void Applied(Rig& rig, int code, const Section* skeleton, const Section* camera)
	{
		RE::AppliedVpvSections sections{ skeleton, camera };
		RE::LifecycleFacts f = rig.Facts(RE::Lifecycle::SettingsApplied, code);
		f.appliedSections = &sections;
		rig.sk.OnLifecycle(f);
		RE::LifecycleFacts g = rig.Facts(RE::Lifecycle::SettingsApplied, code);
		g.appliedSections = &sections;
		rig.cam.OnLifecycle(g);
	}

	// ---- T5 helpers -------------------------------------------------------------------------------------------------------------
	ConfigFile LoadText(const std::string& text)
	{
		ScopedCfgDir dir(text);
		ConfigFile c;
		Assert::IsTrue(c.Load(dir.hostPath, ConfigFile::ReadPolicy::Fresh), L"precondition: the configuration loads");
		Assert::IsTrue(c.GetWarnings().empty(), L"precondition: no parse warning");
		return c;
	}

	void SameSkeleton(const Vpv::Skeleton::Settings& a, const Vpv::Skeleton::Settings& b)
	{
		Assert::IsTrue(a.lane.mode == b.lane.mode, L"analysis_lane");
		Assert::AreEqual(a.lane.chunkUs, b.lane.chunkUs, L"analysis_lane_chunk_us");
		Assert::IsTrue(a.lane.deterministic == b.lane.deterministic, L"analysis_lane_deterministic");
		Assert::AreEqual(a.lane.testWaitUs, b.lane.testWaitUs, L"analysis_lane_test_wait_ms");
		Assert::IsTrue(a.lane.walk == b.lane.walk, L"source_stats_walk");
		Assert::IsTrue(a.camera == b.camera, L"camera_link");
		Assert::IsTrue(a.gpuGap == b.gpuGap, L"skeleton_gpu_gap");
		Assert::IsTrue(a.grainStorage == b.grainStorage, L"grain_split_storage");
		Assert::IsTrue(a.tapSource == b.tapSource, L"lane_tap_source");
		Assert::AreEqual(a.faceDetect, b.faceDetect, L"face_detect");
		Assert::AreEqual(a.originalPathway, b.originalPathway, L"originalPathway");
		Assert::IsTrue(a.laneProblems == b.laneProblems, L"laneProblems (texts and order, raw values included)");
		Assert::IsTrue(a.cameraProblems == b.cameraProblems, L"cameraProblems (texts, raw value included)");
	}

	void SameCamera(const Vpv::Camera::CameraSettings& a, const Vpv::Camera::CameraSettings& b)
	{
		Assert::IsTrue(a == b, L"every [vpv.camera] key and camera_ahead_fit");
		Assert::IsTrue(a.overlay == b.overlay, L"camera_model_overlay");
		Assert::AreEqual(a.originalPathway, b.originalPathway, L"originalPathway");
		Assert::IsTrue(a.problems == b.problems, L"problems (texts, raw values included)");
		Assert::IsTrue(a.unknownKeys == b.unknownKeys, L"unknownKeys");
	}

	// Every [vpv.camera] key (kCameraKeys + kCameraLinkKeys) with `value(i)`; the overlay gets `overlay`.
	template <typename ValueFn>
	std::string CameraSection(ValueFn value, const char* overlay)
	{
		std::string text = "[vpv.camera]\n";
		size_t i = 0;
		for (size_t k = 0; k < Vpv::Camera::kCameraKeyCount; ++k, ++i)
		{
			const std::string key = Vpv::Camera::kCameraKeys[k];
			text += key + " = " + (key == "camera_model_overlay" ? std::string(overlay) : value(i)) + "\n";
		}
		for (size_t k = 0; k < Vpv::Camera::kCameraLinkKeyCount; ++k, ++i)
			text += std::string(Vpv::Camera::kCameraLinkKeys[k]) + " = " + value(i) + "\n";
		return text;
	}

	// Every [vpv.skeleton] key (Skeleton::Parse's kKnownKeys), valid values in mixed case and with a leading '-'.
	const char* const kSkeletonValid =
		"[vpv.skeleton]\n"
		"Analysis_Lane = On\n"
		"analysis_lane_chunk_us = -1500\n"
		"analysis_lane_deterministic = OFF\n"
		"analysis_lane_test_wait_ms = 7\n"
		"Source_Stats_Walk = Lane\n"
		"skeleton_gpu_gap = After_Render\n"
		"grain_split_storage = Full\n"
		"lane_tap_source = CPU\n"
		"camera_link = -Report\n"
		"face_detect = On\n";

	// Every [vpv.skeleton] key with an invalid value (mixed case, leading '-') and one unknown key.
	const char* const kSkeletonInvalid =
		"[vpv.skeleton]\n"
		"analysis_lane = -Bogus\n"
		"analysis_lane_chunk_us = 99999999\n"
		"analysis_lane_deterministic = Maybe\n"
		"analysis_lane_test_wait_ms = -X\n"
		"source_stats_walk = Sideways\n"
		"skeleton_gpu_gap = Nope\n"
		"grain_split_storage = -Tiny\n"
		"lane_tap_source = GPU\n"
		"camera_link = -Yes\n"
		"face_detect = Sometimes\n"
		"Mystery_Key = 1\n";

	TEST_CLASS(Core3AppliedSectionsTests)
	{
	public:
		// T4 (S2): the renderer applied analysis_lane=off while the file says on: the applied map wins and the loader is never called.
		// Same object: a second apply with analysis_lane=on builds the lane from the map (still no file); a third apply WITHOUT
		// sections reads the file once (the fallback path), which proves the loader is wired and the zero above is meaningful.
		TEST_METHOD(Core3_T4_AppliedSectionsBeatTheFileForTheLane)
		{
			Rig rig("[vpv.skeleton]\nanalysis_lane=on\n");
			rig.ResyncApply("on");
			const Section off{ { "analysis_lane", "off" } };
			const Section on{ { "analysis_lane", "on" } };
			const Section none;
			Applied(rig, 0, &off, &none);
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"the applied off wins over the file's on");
			Assert::IsNull(rig.sk.LaneOf(rig.Host()));
			Assert::AreEqual(0, rig.skLoads.load(), L"no file read when the applied sections are delivered");
			Applied(rig, 0, &on, &none);
			Assert::IsTrue(rig.sk.Active(rig.Host()) && rig.sk.TapRegistered(rig.Host()), L"the applied map drives the lane");
			Assert::AreEqual(0, rig.skLoads.load(), L"still no file read");
			rig.cfg.WriteHost("[vpv.skeleton]\nanalysis_lane=off\n");
			rig.SkLife(RE::Lifecycle::GpuCreated);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"a -1 reconcile keeps the map's on (the file's off is not applied)");
			Assert::AreEqual(0, rig.skLoads.load(), L"the -1 reconcile reads the cache, not the file");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.skLoads.load(), L"negative control: without sections the fallback reads the file once");
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"negative control: and follows it");
		}

		// T4, camera link: camera_link comes from the applied [vpv.skeleton] map and camera_ahead_fit from the applied [vpv.camera]
		// map, never from the file (which says report and has no camera section).
		// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): legacy camera_link never starts the old camera
		// (Active == false, CoreOf == nullptr), while applied maps still drive cached settings and retired-key fallbacks without disk reads.
		TEST_METHOD(Core3_T4_AppliedSectionsBeatTheFileForTheCameraLink)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			const Section linkOff{ { "camera_link", "off" } };
			const Section linkOn{ { "camera_link", "report" } };
			const Section none;
			const Section ahead{ { "camera_ahead_fit", "on" } };
			Applied(rig, 0, &linkOff, &none);
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"retired legacy camera never activates");
			Assert::IsNull(rig.cam.CoreOf(rig.Host()), L"retired legacy camera never constructs a core");
			Assert::IsTrue(rig.CamLines(RE::StatusKind::Fallbacks).empty(), L"applied camera_link=off beats file's report (no retired-key fallback)");
			Assert::AreEqual(0, rig.camLoads.load(), L"no file read when the applied sections are delivered");
			Applied(rig, 0, &linkOn, &ahead);
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"retired legacy camera stays inactive even with camera_link=report");
			Assert::IsNull(rig.cam.CoreOf(rig.Host()), L"no legacy core constructed");
			Assert::IsTrue(rig.cam.CameraSettingsOf(rig.Host()).aheadFit, L"camera_ahead_fit from the applied map (the file has none)");
			Assert::IsTrue(Has(rig.CamLines(RE::StatusKind::Fallbacks), "camera_link, camera_ahead_fit: no longer used"),
				L"applied retired keys surface visibly without reading disk");
			Assert::AreEqual(0, rig.camLoads.load(), L"still no file read");
			rig.CamLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.camLoads.load(), L"negative control: without sections the fallback reads the file once");
			Assert::IsFalse(rig.cam.CameraSettingsOf(rig.Host()).aheadFit, L"negative control: the file's camera section is absent");
			Assert::IsTrue(Has(rig.CamLines(RE::StatusKind::Fallbacks), "camera_link: no longer used"),
				L"negative control: file's camera_link=report surfaces after fallback read");
		}

		// T6: Original (code 1) with applied sections asking for the lane and the camera link: neither is built and no file is read.
		// Same objects: code 0 with the same sections builds the lane and enables scene camera settings (while legacy camera_link
		// never starts, owner 28 Dec 2026 camera spec s2); code 1 tears the lane down and forces camera settings off again.
		TEST_METHOD(Core3_T6_OriginalWithAppliedSectionsBuildsNothingAndReadsNoFile)
		{
			Rig rig("[vpv.skeleton]\nanalysis_lane=on\ncamera_link=report\n");
			rig.ResyncApply("on");
			const Section skeleton{ { "analysis_lane", "on" }, { "camera_link", "report" } };
			const Section none;
			Applied(rig, 1, &skeleton, &none);
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"Original: no lane");
			Assert::IsFalse(rig.sk.TapRegistered(rig.Host()), L"Original: no tap");
			Assert::AreEqual<size_t>(0, rig.sk.HostStates(), L"Original: no lane state");
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"Original: no camera link");
			Assert::IsNull(rig.cam.CoreOf(rig.Host()));
			Assert::IsFalse(rig.cam.CameraSettingsOf(rig.Host()).ModelWanted(), L"Original: camera_model explicitly forced off");
			Assert::IsTrue(rig.CamLines(RE::StatusKind::Fallbacks).empty(), L"Original: no retired-key fallback shown");
			Applied(rig, 0, &skeleton, &none);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"control: the same sections on the VP-V pathway build the lane");
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"retired legacy camera never starts on VP-V either");
			Assert::IsNull(rig.cam.CoreOf(rig.Host()));
			Assert::IsTrue(rig.cam.CameraSettingsOf(rig.Host()).ModelWanted(), L"control: VP-V pathway resolves default camera_model=on");
			Assert::IsTrue(Has(rig.CamLines(RE::StatusKind::Fallbacks), "camera_link: no longer used"), L"control: retired camera_link shown on VP-V");
			Applied(rig, 1, &skeleton, &none);
			Assert::IsFalse(rig.sk.Active(rig.Host()) || rig.sk.TapRegistered(rig.Host()), L"Original again: lane and tap torn down");
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"Original again: legacy camera stays off");
			Assert::IsFalse(rig.cam.CameraSettingsOf(rig.Host()).ModelWanted(), L"Original again: camera_model forced off");
			Assert::IsTrue(rig.CamLines(RE::StatusKind::Fallbacks).empty(), L"Original again: fallbacks cleared");
			rig.SkLife(RE::Lifecycle::GpuCreated);
			rig.CamLife(RE::Lifecycle::GpuCreated);
			Assert::IsFalse(rig.sk.Active(rig.Host()) || rig.cam.Active(rig.Host()), L"a -1 reconcile keeps the cached Original flag");
			Assert::IsFalse(rig.cam.CameraSettingsOf(rig.Host()).ModelWanted(), L"a -1 reconcile keeps cached Original camera_model=off");
			Assert::AreEqual(0, rig.skLoads.load(), L"no file read by the skeleton");
			Assert::AreEqual(0, rig.camLoads.load(), L"no file read by the camera link");
		}

		// T5, [vpv.skeleton]: valid (mixed case, leading '-'), invalid (+ unknown key) and absent section.
		TEST_METHOD(Core3_T5_SkeletonParseSectionEqualsParseForEveryKnownKey)
		{
			const ConfigFile valid = LoadText(kSkeletonValid);
			const Vpv::Skeleton::Settings v = Vpv::Skeleton::Parse(valid);
			Assert::IsTrue(v.lane.mode == VpSkeleton::LaneSettings::Mode::On && v.gpuGap == Vpv::Skeleton::GpuGapMode::AfterRender,
				L"precondition: the valid values took effect");
			Assert::IsTrue(v.camera == Vpv::Skeleton::CameraLinkMode::Report && v.faceDetect && v.lane.chunkUs != 0);
			Assert::IsTrue(v.laneProblems.empty() && v.cameraProblems.empty(), L"precondition: every key is known and valid");
			SameSkeleton(v, Vpv::Skeleton::ParseSection(valid.GetSectionValues(Vpv::Skeleton::kSection)));

			const ConfigFile invalid = LoadText(kSkeletonInvalid);
			const Vpv::Skeleton::Settings i = Vpv::Skeleton::Parse(invalid);
			Assert::IsTrue(i.laneProblems.size() >= 10, L"precondition: nine invalid lane values and one unknown key are listed");
			Assert::AreEqual<size_t>(1, i.cameraProblems.size(), L"precondition: the invalid camera_link is listed");
			SameSkeleton(i, Vpv::Skeleton::ParseSection(invalid.GetSectionValues(Vpv::Skeleton::kSection)));

			const ConfigFile absent = LoadText("[general]\nx=1\n");
			Assert::IsTrue(absent.GetSectionValues(Vpv::Skeleton::kSection) == nullptr, L"precondition: no section");
			SameSkeleton(Vpv::Skeleton::Parse(absent), Vpv::Skeleton::ParseSection(nullptr));
		}

		// T5, [vpv.camera]: every kCameraKeys + kCameraLinkKeys key, valid (alternating On / -off / OFF) and invalid, plus an unknown key.
		TEST_METHOD(Core3_T5_CameraParseSectionEqualsParseForEveryKnownKey)
		{
			const char* const validValues[] = { "On", "-off", "OFF", "-On" };
			const ConfigFile valid = LoadText(CameraSection([&](size_t i) { return std::string(validValues[i % 4]); }, "Residual"));
			const Vpv::Camera::CameraSettings v = Vpv::Camera::Parse(valid);
			Assert::IsTrue(v.problems.empty() && v.unknownKeys.empty(), L"precondition: every key is known and valid");
			Assert::IsTrue(v.model && v.aheadFit && v.overlay == Vpv::Camera::OverlayMode::Residual, L"precondition: values took effect");
			SameCamera(v, Vpv::Camera::ParseSection(valid.GetSectionValues(Vpv::Camera::kSection)));

			const char* const invalidValues[] = { "-Maybe", "On", "Yes" };
			const std::string invalidText = CameraSection([&](size_t i) { return std::string(invalidValues[i % 3]); }, "Sideways") +
				"Camera_Future_Key = on\n";
			const ConfigFile invalid = LoadText(invalidText);
			const Vpv::Camera::CameraSettings i = Vpv::Camera::Parse(invalid);
			Assert::IsTrue(i.problems.size() >= 10 && i.unknownKeys.size() == 1, L"precondition: invalid values and the unknown key listed");
			SameCamera(i, Vpv::Camera::ParseSection(invalid.GetSectionValues(Vpv::Camera::kSection)));

			const ConfigFile absent = LoadText("[general]\nx=1\n");
			SameCamera(Vpv::Camera::Parse(absent), Vpv::Camera::ParseSection(nullptr));
		}

		// T7 (the production feed): ReadBase fills the applied maps from the configuration it loaded, verbatim (a mixed-case key and a
		// leading '-' value stay as GetSectionValues holds them; the canonical snapshot strings are not the source). Negative control:
		// a file without [vpv.camera] gives an empty camera map while the present [vpv.skeleton] is still filled.
		TEST_METHOD(Core3_T7_ReadBaseFillsTheAppliedSectionMapsFromTheLoadedFile)
		{
			const ConfigFile both = LoadText("[vpv.skeleton]\nAnalysis_Lane = On\ncamera_link = -Report\n[vpv.camera]\ncamera_ahead_fit = OFF\n");
			const Section* skeleton = both.GetSectionValues(Vpv::Skeleton::kSection);
			const Section* camera = both.GetSectionValues(Vpv::Camera::kSection);
			Assert::IsTrue(skeleton != nullptr && skeleton->size() == 2, L"precondition: the file's [vpv.skeleton] holds its two keys");
			Assert::IsTrue(camera != nullptr && camera->size() == 1, L"precondition: the file's [vpv.camera] holds its one key");
			VpvRenderer::Fields f;
			VpvRendererSettings::ReadBase(both, f);
			Assert::IsTrue(f.vpvSkeletonValues == *skeleton, L"vpvSkeletonValues is the loaded [vpv.skeleton] map, verbatim");
			Assert::IsTrue(f.vpvCameraValues == *camera, L"vpvCameraValues is the loaded [vpv.camera] map, verbatim");

			const ConfigFile noCamera = LoadText("[vpv.skeleton]\nanalysis_lane = off\n");
			const Section* onlySkeleton = noCamera.GetSectionValues(Vpv::Skeleton::kSection);
			Assert::IsTrue(onlySkeleton != nullptr && onlySkeleton->size() == 1, L"precondition: [vpv.skeleton] holds its one key");
			Assert::IsTrue(noCamera.GetSectionValues(Vpv::Camera::kSection) == nullptr, L"precondition: no [vpv.camera] section");
			VpvRenderer::Fields g;
			VpvRendererSettings::ReadBase(noCamera, g);
			Assert::IsTrue(g.vpvCameraValues.empty(), L"negative control: an absent [vpv.camera] gives an empty map");
			Assert::IsTrue(g.vpvSkeletonValues == *onlySkeleton, L"and the present [vpv.skeleton] is still filled");
		}
	};
}
