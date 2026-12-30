// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CameraSettings (link/CameraSettings.h): the [vpv.camera] keys of camera K3. Every default is off, the Original pathway forces
// every key off, an invalid value keeps the default and is listed, unknown keys are listed and never rewritten, the file text
// round-trips, and the switches are inert unless camera_model is on. CPU only, no GPU.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CameraSettingsTestsNs
{
	using namespace Vpv::Camera;

	struct TempCfg
	{
		std::string path;
		explicit TempCfg(const std::string& text)
		{
			static std::atomic<int> counter{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			path = std::string(dir) + "vp-camera-settings-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(counter++) + ".cfg";
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			out << text;
		}
		~TempCfg() { std::remove(path.c_str()); }
		CameraSettings Load() const
		{
			const std::string p = path;
			return Vpv::Camera::Load([p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); });
		}
	};

	// Every boolean key set to `on`, the overlay to `vectors`.
	CameraSettings AllOn()
	{
		CameraSettings s;
		s.model = true;
		s.overlay = OverlayMode::Vectors;
		s.labelsGpu = true;
		s.meas.modelGlobal = s.meas.guidedCandidate = s.meas.narrowWindow = s.meas.e1Skip = s.meas.staticGate = true;
		s.meas.cutSkip = s.meas.fadeNormalised = s.meas.flashBridge = s.meas.temporalSeed = s.meas.tinyMoverRoi = true;
		s.use.grain = s.use.detail = s.use.dither = s.use.deband = s.use.filler = s.use.dejudder = s.use.drive = true;
		return s;
	}

	TEST_CLASS(CameraSettingsTests)
	{
	public:
		TEST_METHOD(EveryDefaultIsOff)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2/s9): camera_model defaults ON when missing;
			// every retired legacy switch stays OFF, CameraSettings::AllOff() is all-false, and an unreadable
			// file explicitly forces camera_model OFF with a visible problem.
			const CameraSettings s;
			Assert::IsTrue(s.model, L"camera_model defaults ON when missing (owner 28 Dec 2026)");
			Assert::IsTrue(s.overlay == OverlayMode::Off);
			Assert::IsFalse(s.labelsGpu);
			Assert::IsFalse(s.meas.Any());
			Assert::IsFalse(s.use.Any());
			Assert::IsFalse(s.AnyLegacySet());
			Assert::IsTrue(s.AnySet() && s.ModelWanted() && s.Wanted());
			for (const auto& kv : KeyValues(s))
			{
				const std::string want = (kv.first == "camera_model") ? "on" : "off";
				Assert::AreEqual(want, kv.second, std::wstring(kv.first.begin(), kv.first.end()).c_str());
			}
			const CameraSettings allOff = CameraSettings::AllOff();
			Assert::IsFalse(allOff.model || allOff.AnySet() || allOff.ModelWanted() || allOff.Wanted());
			for (const auto& kv : KeyValues(allOff))
				Assert::AreEqual(std::string("off"), kv.second, std::wstring(kv.first.begin(), kv.first.end()).c_str());
			// A file without the section gives default ON; an unreadable file explicitly forces OFF and records a problem.
			Assert::IsTrue(TempCfg("[general]\nx=1\n").Load() == s);
			const CameraSettings unreadable = Vpv::Camera::Load([](ConfigFile&) { return false; });
			Assert::IsTrue(unreadable == allOff, L"unreadable file must force camera_model OFF");
			Assert::IsFalse(unreadable.problems.empty(), L"unreadable file must record a visible problem");
			Assert::IsTrue(unreadable.problems[0].find("unreadable") != std::string::npos);
		}

		// Restored from r2/fix-camera 94d4b2846 + 1757b900c. NEEDS PRODUCTION ABSENT AT c9a7 (the P-MOTION PORT2 port of r2 b2369ee70's
		// H3 half): CameraSettings::fit, kCameraFitKeys / kCameraFitKeyCount, CameraSettings::Fit().
		// P-MOTION contract (owner): the fit keys are exactly camera_fit_water_exclude, camera_fit_dyn_texture and camera_fit_static_camera;
		// the shear guard stays REMOVED, so camera_fit_shear_guard is no key of ours (an unknown key: kept in the file, shown).
		TEST_METHOD(TheFitKeysDefaultOffParseAndNeedTheModel)
		{
			// H3 (camera audit 2026-11-28): camera_fit_* switch the fitter refinements (CameraModel::Config), default off,
			// parsed and validated like the other keys, gated by camera_model and forced off by the Original pathway.
			const std::vector<std::string> contractKeys = { "camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera" };
			const std::string removedGuard = "camera_fit_shear_guard";
			const std::set<std::string> fitKeys(std::begin(kCameraFitKeys), std::end(kCameraFitKeys));
			Assert::AreEqual(contractKeys.size(), kCameraFitKeyCount, L"exactly the contract's fit keys");
			for (const std::string& k : contractKeys)
				Assert::IsTrue(fitKeys.count(k) == 1, (L"a contract fit key: " + std::wstring(k.begin(), k.end())).c_str());
			Assert::IsTrue(fitKeys.count(removedGuard) == 0, L"the removed shear guard is not a fit key");
			Assert::IsTrue(Validate(removedGuard, "on") == Verdict::NotMine, L"nor any camera key");

			const CameraSettings none;
			Assert::IsFalse(none.fit.Any(), L"every fit key defaults off");
			const std::vector<std::string> unknownWritten = { removedGuard, "camera_fit_bogus" };
			std::string text = "[vpv.camera]\n";
			for (const std::string& k : unknownWritten)
				text += k + ": on\n";
			text += "camera_fit_water_exclude: on\ncamera_fit_dyn_texture: off\ncamera_fit_static_camera: on\n";
			const CameraSettings s = TempCfg(text).Load();
			Assert::IsTrue(s.fit.waterExclude && !s.fit.dynTexture && s.fit.staticCamera, L"the fit keys parse");
			Assert::AreEqual(unknownWritten.size(), s.unknownKeys.size(),
				L"unknown camera_fit_ keys (the removed shear guard, a bogus one) stay unknown (kept, shown)");
			for (const std::string& k : unknownWritten)
				Assert::IsTrue(std::find(s.unknownKeys.begin(), s.unknownKeys.end(), k) != s.unknownKeys.end(),
					(L"listed as unknown: " + std::wstring(k.begin(), k.end())).c_str());
			Assert::IsTrue(s.problems.empty(), L"an unknown key is not an invalid value");
			Assert::IsTrue(s.AnySet(), L"a set fit key counts as set");
			// Entry #40 Must-Fix 1: camera_fit_* are retired at runtime (Fit() and ActiveProfileFit() always read OFF),
			// while raw parsed fields remain preserved for downgrade-safe config round-trips.
			Assert::IsTrue(s.model && s.ModelWanted(), L"missing camera_model defaults on");
			Assert::IsFalse(s.Fit().Any(), L"retired camera_fit_* accessors always read off even with camera_model on");
			Assert::IsFalse(s.ActiveProfileFit(true).Any(), L"ActiveProfileFit() always reads off");
			CameraSettings off = s;
			off.model = false;
			Assert::IsFalse(off.Fit().Any(), L"camera_model off: the fit keys are inert");
			CameraSettings m = s;
			m.model = true;
			Assert::IsTrue(m.ModelWanted() && m.fit.waterExclude && !m.fit.dynTexture && m.fit.staticCamera, L"raw fit fields preserved");
			Assert::IsFalse(m.Fit().Any(), L"Entry #40 Must-Fix 1: camera_model on still keeps Fit() off");
			Assert::IsFalse(m.ActiveProfileFit(true).Any(), L"Entry #40 Must-Fix 1: ActiveProfileFit(true) stays off");
			m.originalPathway = true;
			Assert::IsFalse(m.Effective().Fit().Any(), L"the Original pathway forces every fit key off");
			Assert::IsTrue(Validate("camera_fit_water_exclude", "maybe") == Verdict::Invalid, L"an invalid value is refused");
			Assert::IsFalse(TempCfg("[vpv.camera]\ncamera_fit_dyn_texture: maybe\n").Load().problems.empty(), L"and listed");
		}

		// Ported from r2/fix-camera 7f418b687 (camera fix round 3; NEEDS the P-MOTION PORT2 port of r2 771fb9851 + the fit keys):
		// every on/off key the camera parses passes Config's schema validation (VpvSchemaValidation.cpp). The camera_fit_* keys were
		// parsed and shown by the camera but refused by the schema as unknown, so a config setting one failed validation. Driven by
		// the camera's own key lists, so a key added there and not to the schema fails here. Negative control: a camera_fit_ key that
		// is not ours (the removed shear guard) is refused by the schema, so the schema check is able to fail.
		TEST_METHOD(EveryCameraKeyPassesTheConfigSchema)
		{
			std::vector<std::string> keys;
			for (const char* k : kCameraKeys)
				if (std::string(k) != "camera_model_overlay")   // a choice, checked below
					keys.push_back(k);
			for (const char* k : kCameraLinkKeys) keys.push_back(k);
			for (const char* k : kCameraFitKeys) keys.push_back(k);
			for (const std::string& k : keys)
				for (const char* v : { "on", "off" })
				{
					TempCfg cfg("[vpv.camera]\n" + k + " = " + v + "\n");
					ConfigFile c;
					Assert::IsTrue(c.Load(cfg.path, ConfigFile::ReadPolicy::Fresh));
					std::string error;
					const bool ok = Vpv::Schema::ValidateExtraSections(c, error);
					const std::wstring what(L"schema refuses " + std::wstring(k.begin(), k.end()) + L": " + std::wstring(error.begin(), error.end()));
					Assert::IsTrue(ok, what.c_str());
				}
			TempCfg overlay("[vpv.camera]\ncamera_model_overlay = vectors\n");
			ConfigFile c;
			Assert::IsTrue(c.Load(overlay.path, ConfigFile::ReadPolicy::Fresh));
			std::string error;
			Assert::IsTrue(Vpv::Schema::ValidateExtraSections(c, error), L"camera_model_overlay = vectors");

			TempCfg guard("[vpv.camera]\ncamera_fit_shear_guard = on\n");
			ConfigFile g;
			Assert::IsTrue(g.Load(guard.path, ConfigFile::ReadPolicy::Fresh));
			std::string guardError;
			Assert::IsFalse(Vpv::Schema::ValidateExtraSections(g, guardError),
				L"negative control: the removed shear guard is not a schema key (the check can fail)");
		}

		TEST_METHOD(TheKeyListIsComplete)
		{
			// 1 + 1 + 1 + 10 measurement switches + 7 consumers; every key validates, and a foreign key is not ours.
			Assert::AreEqual<size_t>(20, kCameraKeyCount);
			std::set<std::string> seen;
			for (size_t i = 0; i < kCameraKeyCount; ++i)
			{
				const std::string key = kCameraKeys[i];
				Assert::IsTrue(seen.insert(key).second, L"duplicate key");
				Assert::IsTrue(Validate(key, key == "camera_model_overlay" ? "labels" : "on") == Verdict::Valid, std::wstring(key.begin(), key.end()).c_str());
				Assert::IsTrue(Validate(key, "sideways") == Verdict::Invalid);
			}
			Assert::IsTrue(Validate("camera_link", "report") == Verdict::NotMine, L"camera_link stays in [vpv.skeleton]");
			Assert::IsTrue(Validate("camera_meas_objects", "on") == Verdict::NotMine, L"objects has no key: it stays off");
			Assert::AreEqual<size_t>(kCameraKeyCount, KeyValues(CameraSettings()).size());
		}

		TEST_METHOD(EveryMeasurementSwitchHasAKeyAndNothingElseIsSet)
		{
			// All 10 camera_meas_* keys on sets every member of MeasurementSwitches except `objects`.
			std::string text = "[vpv.camera]\n";
			for (size_t i = 0; i < kCameraKeyCount; ++i)
				if (std::string(kCameraKeys[i]).compare(0, 12, "camera_meas_") == 0)
					text += std::string(kCameraKeys[i]) + ": on\n";
			const CameraSettings s = TempCfg(text).Load();
			const CameraModel::MeasurementSwitches& m = s.meas;
			Assert::IsTrue(m.modelGlobal && m.guidedCandidate && m.narrowWindow && m.e1Skip && m.staticGate);
			Assert::IsTrue(m.cutSkip && m.fadeNormalised && m.flashBridge && m.temporalSeed && m.tinyMoverRoi);
			Assert::IsFalse(m.objects, L"objects has no key and stays off");
			Assert::IsTrue(s.model, L"owner 28 Dec 2026 camera spec: missing camera_model defaults on");
			Assert::IsFalse(s.use.Any());
			Assert::IsTrue(s.problems.empty());
			// Negative control: explicit camera_model: off keeps measurement switches inert.
			const CameraSettings sOff = TempCfg("[vpv.camera]\ncamera_model: off\ncamera_meas_static_gate: on\n").Load();
			Assert::IsFalse(sOff.model);
			Assert::IsTrue(sOff.meas.staticGate);
			Assert::IsFalse(sOff.Measurement().Any());
			// Each key alone sets exactly its own member.
			int alone = 0;
			for (size_t i = 0; i < kCameraKeyCount; ++i)
			{
				const std::string key = kCameraKeys[i];
				if (key.compare(0, 12, "camera_meas_") != 0)
					continue;
				const CameraSettings one = TempCfg("[vpv.camera]\n" + key + ": on\n").Load();
				const uint32_t mask = (one.meas.modelGlobal ? 1u : 0u) | (one.meas.guidedCandidate ? 2u : 0u) | (one.meas.narrowWindow ? 4u : 0u) |
					(one.meas.e1Skip ? 8u : 0u) | (one.meas.staticGate ? 16u : 0u) | (one.meas.cutSkip ? 32u : 0u) |
					(one.meas.fadeNormalised ? 64u : 0u) | (one.meas.flashBridge ? 128u : 0u) | (one.meas.temporalSeed ? 256u : 0u) |
					(one.meas.tinyMoverRoi ? 512u : 0u);
				Assert::IsTrue(mask != 0 && (mask & (mask - 1)) == 0, L"exactly one member");
				++alone;
			}
			Assert::AreEqual(10, alone);
		}

		TEST_METHOD(EachConsumerKeyReachesItsFlag)
		{
			struct Case { const char* key; bool UseSwitches::* member; };
			const Case cases[] = { { "camera_use_grain", &UseSwitches::grain }, { "camera_use_detail", &UseSwitches::detail },
				{ "camera_use_dither", &UseSwitches::dither }, { "camera_use_deband", &UseSwitches::deband },
				{ "camera_use_filler", &UseSwitches::filler }, { "camera_use_dejudder", &UseSwitches::dejudder },
				{ "camera_use_drive", &UseSwitches::drive } };
			for (const Case& c : cases)
			{
				const CameraSettings s = TempCfg(std::string("[vpv.camera]\n") + c.key + ": on\n").Load();
				Assert::IsTrue(s.use.*(c.member), std::wstring(c.key, c.key + std::strlen(c.key)).c_str());
				Assert::IsTrue(s.use.Any());
				for (const Case& other : cases)
					if (&other != &c)
						Assert::IsFalse(s.use.*(other.member));
			}

			// Entry #40 Must-Fix 1: raw parsed UseSwitches preserve the file values (and SLICE7-H-01 helper
			// predicates remain pinned on raw use), while runtime Use() unconditionally returns all-OFF.
			const CameraSettings driveOnly = TempCfg("[vpv.camera]\ncamera_model: on\ncamera_use_drive: on\n").Load();
			Assert::IsTrue(driveOnly.ModelWanted() && driveOnly.use.drive, L"raw camera_use_drive preserved");
			Assert::IsTrue(driveOnly.use.WiredConsumersAny());
			Assert::IsFalse(driveOnly.use.LabelsWiredAny(),
				L"NEW-04: camera_use_drive must NOT request P8 GPU labels");
			Assert::IsFalse(driveOnly.use.WiredAny(),
				L"NEW-04: WiredAny() P8 label gate must stay false for camera_use_drive alone");
			Assert::IsFalse(driveOnly.Use().Any(),
				L"Entry #40 Must-Fix 1: retired camera_use_drive must read OFF from Use()");

			const CameraSettings dejudderOnly = TempCfg("[vpv.camera]\ncamera_model: on\ncamera_use_dejudder: on\n").Load();
			Assert::IsTrue(dejudderOnly.ModelWanted() && dejudderOnly.use.dejudder, L"raw camera_use_dejudder preserved");
			Assert::IsTrue(dejudderOnly.use.WiredConsumersAny());
			Assert::IsTrue(dejudderOnly.use.LabelsWiredAny(),
				L"negative control: raw camera_use_dejudder flag sets LabelsWiredAny");
			Assert::IsTrue(dejudderOnly.use.WiredAny());
			Assert::IsFalse(dejudderOnly.Use().Any(),
				L"Entry #40 Must-Fix 1: retired camera_use_dejudder must read OFF from Use()");
		}

		TEST_METHOD(TheFileTextRoundTrips)
		{
			const CameraSettings all = AllOn();
			Assert::IsTrue(TempCfg(ToConfigText(all)).Load() == all);
			CameraSettings mixed;
			mixed.model = true;
			mixed.overlay = OverlayMode::Residual;
			mixed.meas.guidedCandidate = true;
			mixed.meas.staticGate = true;
			mixed.use.grain = true;
			mixed.use.dejudder = true;
			const CameraSettings back = TempCfg(ToConfigText(mixed)).Load();
			Assert::IsTrue(back == mixed);
			Assert::IsTrue(back.overlay == OverlayMode::Residual);
			Assert::IsFalse(back.labelsGpu);
			Assert::IsFalse(back.use.detail);
			Assert::AreEqual(ToConfigText(mixed), ToConfigText(back));
			Assert::IsTrue(back.problems.empty() && back.unknownKeys.empty());
			// The defaults serialise with camera_model=on (owner 28 Dec 2026) and read back as defaults; AllOff() round-trips too.
			Assert::IsTrue(TempCfg(ToConfigText(CameraSettings())).Load() == CameraSettings());
			Assert::IsTrue(TempCfg(ToConfigText(CameraSettings::AllOff())).Load() == CameraSettings::AllOff());
		}

		TEST_METHOD(CaseAndBlanksAreTolerated)
		{
			const CameraSettings s = TempCfg("[VPV.Camera]\nCamera_Model :  ON \ncamera_model_overlay: Labels\n").Load();
			Assert::IsTrue(s.model);
			Assert::IsTrue(s.overlay == OverlayMode::Labels);
			Assert::IsTrue(s.problems.empty());
		}

		TEST_METHOD(AnInvalidValueKeepsTheDefaultAndIsListed)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): invalid camera_model acts as missing (ON) and is listed.
			const CameraSettings s = TempCfg("[vpv.camera]\ncamera_model: maybe\ncamera_model_overlay: sideways\ncamera_use_grain: on\n").Load();
			Assert::IsTrue(s.model, L"invalid camera_model acts as missing (default on)");
			Assert::IsTrue(s.overlay == OverlayMode::Off, L"kept off");
			Assert::IsTrue(s.use.grain, L"a valid key beside an invalid one still applies");
			Assert::AreEqual<size_t>(2, s.problems.size());
			Assert::IsTrue(s.problems[0].find("camera_model 'maybe' is not valid (on|off); kept on") != std::string::npos);
			Assert::IsTrue(s.problems[1].find("camera_model_overlay 'sideways' is not valid (off|labels|residual|vectors)") != std::string::npos);

			// Present-but-empty camera_model = is also invalid (unlike missing key) and kept on visibly.
			const CameraSettings emptyVal = TempCfg("[vpv.camera]\ncamera_model =\n").Load();
			Assert::IsTrue(emptyVal.model, L"present-but-empty camera_model resolves default on");
			Assert::AreEqual<size_t>(1, emptyVal.problems.size(), L"present-but-empty camera_model must record a visible problem");
			Assert::IsTrue(emptyVal.problems[0].find("camera_model '' is not valid (on|off); kept on") != std::string::npos);
		}

		TEST_METHOD(UnknownKeysAreListedAndLeftAlone)
		{
			const std::string text = "[vpv.camera]\ncamera_model: on\ncamera_future_key: 7\ncamera_use_grain: on\n";
			const TempCfg cfg(text);
			const CameraSettings s = cfg.Load();
			Assert::IsTrue(s.model && s.use.grain, L"the known keys apply");
			Assert::AreEqual<size_t>(1, s.unknownKeys.size());
			Assert::AreEqual(std::string("camera_future_key"), s.unknownKeys[0]);
			Assert::IsTrue(s.problems.empty(), L"an unknown key is a note, not an invalid value");
			// Reading never rewrites the file: its bytes are unchanged.
			std::ifstream in(cfg.path, std::ios::binary);
			const std::string after((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			Assert::AreEqual(text, after);
		}

		TEST_METHOD(TheOriginalPathwayForcesEverythingOff)
		{
			CameraSettings s = AllOn();
			s.problems.push_back("camera_model 'x' is not valid (on|off); kept off");
			s.originalPathway = true;
			Assert::IsFalse(s.ModelWanted());
			Assert::IsFalse(s.Wanted());
			Assert::IsFalse(s.Measurement().Any());
			Assert::IsFalse(s.Use().Any());
			Assert::IsTrue(s.Overlay() == OverlayMode::Off);
			Assert::IsFalse(s.LabelsGpu());
			const CameraSettings e = s.Effective();
			Assert::IsTrue(e.originalPathway);
			Assert::IsFalse(e.AnySet());
			Assert::IsTrue(e.problems.empty(), L"nothing is shown under the Original pathway");
		}

		TEST_METHOD(SwitchesAreInertWhileTheModelIsOff)
		{
			CameraSettings s = AllOn();
			s.model = false;
			Assert::IsTrue(s.AnySet());
			Assert::IsTrue(s.Wanted(), L"the status must show a set switch that cannot act");
			Assert::IsFalse(s.ModelWanted());
			Assert::IsFalse(s.Measurement().Any());
			Assert::IsFalse(s.Use().Any());
			Assert::IsTrue(s.Overlay() == OverlayMode::Off);
			Assert::IsFalse(s.LabelsGpu());
			// Entry #40 Must-Fix 1: even when camera_model is ON, every retired runtime accessor stays OFF
			// while raw parsed fields remain intact for downgrade safety.
			s.model = true;
			Assert::IsTrue(s.ModelWanted(), L"negative control: camera_model IS active");
			Assert::IsFalse(s.Measurement().Any());
			Assert::IsFalse(s.Use().Any());
			Assert::IsTrue(s.Overlay() == OverlayMode::Off);
			Assert::IsFalse(s.LabelsGpu());
			Assert::IsFalse(s.AheadFit());
			Assert::IsFalse(s.Fit().Any());
			Assert::IsFalse(s.ActiveProfileFit(true).Any());
			Assert::IsTrue(s.meas.modelGlobal && s.use.grain && s.use.dejudder && s.overlay == OverlayMode::Vectors && s.labelsGpu,
				L"raw legacy fields preserved untouched");
		}
	};
}
