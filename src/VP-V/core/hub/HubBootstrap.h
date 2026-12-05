// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <string>
#include <vector>

// The ONE ordered table of the skeleton hub's modules (name + registration function), in registration (= fan-out)
// order (doc 63 section 1). HubBootstrap.cpp expands it into the registration calls; the test seam below expands the
// same table into the names. This header includes nothing of the modules and has no side effects, so the test
// project can compile it without linking or running the bootstrap.
//   X(moduleName, registrationFunction)   moduleName is the module's own Name().
// Order constraints (kept by their comments in HubBootstrap.cpp): resync first; vector_engine and skeleton before
// input.capture; input.capture.source_planes before skeleton; owner-fill modules after the skeleton.
#define VPV_HUB_MODULE_TABLE(X) 	X("settings", Vpv::Settings::RegisterSettingsModule) 	X("resync", Vpv::Resync::RegisterResyncExtension) 	X("input.queue_timing", Vpv::Ingress::RegisterIngressPolicy) 	X("vector_engine", VpMotion::RegisterVectorEngineExtension) 	X("presenter", Vpv::Presentation::RegisterPresenterExtension) 	X("input.capture.source_planes", Vpv::Capture::RegisterSourcePlanesModule) 	X("skeleton", Vpv::Skeleton::RegisterSkeletonModule) 	X("input.capture", Vpv::Capture::RegisterCaptureExtension) 	X("scaling.rebase.owner_fills", VpRebase::OwnerFills::RegisterRebaseOwnerModule) 	X("input.source_analysis.edge_map", Vpv::Regions::RegisterEdgeMapModule) 	X("repair.grain_split.variant_owner", GrainSplit::Gpu::RegisterGrainSplitOwnerModule) 	X("repair.grain_split.grain_level", GrainSplit::LevelGpu::RegisterGrainLevelModule) 	X("repair.grain_split.band_memo", Vpv::GrainBand::RegisterBandMemoModule) 	X("motion.estimation.p2_cpu_form", VpMotion::RegisterP2CpuFormModule) 	X("input.source_analysis.p1_gpu", Vpv::FrameAnalysis::RegisterP1GpuModule) 	X("input.source_analysis.p1_cpu", Vpv::FrameAnalysis::RegisterP1CpuModule) 	X("camera", Vpv::Camera::RegisterCameraExtension) 	X("motion.estimation.p9_camera_smoothed", CameraLink::RegisterP9OwnerModule) 	X("motion.dejudder", VpMotion::RegisterDejudderExtension) 	X("diagnostic_overrides", Vpv::Diagnostics::RegisterDiagnosticOverridesModule) 	X("compute_once", Vpv::Diagnostics::RegisterComputeOnceModule) 	X("activity_toast_gpu", Vpv::Diagnostics::ActivityToastGpu::RegisterActivityToastGpuModule)

// Test seam (VP-V only): the module names of the table above, in order. No hub state, no registration.
namespace HubBootstrap
{
	inline std::vector<std::string> RegisteredModuleOrderForTest()
	{
		std::vector<std::string> names;
#define VPV_HUB_NAME(name, fn) names.emplace_back(name);
		VPV_HUB_MODULE_TABLE(VPV_HUB_NAME)
#undef VPV_HUB_NAME
		return names;
	}
}
