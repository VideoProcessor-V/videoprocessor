// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.chroma_upscale (slot 120): STEADY chroma upsampler (CPU reference model).
// Spec: ENLARGE-02 section 7 (reference: ref_enlarge2.py::STEADY, vectors: enlarge2_vectors.npz),
//       ENLARGE-01 section 6 (siting, borders, BTB/WTW, 4:2:2).
//       STEADY-T (section 9) is intentionally NOT built.
//
// All internal math runs on the 10-bit limited-range code scale (8-bit * 4, 10-bit * 1, 12-bit / 4).
// SDR and PQ use identical constants. No grain split or shared grain product is required.
// Active picture only (edge-repeat at the active-picture border; bars never bleed in).
// No legal-range clipping: BTB and WTW codes are preserved intact.
#pragma once

#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/temporal_detail/TemporalDetail.h>

#include <cmath>
#include <string>

namespace SteadyChroma
{
	using Plane = GrainSplit::Plane;
	using ActiveRect = TemporalDetail::ActiveRect;

	namespace Spec
	{
		// Exact frozen constants from ENLARGE-02 section 7 / ref_enlarge2.py.
		constexpr int kTile = 8;
		constexpr double kPower = 1.5;
		constexpr double kEps = 4.0;
		constexpr double kPull = 64.0;
		constexpr double kReg = 1.0;
		constexpr double kSoft = 0.3;
		constexpr double kRoom = 0.25;
		constexpr double kFloor = 1.0;
		constexpr int kK4Radius = 4;
		constexpr double kK4Beta = 5.0;
		constexpr double kMidCode10 = 512.0;

		// Separable binomial blur kernels: B3 = [1,2,1]/4, B5 = [1,4,6,4,1]/16, B7 = conv(B5, B3).
		constexpr double kB3[3] = { 0.25, 0.5, 0.25 };
		constexpr double kB5[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
		constexpr double kB7[7] = { 1.0 / 64.0, 6.0 / 64.0, 15.0 / 64.0, 20.0 / 64.0, 15.0 / 64.0, 6.0 / 64.0, 1.0 / 64.0 };

		// Horizontal K4 intermediate packing range for 16-bit UNORM storage on 10-bit code scale [0, 1024).
		// Derived from the exact K4 Lebesgue bounds for inputs in [0, 1]:
		//   min sum(neg weights) = -0.327832 -> -335.70 codes on 1024
		//   max sum(pos weights) = +1.327832 -> +1359.70 codes on 1024
		// Rounded outward to clean dyadic bounds [-3/8, 11/8] * 1024 = [-384, 1408] (span 1792 = 7/4 * 1024),
		// giving 1792 / 65535 = 0.02734 code/LSB with zero clipping for all inputs in [0, 1023].
		constexpr double kHorizLo10 = -384.0;
		constexpr double kHorizHi10 = 1408.0;
		constexpr double kHorizSpan10 = kHorizHi10 - kHorizLo10;
	}

	// Test / negative-control overrides (all default to the frozen spec values).
	struct DebugOverrides
	{
		bool forceMZero = false;
		bool forceMOne = false;
		double pull = Spec::kPull;
                bool isInterlaced = false;
	};

	struct Result
	{
		Plane cb, cr;        // full luma size, in the caller's code units (same depth as inputs)
		std::string status;  // "ok", "4:4:4: nothing to upsample", or the failure reason
	};

        // True when `colorDepth` is a supported signal bit depth in [1, 16].
        inline bool IsValidColorDepth(int colorDepth)
        {
                return colorDepth >= 1 && colorDepth <= 16;
        }

	// Scale factor converting a signal code at `colorDepth` to the 10-bit internal scale (8 -> 4.0, 10 -> 1.0, 12 -> 0.25).
	inline double DepthTo10BitScale(int colorDepth)
	{
                const int safeBits = IsValidColorDepth(colorDepth) ? colorDepth : 10;
		return std::ldexp(1.0, 10 - safeBits);
	}

	// Modified Bessel function of the first kind I0(x), exact to full double precision for |x| <= 5.
	double BesselI0(double x);

	// Frozen STEADY filter kernels (ref_enlarge2.py).
	double KernelK4(double d);
	double KernelHerm(double d);
	double KernelCub(double d);
	double KernelLin(double d);

	// Subsampling vertical factor rule matching ref_enlarge2.py: fy = (H > 1.5 * h) ? 2 : 1.
	inline int VerticalFactor(int lumaH, int chromaH)
	{
		return (static_cast<double>(lumaH) > 1.5 * static_cast<double>(chromaH)) ? 2 : 1;
	}

	// Exact STEADY upsample (ENLARGE-02 section 7) on CPU.
	// `Y` is W x H, `Cb`/`Cr` are cw x ch in codes at `colorDepth` (default 10).
	// `shiftX`/`shiftY` follow libplacebo's pl_plane convention (shift = s - 0.5):
	//   left:     (-0.5,  0.0) -> s = (0.0, 0.5)
	//   centred:  ( 0.0,  0.0) -> s = (0.5, 0.5)
	//   top-left: (-0.5, -0.5) -> s = (0.0, 0.0)
	//   4:2:2:    (sx-0.5, *)  -> s = (sx,  0.0)
	// Active picture only: taps inside `activeRect` clamp strictly to the active picture; bar pixels clamp strictly
	// to their own bar side using K4 (flat bars stay exact, active picture never bleeds into bars or vice versa).
	Result Upsample(
		const Plane& Y,
		const Plane& Cb,
		const Plane& Cr,
		double shiftX,
		double shiftY,
		const ActiveRect& activeRect = ActiveRect{},
		int colorDepth = 10,
		const DebugOverrides& overrides = DebugOverrides{});
}
