// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Synthetic chain LineSnapshots for estimator-level SID tests outside SourceIdStageS2Tests.cpp (LS-IN-SIDT3 C8 / C10).
// The generator is the same algorithm, seed mixing and draw order as S2Fx::MakeSynthSnapshot (SourceIdStageS2Tests.cpp), so a scenario
// that S2 proves there (for example "joint latches 1080p-in-4K in one 5 s shot", "chain-alone latches 960x540 in two shots") is
// reproduced sample for sample here. Only the default path is kept (no extra noise, no TPDF dither, no flat fraction).
// Deterministic: SplitMix64, fixed seeds, no clock.
#include "CppUnitTest.h"

#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/input/source_analysis/identity/chain/KernelBank.h>
#include <VP-V/modules/input/source_analysis/identity/chain/LineSampler.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace Tests
{
	namespace SidSynth
	{
		namespace C = SourceIdentity::Chain;

		constexpr int kUhdW = 3840;
		constexpr int kUhdH = 2160;
		constexpr int kBilinear = 0;

		struct SplitMix64
		{
			uint64_t state;
			explicit SplitMix64(uint64_t seed) : state(seed) {}

			uint64_t NextU64()
			{
				uint64_t z = (state += 0x9e3779b97f4a7c15ull);
				z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
				z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
				return z ^ (z >> 31);
			}

			double Uniform01()
			{
				return static_cast<double>(NextU64() >> 11) * (1.0 / 9007199254740992.0);
			}

			double Normal01()
			{
				double u1 = Uniform01();
				if (u1 < 1e-12)
					u1 = 1e-12;
				const double u2 = Uniform01();
				return std::sqrt(-2.0 * std::log(u1)) * std::cos(2.0 * C::kPi * u2);
			}
		};

		inline uint16_t QuantizeCode(double v, int step)
		{
			const double s = static_cast<double>(step > 0 ? step : 1);
			double q = std::floor(v / s + 0.5) * s;
			if (q < 64.0)
				q = 64.0;
			if (q > 940.0)
				q = 940.0;
			return static_cast<uint16_t>(q);
		}

		// One line of length nOut: an independent broadband latent of length nIn upscaled with `kernel` (KernelBank::TapWeights, centre
		// aligned), or the latent itself when nIn == nOut (a genuine native line).
		inline void SynthLine1D(int nIn, int nOut, int kernel, int step, SplitMix64& rng, std::vector<double>& outBuf)
		{
			outBuf.assign(static_cast<size_t>(nOut), 512.0);
			std::vector<double> src(static_cast<size_t>(nIn), 512.0);
			for (int i = 0; i < nIn; ++i)
				src[static_cast<size_t>(i)] = 512.0 + 45.0 * rng.Normal01();
			if (nIn == nOut)
			{
				outBuf = src;
			}
			else
			{
				const int r = C::Kernel(kernel).radius;
				const int taps = 2 * r;
				std::vector<double> wt(static_cast<size_t>(taps));
				for (int i = 0; i < nOut; ++i)
				{
					const double p = (static_cast<double>(i) + 0.5) * static_cast<double>(nIn) / static_cast<double>(nOut) - 0.5;
					const double fl = std::floor(p);
					C::TapWeights(kernel, p - fl, wt.data());
					double acc = 0.0;
					for (int s = 0; s < taps; ++s)
					{
						int c = static_cast<int>(fl) - r + 1 + s;
						if (c < 0)
							c = 0;
						if (c > nIn - 1)
							c = nIn - 1;
						acc += wt[static_cast<size_t>(s)] * src[static_cast<size_t>(c)];
					}
					outBuf[static_cast<size_t>(i)] = acc;
				}
			}
			for (int i = 0; i < nOut; ++i)
				outBuf[static_cast<size_t>(i)] = static_cast<double>(QuantizeCode(outBuf[static_cast<size_t>(i)], step));
		}

		// A LineSnapshot matching LineSampler::Plan for the whole (rasterW, rasterH) frame, rows and columns synthesised independently
		// from a (srcW, srcH) latent. `cut` marks a scene cut at this frame.
		inline C::LineSnapshot MakeSynthSnapshot(int rasterW, int rasterH, int srcW, int srcH, int kernel, int step, uint64_t seq,
			int64_t timeUs, uint64_t seed, bool cut = false)
		{
			C::LineRect active;
			active.x = 0;
			active.y = 0;
			active.w = rasterW;
			active.h = rasterH;
			const C::LinePlan plan = C::LineSampler::Plan(active, seq);
			Microsoft::VisualStudio::CppUnitTestFramework::Assert::IsTrue(plan.valid, L"fixture: valid LinePlan");

			C::LineSnapshot snap;
			snap.seq = seq;
			snap.timeUs = timeUs;
			snap.rasterW = rasterW;
			snap.rasterH = rasterH;
			snap.active = plan.active;
			snap.inner = plan.inner;
			snap.rowCount = plan.rowCount;
			snap.colCount = plan.colCount;
			snap.rowY.assign(plan.rowY, plan.rowY + plan.rowCount);
			snap.colX.assign(plan.colX, plan.colX + plan.colCount);
			snap.rows.assign(static_cast<size_t>(plan.rowCount) * static_cast<size_t>(plan.inner.w), 512);
			snap.cols.assign(static_cast<size_t>(plan.colCount) * static_cast<size_t>(plan.inner.h), 512);
			if (cut)
			{
				snap.flags = C::kEvCut;
				snap.cuts = 1;
				snap.eventTimeUs = timeUs;
			}

			SplitMix64 rng(seed ^ (seq * 0x9e3779b97f4a7c15ull));
			std::vector<double> line;
			for (int j = 0; j < plan.rowCount; ++j)
			{
				SynthLine1D(srcW, rasterW, kernel, step, rng, line);
				uint16_t* dst = &snap.rows[static_cast<size_t>(j) * static_cast<size_t>(plan.inner.w)];
				for (int i = 0; i < plan.inner.w; ++i)
					dst[i] = static_cast<uint16_t>(line[static_cast<size_t>(plan.inner.x + i)]);
			}
			for (int j = 0; j < plan.colCount; ++j)
			{
				SynthLine1D(srcH, rasterH, kernel, step, rng, line);
				uint16_t* dst = &snap.cols[static_cast<size_t>(j) * static_cast<size_t>(plan.inner.h)];
				for (int i = 0; i < plan.inner.h; ++i)
					dst[i] = static_cast<uint16_t>(line[static_cast<size_t>(plan.inner.y + i)]);
			}
			return snap;
		}
	}
}
