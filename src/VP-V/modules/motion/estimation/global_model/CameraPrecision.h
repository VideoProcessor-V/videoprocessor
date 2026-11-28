// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The camera's vector precision (source px): THE one computation (shared unit U28 camera_pair_precision, camera fix round 3).
// precisionPx when given, else a quarter pixel per 16-px block. An NVOF field rounds each vector to a quantum q; its error is
// uniform over one quantum, sigma q / sqrt(12) (Camfix R2F), and the pair never assumes less. The fitter may raise it further for
// the winner (Fitter::Run, R2). Included by the camera's own translation units only (the fitter, the GPU label constants, the
// detectors, the measurement plan and the search hints), never through a header a Bill translation unit compiles.
#pragma once

#include <algorithm>
#include <cmath>

#include "GlobalModelFit.h"

namespace CameraModel
{
	inline double NominalPrecisionPx(double precisionPx, double blockSize) { return precisionPx > 0 ? precisionPx : 0.25 * blockSize / 16.0; }
	inline double QuantumSigma(double quantumPx) { return quantumPx / std::sqrt(12.0); }
	inline double PairPrecision(const PairInput& in)
	{
		const double base = NominalPrecisionPx(in.precisionPx, in.blockSize);
		return in.quantumPx > 0 ? (std::max)(base, QuantumSigma(in.quantumPx)) : base;
	}
}
