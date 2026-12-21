// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Pure C++14 quantitative signal, pixel, telemetry, and seeded-chaos scenario helpers for the
// Exhaustive Virtual HDMI Soak Suite (Phases 7-13).
//
// Design invariants:
//   - Strictly pure C++14: ZERO DXGI/D3D11/Windows/libplacebo headers so every evaluator,
//     synthetic pattern generator, and Phase 13 PRNG scenario planner is directly unit-tested
//     on CPU in VirtualHdmiSoakInvariantMathTests.cpp.
//   - Rule 1 (SUBAGENT-RULES.md): every threshold carries its inline physical, quantization,
//     or contract derivation. Zero invented magic constants.

#include <VP-V/core/PipelineSlots.h>
#include <VP-V/modules/colour/appearance/Cam16.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace SoakInvariants
{
	// -------------------------------------------------------------------------
	// Core image & geometry containers (10-bit RGB captured output, [0..1023])
	// -------------------------------------------------------------------------
	struct RectInt
	{
		int x0 = 0;
		int y0 = 0;
		int x1 = 0;
		int y1 = 0;

		int Width() const { return x1 > x0 ? (x1 - x0) : 0; }
		int Height() const { return y1 > y0 ? (y1 - y0) : 0; }
		bool Empty() const { return x1 <= x0 || y1 <= y0; }
	};

	struct CapturedImage10
	{
		int width = 0;
		int height = 0;
		// Interleaved RGB 10-bit codes [0..1023], size == width * height * 3.
		std::vector<uint16_t> rgb;

		bool Valid() const
		{
			return width > 0 && height > 0 &&
				rgb.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 3u;
		}

		uint16_t At(int x, int y, int c) const
		{
			const int cx = (std::max)(0, (std::min)(width - 1, x));
			const int cy = (std::max)(0, (std::min)(height - 1, y));
			return rgb[(static_cast<size_t>(cy) * static_cast<size_t>(width) + static_cast<size_t>(cx)) * 3u + static_cast<size_t>(c)];
		}

		void Set(int x, int y, uint16_t r, uint16_t g, uint16_t b)
		{
			if (x < 0 || x >= width || y < 0 || y >= height)
				return;
			const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 3u;
			rgb[idx + 0] = r;
			rgb[idx + 1] = g;
			rgb[idx + 2] = b;
		}
	};

	// -------------------------------------------------------------------------
	// Exact Color Space & Electro-Optical Transfer Physics (Rule 1)
	// -------------------------------------------------------------------------
	// ITU-R BT.709-6 Table 4 and ITU-R BT.2020-2 Table 4 luma weights.
	constexpr double kBt709Kr = 0.2126;
	constexpr double kBt709Kb = 0.0722;
	constexpr double kBt709Kg = 1.0 - kBt709Kr - kBt709Kb;   // 0.7152

	constexpr double kBt2020Kr = 0.2627;
	constexpr double kBt2020Kb = 0.0593;
	constexpr double kBt2020Kg = 1.0 - kBt2020Kr - kBt2020Kb; // 0.6780

	// 10-bit narrow (limited) studio-range quantization constants (ITU-R BT.2020 Table 5):
	//   Y  in [64..940]  (span = 876 = 219 * 4)
	//   Cb/Cr in [64..960] centered at 512 (half-span = 448 = 112 * 4)
	constexpr double kLimitedBlack10 = 64.0;
	constexpr double kLimitedWhite10 = 940.0;
	constexpr double kLimitedLumaSpan10 = 876.0;
	constexpr double kLimitedChromaCenter10 = 512.0;
	constexpr double kLimitedChromaHalfSpan10 = 448.0;
	constexpr double kFullScale10 = 1023.0;

	inline double ClampDouble(double v, double lo, double hi)
	{
		return v < lo ? lo : (v > hi ? hi : v);
	}

	inline uint16_t ClampCode10(double v)
	{
		const long long r = static_cast<long long>(std::llround(v));
		if (r <= 0) return 0u;
		if (r >= 1023) return 1023u;
		return static_cast<uint16_t>(r);
	}

	// Converts full-range 10-bit RGB [0..1023] to continuous 10-bit full-scale Y', Cb', Cr'
	// (Y' in [0..1023], Cb'/Cr' in [0..1023] centered at 512) using exact BT.709 or BT.2020 matrix.
	inline void Rgb10ToYCbCr10(double r10, double g10, double b10, bool bt2020,
		double& outY, double& outCb, double& outCr)
	{
		const double kr = bt2020 ? kBt2020Kr : kBt709Kr;
		const double kb = bt2020 ? kBt2020Kb : kBt709Kb;
		const double kg = bt2020 ? kBt2020Kg : kBt709Kg;
		const double r = r10 / kFullScale10;
		const double g = g10 / kFullScale10;
		const double b = b10 / kFullScale10;
		const double y = kr * r + kg * g + kb * b;
		const double cb = (b - y) / (2.0 * (1.0 - kb));
		const double cr = (r - y) / (2.0 * (1.0 - kr));
		outY = y * kFullScale10;
		outCb = 512.0 + cb * kFullScale10;
		outCr = 512.0 + cr * kFullScale10;
	}

	// Converts 10-bit YCbCr (limited 64..940 / 64..960 or full 0..1023) to full-range 10-bit RGB [0..1023].
	inline void YCbCr10ToRgb10(double y10, double cb10, double cr10, bool bt2020, bool limitedRange,
		double& outR, double& outG, double& outB)
	{
		const double kr = bt2020 ? kBt2020Kr : kBt709Kr;
		const double kb = bt2020 ? kBt2020Kb : kBt709Kb;
		const double kg = bt2020 ? kBt2020Kg : kBt709Kg;
		const double y = limitedRange ? (y10 - kLimitedBlack10) / kLimitedLumaSpan10 : (y10 / kFullScale10);
		const double cb = limitedRange ? (cb10 - kLimitedChromaCenter10) / (2.0 * kLimitedChromaHalfSpan10)
			: ((cb10 - 512.0) / kFullScale10);
		const double cr = limitedRange ? (cr10 - kLimitedChromaCenter10) / (2.0 * kLimitedChromaHalfSpan10)
			: ((cr10 - 512.0) / kFullScale10);
		const double r = y + 2.0 * (1.0 - kr) * cr;
		const double b = y + 2.0 * (1.0 - kb) * cb;
		const double g = (y - kr * r - kb * b) / kg;
		outR = ClampDouble(r, 0.0, 1.0) * kFullScale10;
		outG = ClampDouble(g, 0.0, 1.0) * kFullScale10;
		outB = ClampDouble(b, 0.0, 1.0) * kFullScale10;
	}

	// Converts normalized [0..1] RGB to limited-range 10-bit YCbCr codes (Y in [64..940], Cb/Cr in [64..960]).
	inline void RgbNormToLimitedYCbCr10(double r, double g, double b, bool bt2020,
		uint16_t& outY, uint16_t& outCb, uint16_t& outCr)
	{
		const double kr = bt2020 ? kBt2020Kr : kBt709Kr;
		const double kb = bt2020 ? kBt2020Kb : kBt709Kb;
		const double kg = bt2020 ? kBt2020Kg : kBt709Kg;
		const double y = kr * r + kg * g + kb * b;
		const double cb = (b - y) / (2.0 * (1.0 - kb));
		const double cr = (r - y) / (2.0 * (1.0 - kr));
		outY = ClampCode10(kLimitedBlack10 + y * kLimitedLumaSpan10);
		outCb = ClampCode10(kLimitedChromaCenter10 + cb * (2.0 * kLimitedChromaHalfSpan10));
		outCr = ClampCode10(kLimitedChromaCenter10 + cr * (2.0 * kLimitedChromaHalfSpan10));
	}

	// SMPTE ST 2084:2014 exact PQ EOTF constants.
	constexpr double kPqM1 = 2610.0 / 16384.0;
	constexpr double kPqM2 = (2523.0 / 4096.0) * 128.0;
	constexpr double kPqC1 = 3424.0 / 4096.0;
	constexpr double kPqC2 = (2413.0 / 4096.0) * 32.0;
	constexpr double kPqC3 = (2392.0 / 4096.0) * 32.0;
	constexpr double kPqPeakNits = 10000.0;

	inline double Pq10BitToNits(double code10)
	{
		const double e = ClampDouble(code10 / kFullScale10, 0.0, 1.0);
		const double ep = std::pow(e, 1.0 / kPqM2);
		const double num = (std::max)(0.0, ep - kPqC1);
		const double den = (std::max)(1e-12, kPqC2 - kPqC3 * ep);
		return std::pow(num / den, 1.0 / kPqM1) * kPqPeakNits;
	}

	inline double NitsToPq10Bit(double nits)
	{
		const double y = ClampDouble(nits / kPqPeakNits, 0.0, 1.0);
		const double ym = std::pow(y, kPqM1);
		const double e = std::pow((kPqC1 + kPqC2 * ym) / (1.0 + kPqC3 * ym), kPqM2);
		return e * kFullScale10;
	}

	inline double Gamma10BitToLinear(double code10, double gamma = 2.4)
	{
		const double e = ClampDouble(code10 / kFullScale10, 0.0, 1.0);
		return std::pow(e, gamma);
	}

	// -------------------------------------------------------------------------
	// Layout Helpers (P010, P210, R12L) — pure byte buffers matching VideoProcessor-Lib
	// -------------------------------------------------------------------------
	inline size_t P010FrameBytes(int width, int height)
	{
		const size_t yPlane = static_cast<size_t>(width) * static_cast<size_t>(height) * 2u;
		return yPlane + yPlane / 2u;
	}

	inline size_t P210FrameBytes(int width, int height)
	{
		const size_t yPlane = static_cast<size_t>(width) * static_cast<size_t>(height) * 2u;
		return yPlane * 2u;
	}

	inline size_t R12LRowBytes(int width)
	{
		return static_cast<size_t>(((width + 7) / 8) * 36);
	}

	inline uint16_t EncodeP010Code(int code10)
	{
		const int c = (std::max)(0, (std::min)(1023, code10));
		return static_cast<uint16_t>(c << 6);
	}

	inline void SetP010Y(std::vector<uint8_t>& buf, int width, int x, int y, int code10)
	{
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(buf.data());
		yPlane[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = EncodeP010Code(code10);
	}

	inline void SetP010Uv(std::vector<uint8_t>& buf, int width, int height, int cx, int cy, int cb10, int cr10)
	{
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(buf.data() + static_cast<size_t>(width) * static_cast<size_t>(height) * 2u);
		const size_t idx = (static_cast<size_t>(cy) * static_cast<size_t>(width / 2) + static_cast<size_t>(cx)) * 2u;
		uvPlane[idx + 0] = EncodeP010Code(cb10);
		uvPlane[idx + 1] = EncodeP010Code(cr10);
	}

	inline void SetP210Y(std::vector<uint8_t>& buf, int width, int x, int y, int code10)
	{
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(buf.data());
		yPlane[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = EncodeP010Code(code10);
	}

	inline void SetP210Uv(std::vector<uint8_t>& buf, int width, int height, int cx, int y, int cb10, int cr10)
	{
		uint16_t* uvPlane = reinterpret_cast<uint16_t*>(buf.data() + static_cast<size_t>(width) * static_cast<size_t>(height) * 2u);
		const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(width / 2) + static_cast<size_t>(cx)) * 2u;
		uvPlane[idx + 0] = EncodeP010Code(cb10);
		uvPlane[idx + 1] = EncodeP010Code(cr10);
	}

	// -------------------------------------------------------------------------
	// Deterministic Synthetic Pattern Generators (Rule 3)
	// -------------------------------------------------------------------------
	// Box-Muller normal sample from std::mt19937_64 for deterministic synthetic film grain.
	inline double NextGaussian(std::mt19937_64& rng)
	{
		const double u1 = (std::max)(1e-12, (static_cast<double>(rng() >> 11) + 0.5) * (1.0 / 9007199254740992.0));
		const double u2 = (static_cast<double>(rng() >> 11)) * (1.0 / 9007199254740992.0);
		return std::sqrt(-2.0 * std::log(u1)) * std::cos(6.2831853071795864769 * u2);
	}

	// Phase 7 calibrated synthetic probe: textured + grainy neutral-chroma active field
	// (sigmaY, sigmaC around Cb=Cr=512) with an optional dark border band (Y = darkEdgeY, e.g. 76,
	// 12 codes above limited black Y=64) to trigger VpDebander edge bleed if unmasked.
	inline std::vector<uint8_t> BuildGrainAndEdgeFrameP010(int width, int height, uint64_t seed,
		double sigmaY = 3.0, double sigmaC = 2.5, int baseY = 380, int darkEdgeY = 76)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		std::mt19937_64 rng(seed);
		for (int y = 0; y < height; ++y)
		{
			const bool inDarkBand = (darkEdgeY > 0) &&
				((y >= 140 && y < 220) || (y >= height - 220 && y < height - 140));
			const int targetY = inDarkBand ? darkEdgeY : baseY;
			for (int x = 0; x < width; ++x)
			{
				const double subtleTexture = (inDarkBand || sigmaY <= 0.0) ? 0.0 : (18.0 * std::sin(static_cast<double>(x) * 0.03) * std::cos(static_cast<double>(y) * 0.025));
				const double noiseY = inDarkBand ? 0.0 : (NextGaussian(rng) * sigmaY);
				SetP010Y(buf, width, x, y, static_cast<int>(std::llround(static_cast<double>(targetY) + subtleTexture + noiseY)));
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			const int py = cy * 2;
			const bool inDarkBand = (darkEdgeY > 0) &&
				((py >= 140 && py < 220) || (py >= height - 220 && py < height - 140));
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const double nCb = inDarkBand ? 0.0 : (NextGaussian(rng) * sigmaC);
				const double nCr = inDarkBand ? 0.0 : (NextGaussian(rng) * sigmaC);
				SetP010Uv(buf, width, height, cx, cy,
					static_cast<int>(std::llround(512.0 + nCb)),
					static_cast<int>(std::llround(512.0 + nCr)));
			}
		}
		return buf;
	}

	inline std::vector<uint8_t> BuildGrainAndEdgeFrameP210(int width, int height, uint64_t seed,
		double sigmaY = 3.0, double sigmaC = 2.5, int baseY = 380, int darkEdgeY = 76)
	{
		std::vector<uint8_t> buf(P210FrameBytes(width, height), 0);
		std::mt19937_64 rng(seed);
		for (int y = 0; y < height; ++y)
		{
			const bool inDarkBand = (darkEdgeY > 0) &&
				((y >= 140 && y < 220) || (y >= height - 220 && y < height - 140));
			const int targetY = inDarkBand ? darkEdgeY : baseY;
			for (int x = 0; x < width; ++x)
			{
				const double subtleTexture = (inDarkBand || sigmaY <= 0.0) ? 0.0 : (18.0 * std::sin(static_cast<double>(x) * 0.03) * std::cos(static_cast<double>(y) * 0.025));
				const double noiseY = inDarkBand ? 0.0 : (NextGaussian(rng) * sigmaY);
				SetP210Y(buf, width, x, y, static_cast<int>(std::llround(static_cast<double>(targetY) + subtleTexture + noiseY)));
			}
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const double nCb = inDarkBand ? 0.0 : (NextGaussian(rng) * sigmaC);
				const double nCr = inDarkBand ? 0.0 : (NextGaussian(rng) * sigmaC);
				SetP210Uv(buf, width, height, cx, y,
					static_cast<int>(std::llround(512.0 + nCb)),
					static_cast<int>(std::llround(512.0 + nCr)));
			}
		}
		return buf;
	}

	// Overwrites y < barTop or y >= height - barBottom with exact limited black (Y=64, Cb=Cr=512),
	// leaving the interior active picture pixels 100% bit-identical to the bar-free reference (MUST-7).
	inline void ApplyLetterboxP010(std::vector<uint8_t>& p010, int width, int height,
		int barTop, int barBottom, int barY = 64, int barUv = 512)
	{
		for (int y = 0; y < height; ++y)
		{
			if (y < barTop || y >= height - barBottom)
			{
				for (int x = 0; x < width; ++x)
					SetP010Y(p010, width, x, y, barY);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			const int py = cy * 2;
			if (py < barTop || py >= height - barBottom)
			{
				for (int cx = 0; cx < width / 2; ++cx)
					SetP010Uv(p010, width, height, cx, cy, barUv, barUv);
			}
		}
	}

	// Overwrites x < barLeft or x >= width - barRight with exact limited black (Y=64, Cb=Cr=512).
	inline void ApplyPillarboxP010(std::vector<uint8_t>& p010, int width, int height,
		int barLeft, int barRight, int barY = 64, int barUv = 512)
	{
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				if (x < barLeft || x >= width - barRight)
					SetP010Y(p010, width, x, y, barY);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const int px = cx * 2;
				if (px < barLeft || px >= width - barRight)
					SetP010Uv(p010, width, height, cx, cy, barUv, barUv);
			}
		}
	}

	// Phase 7d/7e asymmetric LedMeasurementHook probe: fills container with dark base (Y=96),
	// then inside [cropX0, cropY0, cropX0 + cropW, cropY0 + cropH] places a clean specular highlight
	// (Y=880 flat) in the top-left sub-region and a high-luma grainy patch (Y=880 +- 24) in the
	// bottom-right sub-region.
	inline std::vector<uint8_t> BuildAsymmetricHighlightGrainP010(int width, int height, uint64_t seed,
		int cropX0, int cropY0, int cropW, int cropH)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		std::mt19937_64 rng(seed);
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				int yCode = 64;
				if (x >= cropX0 && x < cropX0 + cropW && y >= cropY0 && y < cropY0 + cropH)
				{
					const int lx = x - cropX0;
					const int ly = y - cropY0;
					yCode = 112;
					// Top-left clean specular highlight (small area so APL stays low -> LED gain > 1.30)
					if (lx >= (cropW / 16) && lx < (cropW * 5 / 16) &&
						ly >= (cropH / 12) && ly < (cropH * 4 / 12))
					{
						yCode = 880;
					}
					// Bottom-right high-luma grainy patch (Y = 880 +- 24)
					else if (lx >= (cropW * 10 / 16) && lx < (cropW * 15 / 16) &&
						ly >= (cropH * 7 / 12) && ly < (cropH * 11 / 12))
					{
						yCode = static_cast<int>(std::llround(880.0 + NextGaussian(rng) * 24.0));
					}
				}
				SetP010Y(buf, width, x, y, yCode);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// Phase 7e-AsymTrim (HIGH-4): 10-bit 4:2:2 P210 asymmetric highlight+grain probe for testing
	// vertical crop-pitch invariance ([0, 0, 1920, 1000] asymmetric 80-px bottom trim).
	inline std::vector<uint8_t> BuildAsymmetricHighlightGrainP210(int width, int height, uint64_t seed,
		int cropX0, int cropY0, int cropW, int cropH)
	{
		std::vector<uint8_t> buf(P210FrameBytes(width, height), 0);
		std::mt19937_64 rng(seed);
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				int yCode = 64;
				if (x >= cropX0 && x < cropX0 + cropW && y >= cropY0 && y < cropY0 + cropH)
				{
					const int lx = x - cropX0;
					const int ly = y - cropY0;
					yCode = 112;
					if (lx >= (cropW / 16) && lx < (cropW * 5 / 16) &&
						ly >= (cropH / 12) && ly < (cropH * 4 / 12))
					{
						yCode = 880;
					}
					else if (lx >= (cropW * 10 / 16) && lx < (cropW * 15 / 16) &&
						ly >= (cropH * 7 / 12) && ly < (cropH * 11 / 12))
					{
						yCode = static_cast<int>(std::llround(880.0 + NextGaussian(rng) * 24.0));
					}
				}
				SetP210Y(buf, width, x, y, yCode);
			}
			for (int cx = 0; cx < width / 2; ++cx)
				SetP210Uv(buf, width, height, cx, y, 512, 512);
		}
		return buf;
	}

	// Phase 7.2 (HIGH-3): dedicated uniform dark active picture (Y=darkY, default 76 = 12 codes above limited black 64)
	// across the full container so applying letterbox/pillarbox bars leaves the ENTIRE active height uniform
	// (zero overlap between outer 64-px strip [140, 204) and true interior [300, 780)).
	inline std::vector<uint8_t> BuildDarkBorderBleedProbeP010(int width, int height, int darkY = 76)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		for (int y = 0; y < height; ++y)
			for (int x = 0; x < width; ++x)
				SetP010Y(buf, width, x, y, darkY);
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// Phase 13 (HIGH-2): scales limited-range P010 luma toward black (Y=64) for genuine mid-run fade ramps.
	inline void ApplyFadeScaleP010(std::vector<uint8_t>& p010, int width, int height, double gain)
	{
		const double g = ClampDouble(gain, 0.0, 1.0);
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(p010.data());
		const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
		for (size_t i = 0; i < n; ++i)
		{
			const double c = static_cast<double>(yPlane[i] >> 6);
			const double faded = kLimitedBlack10 + (c - kLimitedBlack10) * g;
			yPlane[i] = EncodeP010Code(static_cast<int>(std::llround(faded)));
		}
	}

	// Phase 13 (H6): P210 limited-range fade & letterbox helpers so mid-run events cover P210 as well as P010.
	inline void ApplyFadeScaleP210(std::vector<uint8_t>& p210, int width, int height, double gain)
	{
		const double g = ClampDouble(gain, 0.0, 1.0);
		uint16_t* yPlane = reinterpret_cast<uint16_t*>(p210.data());
		const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
		for (size_t i = 0; i < n; ++i)
		{
			const double c = static_cast<double>(yPlane[i] >> 6);
			const double faded = kLimitedBlack10 + (c - kLimitedBlack10) * g;
			yPlane[i] = EncodeP010Code(static_cast<int>(std::llround(faded)));
		}
	}

	inline void ApplyLetterboxP210(std::vector<uint8_t>& p210, int width, int height,
		int barTop, int barBottom, int barY = 64, int barUv = 512)
	{
		for (int y = 0; y < height; ++y)
		{
			if (y < barTop || y >= height - barBottom)
			{
				for (int x = 0; x < width; ++x)
					SetP210Y(p210, width, x, y, barY);
				for (int cx = 0; cx < width / 2; ++cx)
					SetP210Uv(p210, width, height, cx, y, barUv, barUv);
			}
		}
	}

	// Phase 13 (H6): Plan-independent embedded 18-patch verification strip placed strictly inside
	// the central active interior (x in [W/4, W/4 + 18*patchW), y in [H/4, H/4 + patchH)) so
	// 2.39:1 letterbox and 4:3 pillarbox bars (H/8, W/8) never overwrite it.
	// Patch 0 = BTB (32), Patches 1..16 = monotonic limited-range ramp [64..940], Patch 17 = WTW (1008).
	constexpr int kSoakStripPatches = 18;
	inline int SoakStripCodeForPatch(int patchIdx)
	{
		if (patchIdx <= 0)
			return 32; // BTB excursion (32 codes below limited black 64)
		if (patchIdx >= kSoakStripPatches - 1)
			return 1008; // WTW excursion (68 codes above limited white 940)
		// Patches 1..16 span exact limited range [64..940] in 15 equal intervals (~58.4 codes/step).
		return 64 + ((patchIdx - 1) * 876) / 15;
	}

	inline void EmbedSoakVerificationStripP010(std::vector<uint8_t>& p010, int width, int height)
	{
		const int patchW = (std::max)(16, (width / 64) & ~1);   // 30 px at 1080p, 60 px at 4K
		const int patchH = (std::max)(24, (height / 32) & ~1);  // 32 px at 1080p, 66 px at 4K
		const int xStart = (width / 4) & ~1;
		const int yStart = (height / 4) & ~1;
		if (xStart + kSoakStripPatches * patchW > width || yStart + patchH > height)
			return;
		for (int p = 0; p < kSoakStripPatches; ++p)
		{
			const int code = SoakStripCodeForPatch(p);
			const int px0 = xStart + p * patchW;
			for (int dy = 0; dy < patchH; ++dy)
			{
				for (int dx = 0; dx < patchW; ++dx)
					SetP010Y(p010, width, px0 + dx, yStart + dy, code);
			}
			for (int dy = 0; dy < patchH / 2; ++dy)
			{
				for (int dx = 0; dx < patchW / 2; ++dx)
					SetP010Uv(p010, width, height, (px0 / 2) + dx, (yStart / 2) + dy, 512, 512);
			}
		}
	}

	inline void EmbedSoakVerificationStripP210(std::vector<uint8_t>& p210, int width, int height)
	{
		const int patchW = (std::max)(16, (width / 64) & ~1);
		const int patchH = (std::max)(24, (height / 32) & ~1);
		const int xStart = (width / 4) & ~1;
		const int yStart = (height / 4) & ~1;
		if (xStart + kSoakStripPatches * patchW > width || yStart + patchH > height)
			return;
		for (int p = 0; p < kSoakStripPatches; ++p)
		{
			const int code = SoakStripCodeForPatch(p);
			const int px0 = xStart + p * patchW;
			for (int dy = 0; dy < patchH; ++dy)
			{
				for (int dx = 0; dx < patchW; ++dx)
					SetP210Y(p210, width, px0 + dx, yStart + dy, code);
				for (int dx = 0; dx < patchW / 2; ++dx)
					SetP210Uv(p210, width, height, (px0 / 2) + dx, yStart + dy, 512, 512);
			}
		}
	}

	// Phase 8a / Phase 11 (HIGH-1 & BLOCKER-2): deterministic non-identity 17x17x17 .cube 3D LUT text.
	// Applies a smooth, measurable chromatic/gamma shift (R^0.86, G^0.96, B^1.12) so calibration_lut_stage
	// auto <-> libplacebo relocation measurably alters output pixels when paired with dv_trims / appearance.
	inline std::string BuildSyntheticNonIdentityCubeLutText(int size = 17)
	{
		std::ostringstream oss;
		oss << "TITLE \"VP-V Soak Synthetic Non-Identity 3D LUT\"\n"
		    << "LUT_3D_SIZE " << size << "\n"
		    << "DOMAIN_MIN 0.0 0.0 0.0\n"
		    << "DOMAIN_MAX 1.0 1.0 1.0\n";
		oss << std::fixed << std::setprecision(6);
		const double denom = static_cast<double>((std::max)(1, size - 1));
		for (int b = 0; b < size; ++b)
		{
			const double bv = static_cast<double>(b) / denom;
			for (int g = 0; g < size; ++g)
			{
				const double gv = static_cast<double>(g) / denom;
				for (int r = 0; r < size; ++r)
				{
					const double rv = static_cast<double>(r) / denom;
					const double ro = ClampDouble(std::pow(rv, 0.86), 0.0, 1.0);
					const double go = ClampDouble(std::pow(gv, 0.96), 0.0, 1.0);
					const double bo = ClampDouble(std::pow(bv, 1.12), 0.0, 1.0);
					oss << ro << " " << go << " " << bo << "\n";
				}
			}
		}
		return oss.str();
	}

	// Phase 7 Assertion 6: centered bright boxW x boxH square inside 2.39:1 scope bars for FWHM aspect check.
	inline std::vector<uint8_t> BuildAnamorphicBoxP010(int width, int height, int boxW = 120, int boxH = 120,
		int barTop = 140, int barBottom = 140)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const int cx = width / 2;
		const int cy = height / 2;
		const int bx0 = cx - boxW / 2;
		const int bx1 = bx0 + boxW;
		const int by0 = cy - boxH / 2;
		const int by1 = by0 + boxH;
		for (int y = 0; y < height; ++y)
		{
			const bool bar = (y < barTop || y >= height - barBottom);
			for (int x = 0; x < width; ++x)
			{
				int yCode = bar ? 64 : 160;
				if (!bar && x >= bx0 && x < bx1 && y >= by0 && y < by1)
					yCode = 880;
				SetP010Y(buf, width, x, y, yCode);
			}
		}
		for (int chY = 0; chY < height / 2; ++chY)
			for (int chX = 0; chX < width / 2; ++chX)
				SetP010Uv(buf, width, height, chX, chY, 512, 512);
		return buf;
	}

	// Phase 8b (SHOULD-1): 2D 256x256 grid of 32x32 flat 8x8 tiles covering ALL 1,024 10-bit input codes
	// c in [0..1023] (BTB 0..63, in-range 64..940, WTW 941..1023), zero 1D horizontal scaler bleed!
	// Also places a sharp 0.85-adjacent-to-WTW(1.09) edge patch to the right of the grid (x in [originX+320..originX+448])
	// to exercise SDR tone shape.glsl recovery=2.0 positive-to-negative BTB inversion guard (Pod 2 MEDIUM-2).
	// channelMode: 0=neutral grey, 1=red, 2=green, 3=blue.
	inline std::vector<uint8_t> BuildExtendedRangeTileGrid256x256(int width, int height,
		int channelMode = 0, bool bt2020 = false, int originX = 64, int originY = 64)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		// Low-APL dark neutral background (Y=88) so LED compensation runs at gain > 1.0 when active.
		for (int y = 0; y < height; ++y)
			for (int x = 0; x < width; ++x)
				SetP010Y(buf, width, x, y, 88);
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);

		for (int c = 0; c < 1024; ++c)
		{
			const int tx = c % 32;
			const int ty = c / 32;
			const int x0 = originX + tx * 8;
			const int y0 = originY + ty * 8;
			uint16_t yCode = static_cast<uint16_t>(c);
			uint16_t cbCode = 512;
			uint16_t crCode = 512;
			if (channelMode != 0)
			{
				const double norm = (static_cast<double>(c) - kLimitedBlack10) / kLimitedLumaSpan10;
				const double r = (channelMode == 1) ? norm : 0.0;
				const double g = (channelMode == 2) ? norm : 0.0;
				const double b = (channelMode == 3) ? norm : 0.0;
				RgbNormToLimitedYCbCr10(r, g, b, bt2020, yCode, cbCode, crCode);
			}
			for (int dy = 0; dy < 8 && (y0 + dy) < height; ++dy)
			{
				for (int dx = 0; dx < 8 && (x0 + dx) < width; ++dx)
					SetP010Y(buf, width, x0 + dx, y0 + dy, yCode);
			}
			for (int dy = 0; dy < 4 && ((y0 / 2) + dy) < (height / 2); ++dy)
			{
				for (int dx = 0; dx < 4 && ((x0 / 2) + dx) < (width / 2); ++dx)
					SetP010Uv(buf, width, height, (x0 / 2) + dx, (y0 / 2) + dy, cbCode, crCode);
			}
		}

		// Sharp 0.85-adjacent-to-1.09 WTW step edge patch (Y=809 left half, Y=1020 right half)
		// for SDR tone shape recovery=2.0 BTB inversion probe.
		const int edgeX0 = originX + 320;
		const int edgeY0 = originY;
		if (edgeX0 + 128 <= width && edgeY0 + 128 <= height)
		{
			const int code085 = static_cast<int>(std::llround(kLimitedBlack10 + 0.85 * kLimitedLumaSpan10)); // 809
			const int codeWtw = 1020; // ~1.091 relative
			for (int dy = 0; dy < 128; ++dy)
			{
				for (int dx = 0; dx < 128; ++dx)
					SetP010Y(buf, width, edgeX0 + dx, edgeY0 + dy, dx < 64 ? code085 : codeWtw);
			}
		}
		return buf;
	}

	// Phase 8d (BLIND-SPOT-4): limited-range P010 shadow/highlight crush probe.
	// 16 columns of width 64 px each across [64, 68, 72, 80, 128, 256, 384, 512, 640, 768, 840, 880, 920, 932, 936, 940].
	inline const std::array<int, 16>& LimitedCrushProbeCodes()
	{
		static const std::array<int, 16> kCodes = { {
			64, 68, 72, 80, 128, 256, 384, 512, 640, 768, 840, 880, 920, 932, 936, 940
		} };
		return kCodes;
	}

	inline std::vector<uint8_t> BuildLimitedRangeCrushProbeP010(int width, int height)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const auto& codes = LimitedCrushProbeCodes();
		const int colW = (std::max)(16, width / static_cast<int>(codes.size()));
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				const size_t ci = (std::min)(codes.size() - 1u, static_cast<size_t>(x / colW));
				SetP010Y(buf, width, x, y, codes[ci]);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// Phase 8d (BLIND-SPOT-4): R12L 12-bit fine ramp stepping c12 = 0..508 in steps of 4 (= 1 10-bit LSB)
	// as flat 8x8 tiles on a 128-tile grid (16 cols x 8 rows) starting at (originX, originY).
	inline std::vector<uint8_t> BuildFineRampR12L(int width, int height, int originX = 64, int originY = 64)
	{
		const size_t rowBytes = R12LRowBytes(width);
		std::vector<uint8_t> buf(rowBytes * static_cast<size_t>(height), 0);
		// Build 12-bit RGB grid then pack 8 pixels -> 36 bytes (SMPTE 268M Method C4 little-endian).
		std::vector<uint16_t> rgb12(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 512u);
		for (int step = 0; step < 128; ++step)
		{
			const uint16_t c12 = static_cast<uint16_t>(step * 4);
			const int tx = step % 16;
			const int ty = step / 16;
			const int x0 = originX + tx * 8;
			const int y0 = originY + ty * 8;
			for (int dy = 0; dy < 8 && (y0 + dy) < height; ++dy)
			{
				for (int dx = 0; dx < 8 && (x0 + dx) < width; ++dx)
				{
					const size_t idx = (static_cast<size_t>(y0 + dy) * static_cast<size_t>(width) + static_cast<size_t>(x0 + dx)) * 3u;
					rgb12[idx + 0] = c12;
					rgb12[idx + 1] = c12;
					rgb12[idx + 2] = c12;
				}
			}
		}
		const int groups = width / 8;
		for (int y = 0; y < height; ++y)
		{
			uint8_t* dstRow = buf.data() + static_cast<size_t>(y) * rowBytes;
			const uint16_t* srcRow = rgb12.data() + static_cast<size_t>(y) * static_cast<size_t>(width) * 3u;
			for (int g = 0; g < groups; ++g)
			{
				uint8_t* d = dstRow + static_cast<size_t>(g) * 36u;
				for (int pair = 0; pair < 12; ++pair)
				{
					const uint16_t a = srcRow[g * 24 + pair * 2 + 0] & 0xFFFu;
					const uint16_t b = srcRow[g * 24 + pair * 2 + 1] & 0xFFFu;
					d[pair * 3 + 0] = static_cast<uint8_t>(a & 0xFFu);
					d[pair * 3 + 1] = static_cast<uint8_t>(((a >> 8) & 0x0Fu) | ((b & 0x0Fu) << 4));
					d[pair * 3 + 2] = static_cast<uint8_t>((b >> 4) & 0xFFu);
				}
			}
		}
		return buf;
	}

	// Phase 9 (MUST-1, BLIND-SPOT-2): 4:2:0 chroma siting + edge alignment + BT.709/BT.2020 matrix probe.
	enum class ChromaSitingKind
	{
		Left,    // MPEG-2 / BT.709 4:2:0: chroma sample at (0.0, +0.5) relative to top-left luma of 2x2 block
		TopLeft  // UHD / BT.2020 4:2:0: chroma sample co-sited at (0.0, 0.0) with top-left luma
	};

	// Analytic smooth step profile centered at edgePos (continuous luma coordinate):
	// transitions from lo to hi over width ~2.0 luma pixels so linear interpolation accurately reflects siting.
	inline double SmoothStepEdge(double pos, double edgePos, double lo, double hi)
	{
		const double t = ClampDouble((pos - (edgePos - 1.0)) / 2.0, 0.0, 1.0);
		return lo + (hi - lo) * t;
	}

	inline std::vector<uint8_t> BuildChromaEdgeProbeP010(int width, int height,
		ChromaSitingKind siting, bool bt2020)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const double vEdges[3] = {
			std::floor(width * 0.10) + 0.5,
			std::floor(width * 0.50) + 0.5,
			std::floor(width * 0.90) + 0.5
		};
		const double hEdgeCenter = std::floor(height * 0.50) + 0.5;
		const double hEdgeBottom = std::floor(height * 0.90) + 0.5;
		const double chromaOffsetY = (siting == ChromaSitingKind::Left) ? 0.5 : 0.0;

		auto evalAt = [&](double x, double y, double& outY, double& outCb, double& outCr) {
			// Default neutral grey -> saturated cyan/red step at vertical edges (upper half)
			// and horizontal edges (lower-center band) so each strip isolates a single 1D edge cleanly.
			if (y < height * 0.35)
			{
				// Three crisp vertical step edges at 0.10 W, 0.50 W, 0.90 W (alternating step directions)
				double t = 0.0;
				if (x < width * 0.30)
					t = SmoothStepEdge(x, vEdges[0], 0.0, 1.0);
				else if (x < width * 0.70)
					t = SmoothStepEdge(x, vEdges[1], 0.0, 1.0);
				else
					t = SmoothStepEdge(x, vEdges[2], 0.0, 1.0);
				// In-gamut chroma excursion (512 +/- 100 codes at Y=700; within 512 +/- 120) so BT.709/BT.2020
				// R, G, B stay strictly inside [0.05, 0.95] with zero channel clipping.
				outY = 300.0 + 400.0 * t;
				outCb = 512.0 + 100.0 * t;
				outCr = 512.0 - 100.0 * t;
			}
			else if (y < height * 0.70)
			{
				// Horizontal step edge at exact center (0.50 H) for siting measurement
				const double t = SmoothStepEdge(y, hEdgeCenter, 0.0, 1.0);
				outY = 300.0 + 400.0 * t;
				outCb = 512.0 + 100.0 * t;
				outCr = 512.0 - 100.0 * t;
			}
			else if (y < height * 0.82)
			{
				// Three saturated R/G/B reference patches for BT.709 vs BT.2020 matrix parity (BLIND-SPOT-2)
				uint16_t yC = 512, cbC = 512, crC = 512;
				if (x < width / 3)
					RgbNormToLimitedYCbCr10(0.85, 0.05, 0.05, bt2020, yC, cbC, crC);
				else if (x < (width * 2) / 3)
					RgbNormToLimitedYCbCr10(0.05, 0.85, 0.05, bt2020, yC, cbC, crC);
				else
					RgbNormToLimitedYCbCr10(0.05, 0.05, 0.85, bt2020, yC, cbC, crC);
				outY = static_cast<double>(yC);
				outCb = static_cast<double>(cbC);
				outCr = static_cast<double>(crC);
			}
			else
			{
				// Horizontal step edge at 0.90 H for vertical odd-scale alignment check
				const double t = SmoothStepEdge(y, hEdgeBottom, 0.0, 1.0);
				outY = 300.0 + 400.0 * t;
				outCb = 512.0 + 100.0 * t;
				outCr = 512.0 - 100.0 * t;
			}
		};

		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				double yv = 0.0, cbv = 512.0, crv = 512.0;
				evalAt(static_cast<double>(x), static_cast<double>(y), yv, cbv, crv);
				SetP010Y(buf, width, x, y, static_cast<int>(std::llround(yv)));
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			const double py = static_cast<double>(cy * 2) + chromaOffsetY;
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const double px = static_cast<double>(cx * 2);
				double yv = 0.0, cbv = 512.0, crv = 512.0;
				evalAt(px, py, yv, cbv, crv);
				SetP010Uv(buf, width, height, cx, cy,
					static_cast<int>(std::llround(cbv)),
					static_cast<int>(std::llround(crv)));
			}
		}
		return buf;
	}

	inline std::vector<uint8_t> BuildChromaEdgeProbeP210(int width, int height, bool bt2020)
	{
		std::vector<uint8_t> buf(P210FrameBytes(width, height), 0);
		const double vEdges[3] = {
			std::floor(width * 0.10) + 0.5,
			std::floor(width * 0.50) + 0.5,
			std::floor(width * 0.90) + 0.5
		};
		const double hEdgeCenter = std::floor(height * 0.50) + 0.5;
		const double hEdgeBottom = std::floor(height * 0.90) + 0.5;

		auto evalAt = [&](double x, double y, double& outY, double& outCb, double& outCr) {
			if (y < height * 0.35)
			{
				const double edge = (x < width * 0.30) ? vEdges[0] : (x < width * 0.70 ? vEdges[1] : vEdges[2]);
				const double t = SmoothStepEdge(x, edge, 0.0, 1.0);
				// In-gamut chroma excursion (512 +/- 100 codes at Y=700) matching BuildChromaEdgeProbeP010.
				outY = 300.0 + 400.0 * t;
				outCb = 512.0 + 100.0 * t;
				outCr = 512.0 - 100.0 * t;
			}
			else if (y < height * 0.70)
			{
				const double t = SmoothStepEdge(y, hEdgeCenter, 0.0, 1.0);
				outY = 300.0 + 400.0 * t;
				outCb = 512.0 + 100.0 * t;
				outCr = 512.0 - 100.0 * t;
			}
			else if (y < height * 0.82)
			{
				uint16_t yC = 512, cbC = 512, crC = 512;
				if (x < width / 3)
					RgbNormToLimitedYCbCr10(0.85, 0.05, 0.05, bt2020, yC, cbC, crC);
				else if (x < (width * 2) / 3)
					RgbNormToLimitedYCbCr10(0.05, 0.85, 0.05, bt2020, yC, cbC, crC);
				else
					RgbNormToLimitedYCbCr10(0.05, 0.05, 0.85, bt2020, yC, cbC, crC);
				outY = static_cast<double>(yC);
				outCb = static_cast<double>(cbC);
				outCr = static_cast<double>(crC);
			}
			else
			{
				const double t = SmoothStepEdge(y, hEdgeBottom, 0.0, 1.0);
				outY = 300.0 + 400.0 * t;
				outCb = 512.0 + 100.0 * t;
				outCr = 512.0 - 100.0 * t;
			}
		};

		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				double yv = 0.0, cbv = 512.0, crv = 512.0;
				evalAt(static_cast<double>(x), static_cast<double>(y), yv, cbv, crv);
				SetP210Y(buf, width, x, y, static_cast<int>(std::llround(yv)));
			}
			for (int cx = 0; cx < width / 2; ++cx)
			{
				double yv = 0.0, cbv = 512.0, crv = 512.0;
				evalAt(static_cast<double>(cx * 2), static_cast<double>(y), yv, cbv, crv);
				SetP210Uv(buf, width, height, cx, y,
					static_cast<int>(std::llround(cbv)),
					static_cast<int>(std::llround(crv)));
			}
		}
		return buf;
	}

	// Phase 9 Assertion 2: staircase banding gradient (width = 24 px, default 2-code 10-bit step; pass
	// stepCodes10 = 4 for an 8-bit-in-10-bit 4-code step) simultaneously on Y, Cb, Cr in upper half
	// + crisp 40-code sharp edge in lower half.
	inline std::vector<uint8_t> BuildStaircaseDebandProbeP010(int width, int height, int bandWidthPx = 24, int stepCodes10 = 2)
	{
		const int step = (stepCodes10 > 0) ? stepCodes10 : 2;
		// Keep Y in [240..492], Cb in [460..712], Cr in [564..312] (well inside 10-bit studio limited range [64..940]):
		const int maxSteps = (std::max)(1, 126 / step);
		const int periodSteps = maxSteps * 2;
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const int splitY = (height * 2) / 3;
		const int sharpX = width / 2;
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				int yCode = 300;
				if (y < splitY)
				{
					const int raw = x / bandWidthPx;
					const int cycle = raw % periodSteps;
					const int stepIdx = (cycle <= maxSteps) ? cycle : (periodSteps - cycle);
					yCode = 240 + stepIdx * step;
				}
				else
				{
					yCode = (x < sharpX) ? 300 : 340; // crisp 40-code edge
				}
				SetP010Y(buf, width, x, y, yCode);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
		{
			const int py = cy * 2;
			for (int cx = 0; cx < width / 2; ++cx)
			{
				const int px = cx * 2;
				int cb = 512, cr = 512;
				if (py < splitY)
				{
					const int raw = px / bandWidthPx;
					const int cycle = raw % periodSteps;
					const int stepIdx = (cycle <= maxSteps) ? cycle : (periodSteps - cycle);
					cb = 460 + stepIdx * step;
					cr = 564 - stepIdx * step;
				}
				SetP010Uv(buf, width, height, cx, cy, cb, cr);
			}
		}
		return buf;
	}

	// Phase 10d (MUST-5): 4K parabolic accelerating pan probe (legacy helper retained for CPU math check).
	inline double ParabolicPanEdgeX(int width, double t, double baseVelPx = 10.0, double accelPxPerFrame2 = 1.2)
	{
		const double x0 = static_cast<double>(width) * 0.20;
		const double span = static_cast<double>(width) * 0.60;
		const double raw = baseVelPx * t + 0.5 * accelPxPerFrame2 * t * t;
		return x0 + std::fmod(raw, span);
	}

	// Phase 10d (DELTA-BLOCKER-4): 4K non-zero-jerk sinusoidal pan probe.
	// Derivation (Rule 1): CameraSmoother::EvaluateLooInnovation measures the 2nd-difference
	//   I(k) = |d_k - 0.5 * (d_{k-1} + d_{k+1})|,  where d_k = x(k) - x(k - 1).
	// For a quadratic pan d_k is strictly linear so I(k) == 0 identically (never exercises Pod 1 HIGH-2!).
	// For sinusoidal x(t) = x0 + vBase * t + amp * sin(2*pi*t / periodFrames):
	//   max_k I(k) = 2 * amp * sin(pi / period) * (1 - cos(2*pi / period)).
	// At amp = 46.0 px, period = 16.0 frames: max_k I(k) = 1.366 px — strictly > 0.75 px (old 1080p-derived
	// false-spike floor) and strictly < 1.84 px (4K true noise floor 1.5 * sqrt(1.5)), with v_k in [6.0, 42.0] px/f.
	inline double SinusoidalPanEdgeX(double t, double x0 = 320.0, double vBase = 24.0,
		double amp = 46.0, double periodFrames = 16.0)
	{
		static constexpr double kTwoPi = 6.283185307179586476925;
		return x0 + vBase * t + amp * std::sin((kTwoPi * t) / periodFrames);
	}

	inline double SinusoidalPanDisplacementPx(int k, double x0 = 320.0, double vBase = 24.0,
		double amp = 46.0, double periodFrames = 16.0)
	{
		return SinusoidalPanEdgeX(static_cast<double>(k), x0, vBase, amp, periodFrames) -
			SinusoidalPanEdgeX(static_cast<double>(k - 1), x0, vBase, amp, periodFrames);
	}

	inline double SinusoidalPanLooInnovationPx(int k, double x0 = 320.0, double vBase = 24.0,
		double amp = 46.0, double periodFrames = 16.0)
	{
		const double dm1 = SinusoidalPanDisplacementPx(k - 1, x0, vBase, amp, periodFrames);
		const double d0 = SinusoidalPanDisplacementPx(k, x0, vBase, amp, periodFrames);
		const double dp1 = SinusoidalPanDisplacementPx(k + 1, x0, vBase, amp, periodFrames);
		return std::fabs(d0 - 0.5 * (dm1 + dp1));
	}

	inline std::vector<uint8_t> Build4kPanBarP010AtEdgeX(int width, int height, double edgeX)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const double barW = 160.0;
		// Keep sine background texture strictly outside the central clean measurement band
		// y in [860, 1300) so global NVOF locks onto rich upper/lower texture while the measured vertical
		// edge centroid at y in [900, 1260) has zero background sine bias.
		const int cleanBandY0 = (height * 860) / 2160;
		const int cleanBandY1 = (height * 1300) / 2160;
		for (int y = 0; y < height; ++y)
		{
			const bool inCleanBand = (y >= cleanBandY0 && y < cleanBandY1);
			const int bgBand = inCleanBand ? 220 : (220 + ((y / 32) % 4) * 16);
			for (int x = 0; x < width; ++x)
			{
				const double shifted = static_cast<double>(x) - edgeX;
				double yVal = inCleanBand ? static_cast<double>(bgBand)
					: (static_cast<double>(bgBand) + 32.0 * std::sin(shifted * 0.025));
				if (shifted >= -2.0 && shifted <= barW + 2.0)
				{
					const double lead = SmoothStepEdge(shifted, 0.0, 0.0, 1.0);
					const double trail = SmoothStepEdge(shifted, barW, 1.0, 0.0);
					const double barMask = (std::min)(lead, trail);
					yVal = yVal * (1.0 - barMask) + 840.0 * barMask;
				}
				SetP010Y(buf, width, x, y, static_cast<int>(std::llround(yVal)));
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	inline std::vector<uint8_t> Build4kSinusoidalPanP010(int width, int height, int frameIdx,
		double x0 = 320.0, double vBase = 24.0, double amp = 46.0, double periodFrames = 16.0)
	{
		return Build4kPanBarP010AtEdgeX(width, height,
			SinusoidalPanEdgeX(static_cast<double>(frameIdx), x0, vBase, amp, periodFrames));
	}

	inline std::vector<uint8_t> Build4kAcceleratingPanP010(int width, int height, int frameIdx,
		double baseVelPx = 10.0, double accelPxPerFrame2 = 1.2)
	{
		return Build4kPanBarP010AtEdgeX(width, height,
			ParabolicPanEdgeX(width, static_cast<double>(frameIdx), baseVelPx, accelPxPerFrame2));
	}

	// Phase 8b (DELTA-HIGH-3): 4:4:4 12-bit limited-range R12L probe exercising SDR tone shape.glsl:162's
	// max(0.0, ...) clamp on GPU. Inside [patchX0..patchX0+patchW) x [patchY0..patchY0+patchH), isolated 1x1
	// pure-magenta pixels (R=1.0, G=0.0, B=1.0 -> 12-bit limited codes 3760, 256, 3760) sit surrounded on all
	// 8 neighbors by WTW white (4095, 4095, 4095 -> 1.0956). At knee_start=0.50, recovery=2.0, output_gamma=2.4,
	// above.rb == 1 (recovery branch executes) while Y_c = 0.2848 << Y_blur = 1.0049, driving the unclamped
	// numerator negative (-0.0268 < 0) so only the shader's max(0.0, ...) guard prevents BTB/NaN inversion.
	inline std::vector<uint8_t> BuildSdrRecoveryBtbProbeR12L(int width, int height,
		int patchX0 = 320, int patchY0 = 240, int patchW = 256, int patchH = 256)
	{
		const size_t rowBytes = static_cast<size_t>((width * 36) / 8);
		std::vector<uint8_t> buf(rowBytes * static_cast<size_t>(height), 0);
		const int groups = width / 8;
		for (int y = 0; y < height; ++y)
		{
			uint8_t* dstRow = buf.data() + static_cast<size_t>(y) * rowBytes;
			for (int g = 0; g < groups; ++g)
			{
				uint16_t c[24];
				for (int p = 0; p < 8; ++p)
				{
					const int x = g * 8 + p;
					uint16_t r12 = 2008u, g12 = 2008u, b12 = 2008u;
					if (x >= patchX0 && x < patchX0 + patchW && y >= patchY0 && y < patchY0 + patchH)
					{
						const bool isMagentaDot = ((x - patchX0) % 4 == 2) && ((y - patchY0) % 4 == 2);
						if (isMagentaDot)
						{
							r12 = 3760u; g12 = 256u; b12 = 3760u; // exact legal (1.0, 0.0, 1.0)
						}
						else
						{
							r12 = 4095u; g12 = 4095u; b12 = 4095u; // WTW white (1.0956)
						}
					}
					c[p * 3 + 0] = r12;
					c[p * 3 + 1] = g12;
					c[p * 3 + 2] = b12;
				}
				uint8_t* d = dstRow + static_cast<size_t>(g) * 36u;
				for (int pair = 0; pair < 12; ++pair)
				{
					const uint16_t a = c[pair * 2 + 0];
					const uint16_t b = c[pair * 2 + 1];
					d[pair * 3 + 0] = static_cast<uint8_t>(a & 0xFFu);
					d[pair * 3 + 1] = static_cast<uint8_t>(((a >> 8) & 0x0Fu) | ((b & 0x0Fu) << 4));
					d[pair * 3 + 2] = static_cast<uint8_t>((b >> 4) & 0xFFu);
				}
			}
		}
		return buf;
	}

	// Phase 10e (BLIND-SPOT-1): cross-cut / post-seek Shot A (bright Y=900, high grain sigma=8, fast pan +20px/f)
	// vs Shot B (dark flat Y=80, Cb=Cr=512).
	inline std::vector<uint8_t> BuildCutPairShotAShotB(int width, int height, int frameIdx, bool isShotA, uint64_t seed)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		if (!isShotA)
		{
			for (int y = 0; y < height; ++y)
				for (int x = 0; x < width; ++x)
					SetP010Y(buf, width, x, y, 80);
			for (int cy = 0; cy < height / 2; ++cy)
				for (int cx = 0; cx < width / 2; ++cx)
					SetP010Uv(buf, width, height, cx, cy, 512, 512);
			return buf;
		}
		std::mt19937_64 rng(seed ^ (static_cast<uint64_t>(frameIdx) * 0x9E3779B97F4A7C15ULL));
		const int panShift = frameIdx * 20;
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				const double stripe = ((x + panShift) / 48) % 2 == 0 ? 18.0 : -18.0;
				const double yVal = 900.0 + stripe + NextGaussian(rng) * 8.0;
				SetP010Y(buf, width, x, y, static_cast<int>(std::llround(yVal)));
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// Phase 8a: PQ greyscale patches at exact nit levels (e.g. 10, 50, 100, 203, 400, 700, 1000 nits)
	// encoded into limited-range P010 (Y = 64 + round(pq * 876)).
	inline std::vector<uint8_t> BuildPqGreyscalePatchFrameP010(int width, int height,
		const std::vector<double>& nitsList)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const size_t n = nitsList.empty() ? 1u : nitsList.size();
		const int colW = (std::max)(16, width / static_cast<int>(n));
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				const size_t idx = (std::min)(n - 1u, static_cast<size_t>(x / colW));
				const double pqNorm = NitsToPq10Bit(nitsList.empty() ? 100.0 : nitsList[idx]) / kFullScale10;
				const int yCode = static_cast<int>(std::llround(kLimitedBlack10 + pqNorm * kLimitedLumaSpan10));
				SetP010Y(buf, width, x, y, yCode);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// Phase 8c: 10-bit HLG monotonic tile ramp (64 flat vertical bands covering limited [64..940]).
	inline std::vector<uint8_t> BuildHlgRampFrameP010(int width, int height)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		const int bands = 64;
		const int colW = (std::max)(8, width / bands);
		for (int y = 0; y < height; ++y)
		{
			for (int x = 0; x < width; ++x)
			{
				const int b = (std::min)(bands - 1, x / colW);
				const int yCode = 64 + (b * 876) / (bands - 1);
				SetP010Y(buf, width, x, y, yCode);
			}
		}
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// Phase 8e: uniform luma frame (for dark APL=5% -> bright Y=700 cut).
	inline std::vector<uint8_t> BuildUniformLumaFrameP010(int width, int height, int yCode)
	{
		std::vector<uint8_t> buf(P010FrameBytes(width, height), 0);
		for (int y = 0; y < height; ++y)
			for (int x = 0; x < width; ++x)
				SetP010Y(buf, width, x, y, yCode);
		for (int cy = 0; cy < height / 2; ++cy)
			for (int cx = 0; cx < width / 2; ++cx)
				SetP010Uv(buf, width, height, cx, cy, 512, 512);
		return buf;
	}

	// -------------------------------------------------------------------------
	// Quantitative Pixel & Signal Invariant Evaluators (Rule 1)
	// -------------------------------------------------------------------------
	struct GrainMetrics
	{
		double sigmaY = 0.0;
		double sigmaCb = 0.0;
		double sigmaCr = 0.0;
	};

	// Unbiased 2D 4-neighbor discrete Laplacian high-pass noise estimator:
	//   L(x,y) = 4*I(x,y) - I(x-1,y) - I(x+1,y) - I(x,y-1) - I(x,y+1)
	// Derivation (Rule 1): for zero-mean i.i.d. noise of variance sigma^2,
	//   Var(L) = (4^2 + (-1)^2 * 4) * sigma^2 = 20 * sigma^2  =>  sigma_hat = std(L) / sqrt(20).
	// Constant offsets and linear gradients cancel identically.
	inline GrainMetrics MeasureHighPassGrainStd(const CapturedImage10& img, const RectInt& roi, bool bt2020 = false)
	{
		GrainMetrics m;
		if (!img.Valid())
			return m;
		const int x0 = (std::max)(1, roi.x0);
		const int y0 = (std::max)(1, roi.y0);
		const int x1 = (std::min)(img.width - 1, roi.x1);
		const int y1 = (std::min)(img.height - 1, roi.y1);
		if (x1 <= x0 || y1 <= y0)
			return m;

		const int rw = (x1 - x0) + 2;
		const int rh = (y1 - y0) + 2;
		std::vector<double> yBuf(static_cast<size_t>(rw) * static_cast<size_t>(rh));
		std::vector<double> cbBuf(yBuf.size());
		std::vector<double> crBuf(yBuf.size());
		for (int dy = 0; dy < rh; ++dy)
		{
			const int py = (y0 - 1) + dy;
			for (int dx = 0; dx < rw; ++dx)
			{
				const int px = (x0 - 1) + dx;
				const size_t idx = static_cast<size_t>(dy) * static_cast<size_t>(rw) + static_cast<size_t>(dx);
				Rgb10ToYCbCr10(img.At(px, py, 0), img.At(px, py, 1), img.At(px, py, 2), bt2020,
					yBuf[idx], cbBuf[idx], crBuf[idx]);
			}
		}

		double sumY = 0.0, sumSqY = 0.0;
		double sumCb = 0.0, sumSqCb = 0.0;
		double sumCr = 0.0, sumSqCr = 0.0;
		size_t n = 0;
		const double invNorm = 1.0 / std::sqrt(20.0);
		for (int dy = 1; dy < rh - 1; ++dy)
		{
			for (int dx = 1; dx < rw - 1; ++dx)
			{
				const size_t c = static_cast<size_t>(dy) * static_cast<size_t>(rw) + static_cast<size_t>(dx);
				const double ly = (4.0 * yBuf[c] - yBuf[c - 1] - yBuf[c + 1] - yBuf[c - rw] - yBuf[c + rw]) * invNorm;
				const double lcb = (4.0 * cbBuf[c] - cbBuf[c - 1] - cbBuf[c + 1] - cbBuf[c - rw] - cbBuf[c + rw]) * invNorm;
				const double lcr = (4.0 * crBuf[c] - crBuf[c - 1] - crBuf[c + 1] - crBuf[c - rw] - crBuf[c + rw]) * invNorm;
				sumY += ly; sumSqY += ly * ly;
				sumCb += lcb; sumSqCb += lcb * lcb;
				sumCr += lcr; sumSqCr += lcr * lcr;
				++n;
			}
		}
		if (n > 1)
		{
			const double dn = static_cast<double>(n);
			m.sigmaY = std::sqrt((std::max)(0.0, (sumSqY / dn) - (sumY / dn) * (sumY / dn)));
			m.sigmaCb = std::sqrt((std::max)(0.0, (sumSqCb / dn) - (sumCb / dn) * (sumCb / dn)));
			m.sigmaCr = std::sqrt((std::max)(0.0, (sumSqCr / dn) - (sumCr / dn) * (sumCr / dn)));
		}
		return m;
	}

	inline double MeasureMeanLuma10(const CapturedImage10& img, const RectInt& roi, bool bt2020 = false)
	{
		if (!img.Valid())
			return 0.0;
		const int x0 = (std::max)(0, roi.x0);
		const int y0 = (std::max)(0, roi.y0);
		const int x1 = (std::min)(img.width, roi.x1);
		const int y1 = (std::min)(img.height, roi.y1);
		if (x1 <= x0 || y1 <= y0)
			return 0.0;
		double sum = 0.0;
		size_t n = 0;
		for (int y = y0; y < y1; ++y)
		{
			for (int x = x0; x < x1; ++x)
			{
				double yv = 0.0, cb = 0.0, cr = 0.0;
				Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
				sum += yv;
				++n;
			}
		}
		return n > 0 ? sum / static_cast<double>(n) : 0.0;
	}

	inline int MeasureMaxRgbCode10(const CapturedImage10& img, const RectInt& roi)
	{
		if (!img.Valid())
			return 0;
		const int x0 = (std::max)(0, roi.x0);
		const int y0 = (std::max)(0, roi.y0);
		const int x1 = (std::min)(img.width, roi.x1);
		const int y1 = (std::min)(img.height, roi.y1);
		int mx = 0;
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x)
				for (int c = 0; c < 3; ++c)
					mx = (std::max)(mx, static_cast<int>(img.At(x, y, c)));
		return mx;
	}

	// Phase 8b (HIGH-5): exact per-pixel minimum RGB and luma codes across an ROI (never masked by spatial averaging).
	inline int MeasureMinRgbCode10(const CapturedImage10& img, const RectInt& roi)
	{
		if (!img.Valid())
			return 0;
		const int x0 = (std::max)(0, roi.x0);
		const int y0 = (std::max)(0, roi.y0);
		const int x1 = (std::min)(img.width, roi.x1);
		const int y1 = (std::min)(img.height, roi.y1);
		int mn = 1023;
		for (int y = y0; y < y1; ++y)
			for (int x = x0; x < x1; ++x)
				for (int c = 0; c < 3; ++c)
					mn = (std::min)(mn, static_cast<int>(img.At(x, y, c)));
		return mn;
	}

	inline double MeasureMinLumaCode10(const CapturedImage10& img, const RectInt& roi, bool bt2020 = false)
	{
		if (!img.Valid())
			return 0.0;
		const int x0 = (std::max)(0, roi.x0);
		const int y0 = (std::max)(0, roi.y0);
		const int x1 = (std::min)(img.width, roi.x1);
		const int y1 = (std::min)(img.height, roi.y1);
		double mn = 1023.0;
		for (int y = y0; y < y1; ++y)
		{
			for (int x = x0; x < x1; ++x)
			{
				double yv = 0.0, cb = 0.0, cr = 0.0;
				Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
				if (yv < mn) mn = yv;
			}
		}
		return mn;
	}

	// HIGH-5 / DELTA-HIGH-3 analytical negative control (SDR tone shape.glsl:115-162 exact law):
	// Computes the exact unclamped recovery numerator
	//   Y_shaped + recovery * (1 - slope_Y) * (1 - headroom) * (Y_c - Y_blur)
	// for an isolated 1x1 pixel of linear RGB (rLin, gLin, bLin) surrounded on all 8 neighbors by
	// uniform linear surroundLin under the 3x3 binomial kernel [1,2,1]x[1,2,1]/16.
	inline double AnalyticalUnclampedSdrRecoveryNumerator(double rLin, double gLin, double bLin,
		double surroundLin, double kneeStart, double strength, double headroom, double recovery)
	{
		const double white = 1.0 - headroom;
		const double k = (std::max)(1.0 - kneeStart, 1e-6);
		auto shapeChan = [&](double lVal, double& outSlope) -> double {
			const double y = lVal * white;
			if (y < kneeStart || lVal < 0.0)
			{
				outSlope = 1.0;
				return y;
			}
			const double yc = (std::min)(y, white);
			const double e = std::exp(-((std::max)(yc, kneeStart) - kneeStart) / k);
			const double rolled = kneeStart + k * (1.0 - e);
			const double m = (1.0 - strength) + strength * e;
			outSlope = m;
			return yc * (1.0 - strength) + rolled * strength + m * (std::max)(y - white, 0.0);
		};
		double sR = 1.0, sG = 1.0, sB = 1.0;
		const double shR = shapeChan(rLin, sR);
		const double shG = shapeChan(gLin, sG);
		const double shB = shapeChan(bLin, sB);
		const double yCenter = 0.2126 * rLin + 0.7152 * gLin + 0.0722 * bLin;
		const double yBlur = (4.0 * yCenter + 12.0 * surroundLin) / 16.0;
		const double yShaped = 0.2126 * shR + 0.7152 * shG + 0.0722 * shB;
		const double slopeY = 0.2126 * sR + 0.7152 * sG + 0.0722 * sB;
		return yShaped + recovery * (1.0 - slopeY) * white * (yCenter - yBlur);
	}

	// Phase 8e (DELTA-BLOCKER-3): Independent physical projector backlight model integrated strictly
	// from timestamped wire LPW1 commands + physical dead-time (and optional exponential settle).
	// Strictly independent of GPU shader gain G(t) — eliminates any G * (1/G) == 1 tautology!
	struct WireLpwEvent
	{
		double timeMs = 0.0;
		int level = 255;
	};

	inline double EvaluatePhysicalBacklightFraction(const std::vector<WireLpwEvent>& wireCommands,
		int initialLevel, int ceilingLevel, double evalTimeMs, double deadTimeMs, double settleMs = 0.0)
	{
		const double denom = static_cast<double>((std::max)(1, ceilingLevel));
		std::vector<WireLpwEvent> sorted = wireCommands;
		std::sort(sorted.begin(), sorted.end(),
			[](const WireLpwEvent& a, const WireLpwEvent& b) { return a.timeMs < b.timeMs; });
		double current = static_cast<double>(initialLevel);
		double target = current;
		double lastT = -1e12;
		auto advanceTo = [&](double t) {
			if (t <= lastT)
				return;
			if (settleMs <= 1e-6)
				current = target;
			else
				current = target + (current - target) * std::exp(-(t - lastT) / settleMs);
			lastT = t;
		};
		for (const WireLpwEvent& cmd : sorted)
		{
			const double landT = cmd.timeMs + deadTimeMs;
			if (landT > evalTimeMs)
				break;
			if (lastT < -1e11)
				lastT = landT;
			else
				advanceTo(landT);
			target = static_cast<double>(cmd.level);
			if (settleMs <= 1e-6)
				current = target;
		}
		if (lastT > -1e11)
			advanceTo(evalTimeMs);
		return ClampDouble(current / denom, 0.0, 1.0);
	}

	// Phase 7 Assertion 2: measures dark active-strip bleed relative to interior mean + bar black max.
	inline void MeasureBorderBleed(const CapturedImage10& img, const RectInt& outerStrip,
		const RectInt& interiorRoi, const RectInt& barRoi, bool bt2020,
		double& outMeanDiffCodes, int& outBarMaxCode)
	{
		const double outerMean = MeasureMeanLuma10(img, outerStrip, bt2020);
		const double interiorMean = MeasureMeanLuma10(img, interiorRoi, bt2020);
		outMeanDiffCodes = std::fabs(outerMean - interiorMean);
		outBarMaxCode = MeasureMaxRgbCode10(img, barRoi);
	}

	// Phase 7 Assertion 3: measures max overshoot inside black bar strip & max undershoot inside active edge.
	inline void MeasureBarOvershoot(const CapturedImage10& img, const RectInt& barStrip,
		const RectInt& activeEdgeStrip, const RectInt& interiorBrightRoi, bool bt2020,
		double& outBarOvershootCodes, double& outActiveUndershootCodes)
	{
		const double interiorBright = MeasureMeanLuma10(img, interiorBrightRoi, bt2020);
		double maxBar = 0.0;
		for (int y = (std::max)(0, barStrip.y0); y < (std::min)(img.height, barStrip.y1); ++y)
		{
			for (int x = (std::max)(0, barStrip.x0); x < (std::min)(img.width, barStrip.x1); ++x)
			{
				double yv = 0.0, cb = 0.0, cr = 0.0;
				Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
				if (yv > maxBar) maxBar = yv;
			}
		}
		double minActive = interiorBright;
		for (int y = (std::max)(0, activeEdgeStrip.y0); y < (std::min)(img.height, activeEdgeStrip.y1); ++y)
		{
			for (int x = (std::max)(0, activeEdgeStrip.x0); x < (std::min)(img.width, activeEdgeStrip.x1); ++x)
			{
				double yv = 0.0, cb = 0.0, cr = 0.0;
				Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
				if (yv < minActive) minActive = yv;
			}
		}
		outBarOvershootCodes = maxBar;
		outActiveUndershootCodes = (std::max)(0.0, interiorBright - minActive);
	}

	// Phase 7 Assertion 6: Full-Width-at-Half-Maximum (FWHM) box geometry evaluator.
	struct BoxFwhmResult
	{
		double widthPx = 0.0;
		double heightPx = 0.0;
		double heightOverWidth = 0.0;
		bool valid = false;
	};

	inline double Compute1dFwhm(const std::vector<double>& profile)
	{
		if (profile.size() < 4)
			return 0.0;
		double lo = profile[0], hi = profile[0];
		for (double v : profile)
		{
			if (v < lo) lo = v;
			if (v > hi) hi = v;
		}
		if (hi - lo < 16.0)
			return 0.0;
		const double half = 0.5 * (lo + hi);
		double leftCross = -1.0;
		for (size_t i = 1; i < profile.size(); ++i)
		{
			if (profile[i - 1] < half && profile[i] >= half)
			{
				const double denom = (std::max)(1e-9, profile[i] - profile[i - 1]);
				leftCross = static_cast<double>(i - 1) + (half - profile[i - 1]) / denom;
				break;
			}
		}
		double rightCross = -1.0;
		for (size_t i = profile.size() - 1; i >= 1; --i)
		{
			if (profile[i] < half && profile[i - 1] >= half)
			{
				const double denom = (std::max)(1e-9, profile[i - 1] - profile[i]);
				rightCross = static_cast<double>(i - 1) + (profile[i - 1] - half) / denom;
				break;
			}
		}
		if (leftCross < 0.0 || rightCross <= leftCross)
			return 0.0;
		return rightCross - leftCross;
	}

	inline BoxFwhmResult MeasureBoxFwhmAspect(const CapturedImage10& img, const RectInt& searchRoi, bool bt2020 = false)
	{
		BoxFwhmResult r;
		if (!img.Valid())
			return r;
		const int x0 = (std::max)(0, searchRoi.x0);
		const int y0 = (std::max)(0, searchRoi.y0);
		const int x1 = (std::min)(img.width, searchRoi.x1);
		const int y1 = (std::min)(img.height, searchRoi.y1);
		if (x1 - x0 < 8 || y1 - y0 < 8)
			return r;

		const int midY = (y0 + y1) / 2;
		const int midX = (x0 + x1) / 2;
		std::vector<double> horiz(static_cast<size_t>(x1 - x0), 0.0);
		for (int x = x0; x < x1; ++x)
		{
			double sum = 0.0;
			int cnt = 0;
			for (int dy = -2; dy <= 2; ++dy)
			{
				const int py = (std::max)(y0, (std::min)(y1 - 1, midY + dy));
				double yv = 0.0, cb = 0.0, cr = 0.0;
				Rgb10ToYCbCr10(img.At(x, py, 0), img.At(x, py, 1), img.At(x, py, 2), bt2020, yv, cb, cr);
				sum += yv;
				++cnt;
			}
			horiz[static_cast<size_t>(x - x0)] = sum / static_cast<double>(cnt);
		}
		std::vector<double> vert(static_cast<size_t>(y1 - y0), 0.0);
		for (int y = y0; y < y1; ++y)
		{
			double sum = 0.0;
			int cnt = 0;
			for (int dx = -2; dx <= 2; ++dx)
			{
				const int px = (std::max)(x0, (std::min)(x1 - 1, midX + dx));
				double yv = 0.0, cb = 0.0, cr = 0.0;
				Rgb10ToYCbCr10(img.At(px, y, 0), img.At(px, y, 1), img.At(px, y, 2), bt2020, yv, cb, cr);
				sum += yv;
				++cnt;
			}
			vert[static_cast<size_t>(y - y0)] = sum / static_cast<double>(cnt);
		}

		r.widthPx = Compute1dFwhm(horiz);
		r.heightPx = Compute1dFwhm(vert);
		if (r.widthPx > 1.0 && r.heightPx > 1.0)
		{
			r.heightOverWidth = r.heightPx / r.widthPx;
			r.valid = true;
		}
		return r;
	}

	// Phase 8b (SHOULD-1): samples strictly the center 4x4 pixels of every 8x8 tile on the 256x256 grid.
	struct TileGridSamples
	{
		std::array<double, 1024> meanR{};
		std::array<double, 1024> meanG{};
		std::array<double, 1024> meanB{};
		std::array<double, 1024> meanY{};
	};

	inline TileGridSamples SampleTileGrid256x256(const CapturedImage10& img,
		int originX = 64, int originY = 64, bool bt2020 = false)
	{
		TileGridSamples out;
		for (int c = 0; c < 1024; ++c)
		{
			const int tx = c % 32;
			const int ty = c / 32;
			const int x0 = originX + tx * 8 + 2;
			const int y0 = originY + ty * 8 + 2;
			double sr = 0.0, sg = 0.0, sb = 0.0, sy = 0.0;
			for (int dy = 0; dy < 4; ++dy)
			{
				for (int dx = 0; dx < 4; ++dx)
				{
					const double r = img.At(x0 + dx, y0 + dy, 0);
					const double g = img.At(x0 + dx, y0 + dy, 1);
					const double b = img.At(x0 + dx, y0 + dy, 2);
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(r, g, b, bt2020, yv, cb, cr);
					sr += r; sg += g; sb += b; sy += yv;
				}
			}
			out.meanR[static_cast<size_t>(c)] = sr / 16.0;
			out.meanG[static_cast<size_t>(c)] = sg / 16.0;
			out.meanB[static_cast<size_t>(c)] = sb / 16.0;
			out.meanY[static_cast<size_t>(c)] = sy / 16.0;
		}
		return out;
	}

	// Phase 8b (SHOULD-1 & L6) exact derived C0 continuity law:
	// On a C1 transfer curve sampled on flat 8x8 tiles (zero spatial scaler bleed), worst-case
	// +-0.5 LSB input/output quantization rounding bounds BOTH:
	//   1. Single-step secant: s_loc(c) = max(|y(c) - y(c-1)|, |y(c+2) - y(c+1)|)
	//      |y(c+1) - y(c)| <= s_loc(c) + 2.0 codes
	//   2. 2-code / 3-tap split-cliff guard (L6): s_outer(c) = max(|y(c) - y(c-1)|, |y(c+3) - y(c+2)|)
	//      |y(c+2) - y(c)| <= 2.0 * s_outer(c) + 3.0 codes
	//      (catches a 6-code cliff split as 3+3 across two adjacent codes c and c+1!).
	struct C0ContinuityResult
	{
		bool passed = true;
		bool splitCliffFailed = false;
		int worstCode = -1;
		double worstJump = 0.0;
		double worstSecantLimit = 0.0;
	};

	inline C0ContinuityResult CheckC0TileGridSecantContinuity(const std::array<double, 1024>& yCodes,
		int cStart = 1, int cEnd = 1021)
	{
		C0ContinuityResult r;
		const int lo = (std::max)(1, cStart);
		const int hi = (std::min)(1021, cEnd);
		double worstExcess = -1e9;
		for (int c = lo; c <= hi; ++c)
		{
			const double sPrev = std::fabs(yCodes[static_cast<size_t>(c)] - yCodes[static_cast<size_t>(c - 1)]);
			const double sNext = std::fabs(yCodes[static_cast<size_t>(c + 2)] - yCodes[static_cast<size_t>(c + 1)]);
			const double sLoc = (std::max)(sPrev, sNext);
			const double jump = std::fabs(yCodes[static_cast<size_t>(c + 1)] - yCodes[static_cast<size_t>(c)]);
			const double limit = sLoc + 2.0; // Derivation: 2 * (+-0.5 LSB rounding) + 1.0 quantization margin
			const double excess = jump - limit;
			if (excess > worstExcess)
			{
				worstExcess = excess;
				r.worstCode = c;
				r.worstJump = jump;
				r.worstSecantLimit = limit;
			}
			if (jump > limit)
				r.passed = false;

			// L6: 2-code / 3-tap split-cliff check (catches a cliff divided across two adjacent codes).
			if (c + 3 < 1024 && c <= hi - 1)
			{
				const double sNext2 = std::fabs(yCodes[static_cast<size_t>(c + 3)] - yCodes[static_cast<size_t>(c + 2)]);
				const double sOuter = (std::max)(sPrev, sNext2);
				const double twoStepJump = std::fabs(yCodes[static_cast<size_t>(c + 2)] - yCodes[static_cast<size_t>(c)]);
				const double twoStepLimit = 2.0 * sOuter + 3.0; // Derivation: 2 * sOuter + 2*(+-0.5 LSB) + 2.0 curvature margin
				const double twoExcess = twoStepJump - twoStepLimit;
				if (twoStepJump > twoStepLimit)
				{
					r.passed = false;
					r.splitCliffFailed = true;
				}
				if (twoExcess > worstExcess)
				{
					worstExcess = twoExcess;
					r.worstCode = c;
					r.worstJump = twoStepJump;
					r.worstSecantLimit = twoStepLimit;
				}
			}
		}
		return r;
	}

	// Phase 13 (H6): Evaluates the embedded 18-patch verification strip in normalized output coordinates.
	// Checks ramp monotonicity, non-collapse dynamic range, secant cliff bound, and BTB/WTW order.
	struct SoakStripResult
	{
		bool valid = false;
		bool monotonicPassed = false;
		bool secantPassed = false;
		bool btbWtwOrderPassed = false;
		std::array<double, kSoakStripPatches> patchY{};
		double rampSpan = 0.0;
		double worstStepExcess = 0.0;
		int worstPatchIdx = -1;

		bool Passed() const
		{
			return valid && monotonicPassed && secantPassed && btbWtwOrderPassed;
		}
	};

	inline SoakStripResult EvaluateSoakVerificationStrip(const CapturedImage10& img,
		int srcW, int srcH, bool bt2020 = false, bool checkWtwAboveWhite = false,
		bool checkUniformSecant = true)
	{
		SoakStripResult r;
		if (!img.Valid() || srcW <= 0 || srcH <= 0)
			return r;
		const int patchW = (std::max)(16, (srcW / 64) & ~1);
		const int patchH = (std::max)(24, (srcH / 32) & ~1);
		const int xStart = (srcW / 4) & ~1;
		const int yStart = (srcH / 4) & ~1;
		if (xStart + kSoakStripPatches * patchW > srcW || yStart + patchH > srcH)
			return r;

		const double sx = static_cast<double>(img.width) / static_cast<double>(srcW);
		const double sy = static_cast<double>(img.height) / static_cast<double>(srcH);
		for (int p = 0; p < kSoakStripPatches; ++p)
		{
			const int srcX0 = xStart + p * patchW;
			const int dstX0 = static_cast<int>(std::llround((static_cast<double>(srcX0) + patchW * 0.25) * sx));
			const int dstX1 = static_cast<int>(std::llround((static_cast<double>(srcX0) + patchW * 0.75) * sx));
			const int dstY0 = static_cast<int>(std::llround((static_cast<double>(yStart) + patchH * 0.25) * sy));
			const int dstY1 = static_cast<int>(std::llround((static_cast<double>(yStart) + patchH * 0.75) * sy));
			if (dstX1 <= dstX0 || dstY1 <= dstY0)
				return r;
			r.patchY[static_cast<size_t>(p)] = MeasureMeanLuma10(img, { dstX0, dstY0, dstX1, dstY1 }, bt2020);
		}
		r.valid = true;
		r.rampSpan = r.patchY[16] - r.patchY[1];

		// Monotonicity across patches 1..16 (limited black -> white) with non-collapse span >= 350 codes.
		r.monotonicPassed = (r.rampSpan >= 350.0);
		for (int p = 1; p < 16; ++p)
		{
			if (r.patchY[static_cast<size_t>(p + 1)] < r.patchY[static_cast<size_t>(p)] - 2.0)
			{
				r.monotonicPassed = false;
				r.worstPatchIdx = p;
			}
		}

		// Coarse uniform-step secant continuity across the 15 ramp intervals (gated to SDR/HLG;
		// PQ->SDR tone mapping legitimately expands uniform PQ steps >300 SDR codes in 13->90 nits).
		r.secantPassed = true;
		if (checkUniformSecant)
		{
			const double meanStep = (std::max)(1.0, r.rampSpan / 15.0);
			const double maxStep = 3.0 * meanStep + 80.0;
			for (int p = 1; p < 16; ++p)
			{
				const double step = std::fabs(r.patchY[static_cast<size_t>(p + 1)] - r.patchY[static_cast<size_t>(p)]);
				const double excess = step - maxStep;
				if (excess > r.worstStepExcess)
				{
					r.worstStepExcess = excess;
					if (excess > 0.0)
						r.worstPatchIdx = p;
				}
				if (step > maxStep)
					r.secantPassed = false;
			}
		}

		// BTB (patch 0) <= limited black (patch 1) + 2.0 and WTW (patch 17) >= limited white (patch 16) - 2.0.
		r.btbWtwOrderPassed = (r.patchY[0] <= r.patchY[1] + 2.0) && (r.patchY[17] >= r.patchY[16] - 2.0);
		if (checkWtwAboveWhite)
			r.btbWtwOrderPassed = r.btbWtwOrderPassed && (r.patchY[17] > r.patchY[16] + 1.0);
		return r;
	}

	// Phase 9 (MUST-1, BLIND-SPOT-2): subpixel gradient centroid alignment between Y' and Cb'/Cr'.
	// horizontalEdge == false -> differentiates along x (vertical edge); returns x_c in output luma px.
	// horizontalEdge == true  -> differentiates along y (horizontal edge); returns y_c in output luma px.
	struct CentroidResult
	{
		double yCentroid = 0.0;
		double cbCentroid = 0.0;
		double crCentroid = 0.0;
		double cbOffsetPx = 0.0;
		double crOffsetPx = 0.0;
		bool valid = false;
	};

	inline double Compute1dEdgeCentroid(const std::vector<double>& profile)
	{
		if (profile.size() < 3)
			return -1.0;
		double num = 0.0;
		double den = 0.0;
		for (size_t i = 0; i + 1 < profile.size(); ++i)
		{
			// Signed directional derivative cancels symmetric kernel ringing lobes while preserving the exact step centroid.
			const double g = profile[i + 1] - profile[i];
			// Center of finite difference [i, i+1] is at coordinate (i + 0.5).
			num += (static_cast<double>(i) + 0.5) * g;
			den += g;
		}
		return std::fabs(den) > 1e-6 ? (num / den) : -1.0;
	}

	inline CentroidResult MeasureEdgeCentroidOffsetPx(const CapturedImage10& img, const RectInt& strip,
		bool horizontalEdge, bool bt2020 = false)
	{
		CentroidResult r;
		if (!img.Valid())
			return r;
		const int x0 = (std::max)(0, strip.x0);
		const int y0 = (std::max)(0, strip.y0);
		const int x1 = (std::min)(img.width, strip.x1);
		const int y1 = (std::min)(img.height, strip.y1);
		if (x1 - x0 < 3 || y1 - y0 < 3)
			return r;

		const size_t len = static_cast<size_t>(horizontalEdge ? (y1 - y0) : (x1 - x0));
		std::vector<double> pY(len, 0.0), pCb(len, 0.0), pCr(len, 0.0);
		if (!horizontalEdge)
		{
			const double invH = 1.0 / static_cast<double>(y1 - y0);
			for (int x = x0; x < x1; ++x)
			{
				double sy = 0.0, scb = 0.0, scr = 0.0;
				for (int y = y0; y < y1; ++y)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					sy += yv; scb += cb; scr += cr;
				}
				const size_t k = static_cast<size_t>(x - x0);
				pY[k] = sy * invH; pCb[k] = scb * invH; pCr[k] = scr * invH;
			}
		}
		else
		{
			const double invW = 1.0 / static_cast<double>(x1 - x0);
			for (int y = y0; y < y1; ++y)
			{
				double sy = 0.0, scb = 0.0, scr = 0.0;
				for (int x = x0; x < x1; ++x)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					sy += yv; scb += cb; scr += cr;
				}
				const size_t k = static_cast<size_t>(y - y0);
				pY[k] = sy * invW; pCb[k] = scb * invW; pCr[k] = scr * invW;
			}
		}

		const double baseCoord = static_cast<double>(horizontalEdge ? y0 : x0);
		const double yc = Compute1dEdgeCentroid(pY);
		const double cbc = Compute1dEdgeCentroid(pCb);
		const double crc = Compute1dEdgeCentroid(pCr);
		if (yc >= 0.0 && cbc >= 0.0 && crc >= 0.0)
		{
			r.yCentroid = baseCoord + yc;
			r.cbCentroid = baseCoord + cbc;
			r.crCentroid = baseCoord + crc;
			r.cbOffsetPx = std::fabs(cbc - yc);
			r.crOffsetPx = std::fabs(crc - yc);
			r.valid = true;
		}
		return r;
	}

	// BLOCKER-1: dedicated luma-only subpixel edge centroid evaluator (never fails on neutral flat chroma
	// Cb = Cr = 512 where chroma gradient denominator is 0).
	struct LumaCentroidResult
	{
		double centroidPx = 0.0;
		bool valid = false;
	};

	inline LumaCentroidResult MeasureLumaEdgeCentroidPx(const CapturedImage10& img, const RectInt& strip,
		bool horizontalEdge, bool bt2020 = false)
	{
		LumaCentroidResult r;
		if (!img.Valid())
			return r;
		const int x0 = (std::max)(0, strip.x0);
		const int y0 = (std::max)(0, strip.y0);
		const int x1 = (std::min)(img.width, strip.x1);
		const int y1 = (std::min)(img.height, strip.y1);
		if (x1 - x0 < 3 || y1 - y0 < 3)
			return r;

		const size_t len = static_cast<size_t>(horizontalEdge ? (y1 - y0) : (x1 - x0));
		std::vector<double> pY(len, 0.0);
		if (!horizontalEdge)
		{
			const double invH = 1.0 / static_cast<double>(y1 - y0);
			for (int x = x0; x < x1; ++x)
			{
				double sy = 0.0;
				for (int y = y0; y < y1; ++y)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					sy += yv;
				}
				pY[static_cast<size_t>(x - x0)] = sy * invH;
			}
		}
		else
		{
			const double invW = 1.0 / static_cast<double>(x1 - x0);
			for (int y = y0; y < y1; ++y)
			{
				double sy = 0.0;
				for (int x = x0; x < x1; ++x)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					sy += yv;
				}
				pY[static_cast<size_t>(y - y0)] = sy * invW;
			}
		}
		const double baseCoord = static_cast<double>(horizontalEdge ? y0 : x0);
		const double yc = Compute1dEdgeCentroid(pY);
		if (yc >= 0.0)
		{
			r.centroidPx = baseCoord + yc;
			r.valid = true;
		}
		return r;
	}

	// Phase 9 Assertion 2: staircase step-height evaluator across Y, Cb, Cr + sharp-edge max slope.
	struct DebandStepResult
	{
		double stepY = 0.0;
		double stepCb = 0.0;
		double stepCr = 0.0;
		double sharpEdgeSlope = 0.0;
	};

	inline DebandStepResult MeasureDebandStepMetrics(const CapturedImage10& img, const RectInt& bandRoi,
		int bandWidthPx, const RectInt& sharpEdgeRoi, bool bt2020 = false)
	{
		DebandStepResult r;
		if (!img.Valid() || bandWidthPx < 4)
			return r;
		const int x0 = (std::max)(0, bandRoi.x0);
		const int y0 = (std::max)(0, bandRoi.y0);
		const int x1 = (std::min)(img.width, bandRoi.x1);
		const int y1 = (std::min)(img.height, bandRoi.y1);
		if (x1 - x0 >= bandWidthPx * 2 && y1 > y0)
		{
			const int len = x1 - x0;
			std::vector<double> pY(static_cast<size_t>(len), 0.0);
			std::vector<double> pCb(static_cast<size_t>(len), 0.0);
			std::vector<double> pCr(static_cast<size_t>(len), 0.0);
			const double invH = 1.0 / static_cast<double>(y1 - y0);
			for (int x = x0; x < x1; ++x)
			{
				double sy = 0.0, scb = 0.0, scr = 0.0;
				for (int y = y0; y < y1; ++y)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					sy += yv; scb += cb; scr += cr;
				}
				const size_t k = static_cast<size_t>(x - x0);
				pY[k] = sy * invH; pCb[k] = scb * invH; pCr[k] = scr * invH;
			}
			// Measure mean instantaneous step jump at staircase boundaries (x % bandWidthPx == 0).
			double sumY = 0.0, sumCb = 0.0, sumCr = 0.0;
			int edges = 0;
			for (int k = 1; k + 1 < len; ++k)
			{
				if (((x0 + k) % bandWidthPx) == 0)
				{
					sumY += std::fabs(pY[static_cast<size_t>(k)] - pY[static_cast<size_t>(k - 1)]);
					sumCb += std::fabs(pCb[static_cast<size_t>(k)] - pCb[static_cast<size_t>(k - 1)]);
					sumCr += std::fabs(pCr[static_cast<size_t>(k)] - pCr[static_cast<size_t>(k - 1)]);
					++edges;
				}
			}
			if (edges > 0)
			{
				r.stepY = sumY / static_cast<double>(edges);
				r.stepCb = sumCb / static_cast<double>(edges);
				r.stepCr = sumCr / static_cast<double>(edges);
			}
		}

		const int sx0 = (std::max)(0, sharpEdgeRoi.x0);
		const int sy0 = (std::max)(0, sharpEdgeRoi.y0);
		const int sx1 = (std::min)(img.width, sharpEdgeRoi.x1);
		const int sy1 = (std::min)(img.height, sharpEdgeRoi.y1);
		if (sx1 - sx0 >= 4 && sy1 > sy0)
		{
			const int len = sx1 - sx0;
			std::vector<double> pY(static_cast<size_t>(len), 0.0);
			const double invH = 1.0 / static_cast<double>(sy1 - sy0);
			for (int x = sx0; x < sx1; ++x)
			{
				double sy = 0.0;
				for (int y = sy0; y < sy1; ++y)
				{
					double yv = 0.0, cb = 0.0, cr = 0.0;
					Rgb10ToYCbCr10(img.At(x, y, 0), img.At(x, y, 1), img.At(x, y, 2), bt2020, yv, cb, cr);
					sy += yv;
				}
				pY[static_cast<size_t>(x - sx0)] = sy * invH;
			}
			for (int k = 1; k < len; ++k)
			{
				const double d = std::fabs(pY[static_cast<size_t>(k)] - pY[static_cast<size_t>(k - 1)]);
				if (d > r.sharpEdgeSlope)
					r.sharpEdgeSlope = d;
			}
		}
		return r;
	}

	// Step reduction ratio R = 1 - stepAfter / stepBefore.
	inline double MeasureDebandStepReduction(double stepBefore, double stepAfter)
	{
		if (stepBefore <= 1e-6)
			return 0.0;
		return 1.0 - (stepAfter / stepBefore);
	}

	// Phase 10e (BLIND-SPOT-1): pixel-by-pixel max abs diff & signed mean diff.
	struct DiffMetrics
	{
		double maxAbsCode = 0.0;
		double meanSignedDelta = 0.0;
		double meanAbsDelta = 0.0;
		size_t sampleCount = 0;
	};

	inline DiffMetrics MeasureMaxAbsAndMeanDiff(const CapturedImage10& a, const CapturedImage10& b, const RectInt& roi)
	{
		DiffMetrics m;
		if (!a.Valid() || !b.Valid() || a.width != b.width || a.height != b.height)
			return m;
		const int x0 = (std::max)(0, roi.x0);
		const int y0 = (std::max)(0, roi.y0);
		const int x1 = (std::min)(a.width, roi.x1);
		const int y1 = (std::min)(a.height, roi.y1);
		double sumSigned = 0.0;
		double sumAbs = 0.0;
		for (int y = y0; y < y1; ++y)
		{
			for (int x = x0; x < x1; ++x)
			{
				for (int c = 0; c < 3; ++c)
				{
					const double d = static_cast<double>(a.At(x, y, c)) - static_cast<double>(b.At(x, y, c));
					const double ad = std::fabs(d);
					if (ad > m.maxAbsCode) m.maxAbsCode = ad;
					sumSigned += d;
					sumAbs += ad;
					++m.sampleCount;
				}
			}
		}
		if (m.sampleCount > 0)
		{
			m.meanSignedDelta = sumSigned / static_cast<double>(m.sampleCount);
			m.meanAbsDelta = sumAbs / static_cast<double>(m.sampleCount);
		}
		return m;
	}

	// -------------------------------------------------------------------------
	// Time-Series, Leak Regression & Percentile Math (Rule 1)
	// -------------------------------------------------------------------------
	struct TimingStats
	{
		size_t count = 0;
		double p50 = 0.0;
		double p95 = 0.0;
		double p99 = 0.0;
		double maxMs = 0.0;
	};

	inline double PercentileSorted(const std::vector<double>& sorted, double q)
	{
		if (sorted.empty())
			return 0.0;
		const double pos = ClampDouble(q, 0.0, 1.0) * static_cast<double>(sorted.size() - 1u);
		const size_t lo = static_cast<size_t>(std::floor(pos));
		const size_t hi = (std::min)(sorted.size() - 1u, lo + 1u);
		const double frac = pos - static_cast<double>(lo);
		return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
	}

	inline TimingStats ComputeTimingStats(std::vector<double> samples)
	{
		TimingStats s;
		s.count = samples.size();
		if (samples.empty())
			return s;
		std::sort(samples.begin(), samples.end());
		s.p50 = PercentileSorted(samples, 0.50);
		s.p95 = PercentileSorted(samples, 0.95);
		s.p99 = PercentileSorted(samples, 0.99);
		s.maxMs = samples.back();
		return s;
	}

	// Ordinary Least Squares (OLS) linear slope scaled per 100 frames:
	//   slope = 100 * cov(x, y) / var(x)
	// Derivation: catches slow 4 KiB/frame leaks (0.39 MiB/100f) on >= 3,000f runs against the
	// 0.005 MiB/100f bound with >75x margin while filtering out 64 KiB WDDM allocation page steps.
	inline double ComputeOlsSlopePer100Frames(const std::vector<double>& frameIndices, const std::vector<double>& values)
	{
		if (frameIndices.size() < 2u || frameIndices.size() != values.size())
			return 0.0;
		const double n = static_cast<double>(frameIndices.size());
		double meanX = 0.0, meanY = 0.0;
		for (size_t i = 0; i < frameIndices.size(); ++i)
		{
			meanX += frameIndices[i];
			meanY += values[i];
		}
		meanX /= n;
		meanY /= n;
		double sxx = 0.0, sxy = 0.0;
		for (size_t i = 0; i < frameIndices.size(); ++i)
		{
			const double dx = frameIndices[i] - meanX;
			const double dy = values[i] - meanY;
			sxx += dx * dx;
			sxy += dx * dy;
		}
		if (sxx <= 1e-12)
			return 0.0;
		return (sxy / sxx) * 100.0;
	}

	// Counts consecutive samples rising by more than hysteresisThreshold (e.g. 0.5 MiB).
	inline int CountRisingSteps(const std::vector<double>& values, double hysteresisThreshold = 0.5)
	{
		int rising = 0;
		for (size_t i = 1; i < values.size(); ++i)
		{
			if (values[i] > values[i - 1] + hysteresisThreshold)
				++rising;
		}
		return rising;
	}

	// Analytical negative-control helper for Phase 9: naive lround(cInW * fx) resampling shift
	// at right edge (0.90 W) when upscaling 4:2:0 from srcW to dstW (Pod 2 HIGH-3).
	inline double NaiveRoundedChromaEdgeDriftPx(int srcW, int dstW, double fracX = 0.90)
	{
		const double fx = static_cast<double>(dstW) / static_cast<double>(srcW);
		const double cInW = static_cast<double>(srcW / 2);
		const double exactChromaOutW = cInW * fx;
		const double roundedChromaOutW = std::floor(exactChromaOutW + 0.5);
		// Scaling error in output luma pixels = 2 * fracX * |rounded - exact|.
		return 2.0 * fracX * std::fabs(roundedChromaOutW - exactChromaOutW);
	}

	// B1 (Rule 1): Rate-aware maximum healthy median ExitLatencyMs ceiling.
	// Derivation: a steady queue of up to `maxQueuedFrames` (default 6: 4 steady + 2 lookahead/render-ahead)
	// contributes maxQueuedFrames * T_frame ms plus 60 ms GPU render/present headroom, floored at 120 ms
	// (so 23.976p gets ~310 ms while 60p gets ~160 ms instead of a rate-blind 250 ms constant).
	inline double RateAwareMaxMedianLatencyMs(int rateNum, int rateDen, int maxQueuedFrames = 6)
	{
		const double fps = (rateNum > 0 && rateDen > 0)
			? (static_cast<double>(rateNum) / static_cast<double>(rateDen))
			: 60.0;
		const double tFrameMs = 1000.0 / (std::max)(1.0, fps);
		return (std::max)(120.0, static_cast<double>(maxQueuedFrames) * tFrameMs + 60.0);
	}

	// -------------------------------------------------------------------------
	// SW-HARNESS item 2 (audit S07 S9): Phase 12a/12b steady-state timing budgets, derived from the frame period
	// -------------------------------------------------------------------------
	// Replaces the fixed "RTX 3050 Ti" 8.0/13.5/16.0 ms GPU and 2.5/6.0/10.0 ms CPU percentiles. The requirement is per
	// source period T = 1000 * rateDen / rateNum ms (one render per source frame for 50p/60p on a 50/60 Hz display,
	// docs/VP-render-ahead-design.md "The owner's model check"); it is a property of the source, not of the card: the
	// card profile (core/CardProfile.h computeScale, the RTX 3050 Ti laptop = 1.0) changes how much work fits, not how
	// much time a frame has, so a slower card fails the same derived budget instead of having its own constant.
	// Stated design constants used (docs/VP-render-ahead-design.md, 2026-10-17):
	//   u = render_ahead_utilisation default 0.85 (the share of a source period the GPU may be busy);
	//   j = 0.30, the scheduler simulation's jitter at which u = 0.85 still gives no late frames.
	// Budgets:
	//   GPU p99 <= T          a render longer than the source period is a late frame;
	//   GPU p95 <= u T        the stated utilisation;
	//   GPU p50 <= u T / (1 + j)   a median frame that grows by the stated jitter still fits the utilisation;
	//   CPU p50 <= (1 - u) T  the render thread's own submit work lives in the share the GPU utilisation leaves;
	//   CPU p95 <= T - u T / (1 + j)   a slow submit still fits beside a median GPU frame inside one period;
	//   CPU p99 <= u T        a CPU outlier may not take more of the period than the GPU is allowed to.
	constexpr double kRenderAheadUtilisation = 0.85;
	constexpr double kRenderAheadJitter = 0.30;

	struct FramePeriodTimingBudget
	{
		double periodMs = 0.0;
		double gpuP50 = 0.0;
		double gpuP95 = 0.0;
		double gpuP99 = 0.0;
		double cpuP50 = 0.0;
		double cpuP95 = 0.0;
		double cpuP99 = 0.0;
	};

	inline FramePeriodTimingBudget DeriveFramePeriodTimingBudget(int rateNum, int rateDen)
	{
		FramePeriodTimingBudget b;
		if (rateNum <= 0 || rateDen <= 0)
			return b;   // all zero: no rate, no budget (any sample fails)
		const double t = 1000.0 * static_cast<double>(rateDen) / static_cast<double>(rateNum);
		const double u = kRenderAheadUtilisation;
		const double medianGpu = u * t / (1.0 + kRenderAheadJitter);
		b.periodMs = t;
		b.gpuP99 = t;
		b.gpuP95 = u * t;
		b.gpuP50 = medianGpu;
		b.cpuP50 = (1.0 - u) * t;
		b.cpuP95 = t - medianGpu;
		b.cpuP99 = u * t;
		return b;
	}

	// -------------------------------------------------------------------------
	// P-LATENCY L1: ExitLatencyMs freshness (latency gauge vs render stall), pure CPU
	// -------------------------------------------------------------------------
	// ExitLatencyMs() is a LAST-SUBMIT gauge: the renderer rewrites it once per completed render with that
	// frame's capture-to-submit delay and otherwise keeps the old value. Sampled during a render stall it
	// re-reports the last completed frame (Phase13 seed 12186967760400 run 0 re-reported the FIRST frame's
	// 7.9 s start-up latency at all five B1 samples while frame 2 compiled on the render thread). A sample is
	// therefore a latency measurement only when the renderer demonstrably completed a render since the
	// previous sample (or since the leg's freshness baseline for the first sample). Freshness needs BOTH:
	//   - counterAdvanced: the renderer-side counter RendererRenderLoad::gpuQueriesIssued (incremented by
	//     the render thread for every timed render it starts, never by the harness) moved forward;
	//   - gaugeRewritten: the gauge value itself changed. A completed render stores a new QPC-derived double,
	//     so an unchanged value means no render completed. This also rejects the one case the counter alone
	//     cannot: a render that STARTED (counter moved) but is still compiling when the sample is taken.
	// Stale samples are never dropped silently: they are stall evidence and are reported per sample.
	struct LatencyGaugeSample
	{
		int frameIndex = 0;             // measured-window frame index (f - warmupFrames)
		double exitLatencyMs = 0.0;     // renderer ExitLatencyMs() at this sample
		size_t queueDepth = 0;          // renderer GetFrameQueueSize() at this sample
		double elapsedMs = 0.0;         // wall time since the leg's freshness baseline (main-loop start)
		bool counterAvailable = false;  // GetRenderLoad supported and gpuQueriesIssued > 0 at this sample
		uint64_t submissionCounter = 0; // RendererRenderLoad::gpuQueriesIssued at this sample
		bool counterAdvanced = false;
		bool gaugeRewritten = false;
		bool fresh = false;             // counterAvailable && counterAdvanced && gaugeRewritten
	};

	// Classifies one sample against the previous sample (or the baseline read at the leg's main-loop start).
	// previousCounter is 0 when the previous read was unavailable, so any positive counter then counts as advanced.
	inline void ClassifyLatencyGaugeSample(LatencyGaugeSample& sample, uint64_t previousCounter, double previousGaugeMs)
	{
		sample.counterAdvanced = sample.counterAvailable && sample.submissionCounter > previousCounter;
		sample.gaugeRewritten = sample.exitLatencyMs != previousGaugeMs;
		sample.fresh = sample.counterAvailable && sample.counterAdvanced && sample.gaugeRewritten;
	}

	enum class LatencyGaugeVerdictKind
	{
		Pass,
		NoSamples,          // nothing measured: latency unproven (fail closed)
		CounterUnavailable, // freshness unprovable (fail closed, own message)
		Stall,              // at least one stale sample: render stall, never reported as a latency value
		Latency,            // all samples fresh and their median exceeds the ceiling
		TooFewSamples,      // all samples fresh but fewer than the phase's statistic needs (fail closed)
	};

	struct LatencyGaugeVerdict
	{
		LatencyGaugeVerdictKind kind = LatencyGaugeVerdictKind::NoSamples;
		size_t sampleCount = 0;
		size_t freshCount = 0;
		size_t staleCount = 0;
		size_t unavailableCount = 0;
		std::vector<double> freshLatenciesMs; // fresh samples only, in sample order
		double freshMedianMs = 0.0;           // ComputeTimingStats p50 over fresh samples only (0 when none)
		size_t longestStaleRun = 0;           // consecutive non-fresh samples
		double longestStaleRunMs = 0.0;       // from the sample before the run (or the baseline) to its last sample
		int longestStaleRunFirstFrame = -1;
		int longestStaleRunLastFrame = -1;
		std::string sampleTable;              // per-sample list: frame, latency, fresh, queue depth, evidence
		std::string message;                  // empty on Pass
		bool Passed() const { return kind == LatencyGaugeVerdictKind::Pass; }
	};

	inline std::string FormatLatencyGaugeSamples(const std::vector<LatencyGaugeSample>& samples)
	{
		std::ostringstream os;
		os << std::fixed << std::setprecision(1);
		for (const LatencyGaugeSample& s : samples)
		{
			os << "\n  frame=" << s.frameIndex << " t=" << s.elapsedMs << "ms latency=" << s.exitLatencyMs
			   << "ms fresh=" << (s.fresh ? 1 : 0) << " queue=" << s.queueDepth;
			if (s.counterAvailable)
				os << " counter=" << s.submissionCounter;
			else
				os << " counter=unavailable";
			os << " counter_advanced=" << (s.counterAdvanced ? 1 : 0) << " gauge_rewritten=" << (s.gaugeRewritten ? 1 : 0);
		}
		return os.str();
	}

	// Evaluates already-classified samples. maxMedianMs is the caller's derived ceiling (pass +infinity when
	// the caller has no ceiling of its own and only needs the stall/availability verdict and the fresh median).
	// Precedence: NoSamples > CounterUnavailable > Stall > Latency. A stale sample is never a latency verdict and
	// never enters freshMedianMs.
	// Steady-state queue latency tolerance (ms) for 60 Hz Windows present loop:
	//   - up to 1.0 * tFrameMs covers in-flight render + DXGI Present wait / phase quantization;
	//   - +6.0 ms covers Windows high-res timer/scheduler jitter (~2-4 ms) plus integer 17 ms harness
	//     pacing drift (+0.317 ms/frame vs 16.6833 ms @ 59.94 Hz).
	// At 59.94 Hz (tFrameMs = 16.6833 ms): 22.6833 ms (tightened ~31% from legacy 1.5 * tFrameMs + 8.0 = 33.025 ms).
	constexpr double kSteadyQueueMaxInFlightFrames = 1.0;
	constexpr double kSteadyQueueJitterAndPacingSlackMs = 6.0;

	inline double SteadyQueueLatencyToleranceMs(double tFrameMs) noexcept
	{
		return kSteadyQueueMaxInFlightFrames * tFrameMs + kSteadyQueueJitterAndPacingSlackMs;
	}

	inline LatencyGaugeVerdict EvaluateLatencyGaugeSamples(const std::vector<LatencyGaugeSample>& samples,
		double maxMedianMs, const std::string& label)
	{
		LatencyGaugeVerdict v;
		v.sampleCount = samples.size();
		v.sampleTable = FormatLatencyGaugeSamples(samples);
		size_t run = 0;
		for (size_t i = 0; i < samples.size(); ++i)
		{
			const LatencyGaugeSample& s = samples[i];
			if (!s.counterAvailable)
				++v.unavailableCount;
			if (s.fresh)
			{
				++v.freshCount;
				v.freshLatenciesMs.push_back(s.exitLatencyMs);
				run = 0;
				continue;
			}
			++v.staleCount;
			++run;
			if (run > v.longestStaleRun)
			{
				const size_t first = i + 1u - run;
				const double startMs = first > 0u ? samples[first - 1u].elapsedMs : 0.0;
				v.longestStaleRun = run;
				v.longestStaleRunMs = s.elapsedMs - startMs;
				v.longestStaleRunFirstFrame = samples[first].frameIndex;
				v.longestStaleRunLastFrame = s.frameIndex;
			}
		}
		v.freshMedianMs = ComputeTimingStats(v.freshLatenciesMs).p50;

		std::ostringstream os;
		os << std::fixed << std::setprecision(1);
		if (samples.empty())
		{
			v.kind = LatencyGaugeVerdictKind::NoSamples;
			os << label << ": no ExitLatencyMs samples in the measured window; latency unproven";
		}
		else if (v.unavailableCount > 0u)
		{
			v.kind = LatencyGaugeVerdictKind::CounterUnavailable;
			os << label << ": renderer submission counter unavailable at " << v.unavailableCount << " of " << samples.size()
			   << " samples (GetRenderLoad unsupported or gpuQueriesIssued=0); latency-gauge freshness unprovable; samples:"
			   << v.sampleTable;
		}
		else if (v.staleCount > 0u)
		{
			v.kind = LatencyGaugeVerdictKind::Stall;
			os << label << " render stall in the measured window: no frame submitted for " << v.longestStaleRun
			   << " consecutive samples (~" << v.longestStaleRunMs << " ms, frames " << v.longestStaleRunFirstFrame << ".."
			   << v.longestStaleRunLastFrame << "); latency gauge stale (" << v.staleCount << " of " << samples.size()
			   << " samples stale; fresh median=" << v.freshMedianMs << " ms over " << v.freshCount << " fresh); samples:"
			   << v.sampleTable;
		}
		else if (v.freshMedianMs > maxMedianMs)
		{
			v.kind = LatencyGaugeVerdictKind::Latency;
			os << label << ": median ExitLatencyMs=" << v.freshMedianMs << " ms over " << v.freshCount
			   << " fresh samples exceeded ceiling " << maxMedianMs << " ms; samples:" << v.sampleTable;
		}
		else
		{
			v.kind = LatencyGaugeVerdictKind::Pass;
		}
		v.message = os.str();
		return v;
	}

	// P-LATENCY rework (R1-B1): every soak phase that samples ExitLatencyMs judges ONE measured window with the B1 rule.
	// The 151bf3f0f helper (RequireFreshLatencySamples + FreshLatencyGaugeSamples) dropped stale samples, logged them and
	// passed whenever minFresh fresh samples remained: a render stall inside Phases 10-12 or the Phase 13 canonical
	// checkpoint became log-only (detector weakening while the cause, platency-spec part b / job L2, is unfixed). Now a
	// stale sample anywhere in a phase's window is a Stall verdict (explicit failure, per-sample list) and no consumer
	// ever receives a filtered sample set: a window that passes is all-fresh, so the phase's own statistic sees exactly
	// the samples that were taken. There is NO per-phase stall allowance: no phase declares a harness event whose design
	// makes "no frame completed for a whole sample stride" expected. The live toggles (10a, 11) and pathway flips are
	// applied between frames and the renderer keeps presenting; the 12a A2 / 12b B2 overload sheds frames but keeps
	// rendering; a render-thread compile long enough to span a stride is the very defect job L2 must fix.
	// minSamples is the sample count each phase's statistic already needed (unchanged from 151bf3f0f's minFresh).
	struct LatencyWindowSpec
	{
		const char* phase;  // phase label that opens every verdict message
		size_t minSamples;  // samples the phase's own statistic needs; fewer fails closed (TooFewSamples)
	};

	constexpr LatencyWindowSpec kLatencyWindowPhase10aCycle{ "Phase 10a dither_need cycle", 1u };
	constexpr LatencyWindowSpec kLatencyWindowPhase10aPostFlipOriginal{ "Phase 10a post-flip Original", 1u };
	constexpr LatencyWindowSpec kLatencyWindowPhase10bDrift{ "Phase 10b latency drift", 3u };
	constexpr LatencyWindowSpec kLatencyWindowPhase11QueueTimingOn{ "Phase 11 InputQueueTiming ON", 1u };
	constexpr LatencyWindowSpec kLatencyWindowPhase11QueueTimingOff{ "Phase 11 InputQueueTiming OFF", 1u };
	constexpr LatencyWindowSpec kLatencyWindowPhase12aA1{ "Phase 12a A1", 3u };
	constexpr LatencyWindowSpec kLatencyWindowPhase12aA2{ "Phase 12a A2", 1u };
	constexpr LatencyWindowSpec kLatencyWindowPhase12bB1{ "Phase 12b B1", 10u };
	constexpr LatencyWindowSpec kLatencyWindowPhase12bB2{ "Phase 12b B2", 1u };
	constexpr LatencyWindowSpec kLatencyWindowPhase13Canonical{ "Phase 13 B1 canonical", 1u };

	// Every soak latency window except the Phase 13 per-run B1 (which keeps its own ceiling via EvaluateLatencyGaugeSamples).
	constexpr std::array<LatencyWindowSpec, 10> kSoakLatencyWindows{ {
		kLatencyWindowPhase10aCycle, kLatencyWindowPhase10aPostFlipOriginal, kLatencyWindowPhase10bDrift,
		kLatencyWindowPhase11QueueTimingOn, kLatencyWindowPhase11QueueTimingOff, kLatencyWindowPhase12aA1,
		kLatencyWindowPhase12aA2, kLatencyWindowPhase12bB1, kLatencyWindowPhase12bB2, kLatencyWindowPhase13Canonical } };

	inline std::string LatencyWindowLabel(const LatencyWindowSpec& spec, const std::string& legName)
	{
		if (legName.empty())
			return spec.phase;
		return std::string(spec.phase) + " [" + legName + "]";
	}

	// One phase window: NoSamples > CounterUnavailable > Stall > Latency (only when maxMedianMs is finite) > TooFewSamples.
	// Phases whose bar is relative (ON vs OFF, pre vs post, OLS slope, gauge vs queue depth) pass +infinity and apply
	// their unchanged bar to the returned all-fresh window themselves.
	inline LatencyGaugeVerdict EvaluateLatencyWindow(const std::vector<LatencyGaugeSample>& samples, const LatencyWindowSpec& spec,
		const std::string& legName, double maxMedianMs)
	{
		const std::string label = LatencyWindowLabel(spec, legName);
		LatencyGaugeVerdict v = EvaluateLatencyGaugeSamples(samples, maxMedianMs, label);
		if (v.Passed() && v.sampleCount < spec.minSamples)
		{
			v.kind = LatencyGaugeVerdictKind::TooFewSamples;
			std::ostringstream os;
			os << label << ": only " << v.sampleCount << " ExitLatencyMs samples in the measured window (need " << spec.minSamples
			   << "); latency unproven; samples:" << v.sampleTable;
			v.message = os.str();
		}
		return v;
	}

	// -------------------------------------------------------------------------
	// DELTA-BLOCKER-1: Structured Target-Model Unified Profile Builder (Pure CPU)
	// Guarantees every setting lives in its exact schema-owned group section and
	// never emits duplicate section headers.
	// -------------------------------------------------------------------------
	inline std::string LoopbackBarcoProjectorSection(int ledLatencyMs = 0, int ledSettleMs = 0, int cntrLatencyMs = 0)
	{
		// L4: Uses COM256 (highest schema-legal COM port per LedDriveConfig::ProjectorRules COM1..COM256,
		// avoiding real USB-serial COM1..COM20 adapters) AND RunSoakLeg hard-asserts VP_TEST_LED_LOOPBACK_PIPE
		// is active whenever barco_ascii is present so a test can never touch a physical serial port.
		std::ostringstream os;
		os << "[projector.default]\n"
		   << "protocol: barco_ascii\n"
		   << "port: COM256\n"
		   << "baud: 19200\n"
		   << "read_back: true\n"
		   << "echo: true\n"
		   << "terminator: cr\n"
		   << "min_command_gap_ms: 10\n"
		   << "max_levels_per_command: 0\n"
		   << "light_min: 60\n"
		   << "light_max: 255\n"
		   << "led_latency_ms: " << ledLatencyMs << "\n"
		   << "led_settle_ms: " << ledSettleMs << "\n"
		   << "cntr_latency_ms: " << cntrLatencyMs << "\n";
		return os.str();
	}

	struct SoakProfileSections
	{
		std::string general;  // [general] (auto-includes persist_profile_selection: false)
		std::string base;     // [vprenderer] (e.g. deband: off)
		std::string input;    // [vprenderer.input.soak] (auto-includes when: $source_rate > 0, capture_path)
		std::string scaling;  // [vprenderer.scaling.soak] (e.g. dithering: off, chroma_upscale_vp)
		std::string viewport; // [vprenderer.viewport.soak] (automatic_crop, anamorphic_scale, blank_*)
		std::string color;    // [vprenderer.color.soak] (calibration_lut_*, output_gamma, output_presentation, diagnostic_vp_owned_dxgi_presenter)
		std::string motion;   // [vprenderer.motion.soak] (motion_engine, smooth_motion, deinterlace)
		std::string queue;    // [queue.soak] (target_latency_ms, low_latency_path)
		std::string vpv;      // [vpv] (pipeline_original_pathway, resync_event, frame_analysis_store, dither_need, calibration_lut_stage, hdr_inference)
		std::string skeleton; // [vpv.skeleton] (analysis_lane, skeleton_gpu_gap, analysis_lane_chunk_us)
		std::string extra;    // [shader.nls.standard], [projector.default], [led_drive.default], [vpv.camera], [ambient_light]

		static void AppendLineBlock(std::ostringstream& os, const std::string& text)
		{
			if (text.empty())
				return;
			os << text;
			if (text.back() != '\n')
				os << "\n";
		}

		std::string Build(const std::string& capturePath = "gpu", bool includeDefaultSkeleton = false) const
		{
			std::ostringstream os;
			os << "[general]\npersist_profile_selection: false\n";
			AppendLineBlock(os, general);
			if (!base.empty())
			{
				os << "[vprenderer]\n";
				AppendLineBlock(os, base);
			}
			os << "[vprenderer.input.soak]\nwhen: $source_rate > 0\ncapture_path: " << capturePath << "\n";
			AppendLineBlock(os, input);
			if (!scaling.empty())
			{
				os << "[vprenderer.scaling.soak]\nwhen: $source_rate > 0\n";
				AppendLineBlock(os, scaling);
			}
			if (!viewport.empty())
			{
				os << "[vprenderer.viewport.soak]\nwhen: $source_rate > 0\n";
				AppendLineBlock(os, viewport);
			}
			if (!color.empty())
			{
				os << "[vprenderer.color.soak]\nwhen: $source_rate > 0\n";
				AppendLineBlock(os, color);
			}
			if (!motion.empty())
			{
				os << "[vprenderer.motion.soak]\nwhen: $source_rate > 0\n";
				AppendLineBlock(os, motion);
			}
			if (!queue.empty())
			{
				os << "[queue.soak]\nwhen: $source_rate > 0\n";
				AppendLineBlock(os, queue);
			}
			if (!vpv.empty() || includeDefaultSkeleton)
			{
				os << "[vpv]\n";
				if (includeDefaultSkeleton)
				{
					if (vpv.find("resync_event:") == std::string::npos)
						os << "resync_event: on\n";
					if (vpv.find("frame_analysis_store:") == std::string::npos)
						os << "frame_analysis_store: on\n";
				}
				AppendLineBlock(os, vpv);
			}
			if (!skeleton.empty() || includeDefaultSkeleton)
			{
				os << "[vpv.skeleton]\n";
				if (!skeleton.empty())
				{
					AppendLineBlock(os, skeleton);
				}
				else
				{
					os << "analysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n";
				}
			}
			AppendLineBlock(os, extra);
			return os.str();
		}
	};

	// -------------------------------------------------------------------------
	// Wiring-Aware Module Probe Registry (Phase 11 — MUST-1 & DELTA-BLOCKER-1/2)
	// -------------------------------------------------------------------------
	enum class ProbeSignalKind
	{
		RealCinema,
		BandedGrain,
		TexturedGrain,
		SharpChromaEdge,
		HdrPq,
		DvTunnelR210,
		PanMotion,
		AnamorphicBox,
		ExtendedRangeTile,
		LimitedRangeCrush,
		DuplicateFrames
	};

	struct SoakModuleProbe
	{
		PipelineSlots::Id slotId = PipelineSlots::Id::Count;
		const char* slotName = "";
		bool isEntranceStage = false;
		SoakProfileSections sectionsOn;
		SoakProfileSections sectionsOff;
		ProbeSignalKind signal = ProbeSignalKind::RealCinema;
		bool deterministicRevert = true;
		bool needsLoopbackProjector = false;
		const char* activeProofNote = "";
	};

	inline SoakProfileSections MakeProbeSec(
		const char* input, const char* scaling = "", const char* viewport = "",
		const char* color = "", const char* motion = "", const char* queue = "",
		const char* vpv = "", const char* skeleton = "", const char* extra = "",
		const char* general = "")
	{
		SoakProfileSections s;
		s.general = general;
		s.base = "deband: off\n";
		const std::string inStr(input ? input : "");
		const std::string scStr(scaling ? scaling : "");
		s.input = (inStr.find("temporal_dither:") == std::string::npos)
			? (std::string("temporal_dither: off\n") + inStr)
			: inStr;
		s.scaling = (scStr.find("dithering:") == std::string::npos)
			? (std::string("dithering: off\n") + scStr)
			: scStr;
		s.viewport = viewport;
		s.color = color;
		s.motion = motion;
		s.queue = queue;
		s.vpv = vpv;
		s.skeleton = skeleton;
		s.extra = extra;
		return s;
	}

	inline const std::vector<SoakModuleProbe>& DefaultModuleProbes()
	{
		static const std::string kBarco0 = LoopbackBarcoProjectorSection(0, 0, 0);
		static const std::string kLedMeasureOnExtra =
			kBarco0 + "[led_drive.default]\nenabled: true\nmode: compensate\nled_highlight_grain_suppress: true\nled_floor: 100\n"
			"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
		static const std::string kLedCompOnExtra =
			kBarco0 + "[led_drive.default]\nenabled: true\nmode: compensate\nled_floor: 150\nhighlight_percentile: 90.0\n"
			"rate_min_down: 2000\nrate_max_down: 5000\nrate_min_up: 2000\nrate_max_up: 5000\nhighlight_release_ms: 0\n";
		static const std::string kLedOffExtra = "[led_drive.default]\nenabled: false\n";

		static const std::vector<SoakModuleProbe> kProbes = {
			{ PipelineSlots::Id::InputCapture, "input.capture", false,
				MakeProbeSec("capture_upload: early\ndv_tunnel_gpu_unpack: on\n"),
				MakeProbeSec("capture_upload: render\ndv_tunnel_gpu_unpack: off\n"),
				ProbeSignalKind::DvTunnelR210, true, false, "early upload + GPU unpack parity" },
			{ PipelineSlots::Id::InputSignal, "input.signal", false,
				MakeProbeSec("source_range: full\n", "", "", "", "", "", "hdr_inference: vp\nresync_event: on\n",
					"analysis_lane: off\n", "", "newlldv: true\n"),
				MakeProbeSec("source_range: limited\n", "", "", "", "", "", "hdr_inference: original\nresync_event: off\n",
					"analysis_lane: off\n", "", "newlldv: true\n"),
				ProbeSignalKind::LimitedRangeCrush, true, false, "renderer DLL hdr_inference parse/fingerprint + live source_range & resync_event" },
			{ PipelineSlots::Id::InputQueueTiming, "input.queue_timing", false,
				MakeProbeSec("pulldown_fixes: on\n", "", "", "", "", "target_latency_ms: 80\nlow_latency_path: off\n"),
				MakeProbeSec("pulldown_fixes: off\n", "", "", "", "", "target_latency_ms: 0\nlow_latency_path: on\n"),
				ProbeSignalKind::RealCinema, true, false, "queue depth & ExitLatencyMs budget delta on static signal" },
			{ PipelineSlots::Id::InputSourceAnalysis, "input.source_analysis", false,
				MakeProbeSec("source_resolution: auto\ncut_soft_reset: on\n", "", "", "", "", "", "",
					"analysis_lane: on\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n"),
				MakeProbeSec("source_resolution: native\ncut_soft_reset: off\n", "", "", "", "", "", "",
					"analysis_lane: off\nskeleton_gpu_gap: after_render\nanalysis_lane_chunk_us: 4000\n"),
				ProbeSignalKind::RealCinema, true, false, "source resolution & cut/fade analysis" },
			{ PipelineSlots::Id::MotionEstimation, "motion.estimation", false,
				MakeProbeSec("optical_flow: on\noptical_flow_global: on\nmotion_ahead_frames: 4\ndejudder_strength: 0.50\n"),
				MakeProbeSec("optical_flow: off\noptical_flow_global: off\ndejudder_strength: 0\n"),
				ProbeSignalKind::PanMotion, false, false, "NVOF + global camera model active on deterministic sinusoidal pan" },
			{ PipelineSlots::Id::ScalingRebase, "scaling.rebase", true,
				MakeProbeSec("source_resolution: 720\nrebase_kernel_match: on\n"),
				MakeProbeSec("source_resolution: native\n"),
				ProbeSignalKind::RealCinema, true, false, "720p rebase alters HF energy & status" },
			{ PipelineSlots::Id::RepairDeband, "repair.deband", true,
				MakeProbeSec("deband_vp: on\ndeband_vp_grain_guard: on\n"),
				MakeProbeSec("deband_vp: off\n"),
				ProbeSignalKind::BandedGrain, true, false, "staircase step reduction >= 45% + grain guard" },
			{ PipelineSlots::Id::ColourDmPre, "colour.dm_pre", false,
				MakeProbeSec("dv_post_decode_deband: auto\n"),
				MakeProbeSec("dv_post_decode_deband: off\n"),
				ProbeSignalKind::DvTunnelR210, true, false, "shallow PQ band smoothing inside active rect" },
			{ PipelineSlots::Id::RepairTextureRestore, "repair.texture_restore", true,
				MakeProbeSec("detail_pulse_stabilise: on\ntexture_restore: statistical\n"),
				MakeProbeSec("detail_pulse_stabilise: off\ntexture_restore: off\n"),
				ProbeSignalKind::TexturedGrain, true, false, "HF detail energy lift within cap" },
			{ PipelineSlots::Id::ScalingRoute4k, "scaling.route_4k", true,
				MakeProbeSec("upscale_route: always_4k\nupscale_sharp: lanczos3\n"),
				MakeProbeSec("upscale_route: off\n"),
				ProbeSignalKind::SharpChromaEdge, true, false, "pre-render 4K upscale acutance (wiring-gated)" },
			{ PipelineSlots::Id::ScalingChromaUpscale, "scaling.chroma_upscale", true,
				MakeProbeSec("", "chroma_upscale_vp: cfl\n"),
				MakeProbeSec("", "chroma_upscale_vp: off\n"),
				ProbeSignalKind::SharpChromaEdge, true, false, "CfL chroma edge sharpness (wiring-gated)" },
			{ PipelineSlots::Id::MotionConsumers, "motion.consumers", false,
				MakeProbeSec("dejudder_strength: 0.50\nocclusion_mask: on\ninterpolation: always\noptical_flow: on\n"),
				MakeProbeSec("dejudder_strength: 0\nocclusion_mask: off\ninterpolation: off\noptical_flow: off\n"),
				ProbeSignalKind::PanMotion, false, false, "interpolated subframe centroid shift > 1.0 px" },
			{ PipelineSlots::Id::ScalingGeometry, "scaling.geometry", false,
				MakeProbeSec("", "", "anamorphic_scale: 1.3333\nautomatic_crop: true\nblank_left: 48\nblank_bottom: 24\n"),
				MakeProbeSec("", "", "anamorphic_scale: 1.0\nautomatic_crop: false\nblank_left: 0\nblank_bottom: 0\n"),
				ProbeSignalKind::AnamorphicBox, true, false, "edge blanking exact 0 + 1.33x FWHM aspect" },
			{ PipelineSlots::Id::ScalingOutput, "scaling.output", false,
				MakeProbeSec("adaptive_downscale: on\nadaptive_grain_map: on\nadaptive_motion: on\n"),
				MakeProbeSec("adaptive_downscale: off\nadaptive_grain_map: off\nadaptive_motion: off\n"),
				ProbeSignalKind::RealCinema, true, false, "adaptive downscale edge acutance vs fixed Hermite" },
			{ PipelineSlots::Id::ColourDmCurve, "colour.dm_curve", false,
				MakeProbeSec("dv_tone_mapping: dolby_style\n"),
				MakeProbeSec("dv_tone_mapping: libplacebo\n"),
				ProbeSignalKind::DvTunnelR210, true, false, "dolby_style midtone/roll-off differs smoothly" },
			{ PipelineSlots::Id::ColourExtendedRange, "colour.extended_range", false,
				MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\n", "", "", "output_range: limited\n"),
				MakeProbeSec("preserve_extended_range: off\n", "", "", "output_range: limited\n"),
				ProbeSignalKind::ExtendedRangeTile, true, false, "BTB/WTW excursions preserved vs clipped on limited output" },
			{ PipelineSlots::Id::ColourSdrToneShape, "colour.sdr_tone_shape", false,
				MakeProbeSec("sdr_tone_shape: knee\nsdr_knee_start: 0.85\nsdr_contrast_recovery: 1.0\n"),
				MakeProbeSec("sdr_tone_shape: off\n"),
				ProbeSignalKind::ExtendedRangeTile, true, false, "smooth shoulder roll-off above 0.85, 0 BTB invert" },
			{ PipelineSlots::Id::ColourDmTrims, "colour.dm_trims", false,
				MakeProbeSec("dv_trims: on\n"),
				MakeProbeSec("dv_trims: off\n"),
				ProbeSignalKind::DvTunnelR210, true, false, "L2/L8 trim midtone shift, 0 NaN" },
			{ PipelineSlots::Id::ColourAppearance, "colour.appearance", false,
				MakeProbeSec("appearance: on\nappearance_room: living_lit\nappearance_strength: 0.90\nappearance_honour_l11: on\n"),
				MakeProbeSec("appearance: off\n"),
				ProbeSignalKind::HdrPq, true, false, "CAM16 monotonic shift without PQ nit collapse" },
			{ PipelineSlots::Id::DriveLedMeasure, "drive.led_measure", false,
				MakeProbeSec("adaptive_downscale: on\nadaptive_grain_map: on\n", "", "", "", "", "", "", "", kLedMeasureOnExtra.c_str()),
				MakeProbeSec("", "", "", "", "", "", "", "", kLedOffExtra.c_str()),
				ProbeSignalKind::RealCinema, true, true, "loopback barco_ascii LED measure drives picture gain > 1.30" },
			{ PipelineSlots::Id::DriveLedCompensation, "drive.led_compensation", false,
				MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n",
					"", "", "", "", "", "", "", kLedCompOnExtra.c_str()),
				MakeProbeSec("preserve_extended_range: on\nextended_range_more_cases: on\nfbo_float32: on\n",
					"", "", "", "", "", "", "", kLedOffExtra.c_str()),
				ProbeSignalKind::ExtendedRangeTile, true, true, "loopback barco_ascii LED compensation active + C0 at 1.0" },
			{ PipelineSlots::Id::OutputCalibrationLut, "output.calibration_lut", false,
				MakeProbeSec("dv_tone_mapping: dolby_style\ndv_trims: on\n", "", "", "", "", "", "calibration_lut_stage: libplacebo\n"),
				MakeProbeSec("dv_tone_mapping: dolby_style\ndv_trims: on\n", "", "", "", "", "", "calibration_lut_stage: auto\n"),
				ProbeSignalKind::DvTunnelR210, true, false, "live calibration_lut_stage relocation with .cube in [vprenderer.color.soak]" },
			{ PipelineSlots::Id::OutputDither, "output.dither", false,
				MakeProbeSec("temporal_dither: sigma_delta\n", "", "", "", "", "", "dither_need: auto\n"),
				MakeProbeSec("temporal_dither: off\n", "", "", "", "", "", "dither_need: off\n"),
				ProbeSignalKind::BandedGrain, true, false, "sigma_delta + dither_need modulation + VRAM release" },
			{ PipelineSlots::Id::OutputPresentation, "output.presentation", false,
				MakeProbeSec("render_ahead: on\nrepeat_render_reuse: on\n", "", "",
					"output_presentation: direct\ndiagnostic_vp_owned_dxgi_presenter: true\n"),
				MakeProbeSec("render_ahead: off\nrepeat_render_reuse: off\n", "", "",
					"output_presentation: direct\ndiagnostic_vp_owned_dxgi_presenter: true\n"),
				ProbeSignalKind::DuplicateFrames, true, false, "VP-owned direct render_ahead + fractional-cadence repeat_render_reuse bit-exact parity" }
		};
		return kProbes;
	}

	// -------------------------------------------------------------------------
	// Phase 13 Deterministic Seeded Chaos Scenario Generator (Pure CPU, std::mt19937_64)
	// -------------------------------------------------------------------------
	enum class ChaosFormat
	{
		P010 = 0,
		P210 = 1,
		R210DvTunnel = 2,
		BgraDvTunnel = 3,
		R12L = 4
	};

	enum class ChaosTransfer
	{
		Sdr709 = 0,
		Hdr10Pq = 1,
		Hlg2020 = 2,
		DvTunnel = 3
	};

	enum class ChaosAspect
	{
		Full16x9 = 0,
		Scope239 = 1,
		Pillar43 = 2,
		Uhd4k = 3
	};

	enum class ChaosEventKind
	{
		HardCut = 0,
		Fade = 1,
		AspectBarToggle = 2,
		ResolutionFormatSwitch = 3,
		SeekFlush = 4,
		BriefStall = 5,
		LateFrameBurst = 6,
		LiveSettingsToggle = 7,
		PathwayOriginalFlip = 8
	};

	struct ChaosEvent
	{
		int atFrame = 0;
		ChaosEventKind kind = ChaosEventKind::HardCut;
		int param = 0; // e.g., stall ms, fade steps, or sub-mode
	};

	// The gain-relevant settings the Phase 13 chaos plan writes (BuildConfigText) when the feature is on; the static
	// twin bar (DeriveStaticTwinLumaBar) is derived from these same values (SW-HARNESS item 1).
	constexpr double kChaosAppearanceStrength = 0.70;
	constexpr double kChaosSdrKneeStart = 0.85;
	constexpr int kChaosLedFloor = 120;
	constexpr int kChaosLedCeiling = 255;   // led_drive.led_ceiling default (README): the plan leaves it unset

	struct ChaosFeatureVector
	{
		bool analysisLane = true;
		bool debandVp = false;
		bool adaptiveDownscale = false;
		bool upscaleRoute4k = false;
		bool chromaCfl = false;
		bool dejudderOn = false;
		double dejudderStrength = 0.0;
		bool ditherNeedAuto = false;
		bool appearanceOn = false;
		bool appearanceLivingLit = false;
		bool sdrToneShape = false;
		bool dvDolbyStyle = false;
		bool dvTrims = false;
		bool ledDrive = false;
		bool renderAhead = false;
		bool liveOriginalToggle = false;
		// Wave A + Wave B randomized feature coverage
		std::string latencyMode = "standard";          // standard | avr_safe | games | competitive
		bool tdGamesMode = false;                      // off | on
		std::string grainSeparation = "off";           // off | auto | lean | minimal
		bool grainSepRepeatGateAuto = true;            // auto | off
		std::string outputDepth = "auto";              // auto | 8 | 10 | 12
		bool hdr10PlusAuto = false;                    // off | auto
		int tdLookaheadFrames = 4;                     // 4 | 6
		bool fastObjects = false;                      // off | on
		bool conditionalSidecarWhen = false;           // emits when: ${source_rate} > 50 in [vprenderer.*] & [queue.*]
	};

	inline const char* ChaosFormatName(ChaosFormat f)
	{
		switch (f)
		{
		case ChaosFormat::P010: return "P010";
		case ChaosFormat::P210: return "P210";
		case ChaosFormat::R210DvTunnel: return "R210_DV";
		case ChaosFormat::BgraDvTunnel: return "BGRA_DV";
		case ChaosFormat::R12L: return "R12L";
		}
		return "P010";
	}

	inline const char* ChaosTransferName(ChaosTransfer t)
	{
		switch (t)
		{
		case ChaosTransfer::Sdr709: return "SDR_709";
		case ChaosTransfer::Hdr10Pq: return "HDR10_PQ";
		case ChaosTransfer::Hlg2020: return "HLG_2020";
		case ChaosTransfer::DvTunnel: return "DV_TUNNEL";
		}
		return "SDR_709";
	}

	inline const char* ChaosAspectName(ChaosAspect a)
	{
		switch (a)
		{
		case ChaosAspect::Full16x9: return "16:9";
		case ChaosAspect::Scope239: return "2.39:1";
		case ChaosAspect::Pillar43: return "4:3";
		case ChaosAspect::Uhd4k: return "4K_16:9";
		}
		return "16:9";
	}

	inline const char* ChaosEventName(ChaosEventKind k)
	{
		switch (k)
		{
		case ChaosEventKind::HardCut: return "hard_cut";
		case ChaosEventKind::Fade: return "fade";
		case ChaosEventKind::AspectBarToggle: return "aspect_bar_toggle";
		case ChaosEventKind::ResolutionFormatSwitch: return "res_format_switch";
		case ChaosEventKind::SeekFlush: return "seek_flush";
		case ChaosEventKind::BriefStall: return "brief_stall";
		case ChaosEventKind::LateFrameBurst: return "late_frame_burst";
		case ChaosEventKind::LiveSettingsToggle: return "live_settings_toggle";
		case ChaosEventKind::PathwayOriginalFlip: return "pathway_original_flip";
		}
		return "hard_cut";
	}

	struct ChaosRunPlan
	{
		uint64_t seed = 0;
		uint64_t runIndex = 0;
		ChaosFormat format = ChaosFormat::P010;
		ChaosTransfer transfer = ChaosTransfer::Sdr709;
		ChaosAspect aspect = ChaosAspect::Full16x9;
		int width = 1920;
		int height = 1080;
		int windowWidth = 1920;
		int windowHeight = 1080;
		int rateNum = 24000;
		int rateDen = 1001;
		int totalFrames = 120;
		ChaosFeatureVector features;
		std::vector<ChaosEvent> events;

		std::string BuildConfigText(const std::string& capturePath = "gpu") const
		{
			SoakProfileSections sec;
			sec.base = "deband: off\n";
			sec.scaling = std::string("dithering: off\nchroma_upscale_vp: ") +
				(features.chromaCfl ? "cfl" : "off") + "\n";
			sec.viewport = std::string("automatic_crop: ") +
				((aspect == ChaosAspect::Scope239 || aspect == ChaosAspect::Pillar43) ? "true" : "false") + "\n";

			std::ostringstream in;
			in << "deband_vp: " << (features.debandVp ? "on" : "off") << "\n";
			in << "adaptive_downscale: " << (features.adaptiveDownscale ? "on" : "off") << "\n";
			in << "adaptive_grain_map: " << ((features.adaptiveDownscale || features.ledDrive) ? "on" : "off") << "\n";
			in << "upscale_route: " << (features.upscaleRoute4k ? "always_4k" : "off") << "\n";
			if (features.dejudderOn)
			{
				in << "optical_flow: on\n"
				   << "optical_flow_global: on\n"
				   << "dejudder_strength: " << std::fixed << std::setprecision(2) << features.dejudderStrength << "\n";
			}
			else
			{
				in << "optical_flow: off\n"
				   << "dejudder_strength: 0\n";
			}
			in << "temporal_dither: " << (features.ditherNeedAuto ? "sigma_delta" : "off") << "\n";
			in << "appearance: " << (features.appearanceOn ? "on" : "off") << "\n";
			if (features.appearanceOn)
			{
				in << "appearance_room: " << (features.appearanceLivingLit ? "living_lit" : "cinema") << "\n"
				   << "appearance_strength: " << std::fixed << std::setprecision(2) << kChaosAppearanceStrength << "\n";
			}
			in << "sdr_tone_shape: " << (features.sdrToneShape ? "knee" : "off") << "\n";
			if (features.sdrToneShape)
				in << "sdr_knee_start: " << std::fixed << std::setprecision(2) << kChaosSdrKneeStart << "\nsdr_contrast_recovery: 0.80\n";
			in << "dv_tone_mapping: " << (features.dvDolbyStyle ? "dolby_style" : "libplacebo") << "\n";
			in << "dv_trims: " << (features.dvTrims ? "on" : "off") << "\n";
			in << "render_ahead: " << (features.renderAhead ? "on" : "off") << "\n";
			in << "preserve_extended_range: on\n";
			// Wave A + Wave B live config keys
			in << "latency_mode: " << (features.latencyMode.empty() ? std::string("standard") : features.latencyMode) << "\n";
			in << "td_games_mode: " << (features.tdGamesMode ? "on" : "off") << "\n";
			in << "td_lookahead_frames: " << (features.tdLookaheadFrames == 6 ? 6 : 4) << "\n";
			in << "grain_separation: " << (features.grainSeparation.empty() ? std::string("off") : features.grainSeparation) << "\n";
			in << "grain_sep_repeat_gate: " << (features.grainSepRepeatGateAuto ? "auto" : "off") << "\n";
			in << "output_depth: " << (features.outputDepth.empty() ? std::string("auto") : features.outputDepth) << "\n";
			in << "hdr10_plus: " << (features.hdr10PlusAuto ? "auto" : "off") << "\n";
			in << "fast_objects: " << (features.fastObjects ? "on" : "off") << "\n";
			sec.input = in.str();

			if (features.ledDrive)
			{
				sec.extra = LoopbackBarcoProjectorSection(0, 0, 0) +
					"[led_drive.default]\nenabled: true\nmode: compensate\nled_floor: " + std::to_string(kChaosLedFloor) + "\n";
			}
			if (features.conditionalSidecarWhen)
			{
				sec.extra +=
					"[vprenderer.input.highrate]\nwhen: ${source_rate} > 50\nlatency_mode: games\ntd_games_mode: on\n"
					"[queue.highrate]\nwhen: ${source_rate} > 50\nlow_latency_path: on\n";
			}

			std::ostringstream vpv;
			vpv << "resync_event: on\n"
			    << "frame_analysis_store: on\n"
			    << "dither_need: " << (features.ditherNeedAuto ? "auto" : "off") << "\n"
			    << "pipeline_original_pathway: off\n";
			sec.vpv = vpv.str();

			std::ostringstream skel;
			skel << "analysis_lane: " << (features.analysisLane ? "on" : "off") << "\n"
			     << "skeleton_gpu_gap: after_render\n"
			     << "analysis_lane_chunk_us: 4000\n";
			sec.skeleton = skel.str();

			return sec.Build(capturePath, false);
		}

		std::string ToManifestJson() const
		{
			std::ostringstream j;
			j << "{\n"
			  << "  \"seed\": " << seed << ",\n"
			  << "  \"run_index\": " << runIndex << ",\n"
			  << "  \"format\": \"" << ChaosFormatName(format) << "\",\n"
			  << "  \"transfer\": \"" << ChaosTransferName(transfer) << "\",\n"
			  << "  \"aspect\": \"" << ChaosAspectName(aspect) << "\",\n"
			  << "  \"width\": " << width << ",\n"
			  << "  \"height\": " << height << ",\n"
			  << "  \"window_width\": " << windowWidth << ",\n"
			  << "  \"window_height\": " << windowHeight << ",\n"
			  << "  \"rate_num\": " << rateNum << ",\n"
			  << "  \"rate_den\": " << rateDen << ",\n"
			  << "  \"total_frames\": " << totalFrames << ",\n"
			  << "  \"features\": {\n"
			  << "    \"analysis_lane\": " << (features.analysisLane ? "true" : "false") << ",\n"
			  << "    \"deband_vp\": " << (features.debandVp ? "true" : "false") << ",\n"
			  << "    \"adaptive_downscale\": " << (features.adaptiveDownscale ? "true" : "false") << ",\n"
			  << "    \"upscale_route_4k\": " << (features.upscaleRoute4k ? "true" : "false") << ",\n"
			  << "    \"chroma_cfl\": " << (features.chromaCfl ? "true" : "false") << ",\n"
			  << "    \"dejudder_on\": " << (features.dejudderOn ? "true" : "false") << ",\n"
			  << "    \"dejudder_strength\": " << std::fixed << std::setprecision(2) << features.dejudderStrength << ",\n"
			  << "    \"dither_need_auto\": " << (features.ditherNeedAuto ? "true" : "false") << ",\n"
			  << "    \"appearance_on\": " << (features.appearanceOn ? "true" : "false") << ",\n"
			  << "    \"appearance_living_lit\": " << (features.appearanceLivingLit ? "true" : "false") << ",\n"
			  << "    \"sdr_tone_shape\": " << (features.sdrToneShape ? "true" : "false") << ",\n"
			  << "    \"dv_dolby_style\": " << (features.dvDolbyStyle ? "true" : "false") << ",\n"
			  << "    \"dv_trims\": " << (features.dvTrims ? "true" : "false") << ",\n"
			  << "    \"led_drive\": " << (features.ledDrive ? "true" : "false") << ",\n"
			  << "    \"render_ahead\": " << (features.renderAhead ? "true" : "false") << ",\n"
			  << "    \"live_original_toggle\": " << (features.liveOriginalToggle ? "true" : "false") << ",\n"
			  << "    \"latency_mode\": \"" << features.latencyMode << "\",\n"
			  << "    \"td_games_mode\": " << (features.tdGamesMode ? "true" : "false") << ",\n"
			  << "    \"grain_separation\": \"" << features.grainSeparation << "\",\n"
			  << "    \"grain_sep_repeat_gate\": \"" << (features.grainSepRepeatGateAuto ? "auto" : "off") << "\",\n"
			  << "    \"output_depth\": \"" << features.outputDepth << "\",\n"
			  << "    \"hdr10_plus\": \"" << (features.hdr10PlusAuto ? "auto" : "off") << "\",\n"
			  << "    \"td_lookahead_frames\": " << features.tdLookaheadFrames << ",\n"
			  << "    \"fast_objects\": " << (features.fastObjects ? "true" : "false") << ",\n"
			  << "    \"conditional_sidecar_when\": " << (features.conditionalSidecarWhen ? "true" : "false") << "\n"
			  << "  },\n"
			  << "  \"events\": [\n";
			for (size_t i = 0; i < events.size(); ++i)
			{
				j << "    { \"at_frame\": " << events[i].atFrame
				  << ", \"kind\": \"" << ChaosEventName(events[i].kind)
				  << "\", \"param\": " << events[i].param << " }"
				  << (i + 1 < events.size() ? "," : "") << "\n";
			}
			j << "  ]\n}\n";
			return j.str();
		}
	};

	// SplitMix64 mixing so adjacent (seed, runIndex) pairs produce statistically independent streams.
	inline uint64_t MixSeed64(uint64_t seed, uint64_t runIndex)
	{
		uint64_t z = seed ^ (runIndex * 0x9E3779B97F4A7C15ULL + 0xBF58476D1CE4E5B9ULL);
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31);
	}

	inline ChaosRunPlan GenerateChaosRunPlan(uint64_t seed, uint64_t runIndex)
	{
		ChaosRunPlan p;
		p.seed = seed;
		p.runIndex = runIndex;
		std::mt19937_64 rng(MixSeed64(seed, runIndex));

		auto coin = [&](double probTrue) -> bool {
			return (static_cast<double>(rng() >> 11) * (1.0 / 9007199254740992.0)) < probTrue;
		};
		auto pickInt = [&](int lo, int hi) -> int {
			return lo + static_cast<int>(rng() % static_cast<uint64_t>(hi - lo + 1));
		};

		// 1. Format & transfer (enforcing valid combinations: DV tunnel strictly R210 or BGRA_8BIT!)
		p.format = static_cast<ChaosFormat>(pickInt(0, 4));
		if (p.format == ChaosFormat::R210DvTunnel || p.format == ChaosFormat::BgraDvTunnel)
		{
			p.transfer = ChaosTransfer::DvTunnel;
		}
		else
		{
			p.transfer = static_cast<ChaosTransfer>(pickInt(0, 2)); // Sdr709, Hdr10Pq, Hlg2020
		}

		// 2. Aspect & resolution (R12L / DV kept at 1080p for rapid multi-run turnaround; P010/P210 include 4K)
		if (p.format == ChaosFormat::P010 || p.format == ChaosFormat::P210)
			p.aspect = static_cast<ChaosAspect>(pickInt(0, 3));
		else
			p.aspect = static_cast<ChaosAspect>(pickInt(0, 2));

		if (p.aspect == ChaosAspect::Uhd4k)
		{
			p.width = 3840;
			p.height = 2160;
			const int winChoice = pickInt(0, 2);
			if (winChoice == 0) { p.windowWidth = 1920; p.windowHeight = 1080; }
			else if (winChoice == 1) { p.windowWidth = 1280; p.windowHeight = 720; }
			else { p.windowWidth = 2561; p.windowHeight = 1441; }
		}
		else
		{
			p.width = 1920;
			p.height = 1080;
			const int winChoice = pickInt(0, 2);
			if (winChoice == 0) { p.windowWidth = 1920; p.windowHeight = 1080; }
			else if (winChoice == 1) { p.windowWidth = 1280; p.windowHeight = 720; }
			else { p.windowWidth = 2561; p.windowHeight = 1441; }
		}

		// 3. Cadence rotation: 23.976, 24, 25, 29.97, 50, 59.94, 60 Hz
		static const std::array<std::pair<int, int>, 7> kRates = { {
			{ 24000, 1001 }, { 24, 1 }, { 25, 1 }, { 30000, 1001 }, { 50, 1 }, { 60000, 1001 }, { 60, 1 }
		} };
		const auto& rate = kRates[static_cast<size_t>(pickInt(0, 6))];
		p.rateNum = rate.first;
		p.rateDen = rate.second;
		p.totalFrames = pickInt(90, 180);

		// 4. Valid randomized VP-V feature vector
		p.features.analysisLane = coin(0.80);
		p.features.debandVp = coin(0.65);
		p.features.adaptiveDownscale = coin(0.55);
		p.features.upscaleRoute4k = coin(0.45);
		p.features.chromaCfl = coin(0.35);
		p.features.dejudderOn = coin(0.50);
		p.features.dejudderStrength = p.features.dejudderOn ? (0.20 + 0.15 * static_cast<double>(pickInt(0, 3))) : 0.0;
		p.features.ditherNeedAuto = p.features.analysisLane && coin(0.55);
		p.features.appearanceOn = coin(0.55);
		p.features.appearanceLivingLit = p.features.appearanceOn && coin(0.60);
		p.features.sdrToneShape = (p.transfer == ChaosTransfer::Sdr709) && coin(0.50);
		p.features.dvDolbyStyle = (p.transfer == ChaosTransfer::DvTunnel) && coin(0.75);
		p.features.dvTrims = (p.transfer == ChaosTransfer::DvTunnel) && coin(0.75);
		p.features.ledDrive = coin(0.40);
		if (p.features.ledDrive)
		{
			// MUST-4: downscale target ensures Stage-8 grainMap is populated for LED measurement.
			p.features.adaptiveDownscale = true;
			p.windowWidth = 1280;
			p.windowHeight = 720;
		}
		p.features.renderAhead = coin(0.45);
		p.features.liveOriginalToggle = coin(0.45);
		// Wave A + Wave B randomized feature coverage
		static const char* const kLatencyModes[4] = { "standard", "avr_safe", "games", "competitive" };
		p.features.latencyMode = kLatencyModes[pickInt(0, 3)];
		p.features.tdGamesMode = coin(0.45);
		static const char* const kGrainSepModes[4] = { "off", "auto", "lean", "minimal" };
		p.features.grainSeparation = kGrainSepModes[pickInt(0, 3)];
		p.features.grainSepRepeatGateAuto = coin(0.75);
		static const char* const kOutputDepths[4] = { "auto", "8", "10", "12" };
		p.features.outputDepth = kOutputDepths[pickInt(0, 3)];
		p.features.hdr10PlusAuto = coin(0.50);
		p.features.tdLookaheadFrames = coin(0.50) ? 6 : 4;
		p.features.fastObjects = coin(0.45);
		p.features.conditionalSidecarWhen = coin(0.50);

		// 5. Randomized mid-stream event timeline (starts >= frame 20 so f=12 pre-chaos capture never races ResizeWindow)
		const int eventCount = pickInt(3, 6);
		for (int i = 0; i < eventCount; ++i)
		{
			ChaosEvent ev;
			const int span = (std::max)(12, (p.totalFrames - 34) / eventCount);
			ev.atFrame = 20 + i * span + pickInt(0, (std::max)(1, span / 2));
			if (ev.atFrame >= p.totalFrames - 8)
				ev.atFrame = p.totalFrames - 8;
			ev.kind = static_cast<ChaosEventKind>(pickInt(0, 8));
			if (ev.kind == ChaosEventKind::BriefStall)
				ev.param = pickInt(1, 3) * 150; // 150..450 ms stall
			else if (ev.kind == ChaosEventKind::LateFrameBurst)
				ev.param = pickInt(2, 5);
			else
				ev.param = pickInt(0, 3);
			p.events.push_back(ev);
		}
		if (p.features.liveOriginalToggle)
		{
			ChaosEvent flip;
			flip.atFrame = p.totalFrames / 2;
			flip.kind = ChaosEventKind::PathwayOriginalFlip;
			flip.param = 1;
			p.events.push_back(flip);
		}
		std::sort(p.events.begin(), p.events.end(),
			[](const ChaosEvent& a, const ChaosEvent& b) { return a.atFrame < b.atFrame; });
		return p;
	}

	// -------------------------------------------------------------------------
	// SW-HARNESS item 1 (audit S07 S8): Phase 13's static all-features-off twin bar, derived per run
	// -------------------------------------------------------------------------
	// Replaces the fixed "active within 0.30x..2.50x of the twin + 20 codes". Domain: the mean 10-bit luma code of the
	// same mid ROI in the active capture and in its all-off twin, as signal above the output's black code normalised to
	// the black..white span: x = (mean - black) / (white - black). Each enabled feature bounds x_out by its stated
	// maximum effect; the bounds hold pixel-wise, and Jensen's inequality carries them to the ROI mean (x^E with E >= 1
	// is convex, so mean(x^E) >= mean(x)^E; x^(1/E) is concave, so mean(x^(1/E)) <= mean(x)^(1/E)):
	//  - mean-preserving features (deband_vp, adaptive_downscale and upscale routes, CfL chroma, de-judder on a static
	//    frame, dither, render-ahead, analysis lane): normalised resampling kernels and zero-mean dither keep the mean;
	//    no term beyond the tolerance;
	//  - sdr_tone_shape knee (docs/BUILD-STATUS.md row 13: white kept, a soft knee into it, never an inverse tone map;
	//    contrast recovery returns towards the input, never above it): x_out in [k x, x], k = kChaosSdrKneeStart;
	//    k applied directly to the code is conservative (a linear k is k^(1/2.2) >= k in the code);
	//  - appearance (CAM16, room presets = CIE surrounds, Cam16.h): lightness J = 100 (A/Aw)^(c z), so a surround
	//    change scales the exponent by at most c_average / c_dark, the widest pair of the published surrounds; at
	//    appearance_strength s the exponent moves by at most E = 1 + s (c_average / c_dark - 1): x_out in
	//    [x^E, x^(1/E)] (the level term FL ~ La^(1/3) is in the compression's power region at screen levels, so it adds
	//    no exponent of its own);
	//  - led_drive compensate: a linear picture gain G, G <= led_ceiling / led_floor (the light never goes below the
	//    floor the plan writes while the picture is not black) or the leg's own reported gain, whichever is larger;
	//    G >= min(1, reported). In code G^(1/2): exponent 1/2 is the steepest code response of the output transfers
	//    (gamma 2.2 / 2.4, PQ at mid grey, HLG's square-root segment), so it bounds them all.
	// Composition: the upper bound applies the gains outside the exponent (g x^(1/E) >= (g x)^(1/E) for g >= 1), the
	// lower bound inside it ((c x)^E <= c x^E for c <= 1), so the order the renderer applies them in cannot escape.
	// Tolerance (codes, absolute): two independently rendered captures, each rounded to integer codes (+-0.5) and each
	// with a zero-mean dither whose ROI mean is within +-0.5 code: 2 x (0.5 + 0.5) = 2 codes, plus 1 code for strip
	// patch edges inside the ROI where different kernels ring in opposite directions: 3 codes.
	constexpr double kStaticTwinToleranceCodes = 3.0;

	struct StaticTwinLumaBar
	{
		double twinSignal = 0.0;   // x of the twin
		double exponent = 1.0;     // E
		double gainLowCode = 1.0;  // combined lower code factor before the exponent
		double gainHighCode = 1.0; // combined upper code factor
		double minCode = 0.0;      // allowed active mean, codes
		double maxCode = 0.0;
		bool valid = false;        // false: the twin itself is not a picture (at or below black + tolerance)
		std::string derivation;

		bool Contains(double activeMeanCode) const
		{
			return valid && activeMeanCode >= minCode && activeMeanCode <= maxCode;
		}
	};

	inline StaticTwinLumaBar DeriveStaticTwinLumaBar(double twinMeanCode, double blackCode, double whiteCode,
		const ChaosFeatureVector& features, double reportedLedGain)
	{
		StaticTwinLumaBar bar;
		const double span = whiteCode - blackCode;
		if (!(span > 0.0) || !(twinMeanCode > blackCode + kStaticTwinToleranceCodes))
		{
			bar.derivation = "twin mean " + std::to_string(twinMeanCode) + " is not above black " + std::to_string(blackCode) +
				" + tolerance (the all-off twin itself collapsed)";
			return bar;
		}
		bar.valid = true;
		bar.twinSignal = (std::min)(1.0, (twinMeanCode - blackCode) / span);
		if (features.appearanceOn)
			bar.exponent = 1.0 + kChaosAppearanceStrength * (Cam16::kSurroundAverage.c / Cam16::kSurroundDark.c - 1.0);
		double lowFactor = 1.0;
		double highFactor = 1.0;
		if (features.sdrToneShape)
			lowFactor *= kChaosSdrKneeStart;
		if (features.ledDrive)
		{
			const double reported = (reportedLedGain > 0.0 && std::isfinite(reportedLedGain)) ? reportedLedGain : 1.0;
			const double gainHigh = (std::max)(static_cast<double>(kChaosLedCeiling) / static_cast<double>(kChaosLedFloor), reported);
			const double gainLow = (std::min)(1.0, reported);
			highFactor *= std::sqrt(gainHigh);
			lowFactor *= std::sqrt(gainLow);
		}
		bar.gainLowCode = lowFactor;
		bar.gainHighCode = highFactor;
		const double xLow = std::pow(lowFactor * bar.twinSignal, bar.exponent);
		const double xHigh = (std::min)(1.0, highFactor * std::pow(bar.twinSignal, 1.0 / bar.exponent));
		bar.minCode = blackCode + xLow * span - kStaticTwinToleranceCodes;
		bar.maxCode = blackCode + xHigh * span + kStaticTwinToleranceCodes;
		std::ostringstream d;
		d << std::fixed << std::setprecision(3) << "x_twin=" << bar.twinSignal << " E=" << bar.exponent
		  << " low=" << lowFactor << " high=" << highFactor << " allowed=[" << bar.minCode << ", " << bar.maxCode << "] codes";
		bar.derivation = d.str();
		return bar;
	}
}
