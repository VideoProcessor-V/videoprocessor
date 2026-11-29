// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// TD-ANCHOR-H: the ONE adapter from the shared camera product to TD's P7 homographies.
// The shared fitter (CameraModel::Fitter::Fit -> CameraModel::CameraMotion, global_model/GlobalModelFit.h, CameraMotion.h)
// gives Params that map a point of frame N-1 to frame N, in source pixels with the origin at the CENTRE of the active
// picture (CameraMotion.h conventions; a pixel's centre is at integer + 0.5 in frame pixels). TD's homographies are in the
// engine's absolute pixel-index frame (pixel (x, y) = its centre). For the pair (N-1, N), with c = the picture centre in
// pixel-index coordinates = CentreX() - 0.5:
//   StepHomographyFromCamera        = T(+c) * inverse(Params) * T(-c)  -> H_{N -> N-1}, TD's stepCameraHomography (cur -> prev)
//   ForwardStepHomographyFromCamera = T(+c) * Params * T(-c)           -> H_{N-1 -> N}, the record's own direction (e.g. cur ->
//                                                                         next for the pair (cur, next): a nextPeak camera H)
// The centre is the record's own picture rect (the frame its Params were fitted in); the caller's active rect stands in
// only when the record carries no picture rect. Both are invalid (so TD's camera cells use the vectors) when the record is
// not valid, the model type is None, or the Params are singular / non-finite.
// Header-only, C++14/17; StepHomographyFromCamera calls the shared CameraModel::Invert, so a TU that calls it links
// global_model\GlobalModelGeometry.cpp (the test project and the Step-0 harness TD_HAS_OPT build already do).
#pragma once

#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2BlendMath.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>

#include <cmath>

namespace TdV2
{
	namespace CameraStepDetail
	{
		// The record's Params when usable (valid, a model, finite, invertible), else false.
		inline bool UsableParams(const CameraModel::CameraMotion& cm, double p[9], double& det)
		{
			if (!cm.valid || cm.params.type == CameraModel::ModelType::None)
				return false;
			for (int i = 0; i < 9; ++i)
			{
				p[i] = cm.params.h[i];
				if (!std::isfinite(p[i]))
					return false;
			}
			det = p[0] * (p[4] * p[8] - p[5] * p[7]) - p[1] * (p[3] * p[8] - p[5] * p[6]) + p[2] * (p[3] * p[7] - p[4] * p[6]);
			return std::isfinite(det) && std::fabs(det) > kSolveNumericalFloor;
		}

		// T(+c) * m * T(-c) in pixel-index coordinates, normalised (h[8] = 1); invalid when not finite.
		inline Homography3x3 ConjugateByPictureCentre(const double mIn[9], const CameraModel::CameraMotion& cm, const ActiveRect& active)
		{
			const bool havePicture = (cm.picture.right > cm.picture.left) && (cm.picture.bottom > cm.picture.top);
			const double cx = havePicture ? cm.picture.CentreX() - 0.5 : 0.5 * static_cast<double>(active.x0 + active.x1) - 0.5;
			const double cy = havePicture ? cm.picture.CentreY() - 0.5 : 0.5 * static_cast<double>(active.y0 + active.y1) - 0.5;
			// m * T(-c), then T(+c) * (...).
			double m[9] = {
				mIn[0], mIn[1], mIn[2] - mIn[0] * cx - mIn[1] * cy,
				mIn[3], mIn[4], mIn[5] - mIn[3] * cx - mIn[4] * cy,
				mIn[6], mIn[7], mIn[8] - mIn[6] * cx - mIn[7] * cy
			};
			for (int col = 0; col < 3; ++col)
			{
				m[0 * 3 + col] += cx * m[2 * 3 + col];
				m[1 * 3 + col] += cy * m[2 * 3 + col];
			}
			Homography3x3 out;
			const double s = m[8];
			if (!std::isfinite(s) || std::fabs(s) <= kSolveNumericalFloor)
				return out;
			for (int i = 0; i < 9; ++i)
			{
				out.h[i] = m[i] / s;
				if (!std::isfinite(out.h[i]))
					return Homography3x3{};
			}
			out.h[8] = 1.0;
			out.valid = true;
			return out;
		}
	}

	// H_{N -> N-1} (TD's stepCameraHomography for frame N, cur -> prev) from the record of the pair (N-1, N).
	inline Homography3x3 StepHomographyFromCamera(const CameraModel::CameraMotion& cm, const ActiveRect& active)
	{
		double p[9] = {};
		double det = 0.0;
		if (!CameraStepDetail::UsableParams(cm, p, det))
			return Homography3x3{};
		// inverse(Params) by the shared camera unit (rule 24; audit LOW-2): CameraModel::Invert (GlobalModelGeometry.cpp),
		// linked wherever this adapter is used (VideoProcessor-Test; the Step-0 harness's TD_HAS_OPT build).
		bool invOk = false;
		const CameraModel::Params inv = CameraModel::Invert(cm.params, &invOk);
		if (!invOk)
			return Homography3x3{};
		return CameraStepDetail::ConjugateByPictureCentre(inv.h, cm, active);
	}

	// H_{N-1 -> N}, the record's own direction, from the record of the pair (N-1, N) (e.g. cur -> next for the pair
	// (cur, next)). Same validity rules as StepHomographyFromCamera.
	inline Homography3x3 ForwardStepHomographyFromCamera(const CameraModel::CameraMotion& cm, const ActiveRect& active)
	{
		double p[9] = {};
		double det = 0.0;
		if (!CameraStepDetail::UsableParams(cm, p, det))
			return Homography3x3{};
		return CameraStepDetail::ConjugateByPictureCentre(p, cm, active);
	}
}
