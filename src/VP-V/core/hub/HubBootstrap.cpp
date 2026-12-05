// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Explicit registration of the skeleton hub (M2 D-g). This translation unit is kept by
// /INCLUDE:VpvHubBootstrapAnchor in the renderer projects' items props, so the registration cannot be
// dropped by the linker and costs no line in the host files. It runs at module load, before any
// renderer, capture or file thread exists.

#include "ExtensionHub.h"
#include "HubBootstrap.h"

#include <VP-V/modules/control/config/VpvSettingsModule.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/CaptureExtension.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>
#include <VP-V/modules/input/source_analysis/lane/P1GpuFill.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/input/queue_timing/IngressPolicy.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/motion/estimation/P2CpuForm.h>
#include <VP-V/modules/motion/estimation/VectorEngineExtension.h>
#include <VP-V/modules/motion/consumers/DejudderExtension.h>
#include <VP-V/modules/output/presentation/PresenterExtension.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
// Last: DiagnosticOverrides.h includes <windows.h> without NOMINMAX; the headers above use (std::min/max) forms that its macros break.
#include <VP-V/modules/control/diagnostics/DiagnosticOverridesModule.h>
#include <VP-V/modules/control/diagnostics/ComputeOnceModule.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpu.h>

namespace
{
	int RegisterAtLoad()
	{
		// The settings module serves the host's settings-load hooks (M2 P3); the hub order does not matter to it.
		Vpv::Settings::RegisterSettingsModule();
		// Fixed fan-out order (doc 63 section 1): resync / FrameSeal first, so every later module
		// sees the frame already sealed.
		Vpv::Resync::RegisterResyncExtension();
		// R15 DecideIngress (M2 P10-5): pulldown detection, the film clock and the stale-delivery gap of the renderer
		// registered under the hook's host.
		Vpv::Ingress::RegisterIngressPolicy();
		// The vector engine (M2 P5a): answers vpv.vector_engine.v1, turns the queue events into motion invalidation
		// requests (OnQueue) and stops the optical-flow producer at GpuReleased; before its consumers.
		VpMotion::RegisterVectorEngineExtension();
		// The presentation module (Phase 3, refs/108): the R11 main-present interval, the R12 render-ahead step and
		// the R14 present end. Before the skeleton module: at R12 the Presenter's step ran before the skeleton's
		// post-present spare in the host's own order.
		Vpv::Presentation::RegisterPresenterExtension();
		// L-CORE (P13 source-plane views): BEFORE the skeleton module so SourcePlanesModule::OnFrame(Entrance) offers
		// the current render frame BEFORE SkeletonModule::OnFrame(Entrance) runs RunDeferredLive (H-01: prevents premature
		// P13 Entry::Declined latching and supplies canonical G8 sourceBits); owner fill registers lazily via EnsureRegistered().
		Vpv::Capture::RegisterSourcePlanesModule();
		// Activation (all off by default, [vpv.skeleton]): the analysis lane, then the camera link (report).
		Vpv::Skeleton::RegisterSkeletonModule();
		// The capture routes (M2 P10): the conversion route, the early upload after the publish, the live capture
		// switches and the unpackers' GPU release, for the renderer registered under the hook's host.
		// Registered AFTER VectorEngineExtension and SkeletonModule because ExtensionHub::OnLifecycle iterates in
		// forward order: MotionAheadProducer stops and SkeletonModule joins its lane worker before EarlyUpload::Close().
		Vpv::Capture::RegisterCaptureExtension();
		VpRebase::OwnerFills::RegisterRebaseOwnerModule();   // W6-3d / P-10: kP0RebaseDecision (Cpu) + kP6EntranceAhead (Gpu) owner fills
		Vpv::Regions::RegisterEdgeMapModule();   // L-B5: kEdgeMap owner fill (rule 3; needs the skeleton + P13 views)
		Vpv::Regions::RegisterP11CropModule();   // E3b: kP11RegionBlockStats crop-variant owner fill (needs the skeleton + P13 view)
		Vpv::Regions::RegisterP12CropModule();   // E3b-2: kP12LightLevel crop-variant owner fill (computed from the P11 crop product)
		GrainSplit::Gpu::RegisterGrainSplitOwnerModule();   // 15b A1: kP10GrainSplit + kP10cGrainSplitChroma variant owner fills (before P10g)
		GrainSplit::LevelGpu::RegisterGrainLevelModule();   // P10g T3: kP10gGrainLevel owner fill (sees P10 AlreadyRegistered from A1)
		Vpv::GrainBand::RegisterBandMemoModule();   // M2#0 (U2 P30): kBandMemo GPU + CPU owner fills (needs the skeleton + P13/P1 views)
		VpMotion::RegisterP2CpuFormModule();   // B-prereq (a): kP2VectorPair CPU form (pair + global); needs the skeleton + the vector engine
		Vpv::FrameAnalysis::RegisterP1GpuModule();   // L-B4 (BBP-B B2): kP1HalfLuma GPU owner fill, the matcher pyramid variant
		Vpv::FrameAnalysis::RegisterP1CpuModule();   // D3 / FIX3-D6: zero-wait no-lane kP1HalfLuma CPU owner fill (shadowed when analysis_lane is ON)
		Vpv::Camera::RegisterCameraExtension();
		CameraLink::RegisterP9OwnerModule();   // L-B4-P9-FILL: kP9CameraSmoothed CPU owner fill fed from P7 slots
		// The de-judder / per-refresh timeline (M2 P5b): after the vector engine and the camera link, before the
		// entrance and core segments (doc 59 2.2 list order); its views, PlanOutputs and the QueueFlush steering reset.
		VpMotion::RegisterDejudderExtension();
		Vpv::Diagnostics::RegisterDiagnosticOverridesModule();   // status only: the diagnostic override line
		Vpv::Diagnostics::RegisterComputeOnceModule();           // compute-once detectors 2 + 3 (status / report / log; off by default)
		Vpv::Diagnostics::ActivityToastGpu::RegisterActivityToastGpuModule();   // GPU toast overlay cleanup on GpuReleased / Shutdown
		Vpv::Hub::RegisterHub();
		return 1;
	}
}

extern "C" int VpvHubBootstrapAnchor = RegisterAtLoad();

std::vector<std::string> HubBootstrap::RegisteredModuleOrderForTest()
{
	return Vpv::Hub::ExtensionHub::Instance().ModuleNames();
}
