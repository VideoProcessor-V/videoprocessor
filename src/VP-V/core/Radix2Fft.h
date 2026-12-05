/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once
// Shared unit U28 (radix2_fft): the ONE iterative radix-2 Cooley-Tukey FFT of VP-V's CPU analysis code (SID fix M4, 2026-11-28).
// Before this unit the source-identity chain carried four private copies (ChainChromaEstimator, ChainResidualSpectrum,
// InterlacedForensics, NeuralSrWitness), each with its own twiddle cache. Every caller now owns a Plan (or caller-owned arrays for a
// stack workspace) and calls Forward / InverseScaled here. Pure C++14, header only, no allocation inside the transforms.
//
// Layout: bit-reversal table of n entries; per-stage twiddles packed in n - 1 entries (stage of length len at offset len/2 - 1,
// w_j = exp(-2 pi i j / len)), so every stage reads contiguous memory. The forward arithmetic is the exact butterfly order of the
// three stage-layout copies it replaces (bit-identical for them). The inverse is the conjugate transform scaled by 1/n
// (conj(FFT(conj x)) / n), bit-identical to butterflies with conjugated twiddles.
//
// Not folded: SourceResolutionDetector.cpp's std::complex FFT, which is W1 arithmetic that must stay bit-exact (its own layout).
#include <cmath>
#include <cstddef>
#include <vector>

namespace VpCore
{
	namespace Radix2Fft
	{
		constexpr double kPi = 3.14159265358979323846;

		inline bool IsPowerOfTwo(size_t n) { return n >= 2 && (n & (n - 1)) == 0; }

		// out[0..n-1] = bit-reversed index of i. n must be a power of two (n = 1 is the trivial table): any other n writes nothing
		// (the caller's table stays as it was; Plan::Ensure reports the refusal).
		inline void BuildBitReverse(size_t n, size_t* out)
		{
			if (n == 0 || (n > 1 && !IsPowerOfTwo(n)))
				return;
			out[0] = 0u;
			for (size_t i = 1, j = 0; i < n; ++i)
			{
				size_t bit = n >> 1;
				for (; (j & bit) != 0u; bit >>= 1)
					j ^= bit;
				j ^= bit;
				out[i] = j;
			}
		}

		// re/im hold n - 1 entries: the stage of length len starts at len/2 - 1. n must be a power of two (else nothing is written).
		inline void BuildStageTwiddles(size_t n, double* re, double* im)
		{
			if (n > 1 && !IsPowerOfTwo(n))
				return;
			for (size_t len = 2; len <= n; len <<= 1)
			{
				const size_t halfLen = len >> 1;
				const size_t offset = halfLen - 1;
				const double angStep = -2.0 * kPi / static_cast<double>(len);
				for (size_t j = 0; j < halfLen; ++j)
				{
					const double ang = angStep * static_cast<double>(j);
					re[offset + j] = std::cos(ang);
					im[offset + j] = std::sin(ang);
				}
			}
		}

		// In-place forward transform of n (a power of two) complex samples. Any other n (including 0 and 1, which are the identity) is a
		// no-op: the tables are sized for a power of two, so a non-power-of-two n would read and write out of bounds.
		inline void Forward(double* re, double* im, const size_t* bitRev, const double* twRe, const double* twIm, size_t n)
		{
			if (!IsPowerOfTwo(n))
				return;
			for (size_t i = 1; i < n; ++i)
			{
				const size_t j = bitRev[i];
				if (i < j)
				{
					const double tr = re[i];
					re[i] = re[j];
					re[j] = tr;
					const double ti = im[i];
					im[i] = im[j];
					im[j] = ti;
				}
			}
			for (size_t len = 2; len <= n; len <<= 1)
			{
				const size_t halfLen = len >> 1;
				const size_t offset = halfLen - 1;
				const double* stageRe = twRe + offset;
				const double* stageIm = twIm + offset;
				for (size_t start = 0; start < n; start += len)
				{
					for (size_t j = 0; j < halfLen; ++j)
					{
						const double wr = stageRe[j];
						const double wi = stageIm[j];
						const size_t uIdx = start + j;
						const size_t vIdx = uIdx + halfLen;
						const double vr = re[vIdx] * wr - im[vIdx] * wi;
						const double vi = re[vIdx] * wi + im[vIdx] * wr;
						const double ur = re[uIdx];
						const double ui = im[uIdx];
						re[uIdx] = ur + vr;
						im[uIdx] = ui + vi;
						re[vIdx] = ur - vr;
						im[vIdx] = ui - vi;
					}
				}
			}
		}

		// In-place inverse transform scaled by 1/n.
		inline void InverseScaled(double* re, double* im, const size_t* bitRev, const double* twRe, const double* twIm, size_t n)
		{
			if (!IsPowerOfTwo(n))   // 0 and 1 are the identity; any other non-power-of-two n is refused like Forward
				return;
			for (size_t i = 0; i < n; ++i)
				im[i] = -im[i];
			Forward(re, im, bitRev, twRe, twIm, n);
			const double invN = 1.0 / static_cast<double>(n);
			for (size_t i = 0; i < n; ++i)
			{
				re[i] *= invN;
				im[i] = -im[i] * invN;
			}
		}

		// The PSD building blocks the analysis code shares (review M5): one demeaned, windowed, zero-padded segment transform
		// and the |X|^2 band accumulation. Arithmetic order = the four private Welch loops they replace (bit-identical).
		//   seg: winLen samples; win: winLen weights; re / im: n entries (winLen <= n). The mean is taken over the winLen samples.
		inline void WindowedSegmentSpectrum(const double* seg, int winLen, const double* win, size_t n, const size_t* bitRev,
			const double* twRe, const double* twIm, double* re, double* im)
		{
			if (winLen <= 0 || n == 0 || seg == nullptr || win == nullptr || re == nullptr || im == nullptr)
				return;
			double mean = 0.0;
			for (int i = 0; i < winLen; ++i)
				mean += seg[i];
			mean /= static_cast<double>(winLen);
			for (size_t i = 0; i < n; ++i)
			{
				re[i] = (static_cast<int>(i) < winLen) ? (seg[i] - mean) * win[i] : 0.0;
				im[i] = 0.0;
			}
			Forward(re, im, bitRev, twRe, twIm, n);
		}

		// psd[k] += |X_k|^2 for k in [kLo, kHi]; oneSided doubles every bin except DC (k == 0) and Nyquist (k == half).
		inline void AccumulatePower(const double* re, const double* im, int kLo, int kHi, int half, bool oneSided, double* psd)
		{
			for (int k = kLo; k <= kHi; ++k)
			{
				const double rk = re[static_cast<size_t>(k)];
				const double ik = im[static_cast<size_t>(k)];
				if (oneSided)
				{
					const double weight = (k == 0 || k == half) ? 1.0 : 2.0;
					psd[static_cast<size_t>(k)] += (rk * rk + ik * ik) * weight;
				}
				else
					psd[static_cast<size_t>(k)] += rk * rk + ik * ik;
			}
		}

		// A cached plan for one length (rebuilt only when the length changes; no allocation at a steady length).
		struct Plan
		{
			size_t n = 0;
			std::vector<size_t> bitRev;
			std::vector<double> twRe, twIm;

			bool Ready(size_t len) const { return n == len && bitRev.size() == len && twRe.size() == (len > 0 ? len - 1 : 0); }
			// Returns false (and leaves an EMPTY plan, n = 0, so Forward / InverseScaled are no-ops) when len is neither 0 nor a power of
			// two, instead of building tables a transform of that length would overrun. len 0 keeps its empty plan.
			bool Ensure(size_t len)
			{
				if (Ready(len))
					return true;
				if (len > 1 && !IsPowerOfTwo(len))
				{
					Clear();
					return false;
				}
				n = len;
				bitRev.assign(len, 0u);
				twRe.assign(len > 0 ? len - 1 : 0, 0.0);
				twIm.assign(len > 0 ? len - 1 : 0, 0.0);
				if (len == 0)
					return true;
				BuildBitReverse(len, bitRev.data());
				BuildStageTwiddles(len, twRe.data(), twIm.data());
				return true;
			}
			void Clear()
			{
				n = 0;
				bitRev.clear();
				twRe.clear();
				twIm.clear();
			}
			void Forward(double* re, double* im) const { Radix2Fft::Forward(re, im, bitRev.data(), twRe.data(), twIm.data(), n); }
			void InverseScaled(double* re, double* im) const { Radix2Fft::InverseScaled(re, im, bitRev.data(), twRe.data(), twIm.data(), n); }
		};
	}
}
