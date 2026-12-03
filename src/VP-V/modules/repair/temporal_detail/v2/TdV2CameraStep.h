// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// PROD-9.5 (TD-ANCHOR-H): The ONE adapter from the shared camera product to TD's P7 homographies.
// CameraModel::Fitter::Fit -> CameraModel::CameraMotion gives Params mapping N-1 -> N in picture-centred source px.
// TD's homographies operate in absolute pixel-index coordinates (pixel (x, y) = centre):
//   StepHomographyFromCamera        = T(+c) * inverse(Params) * T(-c)  -> H_{N -> N-1} (stepCameraHomography)
//   ForwardStepHomographyFromCamera = T(+c) * Params * T(-c)           -> H_{N-1 -> N} (forward direction)
// Uses shared CameraModel::Invert (GlobalModelGeometry.cpp). Header-only, C++14/17.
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

		inline Homography3x3 ConjugateByPictureCentre(const double mIn[9], const CameraModel::CameraMotion& cm, const ActiveRect& active)
		{
			const bool havePicture = (cm.picture.right > cm.picture.left) && (cm.picture.bottom > cm.picture.top);
			const double cx = havePicture ? cm.picture.CentreX() - 0.5 : 0.5 * static_cast<double>(active.x0 + active.x1) - 0.5;
			const double cy = havePicture ? cm.picture.CentreY() - 0.5 : 0.5 * static_cast<double>(active.y0 + active.y1) - 0.5;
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

	inline Homography3x3 StepHomographyFromCamera(const CameraModel::CameraMotion& cm, const ActiveRect& active)
	{
		double p[9] = {};
		double det = 0.0;
		if (!CameraStepDetail::UsableParams(cm, p, det))
			return Homography3x3{};
		bool invOk = false;
		const CameraModel::Params inv = CameraModel::Invert(cm.params, &invOk);
		if (!invOk)
			return Homography3x3{};
		return CameraStepDetail::ConjugateByPictureCentre(inv.h, cm, active);
	}

	inline Homography3x3 ForwardStepHomographyFromCamera(const CameraModel::CameraMotion& cm, const ActiveRect& active)
	{
		double p[9] = {};
		double det = 0.0;
		if (!CameraStepDetail::UsableParams(cm, p, det))
			return Homography3x3{};
		return CameraStepDetail::ConjugateByPictureCentre(p, cm, active);
	}
}
