// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

struct DolbyVisionTunnelFrameMetadata;
struct DolbyVisionLuminanceStatus;
struct pl_hdr_metadata;

namespace DolbyVisionLuminancePolicy
{
	// audit 2026-10-16: the L1 scene minimum. pl_hdr_metadata has no scene
	// minimum (only max_pq_y / avg_pq_y), and min_luma is the static
	// mastering/source black, so this is deliberately NOT written into hdr.
	// Returns false (nits = 0) when L1 is absent or out of range; a present
	// black scene minimum returns true with 0 nits.
	bool SceneMinNits(const DolbyVisionTunnelFrameMetadata& dm, float& nits);

	// Apply plus the L1 scene minimum on the status (2026-10-17). hdr is
	// written exactly as by Apply; the minimum is status only.
	DolbyVisionLuminanceStatus ApplyWithSceneMin(const DolbyVisionTunnelFrameMetadata& dm, pl_hdr_metadata& hdr);

	// audit 2026-10-16: PQ 0-1 scene minimum for a future VP-owned curve
	// (same 4095 normalisation as max_pq_y / avg_pq_y). -1 when absent.
	float SceneMinPq(const DolbyVisionTunnelFrameMetadata& dm);
}
