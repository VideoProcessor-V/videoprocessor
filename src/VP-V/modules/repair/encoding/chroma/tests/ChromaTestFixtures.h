// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// ChromaTestFixtures.h
// Pure C++14 deterministic synthetic fixtures for CR-B & STEADY host tests.
// ZERO LAW-0 / LAW-1b / LAW-2 references.

#include "../PlayerUpsampleUndo.h"
#include "../ChromaRepairModule.h"
#include <VP-V/modules/input/source_analysis/identity/chain/ChainChromaDwellTracker.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace Vpv
{
	namespace Chroma
	{
		namespace TestFixtures
		{
			class SplitMix64
			{
			public:
				explicit SplitMix64(uint64_t seed) : state_(seed) {}
				uint64_t NextU64()
				{
					uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
					z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
					z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
					return z ^ (z >> 31);
				}
				double NextUnit() { return static_cast<double>(NextU64() >> 11) * (1.0 / 9007199254740992.0); }
				double NextSigned() { return NextUnit() * 2.0 - 1.0; }
			private:
				uint64_t state_;
			};

			inline PlaneBufferF32 MakePlane(int w, int h, float fill = 0.0f)
			{
				PlaneBufferF32 p;
				p.width = w;
				p.height = h;
				p.stride = w;
				p.data.assign(static_cast<size_t>(w) * static_cast<size_t>(h), fill);
				return p;
			}

			struct MasterFrame444
			{
				int width = 0;
				int height = 0;
				uint8_t bitDepth = 10;
				bool fullRange = false;
				ActiveRect active;
				PlaneBufferF32 y;
				PlaneBufferF32 cb;
				PlaneBufferF32 cr;
			};

			inline double LimitedScale(uint8_t bits) { return static_cast<double>(1u << (bits - 8u)); }
			inline double FullMax(uint8_t bits) { return static_cast<double>((1u << bits) - 1u); }
			inline double NeutralChroma(uint8_t bits) { return 128.0 * LimitedScale(bits); }

			inline MasterFrame444 GenerateMaster444(
				int width,
				int height,
				uint8_t bitDepth,
				bool fullRange,
				int barThickness,
				uint64_t seed)
			{
				MasterFrame444 m;
				m.width = width;
				m.height = height;
				m.bitDepth = bitDepth;
				m.fullRange = fullRange;
				m.active = { 0, barThickness, width, height - barThickness };

				const double codeMax = FullMax(bitDepth);
				const double scale = LimitedScale(bitDepth);
				const double neutral = NeutralChroma(bitDepth);
				const double yLo = fullRange ? 0.0 : (16.0 * scale);
				const double yHi = fullRange ? codeMax : (235.0 * scale);
				const double cSpan = fullRange ? (codeMax * 0.35) : (88.0 * scale);

				m.y = MakePlane(width, height, static_cast<float>(yLo));
				m.cb = MakePlane(width, height, static_cast<float>(neutral));
				m.cr = MakePlane(width, height, static_cast<float>(neutral));

				SplitMix64 rng(seed);
				const double kPi = 3.14159265358979323846;
				const float barCb = static_cast<float>((std::min)(codeMax, neutral + 24.0 * scale));
				const float barCr = static_cast<float>((std::max)(0.0, neutral - 24.0 * scale));

				const int activeW = m.active.right - m.active.left;
				const int activeH = m.active.bottom - m.active.top;
				for (int row = 0; row < height; ++row)
				{
					const bool inBar = (row < m.active.top) || (row >= m.active.bottom);
					for (int col = 0; col < width; ++col)
					{
						if (inBar)
						{
							m.y.At(col, row) = static_cast<float>(yLo);
							m.cb.At(col, row) = barCb;
							m.cr.At(col, row) = barCr;
							continue;
						}
						const int ax = col - m.active.left;
						const int ay = row - m.active.top;
						double yv = yLo + 0.5 * (yHi - yLo);
						double cbv = neutral;
						double crv = neutral;

						if (ay < activeH / 2 && ax < activeW / 2)
						{
							const double ph = (static_cast<double>(ax + ay) * kPi) / 3.0;
							cbv = neutral + cSpan * 0.8 * std::sin(ph);
							crv = neutral + cSpan * 0.8 * std::cos(ph);
						}
						else if (ay < activeH / 2)
						{
							const bool fx = (((ax - activeW / 2) / 4) & 1) != 0;
							const bool fy = ((ay / 4) & 1) != 0;
							cbv = neutral + (fx ? cSpan * 0.85 : -cSpan * 0.85);
							crv = neutral + (fy ? -cSpan * 0.75 : cSpan * 0.75);
						}
						else if (ax < activeW / 2)
						{
							yv = yLo + 0.5 * (yHi - yLo);
							const bool red = (ax < activeW / 4);
							cbv = neutral + (red ? -cSpan * 0.45 : -cSpan * 0.35);
							crv = neutral + (red ? cSpan * 0.90 : -cSpan * 0.85);
						}
						else
						{
							const int lx = ax - activeW / 2;
							const int ly = ay - activeH / 2;
							if (ly < activeH / 4 && lx < activeW / 4)
							{
								cbv = neutral; crv = neutral;
							}
							else if (ly < activeH / 4)
							{
								cbv = neutral + rng.NextSigned() * 3.0 * scale;
								crv = neutral + rng.NextSigned() * 3.0 * scale;
							}
							else if (lx < activeW / 4)
							{
								cbv = fullRange ? 0.0 : (8.0 * scale);
								crv = fullRange ? 0.0 : (10.0 * scale);
							}
							else
							{
								cbv = fullRange ? codeMax : (248.0 * scale);
								crv = fullRange ? codeMax : (246.0 * scale);
							}
						}

						m.y.At(col, row) = static_cast<float>((std::max)(0.0, (std::min)(codeMax, yv)));
						m.cb.At(col, row) = static_cast<float>((std::max)(0.0, (std::min)(codeMax, cbv)));
						m.cr.At(col, row) = static_cast<float>((std::max)(0.0, (std::min)(codeMax, crv)));
					}
				}
				return m;
			}

			inline PlaneBufferF32 Downsample(const PlaneBufferF32& src, int dstW, int dstH)
			{
				PlaneBufferF32 dst = MakePlane(dstW, dstH);
				const double fx = static_cast<double>(src.width) / static_cast<double>(dstW);
				const double fy = static_cast<double>(src.height) / static_cast<double>(dstH);
				for (int y = 0; y < dstH; ++y)
				{
					for (int x = 0; x < dstW; ++x)
					{
						const int x0 = (std::min)(src.width - 1, static_cast<int>(x * fx));
						const int y0 = (std::min)(src.height - 1, static_cast<int>(y * fy));
						const int x1 = (std::min)(src.width - 1, (fx > 1.0) ? x0 + 1 : x0);
						const int y1 = (std::min)(src.height - 1, (fy > 1.0) ? y0 + 1 : y0);
						dst.At(x, y) = 0.25f * (src.At(x0, y0) + src.At(x1, y0) + src.At(x0, y1) + src.At(x1, y1));
					}
				}
				return dst;
			}

			inline PlaneBufferF32 ApplySyntheticUnknownFilter(const PlaneBufferF32& coded, int dstW, int dstH)
			{
				PlaneBufferF32 base;
				const ActiveRect full = { 0, 0, coded.width, coded.height };
				ApplyForwardCpu(coded, dstW, dstH, SourceGeometry::PlayerChromaFilter::Bilinear, SourceGeometry::ChromaSitingKind::Left, full, base);
				static const float kSkew[5] = { 0.05f, 0.15f, 0.25f, 0.35f, 0.20f };
				PlaneBufferF32 out = MakePlane(dstW, dstH);
				for (int y = 0; y < dstH; ++y)
				{
					for (int x = 0; x < dstW; ++x)
					{
						float acc = 0.0f;
						for (int k = -2; k <= 2; ++k)
							acc += kSkew[k + 2] * base.At((std::max)(0, (std::min)(dstW - 1, x + k)), y);
						out.At(x, y) = acc;
					}
				}
				return out;
			}
		} // namespace TestFixtures
	} // namespace Chroma
} // namespace Vpv
