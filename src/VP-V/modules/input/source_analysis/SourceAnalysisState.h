// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P11a-f (refs/110 s2.6): the source-resolution latch state of the renderer (Stage 12 step B), moved out of
// LibplaceboVideoRenderer.cpp's Impl as `Vpv::HostState::SourceAnalysis` (core/hub/HostState.h), reached as
// `vpv.sourceAnalysis.x`. Data only; types and initial values unchanged. Effective resolution, bitrate quality and
// bit depth of every source, read on the native frame (EntrancePlanner.inl feeds it; look-ahead walks and the vector
// engine host read it). The monitor is the module's own class (SourceResolutionMonitor.h).
// The layout reserve for the future P15/P15c members is already declared by QualityPatternRecord.h (r2/p15-decl-b).
// C++14 only.

#include <VP-V/modules/input/source_analysis/SceneDetector12.h>
#include <VP-V/modules/input/source_analysis/events/shared/BillSceneFromU7.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdKeys.h>

#include <atomic>
#include <cstdint>

namespace Vpv
{
	struct SourceAnalysisState
	{
		SourceResolutionMonitor::Monitor sourceMonitor;
		SourceIdentity::AbrNoticeSite abrNotice;   // FP2: the ABR notice relay + serial (identity/SourceIdKeys.h)
		uint64_t sourceMonitorSequence = 0;
		bool sourceMonitorHistorySet = false;
		bool sourceMonitorDvLogged = false;
		SceneDetector12 sceneDetector12;
		bool sceneDetectorSentinelArmed = false;
		// P6-CUTLAW: the VP-V pathway's scene seam follows U7 (BillSceneFromU7); Bill's analysis is not run there.
		BillSceneU7State billSceneU7;
		uint64_t billSceneGeneration = 0;
		bool billSceneGenerationSet = false;
		uint64_t billSceneUnansweredRun = 0;   // consecutive frames U7 could not answer (the 1 s persistence bar)
		// Read by the UI thread (the "scene cuts" status line); published by the seam after each frame.
		std::atomic<uint64_t> statusU7Cuts{ 0 };
		std::atomic<uint64_t> statusUnanswered{ 0 };
		std::atomic<bool> statusSeen{ false };
		// P6-CUTLAW (prod): the raising U7 demand this seam declared (OutputSegments EnsureDemand pattern); droppable with its helpers.
		bool billSceneDemandActive = false;
		const void* billSceneDemandHost = nullptr;
		uint64_t billSceneDemandErasures = 0;
	};
}
