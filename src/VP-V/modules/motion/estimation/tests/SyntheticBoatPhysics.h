// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace VideoProcessorTest
{
namespace BoatPhysics
{
	constexpr double kPi = 3.14159265358979323846;

	struct Mat3 { double m[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 }; };

	inline Mat3 Mul(const Mat3& a, const Mat3& b)
	{
		Mat3 c{};
		for (int r = 0; r < 3; ++r)
			for (int col = 0; col < 3; ++col)
			{
				double s = 0.0;
				for (int k = 0; k < 3; ++k) s += a.m[r * 3 + k] * b.m[k * 3 + col];
				c.m[r * 3 + col] = s;
			}
		return c;
	}

	inline Mat3 PureRotationHomography(double wx, double wy, double wz, double fPx, double cx, double cy)
	{
		const double th = std::sqrt(wx * wx + wy * wy + wz * wz);
		Mat3 R{};
		if (th > 1e-12)
		{
			const double kx = wx / th, ky = wy / th, kz = wz / th;
			const double c = std::cos(th), s = std::sin(th), v = 1.0 - c;
			R.m[0] = c + kx * kx * v;      R.m[1] = kx * ky * v - kz * s; R.m[2] = kx * kz * v + ky * s;
			R.m[3] = ky * kx * v + kz * s; R.m[4] = c + ky * ky * v;      R.m[5] = ky * kz * v - kx * s;
			R.m[6] = kz * kx * v - ky * s; R.m[7] = kz * ky * v + kx * s; R.m[8] = c + kz * kz * v;
		}
		const Mat3 K{ { fPx, 0.0, cx, 0.0, fPx, cy, 0.0, 0.0, 1.0 } };
		const Mat3 Kinv{ { 1.0 / fPx, 0.0, -cx / fPx, 0.0, 1.0 / fPx, -cy / fPx, 0.0, 0.0, 1.0 } };
		Mat3 H = Mul(K, Mul(R, Kinv));
		if (std::fabs(H.m[8]) > 1e-12)
			for (int i = 0; i < 9; ++i) H.m[i] /= H.m[8];
		return H;
	}

	inline void ApplyHomographyDelta(const Mat3& H, double x, double y, double& dx, double& dy)
	{
		const double w = H.m[6] * x + H.m[7] * y + H.m[8];
		const double invW = (std::fabs(w) > 1e-12) ? (1.0 / w) : 1.0;
		dx = (H.m[0] * x + H.m[1] * y + H.m[2]) * invW - x;
		dy = (H.m[3] * x + H.m[4] * y + H.m[5]) * invW - y;
	}

	inline void DispersiveWaveFlowPx(double xPx, double yPx, double cx, double horizonY, double fPx,
		double camHeightM, double tSec, double dtSec, double swellBiasMps, double& uWavePx, double& vWavePx)
	{
		uWavePx = 0.0; vWavePx = 0.0;
		const double dy = yPx - horizonY;
		if (dy <= 4.0) return;
		const double Z = (fPx * camHeightM) / dy;
		const double X = ((xPx - cx) * Z) / fPx;
		constexpr double g = 9.81, sigRho = 7.28e-5;
		double dXdT = swellBiasMps, dZdT = 0.25 * swellBiasMps;
		for (int m = 0; m < 12; ++m)
		{
			const double kMag = 0.35 * std::pow(1.38, static_cast<double>(m));
			const double dir = -0.70 + 0.12 * static_cast<double>(m);
			const double kx = kMag * std::cos(dir), kz = kMag * std::sin(dir);
			const double omega = std::sqrt(g * kMag + sigRho * kMag * kMag * kMag);
			const double ampM = 0.055 / (1.0 + 0.32 * m);
			const double vOrb = ampM * omega * std::cos(kx * X + kz * Z - omega * tSec + 1.7 * m);
			dXdT += vOrb * (kx / kMag);
			dZdT += vOrb * (kz / kMag);
		}
		uWavePx = dtSec * (fPx / Z) * (dXdT - ((xPx - cx) / fPx) * dZdT);
		vWavePx = dtSec * (-dy / Z) * dZdT;
	}
	// Picture-centred helper matching CameraModel::BlockCentre / ComposeRotation3D conventions:
	// `x`, `y` are picture-centred source px (origin at `picture.CentreX(), picture.CentreY()`).
	inline void MarineHorizonFlowCenteredPx(double x, double y, const CameraModel::Rect& picture,
		double wx, double wy, double wz, double horizonTopLeftYPx, double fPx,
		double camHeightM, double tSec, double dtSec, double swellBiasMps,
		double& outDx, double& outDy, double* cameraOnlyDx = nullptr, double* cameraOnlyDy = nullptr)
	{
		const Mat3 H = PureRotationHomography(wx, wy, wz, fPx, 0.0, 0.0);
		double camDx = 0.0, camDy = 0.0;
		ApplyHomographyDelta(H, x, y, camDx, camDy);
		if (cameraOnlyDx != nullptr) *cameraOnlyDx = camDx;
		if (cameraOnlyDy != nullptr) *cameraOnlyDy = camDy;
		double waveDx = 0.0, waveDy = 0.0;
		DispersiveWaveFlowPx(x + picture.CentreX(), y + picture.CentreY(), picture.CentreX(),
			horizonTopLeftYPx, fPx, camHeightM, tSec, dtSec, swellBiasMps, waveDx, waveDy);
		outDx = camDx + waveDx;
		outDy = camDy + waveDy;
	}
} // namespace BoatPhysics
} // namespace VideoProcessorTest
