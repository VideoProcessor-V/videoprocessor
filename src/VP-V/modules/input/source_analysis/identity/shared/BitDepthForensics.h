// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace SourceIdentity
{
namespace Forensics
{
	constexpr double kPi = 3.14159265358979323846;

	enum class BitDepthOrigin : uint8_t
	{
		Unknown = 0,
		NativeContainer = 1,
		EightBitZeroPad = 2,      // D1: x8 << 2 (period 4.0, phase 0)
		EightBitMsbRep = 3,       // D2a: (x8 << 2) | (x8 >> 6) (period 4.0, quadrant +90 deg shift)
		EightBitUnorm = 4,        // D2b: Expand8To10 round(x8 * 1023 / 255) (period 1023/255)
		EightBitRangeScaled = 5,  // D3a-d: rational full <-> limited range remap
		EightBitRgbMatrixed = 6,  // D4: 8-bit R'G'B' matrixed to 10-bit YCbCr
		EightBitDithered = 7,     // D5a/b: pre-8-bit or <= 2-LSB 10-bit dithered 8-bit
		EightBitUpscaled = 8,     // D6: spatially upscaled 8-bit verified in latent descale domain
		EightBitReencoded = 9     // D7: 8-bit source re-encoded in 10-bit H.264/HEVC/AV1
	};

	inline const char* BitDepthOriginText(BitDepthOrigin o)
	{
		switch (o)
		{
		case BitDepthOrigin::NativeContainer: return "native container";
		case BitDepthOrigin::EightBitZeroPad: return "8-bit zero-padded";
		case BitDepthOrigin::EightBitMsbRep: return "8-bit MSB-replicated";
		case BitDepthOrigin::EightBitUnorm: return "8-bit UNORM full-scale";
		case BitDepthOrigin::EightBitRangeScaled: return "8-bit range-scaled";
		case BitDepthOrigin::EightBitRgbMatrixed: return "8-bit RGB-matrixed";
		case BitDepthOrigin::EightBitDithered: return "8-bit dithered";
		case BitDepthOrigin::EightBitUpscaled: return "8-bit upscaled";
		case BitDepthOrigin::EightBitReencoded: return "8-bit re-encoded in 10-bit codec";
		default: return "acquiring forensic lock";
		}
	}

	// Family-wise significance alpha = 1e-6 across M = 7 physical comb hypotheses:
	//   T_comb = -2 * ln(1e-6 / 7) = 2 * ln(7e6) = 31.5228414
	constexpr int kCombHypothesisCount = 7;
	constexpr double kCombAlpha = 1e-6;
	inline double DerivedCombThreshold()
	{
		return -2.0 * std::log(kCombAlpha / static_cast<double>(kCombHypothesisCount));
	}
	// Cauchy-Schwarz minimum effective occupied tonal rungs: ceil(T_comb / 2) = 16.
	constexpr double kMinEffectiveRungs = 16.0;

	// One-sided chi^2_1 threshold at alpha = 1e-6 (Phi^{-1}(1 - 1e-6)^2 = 4.753424^2 = 22.59504).
	constexpr double kSmoothStepChi2Threshold = 22.59504;
	// Pearson chi^2_{df=9} threshold at alpha = 1e-6 for 4x4 MSB-quadrant vs LSB contingency.
	constexpr double kMsbLsbChi2Threshold = 45.9754;

	struct CombBankResult
	{
		bool informative = false;          // N_eff >= 16 non-rail rungs
		bool detected = false;             // maxRCal > T_comb
		int bestHypothesis = -1;           // 0..6
		double maxRCal = 0.0;              // calibrated chi^2_2 Rayleigh statistic (E[H0] = 2.0)
		double rCal[kCombHypothesisCount] = {};
		double quantStepCodes = 1.0;       // physical step on 10-bit axis (e.g. 4.0, 4.0118, 3.4353, 4.6712)
		double broadenSigmaCodes = 0.0;    // estimated post-8-bit Gaussian/dither sigma_c in 10-bit codes
		double effectiveRungs = 0.0;       // Kish effective occupied code rungs
		BitDepthOrigin origin = BitDepthOrigin::Unknown;
		const char* reason = "unmeasured";
	};

	struct SmoothLatticeInput
	{
		// Counts of horizontal 1st-difference magnitudes d1 = |I(x+1, y) - I(x, y)| in {1..8} (10-bit axis codes)
		// gated strictly by disjoint-row vertical smoothness |I(x, y+1) - I(x, y-1)| <= 4 && |I(x+1, y+1) - I(x+1, y-1)| <= 4
		// (zero shared pixels with row y, preventing selection bias under arbitrary-sigma noise or film grain).
		uint64_t d1Counts[8] = {};
		// 4x4 contingency table C[q][r] of non-rail active pixels: q = (code10 >> 8) in 0..3, r = (code10 & 3) in 0..3.
		uint64_t msbLsbTable[4][4] = {};
	};

	struct SmoothLatticeResult
	{
		bool stepInformative = false;      // N_S >= 100
		bool stepDetected = false;         // dStepEff > 22.59504
		double smallStepShare = 0.0;       // N_12 / (N_12 + N_345)
		double dStepEff = 0.0;             // correlation-adjusted (1/4) KL binomial deviance vs p0 = 0.40
		bool msbLsbInformative = false;    // >= 2 quadrants with >= 64 samples
		bool msbRepDetected = false;       // chi2MsbLsb > 45.9754 && diagShare > 0.55
		double chi2MsbLsb = 0.0;
		double diagShare = 0.0;
	};

	// Exact 7-tap boxcar high-pass transfer variance calibration factor:
	//   H_hp(w) = 1 - sin(3.5 w) / (7 sin(0.5 w)),  ||h_hp||_2^2 = 6/7  =>  gamma(w) = (7/6) * H_hp(w)^2.
	inline double HighPass7Calibration(double omega)
	{
		const double halfW = 0.5 * omega;
		const double s = std::sin(halfW);
		if (std::fabs(s) < 1e-12)
			return 0.0;
		const double h = 1.0 - std::sin(3.5 * omega) / (7.0 * s);
		return (7.0 / 6.0) * h * h;
	}

	// Evaluates the 7-hypothesis characteristic-function comb bank on a 1024-bin 10-bit-axis histogram
	// (for 12-bit DV Q6 taps with 4096 native bins, collapse 4:1 to the 10-bit axis or pass bins=4096 with axisScale=4).
	inline CombBankResult EvaluateCombBank(const uint32_t* hist, size_t numBins = 1024, int axisScale = 1)
	{
		CombBankResult res;
		if (hist == nullptr || numBins < 64 || axisScale < 1)
		{
			res.reason = "invalid histogram";
			return res;
		}
		const double scale = static_cast<double>(axisScale);
		std::array<double, 4096> wBuf{};
		const size_t L = (std::min)(numBins, wBuf.size());

		// Zero exact digital clipping / studio rails so letterbox remnants or clipped highlights never act as Dirac spikes.
		double sumW = 0.0;
		double sumW2 = 0.0;
		for (size_t c = 0; c < L; ++c)
		{
			const size_t c10 = c / static_cast<size_t>(axisScale);
			const bool isRail = (c == 0) || (c + 1 == L) ||
				(c % static_cast<size_t>(axisScale) == 0 && (c10 == 16 || c10 == 64 || c10 == 940 || c10 == 1023));
			const double w = isRail ? 0.0 : std::log1p(static_cast<double>(hist[c]));
			wBuf[c] = w;
			sumW += w;
			sumW2 += w * w;
		}

		res.effectiveRungs = (sumW2 > 1e-12) ? ((sumW * sumW) / sumW2) : 0.0;
		if (res.effectiveRungs < kMinEffectiveRungs)
		{
			res.reason = "abstain (insufficient tonal rungs N_eff < 16)";
			return res;
		}
		res.informative = true;

		// Symmetric zero-phase 7-tap boxcar high-pass filter on [3, L - 4].
		std::array<double, 4096> hp{};
		double hpEnergy = 0.0;
		for (size_t c = 3; c + 3 < L; ++c)
		{
			const double box = (wBuf[c - 3] + wBuf[c - 2] + wBuf[c - 1] + wBuf[c] +
			                    wBuf[c + 1] + wBuf[c + 2] + wBuf[c + 3]) / 7.0;
			const double v = wBuf[c] - box;
			hp[c] = v;
			hpEnergy += v * v;
		}
		if (!(hpEnergy > 1e-12))
		{
			res.reason = "abstain (zero high-pass histogram energy)";
			return res;
		}

		// Exact derived 8-bit-in-10-bit step periods (scaled by axisScale when evaluating 12-bit 4096-bin histograms):
		const double periods[kCombHypothesisCount] = {
			4.0 * scale,                      // m=0: D1 Zero-padded x8 << 2
			4.0 * scale,                      // m=1: D2a Hardware MSB-rep (x8 << 2) | (x8 >> 6) with quadrant de-rotation
			(1023.0 / 255.0) * scale,         // m=2: D2b Expand8To10 UNORM round(1023 * x8 / 255)
			(876.0 / 255.0) * scale,          // m=3: D3a Full-8 [0..255] -> Limited-10 [64..940] direct
			(3504.0 / 1023.0) * scale,        // m=4: D3b Shift-10 (4*x8) -> FullLumaToLimited (876/1023)
			(1023.0 / 219.0) * scale,         // m=5: D3c Limited-8 [16..235] -> Full-10 [0..1023] direct
			(1020.0 / 219.0) * scale          // m=6: D3d Limited-8 -> Full-8 -> Shift-10
		};

		const BitDepthOrigin origins[kCombHypothesisCount] = {
			BitDepthOrigin::EightBitZeroPad,
			BitDepthOrigin::EightBitMsbRep,
			BitDepthOrigin::EightBitUnorm,
			BitDepthOrigin::EightBitRangeScaled,
			BitDepthOrigin::EightBitRangeScaled,
			BitDepthOrigin::EightBitRangeScaled,
			BitDepthOrigin::EightBitRangeScaled
		};

		double bestAmp1 = 0.0;
		for (int m = 0; m < kCombHypothesisCount; ++m)
		{
			const double omega = (2.0 * kPi) / periods[m];
			const double gamma = HighPass7Calibration(omega);
			if (!(gamma > 1e-9))
				continue;

			double re = 0.0;
			double im = 0.0;
			for (size_t c = 3; c + 3 < L; ++c)
			{
				const double v = hp[c];
				const double ang = omega * static_cast<double>(c);
				double cs = std::cos(ang);
				double sn = std::sin(ang);
				if (m == 1)
				{
					// Exact quadrant de-rotation rho_1(c) = (-i)^q where q = floor(c / (256 * axisScale)) & 3:
					//   q=0: *1 -> (cs, sn)
					//   q=1: *(-i) -> (sn, -cs)
					//   q=2: *(-1) -> (-cs, -sn)
					//   q=3: *(+i) -> (-sn, cs)
					const size_t q = (c / (256u * static_cast<size_t>(axisScale))) & 3u;
					if (q == 1u) { const double t = cs; cs = sn; sn = -t; }
					else if (q == 2u) { cs = -cs; sn = -sn; }
					else if (q == 3u) { const double t = cs; cs = -sn; sn = t; }
				}
				re += v * cs;
				im += v * sn;
			}
			const double mag2 = re * re + im * im;
			const double rCal = (2.0 * mag2) / (gamma * hpEnergy);
			res.rCal[m] = rCal;
			if (rCal > res.maxRCal)
			{
				res.maxRCal = rCal;
				res.bestHypothesis = m;
				bestAmp1 = std::sqrt(mag2 / gamma);
			}
		}

		const double thr = DerivedCombThreshold();
		if (res.bestHypothesis >= 0 && res.maxRCal > thr)
		{
			res.detected = true;
			const int m = res.bestHypothesis;
			res.quantStepCodes = periods[m] / scale; // always expressed on VP-V's 10-bit reference axis
			res.origin = origins[m];

			// 2nd-harmonic attenuation probe at 2 * omega_m to distinguish clean 8-bit from dithered/re-encoded 8-bit:
			//   |Phi(w)| / |Phi(2w)| = exp(+1.5 * w^2 * sigma_c^2)  =>  sigma_c = sqrt((2 / (3 w^2)) * ln(A1 / A2)).
			const double omega1 = (2.0 * kPi) / periods[m];
			const double omega2 = 2.0 * omega1;
			const double gamma2 = HighPass7Calibration(omega2);
			if (omega2 < 1.95 * kPi && gamma2 > 1e-6 && bestAmp1 > 1e-9)
			{
				double re2 = 0.0, im2 = 0.0;
				for (size_t c = 3; c + 3 < L; ++c)
				{
					const double v = hp[c];
					const double ang2 = omega2 * static_cast<double>(c);
					double cs2 = std::cos(ang2);
					double sn2 = std::sin(ang2);
					if (m == 1)
					{
						// (-i)^(2q) = (-1)^q
						const size_t q = (c / (256u * static_cast<size_t>(axisScale))) & 3u;
						if ((q & 1u) != 0u) { cs2 = -cs2; sn2 = -sn2; }
					}
					re2 += v * cs2;
					im2 += v * sn2;
				}
				const double amp2 = std::sqrt((re2 * re2 + im2 * im2) / gamma2);
				if (amp2 > 1e-6 && bestAmp1 > amp2)
				{
					const double varC = (2.0 / (3.0 * omega1 * omega1)) * std::log(bestAmp1 / amp2);
					res.broadenSigmaCodes = (varC > 0.0) ? (std::sqrt(varC) / scale) : 0.0;
				}
				else if (amp2 <= 1e-6 && gamma2 > 0.05 && res.effectiveRungs >= 32.0)
				{
					res.broadenSigmaCodes = 1.0;
				}
			}
			if (res.broadenSigmaCodes >= 0.35)
				res.origin = BitDepthOrigin::EightBitReencoded;
			res.reason = "8-bit comb lock";
		}
		else
		{
			res.origin = BitDepthOrigin::NativeContainer;
			res.quantStepCodes = 1.0 / scale;
			res.reason = "no 8-bit comb peak";
			if (axisScale == 4)
			{
				// Probe 10-bit-in-12-bit period-4 comb variants (zero-pad/dither, MSB-rep with quadrant de-rotation, UNORM):
				const double periods10In12[3] = {
					4.0,
					4.0,
					4095.0 / 1023.0
				};
				double maxRCal10In12 = 0.0;
				for (int m10 = 0; m10 < 3; ++m10)
				{
					const double omega = (2.0 * kPi) / periods10In12[m10];
					const double gamma = HighPass7Calibration(omega);
					if (!(gamma > 1e-9))
						continue;
					double re = 0.0;
					double im = 0.0;
					for (size_t c = 3; c + 3 < L; ++c)
					{
						const double v = hp[c];
						const double ang = omega * static_cast<double>(c);
						double cs = std::cos(ang);
						double sn = std::sin(ang);
						if (m10 == 1)
						{
							const size_t q = (c / 1024u) & 3u;
							if (q == 1u) { const double t = cs; cs = sn; sn = -t; }
							else if (q == 2u) { cs = -cs; sn = -sn; }
							else if (q == 3u) { const double t = cs; cs = -sn; sn = t; }
						}
						re += v * cs;
						im += v * sn;
					}
					const double mag2 = re * re + im * im;
					const double rCal = (2.0 * mag2) / (gamma * hpEnergy);
					if (rCal > maxRCal10In12)
						maxRCal10In12 = rCal;
				}
				if (maxRCal10In12 > thr)
				{
					res.quantStepCodes = 1.0;
					res.reason = "10-bit comb in 12-bit container";
				}
			}
		}
		return res;
	}

	inline SmoothLatticeResult EvaluateSmoothStepLattice(const SmoothLatticeInput& in, double effectiveHistRungs = 64.0)
	{
		SmoothLatticeResult out;
		const uint64_t n12 = in.d1Counts[0] + in.d1Counts[1];                         // d1 in {1, 2}
		const uint64_t n345 = in.d1Counts[2] + in.d1Counts[3] + in.d1Counts[4];       // d1 in {3, 4, 5}
		const uint64_t nS = n12 + n345;
		if (nS >= 100u)
		{
			out.stepInformative = true;
			const double pHat = static_cast<double>(n12) / static_cast<double>(nS);
			out.smallStepShare = pHat;
			// Monotone-density null lower bound on smooth 10-bit transitions: p0 = 2/5 = 0.40.
			if (pHat < 0.40)
			{
				const double term1 = (pHat > 1e-15) ? (pHat * std::log(pHat / 0.40)) : 0.0;
				const double term2 = ((1.0 - pHat) > 1e-15) ? ((1.0 - pHat) * std::log((1.0 - pHat) / 0.60)) : 0.0;
				const double dStep = 2.0 * static_cast<double>(nS) * (term1 + term2);
				out.dStepEff = 0.25 * dStep; // 2x2 spatial neighbor correlation factor
				out.stepDetected = (out.dStepEff > kSmoothStepChi2Threshold);
			}
		}

		uint64_t rowSum[4] = {}, colSum[4] = {}, total = 0, diag = 0;
		int activeQuads = 0;
		for (int q = 0; q < 4; ++q)
		{
			for (int r = 0; r < 4; ++r)
			{
				const uint64_t c = in.msbLsbTable[q][r];
				rowSum[q] += c;
				colSum[r] += c;
				total += c;
				if (q == r) diag += c;
			}
			if (rowSum[q] >= 64u)
				++activeQuads;
		}
		if (activeQuads >= 2 && total >= 256u)
		{
			out.msbLsbInformative = true;
			const double invN = 1.0 / static_cast<double>(total);
			out.diagShare = static_cast<double>(diag) * invN;
			const double nInd = (std::min)(static_cast<double>(total) / 16.0, (std::max)(16.0, effectiveHistRungs));
			double chi2 = 0.0;
			for (int q = 0; q < 4; ++q)
			{
				const double pq = static_cast<double>(rowSum[q]) * invN;
				if (pq <= 1e-12) continue;
				for (int r = 0; r < 4; ++r)
				{
					const double pr = static_cast<double>(colSum[r]) * invN;
					if (pr <= 1e-12) continue;
					const double pqr = static_cast<double>(in.msbLsbTable[q][r]) * invN;
					const double diff = pqr - pq * pr;
					chi2 += (diff * diff) / (pq * pr);
				}
			}
			out.chi2MsbLsb = nInd * chi2;
			out.msbRepDetected = (out.chi2MsbLsb > kMsbLsbChi2Threshold) && (out.diagShare > 0.55);
		}
		return out;
	}

	// Reconstructs 10-bit inverse-matrix Green primary G'_10 from studio-range 10-bit (Y, Cb, Cr) on chroma-flat sites
	// (|dCb| <= 1, |dCr| <= 1) and evaluates the 7-hypothesis comb bank to catch polychromatic 8-bit RGB->YCbCr (D4).
	inline CombBankResult EvaluateInverseGreenComb(
		const uint16_t* y10, const uint16_t* cb10, const uint16_t* cr10, size_t count, bool bt2020 = false)
	{
		uint32_t gHist[1024] = {};
		if (y10 == nullptr || cb10 == nullptr || cr10 == nullptr || count < 64)
			return EvaluateCombBank(gHist, 1024, 1);

		// Exact ITU-R BT.709 / BT.2020 studio-to-full-10-bit Green inverse row:
		//   Y_norm = (Y - 64) / 876,  Cb_norm = (Cb - 512) / 896,  Cr_norm = (Cr - 512) / 896
		//   BT.709:  G' = Y_norm - 0.187324 * Cb_norm - 0.468124 * Cr_norm
		//   BT.2020: G' = Y_norm - 0.164553 * Cb_norm - 0.571353 * Cr_norm
		const double kY = 1023.0 / 876.0;
		const double kCb = (1023.0 / 896.0) * (bt2020 ? -0.164553 : -0.187324);
		const double kCr = (1023.0 / 896.0) * (bt2020 ? -0.571353 : -0.468124);

		for (size_t i = 0; i + 2 < count; ++i)
		{
			// M4-06: skip studio clipping rails (Y <= 64 or Y >= 940) and require both 1-pel and 2-pel chroma
			// flatness so 4:2:0 bilinear upsampling half-steps never dilute the reconstructed Green comb.
			if (y10[i] <= 64u || y10[i] >= 940u)
				continue;
			const int dCb1 = std::abs(static_cast<int>(cb10[i + 1]) - static_cast<int>(cb10[i]));
			const int dCr1 = std::abs(static_cast<int>(cr10[i + 1]) - static_cast<int>(cr10[i]));
			const int dCb2 = std::abs(static_cast<int>(cb10[i + 2]) - static_cast<int>(cb10[i]));
			const int dCr2 = std::abs(static_cast<int>(cr10[i + 2]) - static_cast<int>(cr10[i]));
			if (dCb1 <= 1 && dCr1 <= 1 && dCb2 <= 1 && dCr2 <= 1)
			{
				const double g = kY * (static_cast<double>(y10[i]) - 64.0) +
				                 kCb * (static_cast<double>(cb10[i]) - 512.0) +
				                 kCr * (static_cast<double>(cr10[i]) - 512.0);
				const int gi = static_cast<int>(std::lround(g));
				if (gi >= 0 && gi < 1024)
					++gHist[static_cast<size_t>(gi)];
			}
		}
		CombBankResult r = EvaluateCombBank(gHist, 1024, 1);
		if (r.detected)
			r.origin = BitDepthOrigin::EightBitRgbMatrixed;
		return r;
	}

	// Asymptotic log(I_0(x)) for Bessel I_0 non-central chi^2_2 LLR (exact to < 1e-4 across [0, inf)).
	inline double LogBesselI0(double x)
	{
		const double ax = std::fabs(x);
		if (ax < 3.75)
		{
			const double t = (ax / 3.75) * (ax / 3.75);
			const double i0 = 1.0 + t * (3.5156229 + t * (3.0899424 + t * (1.2067492 +
				t * (0.2659732 + t * (0.0360768 + t * 0.0045813)))));
			return std::log(i0);
		}
		const double t = 3.75 / ax;
		const double poly = 0.39894228 + t * (0.01328592 + t * (0.00225319 + t * (-0.00157565 +
			t * (0.00916281 + t * (-0.02057706 + t * (0.02635537 + t * (-0.01647633 + t * 0.00392377)))))));
		return ax + std::log(poly) - 0.5 * std::log(ax);
	}

	// Shot-bounded Sequential Wald SPRT accumulator with U7 CutFadeJudge fade freeze & splice recovery.
	class BitDepthSprtAccumulator
	{
	public:
		// Wald boundaries for alpha = 1e-6 (false 8-bit on 10-bit), beta = 1e-4 (missed 8-bit):
		static constexpr double kAlpha = 1e-6;
		static constexpr double kBeta = 1e-4;
		static double BoundUpperA() { return std::log((1.0 - kBeta) / kAlpha); }   // +13.815411
		static double BoundLowerB() { return std::log(kBeta / (1.0 - kAlpha)); }   // -9.210339

		struct FrameUpdateInput
		{
			int containerBits = 10;          // 8, 10, or 12
			double dtSeconds = 1.0 / 60.0;
			bool fullDiscontinuity = false;  // VpIndicator::kFull
			bool u7Cut = false;              // CutFadeJudge::EventSignals::cut
			bool u7FadeOrFlash = false;      // CutFadeJudge::EventSignals::fade || flash || blank
			double histL1DiffFromAnchor = 1.0; // L1 histogram distance in [0, 2]; >= 0.50 = decorrelated shot
			CombBankResult primaryComb;
			SmoothLatticeResult lattice;
			CombBankResult latentDescaleComb; // populated when DescaleVerifier finds stat < -0.03
			CombBankResult inverseGreenComb;  // populated when chroma lines are sampled
		};

		struct StateView
		{
			double logOdds = 0.0;
			double quantStepCodes = 1.0;     // 10-bit reference axis step (4.0, 3.435, 1.0, 0.25)
			double effectiveBits = 10.0;
			double broadenSigmaCodes = 0.0;
			BitDepthOrigin origin = BitDepthOrigin::Unknown;
			bool latchedEightBit = false;
			bool latchedNative = false;
		};

		void Reset()
		{
			logOdds_ = 0.0;
			latchedOrigin_ = BitDepthOrigin::Unknown;
			latchedStepCodes_ = 0.0;
			latchedBroadenSigma_ = 0.0;
			state_ = 0;
		}

		StateView Step(const FrameUpdateInput& in)
		{
			const int cBits = (std::max)(8, (std::min)(12, in.containerBits));
			const double containerStep = std::ldexp(1.0, 10 - cBits); // 4.0 (8b), 1.0 (10b), 0.25 (12b)

			if (in.fullDiscontinuity)
				Reset();

			if (cBits <= 8)
			{
				StateView sv;
				sv.logOdds = BoundUpperA();
				sv.quantStepCodes = 4.0;
				sv.effectiveBits = 8.0;
				sv.origin = BitDepthOrigin::NativeContainer;
				sv.latchedEightBit = true;
				return sv;
			}

			const double A = BoundUpperA();
			const double B = BoundLowerB();

			// U7 Fade / Flash / Blank Freeze: 10-bit linear fades applied over an 8-bit master create transient
			// fractional codes; freeze logOdds_ with eta = 0 so fades never destroy a valid lock!
			if (in.u7FadeOrFlash)
				return CurrentView(containerStep, cBits);

			// U7 Scene Cut: preserve cross-shot memory, but cap |logOdds_| <= A so a mid-stream archival-8-bit <->
			// native-10-bit splice transitions cleanly within <= 2 shots!
			if (in.u7Cut)
				logOdds_ = (std::max)(-A, (std::min)(A, logOdds_));

			const bool anyInformative = in.primaryComb.informative || in.lattice.stepInformative ||
				in.latentDescaleComb.informative || in.inverseGreenComb.informative;
			if (!anyInformative)
				return CurrentView(containerStep, cBits);

			// Calibrated non-central chi^2_2 log-likelihood ratio against minimum actionable 8-bit SNR lambda1 = T_comb.
			const double lambda1 = DerivedCombThreshold();
			const double bonf7 = 2.0 * std::log(7.0);
			auto chi2Llr = [lambda1](const CombBankResult& cb, double bonfOffset) -> double {
				if (!cb.informative)
					return -1e9;
				const double rAdj = (std::max)(0.0, cb.maxRCal - (cb.maxRCal > bonfOffset ? bonfOffset : 0.0));
				// Exact Bessel-I0 LLR: -lambda1/2 + ln I_0(sqrt(lambda1 * R))
				// Note: when cb.maxRCal is near H0 expectation 2.0, use raw cb.maxRCal without subtracting bonfOffset
				// so genuine 10-bit frames yield negative LLR (~ -2.5 nats) rather than artificially clamped 0!
				const double rEval = (cb.maxRCal > lambda1) ? rAdj : cb.maxRCal;
				return -0.5 * lambda1 + LogBesselI0(std::sqrt(lambda1 * rEval));
			};

			double bestCombLlr = -1e9;
			BitDepthOrigin candOrigin = BitDepthOrigin::NativeContainer;
			double candStep = containerStep;
			double candSigma = 0.0;

			auto considerComb = [&](const CombBankResult& cb, double bonf, BitDepthOrigin overrideOrigin) {
				if (!cb.informative) return;
				const double l = chi2Llr(cb, bonf);
				if (l > bestCombLlr)
				{
					bestCombLlr = l;
					if (cb.detected)
					{
						candOrigin = (overrideOrigin != BitDepthOrigin::Unknown) ? overrideOrigin : cb.origin;
						candStep = cb.quantStepCodes;
						candSigma = cb.broadenSigmaCodes;
					}
				}
			};

			considerComb(in.primaryComb, bonf7, BitDepthOrigin::Unknown);
			considerComb(in.latentDescaleComb, bonf7, BitDepthOrigin::EightBitUpscaled);
			considerComb(in.inverseGreenComb, bonf7, BitDepthOrigin::EightBitRgbMatrixed);

			if (bestCombLlr < -1e8)
				bestCombLlr = 0.0;

			// Corroborating smooth-step depletion & 4x4 MSB-LSB contingency evidence (positive-only so upscaled D6 ramps never veto D6 latent comb):
			double stepBonus = 0.0;
			if (in.lattice.stepDetected)
			{
				stepBonus += 0.5 * (in.lattice.dStepEff - 4.0);
				if (candOrigin == BitDepthOrigin::NativeContainer)
				{
					candOrigin = BitDepthOrigin::EightBitRgbMatrixed;
					candStep = 4.0;
				}
			}
			if (in.lattice.msbRepDetected)
			{
				stepBonus += 0.25 * (in.lattice.chi2MsbLsb - kMsbLsbChi2Threshold) + 6.0;
				candOrigin = BitDepthOrigin::EightBitMsbRep;
				candStep = 4.0;
			}
			// If primary comb locked cleanly AND smooth steps are wide/noisy with pre-8-bit dither signature:
			if (in.primaryComb.detected && in.primaryComb.broadenSigmaCodes >= 0.30 && in.primaryComb.broadenSigmaCodes < 0.65 &&
				!in.lattice.stepDetected)
			{
				if (candOrigin == BitDepthOrigin::EightBitReencoded)
					candOrigin = BitDepthOrigin::EightBitDithered;
			}

			const double frameLlr = (std::max)(-4.0, (std::min)(14.0, bestCombLlr + stepBonus));

			// Shot correlation weight eta_t in [dt / 1.0s, 1.0] (2 * kCutPossibleHistFrac = 0.50 full decorrelation):
			const double etaHist = (std::min)(1.0, (std::max)(0.0, in.histL1DiffFromAnchor / 0.50));
			const double etaTime = (std::min)(1.0, (std::max)(0.0, in.dtSeconds / 1.0));
			const double eta = in.u7Cut ? 1.0 : (std::max)(etaHist, etaTime);

			logOdds_ = (std::max)(2.0 * B, (std::min)(2.0 * A, logOdds_ + eta * frameLlr));

			if (logOdds_ >= A)
			{
				state_ = 1;
				if (candStep > containerStep)
				{
					latchedStepCodes_ = candStep;
					latchedOrigin_ = candOrigin;
					latchedBroadenSigma_ = candSigma;
				}
			}
			else if (logOdds_ <= B)
			{
				state_ = -1;
				latchedStepCodes_ = containerStep;
				latchedOrigin_ = BitDepthOrigin::NativeContainer;
				latchedBroadenSigma_ = 0.0;
			}

			return CurrentView(containerStep, cBits);
		}

		std::string FormatStatusLine(int containerBits) const
		{
			const int cBits = (std::max)(8, (std::min)(12, containerBits));
			const double containerStep = std::ldexp(1.0, 10 - cBits);
			const StateView v = CurrentView(containerStep, cBits);
			char buf[160] = {};
			if (v.latchedEightBit && cBits > 8)
			{
				if (v.broadenSigmaCodes >= 0.35)
					std::snprintf(buf, sizeof(buf), "bit depth: 8-bit in %d-bit (%s, q=%.2f, sigma=%.2f)",
						cBits, BitDepthOriginText(v.origin), v.quantStepCodes, v.broadenSigmaCodes);
				else
					std::snprintf(buf, sizeof(buf), "bit depth: 8-bit in %d-bit (%s, q=%.2f)",
						cBits, BitDepthOriginText(v.origin), v.quantStepCodes);
			}
			else if (v.latchedNative)
			{
				std::snprintf(buf, sizeof(buf), "bit depth: native %d-bit (q=%.2f)", cBits, v.quantStepCodes);
			}
			else
			{
				std::snprintf(buf, sizeof(buf), "bit depth: container %d-bit (acquiring forensic lock)", cBits);
			}
			return std::string(buf);
		}

	private:
		StateView CurrentView(double containerStep, int cBits) const
		{
			StateView sv;
			sv.logOdds = logOdds_;
			if (state_ > 0 && latchedStepCodes_ > 0.0)
			{
				sv.quantStepCodes = latchedStepCodes_;
				sv.effectiveBits = 10.0 - std::log2(latchedStepCodes_);
				sv.broadenSigmaCodes = latchedBroadenSigma_;
				sv.origin = latchedOrigin_;
				sv.latchedEightBit = true;
			}
			else if (state_ < 0)
			{
				sv.quantStepCodes = containerStep;
				sv.effectiveBits = static_cast<double>(cBits);
				sv.origin = BitDepthOrigin::NativeContainer;
				sv.latchedNative = true;
			}
			else
			{
				sv.quantStepCodes = containerStep;
				sv.effectiveBits = static_cast<double>(cBits);
				sv.origin = BitDepthOrigin::Unknown;
			}
			return sv;
		}

		double logOdds_ = 0.0;
		double latchedStepCodes_ = 0.0;
		double latchedBroadenSigma_ = 0.0;
		BitDepthOrigin latchedOrigin_ = BitDepthOrigin::Unknown;
		int state_ = 0; // +1 = 8-bit latched, -1 = native latched, 0 = acquiring
	};

} // namespace Forensics
} // namespace SourceIdentity
