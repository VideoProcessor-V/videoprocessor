// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Explicit registration of the skeleton hub (M2 D-g). This translation unit is kept by
// /INCLUDE:VpvHubBootstrapAnchor in the renderer projects' items props, so the registration cannot be
// dropped by the linker and costs no line in the host files. It runs at module load, before any
// renderer, capture or file thread exists.

#include "ExtensionHub.h"
#include "HubBootstrap.h"
#include <DebugLog.h>

#include <VP-V/modules/control/config/VpvSettingsModule.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/CaptureExtension.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>
#include <VP-V/modules/input/source_analysis/lane/P1GpuFill.h>
#include <VP-V/modules/input/source_analysis/regions/EdgeMapFill.h>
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
		// Fixed fan-out order (doc 63 section 1), ONE table: HubBootstrap.h VPV_HUB_MODULE_TABLE (the reasons for the
		// order are in the notes below). The settings module serves the host's settings-load hooks (M2 P3); the hub
		// order does not matter to it. Resync / FrameSeal first, so every later module sees the frame already sealed.
		// The vector engine (M2 P5a) answers vpv.vector_engine.v1 and stops the optical-flow producer at GpuReleased;
		// before its consumers. The presenter (Phase 3, refs/108) is before the skeleton module: at R12 the Presenter's
		// step ran before the skeleton's post-present spare in the host's own order. SourcePlanes (L-CORE, P13) is
		// BEFORE the skeleton module so its OnFrame(Entrance) offers the render frame before SkeletonModule runs
		// RunDeferredLive (H-01). The capture extension is AFTER the vector engine and the skeleton because
		// ExtensionHub::OnLifecycle iterates in forward order: MotionAheadProducer stops and SkeletonModule joins its
		// lane worker before EarlyUpload::Close(). The owner-fill modules (rebase, edge map, grain split, P1, P2, P9)
		// need the skeleton (and, for some, P13 views / the vector engine); the camera link is after P1; the de-judder
		// is after the vector engine and the camera link; the diagnostics modules are status only.
#define VPV_HUB_REGISTER(name, fn) fn();
		VPV_HUB_MODULE_TABLE(VPV_HUB_REGISTER)
#undef VPV_HUB_REGISTER
		// Startup self-check: the registered order must be the table's (a module renamed without the table is visible).
		const std::vector<std::string> registered = Vpv::Hub::ExtensionHub::Instance().ModuleNames();
		if (registered != HubBootstrap::RegisteredModuleOrderForTest())
			DebugLog::Log("Hub bootstrap: the registered module order differs from VPV_HUB_MODULE_TABLE (%u registered)",
				static_cast<unsigned>(registered.size()));
		Vpv::Hub::RegisterHub();
		return 1;
	}
}

extern "C" int VpvHubBootstrapAnchor = RegisterAtLoad();
