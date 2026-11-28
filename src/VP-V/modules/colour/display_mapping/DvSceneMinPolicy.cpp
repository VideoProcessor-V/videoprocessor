// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <vprenderer/DolbyVisionLuminancePolicy.h>
#include <VP-V/modules/colour/display_mapping/DvSceneMinPolicy.h>

namespace DolbyVisionLuminancePolicy
{
	bool SceneMinNits(const DolbyVisionTunnelFrameMetadata& dm, float& nits)
	{
		nits = 0;
		if (!dm.valid || !dm.hasSceneMetadata || dm.sceneMinPq > 4095 ||
			dm.sceneMaxPq > 4095 || dm.sceneAvgPq > 4095)
			return false;
		nits = pl_hdr_rescale(PL_HDR_PQ, PL_HDR_NITS,
			static_cast<float>(dm.sceneMinPq) / 4095.0f);
		return true;
	}

	DolbyVisionLuminanceStatus ApplyWithSceneMin(
		const DolbyVisionTunnelFrameMetadata& dm, pl_hdr_metadata& hdr)
	{
		DolbyVisionLuminanceStatus status = Apply(dm, hdr);
		status.sceneMinAvailable = SceneMinNits(dm, status.sceneMin);
		return status;
	}

	float SceneMinPq(const DolbyVisionTunnelFrameMetadata& dm)
	{
		float unused = 0;
		return SceneMinNits(dm, unused) ?
			static_cast<float>(dm.sceneMinPq) / 4095.0f : -1.0f;
	}
}
