// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage A CPU reference implementation: 3-frame same-polarity symmetric residual, physics-derived
// local noise/gradient floor, 3-DOF chroma chi^2 combination, 4x4 cell matched filter, bounded
// active-cell overflow guard, and exact weighted second-moment streak deconvolution.
#include "FastObjectResidualRef.h"

#include <algorithm>
#include <cmath>

namespace FastObjects
{
	namespace
	{
		constexpr uint8_t kSampleValid = 1u << 0;
		constexpr uint8_t kSampleSeed = 1u << 1;
		constexpr uint8_t kSampleGrow = 1u << 2;
		constexpr uint8_t kSampleStreakEligible = 1u << 3;
		constexpr uint8_t kSampleNearLargeObj = 1u << 4;
		constexpr uint8_t kSampleP8Split = 1u << 5;
		constexpr uint8_t kSampleLargeObjBorder = 1u << 6;
		constexpr uint8_t kSampleQuadEligible = 1u << 7;

		constexpr uint8_t kCellActive = 1u << 0;
		constexpr uint8_t kCellStreakTrigger = 1u << 1;
		constexpr uint8_t kCellGuardOk = 1u << 2;
		constexpr uint8_t kCellQuadTrigger = 1u << 3;
		constexpr uint8_t kCellFullStreakTrigger = 1u << 4;
		constexpr uint8_t kCellDirLineTrigger = 1u << 5;

		inline double BilinearSafe(const float* img, int w, int h, double sx, double sy)
		{
			if (sx < 0.0) sx = 0.0;
			else if (sx > static_cast<double>(w - 1)) sx = static_cast<double>(w - 1);
			if (sy < 0.0) sy = 0.0;
			else if (sy > static_cast<double>(h - 1)) sy = static_cast<double>(h - 1);
			const int x0 = static_cast<int>(std::floor(sx));
			const int y0 = static_cast<int>(std::floor(sy));
			const int x1 = (x0 + 1 < w) ? (x0 + 1) : (w - 1);
			const int y1 = (y0 + 1 < h) ? (y0 + 1) : (h - 1);
			const double fx = sx - static_cast<double>(x0);
			const double fy = sy - static_cast<double>(y0);
			const size_t row0 = static_cast<size_t>(y0) * static_cast<size_t>(w);
			const size_t row1 = static_cast<size_t>(y1) * static_cast<size_t>(w);
			const double a = static_cast<double>(img[row0 + static_cast<size_t>(x0)]);
			const double b = static_cast<double>(img[row0 + static_cast<size_t>(x1)]);
			const double c = static_cast<double>(img[row1 + static_cast<size_t>(x0)]);
			const double d = static_cast<double>(img[row1 + static_cast<size_t>(x1)]);
			return (a * (1.0 - fx) + b * fx) * (1.0 - fy) + (c * (1.0 - fx) + d * fx) * fy;
		}

		inline double ApplyFadeNorm(double v, bool fade, double gain, double offset)
		{
			if (!fade || !(std::fabs(gain) > 1e-6))
				return v;
			return (v - offset) / gain;
		}

		// Exact physics-derived bilinear 2nd-order Taylor truncation error bound on the warped source image:
		//   |I_bilin(x0+fx, y0+fy) - I(x, y)| <= 0.5 * min(fx, 1-fx) * |I_xx| + 0.5 * min(fy, 1-fy) * |I_yy|.
		// Evaluated on the warped source image (prev/next), so static panning pitch/rink lines & textured peaks
		// (present in prev & next) are cleanly bounded while real moving balls (absent at cur's pos in prev/next)
		// incur zero SNR penalty. Returns 0 identically for integer shifts (fx == 0 && fy == 0).
		inline double BilinearCurvatureBound(
			const float* img, int w, int h, double sx, double sy,
			bool fade, double fadeGain)
		{
			if (sx < 0.0) sx = 0.0;
			else if (sx > static_cast<double>(w - 1)) sx = static_cast<double>(w - 1);
			if (sy < 0.0) sy = 0.0;
			else if (sy > static_cast<double>(h - 1)) sy = static_cast<double>(h - 1);
			const int x0 = static_cast<int>(std::floor(sx));
			const int y0 = static_cast<int>(std::floor(sy));
			const double fx = sx - static_cast<double>(x0);
			const double fy = sy - static_cast<double>(y0);
			const double wx = 0.5 * std::fmin(fx, 1.0 - fx);
			const double wy = 0.5 * std::fmin(fy, 1.0 - fy);
			if (!(wx > 1e-9) && !(wy > 1e-9))
				return 0.0;

			const int x1 = (x0 + 1 < w) ? (x0 + 1) : (w - 1);
			const int y1 = (y0 + 1 < h) ? (y0 + 1) : (h - 1);

			auto sampleAt = [&](int ix, int iy) -> double
			{
				const int cx = std::min(std::max(ix, 0), w - 1);
				const int cy = std::min(std::max(iy, 0), h - 1);
				return static_cast<double>(img[static_cast<size_t>(cy) * static_cast<size_t>(w) + static_cast<size_t>(cx)]);
			};

			double maxD2x = 0.0;
			double maxD2y = 0.0;
			const int xs[2] = { x0, x1 };
			const int ys[2] = { y0, y1 };
			for (int yi = 0; yi < 2; ++yi)
			{
				const int ky = ys[yi];
				for (int xi = 0; xi < 2; ++xi)
				{
					const int kx = xs[xi];
					const double c = sampleAt(kx, ky);
					if (wx > 1e-9)
					{
						const double d2x = std::fabs(sampleAt(kx - 1, ky) - 2.0 * c + sampleAt(kx + 1, ky));
						if (d2x > maxD2x) maxD2x = d2x;
					}
					if (wy > 1e-9)
					{
						const double d2y = std::fabs(sampleAt(kx, ky - 1) - 2.0 * c + sampleAt(kx, ky + 1));
						if (d2y > maxD2y) maxD2y = d2y;
					}
				}
			}

			double bound = wx * maxD2x + wy * maxD2y;
			if (fade && std::fabs(fadeGain) > 1e-6)
				bound /= std::fabs(fadeGain);
			return bound;
		}

		// Exact same-polarity symmetric 3-frame residual (eliminates single-pair ghosts and opposite-sign flicker).
		inline double SamePolarityResidual(double dm, double dp)
		{
			if (dm * dp <= 0.0)
				return 0.0;
			const double mag = std::fmin(std::fabs(dm), std::fabs(dp));
			return (dm > 0.0) ? mag : -mag;
		}

		// 4-tap centered gradient magnitude at an integer sample (exact first-derivative scale for linear ramps).
		inline double ContGradInt(const float* img, int w, int h, int x, int y)
		{
			const int xm = (x > 0) ? (x - 1) : 0;
			const int xp = (x + 1 < w) ? (x + 1) : (w - 1);
			const int ym = (y > 0) ? (y - 1) : 0;
			const int yp = (y + 1 < h) ? (y + 1) : (h - 1);
			const size_t r0 = static_cast<size_t>(y) * static_cast<size_t>(w);
			const double gx = 0.5 * (static_cast<double>(img[r0 + static_cast<size_t>(xp)]) - static_cast<double>(img[r0 + static_cast<size_t>(xm)]));
			const double gy = 0.5 * (static_cast<double>(img[static_cast<size_t>(yp) * static_cast<size_t>(w) + static_cast<size_t>(x)]) -
				static_cast<double>(img[static_cast<size_t>(ym) * static_cast<size_t>(w) + static_cast<size_t>(x)]));
			return std::sqrt(gx * gx + gy * gy);
		}

		// C0-continuous, ridge-safe fade-normalized gradient magnitude at a warped reference coordinate (sx, sy).
		// Blends the 4-corner central differences continuously across [x0, x1] x [y0, y1] and floors with the
		// exact bilinear cell slope weighted by 2*min(f, 1-f) (vanishing at integer boundaries for strict C0
		// continuity, eliminating both nearest-pixel 0.5 rounding cliffs and sub-pixel ridge-crest zeros).
		inline double ContGradAt(const float* img, int w, int h, double sx, double sy, bool fade, double fadeGain)
		{
			if (sx < 0.0) sx = 0.0;
			else if (sx > static_cast<double>(w - 1)) sx = static_cast<double>(w - 1);
			if (sy < 0.0) sy = 0.0;
			else if (sy > static_cast<double>(h - 1)) sy = static_cast<double>(h - 1);
			const int x0 = static_cast<int>(std::floor(sx));
			const int y0 = static_cast<int>(std::floor(sy));
			const int x1 = (x0 + 1 < w) ? (x0 + 1) : (w - 1);
			const int y1 = (y0 + 1 < h) ? (y0 + 1) : (h - 1);
			const int xm = (x0 > 0) ? (x0 - 1) : 0;
			const int xp = (x1 + 1 < w) ? (x1 + 1) : (w - 1);
			const int ym = (y0 > 0) ? (y0 - 1) : 0;
			const int yp = (y1 + 1 < h) ? (y1 + 1) : (h - 1);
			const double fx = sx - static_cast<double>(x0);
			const double fy = sy - static_cast<double>(y0);

			const size_t r0 = static_cast<size_t>(y0) * static_cast<size_t>(w);
			const size_t r1 = static_cast<size_t>(y1) * static_cast<size_t>(w);
			const size_t rm = static_cast<size_t>(ym) * static_cast<size_t>(w);
			const size_t rp = static_cast<size_t>(yp) * static_cast<size_t>(w);

			const double a = static_cast<double>(img[r0 + static_cast<size_t>(x0)]);
			const double b = static_cast<double>(img[r0 + static_cast<size_t>(x1)]);
			const double c = static_cast<double>(img[r1 + static_cast<size_t>(x0)]);
			const double d = static_cast<double>(img[r1 + static_cast<size_t>(x1)]);

			const double am = static_cast<double>(img[r0 + static_cast<size_t>(xm)]);
			const double bp = static_cast<double>(img[r0 + static_cast<size_t>(xp)]);
			const double cm = static_cast<double>(img[r1 + static_cast<size_t>(xm)]);
			const double dp = static_cast<double>(img[r1 + static_cast<size_t>(xp)]);

			const double at = static_cast<double>(img[rm + static_cast<size_t>(x0)]);
			const double bt = static_cast<double>(img[rm + static_cast<size_t>(x1)]);
			const double cb = static_cast<double>(img[rp + static_cast<size_t>(x0)]);
			const double db = static_cast<double>(img[rp + static_cast<size_t>(x1)]);

			const double rx = 2.0 * std::fmin(fx, 1.0 - fx);
			const double ry = 2.0 * std::fmin(fy, 1.0 - fy);
			const double gx0 = std::fmax((1.0 - fx) * std::fabs(0.5 * (b - am)) + fx * std::fabs(0.5 * (bp - a)), rx * std::fabs(b - a));
			const double gx1 = std::fmax((1.0 - fx) * std::fabs(0.5 * (d - cm)) + fx * std::fabs(0.5 * (dp - c)), rx * std::fabs(d - c));
			const double gx = (1.0 - fy) * gx0 + fy * gx1;

			const double gy0 = std::fmax((1.0 - fy) * std::fabs(0.5 * (c - at)) + fy * std::fabs(0.5 * (cb - a)), ry * std::fabs(c - a));
			const double gy1 = std::fmax((1.0 - fy) * std::fabs(0.5 * (d - bt)) + fy * std::fabs(0.5 * (db - b)), ry * std::fabs(d - b));
			const double gy = (1.0 - fx) * gy0 + fx * gy1;

			double g = std::sqrt(gx * gx + gy * gy);
			if (fade && std::fabs(fadeGain) > 1e-6)
				g /= std::fabs(fadeGain);
			return g;
		}

		// P_SKIP-immune MAD sigma estimator in-place on scratch vector (1:1 parity with GPU CSComputeMadAndClear).
		// Filters strictly non-P_SKIP temporal diffs (|d| > quantFloor, where quantFloor = delta_code / sqrt(12))
		// so codec skip-blocks (|d| == 0 on >50% of background pixels) cannot collapse sigma_diff to 0.
		// If fewer than max(kMinMadNonZeroSamples, n / 64) non-zero samples exist (truly flat noise-free frame),
		// returns 0 and flags *outFellBack = true so caller falls back visibly to the quantization floor (Rule 4).
		double EstimateDiffSigmaFromMad(
			std::vector<float>& scratch,
			double quantFloor,
			uint32_t* outNonZeroCnt = nullptr,
			bool* outFellBack = nullptr)
		{
			size_t nz = 0;
			const size_t n = scratch.size();
			for (size_t i = 0; i < n; ++i)
			{
				const float a = std::fabs(scratch[i]);
				if (static_cast<double>(a) > quantFloor)
					scratch[nz++] = a;
			}
			if (outNonZeroCnt)
				*outNonZeroCnt = static_cast<uint32_t>(nz);
			// Match GPU's 16/1024 (= 1/64 = 1.5625%) minimum non-P_SKIP fraction so a single moving ball
			// on a >99% P_SKIP frame cannot supply >= 16 non-zero samples on the dense CPU grid and inflate sigma.
			const size_t minNonZero = std::max<size_t>(static_cast<size_t>(kMinMadNonZeroSamples), n / 64u);
			if (nz < minNonZero)
			{
				if (outFellBack)
					*outFellBack = true;
				return 0.0;
			}
			if (outFellBack)
				*outFellBack = false;
			std::nth_element(scratch.begin(), scratch.begin() + static_cast<std::ptrdiff_t>(nz / 2), scratch.begin() + static_cast<std::ptrdiff_t>(nz));
			return kMadToSigma * static_cast<double>(scratch[nz / 2]);
		}

		// Marks connected P8 Label::Object components whose area exceeds (pi/4) * (maxMinorAxisFrac * picH)^2.
		// M9: Splits components across P7 NVOF velocity/angle discontinuities and allows 6-sigma recovery on
		// the 1-block boundary of large components with a genuine interior (matching BuildGpuGuardGridIntoScratch).
		void BuildLargeObjectMasks(
			const ResidualInput& in,
			double maxLargeObjAreaSrcPx2,
			bool enableP8NvofSplit,
			ResidualWorkspace& ws)
		{
			const int gw = in.guardGridW;
			const int gh = in.guardGridH;
			const size_t gcount = (gw > 0 && gh > 0) ? static_cast<size_t>(gw) * static_cast<size_t>(gh) : 0;
			ws.largeObjectBlocks.assign(gcount, 0);
			ws.largeObjectBorderBlocks.assign(gcount, 0);
			ws.p8SplitBlocks.assign(gcount, 0);
			ws.nearLargeObjectBlocks.assign(gcount, 0);
			if (!in.blockLabels || gcount == 0 || !(in.guardBlockSrcPx > 0.0))
				return;

			const bool hasP7Flow = enableP8NvofSplit && (in.p7BlockResX != nullptr && in.p7BlockResY != nullptr &&
				in.p7GridW > 0 && in.p7GridH > 0 && in.p7BlockSrcPx > 0.0);

			ws.visited.assign(gcount, 0);
			const double blockArea = in.guardBlockSrcPx * in.guardBlockSrcPx;
			const int dx4[4] = { -1, 1, 0, 0 };
			const int dy4[4] = { 0, 0, -1, 1 };

			for (int by = 0; by < gh; ++by)
			{
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t start = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
					if (ws.visited[start] != 0)
						continue;
					if (in.blockLabels[start] != static_cast<uint8_t>(CameraModel::Label::Object))
						continue;

					ws.bfsQueue.clear();
					ws.componentIndices.clear();
					ws.visited[start] = 1;
					ws.bfsQueue.push_back(static_cast<int>(start));
					bool hadNvofSplitEdge = false;
					size_t head = 0;
					while (head < ws.bfsQueue.size())
					{
						const int cur = ws.bfsQueue[head++];
						ws.componentIndices.push_back(cur);
						const int cx = cur % gw;
						const int cy = cur / gw;
						for (int k = 0; k < 4; ++k)
						{
							const int nx = cx + dx4[k];
							const int ny = cy + dy4[k];
							if (nx < 0 || nx >= gw || ny < 0 || ny >= gh)
								continue;
							const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx);
							if (in.blockLabels[nidx] != static_cast<uint8_t>(CameraModel::Label::Object))
								continue;
							if (hasP7Flow && P8NvofEdgeDiscontinuous(in, cx, cy, nx, ny))
							{
								hadNvofSplitEdge = true;
								continue;
							}
							if (ws.visited[nidx] != 0)
								continue;
							ws.visited[nidx] = 1;
							ws.bfsQueue.push_back(static_cast<int>(nidx));
						}
					}

					const double compArea = static_cast<double>(ws.componentIndices.size()) * blockArea;
					if (compArea > maxLargeObjAreaSrcPx2)
					{
						for (int idx : ws.componentIndices)
							ws.largeObjectBlocks[static_cast<size_t>(idx)] = 1;

						int interiorCount = 0;
						if (enableP8NvofSplit)
						{
							for (int idx : ws.componentIndices)
							{
								const int cx = idx % gw;
								const int cy = idx / gw;
								bool allIn = (cx > 0 && cx + 1 < gw && cy > 0 && cy + 1 < gh);
								if (allIn)
								{
									for (int k = 0; k < 4; ++k)
									{
										const size_t nidx = static_cast<size_t>(cy + dy4[k]) * static_cast<size_t>(gw) + static_cast<size_t>(cx + dx4[k]);
										if (ws.largeObjectBlocks[nidx] == 0)
										{
											allIn = false;
											break;
										}
									}
								}
								if (allIn)
									++interiorCount;
							}
						}

						if (enableP8NvofSplit && interiorCount > 0)
						{
							for (int idx : ws.componentIndices)
							{
								const size_t uidx = static_cast<size_t>(idx);
								if ((in.blockExcluded && in.blockExcluded[uidx] != 0) ||
									(in.waterProb && static_cast<double>(in.waterProb[uidx]) >= kWaterProbThreshold))
								{
									continue;
								}
								const int cx = idx % gw;
								const int cy = idx / gw;
								for (int k = 0; k < 4; ++k)
								{
									const int nx = cx + dx4[k];
									const int ny = cy + dy4[k];
									if (nx < 0 || nx >= gw || ny < 0 || ny >= gh ||
										ws.largeObjectBlocks[static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx)] == 0)
									{
										ws.largeObjectBorderBlocks[uidx] = 1;
										break;
									}
								}
							}
						}
					}
					else if (hadNvofSplitEdge)
					{
						for (int idx : ws.componentIndices)
							ws.p8SplitBlocks[static_cast<size_t>(idx)] = 1;
					}
				}
			}

			// Dilate by 1 block to mark proximity for Stage B active-strike contact validation.
			for (int by = 0; by < gh; ++by)
			{
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
					if (ws.largeObjectBlocks[idx] == 0)
						continue;
					for (int oy = -1; oy <= 1; ++oy)
					{
						const int ny = by + oy;
						if (ny < 0 || ny >= gh) continue;
						for (int ox = -1; ox <= 1; ++ox)
						{
							const int nx = bx + ox;
							if (nx < 0 || nx >= gw) continue;
							ws.nearLargeObjectBlocks[static_cast<size_t>(ny) * static_cast<size_t>(gw) + static_cast<size_t>(nx)] = 1;
						}
					}
				}
			}
		}

		bool CompareBlobPriority(const BlobCandidate& a, const BlobCandidate& b)
		{
			if (a.intSnr != b.intSnr)
				return a.intSnr > b.intSnr;
			if (a.cy != b.cy)
				return a.cy < b.cy;
			return a.cx < b.cx;
		}
	}

	void ResidualWorkspace::Reserve(int width, int height, int guardGridW, int guardGridH)
	{
		if (width <= 0 || height <= 0)
			return;
		const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
		diffMinus.reserve(n);
		signedResY.reserve(n);
		zMapY.reserve(n);
		sigmaDiffY.reserve(n);
		bilinErrY.reserve(n);
		refGradY.reserve(n);
		signedResCb.reserve(n);
		signedResCr.reserve(n);
		bilinErrCb.reserve(n);
		bilinErrCr.reserve(n);
		refGradCb.reserve(n);
		refGradCr.reserve(n);
		chi2Map.reserve(n);
		bgLuma.reserve(n);
		sampleMask.reserve(n);
		visited.reserve(n);
		const size_t cw = static_cast<size_t>((width + kCellSizeHalfPx - 1) / kCellSizeHalfPx);
		const size_t ch = static_cast<size_t>((height + kCellSizeHalfPx - 1) / kCellSizeHalfPx);
		cells.reserve(cw * ch);
		activeCellIndices.reserve(kMaxActiveCells + 1);
		bfsQueue.reserve(256);
		componentIndices.reserve(256);
		madScratch.reserve(n / 4 + 1);
		madScratchCb.reserve(n / 4 + 1);
		madScratchCr.reserve(n / 4 + 1);
		candidateScratch.reserve(kMaxBlobs * 2);
		if (guardGridW > 0 && guardGridH > 0)
		{
			const size_t gn = static_cast<size_t>(guardGridW) * static_cast<size_t>(guardGridH);
			largeObjectBlocks.reserve(gn);
			largeObjectBorderBlocks.reserve(gn);
			p8SplitBlocks.reserve(gn);
			nearLargeObjectBlocks.reserve(gn);
			anyObjectContactBlocks.reserve(gn);
			cachedGuardGrid.reserve(gn);
			cachedGuardLabels.reserve(gn);
			cachedGuardExcluded.reserve(gn);
			cachedGuardWater.reserve(gn);
			cachedGuardP7ResX.reserve(gn);
			cachedGuardP7ResY.reserve(gn);
			guardVisited.reserve(gn);
			guardLargeObj.reserve(gn);
			guardBfsQueue.reserve(64);
			guardCompIndices.reserve(64);
		}
		// M7-AUD-L3: Size pan scratch pyramids dynamically for up to full-res 4K (sourceScale = 1.0, midStride = 4/8).
		const size_t panMidCap = std::max<size_t>(
			320u * 192u,
			static_cast<size_t>((width / 4) + 2) * static_cast<size_t>((height / 4) + 2));
		const size_t panCoarseCap = std::max<size_t>(
			160u * 96u,
			static_cast<size_t>((width / 8) + 2) * static_cast<size_t>((height / 8) + 2));
		panCoarseA.reserve(panCoarseCap);
		panCoarseB.reserve(panCoarseCap);
		panMidA.reserve(panMidCap);
		panMidB.reserve(panMidCap);
		panFineSamples.reserve(2048u);
	}

	namespace
	{
		inline bool IsPanBlockExcluded(
			const ResidualInput& in,
			double srcX,
			double srcY,
			double invGuardBlock)
		{
			if (in.guardGridW <= 0 || in.guardGridH <= 0 || !(in.guardBlockSrcPx > 0.0))
				return false;
			if (!in.blockExcluded && !in.blockLabels && !in.waterProb)
				return false;
			const int gx = std::min(std::max(static_cast<int>(std::floor(srcX * invGuardBlock)), 0), in.guardGridW - 1);
			const int gy = std::min(std::max(static_cast<int>(std::floor(srcY * invGuardBlock)), 0), in.guardGridH - 1);
			const size_t gidx = static_cast<size_t>(gy) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gx);
			if (in.blockExcluded && in.blockExcluded[gidx] != 0)
				return true;
			if (in.blockLabels && in.blockLabels[gidx] == static_cast<uint8_t>(CameraModel::Label::Overlay))
				return true;
			if (in.waterProb && static_cast<double>(in.waterProb[gidx]) >= kWaterProbThreshold)
				return true;
			return false;
		}

		// Coarse-to-fine 2-DOF global translation estimator for a single pair (from -> to) with strict
		// coherence, pan-gain, and peak-uniqueness gates (Rule 1: zero arbitrary clip-fitted thresholds).
		bool EstimatePairTranslation2Dof(
			const ResidualInput& in,
			const float* fromPlane,
			const float* toPlane,
			bool fadeFrom,
			double fadeGainFrom,
			double fadeOffFrom,
			bool fadeTo,
			double fadeGainTo,
			double fadeOffTo,
			const CameraModel::Rect& pic,
			double quantSigma,
			ResidualWorkspace& ws,
			double& outDxSrc,
			double& outDySrc,
			double& outCamSigmaPx,
			double& outMadRatio)
		{
			outDxSrc = 0.0;
			outDySrc = 0.0;
			outCamSigmaPx = 0.0;
			outMadRatio = 1.0;

			const int w = in.width;
			const int h = in.height;
			const double scale = static_cast<double>(in.sourceScale);
			if (!fromPlane || !toPlane || w < 32 || h < 24 || !(scale > 0.0))
				return false;

			const int xMin = std::max(0, static_cast<int>(std::floor(static_cast<double>(pic.left) / scale)));
			const int yMin = std::max(0, static_cast<int>(std::floor(static_cast<double>(pic.top) / scale)));
			const int xMax = std::min(w, static_cast<int>(std::ceil(static_cast<double>(pic.right) / scale)));
			const int yMax = std::min(h, static_cast<int>(std::ceil(static_cast<double>(pic.bottom) / scale)));
			const int activeW = xMax - xMin;
			const int activeH = yMax - yMin;
			if (activeW < 32 || activeH < 24)
				return false;

			// Choose power-of-2 coarse stride S in {2, 4, 8, 16} so coarse width sits near [64, 128].
			int coarseStride = 2;
			while (coarseStride < 16 && (activeW / (coarseStride * 2)) >= 64 && (activeH / (coarseStride * 2)) >= 36)
				coarseStride *= 2;
			const int midStride = std::max(1, coarseStride / 2);
			const int mw = activeW / midStride;
			const int mh = activeH / midStride;
			const int cw = mw / 2;
			const int ch = mh / 2;
			if (cw < 16 || ch < 12)
				return false;

			auto normFrom = [&](float v) -> float
			{
				return (fadeFrom && std::fabs(fadeGainFrom) > 1e-6)
					? static_cast<float>((static_cast<double>(v) - fadeOffFrom) / fadeGainFrom)
					: v;
			};
			auto normTo = [&](float v) -> float
			{
				return (fadeTo && std::fabs(fadeGainTo) > 1e-6)
					? static_cast<float>((static_cast<double>(v) - fadeOffTo) / fadeGainTo)
					: v;
			};

			// Build mid (mw x mh) via 2x2 anti-aliased taps at midStride, then coarse (cw x ch) as 2x2 of mid.
			const size_t midN = static_cast<size_t>(mw) * static_cast<size_t>(mh);
			const size_t coarseN = static_cast<size_t>(cw) * static_cast<size_t>(ch);
			ws.panMidA.resize(midN);
			ws.panMidB.resize(midN);
			ws.panCoarseA.resize(coarseN);
			ws.panCoarseB.resize(coarseN);

			const int tapOff = std::max(1, midStride / 2);
			for (int my = 0; my < mh; ++my)
			{
				const int sy0 = yMin + my * midStride;
				const int sy1 = std::min(yMax - 1, sy0 + tapOff);
				const size_t r0 = static_cast<size_t>(sy0) * static_cast<size_t>(w);
				const size_t r1 = static_cast<size_t>(sy1) * static_cast<size_t>(w);
				const size_t mRow = static_cast<size_t>(my) * static_cast<size_t>(mw);
				for (int mx = 0; mx < mw; ++mx)
				{
					const int sx0 = xMin + mx * midStride;
					const int sx1 = std::min(xMax - 1, sx0 + tapOff);
					const float a = 0.25f * (fromPlane[r0 + sx0] + fromPlane[r0 + sx1] + fromPlane[r1 + sx0] + fromPlane[r1 + sx1]);
					const float b = 0.25f * (toPlane[r0 + sx0] + toPlane[r0 + sx1] + toPlane[r1 + sx0] + toPlane[r1 + sx1]);
					ws.panMidA[mRow + mx] = normFrom(a);
					ws.panMidB[mRow + mx] = normTo(b);
				}
			}
			for (int cy = 0; cy < ch; ++cy)
			{
				const size_t mr0 = static_cast<size_t>(cy * 2) * static_cast<size_t>(mw);
				const size_t mr1 = static_cast<size_t>(cy * 2 + 1) * static_cast<size_t>(mw);
				const size_t cRow = static_cast<size_t>(cy) * static_cast<size_t>(cw);
				for (int cx = 0; cx < cw; ++cx)
				{
					const int mx0 = cx * 2;
					ws.panCoarseA[cRow + cx] = 0.25f * (ws.panMidA[mr0 + mx0] + ws.panMidA[mr0 + mx0 + 1] + ws.panMidA[mr1 + mx0] + ws.panMidA[mr1 + mx0 + 1]);
					ws.panCoarseB[cRow + cx] = 0.25f * (ws.panMidB[mr0 + mx0] + ws.panMidB[mr0 + mx0 + 1] + ws.panMidB[mr1 + mx0] + ws.panMidB[mr1 + mx0 + 1]);
				}
			}

			// Search range: +/- 1/8 (12.5%) of active picture width/height.
			const int maxShiftX = std::max(2, cw / 8);
			const int maxShiftY = std::max(2, ch / 8);
			const int cBorderX = maxShiftX + 1;
			const int cBorderY = maxShiftY + 1;
			if (cw <= 2 * cBorderX + 4 || ch <= 2 * cBorderY + 4)
				return false;

			auto evalPlaneMad = [&](const float* pa, const float* pb, int pw, int ph, int bx, int by, int stepY, int dx, int dy) -> double
			{
				const int x0 = std::max(bx, -dx);
				const int x1 = std::min(pw - bx, pw - dx);
				if (x1 <= x0)
					return 1e9;
				const int y0 = std::max(by, -dy);
				const int y1 = std::min(ph - by, ph - dy);
				if (y1 <= y0)
					return 1e9;
				float sum = 0.0f;
				int cnt = 0;
				for (int y = y0; y < y1; y += stepY)
				{
					const float* ra = pa + static_cast<size_t>(y) * static_cast<size_t>(pw);
					const float* rb = pb + static_cast<size_t>(y + dy) * static_cast<size_t>(pw) + dx;
					float rowSum = 0.0f;
					for (int x = x0; x < x1; ++x)
						rowSum += std::fabs(rb[x] - ra[x]);
					sum += rowSum;
					cnt += (x1 - x0);
				}
				return (cnt >= 32) ? (static_cast<double>(sum) / static_cast<double>(cnt)) : 1e9;
			};

			// Step 1 (M7-AUD-M4): Exhaustive unit-step (dx += 1, dy += 1) coarse sweep so fine-grained
			// textures lacking wide low-frequency stripes never skip their autocorrelation basin.
			int bestCx = 0;
			int bestCy = 0;
			double bestCMad = 1e9;
			const int cStepY = (ch >= 48) ? 2 : 1;
			for (int dy = -maxShiftY; dy <= maxShiftY; ++dy)
			{
				for (int dx = -maxShiftX; dx <= maxShiftX; ++dx)
				{
					const double m = evalPlaneMad(ws.panCoarseA.data(), ws.panCoarseB.data(), cw, ch, cBorderX, cBorderY, cStepY, dx, dy);
					if (m < bestCMad)
					{
						bestCMad = m;
						bestCx = dx;
						bestCy = dy;
					}
				}
			}
			// Full-density +/-1 polish around coarse winner when cStepY > 1.
			if (cStepY > 1 && bestCMad < 1e8)
			{
				const int cx0 = bestCx;
				const int cy0 = bestCy;
				bestCMad = 1e9;
				for (int oy = -1; oy <= 1; ++oy)
				{
					for (int ox = -1; ox <= 1; ++ox)
					{
						const int dx = std::max(-maxShiftX, std::min(maxShiftX, cx0 + ox));
						const int dy = std::max(-maxShiftY, std::min(maxShiftY, cy0 + oy));
						const double m = evalPlaneMad(ws.panCoarseA.data(), ws.panCoarseB.data(), cw, ch, cBorderX, cBorderY, 1, dx, dy);
						if (m < bestCMad)
						{
							bestCMad = m;
							bestCx = dx;
							bestCy = dy;
						}
					}
				}
			}
			if (bestCMad >= 1e8)
				return false;

			// Step 2: Refine at mid level (+/-2 around 2 * bestC).
			const int mBorderX = (maxShiftX + 1) * 2;
			const int mBorderY = (maxShiftY + 1) * 2;
			int bestMx = bestCx * 2;
			int bestMy = bestCy * 2;
			double bestMMad = 1e9;
			const int mStepY = (mh >= 96) ? 2 : 1;
			for (int oy = -2; oy <= 2; ++oy)
			{
				for (int ox = -2; ox <= 2; ++ox)
				{
					const int dx = bestCx * 2 + ox;
					const int dy = bestCy * 2 + oy;
					const double m = evalPlaneMad(ws.panMidA.data(), ws.panMidB.data(), mw, mh, mBorderX, mBorderY, mStepY, dx, dy);
					if (m < bestMMad)
					{
						bestMMad = m;
						bestMx = dx;
						bestMy = dy;
					}
				}
			}

			// Step 3 (M8): Pre-gather unmasked stratified samples ONCE into L1-resident ws.panFineSamples
			// while computing madSpatial & madGrad in the same pass (~50x faster than repeated full-plane sweeps).
			const double invGuardBlock = (in.guardBlockSrcPx > 0.0) ? (1.0 / in.guardBlockSrcPx) : 0.0;
			const int fBorderX = (maxShiftX + 1) * coarseStride + 2;
			const int fBorderY = (maxShiftY + 1) * coarseStride + 2;
			if (activeW <= 2 * fBorderX + 4 || activeH <= 2 * fBorderY + 4)
				return false;
			const int fStepX = std::max(2, (activeW - 2 * fBorderX) / 40);
			const int fStepY = std::max(2, (activeH - 2 * fBorderY) / 26);

			ws.panFineSamples.clear();
			double sumA = 0.0;
			double sumGrad = 0.0;
			int minSx = w, maxSx = 0, minSy = h, maxSy = 0;
			for (int y = yMin + fBorderY; y < yMax - fBorderY; y += fStepY)
			{
				const double sy = (static_cast<double>(y) + 0.5) * scale;
				const size_t row = static_cast<size_t>(y) * static_cast<size_t>(w);
				const size_t rowU = static_cast<size_t>(std::max(0, y - 1)) * static_cast<size_t>(w);
				const size_t rowD = static_cast<size_t>(std::min(h - 1, y + 1)) * static_cast<size_t>(w);
				for (int x = xMin + fBorderX; x < xMax - fBorderX; x += fStepX)
				{
					const double sx = (static_cast<double>(x) + 0.5) * scale;
					if (IsPanBlockExcluded(in, sx, sy, invGuardBlock))
						continue;
					const float va = normFrom(fromPlane[row + static_cast<size_t>(x)]);
					ws.panFineSamples.push_back(ResidualWorkspace::FinePanSample{ x, y, va });
					sumA += static_cast<double>(va);
					const float gx = 0.5f * std::fabs(normFrom(fromPlane[row + static_cast<size_t>(std::min(w - 1, x + 1))]) -
						normFrom(fromPlane[row + static_cast<size_t>(std::max(0, x - 1))]));
					const float gy = 0.5f * std::fabs(normFrom(fromPlane[rowD + static_cast<size_t>(x)]) -
						normFrom(fromPlane[rowU + static_cast<size_t>(x)]));
					sumGrad += std::hypot(static_cast<double>(gx), static_cast<double>(gy));
					if (x < minSx) minSx = x;
					if (x > maxSx) maxSx = x;
					if (y < minSy) minSy = y;
					if (y > maxSy) maxSy = y;
				}
			}
			const int sampleCnt = static_cast<int>(ws.panFineSamples.size());
			if (sampleCnt < 64)
				return false;

			const double meanA = sumA / static_cast<double>(sampleCnt);
			const double madGrad = sumGrad / static_cast<double>(sampleCnt);
			double sumDev = 0.0;
			for (int i = 0; i < sampleCnt; ++i)
				sumDev += std::fabs(static_cast<double>(ws.panFineSamples[static_cast<size_t>(i)].valA) - meanA);
			const double madSpatial = sumDev / static_cast<double>(sampleCnt);

			// Gate 1 (early-out before fine search): non-flat scene texture floor madSpatial > 4 * sigma_q.
			if (!(madSpatial > 4.0 * quantSigma))
				return false;

			const bool applyFadeTo = (fadeTo && std::fabs(fadeGainTo) > 1e-6);
			const float fadeToInv = applyFadeTo ? static_cast<float>(1.0 / fadeGainTo) : 1.0f;
			const float fadeToOff = applyFadeTo ? static_cast<float>(fadeOffTo) : 0.0f;
			const ResidualWorkspace::FinePanSample* samples = ws.panFineSamples.data();

			// Fast L1-cached integer shift evaluator (zero floor, zero bilinear, zero guard lookup).
			auto evalFineMadInt = [&](int dxI, int dyI) -> double
			{
				const bool allInBounds = (minSx + dxI >= xMin && maxSx + dxI < xMax &&
					minSy + dyI >= yMin && maxSy + dyI < yMax);
				float sum = 0.0f;
				int cnt = 0;
				if (allInBounds)
				{
					const ptrdiff_t deltaOff = static_cast<ptrdiff_t>(dyI) * static_cast<ptrdiff_t>(w) + static_cast<ptrdiff_t>(dxI);
					if (!applyFadeTo)
					{
						for (int i = 0; i < sampleCnt; ++i)
						{
							const ptrdiff_t idx = static_cast<ptrdiff_t>(samples[i].y) * static_cast<ptrdiff_t>(w) + static_cast<ptrdiff_t>(samples[i].x) + deltaOff;
							sum += std::fabs(toPlane[idx] - samples[i].valA);
						}
					}
					else
					{
						for (int i = 0; i < sampleCnt; ++i)
						{
							const ptrdiff_t idx = static_cast<ptrdiff_t>(samples[i].y) * static_cast<ptrdiff_t>(w) + static_cast<ptrdiff_t>(samples[i].x) + deltaOff;
							const float vb = (toPlane[idx] - fadeToOff) * fadeToInv;
							sum += std::fabs(vb - samples[i].valA);
						}
					}
					cnt = sampleCnt;
				}
				else
				{
					for (int i = 0; i < sampleCnt; ++i)
					{
						const int tx = samples[i].x + dxI;
						const int ty = samples[i].y + dyI;
						if (tx < xMin || tx >= xMax || ty < yMin || ty >= yMax)
							continue;
						float vb = toPlane[static_cast<size_t>(ty) * static_cast<size_t>(w) + static_cast<size_t>(tx)];
						if (applyFadeTo)
							vb = (vb - fadeToOff) * fadeToInv;
						sum += std::fabs(vb - samples[i].valA);
						++cnt;
					}
				}
				return (cnt >= 64) ? (static_cast<double>(sum) / static_cast<double>(cnt)) : 1e9;
			};

			// Fast L1-cached fractional translation evaluator: pure translation shares constant (ix, iy, w00..w11) across all samples!
			auto evalFineMad = [&](double dxF, double dyF) -> double
			{
				const int ix = static_cast<int>(std::floor(dxF));
				const int iy = static_cast<int>(std::floor(dyF));
				const float fx = static_cast<float>(dxF - static_cast<double>(ix));
				const float fy = static_cast<float>(dyF - static_cast<double>(iy));
				if (fx <= 1e-6f && fy <= 1e-6f)
					return evalFineMadInt(ix, iy);
				const float w00 = (1.0f - fx) * (1.0f - fy);
				const float w01 = fx * (1.0f - fy);
				const float w10 = (1.0f - fx) * fy;
				const float w11 = fx * fy;
				const bool allInBounds = (minSx + ix >= xMin && maxSx + ix + 1 < xMax &&
					minSy + iy >= yMin && maxSy + iy + 1 < yMax);
				float sum = 0.0f;
				int cnt = 0;
				if (allInBounds)
				{
					const ptrdiff_t deltaOff = static_cast<ptrdiff_t>(iy) * static_cast<ptrdiff_t>(w) + static_cast<ptrdiff_t>(ix);
					for (int i = 0; i < sampleCnt; ++i)
					{
						const ptrdiff_t base = static_cast<ptrdiff_t>(samples[i].y) * static_cast<ptrdiff_t>(w) + static_cast<ptrdiff_t>(samples[i].x) + deltaOff;
						float vb = w00 * toPlane[base] + w01 * toPlane[base + 1] +
							w10 * toPlane[base + w] + w11 * toPlane[base + w + 1];
						if (applyFadeTo)
							vb = (vb - fadeToOff) * fadeToInv;
						sum += std::fabs(vb - samples[i].valA);
					}
					cnt = sampleCnt;
				}
				else
				{
					for (int i = 0; i < sampleCnt; ++i)
					{
						const int tx = samples[i].x + ix;
						const int ty = samples[i].y + iy;
						if (tx < xMin || tx + 1 >= xMax || ty < yMin || ty + 1 >= yMax)
							continue;
						const size_t base = static_cast<size_t>(ty) * static_cast<size_t>(w) + static_cast<size_t>(tx);
						float vb = w00 * toPlane[base] + w01 * toPlane[base + 1] +
							w10 * toPlane[base + static_cast<size_t>(w)] + w11 * toPlane[base + static_cast<size_t>(w) + 1];
						if (applyFadeTo)
							vb = (vb - fadeToOff) * fadeToInv;
						sum += std::fabs(vb - samples[i].valA);
						++cnt;
					}
				}
				return (cnt >= 64) ? (static_cast<double>(sum) / static_cast<double>(cnt)) : 1e9;
			};

			int bestFx = bestMx * midStride;
			int bestFy = bestMy * midStride;
			double bestFMad = 1e9;
			// Coarse-to-fine integer refinement across midStride down to 1 pixel.
			for (int step = std::max(1, midStride / 2); step >= 1; step /= 2)
			{
				const int cx0 = bestFx;
				const int cy0 = bestFy;
				const int rad = (step == 1 && midStride >= 4) ? 1 : 2;
				for (int oy = -rad; oy <= rad; ++oy)
				{
					for (int ox = -rad; ox <= rad; ++ox)
					{
						const int dx = cx0 + ox * step;
						const int dy = cy0 + oy * step;
						const double m = evalFineMadInt(dx, dy);
						if (m < bestFMad)
						{
							bestFMad = m;
							bestFx = dx;
							bestFy = dy;
						}
					}
				}
				if (step == 1) break;
			}
			if (bestFMad >= 1e8)
				return false;

			// Parabolic sub-pixel polish (+/-0.5 input sample).
			double subX = 0.0, subY = 0.0;
			const double mL = evalFineMadInt(bestFx - 1, bestFy);
			const double mR = evalFineMadInt(bestFx + 1, bestFy);
			const double denomX = 2.0 * (mL - 2.0 * bestFMad + mR);
			if (mL < 1e8 && mR < 1e8 && denomX > 1e-7)
				subX = std::max(-0.5, std::min(0.5, (mL - mR) / denomX));
			const double mU = evalFineMadInt(bestFx, bestFy - 1);
			const double mD = evalFineMadInt(bestFx, bestFy + 1);
			const double denomY = 2.0 * (mU - 2.0 * bestFMad + mD);
			if (mU < 1e8 && mD < 1e8 && denomY > 1e-7)
				subY = std::max(-0.5, std::min(0.5, (mU - mD) / denomY));

			const double dxFinal = static_cast<double>(bestFx) + subX;
			const double dyFinal = static_cast<double>(bestFy) + subY;
			const double madComp = std::fmin(bestFMad, evalFineMad(dxFinal, dyFinal));
			const double madZero = evalFineMadInt(0, 0);

			// Strict 4-part derived physics/statistics gate (vetoes waterfalls, heavy film grain, flat frames & static overrides!):
			//  1) Non-flat scene texture floor (checked above): madSpatial > 4 * sigma_q.
			//  2) Global background cancellation sharpness: madComp / madSpatial <= 1/4 (R^2 >= 15/16 = 0.9375).
			outMadRatio = madComp / madSpatial;
			if (!(outMadRatio <= 0.25))
				return false;
			//  3) Genuine non-static whip-pan gain (P0 M8): require genuine camera motion (>= 1 working px = 2 src px @ P1)
			//     cutting MAD by >= 2x vs static zero shift; never override P7 on static tripod scenes (waterfalls / grain).
			const double shiftMag = std::hypot(dxFinal, dyFinal);
			if (!(shiftMag >= 1.0) || !(madComp <= 0.5 * madZero))
				return false;
			//  4) Peak uniqueness (aperture / flat-grain veto): minimum MAD on 8-direction ring at radius R >= 2 must exceed
			//     madComp / (1 - 3/20) = madComp / 0.85 (elementary 15% trough depth to reject periodic/aperture valleys).
			const double ringR = static_cast<double>(std::max(2, coarseStride / 2));
			static const double kDirX[8] = { 1.0, -1.0, 0.0, 0.0, 0.70710678, -0.70710678, 0.70710678, -0.70710678 };
			static const double kDirY[8] = { 0.0, 0.0, 1.0, -1.0, 0.70710678, 0.70710678, -0.70710678, -0.70710678 };
			double minRingMad = 1e9;
			for (int d = 0; d < 8; ++d)
			{
				const double mr = evalFineMad(dxFinal + kDirX[d] * ringR, dyFinal + kDirY[d] * ringR);
				if (mr < minRingMad)
					minRingMad = mr;
			}
			if (!(madComp <= 0.85 * minRingMad))
				return false;

			// Derived Lucas-Kanade registration uncertainty sigma_H = (madComp / madGrad) * scale, floored at 0.5 working px.
			// Cap at 5/2 = 2.5 working px (strictly below Stage A's kCellSizeHalfPx = 4 cell pitch so registration jitter
			// never bleeds across adjacent 4x4 matched-filter cells; M7-AUD-L3).
			const double lkSigmaSamples = madComp / std::fmax(madGrad, 1e-4);
			if (lkSigmaSamples > 2.5)
				return false;

			outDxSrc = dxFinal * scale;
			outDySrc = dyFinal * scale;
			outCamSigmaPx = std::fmax(0.5 * scale, lkSigmaSamples * scale);
			return true;
		}
	} // anonymous namespace

	bool EstimateFastPanCameraFallback(
		const Config& cfg,
		const ResidualInput& in,
		ResidualWorkspace& ws,
		FastPanCameraFallbackResult& out)
	{
		out = FastPanCameraFallbackResult{};
		if (!cfg.evaluationCameraStandIn || in.sceneDiscontinuity || in.dynamicTextureVeto)
			return false;
		if (!in.lumaPrev || !in.lumaCur || !in.lumaNext || in.width < 32 || in.height < 24 || !(in.sourceScale > 0.0f))
			return false;
		if (in.camPrevUsable && in.camNextUsable)
			return false;

		const double scale = static_cast<double>(in.sourceScale);
		CameraModel::Rect pic = in.picture;
		if (pic.Empty())
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(in.width) * scale));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(in.height) * scale));
		}
		const double quantSigma = cfg.QuantizationSigma();

		double maxSigPx = in.camSigmaPx;
		bool allUsable = true;

		if (!in.camPrevUsable)
		{
			double dxSrc = 0.0, dySrc = 0.0, sigPx = 0.0, madRatio = 1.0;
			if (EstimatePairTranslation2Dof(in, in.lumaPrev, in.lumaCur,
				in.fadePrev, in.fadeGainPrev, in.fadeOffsetPrev,
				false, 1.0, 0.0, pic, quantSigma, ws, dxSrc, dySrc, sigPx, madRatio))
			{
				out.camPrevToCur = IdentityHomography();
				out.camPrevToCur.h[2] = dxSrc;
				out.camPrevToCur.h[5] = dySrc;
				out.prevRecovered = true;
				out.prevMadRatio = madRatio;
				if (sigPx > maxSigPx) maxSigPx = sigPx;
			}
			else
			{
				allUsable = false;
			}
		}

		// Short-circuit pair 2 when pair 1 already failed (saves 50% CPU on rejected dynamic/static scenes).
		if (allUsable && !in.camNextUsable)
		{
			// Bidirectional: cur -> next; Causal two-back: lumaNext (Y_{t-2}) -> lumaPrev (Y_{t-1}).
			const float* fromP = in.causalTwoBack ? in.lumaNext : in.lumaCur;
			const float* toP = in.causalTwoBack ? in.lumaPrev : in.lumaNext;
			const bool fFrom = in.causalTwoBack ? in.fadeNext : false;
			const double gFrom = in.causalTwoBack ? in.fadeGainNext : 1.0;
			const double oFrom = in.causalTwoBack ? in.fadeOffsetNext : 0.0;
			const bool fTo = in.causalTwoBack ? in.fadePrev : in.fadeNext;
			const double gTo = in.causalTwoBack ? in.fadeGainPrev : in.fadeGainNext;
			const double oTo = in.causalTwoBack ? in.fadeOffsetPrev : in.fadeOffsetNext;

			double dxSrc = 0.0, dySrc = 0.0, sigPx = 0.0, madRatio = 1.0;
			if (EstimatePairTranslation2Dof(in, fromP, toP,
				fFrom, gFrom, oFrom, fTo, gTo, oTo, pic, quantSigma, ws, dxSrc, dySrc, sigPx, madRatio))
			{
				out.camCurToNext = IdentityHomography();
				out.camCurToNext.h[2] = dxSrc;
				out.camCurToNext.h[5] = dySrc;
				out.nextRecovered = true;
				out.nextMadRatio = madRatio;
				if (sigPx > maxSigPx) maxSigPx = sigPx;
			}
			else
			{
				allUsable = false;
			}
		}

		out.camSigmaPx = maxSigPx;
		return allUsable && (out.prevRecovered || out.nextRecovered);
	}

	bool ApplyFastPanCameraFallback(
		const Config& cfg,
		ResidualInput& inOut,
		ResidualWorkspace& ws,
		bool* outUsedFallback)
	{
		if (outUsedFallback)
			*outUsedFallback = false;
		if (inOut.camPrevUsable && inOut.camNextUsable)
			return true;
		if (!cfg.evaluationCameraStandIn)
			return false;   // production: the shared camera's "unusable" verdict stands (audit H2)
		FastPanCameraFallbackResult fb;
		if (!EstimateFastPanCameraFallback(cfg, inOut, ws, fb))
			return false;
		if (fb.prevRecovered)
		{
			inOut.camPrevToCur = fb.camPrevToCur;
			inOut.camPrevUsable = true;
		}
		if (fb.nextRecovered)
		{
			inOut.camCurToNext = fb.camCurToNext;
			inOut.camNextUsable = true;
		}
		if (fb.camSigmaPx > inOut.camSigmaPx)
			inOut.camSigmaPx = fb.camSigmaPx;
		if (outUsedFallback)
			*outUsedFallback = true;
		return true;
	}

	bool DetectFastObjectBlobs(
		const Config& cfg,
		const ResidualInput& in,
		ResidualWorkspace& ws,
		ResidualOutput& out)
	{
		out.Clear();
		out.causalMode = in.causalTwoBack;

		if (in.sceneDiscontinuity)
		{
			out.abstainReason |= AbstainReason::SceneDiscontinuity;
			return false;
		}
		if (!in.lumaPrev || !in.lumaCur || !in.lumaNext || in.width <= 0 || in.height <= 0 || !(in.sourceScale > 0.0f))
		{
			out.abstainReason |= AbstainReason::NoUsableCamera;
			return false;
		}

		// M7-1: Derived 2-DOF fast-pan camera translation fallback when P7 dropped on a coherent sports whip-pan.
		ResidualInput effIn = in;
		bool usedCamFallback = false;
		if (!effIn.camPrevUsable || !effIn.camNextUsable)
		{
			if (!ApplyFastPanCameraFallback(cfg, effIn, ws, &usedCamFallback))
			{
				out.abstainReason |= AbstainReason::NoUsableCamera;
				return false;
			}
		}
		out.usedCameraFallback = usedCamFallback;
		const ResidualInput& rIn = usedCamFallback ? effIn : in;

		// Prepare warps into frame t's plane:
		//  * mapToPrev = H_{t-1 -> t}^{-1}
		//  * mapToNext = H_{t -> t+1} (bidirectional) OR (H_{t-1 -> t} o H_{t-2 -> t-1})^{-1} (causal two-back)
		bool invPrevOk = false;
		const CameraModel::Params mapToPrev = InvertHomography(rIn.camPrevToCur, &invPrevOk);
		if (!invPrevOk)
		{
			out.abstainReason |= AbstainReason::NoUsableCamera;
			return false;
		}

		CameraModel::Params mapToNext = rIn.camCurToNext;
		if (rIn.causalTwoBack)
		{
			bool compOk = false;
			const CameraModel::Params hPrev2ToCur = ComposeHomography(rIn.camPrevToCur, rIn.camCurToNext, &compOk);
			bool inv2Ok = false;
			if (compOk)
				mapToNext = InvertHomography(hPrev2ToCur, &inv2Ok);
			if (!compOk || !inv2Ok)
			{
				out.abstainReason |= AbstainReason::NoUsableCamera;
				return false;
			}
			out.abstainReason |= AbstainReason::CausalNoLookAhead;
		}

		const int w = in.width;
		const int h = in.height;
		const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
		const double scale = static_cast<double>(in.sourceScale);

		CameraModel::Rect pic = in.picture;
		if (pic.Empty())
		{
			pic.left = 0;
			pic.top = 0;
			pic.right = static_cast<int>(std::lround(static_cast<double>(w) * scale));
			pic.bottom = static_cast<int>(std::lround(static_cast<double>(h) * scale));
		}
		const double picCx = pic.CentreX();
		const double picCy = pic.CentreY();
		const double picH = static_cast<double>(pic.Height());
		const double maxMinorDiamSrcPx = cfg.maxMinorAxisFrac * picH;
		// Exact circular cross-section area bound (pi/4) * d_max^2 (Rule 1: tight player masking, preserves balls & streaks).
		const double maxLargeObjAreaSrcPx2 = (0.25 * kPi) * maxMinorDiamSrcPx * maxMinorDiamSrcPx;
		const uint32_t effectiveCap = EffectiveMaxActiveCells(cfg, ActivePictureCellCount(pic, scale));
		out.effectiveMaxActiveCells = effectiveCap;

		const bool hasChroma = cfg.enableChromaResidual &&
			in.cbPrev != nullptr && in.cbCur != nullptr && in.cbNext != nullptr &&
			in.crPrev != nullptr && in.crCur != nullptr && in.crNext != nullptr;
		const int chromaW = (hasChroma && in.chromaWidth > 0) ? in.chromaWidth : w;
		const int chromaH = (hasChroma && in.chromaHeight > 0) ? in.chromaHeight : h;
		const bool subsampledChroma = hasChroma && (chromaW != w || chromaH != h);
		const double cScaleX = subsampledChroma ? (scale * static_cast<double>(w) / static_cast<double>(chromaW)) : scale;
		const double cScaleY = subsampledChroma ? (scale * static_cast<double>(h) / static_cast<double>(chromaH)) : scale;
		const double invCScaleX = 1.0 / cScaleX;
		const double invCScaleY = 1.0 / cScaleY;
		auto activeBoundsAxisD = [](double picLo, double picHi, double sc, double invSc, int dim, double& loOut, double& hiOut)
		{
			const double hiLim = (std::max)(0.0, static_cast<double>(dim - 1));
			loOut = (std::max)(0.0, (std::min)(hiLim, std::ceil(picLo * invSc - 1e-4)));
			hiOut = (picHi >= hiLim * sc + 0.5)
				? hiLim
				: (std::max)(loOut, (std::min)(hiLim, std::floor(picHi * invSc + 1e-4) - 1.0));
		};
		double minValidCX = 0.0, maxValidCX = static_cast<double>(chromaW - 1);
		double minValidCY = 0.0, maxValidCY = static_cast<double>(chromaH - 1);
		activeBoundsAxisD(static_cast<double>(pic.left), static_cast<double>(pic.right), cScaleX, invCScaleX, chromaW, minValidCX, maxValidCX);
		activeBoundsAxisD(static_cast<double>(pic.top), static_cast<double>(pic.bottom), cScaleY, invCScaleY, chromaH, minValidCY, maxValidCY);
		out.chromaUsed = hasChroma;

		BuildLargeObjectMasks(in, maxLargeObjAreaSrcPx2, cfg.enableP8NvofSplit, ws);
		// Build 1-block dilated contact map around ANY P8 Label::Object block (including thin tennis racquets,
		// baseball bats, and hockey sticks smaller than maxLargeObjAreaSrcPx2) for Stage B active-strike verification.
		ws.anyObjectContactBlocks.clear();
		if (in.blockLabels != nullptr && in.guardGridW > 0 && in.guardGridH > 0)
		{
			const size_t gn = static_cast<size_t>(in.guardGridW) * static_cast<size_t>(in.guardGridH);
			ws.anyObjectContactBlocks.assign(gn, 0u);
			for (int gy = 0; gy < in.guardGridH; ++gy)
			{
				for (int gx = 0; gx < in.guardGridW; ++gx)
				{
					if (in.blockLabels[static_cast<size_t>(gy) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gx)] !=
						static_cast<uint8_t>(CameraModel::Label::Object))
						continue;
					for (int dy = -1; dy <= 1; ++dy)
					{
						const int ny = gy + dy;
						if (ny < 0 || ny >= in.guardGridH) continue;
						for (int dx = -1; dx <= 1; ++dx)
						{
							const int nx = gx + dx;
							if (nx < 0 || nx >= in.guardGridW) continue;
							ws.anyObjectContactBlocks[static_cast<size_t>(ny) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(nx)] = 1u;
						}
					}
				}
			}
		}

		// Camera registration uncertainty converted to input-sample gradient units: sigma_H_src / sourceScale.
		const double sigmaHInSamples = std::fmax(0.0, rIn.camSigmaPx) / scale;
		const double sigmaHInChromaSamples = subsampledChroma
			? (std::fmax(0.0, rIn.camSigmaPx) / std::sqrt(cScaleX * cScaleY))
			: sigmaHInSamples;
		const bool needRefGradY = (sigmaHInSamples > 0.0 && in.edgeMagMap == nullptr);
		const bool needRefGradChroma = (hasChroma && sigmaHInChromaSamples > 0.0);

		ws.gpuSparseClean = false;
		ws.diffMinus.assign(n, 0.0f);
		ws.signedResY.assign(n, 0.0f);
		ws.zMapY.assign(n, 0.0f);
		ws.sigmaDiffY.assign(n, 0.0f);
		ws.bilinErrY.assign(n, 0.0f);
		if (needRefGradY)
			ws.refGradY.assign(n, 0.0f);
		ws.bgLuma.assign(n, 0.0f);
		ws.sampleMask.assign(n, 0);
		if (hasChroma)
		{
			ws.signedResCb.assign(n, 0.0f);
			ws.signedResCr.assign(n, 0.0f);
			ws.bilinErrCb.assign(n, 0.0f);
			ws.bilinErrCr.assign(n, 0.0f);
			if (needRefGradChroma)
			{
				ws.refGradCb.assign(n, 0.0f);
				ws.refGradCr.assign(n, 0.0f);
			}
			ws.chi2Map.assign(n, 0.0f);
		}

		const bool needMadLuma = (in.grainVarMap == nullptr && in.uniformGrainSigma < 0.0);
		const bool needMadChroma = hasChroma && (in.uniformChromaGrainSigma < 0.0 && in.grainVarMap == nullptr && in.uniformGrainSigma < 0.0);
		ws.madScratch.clear();
		ws.madScratchCb.clear();
		ws.madScratchCr.clear();

		const bool hasGuardGrid = (in.guardGridW > 0 && in.guardGridH > 0 && in.guardBlockSrcPx > 0.0);
		const double invGuardBlock = hasGuardGrid ? (1.0 / in.guardBlockSrcPx) : 0.0;
		double minValidX = 0.0, maxValidX = static_cast<double>(w - 1);
		double minValidY = 0.0, maxValidY = static_cast<double>(h - 1);
		activeBoundsAxisD(static_cast<double>(pic.left), static_cast<double>(pic.right), scale, 1.0 / scale, w, minValidX, maxValidX);
		activeBoundsAxisD(static_cast<double>(pic.top), static_cast<double>(pic.bottom), scale, 1.0 / scale, h, minValidY, maxValidY);

		// Pass 1a: compute camera-compensated 3-frame same-polarity residuals and collect MAD samples if needed.
		for (int hy = 0; hy < h; ++hy)
		{
			const double sy = (static_cast<double>(hy) + 0.5) * scale;
			const bool yInPic = (sy >= static_cast<double>(pic.top) && sy < static_cast<double>(pic.bottom));
			const int gby = hasGuardGrid ? std::min(std::max(static_cast<int>(std::floor(sy * invGuardBlock)), 0), in.guardGridH - 1) : 0;

			for (int hx = 0; hx < w; ++hx)
			{
				const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(w) + static_cast<size_t>(hx);
				if (!yInPic)
					continue;
				const double sx = (static_cast<double>(hx) + 0.5) * scale;
				if (sx < static_cast<double>(pic.left) || sx >= static_cast<double>(pic.right))
					continue;

				bool isCameraBlock = true;
				uint8_t sflags = 0;
				if (hasGuardGrid)
				{
					const int gbx = std::min(std::max(static_cast<int>(std::floor(sx * invGuardBlock)), 0), in.guardGridW - 1);
					const size_t gidx = static_cast<size_t>(gby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gbx);
					if (in.blockExcluded && in.blockExcluded[gidx] != 0)
						continue;
					if (in.waterProb && static_cast<double>(in.waterProb[gidx]) >= kWaterProbThreshold)
						continue;
					if (in.blockLabels)
					{
						const uint8_t lbl = in.blockLabels[gidx];
						if (lbl == static_cast<uint8_t>(CameraModel::Label::Overlay))
							continue;
						isCameraBlock = (lbl == static_cast<uint8_t>(CameraModel::Label::Camera));
					}
					if (!ws.largeObjectBlocks.empty() && ws.largeObjectBlocks[gidx] != 0)
					{
						if (ws.largeObjectBorderBlocks.empty() || ws.largeObjectBorderBlocks[gidx] == 0)
							continue;
						sflags |= kSampleLargeObjBorder | kSampleNearLargeObj;
					}
					if (!ws.p8SplitBlocks.empty() && ws.p8SplitBlocks[gidx] != 0)
						sflags |= kSampleP8Split;
					if (!ws.nearLargeObjectBlocks.empty() && ws.nearLargeObjectBlocks[gidx] != 0)
						sflags |= kSampleNearLargeObj;
				}

				const double xc = sx - picCx;
				const double yc = sy - picCy;
				double pxC = 0.0, pyC = 0.0;
				double nxC = 0.0, nyC = 0.0;
				CameraModel::Apply(mapToPrev, xc, yc, &pxC, &pyC);
				CameraModel::Apply(mapToNext, xc, yc, &nxC, &nyC);

				const double hPrevX = (pxC + picCx) / scale - 0.5;
				const double hPrevY = (pyC + picCy) / scale - 0.5;
				const double hNextX = (nxC + picCx) / scale - 0.5;
				const double hNextY = (nyC + picCy) / scale - 0.5;

				// Exclude frame borders newly uncovered by camera motion (prevents border pan artifacts).
				if (!CameraModel::IsFiniteBits(hPrevX) || !CameraModel::IsFiniteBits(hPrevY) ||
					!CameraModel::IsFiniteBits(hNextX) || !CameraModel::IsFiniteBits(hNextY) ||
					hPrevX < minValidX || hPrevX > maxValidX || hPrevY < minValidY || hPrevY > maxValidY ||
					hNextX < minValidX || hNextX > maxValidX || hNextY < minValidY || hNextY > maxValidY)
					continue;

				const double curY = static_cast<double>(in.lumaCur[idx]);
				const double prevY = ApplyFadeNorm(BilinearSafe(in.lumaPrev, w, h, hPrevX, hPrevY), in.fadePrev, in.fadeGainPrev, in.fadeOffsetPrev);
				const double nextY = ApplyFadeNorm(BilinearSafe(in.lumaNext, w, h, hNextX, hNextY), in.fadeNext, in.fadeGainNext, in.fadeOffsetNext);
				const double dm = curY - prevY;
				const double dp = curY - nextY;
				const double rY = SamePolarityResidual(dm, dp);
				const double bPrevY = BilinearCurvatureBound(in.lumaPrev, w, h, hPrevX, hPrevY, in.fadePrev, in.fadeGainPrev);
				const double bNextY = BilinearCurvatureBound(in.lumaNext, w, h, hNextX, hNextY, in.fadeNext, in.fadeGainNext);

				ws.diffMinus[idx] = static_cast<float>(dm);
				ws.signedResY[idx] = static_cast<float>(rY);
				ws.bilinErrY[idx] = static_cast<float>(std::fmin(bPrevY, bNextY));
				if (needRefGradY)
				{
					// Exact 3-frame null-hypothesis Taylor bound on SamePolarityResidual(I_cur - I_prev(H_prev), I_cur - I_next(H_next)):
					// under H0 (static background edge), the gradient exists in ALL 3 frames -> min(g_cur, g_prev, g_next).
					// Moving balls on smooth bg have g_prev = g_next = 0 (zero self-suppression); balls crossing bright pitch lines
					// have small g_cur (preventing background-line edge carving/splitting); static panning lines stay large in all 3!
					const double gCurY = ContGradInt(in.lumaCur, w, h, hx, hy);
					double gMinY = 0.0;
					if (gCurY > 0.0)
					{
						const double gPrevY = ContGradAt(in.lumaPrev, w, h, hPrevX, hPrevY, in.fadePrev, in.fadeGainPrev);
						if (gPrevY > 0.0)
						{
							const double gNextY = ContGradAt(in.lumaNext, w, h, hNextX, hNextY, in.fadeNext, in.fadeGainNext);
							gMinY = std::fmin(gCurY, std::fmin(gPrevY, gNextY));
						}
					}
					ws.refGradY[idx] = static_cast<float>(gMinY);
				}
				ws.bgLuma[idx] = static_cast<float>(0.5 * (prevY + nextY));
				ws.sampleMask[idx] = static_cast<uint8_t>(sflags | kSampleValid);

				if (needMadLuma && isCameraBlock && ((hx & 1) == 0) && ((hy & 1) == 0))
					ws.madScratch.push_back(static_cast<float>(dm));

				if (hasChroma)
				{
					int chx = hx;
					int chy = hy;
					double cPrevX = hPrevX;
					double cPrevY = hPrevY;
					double cNextX = hNextX;
					double cNextY = hNextY;
					bool chromaBoundsOk = true;
					if (subsampledChroma)
					{
						chx = std::min(std::max(static_cast<int>(std::floor(sx * invCScaleX)), 0), chromaW - 1);
						chy = std::min(std::max(static_cast<int>(std::floor(sy * invCScaleY)), 0), chromaH - 1);
						const double csx = (static_cast<double>(chx) + 0.5) * cScaleX;
						const double csy = (static_cast<double>(chy) + 0.5) * cScaleY;
						double cpxC = 0.0, cpyC = 0.0, cnxC = 0.0, cnyC = 0.0;
						CameraModel::Apply(mapToPrev, csx - picCx, csy - picCy, &cpxC, &cpyC);
						CameraModel::Apply(mapToNext, csx - picCx, csy - picCy, &cnxC, &cnyC);
						cPrevX = (cpxC + picCx) * invCScaleX - 0.5;
						cPrevY = (cpyC + picCy) * invCScaleY - 0.5;
						cNextX = (cnxC + picCx) * invCScaleX - 0.5;
						cNextY = (cnyC + picCy) * invCScaleY - 0.5;
						chromaBoundsOk = CameraModel::IsFiniteBits(cPrevX) && CameraModel::IsFiniteBits(cPrevY) &&
							CameraModel::IsFiniteBits(cNextX) && CameraModel::IsFiniteBits(cNextY) &&
							cPrevX >= minValidCX && cPrevX <= maxValidCX && cPrevY >= minValidCY && cPrevY <= maxValidCY &&
							cNextX >= minValidCX && cNextX <= maxValidCX && cNextY >= minValidCY && cNextY <= maxValidCY;
					}
					if (chromaBoundsOk)
					{
						const size_t cidx = static_cast<size_t>(chy) * static_cast<size_t>(chromaW) + static_cast<size_t>(chx);
						const double curCb = static_cast<double>(in.cbCur[cidx]);
						// Zero-centered planar chroma has neutral = 0, so its fade offset neutral*(1 - g) is 0.0 (never luma's fadeOffset).
						const double prevCb = ApplyFadeNorm(BilinearSafe(in.cbPrev, chromaW, chromaH, cPrevX, cPrevY), in.fadePrev, in.fadeGainPrev, 0.0);
						const double nextCb = ApplyFadeNorm(BilinearSafe(in.cbNext, chromaW, chromaH, cNextX, cNextY), in.fadeNext, in.fadeGainNext, 0.0);
						const double dmCb = curCb - prevCb;
						const double dpCb = curCb - nextCb;
						ws.signedResCb[idx] = static_cast<float>(SamePolarityResidual(dmCb, dpCb));
						const double bPrevCb = BilinearCurvatureBound(in.cbPrev, chromaW, chromaH, cPrevX, cPrevY, in.fadePrev, in.fadeGainPrev);
						const double bNextCb = BilinearCurvatureBound(in.cbNext, chromaW, chromaH, cNextX, cNextY, in.fadeNext, in.fadeGainNext);
						ws.bilinErrCb[idx] = static_cast<float>(std::fmin(bPrevCb, bNextCb));

						const double curCr = static_cast<double>(in.crCur[cidx]);
						const double prevCr = ApplyFadeNorm(BilinearSafe(in.crPrev, chromaW, chromaH, cPrevX, cPrevY), in.fadePrev, in.fadeGainPrev, 0.0);
						const double nextCr = ApplyFadeNorm(BilinearSafe(in.crNext, chromaW, chromaH, cNextX, cNextY), in.fadeNext, in.fadeGainNext, 0.0);
						const double dmCr = curCr - prevCr;
						const double dpCr = curCr - nextCr;
						ws.signedResCr[idx] = static_cast<float>(SamePolarityResidual(dmCr, dpCr));
						const double bPrevCr = BilinearCurvatureBound(in.crPrev, chromaW, chromaH, cPrevX, cPrevY, in.fadePrev, in.fadeGainPrev);
						const double bNextCr = BilinearCurvatureBound(in.crNext, chromaW, chromaH, cNextX, cNextY, in.fadeNext, in.fadeGainNext);
						ws.bilinErrCr[idx] = static_cast<float>(std::fmin(bPrevCr, bNextCr));
						if (needRefGradChroma)
						{
							const double gCurCb = ContGradInt(in.cbCur, chromaW, chromaH, chx, chy);
							double gMinCb = 0.0;
							if (gCurCb > 0.0)
							{
								const double gPrevCb = ContGradAt(in.cbPrev, chromaW, chromaH, cPrevX, cPrevY, in.fadePrev, in.fadeGainPrev);
								if (gPrevCb > 0.0)
								{
									const double gNextCb = ContGradAt(in.cbNext, chromaW, chromaH, cNextX, cNextY, in.fadeNext, in.fadeGainNext);
									gMinCb = std::fmin(gCurCb, std::fmin(gPrevCb, gNextCb));
								}
							}
							ws.refGradCb[idx] = static_cast<float>(gMinCb);

							const double gCurCr = ContGradInt(in.crCur, chromaW, chromaH, chx, chy);
							double gMinCr = 0.0;
							if (gCurCr > 0.0)
							{
								const double gPrevCr = ContGradAt(in.crPrev, chromaW, chromaH, cPrevX, cPrevY, in.fadePrev, in.fadeGainPrev);
								if (gPrevCr > 0.0)
								{
									const double gNextCr = ContGradAt(in.crNext, chromaW, chromaH, cNextX, cNextY, in.fadeNext, in.fadeGainNext);
									gMinCr = std::fmin(gCurCr, std::fmin(gPrevCr, gNextCr));
								}
							}
							ws.refGradCr[idx] = static_cast<float>(gMinCr);
						}

						if (needMadChroma && isCameraBlock && ((hx & 1) == 0) && ((hy & 1) == 0))
						{
							ws.madScratchCb.push_back(static_cast<float>(dmCb));
							ws.madScratchCr.push_back(static_cast<float>(dmCr));
						}
					}
				}
			}
		}

		// Derived baseline noise floor: 2*sigma_g^2 + 2*sigma_q^2.
		const double sigmaQ = cfg.QuantizationSigma();
		const double twoSigmaQ2 = 2.0 * sigmaQ * sigmaQ;

		double baseDiffVarLuma = twoSigmaQ2;
		if (in.uniformGrainSigma >= 0.0)
			baseDiffVarLuma = 2.0 * in.uniformGrainSigma * in.uniformGrainSigma + twoSigmaQ2;
		else if (needMadLuma)
		{
			uint32_t nzCnt = 0;
			bool fellBack = false;
			const double madDiffSigma = EstimateDiffSigmaFromMad(ws.madScratch, sigmaQ, &nzCnt, &fellBack);
			out.madNonZeroSamples = nzCnt;
			out.madFellBackToQuant = fellBack;
			baseDiffVarLuma = std::fmax(madDiffSigma * madDiffSigma, twoSigmaQ2);
		}
		out.noiseSigmaEst = static_cast<float>(std::sqrt(baseDiffVarLuma));
		out.usedNoiseStandIn = needMadLuma;   // the private MAD floor ran (evaluation only: the tracker refuses it in production)

		double baseDiffVarCb = baseDiffVarLuma;
		double baseDiffVarCr = baseDiffVarLuma;
		if (hasChroma)
		{
			if (in.uniformChromaGrainSigma >= 0.0)
			{
				baseDiffVarCb = 2.0 * in.uniformChromaGrainSigma * in.uniformChromaGrainSigma + twoSigmaQ2;
				baseDiffVarCr = baseDiffVarCb;
			}
			else if (needMadChroma)
			{
				const double madCb = EstimateDiffSigmaFromMad(ws.madScratchCb, sigmaQ);
				const double madCr = EstimateDiffSigmaFromMad(ws.madScratchCr, sigmaQ);
				baseDiffVarCb = std::fmax(madCb * madCb, twoSigmaQ2);
				baseDiffVarCr = std::fmax(madCr * madCr, twoSigmaQ2);
			}
		}

		const double seedSigma = cfg.seedSigma;
		const double growSigma = cfg.growSigma;
		// Exact uniform per-sample floor for a streak triggering the 4x4 matched filter: k_seed / 4 = 1.0 sigma.
		const double streakSampleSigma = seedSigma / static_cast<double>(kCellSizeHalfPx);
		// Exact Bonferroni-calibrated 2x2 sub-quad (M = 4) and joint 4-sample directional line chord (M_tot = 14) thresholds.
		const double quadSeedSigma = BonferroniSigmaForTrials(seedSigma, kSubQuadCount);
		const double quadSampleSigma = quadSeedSigma / static_cast<double>(kSubQuadSizeHalfPx);
		const double dirLineSeedSigma = BonferroniSigmaForTrials(seedSigma, kCombinedSubCellFilterTrials);
		const double dirSampleSigma = dirLineSeedSigma / static_cast<double>(kSubQuadSizeHalfPx);
		const double seedChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(seedSigma) : 0.0;
		const double growChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(growSigma) : 0.0;
		const double streakChi2Dof3 = hasChroma ? Chi2Dof3ThresholdForSigma(streakSampleSigma) : 0.0;
		const double quadSeedChi2Dof3 = hasChroma
			? Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(seedSigma) / static_cast<double>(kSubQuadCount))
			: 0.0;
		const double dirLineSeedChi2Dof3 = hasChroma
			? Chi2Dof3ThresholdForTail(BivariateSameSignTailRhoHalf(seedSigma) / static_cast<double>(kCombinedSubCellFilterTrials))
			: 0.0;
		// Uniform 2x2 sub-quad & 1x4 directional chord chi2 scale by N = 4, so per-sample floor is seedChi2 / 4.
		const double quadSampleChi2Dof3 = hasChroma
			? (quadSeedChi2Dof3 / static_cast<double>(kSubQuadSizeHalfPx * kSubQuadSizeHalfPx))
			: 0.0;
		const double dirSampleChi2Dof3 = hasChroma
			? (dirLineSeedChi2Dof3 / static_cast<double>(kSubQuadSizeHalfPx * kSubQuadSizeHalfPx))
			: 0.0;

		const bool hasGrainGrid = (in.grainVarMap != nullptr && in.grainGridW > 0 && in.grainGridH > 0 && in.grainBlockSrcPx > 0.0);
		const double invGrainBlock = hasGrainGrid ? (1.0 / in.grainBlockSrcPx) : 0.0;

		const int cellW = (w + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		const int cellH = (h + kCellSizeHalfPx - 1) / kCellSizeHalfPx;
		ws.cells.assign(static_cast<size_t>(cellW) * static_cast<size_t>(cellH), CellDescriptor{});
		ws.activeCellIndices.clear();
		uint32_t totalActiveCells = 0;

		// Pass 1b: local noise/gradient normalization + 4x4 cell & 2x2 sub-quad Neyman-Pearson matched-filter reduction.
		for (int cy = 0; cy < cellH; ++cy)
		{
			const int y0 = cy * kCellSizeHalfPx;
			const int y1 = std::min(y0 + kCellSizeHalfPx, h);
			for (int cx = 0; cx < cellW; ++cx)
			{
				const int x0 = cx * kCellSizeHalfPx;
				const int x1 = std::min(x0 + kCellSizeHalfPx, w);

				double maxAbsZ = 0.0;
				double sumSignedZ = 0.0;
				double sumSignedZCb = 0.0;
				double sumSignedZCr = 0.0;
				double maxChi2 = 0.0;
				double quadSumZ[kSubQuadCount] = { 0.0, 0.0, 0.0, 0.0 };
				double quadSumZCb[kSubQuadCount] = { 0.0, 0.0, 0.0, 0.0 };
				double quadSumZCr[kSubQuadCount] = { 0.0, 0.0, 0.0, 0.0 };
				uint16_t quadAct[kSubQuadCount] = { 0, 0, 0, 0 };
				uint8_t quadHasBorder[kSubQuadCount] = { 0, 0, 0, 0 };
				double dirSumZ[kDirLineChordCount] = {};
				double dirSumZCb[kDirLineChordCount] = {};
				double dirSumZCr[kDirLineChordCount] = {};
				uint8_t dirAct[kDirLineChordCount] = {};
				uint8_t dirPosSup[kDirLineChordCount] = {};
				uint8_t dirNegSup[kDirLineChordCount] = {};
				uint8_t dirChrSup[kDirLineChordCount] = {};
				uint8_t dirHasBorder[kDirLineChordCount] = {};
				uint8_t dirHasSysEdge[kDirLineChordCount] = {};
				uint16_t activeCnt = 0;
				uint16_t growCnt = 0;

				for (int hy = y0; hy < y1; ++hy)
				{
					const double sy = (static_cast<double>(hy) + 0.5) * scale;
					const int gby = hasGrainGrid ? (std::min)((std::max)(static_cast<int>(std::floor((sy - in.grainOriginSrcY) * invGrainBlock)), 0), in.grainGridH - 1) : 0;
					const int qy = (hy - y0) >> 1;

					for (int hx = x0; hx < x1; ++hx)
					{
						const size_t idx = static_cast<size_t>(hy) * static_cast<size_t>(w) + static_cast<size_t>(hx);
						if ((ws.sampleMask[idx] & kSampleValid) == 0)
							continue;
						const int qIdx = (qy << 1) | ((hx - x0) >> 1);

						double diffVar = baseDiffVarLuma;
						if (hasGrainGrid)
						{
							const double sx = (static_cast<double>(hx) + 0.5) * scale;
							const int gbx = (std::min)((std::max)(static_cast<int>(std::floor((sx - in.grainOriginSrcX) * invGrainBlock)), 0), in.grainGridW - 1);
							const double gv = std::fmax(0.0, static_cast<double>(in.grainVarMap[static_cast<size_t>(gby) * static_cast<size_t>(in.grainGridW) + static_cast<size_t>(gbx)]));
							diffVar = 2.0 * gv + twoSigmaQ2;
						}

						const double gradY = in.edgeMagMap
							? static_cast<double>(in.edgeMagMap[idx])
							: (needRefGradY ? static_cast<double>(ws.refGradY[idx]) : 0.0);
						const double regTermY = sigmaHInSamples * gradY;
						const double bilinY = static_cast<double>(ws.bilinErrY[idx]);
						const double borderVarMul = ((ws.sampleMask[idx] & kSampleLargeObjBorder) != 0) ? kLargeObjBorderVarMul : 1.0;
						const double sigmaY = std::sqrt(std::fmax((diffVar + regTermY * regTermY + bilinY * bilinY) * borderVarMul, 1e-24));
						const double zY = static_cast<double>(ws.signedResY[idx]) / sigmaY;
						const double absZY = std::fabs(zY);

						ws.sigmaDiffY[idx] = static_cast<float>(sigmaY);
						ws.zMapY[idx] = static_cast<float>(zY);

						++activeCnt;
						sumSignedZ += zY;
						++quadAct[qIdx];
						quadSumZ[qIdx] += zY;
						if ((ws.sampleMask[idx] & kSampleLargeObjBorder) != 0)
							quadHasBorder[qIdx] = 1;
						if (absZY > maxAbsZ)
							maxAbsZ = absZY;

						bool isSeed = (absZY >= seedSigma);
						bool isGrow = (absZY >= growSigma);
						bool isStreakPx = (absZY >= streakSampleSigma);
						bool isQuadPx = (absZY >= quadSampleSigma);
						double zCb = 0.0, zCr = 0.0;
						if (hasChroma)
						{
							const double gradCb = needRefGradChroma ? static_cast<double>(ws.refGradCb[idx]) : 0.0;
							const double gradCr = needRefGradChroma ? static_cast<double>(ws.refGradCr[idx]) : 0.0;
							const double cVarCb = hasGrainGrid ? diffVar : baseDiffVarCb;
							const double cVarCr = hasGrainGrid ? diffVar : baseDiffVarCr;
							const double regCb = sigmaHInChromaSamples * gradCb;
							const double regCr = sigmaHInChromaSamples * gradCr;
							const double bilinCb = static_cast<double>(ws.bilinErrCb[idx]);
							const double bilinCr = static_cast<double>(ws.bilinErrCr[idx]);
							const double sigmaCb = std::sqrt(std::fmax((cVarCb + regCb * regCb + bilinCb * bilinCb) * borderVarMul, 1e-24));
							const double sigmaCr = std::sqrt(std::fmax((cVarCr + regCr * regCr + bilinCr * bilinCr) * borderVarMul, 1e-24));
							zCb = static_cast<double>(ws.signedResCb[idx]) / sigmaCb;
							zCr = static_cast<double>(ws.signedResCr[idx]) / sigmaCr;
							const double chi2 = zY * zY + zCb * zCb + zCr * zCr;
							ws.chi2Map[idx] = static_cast<float>(chi2);
							sumSignedZCb += zCb;
							sumSignedZCr += zCr;
							quadSumZCb[qIdx] += zCb;
							quadSumZCr[qIdx] += zCr;
							if (chi2 > maxChi2)
								maxChi2 = chi2;
							if (chi2 >= seedChi2Dof3) isSeed = true;
							if (chi2 >= growChi2Dof3) isGrow = true;
							if (chi2 >= streakChi2Dof3) isStreakPx = true;
							if (chi2 >= quadSampleChi2Dof3) isQuadPx = true;
						}

						const int lx = hx - x0;
						const int ly = hy - y0;
						const uint16_t dMask = DirChordsForLocalXY(lx, ly);
						const uint8_t isBdr = ((ws.sampleMask[idx] & kSampleLargeObjBorder) != 0) ? 1u : 0u;
						// Coherent 1D background edge guard: where systematic warp/bilinear variance >= independent grain variance,
						// 4 collinear edge errors add coherently (16*V_sys, not 4*V_sys), so exclude from i.i.d. 1x4 chord boosting.
						const uint8_t isSysEdge = (ws.signedResY[idx] != 0.0f && (regTermY * regTermY + bilinY * bilinY >= diffVar)) ? 1u : 0u;
						for (int dc = 0; dc < kDirLineChordCount; ++dc)
						{
							if ((dMask & (1u << dc)) == 0u)
								continue;
							++dirAct[dc];
							dirSumZ[dc] += zY;
							if (isBdr) dirHasBorder[dc] = 1u;
							if (isSysEdge) dirHasSysEdge[dc] = 1u;
							if (zY >= dirSampleSigma) ++dirPosSup[dc];
							else if (zY <= -dirSampleSigma) ++dirNegSup[dc];
							if (hasChroma)
							{
								dirSumZCb[dc] += zCb;
								dirSumZCr[dc] += zCr;
								if (static_cast<double>(ws.chi2Map[idx]) >= dirSampleChi2Dof3) ++dirChrSup[dc];
							}
						}

						if (isSeed) ws.sampleMask[idx] |= kSampleSeed;
						if (isGrow)
						{
							ws.sampleMask[idx] |= kSampleGrow;
							++growCnt;
						}
						if (isStreakPx) ws.sampleMask[idx] |= kSampleStreakEligible;
						if (isQuadPx) ws.sampleMask[idx] |= kSampleQuadEligible;
					}
				}

				const size_t cidx = static_cast<size_t>(cy) * static_cast<size_t>(cellW) + static_cast<size_t>(cx);
				CellDescriptor& desc = ws.cells[cidx];
				desc.activeCount = activeCnt;
				desc.growCount = growCnt;
				desc.maxAbsZ = static_cast<float>(maxAbsZ);
				desc.maxChi2 = static_cast<float>(maxChi2);

				if (activeCnt > 0)
				{
					const double invSqrtN = 1.0 / std::sqrt(static_cast<double>(activeCnt));
					const double zCell = sumSignedZ * invSqrtN;
					desc.zCell = static_cast<float>(zCell);
					double cellChi2 = zCell * zCell;
					if (hasChroma)
					{
						const double zCellCb = sumSignedZCb * invSqrtN;
						const double zCellCr = sumSignedZCr * invSqrtN;
						cellChi2 += zCellCb * zCellCb + zCellCr * zCellCr;
						desc.cellChi2 = static_cast<float>(cellChi2);
					}

					uint8_t quadMask = 0u;
					for (int q = 0; q < kSubQuadCount; ++q)
					{
						// Exclude P8 large-object outer-border blocks from low-SNR 2x2 sub-quad triggers (preserves M9
						// 6-sigma border limb veto) and require monopole consistency with the enclosing 4x4 cell so
						// intra-cell bipolar zero-sum dipoles (edge ringing / mosquito noise) cannot trigger.
						if (quadAct[q] > 0u && quadHasBorder[q] == 0u)
						{
							const double qInvSqrt = 1.0 / std::sqrt(static_cast<double>(quadAct[q]));
							const double zQ = quadSumZ[q] * qInvSqrt;
							desc.quadZ[q] = static_cast<float>(zQ);
							const bool lumaMonopole = (quadSumZ[q] * sumSignedZ >= 0.5 * quadSumZ[q] * quadSumZ[q]);
							bool qTrig = (std::fabs(zQ) >= quadSeedSigma && lumaMonopole);
							if (!qTrig && hasChroma)
							{
								const double zQCb = quadSumZCb[q] * qInvSqrt;
								const double zQCr = quadSumZCr[q] * qInvSqrt;
								const double qChi2 = zQ * zQ + zQCb * zQCb + zQCr * zQCr;
								const double dot3 = quadSumZ[q] * sumSignedZ + quadSumZCb[q] * sumSignedZCb + quadSumZCr[q] * sumSignedZCr;
								const double norm2 = quadSumZ[q] * quadSumZ[q] + quadSumZCb[q] * quadSumZCb[q] + quadSumZCr[q] * quadSumZCr[q];
								if (qChi2 >= quadSeedChi2Dof3 && dot3 >= 0.5 * norm2)
									qTrig = true;
							}
							if (qTrig)
								quadMask |= static_cast<uint8_t>(1u << q);
						}
					}
					desc.quadTrigMask = quadMask;
					uint16_t dirMask = 0u;
					if (cfg.enableDirectionalStreakFilter)
					for (int dc = 0; dc < kDirLineChordCount; ++dc)
					{
						// Require all 4 chord samples valid, non-border, non-systematic-edge, >= 3 continuous chord-eligible samples,
						// and strict monopole agreement with the 4x4 cell sum (vetoing 1D court-line pan-aliasing dipoles).
						if (dirAct[dc] == 4u && dirHasBorder[dc] == 0u && dirHasSysEdge[dc] == 0u)
						{
							const double zD = 0.5 * dirSumZ[dc]; // 1 / sqrt(4) = 0.5
							desc.dirLineZ[dc] = static_cast<float>(zD);
							const uint8_t sameSignSup = (zD >= 0.0) ? dirPosSup[dc] : dirNegSup[dc];
							const bool lumaMono = (dirSumZ[dc] * sumSignedZ >= 0.5 * dirSumZ[dc] * dirSumZ[dc]);
							bool dTrig = (sameSignSup >= 3u && std::fabs(zD) >= dirLineSeedSigma && lumaMono);
							if (!dTrig && hasChroma && dirChrSup[dc] >= 3u)
							{
								const double zDCb = 0.5 * dirSumZCb[dc];
								const double zDCr = 0.5 * dirSumZCr[dc];
								const double dChi2 = zD * zD + zDCb * zDCb + zDCr * zDCr;
								const double dot3 = dirSumZ[dc] * sumSignedZ + dirSumZCb[dc] * sumSignedZCb + dirSumZCr[dc] * sumSignedZCr;
								const double norm2 = dirSumZ[dc] * dirSumZ[dc] + dirSumZCb[dc] * dirSumZCb[dc] + dirSumZCr[dc] * dirSumZCr[dc];
								if (dChi2 >= dirLineSeedChi2Dof3 && dot3 >= 0.5 * norm2)
									dTrig = true;
							}
							if (dTrig)
								dirMask |= static_cast<uint16_t>(1u << dc);
						}
					}
					desc.dirLineTrigMask = dirMask;
					const bool anyQuadTrig = (quadMask != 0u);
					const bool anyDirTrig = (dirMask != 0u);
					const bool cellStreakTrig = (std::fabs(zCell) >= seedSigma) || (hasChroma && cellChi2 >= seedChi2Dof3);
					const bool streakTrig = cellStreakTrig || anyQuadTrig || anyDirTrig;
					const bool peakTrig = (maxAbsZ >= seedSigma) || (hasChroma && maxChi2 >= seedChi2Dof3);
					desc.flags = kCellGuardOk;
					if (peakTrig || streakTrig)
					{
						desc.flags |= kCellActive;
						if (streakTrig)
							desc.flags |= kCellStreakTrigger;
						if (anyQuadTrig)
						{
							desc.flags |= kCellQuadTrigger;
							++out.subQuadTriggeredCells;
						}
						if (anyDirTrig)
						{
							desc.flags |= kCellDirLineTrigger;
							++out.dirStreakTriggeredCells;
						}
						if (cellStreakTrig)
							desc.flags |= kCellFullStreakTrigger;
						++totalActiveCells;
						if (ws.activeCellIndices.size() <= effectiveCap)
							ws.activeCellIndices.push_back(static_cast<uint32_t>(cidx));
					}
				}
			}
		}

		out.activeCells = totalActiveCells;

		// Rule 4: explicit clutter overflow abstention (never silently truncate).
		if (totalActiveCells > effectiveCap)
		{
			out.clutterOverflow = true;
			out.abstainReason |= AbstainReason::ClutterOverflow;
			return false;
		}
		if (totalActiveCells == 0)
			return true;

		// Pass 2: 8-connected hysteresis components over active cells + exact moment deconvolution.
		ws.visited.assign(n, 0);
		ws.candidateScratch.clear();

		const int dx8[8] = { -1, 0, 1, -1, 1, -1, 0, 1 };
		const int dy8[8] = { -1, -1, -1, 0, 0, 1, 1, 1 };
		const double sheppardVar = (scale * scale) / 12.0; // Exact uniform pixel-cell variance

		for (uint32_t cidx : ws.activeCellIndices)
		{
			const CellDescriptor& cell = ws.cells[cidx];
			const int cy = static_cast<int>(cidx) / cellW;
			const int cx = static_cast<int>(cidx) % cellW;
			const int y0 = cy * kCellSizeHalfPx;
			const int y1 = std::min(y0 + kCellSizeHalfPx, h);
			const int x0 = cx * kCellSizeHalfPx;
			const int x1 = std::min(x0 + kCellSizeHalfPx, w);
			const bool isFullStreakCell = (cell.flags & kCellFullStreakTrigger) != 0;

			for (int sy = y0; sy < y1; ++sy)
			{
				const int sqy = (sy - y0) >> 1;
				for (int sx = x0; sx < x1; ++sx)
				{
					const size_t seedIdx = static_cast<size_t>(sy) * static_cast<size_t>(w) + static_cast<size_t>(sx);
					if (ws.visited[seedIdx] != 0)
						continue;
					const uint8_t sm = ws.sampleMask[seedIdx];
					bool canSeed = ((sm & kSampleSeed) != 0) || (isFullStreakCell && ((sm & kSampleStreakEligible) != 0));
					if (!canSeed && ((sm & kSampleQuadEligible) != 0))
					{
						const int sq = (sqy << 1) | ((sx - x0) >> 1);
						if ((cell.quadTrigMask & (1u << sq)) != 0u)
						{
							const bool pureLumaQuad =
								(cell.maxAbsZ < static_cast<float>(seedSigma)) &&
								(std::fabs(cell.quadZ[sq]) >= static_cast<float>(quadSeedSigma));
							if (!pureLumaQuad || (ws.zMapY[seedIdx] * cell.quadZ[sq] > 0.0f))
								canSeed = true;
						}
					}
					if (!canSeed && cell.dirLineTrigMask != 0u && ((sm & kSampleQuadEligible) != 0) &&
						(std::fabs(ws.zMapY[seedIdx]) >= static_cast<float>(dirSampleSigma) ||
						 (hasChroma && static_cast<double>(ws.chi2Map[seedIdx]) >= dirSampleChi2Dof3)))
					{
						const uint16_t activeChords = static_cast<uint16_t>(cell.dirLineTrigMask & DirChordsForLocalXY(sx - x0, sy - y0));
						if (activeChords != 0u)
						{
							for (int dc = 0; dc < kDirLineChordCount; ++dc)
							{
								if ((activeChords & (1u << dc)) == 0u)
									continue;
								const bool pureLumaDir =
									(cell.maxAbsZ < static_cast<float>(seedSigma)) &&
									(std::fabs(cell.dirLineZ[dc]) >= static_cast<float>(dirLineSeedSigma));
								if (!pureLumaDir || (ws.zMapY[seedIdx] * cell.dirLineZ[dc] > 0.0f))
								{
									canSeed = true;
									break;
								}
							}
						}
					}
					if (!canSeed)
						continue;

					ws.bfsQueue.clear();
					ws.componentIndices.clear();
					ws.visited[seedIdx] = 1;
					ws.bfsQueue.push_back(static_cast<int>(seedIdx));

					size_t head = 0;
					while (head < ws.bfsQueue.size())
					{
						const int cur = ws.bfsQueue[head++];
						ws.componentIndices.push_back(cur);
						const int px = cur % w;
						const int py = cur / w;

						for (int k = 0; k < 8; ++k)
						{
							const int nx = px + dx8[k];
							const int ny = py + dy8[k];
							if (nx < 0 || nx >= w || ny < 0 || ny >= h)
								continue;
							const size_t nidx = static_cast<size_t>(ny) * static_cast<size_t>(w) + static_cast<size_t>(nx);
							if (ws.visited[nidx] != 0)
								continue;
							const uint8_t nm = ws.sampleMask[nidx];
							if ((nm & kSampleValid) == 0)
								continue;

							const size_t ncidx = static_cast<size_t>(ny / kCellSizeHalfPx) * static_cast<size_t>(cellW) +
								static_cast<size_t>(nx / kCellSizeHalfPx);
							const CellDescriptor& nc = ws.cells[ncidx];
							const bool nInFullStreakCell = (nc.flags & kCellFullStreakTrigger) != 0;

							bool accept = ((nm & kSampleGrow) != 0);
							if (!accept && nInFullStreakCell && ((nm & kSampleStreakEligible) != 0))
							{
								// On pure matched-filter diluted streak cells (no >= seedSigma peak, triggered
								// solely by coherent luma |zCell| >= seedSigma), require weak 1..3 sigma pixels
								// to share the streak's coherent luma polarity so opposite-polarity noise cannot
								// attach, while leaving isoluminant chroma streaks and dual-polarity textured
								// balls (maxAbsZ >= seedSigma) intact.
								const bool pureLumaStreak =
									(nc.maxAbsZ < static_cast<float>(seedSigma)) &&
									(std::fabs(nc.zCell) >= static_cast<float>(seedSigma));
								if (!pureLumaStreak || (ws.zMapY[nidx] * nc.zCell > 0.0f))
									accept = true;
							}
							if (!accept && ((nm & kSampleQuadEligible) != 0))
							{
								const int nq = (((ny & 3) >> 1) << 1) | ((nx & 3) >> 1);
								if ((nc.quadTrigMask & (1u << nq)) != 0u)
								{
									const bool pureLumaQuad =
										(nc.maxAbsZ < static_cast<float>(seedSigma)) &&
										(std::fabs(nc.quadZ[nq]) >= static_cast<float>(quadSeedSigma));
									if (!pureLumaQuad || (ws.zMapY[nidx] * nc.quadZ[nq] > 0.0f))
										accept = true;
								}
							}
							if (!accept && nc.dirLineTrigMask != 0u && ((nm & kSampleQuadEligible) != 0) &&
								(std::fabs(ws.zMapY[nidx]) >= static_cast<float>(dirSampleSigma) ||
								 (hasChroma && static_cast<double>(ws.chi2Map[nidx]) >= dirSampleChi2Dof3)))
							{
								const uint16_t activeChords = static_cast<uint16_t>(nc.dirLineTrigMask & DirChordsForLocalXY(nx & 3, ny & 3));
								if (activeChords != 0u)
								{
									for (int dc = 0; dc < kDirLineChordCount; ++dc)
									{
										if ((activeChords & (1u << dc)) == 0u)
											continue;
										const bool pureLumaDir =
											(nc.maxAbsZ < static_cast<float>(seedSigma)) &&
											(std::fabs(nc.dirLineZ[dc]) >= static_cast<float>(dirLineSeedSigma));
										if (!pureLumaDir || (ws.zMapY[nidx] * nc.dirLineZ[dc] > 0.0f))
										{
											accept = true;
											break;
										}
									}
								}
							}
							if (!accept)
								continue;

							ws.visited[nidx] = 1;
							ws.bfsQueue.push_back(static_cast<int>(nidx));
						}
					}

					const size_t area = ws.componentIndices.size();
					const double minBlobSamples = EffectiveMinBlobAreaSamples(cfg, scale);
					if (static_cast<double>(area) < minBlobSamples)
					{
						// M9: Sub-Nyquist tiny puck/golf-ball support (2-4 px diameter spans 2-3 connected samples).
						// Requires >= 2 connected samples (rejects 1-sample hot pixels) and peak >= kIsolatedWakeSigma (6 sigma).
						bool allowSubNyquistPuck = false;
						if (area >= 2u && cfg.minBlobAreaHalfPx <= kMinBlobAreaHalfPx)
						{
							double compPeakSnr = 0.0;
							for (int idxInt : ws.componentIndices)
							{
								const size_t idx = static_cast<size_t>(idxInt);
								const double s = hasChroma
									? std::sqrt(std::fmax(static_cast<double>(ws.chi2Map[idx]), 0.0))
									: std::fabs(static_cast<double>(ws.zMapY[idx]));
								if (s > compPeakSnr)
									compPeakSnr = s;
							}
							allowSubNyquistPuck = (compPeakSnr >= kIsolatedWakeSigma);
						}
						if (!allowSubNyquistPuck)
							continue;
					}

					// Weighted spatial moments & conserved photometric invariants.
					double sumW = 0.0;
					double sumWX = 0.0;
					double sumWY = 0.0;
					double sumFluxY = 0.0;
					double sumSigma2Y = 0.0;
					double sumCb = 0.0;
					double sumCr = 0.0;
					double sumChi2 = 0.0;
					double sumBg = 0.0;
					double peakSnr = 0.0;
					double minCompSnr = 1e30;
					bool nearLarge = false;
					bool nearAnyObj = false;
					bool touchedP8Split = false;
					bool touchedLargeBorder = false;
					int minHx = w, maxHx = -1, minHy = h, maxHy = -1;

					auto samplePhotometricWeight = [&](size_t idx, int hx, int hy) -> double
					{
						// Weight foreground centroid & moments strictly by photometric signal-to-noise (excluding H0
						// background-edge registration variance so a ball crossing a sharp pitch/court line does not
						// suffer an artificial weighting cliff across its own interior).
						double dVar = baseDiffVarLuma;
						if (hasGrainGrid)
						{
							const double gsX = (static_cast<double>(hx) + 0.5) * scale;
							const double gsY = (static_cast<double>(hy) + 0.5) * scale;
							const int gbx = (std::min)((std::max)(static_cast<int>(std::floor((gsX - in.grainOriginSrcX) * invGrainBlock)), 0), in.grainGridW - 1);
							const int gby = (std::min)((std::max)(static_cast<int>(std::floor((gsY - in.grainOriginSrcY) * invGrainBlock)), 0), in.grainGridH - 1);
							const double gv = std::fmax(0.0, static_cast<double>(in.grainVarMap[static_cast<size_t>(gby) * static_cast<size_t>(in.grainGridW) + static_cast<size_t>(gbx)]));
							dVar = 2.0 * gv + twoSigmaQ2;
						}
						const double bMul = ((ws.sampleMask[idx] & kSampleLargeObjBorder) != 0) ? kLargeObjBorderVarMul : 1.0;
						const double rYVal = static_cast<double>(ws.signedResY[idx]);
						double snr2 = (rYVal * rYVal) / std::fmax(dVar * bMul, 1e-24);
						if (hasChroma)
						{
							const double cVarCb = hasGrainGrid ? dVar : baseDiffVarCb;
							const double cVarCr = hasGrainGrid ? dVar : baseDiffVarCr;
							const double rCbVal = static_cast<double>(ws.signedResCb[idx]);
							const double rCrVal = static_cast<double>(ws.signedResCr[idx]);
							snr2 += (rCbVal * rCbVal) / std::fmax(cVarCb * bMul, 1e-24) +
								(rCrVal * rCrVal) / std::fmax(cVarCr * bMul, 1e-24);
						}
						return std::fmax(std::sqrt(snr2), 1e-6);
					};

					for (int idxInt : ws.componentIndices)
					{
						const size_t idx = static_cast<size_t>(idxInt);
						const int hx = idxInt % w;
						const int hy = idxInt / w;
						if (hx < minHx) minHx = hx;
						if (hx > maxHx) maxHx = hx;
						if (hy < minHy) minHy = hy;
						if (hy > maxHy) maxHy = hy;

						const double absZY = std::fabs(static_cast<double>(ws.zMapY[idx]));
						double sampleSnr = absZY;
						if (hasChroma)
						{
							const double c2 = static_cast<double>(ws.chi2Map[idx]);
							sumChi2 += c2;
							sampleSnr = std::sqrt(std::fmax(c2, 0.0));
							sumCb += static_cast<double>(ws.signedResCb[idx]);
							sumCr += static_cast<double>(ws.signedResCr[idx]);
						}
						if (sampleSnr > peakSnr)
							peakSnr = sampleSnr;
						if (sampleSnr < minCompSnr)
							minCompSnr = sampleSnr;

						const double weight = samplePhotometricWeight(idx, hx, hy);
						const double spx = (static_cast<double>(hx) + 0.5) * scale;
						const double spy = (static_cast<double>(hy) + 0.5) * scale;
						sumW += weight;
						sumWX += weight * spx;
						sumWY += weight * spy;
						sumFluxY += static_cast<double>(ws.signedResY[idx]);
						const double syNoise = static_cast<double>(ws.sigmaDiffY[idx]);
						sumSigma2Y += syNoise * syNoise;
						sumBg += static_cast<double>(ws.bgLuma[idx]);
						const uint8_t smask = ws.sampleMask[idx];
						if ((smask & kSampleNearLargeObj) != 0)
							nearLarge = true;
						if (!nearAnyObj && hasGuardGrid && !ws.anyObjectContactBlocks.empty())
						{
							const int gbx = (std::min)((std::max)(static_cast<int>(std::floor(spx * invGuardBlock)), 0), in.guardGridW - 1);
							const int gby = (std::min)((std::max)(static_cast<int>(std::floor(spy * invGuardBlock)), 0), in.guardGridH - 1);
							if (ws.anyObjectContactBlocks[static_cast<size_t>(gby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(gbx)] != 0u)
								nearAnyObj = true;
						}
						if ((smask & kSampleP8Split) != 0)
							touchedP8Split = true;
						if ((smask & kSampleLargeObjBorder) != 0)
							touchedLargeBorder = true;
					}

					if (!(sumW > 0.0))
						continue;

					const double centX = sumWX / sumW;
					const double centY = sumWY / sumW;

					double mxx = 0.0;
					double myy = 0.0;
					double mxy = 0.0;
					for (int idxInt : ws.componentIndices)
					{
						const size_t idx = static_cast<size_t>(idxInt);
						const int hx = idxInt % w;
						const int hy = idxInt / w;
						const double weight = samplePhotometricWeight(idx, hx, hy);
						const double dx = (static_cast<double>(hx) + 0.5) * scale - centX;
						const double dy = (static_cast<double>(hy) + 0.5) * scale - centY;
						mxx += weight * dx * dx;
						myy += weight * dy * dy;
						mxy += weight * dx * dy;
					}
					mxx = mxx / sumW + sheppardVar;
					myy = myy / sumW + sheppardVar;
					mxy = mxy / sumW;

					const double tr = mxx + myy;
					const double diff = mxx - myy;
					const double disc = std::sqrt(diff * diff + 4.0 * mxy * mxy);
					const double lambda1 = 0.5 * (tr + disc);
					const double lambda2 = std::fmax(0.0, 0.5 * (tr - disc));
					double rEst = 2.0 * std::sqrt(lambda2);
					const double lEst = std::sqrt(12.0 * std::fmax(0.0, lambda1 - lambda2));
					double capsuleFluxRestore = 1.0;
					ApplyCapsuleTruncationDebias(rEst, lEst, peakSnr, minCompSnr, growSigma, rEst, capsuleFluxRestore);
					const double angle = 0.5 * std::atan2(2.0 * mxy, diff);
					const double areaSrcPx2 = static_cast<double>(area) * scale * scale;
					const double circularity = ComputeBlobCircularity(areaSrcPx2, lambda1, lambda2, rEst, lEst);

					CameraModel::Rect bbox;
					bbox.left = static_cast<int>(std::floor(static_cast<double>(minHx) * scale));
					bbox.top = static_cast<int>(std::floor(static_cast<double>(minHy) * scale));
					bbox.right = static_cast<int>(std::ceil(static_cast<double>(maxHx + 1) * scale));
					bbox.bottom = static_cast<int>(std::ceil(static_cast<double>(maxHy + 1) * scale));

					float nvofDx = 0.0f, nvofDy = 0.0f, nvofResSpd = 0.0f;
					const bool hasNvof = SampleSharedP7FlowAt(in, centX, centY, bbox, nvofDx, nvofDy, nvofResSpd);

					// Minor-axis size gate (bounds 2*r_est with exact half-working-pixel Nyquist sampling slack 0.5*scale
					// to account for discrete pixel-box convolution + anti-aliased boundary; M9 allows up to 2*maxMinorDiamSrcPx
					// near balls when high circularity + shared P2/P7 NVOF vector support confirm a coherent near ball).
					bool largeNearGated = false;
					const double minorDiamGateSrcPx = maxMinorDiamSrcPx + 0.5 * scale;
					if (2.0 * rEst > minorDiamGateSrcPx)
					{
						const double largeMaxDiam = 2.0 * maxMinorDiamSrcPx;
						const double nvofFloor = LargeBallNvofSpeedFloorPx(in);
						if (!cfg.enableLargeBallNvofGate ||
							2.0 * rEst > largeMaxDiam ||
							circularity < kLargeBallMinCircularity ||
							!hasNvof ||
							static_cast<double>(nvofResSpd) < nvofFloor)
						{
							continue;
						}
						largeNearGated = true;
					}
					// High-SNR 1-block P8 border erosion (without P7 velocity split): reject non-compact moving player
					// silhouettes and any player body/jersey fragment continuously truncated against the hard-masked interior.
					if (touchedLargeBorder && !touchedP8Split)
					{
						if (circularity < kLargeBallMinCircularity)
							continue;
						bool touchesHardLargeInterior = false;
						if (hasGuardGrid && !ws.largeObjectBlocks.empty())
						{
							for (int idxInt : ws.componentIndices)
							{
								const int hx = idxInt % w;
								const int hy = idxInt / w;
								for (int k = 0; k < 8; ++k)
								{
									const int nx = hx + dx8[k];
									const int ny = hy + dy8[k];
									if (nx < 0 || nx >= w || ny < 0 || ny >= h)
										continue;
									const double nsx = (static_cast<double>(nx) + 0.5) * scale;
									const double nsy = (static_cast<double>(ny) + 0.5) * scale;
									const int ngbx = std::min(std::max(static_cast<int>(std::floor(nsx * invGuardBlock)), 0), in.guardGridW - 1);
									const int ngby = std::min(std::max(static_cast<int>(std::floor(nsy * invGuardBlock)), 0), in.guardGridH - 1);
									const size_t ngidx = static_cast<size_t>(ngby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(ngbx);
									if (ws.largeObjectBlocks[ngidx] != 0 &&
										(ws.largeObjectBorderBlocks.empty() || ws.largeObjectBorderBlocks[ngidx] == 0))
									{
										touchesHardLargeInterior = true;
										break;
									}
								}
								if (touchesHardLargeInterior)
									break;
							}
						}
						if (touchesHardLargeInterior)
							continue;
					}

					const double rmsSigmaY = std::sqrt(std::fmax(sumSigma2Y / static_cast<double>(area), 1e-24));
					const double lumaIntSnr = std::fabs(sumFluxY) / (rmsSigmaY * std::sqrt(static_cast<double>(area)));
					double intSnr = lumaIntSnr;
					if (hasChroma)
					{
						const double meanCb = sumCb / static_cast<double>(area);
						const double meanCr = sumCr / static_cast<double>(area);
						// F150: include local luma noise variance floor so pure grain cannot trigger false chroma protection.
						const double localNoiseVarFloor = rmsSigmaY * rmsSigmaY;
						const double cbSnr = std::fabs(meanCb) * std::sqrt(static_cast<double>(area)) / std::sqrt(std::fmax(std::fmax(baseDiffVarCb, localNoiseVarFloor), 1e-24));
						const double crSnr = std::fabs(meanCr) * std::sqrt(static_cast<double>(area)) / std::sqrt(std::fmax(std::fmax(baseDiffVarCr, localNoiseVarFloor), 1e-24));
						intSnr = std::sqrt(lumaIntSnr * lumaIntSnr + cbSnr * cbSnr + crSnr * crSnr);
					}

					if (peakSnr < seedSigma && intSnr < seedSigma)
						continue;

					BlobCandidate blob;
					blob.cx = static_cast<float>(centX);
					blob.cy = static_cast<float>(centY);
					const double areaToHalfScale = (scale != 2.0) ? ((scale * 0.5) * (scale * 0.5)) : 1.0;
					blob.areaHalfPx = static_cast<float>(static_cast<double>(area) * areaToHalfScale);
					blob.radiusPx = static_cast<float>(rEst);
					blob.streakLenPx = static_cast<float>(lEst);
					blob.streakAngleRad = static_cast<float>(angle);
					// Scale integrated flux by (scale/2)^2 to match areaHalfPx so flux & avgContrast stay pyramid-scale-invariant (M5-AUD-L3).
					blob.flux = static_cast<float>(sumFluxY * capsuleFluxRestore * areaToHalfScale);
					if (lumaIntSnr >= growSigma)
						blob.polarity = (sumFluxY >= 0.0) ? static_cast<int8_t>(1) : static_cast<int8_t>(-1);
					else
						blob.polarity = 0; // Isoluminant / chroma-driven blob
					blob.peakSnr = static_cast<float>(peakSnr);
					blob.intSnr = static_cast<float>(intSnr);
					blob.lumaIntSnr = static_cast<float>(lumaIntSnr);
					blob.hasChroma = hasChroma;
					if (hasChroma)
					{
						blob.cbContrast = static_cast<float>(sumCb / static_cast<double>(area));
						blob.crContrast = static_cast<float>(sumCr / static_cast<double>(area));
						blob.chromaFlux = static_cast<float>(std::hypot(sumCb, sumCr) * capsuleFluxRestore * areaToHalfScale);
						blob.chromaSigma = static_cast<float>(std::sqrt(0.5 * (baseDiffVarCb + baseDiffVarCr)));
					}
					blob.meanBgLuma = static_cast<float>(sumBg / static_cast<double>(area));
					blob.nearLargeObject = nearLarge;
					blob.nearObjectContact = nearLarge || nearAnyObj;
					blob.samplePitchPx = in.sourceScale;
					blob.circularity = static_cast<float>(circularity);
					blob.nvofDispX = nvofDx;
					blob.nvofDispY = nvofDy;
					blob.nvofResSpeedPx = nvofResSpd;
					blob.hasNvofVector = hasNvof;
					blob.largeNearBallGated = largeNearGated;
					blob.recoveredFromP8Split = touchedP8Split || touchedLargeBorder;
					if (blob.recoveredFromP8Split)
						++out.p8SplitRecoveries;
					if (largeNearGated)
						++out.largeBallNvofAccepted;
					if (hasGuardGrid)
					{
						const int cgbx = std::min(std::max(static_cast<int>(std::floor(centX * invGuardBlock)), 0), in.guardGridW - 1);
						const int cgby = std::min(std::max(static_cast<int>(std::floor(centY * invGuardBlock)), 0), in.guardGridH - 1);
						const size_t cgidx = static_cast<size_t>(cgby) * static_cast<size_t>(in.guardGridW) + static_cast<size_t>(cgbx);
						if (in.blockLabels && in.blockLabels[cgidx] == static_cast<uint8_t>(CameraModel::Label::Overlay))
							blob.overlapsOverlay = true;
						if (in.waterProb && static_cast<double>(in.waterProb[cgidx]) >= kWaterProbThreshold)
							blob.overlapsWater = true;
					}

					blob.maskBox = bbox;
					MaskClear(blob.maskBits);
					const int spanX = std::max(1, maxHx - minHx + 1);
					const int spanY = std::max(1, maxHy - minHy + 1);
					for (int idxInt : ws.componentIndices)
					{
						const int hx = idxInt % w;
						const int hy = idxInt / w;
						const int mx0 = ((hx - minHx) * kMaskDim) / spanX;
						const int mx1 = std::max(mx0 + 1, ((hx - minHx + 1) * kMaskDim) / spanX);
						const int my0 = ((hy - minHy) * kMaskDim) / spanY;
						const int my1 = std::max(my0 + 1, ((hy - minHy + 1) * kMaskDim) / spanY);
						for (int my = my0; my < my1 && my < kMaskDim; ++my)
							for (int mx = mx0; mx < mx1 && mx < kMaskDim; ++mx)
								MaskSetBit(blob.maskBits, mx, my);
					}
					blob.hasMaskBits = true;

					ws.candidateScratch.push_back(blob);
				}
			}
		}

		// Deterministic top-K ordering by descending integrated SNR.
		std::sort(ws.candidateScratch.begin(), ws.candidateScratch.end(), CompareBlobPriority);
		const uint32_t keep = static_cast<uint32_t>(std::min<size_t>(ws.candidateScratch.size(), kMaxBlobs));
		out.blobCount = keep;
		out.droppedBlobs = static_cast<uint32_t>(ws.candidateScratch.size()) - keep;
		for (uint32_t i = 0; i < keep; ++i)
			out.blobs[i] = ws.candidateScratch[i];

		return true;
	}
}
