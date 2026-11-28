/*
 * Copyright(C) 2026 VP-V contributors
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once
// Shared unit U27 (radix2_fft): the ONE iterative radix-2 Cooley-Tukey FFT of VP-V's CPU analysis code (SID fix M4, 2026-11-28).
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

		// out[0..n-1] = bit-reversed index of i.
		inline void BuildBitReverse(size_t n, size_t* out)
		{
			if (n == 0)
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

		// re/im hold n - 1 entries: the stage of length len starts at len/2 - 1.
		inline void BuildStageTwiddles(size_t n, double* re, double* im)
		{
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

		// In-place forward transform of n (a power of two) complex samples.
		inline void Forward(double* re, double* im, const size_t* bitRev, const double* twRe, const double* twIm, size_t n)
		{
			for (size_t i = 1; i < n; ++i)
			{
				const size_t j = bitRev[i];
				if (i < j)
				{
					const double tr = re[i]; re[i] = re[j]; re[j] = tr;
					const double ti = im[i]; im[i] = im[j]; im[j] = ti;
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

		// A cached plan for one length (rebuilt only when the length changes; no allocation at a steady length).
		struct Plan
		{
			size_t n = 0;
			std::vector<size_t> bitRev;
			std::vector<double> twRe, twIm;

			bool Ready(size_t len) const { return n == len && bitRev.size() == len && twRe.size() == (len > 0 ? len - 1 : 0); }
			void Ensure(size_t len)
			{
				if (Ready(len))
					return;
				n = len;
				bitRev.assign(len, 0u);
				twRe.assign(len > 0 ? len - 1 : 0, 0.0);
				twIm.assign(len > 0 ? len - 1 : 0, 0.0);
				if (len == 0)
					return;
				BuildBitReverse(len, bitRev.data());
				BuildStageTwiddles(len, twRe.data(), twIm.data());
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
