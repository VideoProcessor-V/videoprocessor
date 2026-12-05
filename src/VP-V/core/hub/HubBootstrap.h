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
// The comment beside each entry is the reason for its place in the order (kept from the original bootstrap).
#define VPV_HUB_MODULE_TABLE(X) \
	/* The settings module serves the host's settings-load hooks (M2 P3); the hub order does not matter to it. */ \
	X("settings", Vpv::Settings::RegisterSettingsModule) \
	/* Fixed fan-out order (doc 63 section 1): resync / FrameSeal first, so every later module */ \
	/* sees the frame already sealed. */ \
	X("resync", Vpv::Resync::RegisterResyncExtension) \
	/* R15 DecideIngress (M2 P10-5): pulldown detection, the film clock and the stale-delivery gap of the renderer */ \
	/* registered under the hook's host. */ \
	X("input.queue_timing", Vpv::Ingress::RegisterIngressPolicy) \
	/* The vector engine (M2 P5a): answers vpv.vector_engine.v1, turns the queue events into motion invalidation */ \
	/* requests (OnQueue) and stops the optical-flow producer at GpuReleased; before its consumers. */ \
	X("vector_engine", VpMotion::RegisterVectorEngineExtension) \
	/* The presentation module (Phase 3, refs/108): the R11 main-present interval, the R12 render-ahead step and */ \
	/* the R14 present end. Before the skeleton module: at R12 the Presenter's step ran before the skeleton's */ \
	/* post-present spare in the host's own order. */ \
	X("presenter", Vpv::Presentation::RegisterPresenterExtension) \
	/* L-CORE (P13 source-plane views): BEFORE the skeleton module so SourcePlanesModule::OnFrame(Entrance) offers */ \
	/* the current render frame BEFORE SkeletonModule::OnFrame(Entrance) runs RunDeferredLive (H-01: prevents premature */ \
	/* P13 Entry::Declined latching and supplies canonical G8 sourceBits); owner fill registers lazily via EnsureRegistered(). */ \
	X("input.capture.source_planes", Vpv::Capture::RegisterSourcePlanesModule) \
	/* Activation (all off by default, [vpv.skeleton]): the analysis lane, then the camera link (report). */ \
	X("skeleton", Vpv::Skeleton::RegisterSkeletonModule) \
	/* The capture routes (M2 P10): the conversion route, the early upload after the publish, the live capture */ \
	/* switches and the unpackers' GPU release, for the renderer registered under the hook's host. */ \
	/* Registered AFTER VectorEngineExtension and SkeletonModule because ExtensionHub::OnLifecycle iterates in */ \
	/* forward order: MotionAheadProducer stops and SkeletonModule joins its lane worker before EarlyUpload::Close(). */ \
	X("input.capture", Vpv::Capture::RegisterCaptureExtension) \
	/* W6-3d / P-10: kP0RebaseDecision (Cpu) + kP6EntranceAhead (Gpu) owner fills */ \
	X("scaling.rebase.owner_fills", VpRebase::OwnerFills::RegisterRebaseOwnerModule) \
	/* L-B5: kEdgeMap owner fill (rule 3; needs the skeleton + P13 views) */ \
	X("input.source_analysis.edge_map", Vpv::Regions::RegisterEdgeMapModule) \
	/* E3b: kP11RegionBlockStats crop-variant owner fill (needs the skeleton + P13 view) */ \
	X("input.source_analysis.p11_crop_owner", Vpv::Regions::RegisterP11CropModule) \
	/* E3b-2: kP12LightLevel crop-variant owner fill (computed from the P11 crop product) */ \
	X("input.source_analysis.p12_crop_owner", Vpv::Regions::RegisterP12CropModule) \
	/* 15b A1: kP10GrainSplit + kP10cGrainSplitChroma variant owner fills (before P10g) */ \
	X("repair.grain_split.variant_owner", GrainSplit::Gpu::RegisterGrainSplitOwnerModule) \
	/* P10g T3: kP10gGrainLevel owner fill (sees P10 AlreadyRegistered from A1) */ \
	X("repair.grain_split.grain_level", GrainSplit::LevelGpu::RegisterGrainLevelModule) \
	/* M2#0 (U2 P30): kBandMemo GPU + CPU owner fills (needs the skeleton + P13/P1 views) */ \
	X("repair.grain_split.band_memo", Vpv::GrainBand::RegisterBandMemoModule) \
	/* B-prereq (a): kP2VectorPair CPU form (pair + global); needs the skeleton + the vector engine */ \
	X("motion.estimation.p2_cpu_form", VpMotion::RegisterP2CpuFormModule) \
	/* L-B4 (BBP-B B2): kP1HalfLuma GPU owner fill, the matcher pyramid variant */ \
	X("input.source_analysis.p1_gpu", Vpv::FrameAnalysis::RegisterP1GpuModule) \
	/* D3 / FIX3-D6: zero-wait no-lane kP1HalfLuma CPU owner fill (shadowed when analysis_lane is ON) */ \
	X("input.source_analysis.p1_cpu", Vpv::FrameAnalysis::RegisterP1CpuModule) \
	X("camera", Vpv::Camera::RegisterCameraExtension) \
	/* L-B4-P9-FILL: kP9CameraSmoothed CPU owner fill fed from P7 slots */ \
	X("motion.estimation.p9_camera_smoothed", CameraLink::RegisterP9OwnerModule) \
	/* The de-judder / per-refresh timeline (M2 P5b): after the vector engine and the camera link, before the */ \
	/* entrance and core segments (doc 59 2.2 list order); its views, PlanOutputs and the QueueFlush steering reset. */ \
	X("motion.dejudder", VpMotion::RegisterDejudderExtension) \
	/* status only: the diagnostic override line */ \
	X("diagnostic_overrides", Vpv::Diagnostics::RegisterDiagnosticOverridesModule) \
	/* compute-once detectors 2 + 3 (status / report / log; off by default) */ \
	X("compute_once", Vpv::Diagnostics::RegisterComputeOnceModule) \
	/* GPU toast overlay cleanup on GpuReleased / Shutdown */ \
	X("activity_toast_gpu", Vpv::Diagnostics::ActivityToastGpu::RegisterActivityToastGpuModule)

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
