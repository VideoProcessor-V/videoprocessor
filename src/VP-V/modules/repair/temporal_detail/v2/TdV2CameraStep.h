// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SCAFFOLD (TD-ANCHOR-H-SCAFFOLD, inert). TD-ANCHOR-H: the ONE adapter from the shared camera product to TD's P7 step homography.
// The shared fitter (CameraModel::Fitter::Fit -> CameraModel::CameraMotion, global_model/GlobalModelFit.h, CameraMotion.h)
// gives Params that map a point of frame N-1 to frame N, in source pixels with the origin at the CENTRE of the active
// picture (CameraMotion.h conventions; a pixel's centre is at integer + 0.5 in frame pixels). TD's stepCameraHomography is
// H_{cur->prev} in the engine's absolute pixel-index frame (pixel (x, y) = its centre, FrameProcessInput /
// GpuFrameInput::stepCameraHomography). So for the pair (N-1, N):
//   H_td = T(+c) * inverse(Params) * T(-c),  c = the picture centre in pixel-index coordinates = CentreX() - 0.5.
// The centre is the record's own picture rect (the frame its Params were fitted in); the caller's active rect stands in
// only when the record carries no picture rect. The result is invalid (so TD's camera cells use the vectors) when the
// record is not valid, the model type is None, or the Params are not invertible.
// Header-only, C++14/17.
#pragma once

#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>

#include <cmath>

namespace TdV2
{
	inline Homography3x3 StepHomographyFromCamera(const CameraModel::CameraMotion& cm, const ActiveRect& active)
	{
		// SCAFFOLD (TD-ANCHOR-H-SCAFFOLD): inert, no step; the adapter lands in TD-ANCHOR-H (prod).
		(void)cm;
		(void)active;
		return Homography3x3{};
	}

	inline Homography3x3 ForwardStepHomographyFromCamera(const CameraModel::CameraMotion& cm, const ActiveRect& active)
	{
		// SCAFFOLD (TD-ANCHOR-H-SCAFFOLD): inert, no homography; lands in TD-ANCHOR-H (prod).
		(void)cm;
		(void)active;
		return Homography3x3{};
	}
}
