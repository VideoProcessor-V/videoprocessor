// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VpvHostAccess::AnalyzeScene (the S3 scene-detector guard): a header of its own so the thunk (inside Bill's
// renderer TU) and the test-only export in VpvRenderer.cpp instantiate the SAME template body.

#include <VP-V/host/VpvLvrSeam.h>
#include <AnalysisLumaSource.h>
#include <SceneDetector.h>

#include <cstdint>
#include <type_traits>

template<class HostImpl>
inline bool OriginalPathwayOf(const HostImpl& h) noexcept
{
	return VpvHostAccess::IsOriginalPathway(static_cast<const void*>(&h));
}

// Original pathway: apply a pending detector-reset sentinel, then hand the frame to Bill's own
// scene-detector lines (always false: the caller's Bill block runs).
template<class HostImpl>
inline bool SceneSentinelResetThenBill(HostImpl& h, uint64_t sceneDetectorGeneration)
{
	if (VpvHostAccess::ConsumeSceneDetectorSentinel(static_cast<void*>(&h)))
		h.sceneDetector.Reset(sceneDetectorGeneration);
	return false;
}

// VPV-GATED
template<class HostImpl, class AnalysisSourceT>
bool VpvHostAccess::AnalyzeScene(
	HostImpl& h,
	SceneDetectorResult& out,
	bool cadenceRepeat,
	const AnalysisSourceT& analysisSource,
	// PRECISION-OK 119#1: byte-addressable pointer to 16-bit P010 luma rows (p010RowBytes)
	const uint8_t* yPixels,
	int width,
	int height,
	size_t p010RowBytes,
	uint64_t sourceSequence,
	int64_t timingTimestamp,
	uint64_t sceneDetectorGeneration,
	const VideoState& state,
	bool enabled)
{
	const bool originalPathway = OriginalPathwayOf(h);
	if (originalPathway)
		return SceneSentinelResetThenBill(h, sceneDetectorGeneration);
	static_assert(std::is_same<AnalysisSourceT, AnalysisLumaSource>::value,
		"VpvHostAccess::AnalyzeScene requires an AnalysisLumaSource");
	out = AnalyzeScene(
		static_cast<void*>(&h), cadenceRepeat, static_cast<const void*>(&analysisSource),
		yPixels, width, height, p010RowBytes, sourceSequence, timingTimestamp,
		sceneDetectorGeneration, state, enabled);
	return true;
}
