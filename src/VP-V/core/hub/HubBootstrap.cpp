// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif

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
		// Fixed fan-out order (doc 63 section 1), ONE table: HubBootstrap.h VPV_HUB_MODULE_TABLE; the reason for each
		// entry's place is the comment next to it there.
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
