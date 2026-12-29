// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Camera K3 / CAMERA-BUILD-SPEC-2 s2: the camera model's switches, section [vpv.camera] of VideoProcessor.cfg.
// `camera_model` defaults to ON when missing (owner 28 Dec 2026); `off` disables it, `on` enables it, invalid acts as missing (on)
// and is reported visibly. Original pathway, unreadable settings file, and unknown renderers explicitly force `camera_model` OFF.
// All legacy camera keys (camera_link, camera_ahead_fit, camera_labels_gpu, camera_model_overlay, camera_meas_*, camera_use_*,
// camera_fit_*) are retired ("no longer used"): kept untouched in the file, never starting the old camera.
// Pure, header-only, C++14: single resolver, parser, validators and serialiser; no state, no threads.
//
//   camera_model                 on | off                              the camera model (P7 fit) and its diagnostics
//   camera_model_overlay         off | labels | residual | vectors     diagnostic overlay (never default)
//   camera_labels_gpu            on | off                              P8 labels computed on the GPU (compute mode)
//   camera_meas_<name>           on | off   (10 keys)                  the measurement switches, one per
//                                                                      CameraModel::MeasurementSwitches member
//   camera_use_<consumer>        on | off   (grain, detail, dither, deband, filler, dejudder)
//   camera_ahead_fit             on | off                              the fit reads the AHEAD NVOF pair (IVectorEngine::FlowOf) and
//                                                                      publishes P7 on time when it can (link/README.md "Ahead fit");
//                                                                      a LINK key: not on the Camera model card yet (kCameraLinkKeys)
//   camera_fit_water_exclude     on | off                              FIT keys (kCameraFitKeys; on the camera diagnostics card):
//   camera_fit_dyn_texture       on | off                              CameraModel::Config waterBlockExclude, dynTexture, staticCamera.
//   camera_fit_static_camera     on | off                              Default off; each is shown on the camera status line while on
//
// The switches and the consumers need camera_model = on: with it off they are inert, and the status says so. An invalid value
// keeps the default and is listed in `problems` (shown under Fallbacks, never log-only). Keys of the section this parser does
// not know are listed in `unknownKeys` (kept in the file, never rewritten, shown as a note: later steps add keys).
//
// The validators (Validate) mirror the profile-key validators of control/config/VpvSchemaKeys.h (Verdict, IsChoice) so they can
// be registered there unchanged when these keys become per-profile; see link/README.md "K3".

#include <ConfigFile.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelMeasurement.h>

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Vpv
{
	namespace Camera
	{
		constexpr const char* kSection = "vpv.camera";

		enum class OverlayMode { Off, Labels, Residual, Vectors };

		inline const char* OverlayModeText(OverlayMode m)
		{
			switch (m)
			{
			case OverlayMode::Labels: return "labels";
			case OverlayMode::Residual: return "residual";
			case OverlayMode::Vectors: return "vectors";
			case OverlayMode::Off: break;
			}
			return "off";
		}

		// One flag per consumer of the camera (camera_use_<name>).
		struct UseSwitches
		{
			bool grain = false, detail = false, dither = false, deband = false, filler = false, dejudder = false, drive = false;
			bool Any() const { return grain || detail || dither || deband || filler || dejudder || drive; }
			// SLICE7-H-01: only consumers actually wired downstream to P8 per-block GPU labels may trigger P8 label work.
			// camera_use_drive consumes scalar P7/P9 camera pan speed only and never reads P8 labels.
			bool LabelsWiredAny() const { return dejudder; }
			bool WiredConsumersAny() const { return dejudder || drive; }
			bool WiredAny() const { return LabelsWiredAny(); }
			bool operator==(const UseSwitches& o) const
			{
				return grain == o.grain && detail == o.detail && dither == o.dither && deband == o.deband &&
					filler == o.filler && dejudder == o.dejudder && drive == o.drive;
			}
		};

		// Every key of the section, in file order. A key is documented in the module README (estimation/README.md, Settings).
		static const char* const kCameraKeys[] = {
			"camera_model", "camera_model_overlay", "camera_labels_gpu",
			"camera_meas_model_global", "camera_meas_guided_candidate", "camera_meas_narrow_window", "camera_meas_e1_skip",
			"camera_meas_static_gate", "camera_meas_cut_skip", "camera_meas_fade_normalised", "camera_meas_flash_bridge",
			"camera_meas_temporal_seed", "camera_meas_tiny_mover_roi",
			"camera_use_grain", "camera_use_detail", "camera_use_dither", "camera_use_deband", "camera_use_filler",
			"camera_use_dejudder", "camera_use_drive" };
		constexpr size_t kCameraKeyCount = sizeof(kCameraKeys) / sizeof(kCameraKeys[0]);
		// Keys of the section that steer the camera LINK (how the fit is fed), not the model: parsed and validated here like the others,
		// but not on the Config card (Config placement: none yet; see the module README). Not in kCameraKeys / KeyValues on purpose
		// (that list is the card's).
		static const char* const kCameraLinkKeys[] = { "camera_ahead_fit" };
		constexpr size_t kCameraLinkKeyCount = sizeof(kCameraLinkKeys) / sizeof(kCameraLinkKeys[0]);
		// Keys that switch fitter refinements (CameraModel::Config). Parsed and validated like the others, every one default OFF
		// (the camera's acceptance decides). Not in kCameraKeys / KeyValues: the card lists them separately.
		static const char* const kCameraFitKeys[] = { "camera_fit_water_exclude", "camera_fit_dyn_texture", "camera_fit_static_camera" };
		constexpr size_t kCameraFitKeyCount = sizeof(kCameraFitKeys) / sizeof(kCameraFitKeys[0]);

		// The fitter refinements (camera_fit_*), all default off = CameraModel::Config defaults.
		struct FitSwitches
		{
			bool waterExclude = false, dynTexture = false, staticCamera = false;
			bool waterExcludeExplicit = false, dynTextureExplicit = false, staticCameraExplicit = false;
			bool Any() const { return waterExclude || dynTexture || staticCamera; }
			bool operator==(const FitSwitches& o) const
			{
				return waterExclude == o.waterExclude && dynTexture == o.dynTexture && staticCamera == o.staticCamera &&
					waterExcludeExplicit == o.waterExcludeExplicit && dynTextureExplicit == o.dynTextureExplicit &&
					staticCameraExplicit == o.staticCameraExplicit;
			}
		};

		enum class Verdict { NotMine, Valid, Invalid };

		// CAMERA-BUILD-SPEC-2 s2: ONE single authoritative function decides [vpv.camera] camera_model for all callers.
		//   - Original pathway or unreadable config file -> explicitly OFF (never inherits default on)
		//   - Missing (rawValue == nullptr) -> ON
		//   - "off" -> OFF
		//   - "on" -> ON
		//   - Any other value (including present-but-empty) -> as missing (ON), with invalid == true so it is shown.
		struct CameraModelDecision
		{
			bool enabled = true;
			bool present = false;
			bool invalid = false;
			std::string rawValue;
		};

		inline CameraModelDecision ResolveCameraModel(
			const std::string* rawValue,
			bool originalPathway = false,
			bool configReadable = true)
		{
			CameraModelDecision d;
			if (originalPathway || !configReadable)
			{
				d.enabled = false;
				return d;
			}
			if (!rawValue)
			{
				d.enabled = true;
				return d;
			}
			d.present = true;
			d.rawValue = *rawValue;
			const std::string norm = ConfigFile::NormalizeName(*rawValue);
			if (norm == "off")
			{
				d.enabled = false;
				return d;
			}
			if (norm == "on")
			{
				d.enabled = true;
				return d;
			}
			d.enabled = true;   // invalid = as missing (on), and shown
			d.invalid = true;
			return d;
		}

		inline CameraModelDecision ResolveCameraModelSection(
			const std::map<std::string, std::string>* values,
			bool originalPathway = false,
			bool configReadable = true)
		{
			if (originalPathway || !configReadable)
				return ResolveCameraModel(nullptr, originalPathway, configReadable);
			if (!values)
				return ResolveCameraModel(nullptr, false, true);
			for (const std::pair<const std::string, std::string>& kv : *values)
			{
				if (ConfigFile::NormalizeName(kv.first) == "camera_model")
					return ResolveCameraModel(&kv.second, false, true);
			}
			return ResolveCameraModel(nullptr, false, true);
		}

		inline CameraModelDecision ResolveCameraModelConfig(
			const ConfigFile& config,
			bool originalPathway = false,
			bool configReadable = true)
		{
			if (originalPathway || !configReadable)
				return ResolveCameraModel(nullptr, originalPathway, configReadable);
			return ResolveCameraModelSection(config.GetSectionValues(kSection), false, true);
		}

		struct CameraSettings
		{
			bool model = true;                               // camera_model (CAMERA-BUILD-SPEC-2 s2: default ON when missing)
			OverlayMode overlay = OverlayMode::Off;          // camera_model_overlay (retired: no longer used)
			bool labelsGpu = false;                          // camera_labels_gpu (retired: no longer used)
			CameraModel::MeasurementSwitches meas;           // camera_meas_* (retired: no longer used)
			UseSwitches use;                                 // camera_use_* (retired: no longer used)
			bool aheadFit = false;                           // camera_ahead_fit (retired: no longer used)
			bool aheadFitExplicit = false;
			FitSwitches fit;                                 // camera_fit_* (retired: no longer used)
			bool originalPathway = false;                    // [vpv] pipeline_original_pathway = on (set by the caller)
			std::vector<std::string> problems;               // invalid values / unreadable settings file
			std::vector<std::string> unknownKeys;            // keys of [vpv.camera] this version does not know (kept in the file)

			// Explicitly all-off settings (Original pathway, unreadable settings file, unknown renderer: never inherit default on).
			static CameraSettings AllOff()
			{
				CameraSettings s;
				s.model = false;
				return s;
			}

			// True when any retired legacy [vpv.camera] key (other than camera_model) is set on.
			bool AnyLegacySet() const { return overlay != OverlayMode::Off || labelsGpu || meas.Any() || use.Any() || aheadFit || fit.Any(); }
			// True when any key is set on (before the Original pathway and the model switch are applied).
			bool AnySet() const { return model || AnyLegacySet(); }
			// The scene camera model is enabled (not Original and camera_model resolves on).
			bool ModelWanted() const { return !originalPathway && model; }
			// Something is set that the legacy extension must report (retired keys or problems).
			bool Wanted() const { return !originalPathway && AnySet(); }

			// What the consumers are allowed to read: everything off unless the model is wanted.
			CameraModel::MeasurementSwitches Measurement() const
			{
				return ModelWanted() ? meas : CameraModel::MeasurementSwitches();
			}
			UseSwitches Use() const { return ModelWanted() ? use : UseSwitches(); }
			OverlayMode Overlay() const { return ModelWanted() ? overlay : OverlayMode::Off; }
			bool LabelsGpu() const { return ModelWanted() && labelsGpu; }
			// The ahead fit runs only with the model (it changes how the fit is fed, nothing else).
			bool AheadFit() const { return ModelWanted() && aheadFit; }
			// The fitter refinements apply only with the model.
			FitSwitches Fit() const { return ModelWanted() ? fit : FitSwitches(); }
			// Profile-defaulted fit switches when camera_model is active: enables waterExclude and dynTexture by default
			// when profileDefaultsOn is true unless explicitly overridden in [vpv.camera].
			FitSwitches ActiveProfileFit(bool profileDefaultsOn = true) const
			{
				if (!ModelWanted())
					return FitSwitches();
				FitSwitches out = fit;
				if (!out.waterExcludeExplicit)
					out.waterExclude = profileDefaultsOn;
				if (!out.dynTextureExplicit)
					out.dynTexture = profileDefaultsOn;
				return out;
			}
			// The same settings with every key forced off when the Original pathway is on (problems are dropped: nothing is shown).
			CameraSettings Effective() const
			{
				if (!originalPathway)
					return *this;
				CameraSettings off = AllOff();
				off.originalPathway = true;
				return off;
			}
		};

		namespace Detail
		{
			// The boolean slot of a key, or nullptr when the key is not a boolean key of this section.
			inline bool* BoolSlot(CameraSettings& s, const std::string& key)
			{
				if (key == "camera_model") return &s.model;
				if (key == "camera_labels_gpu") return &s.labelsGpu;
				if (key == "camera_meas_model_global") return &s.meas.modelGlobal;
				if (key == "camera_meas_guided_candidate") return &s.meas.guidedCandidate;
				if (key == "camera_meas_narrow_window") return &s.meas.narrowWindow;
				if (key == "camera_meas_e1_skip") return &s.meas.e1Skip;
				if (key == "camera_meas_static_gate") return &s.meas.staticGate;
				if (key == "camera_meas_cut_skip") return &s.meas.cutSkip;
				if (key == "camera_meas_fade_normalised") return &s.meas.fadeNormalised;
				if (key == "camera_meas_flash_bridge") return &s.meas.flashBridge;
				if (key == "camera_meas_temporal_seed") return &s.meas.temporalSeed;
				if (key == "camera_meas_tiny_mover_roi") return &s.meas.tinyMoverRoi;
				if (key == "camera_use_grain") return &s.use.grain;
				if (key == "camera_use_detail") return &s.use.detail;
				if (key == "camera_use_dither") return &s.use.dither;
				if (key == "camera_use_deband") return &s.use.deband;
				if (key == "camera_use_filler") return &s.use.filler;
				if (key == "camera_use_dejudder") return &s.use.dejudder;
				if (key == "camera_use_drive") return &s.use.drive;
				if (key == "camera_ahead_fit") return &s.aheadFit;
				if (key == "camera_fit_water_exclude") return &s.fit.waterExclude;
				if (key == "camera_fit_dyn_texture") return &s.fit.dynTexture;
				if (key == "camera_fit_static_camera") return &s.fit.staticCamera;
				return nullptr;
			}
			inline const bool* BoolSlot(const CameraSettings& s, const std::string& key)
			{
				return BoolSlot(const_cast<CameraSettings&>(s), key);
			}
		}

		// `key` and `value` as the file holds them (any case, surrounding blanks). NotMine = not a key of this section.
		inline Verdict Validate(const std::string& keyIn, const std::string& valueIn)
		{
			const std::string key = ConfigFile::NormalizeName(keyIn);
			const std::string value = ConfigFile::NormalizeName(valueIn);
			if (key == "camera_model_overlay")
				return (value == "off" || value == "labels" || value == "residual" || value == "vectors") ? Verdict::Valid : Verdict::Invalid;
			CameraSettings scratch;
			if (!Detail::BoolSlot(scratch, key))
				return Verdict::NotMine;
			return (value == "on" || value == "off") ? Verdict::Valid : Verdict::Invalid;
		}

		// The settings of the [vpv.camera] section; `originalPathway` is left false (the caller knows the pathway).
		inline CameraSettings ParseSection(const std::map<std::string, std::string>* values)
		{
			CameraSettings s;
			const CameraModelDecision camDec = ResolveCameraModelSection(values, false, true);
			s.model = camDec.enabled;
			if (camDec.invalid)
				s.problems.push_back("camera_model '" + camDec.rawValue + "' is not valid (on|off); kept on");
			if (!values)
				return s;
			for (const std::pair<const std::string, std::string>& kv : *values)
			{
				const std::string key = ConfigFile::NormalizeName(kv.first);
				if (key == "camera_model")
					continue;   // already decided via ResolveCameraModelSection above
				const std::string value = ConfigFile::NormalizeName(kv.second);
				switch (Validate(key, value))
				{
				case Verdict::NotMine:
					s.unknownKeys.push_back(key);
					break;
				case Verdict::Invalid:
					s.problems.push_back(key + " '" + kv.second + "' is not valid (" +
						(key == "camera_model_overlay" ? "off|labels|residual|vectors" : "on|off") + "); kept off");
					break;
				case Verdict::Valid:
					if (key == "camera_model_overlay")
						s.overlay = value == "labels" ? OverlayMode::Labels : value == "residual" ? OverlayMode::Residual :
							value == "vectors" ? OverlayMode::Vectors : OverlayMode::Off;
					else if (bool* slot = Detail::BoolSlot(s, key))
					{
						*slot = value == "on";
						if (key == "camera_fit_water_exclude")
							s.fit.waterExcludeExplicit = true;
						else if (key == "camera_fit_dyn_texture")
							s.fit.dynTextureExplicit = true;
						else if (key == "camera_fit_static_camera")
							s.fit.staticCameraExplicit = true;
						else if (key == "camera_ahead_fit")
							s.aheadFitExplicit = true;
					}
					break;
				}
			}
			return s;
		}

		inline CameraSettings Parse(const ConfigFile& config)
		{
			return ParseSection(config.GetSectionValues(kSection));
		}

		// A loader of the configuration file (the same type as Skeleton::ConfigLoader; this header stays free of the skeleton so the
		// Config tests can include it). The caller passes the skeleton's loader, or Skeleton::DefaultLoader when it has none.
		// CAMERA-BUILD-SPEC-2 s2: an unreadable file (or no loader) explicitly forces camera_model OFF and records the problem.
		using ConfigLoader = std::function<bool(ConfigFile&)>;
		inline CameraSettings Load(const ConfigLoader& loader)
		{
			ConfigFile config;
			if (!loader || !loader(config))
			{
				CameraSettings off = CameraSettings::AllOff();
				off.problems.push_back("camera settings file unreadable; camera_model kept off");
				return off;
			}
			return Parse(config);
		}

		// key / value pairs of every key in file order (the round trip of Parse).
		inline std::vector<std::pair<std::string, std::string>> KeyValues(const CameraSettings& s)
		{
			std::vector<std::pair<std::string, std::string>> out;
			for (size_t i = 0; i < kCameraKeyCount; ++i)
			{
				const std::string key = kCameraKeys[i];
				if (key == "camera_model_overlay")
					out.emplace_back(key, OverlayModeText(s.overlay));
				else if (const bool* slot = Detail::BoolSlot(s, key))
					out.emplace_back(key, *slot ? "on" : "off");
			}
			return out;
		}

		// "[vpv.camera]\nkey: value\n..." (the file format).
		inline std::string ToConfigText(const CameraSettings& s)
		{
			std::string text = std::string("[") + kSection + "]\n";
			for (const std::pair<std::string, std::string>& kv : KeyValues(s))
				text += kv.first + ": " + kv.second + "\n";
			if (s.aheadFit || s.aheadFitExplicit)
				text += std::string("camera_ahead_fit: ") + (s.aheadFit ? "on\n" : "off\n");
			if (s.fit.waterExclude || s.fit.waterExcludeExplicit)
				text += std::string("camera_fit_water_exclude: ") + (s.fit.waterExclude ? "on\n" : "off\n");
			if (s.fit.dynTexture || s.fit.dynTextureExplicit)
				text += std::string("camera_fit_dyn_texture: ") + (s.fit.dynTexture ? "on\n" : "off\n");
			if (s.fit.staticCamera || s.fit.staticCameraExplicit)
				text += std::string("camera_fit_static_camera: ") + (s.fit.staticCamera ? "on\n" : "off\n");
			return text;
		}

		inline bool operator==(const CameraSettings& a, const CameraSettings& b)
		{
			return KeyValues(a) == KeyValues(b) && a.aheadFit == b.aheadFit &&
				a.aheadFitExplicit == b.aheadFitExplicit && a.fit == b.fit;
		}
	}
}
