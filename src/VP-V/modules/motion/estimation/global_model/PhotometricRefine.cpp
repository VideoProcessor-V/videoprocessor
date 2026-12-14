// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model: direct photometric refinement of the chosen model (doc 103 s3 R3). CPU reference.
// Inverse compositional Gauss-Newton (Baker-Matthews): the template T = frame N-1 (its gradients and the warp
// Jacobian at the identity are computed once), the image I = frame N sampled at W(x; p). Per step the weighted
// normal equations of  gain * T(W(x; d)) + offset - I(W(x; p))  are accumulated in a fixed order in double, solved
// by Gaussian elimination, and the model is updated  W(p) <- W(p) o W(d)^-1.  See PhotometricRefine.h.
#include "PhotometricRefine.h"
#include "CameraTestSeams.h"

#include <algorithm>
#include <cmath>

#include <VP-V/core/RobustStats.h>

#include "GlobalModelGeometry.h"
#include <VP-V/modules/motion/estimation/composed/WarpSampler.h>

namespace CameraModel
{
	namespace
	{
		template <typename Pix>
		struct Plane
		{
			const Pix* d = nullptr;
			int w = 0, h = 0, stride = 0;
			double k = 1;
			double At(int x, int y) const { return static_cast<double>(d[static_cast<size_t>(y) * stride + x]) * k; }
			uint32_t Code(int x, int y) const { return static_cast<uint32_t>(d[static_cast<size_t>(y) * stride + x]); }
		};

		// The raw codes of a Plane as the shared sampler's image (int w, h; double at(x, y)); the scale k is applied once to the
		// sum below, as before, not per tap.
		template <typename Pix>
		struct RawCodes
		{
			const Plane<Pix>& p;
			int w, h;
			double at(int x, int y) const { return static_cast<double>(p.d[static_cast<size_t>(y) * p.stride + x]); }
		};

		// Active-picture integer luma tap bounds [xLo, xHi] x [yLo, yHi] (inclusive): luma pixel (i, j) has
		// centre s * (i + 0.5) in [pic.left, pic.right) x [pic.top, pic.bottom). Full-frame pic = {0, 0, w*s, h*s}
		// yields [0, w - 1] x [0, h - 1] (bit-identical to full-plane bounds).
		inline bool ActivePictureTapBounds(const Rect& pic, double s, int w, int h,
			int& xLo, int& yLo, int& xHi, int& yHi)
		{
			xLo = (std::max)(0, static_cast<int>(std::ceil(pic.left / s - 0.5)));
			yLo = (std::max)(0, static_cast<int>(std::ceil(pic.top / s - 0.5)));
			xHi = (std::min)(w - 1, static_cast<int>(std::floor(std::nextafter(pic.right / s - 0.5, -HUGE_VAL))));
			yHi = (std::min)(h - 1, static_cast<int>(std::floor(std::nextafter(pic.bottom / s - 0.5, -HUGE_VAL))));
			return (xHi - xLo + 1) >= 4 && (yHi - yLo + 1) >= 4;
		}

		// Sample at continuous pixel coordinates (u, v) (pixel centres at integers): Keys cubic a = -0.5 = Catmull-Rom, through the
		// ONE shared sampler VpComposed::SampleBicubic (composed/WarpSampler.h; rule 20). Its footprint rule is this one: false when a
		// tap would leave the active picture [xPicLo, xPicHi] x [yPicLo, yPicHi] (no clamping / matte bleed) or the position is not finite.
		template <typename Pix>
		inline bool SampleBicubic(const Plane<Pix>& p, double u, double v, int xPicLo, int yPicLo, int xPicHi, int yPicHi, double* out)
		{
			if (!(u >= static_cast<double>(xPicLo + 1) && v >= static_cast<double>(yPicLo + 1)
				&& u < static_cast<double>(xPicHi - 1) && v < static_cast<double>(yPicHi - 1)))
				return false;
			double acc = 0;
			if (!VpComposed::SampleBicubic(RawCodes<Pix>{ p, p.w, p.h }, u, v, acc))
				return false;
			*out = acc * p.k;
			return true;
		}

		template <typename Pix>
		inline bool SampleBilinear(const Plane<Pix>& p, double u, double v, int xPicLo, int yPicLo, int xPicHi, int yPicHi, double* out)
		{
			if (!(u >= static_cast<double>(xPicLo) && v >= static_cast<double>(yPicLo)
				&& u < static_cast<double>(xPicHi) && v < static_cast<double>(yPicHi)))
				return false;
			const int x0 = static_cast<int>(u), y0 = static_cast<int>(v);
			const double fx = u - x0, fy = v - y0;
			const Pix* q = p.d + static_cast<size_t>(y0) * p.stride + x0;
			const double a = (1 - fx) * q[0] + fx * q[1];
			const double b = (1 - fx) * q[p.stride] + fx * q[p.stride + 1];
			*out = ((1 - fy) * a + fy * b) * p.k;
			return true;
		}

		// Physics-derived noise-gated binomial pre-filter (R3-GRAIN): out = 16 x ([1 2 1] (x) [1 2 1] / 16) * in,
		// edge-clamped, kept as the exact integer weight sum (at most 16 x 65535 < 2^24, so exact in float; no division, no rounding).
		// Activation derivation (Rule 1 — zero invented constants):
		//   * For per-frame independent noise SD sigma_f, frame-difference noise has SD robustSigma = sqrt(2) * sigma_f,
		//     while the halved central-difference gradient (I[x+1] - I[x-1]) / 2 has noise SD sigma_g = sigma_f / sqrt(2) = robustSigma / 2,
		//     so 2D halved-gradient white-noise RMS is sqrt(2) * sigma_g = robustSigma / sqrt(2).
		//   * CandidateGradientCodes evaluates un-halved |T(x+1)-T(x-1)| + |T(y+1)-T(y-1)| = 2(|g_x| + |g_y|), so minGradientCodes
		//     corresponds to minGradientCodes / 2 in halved-gradient units. Thus 2D halved-gradient noise RMS <= minGradientCodes / 2
		//     (SNR >= 1) iff robustSigma <= (0.5 * sqrt(2)) * minGradientCodes (~= 2.828 codes at minGradientCodes = 4), in which
		//     case R3 runs on the UNBLURRED frames with zero blur.
		//   * Only when heavy grain pushes robustSigma > (0.5 * sqrt(2)) * minGradientCodes, the 3x3 binomial pre-filter is engaged
		//     on the refinement pass, scaling minGradientCodes by its exact 2D central-difference white-noise attenuation factor:
		//       ([1, 2, 1]/4 * [1, 0, -1]) = [1, 2, 0, -2, -1]/4 -> sum of squares = 10/16 = 5/8 (vs 2 unblurred -> ratio 5/16)
		//       orthogonal [1, 2, 1]/4                           -> sum of squares = 6/16  = 3/8 (vs 1 unblurred -> ratio 3/8)
		//       2D variance ratio = (5/16) * (3/8) = 15/128      -> SD attenuation = sqrt(15 / 128).
		//     and scaling the minScaleCodes sigma floor by the exact 2D white-noise L2 norm (3/8 = 1 / kBinomialWhiteNoiseInvSd).
		//   * Final Huber verification stays on the filtered planes that Gauss-Newton minimized (avoiding unblurred fractional
		//     Catmull-Rom grain-variance attenuation bias against true integer shifts), then rescales robustSigma by the exact
		//     reciprocal 2D white-noise L2 norm (8/3 = 1 / ((6/16) = 3/8)) and residualBefore/residualAfter by (8/3)^2 = 64/9
		//     so both PhotometricVerdict and callers remain calibrated to pixel-domain brightness-constancy units while preserving
		//     exact Huber-knee scale invariance (residualAfter / robustSigma^2).
		// The GPU twin is CSPre / CSGate (PhotometricRefineGpu.cpp / PhotometricRefineGpuShaders.inl).
		inline double BinomialGradientAttenuation()
		{
			return std::sqrt(15.0 / 128.0);
		}
		constexpr double kBinomialWhiteNoiseSd = 3.0 / 8.0;
		constexpr double kBinomialWhiteNoiseInvSd = 8.0 / 3.0;
		constexpr double kBinomialWhiteNoiseInvVar = kBinomialWhiteNoiseInvSd * kBinomialWhiteNoiseInvSd;

		template <typename Pix>
		void BinomialFilter16(const Plane<Pix>& in, std::vector<float>& out, int xPicLo, int yPicLo, int xPicHi, int yPicHi)
		{
			out.resize(static_cast<size_t>(in.w) * in.h);
			for (int y = 0; y < in.h; ++y)
			{
				const int y0 = (std::min)((std::max)(y, yPicLo), yPicHi);
				const int ya = (std::min)((std::max)(y - 1, yPicLo), yPicHi);
				const int yb = (std::min)((std::max)(y + 1, yPicLo), yPicHi);
				for (int x = 0; x < in.w; ++x)
				{
					const int x0 = (std::min)((std::max)(x, xPicLo), xPicHi);
					const int xa = (std::min)((std::max)(x - 1, xPicLo), xPicHi);
					const int xb = (std::min)((std::max)(x + 1, xPicLo), xPicHi);
					const uint32_t top = in.Code(xa, ya) + 2u * in.Code(x0, ya) + in.Code(xb, ya);
					const uint32_t mid = in.Code(xa, y0) + 2u * in.Code(x0, y0) + in.Code(xb, y0);
					const uint32_t bot = in.Code(xa, yb) + 2u * in.Code(x0, yb) + in.Code(xb, yb);
					out[static_cast<size_t>(y) * in.w + x] = static_cast<float>(top + 2u * mid + bot);
				}
			}
		}

		// Gaussian elimination with partial pivoting on an n x n system (n <= 6), in place. False when singular relative
		// to the matrix's own diagonal scale.
		bool Solve(double a[6][6], double* b, int n, double* x)
		{
			double scale = 0;
			for (int i = 0; i < n; ++i)
				scale = std::max(scale, std::fabs(a[i][i]));
			if (!(scale > 0) || !IsFiniteBits(scale))
				return false;
			for (int c = 0; c < n; ++c)
			{
				int piv = c;
				for (int r = c + 1; r < n; ++r)
					if (std::fabs(a[r][c]) > std::fabs(a[piv][c]))
						piv = r;
				if (!(std::fabs(a[piv][c]) > 1e-12 * scale))
					return false;
				if (piv != c)
				{
					for (int k = 0; k < n; ++k)
						std::swap(a[c][k], a[piv][k]);
					std::swap(b[c], b[piv]);
				}
				for (int r = c + 1; r < n; ++r)
				{
					const double f = a[r][c] / a[c][c];
					for (int k = c; k < n; ++k)
						a[r][k] -= f * a[c][k];
					b[r] -= f * b[c];
				}
			}
			for (int r = n - 1; r >= 0; --r)
			{
				double v = b[r];
				for (int k = r + 1; k < n; ++k)
					v -= a[r][k] * x[k];
				x[r] = v / a[r][r];
				if (!IsFiniteBits(x[r]))
					return false;
			}
			return true;
		}

		inline double HuberCost(double r, double c)
		{
			const double a = std::fabs(r);
			return a <= c ? 0.5 * r * r : c * (a - 0.5 * c);
		}

		inline double TukeyCost(double r, double c)
		{
			const double a = std::fabs(r);
			const double c2Over6 = (c * c) * (1.0 / 6.0);
			if (!(c > 0.0) || a >= c)
				return c2Over6;
			const double u = a / c;
			const double oneMinusU2 = 1.0 - u * u;
			return c2Over6 * (1.0 - oneMinusU2 * oneMinusU2 * oneMinusU2);
		}

		bool ParamsFinite(const Params& p)
		{
			for (int i = 0; i < 9; ++i)
				if (!IsFiniteBits(p.h[i]))
					return false;
			return true;
		}
	}

	const char* RefineStatusText(RefineStatus status)
	{
		switch (status)
		{
		case RefineStatus::Refined: return "refined";
		case RefineStatus::FellBackNoImprovement: return "fell back: photometric residual did not fall";
		case RefineStatus::FellBackTooFar: return "fell back: correction beyond the sub-pixel basin";
		case RefineStatus::FellBackPhotometric: return "fell back: photometric gain out of range";
		case RefineStatus::FellBackDegenerate: return "fell back: degenerate system";
		case RefineStatus::SkippedNoLuma: return "skipped: no luma pair";
		case RefineStatus::SkippedFewPixels: return "skipped: too few gradient pixels";
		case RefineStatus::SkippedModel: return "skipped: no usable model";
		case RefineStatus::SkippedLate: return "skipped: the GPU refine was later than the pair period";
		}
		return "?";
	}

	InlierMask MaskOf(const BlockData& blocks)
	{
		InlierMask m;
		const size_t cells = static_cast<size_t>(blocks.gridW > 0 ? blocks.gridW : 0) * static_cast<size_t>(blocks.gridH > 0 ? blocks.gridH : 0);
		if (cells == 0 || blocks.label.size() != cells || !(blocks.blockSize > 0))
			return m;
		m.label = blocks.label.data();
		m.excluded = blocks.excluded.size() == cells ? blocks.excluded.data() : nullptr;
		m.gridW = blocks.gridW;
		m.gridH = blocks.gridH;
		m.blockSize = blocks.blockSize;
		return m;
	}

	struct PhotometricRefiner::Impl
	{
		template <typename SrcPix>
		static bool SelectCandidates(PhotometricRefiner& self, const Plane<SrcPix>& srcA, double s, const Rect& pic,
			int xPicLo, int yPicLo, int xPicHi, int yPicHi,
			const InlierMask& mask, double minGrad, uint32_t satCeil, RefineResult& res)
		{
			const RefineOptions& o = self.m_options;
			const int w = srcA.w, h = srcA.h;
			const double cx = pic.CentreX(), cy = pic.CentreY();
			const double margin = std::max(0.0, o.borderLumaPx) * s;
			const bool useMask = mask.label != nullptr && mask.gridW > 0 && mask.gridH > 0 && mask.blockSize > 0;

			// 1. Candidates: inlier-block pixels inside the picture with a gradient; counts per gradient-magnitude bin
			// and per aspect-matched spatial cell (Mechanism 3C, derived from RefineOptions::quadrantMinShare).
			static const int kBins = 4096;   // quarter-code bins of |dx| + |dy| (8-bit-equivalent codes)
			const double vLeft = pic.left + margin, vRight = pic.right - margin;
			const double vTop = pic.top + margin, vBottom = pic.bottom - margin;
			const double vW = vRight - vLeft, vH = vBottom - vTop;
			int cellsX = 1, cellsY = 1;
			if (o.quadrantMinShare > 0.0 && IsFiniteBits(o.quadrantMinShare) && vW > 0.0 && vH > 0.0 && w > 2 && h > 2)
			{
				// totalCells = round(1 / quadrantMinShare) * 4 (~80 at default 0.05 -> 12x7 at 16:9).
				const double qShare = std::min(1.0, std::max(1e-4, o.quadrantMinShare));
				const int totalCells = std::max(1, static_cast<int>(std::lround(1.0 / qShare)) * 4);
				cellsX = std::max(1, static_cast<int>(std::floor(std::sqrt(static_cast<double>(totalCells) * vW / vH) + 0.5)));
				cellsX = std::min(cellsX, w - 2);
				cellsY = std::max(1, static_cast<int>(std::lround(static_cast<double>(totalCells) / static_cast<double>(cellsX))));
				cellsY = std::min(cellsY, h - 2);
			}
			const uint32_t nCells = static_cast<uint32_t>(cellsX) * static_cast<uint32_t>(cellsY);
			const double invVW = (vW > 0.0) ? static_cast<double>(cellsX) / vW : 0.0;
			const double invVH = (vH > 0.0) ? static_cast<double>(cellsY) / vH : 0.0;

			std::vector<uint32_t>& hist = self.m_hist;
			hist.assign(kBins, 0u);
			std::vector<uint32_t>& cellCount = self.m_cellCount;
			cellCount.assign(nCells, 0u);
			std::vector<uint32_t>& candIJ = self.m_candIJ;
			std::vector<uint32_t>& candCell = self.m_candCell;
			std::vector<uint16_t>& candBin = self.m_candBin;
			candIJ.clear();
			candCell.clear();
			candBin.clear();
			const int iStart = (std::max)(1, xPicLo + 1), iEnd = (std::min)(w - 2, xPicHi - 1);
			const int jStart = (std::max)(1, yPicLo + 1), jEnd = (std::min)(h - 2, yPicHi - 1);
			uint32_t candidates = 0;
			for (int j = jStart; j <= jEnd; ++j)
			{
				const double fy = s * (j + 0.5);
				if (fy < vTop || fy > vBottom)
					continue;
				int by = 0;
				if (useMask)
				{
					by = static_cast<int>(fy / mask.blockSize);
					if (by >= mask.gridH)
						continue;
				}
				const int cyIdx = (cellsY > 1) ? std::min(cellsY - 1, std::max(0, static_cast<int>(std::floor((fy - vTop) * invVH)))) : 0;
				const uint32_t cellRow = static_cast<uint32_t>(cyIdx) * static_cast<uint32_t>(cellsX);
				for (int i = iStart; i <= iEnd; ++i)
				{
					const double fx = s * (i + 0.5);
					if (fx < vLeft || fx > vRight)
						continue;
					if (useMask)
					{
						const int bx = static_cast<int>(fx / mask.blockSize);
						if (bx >= mask.gridW)
							continue;
						const size_t cell = static_cast<size_t>(by) * mask.gridW + bx;
						if (mask.label[cell] != static_cast<uint8_t>(Label::Camera) || (mask.excluded && mask.excluded[cell]))
							continue;
					}
					const uint32_t c0 = srcA.Code(i, j), cl = srcA.Code(i - 1, j), cr = srcA.Code(i + 1, j), ct = srcA.Code(i, j - 1), cd = srcA.Code(i, j + 1);
					if (c0 >= satCeil || cl >= satCeil || cr >= satCeil || ct >= satCeil || cd >= satCeil) continue;
					const double mag = CandidateGradientCodes(cl, cr, ct, cd, srcA.k);
					if (!(mag >= minGrad))
						continue;
					const int b = static_cast<int>(std::min(static_cast<double>(kBins - 1), mag * 4.0));
					const int cxIdx = (cellsX > 1) ? std::min(cellsX - 1, std::max(0, static_cast<int>(std::floor((fx - vLeft) * invVW)))) : 0;
					const uint32_t cid = cellRow + static_cast<uint32_t>(cxIdx);
					candIJ.push_back(static_cast<uint32_t>(i) | (static_cast<uint32_t>(j) << 16));
					candCell.push_back(cid);
					candBin.push_back(static_cast<uint16_t>(b));
					++hist[b];
					++cellCount[cid];
					++candidates;
				}
			}
			res.candidates = candidates;
			if (static_cast<int>(candidates) < std::max(1, o.minPixels))
			{
				self.m_x.clear();
				self.m_y.clear();
				res.pixels = 0;
				res.status = RefineStatus::SkippedFewPixels;
				return false;
			}

			// 2. Spatially stratified strongest-gradient selection (deterministic: descending gradient bin, raster-order ties).
			const uint32_t target = static_cast<uint32_t>(std::max(o.minPixels, o.targetPixels));
			std::vector<uint8_t>& candSel = self.m_candSel;
			if (candidates <= target)
			{
				candSel.assign(candidates, 1u);
			}
			else
			{
				uint32_t activeCells = 0;
				for (uint32_t cIdx = 0; cIdx < nCells; ++cIdx)
					if (cellCount[cIdx] > 0u)
						++activeCells;
				const uint32_t quota = activeCells > 0u ? (target / activeCells) : target;

				// Stable descending counting-sort of candidate indices by gradient bin (preserves raster order within equal bins).
				std::vector<uint32_t>& binOff = self.m_binOff;
				binOff.resize(kBins);
				uint32_t run = 0u;
				for (int b = kBins - 1; b >= 0; --b)
				{
					binOff[static_cast<size_t>(b)] = run;
					run += hist[static_cast<size_t>(b)];
				}
				std::vector<uint32_t>& candOrder = self.m_candOrder;
				candOrder.resize(candidates);
				for (uint32_t k = 0; k < candidates; ++k)
				{
					const uint16_t b = candBin[k];
					candOrder[binOff[b]++] = k;
				}

				candSel.assign(candidates, 0u);
				std::vector<uint32_t>& cellTaken = self.m_cellTaken;
				cellTaken.assign(nCells, 0u);
				uint32_t selectedCount = 0u;
				if (quota > 0u)
				{
					for (uint32_t p = 0; p < candidates; ++p)
					{
						const uint32_t idx = candOrder[p];
						const uint32_t cid = candCell[idx];
						if (cellTaken[cid] < quota)
						{
							candSel[idx] = 1u;
							++cellTaken[cid];
							++selectedCount;
						}
					}
				}
				// Deterministically fill any leftover budget from remaining candidates in descending gradient order.
				uint32_t leftover = target > selectedCount ? (target - selectedCount) : 0u;
				for (uint32_t p = 0; p < candidates && leftover > 0u; ++p)
				{
					const uint32_t idx = candOrder[p];
					if (candSel[idx] == 0u)
					{
						candSel[idx] = 1u;
						--leftover;
					}
				}
			}

			// 3. Emit selected pixels in deterministic raster order.
			std::vector<int>& IX = self.m_ix;
			std::vector<int>& IY = self.m_iy;
			std::vector<double>& X = self.m_x;
			std::vector<double>& Y = self.m_y;
			std::vector<double>& T = self.m_t;
			std::vector<double>& GX = self.m_gx;
			std::vector<double>& GY = self.m_gy;
			IX.clear(); IY.clear(); X.clear(); Y.clear(); T.clear(); GX.clear(); GY.clear();
			const size_t emitCap = static_cast<size_t>(std::min(candidates, target));
			IX.reserve(emitCap); IY.reserve(emitCap); X.reserve(emitCap); Y.reserve(emitCap);
			T.reserve(emitCap); GX.reserve(emitCap); GY.reserve(emitCap);
			for (uint32_t k = 0; k < candidates; ++k)
			{
				if (candSel[k] == 0u)
					continue;
				const uint32_t packed = candIJ[k];
				const int i = static_cast<int>(packed & 0xFFFFu);
				const int j = static_cast<int>(packed >> 16);
				IX.push_back(i);
				IY.push_back(j);
				X.push_back(s * (i + 0.5) - cx);
				Y.push_back(s * (j + 0.5) - cy);
				T.push_back(srcA.At(i, j));
				GX.push_back((srcA.At(i + 1, j) - srcA.At(i - 1, j)) / (2.0 * s));   // codes per SOURCE px
				GY.push_back((srcA.At(i, j + 1) - srcA.At(i, j - 1)) / (2.0 * s));
			}
			res.pixels = static_cast<uint32_t>(X.size());
			return true;
		}

		template <typename SrcPix>
		static bool EvalResiduals(PhotometricRefiner& self, const Plane<SrcPix>& srcB, double s, double cx, double cy,
			int xPicLo, int yPicLo, int xPicHi, int yPicHi,
			const Params& p, double gain, double offset, bool saveR0, double minScale, double& sigma)
		{
			const RefineOptions& o = self.m_options;
			const bool bicubic = o.interp == RefineInterp::Bicubic;
			const std::vector<double>& X = self.m_x;
			const std::vector<double>& Y = self.m_y;
			const std::vector<double>& T = self.m_t;
			const size_t n = X.size();
			std::vector<double>& R = self.m_r;
			std::vector<uint8_t>& OK = self.m_ok;
			std::vector<double>& ABS = self.m_abs;
			R.resize(n);
			OK.resize(n);
			ABS.clear();
			for (size_t k = 0; k < n; ++k)
			{
				double qx = 0, qy = 0, iv = 0;
				Apply(p, X[k], Y[k], &qx, &qy);
				const double u = (qx + cx) / s - 0.5, v = (qy + cy) / s - 0.5;
				const bool ok = bicubic
					? SampleBicubic(srcB, u, v, xPicLo, yPicLo, xPicHi, yPicHi, &iv)
					: SampleBilinear(srcB, u, v, xPicLo, yPicLo, xPicHi, yPicHi, &iv);
				OK[k] = ok ? 1 : 0;
				R[k] = ok ? gain * T[k] + offset - iv : 0.0;
				if (ok)
					ABS.push_back(std::fabs(R[k]));
			}
			if (saveR0)
			{
				self.m_r0 = R;
				self.m_ok0 = OK;
			}
			if (static_cast<int>(ABS.size()) < std::max(1, o.minPixels))
				return false;
			sigma = std::max(minScale, RobustStats::MadSigma(RobustStats::MedianInPlace(ABS, RobustStats::MedianRule::Upper)));
			return true;
		}

		template <typename SrcPix>
		static bool RunGaussNewton(PhotometricRefiner& self, const Plane<SrcPix>& srcB, double s, const Rect& pic,
			int xPicLo, int yPicLo, int xPicHi, int yPicHi,
			const Params& model, Params& p, double& gain, double& offset, double minScale, double& sigma, int& iterations, double& lastStep)
		{
			const RefineOptions& o = self.m_options;
			const double cx = pic.CentreX(), cy = pic.CentreY();
			const double L = 0.5 * std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
			const double diag = 2.0 * L;
			const int nGeo = (o.translationOnly || model.type == ModelType::Translation) ? 2 : 4;
			const int nPar = nGeo + (o.fadeTerms ? 2 : 0);
			const int maxIter = std::max(1, o.maxIterations);
			const std::vector<double>& X = self.m_x;
			const std::vector<double>& Y = self.m_y;
			const std::vector<double>& T = self.m_t;
			const std::vector<double>& GX = self.m_gx;
			const std::vector<double>& GY = self.m_gy;
			const std::vector<double>& R = self.m_r;
			const std::vector<uint8_t>& OK = self.m_ok;
			const size_t n = X.size();

			// Mechanism 3.1-C: Keep iter == 0 Huber (huberK) for convex basin warmup, then switch iter >= 1
			// to redescending Tukey biweight (kTukey = 4.685, exact textbook 95%-Gaussian-efficiency counterpart
			// to Huber 1.345) so moving outliers with |r| > 4.685 * sigma drop to exact 0.0 weight.
			constexpr double kTukey = 4.685;
			for (int iter = 0; iter < maxIter; ++iter)
			{
				// Weighted normal equations (iter == 0: Huber; iter >= 1: Tukey biweight), fixed order, double.
				const double c = o.huberK * sigma;
				const double cTukey = kTukey * sigma;
				double H[6][6] = {}, g[6] = {};
				for (size_t k = 0; k < n; ++k)
				{
					if (!OK[k])
						continue;
					const double r = R[k];
					const double a = std::fabs(r);
					double wt = 0.0;
					if (!o.tukeyBiweight || iter == 0)
						wt = a <= c ? 1.0 : c / a;
					else if (a < cTukey)
					{
						const double u = a / cTukey;
						const double oneMinusU2 = 1.0 - u * u;
						wt = oneMinusU2 * oneMinusU2;
					}
					double J[6];
					J[0] = gain * GX[k];
					J[1] = gain * GY[k];
					int q = 2;
					if (nGeo == 4)
					{
						J[2] = gain * (GX[k] * X[k] + GY[k] * Y[k]) / L;
						J[3] = gain * (GY[k] * X[k] - GX[k] * Y[k]) / L;
						q = 4;
					}
					if (o.fadeTerms)
					{
						J[q] = T[k];
						J[q + 1] = 1.0;
					}
					for (int ia = 0; ia < nPar; ++ia)
					{
						const double wa = wt * J[ia];
						g[ia] += wa * r;
						for (int ib = ia; ib < nPar; ++ib)
							H[ia][ib] += wa * J[ib];
					}
				}
				for (int ia = 0; ia < nPar; ++ia)
				{
					g[ia] = -g[ia];
					for (int ib = 0; ib < ia; ++ib)
						H[ia][ib] = H[ib][ia];
				}
				double d[6] = {};
				if (!Solve(H, g, nPar, d))
					return false;
				// W(d): translation (d0, d1) and, for 4 parameters, the similarity (1 + a, -b; b, 1 + a), a = d2 / L, b = d3 / L.
				Params S;
				S.type = nGeo == 4 ? ModelType::Similarity : ModelType::Translation;
				const double sa = nGeo == 4 ? d[2] / L : 0.0, sb = nGeo == 4 ? d[3] / L : 0.0;
				S.h[0] = 1 + sa; S.h[1] = -sb; S.h[2] = d[0];
				S.h[3] = sb; S.h[4] = 1 + sa; S.h[5] = d[1];
				bool inv = false;
				const Params Si = Invert(S, &inv);
				if (!inv)
					return false;
				bool composeOk = true;
				Params next = Compose(p, Si, &composeOk);
				// Test-only seam (CameraTestSeams.h, GEM-136): unarmed = one relaxed load reading 0, zero behaviour change.
				if (CameraTestSeams::TakeComposeFail(CameraTestSeams::ComposeFailSite::PhotometricRefineStep))
				{
					next.h[8] = 0.0;
					composeOk = false;
				}
				next.type = model.type;
				if (!composeOk || !ParamsFinite(next))   // GEM-136 AMEND-2: an unnormalisable step takes the FellBackDegenerate exit
					return false;
				const double step = MaxCornerDifference(next, p, pic) * diag;
				lastStep = step;
				p = next;
				if (o.fadeTerms)
				{
					gain += d[nGeo];
					offset += d[nGeo + 1];
				}
				++iterations;
				if (!EvalResiduals(self, srcB, s, cx, cy, xPicLo, yPicLo, xPicHi, yPicHi, p, gain, offset, false, minScale, sigma))
					return false;
				if (!(step > o.convergeLumaPx * s))
					break;
			}
			return true;
		}

		template <typename Pix>
		static void Run(PhotometricRefiner& self, const Params& model, const Plane<Pix>& A, const Plane<Pix>& B, double s,
			const Rect& pic, const InlierMask& mask, RefineResult& res)
		{
			const RefineOptions& o = self.m_options;
			const int w = A.w, h = A.h;
			const double cx = pic.CentreX(), cy = pic.CentreY();
			const double diag = std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
			const bool useMask = mask.label != nullptr && mask.gridW > 0 && mask.gridH > 0 && mask.blockSize > 0;
			res.maskUsed = useMask;

			int xPicLo = 0, yPicLo = 0, xPicHi = 0, yPicHi = 0;
			if (!ActivePictureTapBounds(pic, s, w, h, xPicLo, yPicLo, xPicHi, yPicHi))
			{
				res.status = RefineStatus::SkippedFewPixels;
				return;
			}
			const uint32_t satRaw = ClippedCodeCeiling(sizeof(Pix) == 1, A.k);
			double initGain = 1.0, initOffset = 0.0;
			InitialFadePrior(o, initGain, initOffset);
			if (!SelectCandidates(self, A, s, pic, xPicLo, yPicLo, xPicHi, yPicHi, mask, o.minGradientCodes, satRaw, res))
				return;
			double sigma = o.minScaleCodes;
			if (!EvalResiduals(self, B, s, cx, cy, xPicLo, yPicLo, xPicHi, yPicHi, model, initGain, initOffset, true, o.minScaleCodes, sigma))
			{
				res.robustSigma = sigma;
				res.status = RefineStatus::FellBackDegenerate;
				return;
			}

			// Physics-derived noise-activation gate (Rule 1): CandidateGradientCodes uses un-halved differences
			// |T(x+1)-T(x-1)| + |T(y+1)-T(y-1)| = 2(|g_x|+|g_y|), so minGradientCodes corresponds to minGradientCodes / 2
			// in halved-gradient units; 2D halved-gradient noise RMS (robustSigma / sqrt(2)) exceeds minGradientCodes / 2
			// iff robustSigma > (0.5 * sqrt(2)) * minGradientCodes.
			const bool useFilter = o.minGradientCodes > 0.0 && sigma > (0.5 * std::sqrt(2.0)) * o.minGradientCodes;
			Params p = model;
			double gain = initGain, offset = initOffset;
			int iterations = 0;
			double lastStep = 0.0;
			bool degenerate = false;

			if (!useFilter)
			{
				degenerate = !RunGaussNewton(self, B, s, pic, xPicLo, yPicLo, xPicHi, yPicHi, model, p, gain, offset, o.minScaleCodes, sigma, iterations, lastStep);
			}
			else
			{
				BinomialFilter16(A, self.m_fa, xPicLo, yPicLo, xPicHi, yPicHi);
				BinomialFilter16(B, self.m_fb, xPicLo, yPicLo, xPicHi, yPicHi);
				Plane<float> FA, FB;
				FA.d = self.m_fa.data();
				FA.w = w;
				FA.h = h;
				FA.stride = w;
				FA.k = A.k / 16.0;
				FB.d = self.m_fb.data();
				FB.w = w;
				FB.h = h;
				FB.stride = w;
				FB.k = B.k / 16.0;

				const double minGradFilt = o.minGradientCodes * BinomialGradientAttenuation();
				if (!SelectCandidates(self, FA, s, pic, xPicLo, yPicLo, xPicHi, yPicHi, mask, minGradFilt, 16u * satRaw, res))
					return;
				const double minScaleFilt = o.minScaleCodes * kBinomialWhiteNoiseSd;
				double sigmaFilt = minScaleFilt;
				if (!EvalResiduals(self, FB, s, cx, cy, xPicLo, yPicLo, xPicHi, yPicHi, model, initGain, initOffset, true, minScaleFilt, sigmaFilt))
				{
					res.robustSigma = sigmaFilt * kBinomialWhiteNoiseInvSd;
					res.status = RefineStatus::FellBackDegenerate;
					return;
				}
				degenerate = !RunGaussNewton(self, FB, s, pic, xPicLo, yPicLo, xPicHi, yPicHi, model, p, gain, offset, minScaleFilt, sigmaFilt, iterations, lastStep);
				sigma = sigmaFilt;
			}

			res.iterations = iterations;
			res.lastStepPx = lastStep;
			res.robustSigma = useFilter ? (sigma * kBinomialWhiteNoiseInvSd) : sigma;
			if (degenerate || IsDegenerate(p, pic) || !IsFiniteBits(gain) || !IsFiniteBits(offset))
			{
				res.status = RefineStatus::FellBackDegenerate;
				return;
			}
			res.correctionPx = MaxCornerDifference(p, model, pic) * diag;

			// Verify against the record: the same pixels (valid under both models) and the same sigma,
			// using the matching robust objective (Tukey biweight when tukeyBiweight ran > 1 iter, else Huber).
			const double c = o.huberK * sigma;
			const bool useTukeyVerify = o.tukeyBiweight && res.iterations > 1;
			const double cTukey = 4.685 * sigma;
			const std::vector<double>& R0 = self.m_r0;
			const std::vector<double>& R = self.m_r;
			const std::vector<uint8_t>& OK0 = self.m_ok0;
			const std::vector<uint8_t>& OK = self.m_ok;
			const size_t n = self.m_x.size();
			double before = 0, after = 0;
			size_t both = 0;
			for (size_t k = 0; k < n; ++k)
			{
				if (!OK0[k] || !OK[k])
					continue;
				if (useTukeyVerify)
				{
					before += TukeyCost(R0[k], cTukey);
					after += TukeyCost(R[k], cTukey);
				}
				else
				{
					before += HuberCost(R0[k], c);
					after += HuberCost(R[k], c);
				}
				++both;
			}
			if (static_cast<int>(both) < std::max(1, o.minPixels))
			{
				res.status = RefineStatus::FellBackDegenerate;
				return;
			}
			const double varScale = useFilter ? kBinomialWhiteNoiseInvVar : 1.0;
			res.residualBefore = (before / static_cast<double>(both)) * varScale;
			res.residualAfter = (after / static_cast<double>(both)) * varScale;
			if (o.fadeTerms && !(gain >= o.minGain && gain <= o.maxGain))
				res.status = RefineStatus::FellBackPhotometric;
			else if (res.correctionPx > o.maxCorrectionLumaPx * s)
				res.status = RefineStatus::FellBackTooFar;
			else if (!(res.residualAfter < res.residualBefore * (1.0 - o.minImprovement)))
				res.status = RefineStatus::FellBackNoImprovement;
			else
			{
				res.status = RefineStatus::Refined;
				res.model = p;
				res.gain = gain;
				res.offset = offset;
			}
		}
	};

	RefineResult PhotometricRefiner::Refine(const Params& model, const LumaPairView& luma, const Rect& picture, const InlierMask& mask)
	{
		RefineResult res;
		res.model = model;
		res.inFade = m_options.knownInFade;
		const LumaPlane& a = luma.from;
		const LumaPlane& b = luma.to;
		const double s = luma.sourcePxPerPixel;
		const bool lumaOk = a.Valid() && b.Valid() && (a.data8 != nullptr) == (b.data8 != nullptr) && a.width == b.width && a.height == b.height
			&& s > 0 && IsFiniteBits(s) && luma.codeScale > 0 && IsFiniteBits(luma.codeScale)
			&& a.width >= 8 && a.height >= 8 && a.width <= 65535 && a.height <= 65535
			&& !picture.Empty() && picture.left >= 0 && picture.top >= 0
			&& picture.right <= a.width * s + s && picture.bottom <= a.height * s + s;
		if (!lumaOk)
			res.status = RefineStatus::SkippedNoLuma;
		else if (model.type == ModelType::None || !ParamsFinite(model) || IsDegenerate(model, picture))
			res.status = RefineStatus::SkippedModel;
		else if (a.data8)
		{
			Plane<uint8_t> pa, pb;
			pa.d = a.data8; pa.w = a.width; pa.h = a.height; pa.stride = a.stride; pa.k = luma.codeScale;
			pb.d = b.data8; pb.w = b.width; pb.h = b.height; pb.stride = b.stride; pb.k = luma.codeScale;
			Impl::Run(*this, model, pa, pb, s, picture, mask, res);
		}
		else
		{
			Plane<uint16_t> pa, pb;
			pa.d = a.data16; pa.w = a.width; pa.h = a.height; pa.stride = a.stride; pa.k = luma.codeScale;
			pb.d = b.data16; pb.w = b.width; pb.h = b.height; pb.stride = b.stride; pb.k = luma.codeScale;
			Impl::Run(*this, model, pa, pb, s, picture, mask, res);
		}
		if (res.status != RefineStatus::Refined)
		{
			res.model = model;
			res.gain = 1;
			res.offset = 0;
		}
		res.model.type = model.type;
		m_counters.Add(res.status);
		return res;
	}

	RefineResult PhotometricRefine(const Params& model, const LumaPairView& luma, const Rect& picture, const InlierMask& mask,
		const RefineOptions& options)
	{
		PhotometricRefiner refiner(options);
		return refiner.Refine(model, luma, picture, mask);
	}
}
