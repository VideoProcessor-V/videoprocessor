// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Section [vpv.skeleton] of VideoProcessor.cfg: the two switches that activate the skeleton's analysis
// lane (SkeletonModule) and the camera link's reporting (CameraExtension) through the hub.
//
//   analysis_lane                off | shadow | on      (default off until camera acceptance, OD 11-29; Original forces off)
//   analysis_lane_chunk_us       0..4000000             (default 0 = derived from the frame period)
//   analysis_lane_deterministic  auto | on | off        (default auto)
//   analysis_lane_test_wait_ms   0..4000000             (default 0 = none)
//   source_stats_walk            original | lane        (default original)
//   camera_link                  off | report           (default off)
//   skeleton_gpu_gap             off | after_render     (default off)   70b G5: lane GPU work (P10/P11/P12) in the
//                                                       AfterRender gap, ahead of the present (visible); off = the GPU
//                                                       products get no lane (the CPU products' gap is unchanged)
//   grain_split_storage          full | compact         (default compact, refs/116 D2)  P10 storage, an either/or (Compact is also
//                                                       the governor's visible budget step)
//   lane_tap_source              auto | cpu             (default auto, refs/118 P10 D5)  the lane tap reads the queued frame's
//                                                       early-upload slot on the GPU (auto) or always the CPU tap (cpu; the
//                                                       Original pathway forces cpu); every per-frame fallback is a visible cause
//
// The analysis_lane* and source_stats_walk keys use VpSkeleton::LaneSettings::Parse (one parser); skeleton_gpu_gap,
// grain_split_storage, lane_tap_source and camera_link are parsed here in the same style (an invalid value keeps the
// default and is listed in `laneProblems` / `cameraProblems`, shown in the owning module Fallbacks status, never
// log-only). All [vpv.skeleton] keys are schema-validated in VpvSchemaValidation.cpp (`ValidateExtraSections`).
// Original pathway ([vpv] pipeline_original_pathway = on, or SettingsApplied with code != 0): every key
// behaves as off. Header-only, C++14.

#include <ConfigFile.h>
#include <VP-V/core/AnalysisLane.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Skeleton
	{
		constexpr const char* kSection = "vpv.skeleton";

		enum class CameraLinkMode { Off, Report };
		enum class GpuGapMode { Off, AfterRender };
		enum class GrainStorage { Full, Compact };
		enum class TapSourceMode { Auto, Cpu };

		struct Settings
		{
			VpSkeleton::LaneSettings lane;                 // mode Off by default (OD 11-29 (1); Original forces off via LaneWanted)
			CameraLinkMode camera = CameraLinkMode::Off;
			GpuGapMode gpuGap = GpuGapMode::Off;           // skeleton_gpu_gap
			GrainStorage grainStorage = GrainStorage::Compact;   // grain_split_storage (default compact: refs/116 D2)
			TapSourceMode tapSource = TapSourceMode::Auto;   // lane_tap_source (default auto)
			bool faceDetect = false;                       // face_detect (default off, brief C: default OFF until measured)
			bool originalPathway = false;                  // [vpv] pipeline_original_pathway = on
			std::vector<std::string> laneProblems;         // invalid analysis_lane* values (kept at the default)
			std::vector<std::string> cameraProblems;       // invalid camera_link value (kept off)

			bool LaneWanted() const { return !originalPathway && lane.mode != VpSkeleton::LaneSettings::Mode::Off; }
			// The mode in force: the Original pathway always reads the CPU tap.
			TapSourceMode EffectiveTapSource() const { return originalPathway ? TapSourceMode::Cpu : tapSource; }
			// The source ring is fed only when the lane runs and the GPU source is asked for.
			bool TapRingWanted() const { return LaneWanted() && EffectiveTapSource() == TapSourceMode::Auto; }
			bool CameraWanted() const { return !originalPathway && camera == CameraLinkMode::Report; }
			// face.mask is produced only with the lane (its owner fill lives in the renderer's memo) and never on the Original pathway.
			bool FaceWanted() const { return faceDetect && LaneWanted(); }
		};

		// A loader of the configuration file (the working directory's VideoProcessor.cfg by default).
		// Injectable so tests need no file. Returns false when no file could be read (all keys default).
		using ConfigLoader = std::function<bool(ConfigFile&)>;

		// Loads effective VP-V sidecar config for the renderer's selected configuration path
		// (SetRendererConfigurationPath, resolved by Load(RENDERER_FILENAME)) when the host set one,
		// else the working directory's VideoProcessor.cfg, falling back to standalone vpv.cfg when
		// VideoProcessor.cfg is absent. Fails closed if vpv.cfg exists and cannot load.
		inline bool LoadDefaultEffective(ConfigFile& config, std::string* errorOut = nullptr)
		{
			if (errorOut)
				errorOut->clear();
			const std::string configuredPath = ConfigFile::GetRendererConfigurationPath();
			ConfigFile hostConfig;
			const bool hostLoaded = !configuredPath.empty()
				? hostConfig.Load(ConfigFile::RENDERER_FILENAME)
				: hostConfig.Load();
			if (hostLoaded)
			{
				ConfigFile effectiveConfig;
				if (!Vpv::SidecarConfig::LoadEffective(hostConfig, effectiveConfig, nullptr, errorOut))
					return false;
				config = effectiveConfig;
				return true;
			}
			if (Vpv::SidecarConfig::SidecarExistsFor(configuredPath))
			{
				const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(configuredPath);
				ConfigFile sidecarConfig;
				if (!Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(vpvPath, sidecarConfig))
				{
					if (errorOut)
						*errorOut = "vpv.cfg: failed to load '" + vpvPath + "'";
					return false;
				}
				if (!sidecarConfig.GetWarnings().empty())
				{
					if (errorOut)
						*errorOut = "vpv.cfg: parse warning in '" + vpvPath + "': " + sidecarConfig.GetWarnings().front();
					return false;
				}
				config = sidecarConfig;
				return true;
			}
			return false;
		}

		// The renderer's selected configuration path (SetRendererConfigurationPath, resolved by
		// Load(RENDERER_FILENAME)) when the host set one, else the working directory's VideoProcessor.cfg,
		// routed through Vpv::SidecarConfig::LoadEffective (and standalone vpv.cfg when absent).
		inline bool DefaultLoader(ConfigFile& config)
		{
			return LoadDefaultEffective(config, nullptr);
		}

		using SectionValues = std::map<std::string, std::string>;

		// The [vpv.skeleton] keys from the section's own map (null = no section). Keys are looked up exactly as
		// ConfigFile::TryGetString does (NormalizeName); the pathway keys of other sections are the caller's (Parse).
		inline Settings ParseSection(const SectionValues* sectionValues)
		{
			Settings s;
			auto tryGet = [sectionValues](const char* key, std::string& out) -> bool {
				if (!sectionValues)
					return false;
				const auto it = sectionValues->find(ConfigFile::NormalizeName(key));
				if (it == sectionValues->end())
					return false;
				out = it->second;
				return true;
			};
			// W23-CFG-H2: surface unknown keys in [vpv.skeleton] visibly via laneProblems (never silently ignored).
			if (sectionValues)
			{
				static const char* const kKnownKeys[] = {
					"analysis_lane", "analysis_lane_chunk_us", "analysis_lane_deterministic",
					"analysis_lane_test_wait_ms", "source_stats_walk", "skeleton_gpu_gap",
					"grain_split_storage", "lane_tap_source", "camera_link", "face_detect"
				};
				for (const auto& kv : *sectionValues)
				{
					bool known = false;
					for (const char* k : kKnownKeys)
						known = known || kv.first == k;
					if (!known)
						s.laneProblems.push_back("unknown key '" + kv.first + "' in [vpv.skeleton]");
				}
			}
			static const char* const kLaneKeys[] = { "analysis_lane", "analysis_lane_chunk_us", "analysis_lane_deterministic",
				"analysis_lane_test_wait_ms", "source_stats_walk" };
			for (const char* key : kLaneKeys)
			{
				std::string raw;
				if (!tryGet(key, raw))
					continue;
				const std::string value = ConfigFile::NormalizeName(raw);
				if (!s.lane.Parse(key, value.c_str()))
					s.laneProblems.push_back(std::string(key) + " '" + raw + "' is not valid; kept at its default");
			}
			std::string raw;
			if (tryGet("skeleton_gpu_gap", raw))
			{
				const std::string value = ConfigFile::NormalizeName(raw);
				if (value == "off")
					s.gpuGap = GpuGapMode::Off;
				else if (value == "after_render")
					s.gpuGap = GpuGapMode::AfterRender;
				else
					s.laneProblems.push_back("skeleton_gpu_gap '" + raw + "' is not valid (off|after_render); kept off");
			}
			if (tryGet("grain_split_storage", raw))
			{
				const std::string value = ConfigFile::NormalizeName(raw);
				if (value == "full")
					s.grainStorage = GrainStorage::Full;
				else if (value == "compact")
					s.grainStorage = GrainStorage::Compact;
				else
					s.laneProblems.push_back("grain_split_storage '" + raw + "' is not valid (full|compact); kept compact");
			}
			if (tryGet("lane_tap_source", raw))
			{
				const std::string value = ConfigFile::NormalizeName(raw);
				if (value == "auto")
					s.tapSource = TapSourceMode::Auto;
				else if (value == "cpu")
					s.tapSource = TapSourceMode::Cpu;
				else
					s.laneProblems.push_back("lane_tap_source '" + raw + "' is not valid (auto|cpu); kept auto");
			}
			if (tryGet("face_detect", raw))
			{
				const std::string value = ConfigFile::NormalizeName(raw);
				if (value == "off")
					s.faceDetect = false;
				else if (value == "on")
					s.faceDetect = true;
				else
					s.laneProblems.push_back("face_detect '" + raw + "' is not valid (off|on); kept off");
			}
			std::string camera;
			if (tryGet("camera_link", camera))
			{
				const std::string value = ConfigFile::NormalizeName(camera);
				if (value == "off")
					s.camera = CameraLinkMode::Off;
				else if (value == "report")
					s.camera = CameraLinkMode::Report;
				else
					s.cameraProblems.push_back("camera_link '" + camera + "' is not valid (off|report); kept off");
			}
			return s;
		}

		inline Settings Parse(const ConfigFile& config)
		{
			Settings s = ParseSection(config.GetSectionValues(kSection));
			std::string pathway;
			if (config.TryGetString("vpv", "pipeline_original_pathway", pathway) ||
				config.TryGetString("vprenderer", "pipeline_original_pathway", pathway) ||
				config.TryGetString("vpvr.display", "pipeline_original_pathway", pathway) ||
				config.TryGetString("display", "pipeline_original_pathway", pathway))
				s.originalPathway = ConfigFile::NormalizeName(pathway) == "on";
			return s;
		}

		// Reads through `loader` (null = the working directory's file). An unreadable file gives defaults
		// (everything off: analysis_lane, camera_link and skeleton_gpu_gap; Original forces all off).
		inline Settings Load(const ConfigLoader& loader = ConfigLoader())
		{
			ConfigFile config;
			if (!loader)
			{
				if (!DefaultLoader(config))
					return Settings();
				return Parse(config);
			}
			if (!loader(config))
				return Settings();
			ConfigFile effective;
			if (!Vpv::SidecarConfig::LoadEffective(config, effective))
				return Settings();
			return Parse(effective);
		}
	}
}
