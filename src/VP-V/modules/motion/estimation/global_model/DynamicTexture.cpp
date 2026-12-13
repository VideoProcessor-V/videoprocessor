// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "DynamicTexture.h"

#include <VP-V/core/OnePole.h>

#include <algorithm>
#include <cmath>

#include "GlobalModelFit.h"

namespace CameraModel
{
	namespace
	{
		inline double Len(double x, double y) { return std::sqrt(x * x + y * y); }

		// Derived noise scale constants for the model-free symmetric discrete vector curvature under i.i.d. component
		// noise sigma = prec:
		//  * 4-point symmetric stencil v(x,y) - 1/4 (v_L + v_R + v_U + v_D): Var = (1 + 4/16) sigma^2 = (5/4) sigma^2
		//  * 2-point symmetric opposing pair v(x,y) - 1/2 (v_A + v_B):       Var = (1 + 2/4)  sigma^2 = (3/2) sigma^2
		// Both stencils cancel ANY linear camera motion (Translation, Similarity, Affine) identically.
		const double kCurvatureSigma4 = std::sqrt(5.0) * 0.5;   // sqrt(5/4)
		const double kCurvatureSigma2 = std::sqrt(1.5);         // sqrt(3/2)

		// SHOULD-1: use the fitter's FINAL precision (quantum floor + raised robust scale) when passed;
		// when called directly (resolvedPrecPx <= 0), still honour the uniform quantization sigma q / sqrt(12).
		inline double ResolvePrecision(const PairInput& in, double resolvedPrecPx)
		{
			if (resolvedPrecPx > 0.0)
				return resolvedPrecPx;
			const double base = in.precisionPx > 0.0 ? in.precisionPx : 0.25 * in.blockSize / 16.0;
			return in.quantumPx > 0.0 ? std::max(base, in.quantumPx / std::sqrt(12.0)) : base;
		}

		// Evaluates the symmetric discrete vector curvature norm |nabla^2 v| and its derived noise sigma at (bx, by).
		// Returns false when neither opposing pair (L+R or U+D) is valid (so linear motion cannot be cancelled).
		inline bool EvalSymmetricCurvatureStride(int bx, int by, int s, int gw, int gh, const uint8_t* valid,
			const float* vxArr, const float* vyArr, double prec, double* curvMagOut, double* sigmaOut)
		{
			const size_t gws = static_cast<size_t>(gw);
			const size_t b = static_cast<size_t>(by) * gws + static_cast<size_t>(bx);
			const size_t st = static_cast<size_t>(s);
			const bool hasL = bx >= s && valid[b - st] != 0;
			const bool hasR = bx + s < gw && valid[b + st] != 0;
			const bool hasU = by >= s && valid[b - st * gws] != 0;
			const bool hasD = by + s < gh && valid[b + st * gws] != 0;
			const bool hasLR = hasL && hasR;
			const bool hasUD = hasU && hasD;
			if (!hasLR && !hasUD)
				return false;
			double avgX = 0.0, avgY = 0.0, sigma = 0.0;
			if (hasLR && hasUD)
			{
				avgX = (static_cast<double>(vxArr[b - st]) + static_cast<double>(vxArr[b + st])
					+ static_cast<double>(vxArr[b - st * gws]) + static_cast<double>(vxArr[b + st * gws])) / 4.0;
				avgY = (static_cast<double>(vyArr[b - st]) + static_cast<double>(vyArr[b + st])
					+ static_cast<double>(vyArr[b - st * gws]) + static_cast<double>(vyArr[b + st * gws])) / 4.0;
				sigma = kCurvatureSigma4 * prec;
			}
			else if (hasLR)
			{
				avgX = 0.5 * (static_cast<double>(vxArr[b - st]) + static_cast<double>(vxArr[b + st]));
				avgY = 0.5 * (static_cast<double>(vyArr[b - st]) + static_cast<double>(vyArr[b + st]));
				sigma = kCurvatureSigma2 * prec;
			}
			else
			{
				avgX = 0.5 * (static_cast<double>(vxArr[b - st * gws]) + static_cast<double>(vxArr[b + st * gws]));
				avgY = 0.5 * (static_cast<double>(vyArr[b - st * gws]) + static_cast<double>(vyArr[b + st * gws]));
				sigma = kCurvatureSigma2 * prec;
			}
			*curvMagOut = Len(static_cast<double>(vxArr[b]) - avgX, static_cast<double>(vyArr[b]) - avgY);
			*sigmaOut = sigma;
			return true;
		}

		inline bool EvalSymmetricCurvature(int bx, int by, int gw, int gh, const uint8_t* valid,
			const float* vxArr, const float* vyArr, double prec, double* curvMagOut, double* sigmaOut)
		{
			return EvalSymmetricCurvatureStride(bx, by, 1, gw, gh, valid, vxArr, vyArr, prec, curvMagOut, sigmaOut);
		}

		inline bool EvalSmoothMultiStrideCurvature(int bx, int by, int gw, int gh, double blockSize, double diagPic, double vMag,
			const uint8_t* valid, const uint8_t* s1Flag, const float* vxArr, const float* vyArr, double sigmas, double prec)
		{
			const size_t gws = static_cast<size_t>(gw);
			const size_t b = static_cast<size_t>(by) * gws + static_cast<size_t>(bx);
			const double vx0 = static_cast<double>(vxArr[b]), vy0 = static_cast<double>(vyArr[b]);
			static const int kStrides[3] = { 2, 4, 8 };
			for (int si = 0; si < 3; ++si)
			{
				const int s = kStrides[si];
				const size_t st = static_cast<size_t>(s);
				const double sb = static_cast<double>(s) * blockSize;
				if (diagPic > 1.0 && sb * 16.0 > diagPic)
					break;
				const double betaS = (diagPic > 1.0) ? ((sb * sb) / (diagPic * diagPic)) * vMag : 0.0;
				const double thr1D = sigmas * (kCurvatureSigma2 * prec) + betaS;

				bool okLR = (bx >= s && bx + s < gw && valid[b - st] != 0 && valid[b + st] != 0
					&& s1Flag[b - st] == 0 && s1Flag[b + st] == 0);
				if (okLR)
				{
					for (int k = 1; k < s; ++k)
					{
						const size_t sk = static_cast<size_t>(k);
						if (!valid[b - sk] || !valid[b + sk] || s1Flag[b - sk] != 0 || s1Flag[b + sk] != 0)
						{
							okLR = false;
							break;
						}
					}
					if (okLR)
					{
						const double ax = 0.5 * (static_cast<double>(vxArr[b - st]) + static_cast<double>(vxArr[b + st]));
						const double ay = 0.5 * (static_cast<double>(vyArr[b - st]) + static_cast<double>(vyArr[b + st]));
						if (Len(vx0 - ax, vy0 - ay) > thr1D)
							return true;
					}
				}

				bool okUD = (by >= s && by + s < gh && valid[b - st * gws] != 0 && valid[b + st * gws] != 0
					&& s1Flag[b - st * gws] == 0 && s1Flag[b + st * gws] == 0);
				if (okUD)
				{
					for (int k = 1; k < s; ++k)
					{
						const size_t sk = static_cast<size_t>(k) * gws;
						if (!valid[b - sk] || !valid[b + sk] || s1Flag[b - sk] != 0 || s1Flag[b + sk] != 0)
						{
							okUD = false;
							break;
						}
					}
					if (okUD)
					{
						const double ax = 0.5 * (static_cast<double>(vxArr[b - st * gws]) + static_cast<double>(vxArr[b + st * gws]));
						const double ay = 0.5 * (static_cast<double>(vyArr[b - st * gws]) + static_cast<double>(vyArr[b + st * gws]));
						if (Len(vx0 - ax, vy0 - ay) > thr1D)
							return true;
					}
				}
			}
			return false;
		}

		inline bool EvalFbCycleIncoherent(int bx, int by, int gw, int gh, double blockSize, const float* fwdX, const float* fwdY,
			const float* bwdX, const float* bwdY, const float* bwdTrust, double sigmas, double prec)
		{
			if (!bwdX || !bwdY) return false;
			const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
			const double fx = static_cast<double>(fwdX[b]), fy = static_cast<double>(fwdY[b]);
			const double lx = static_cast<double>(bx) + fx / blockSize, ly = static_cast<double>(by) + fy / blockSize;
			if (!(lx >= 0.0 && ly >= 0.0 && lx <= gw - 1.0 && ly <= gh - 1.0)) return false;
			const int x0 = static_cast<int>(std::floor(lx)), y0 = static_cast<int>(std::floor(ly));
			const int x1 = (std::min)(gw - 1, x0 + 1), y1 = (std::min)(gh - 1, y0 + 1);
			const double tx = lx - x0, ty = ly - y0;
			const double w[4] = { (1.0 - tx) * (1.0 - ty), tx * (1.0 - ty), (1.0 - tx) * ty, tx * ty };
			const size_t idx[4] = {
				static_cast<size_t>(y0) * gw + x0, static_cast<size_t>(y0) * gw + x1,
				static_cast<size_t>(y1) * gw + x0, static_cast<size_t>(y1) * gw + x1
			};
			double bxVal = 0.0, byVal = 0.0, wSum2 = 0.0;
			for (int k = 0; k < 4; ++k)
			{
				if (bwdTrust && !(bwdTrust[idx[k]] > 0.0f)) return false;
				bxVal += w[k] * static_cast<double>(bwdX[idx[k]]);
				byVal += w[k] * static_cast<double>(bwdY[idx[k]]);
				wSum2 += w[k] * w[k];
			}
			return Len(fx + bxVal, fy + byVal) > sigmas * std::sqrt(1.0 + wSum2) * prec;
		}

		// Order-statistic 8-neighbour (3x3 excluding self) componentwise median of valid vectors around (bx, by).
		// Excluding self eliminates chaotic self-advection bias while preserving exact motion on any linear camera
		// field (symmetric pairs cancel), on checkerboard ripples (4+4 split cancels), and on both the interior
		// (8/8) and straight boundaries (5/8 majority) of rigid moving objects.
		inline bool EvalNeighborMedian8(int bx, int by, int gw, int gh, const uint8_t* valid,
			const float* vxArr, const float* vyArr, double* medXOut, double* medYOut)
		{
			float nbrX[8];
			float nbrY[8];
			int count = 0;
			const int y0 = (by > 0) ? (by - 1) : 0;
			const int y1 = (by + 1 < gh) ? (by + 1) : (gh - 1);
			const int x0 = (bx > 0) ? (bx - 1) : 0;
			const int x1 = (bx + 1 < gw) ? (bx + 1) : (gw - 1);
			for (int ny = y0; ny <= y1; ++ny)
			{
				const size_t row = static_cast<size_t>(ny) * static_cast<size_t>(gw);
				for (int nx = x0; nx <= x1; ++nx)
				{
					if (nx == bx && ny == by)
						continue;
					const size_t nbIdx = row + static_cast<size_t>(nx);
					if (valid[nbIdx] != 0)
					{
						nbrX[count] = vxArr[nbIdx];
						nbrY[count] = vyArr[nbIdx];
						++count;
					}
				}
			}
			if (count == 0)
				return false;
			std::sort(nbrX, nbrX + count);
			std::sort(nbrY, nbrY + count);
			const int mid = count / 2;
			if ((count & 1) != 0)
			{
				*medXOut = static_cast<double>(nbrX[mid]);
				*medYOut = static_cast<double>(nbrY[mid]);
			}
			else
			{
				*medXOut = 0.5 * (static_cast<double>(nbrX[mid - 1]) + static_cast<double>(nbrX[mid]));
				*medYOut = 0.5 * (static_cast<double>(nbrY[mid - 1]) + static_cast<double>(nbrY[mid]));
			}
			return true;
		}
	}

	DynTextureResult DetectDynamicTexture(const DynTextureConfig& cfg, const PairInput& in, const Params& model, DynTextureState& state,
		double resolvedPrecPx)
	{
		DynTextureResult out;
		const int gw = in.gridW, gh = in.gridH;
		if (gw <= 0 || gh <= 0 || in.picture.Empty() || !(in.blockSize > 0) || !(in.pairSeconds > 0) || in.fwdX == nullptr
			|| in.fwdY == nullptr || in.fwdTrust == nullptr || model.type == ModelType::None)
			return out;
		const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
		const double prec = ResolvePrecision(in, resolvedPrecPx);
		const double absThr = cfg.absSigmas * prec;
		const double absThr2 = absThr * absThr;
		const double absThrSafeLo2 = absThr2 * (1.0 - 1e-9);
		const double rel2 = cfg.rel * cfg.rel;
		const bool prevOk = state.have && state.gridW == gw && state.gridH == gh && state.picture == in.picture && state.seconds > 0;
		const double k = prevOk ? in.pairSeconds / state.seconds : 1.0;

		DynTextureBuffers& cb = state.cur;
		if (cb.valid.size() != nb)
		{
			cb.rx.assign(nb, 0.0f); cb.ry.assign(nb, 0.0f); cb.vx.assign(nb, 0.0f); cb.vy.assign(nb, 0.0f); cb.thr.assign(nb, 0.0f);
			cb.valid.assign(nb, 0); cb.dis.assign(nb, 0);
		}
		else
		{
			std::fill(cb.valid.begin(), cb.valid.end(), static_cast<uint8_t>(0));
			std::fill(cb.dis.begin(), cb.dis.end(), static_cast<uint8_t>(0));
		}
		std::vector<float>& rx = cb.rx; std::vector<float>& ry = cb.ry; std::vector<float>& vx = cb.vx; std::vector<float>& vy = cb.vy;
		std::vector<float>& thr = cb.thr; std::vector<uint8_t>& valid = cb.valid; std::vector<uint8_t>& dis = cb.dis;
		int trusted = 0, disagree = 0;
		int tCompared = 0, tIncoh = 0, fCompared = 0, fIncoh = 0;
		// Whole-field camera-advected lag-1 residual autocorrelation accumulators (rhoTemp).
		int rhoCompared = 0;
		double rhoNum = 0.0, rhoDenCur = 0.0, rhoDenPrev = 0.0;
		for (int by = 0; by < gh; ++by)
		{
			const double cy = (by + 0.5) * in.blockSize;
			if (cy < in.picture.top || cy >= in.picture.bottom)
				continue;
			for (int bx = 0; bx < gw; ++bx)
			{
				const double cx = (bx + 0.5) * in.blockSize;
				if (cx < in.picture.left || cx >= in.picture.right)
					continue;
				const size_t b = static_cast<size_t>(by) * gw + bx;
				if (in.textGuard != nullptr && in.textGuard[b] == 1)
					continue;
				const float tr = in.fwdTrust[b];
				if (!(tr > 0.0f) || !IsFiniteBits(tr) || !IsFiniteBits(in.fwdX[b]) || !IsFiniteBits(in.fwdY[b]))
					continue;
				double x, y, mx, my;
				BlockCentre(bx, by, in.blockSize, in.picture, &x, &y);
				Displacement(model, x, y, &mx, &my);
				if (!IsFiniteBits(mx) || !IsFiniteBits(my))
					continue;
				const double fx = static_cast<double>(in.fwdX[b]), fy = static_cast<double>(in.fwdY[b]);
				const double rxv = fx - mx, ryv = fy - my;
				const double m2 = mx * mx + my * my;
				// GEM-149 (P2-3 AMEND): skip sqrt when strictly below absThr; keep exact sqrt whenever near or above it.
				const double t = (cfg.rel <= 0.0 || rel2 * m2 < absThrSafeLo2) ? absThr : std::max(absThr, cfg.rel * std::sqrt(m2));
				const double t2 = t * t;
				const double tSafeLo2 = t2 * (1.0 - 1e-9);
				const double tSafeHi2 = t2 * (1.0 + 1e-9);
				rx[b] = static_cast<float>(rxv);
				ry[b] = static_cast<float>(ryv);
				vx[b] = in.fwdX[b];
				vy[b] = in.fwdY[b];
				thr[b] = static_cast<float>(t);
				valid[b] = 1;
				++trusted;
				const double r2 = rxv * rxv + ryv * ryv;
				const bool d = r2 > tSafeHi2 ? true : (r2 < tSafeLo2 ? false : (std::sqrt(r2) > t));
				dis[b] = d ? 1 : 0;
				disagree += d ? 1 : 0;
				// SHOULD-4: the previous pair's residual is read where this block's content WAS (advected by this block's own vector over the
				// previous pair's duration), not at the same block index: a moving scene would otherwise compare different content. The index is
				// bounds-checked; a block that came from outside the grid has no previous value.
				size_t pb = b;
				bool havePrev = false;
				if (prevOk)
				{
					const double sx = (cx - in.fwdX[b] / k) / in.blockSize - 0.5, sy = (cy - in.fwdY[b] / k) / in.blockSize - 0.5;
					if (IsFiniteBits(sx) && IsFiniteBits(sy) && sx > -0.5 && sy > -0.5 && sx < gw - 0.5 && sy < gh - 0.5)
					{
						const int px0 = static_cast<int>(std::floor(sx + 0.5)), py0 = static_cast<int>(std::floor(sy + 0.5));
						if (px0 >= 0 && px0 < gw && py0 >= 0 && py0 < gh)
						{
							pb = static_cast<size_t>(py0) * gw + px0;
							havePrev = pb < state.prev.valid.size() && state.prev.valid[pb] != 0;
						}
					}
					// Camera-advected lag-1 residual autocorrelation (whole-field, unbiased by chaotic block self-advection).
					const double sxCam = (cx - mx / k) / in.blockSize - 0.5, syCam = (cy - my / k) / in.blockSize - 0.5;
					if (IsFiniteBits(sxCam) && IsFiniteBits(syCam) && sxCam > -0.5 && syCam > -0.5 && sxCam < gw - 0.5 && syCam < gh - 0.5)
					{
						const int cpx = static_cast<int>(std::floor(sxCam + 0.5)), cpy = static_cast<int>(std::floor(syCam + 0.5));
						if (cpx >= 0 && cpx < gw && cpy >= 0 && cpy < gh)
						{
							const size_t cpb = static_cast<size_t>(cpy) * gw + cpx;
							if (cpb < state.prev.valid.size() && state.prev.valid[cpb] != 0)
							{
								const double prx = static_cast<double>(state.prev.rx[cpb]) * k;
								const double pry = static_cast<double>(state.prev.ry[cpb]) * k;
								rhoNum += rxv * prx + ryv * pry;
								rhoDenCur += r2;
								rhoDenPrev += prx * prx + pry * pry;
								++rhoCompared;
							}
						}
					}
				}
				if (havePrev)
				{
					{
						const double qx = state.prev.vx[pb] * k, qy = state.prev.vy[pb] * k;
						const double dfx = fx - qx, dfy = fy - qy;
						const double df2 = dfx * dfx + dfy * dfy;
						++fCompared;
						// Keep exact sqrt for max(absThr, agreeRatio * Len) per CE AMEND; skip sqrt when strictly below absThr.
						if (df2 >= absThrSafeLo2)
						{
							const double v2 = fx * fx + fy * fy;
							const double q2 = qx * qx + qy * qy;
							if (std::sqrt(df2) > std::max(absThr, cfg.agreeRatio * std::sqrt(std::max(v2, q2))))
								++fIncoh;
						}
					}
					const double px = state.prev.rx[pb] * k, py = state.prev.ry[pb] * k;
					const double p2 = px * px + py * py;
					const bool pDis = d || (p2 > tSafeHi2 ? true : (p2 < tSafeLo2 ? false : (std::sqrt(p2) > t)));
					if (pDis)
					{
						++tCompared;
						const double dx = rxv - px, dy = ryv - py;
						const double td2 = dx * dx + dy * dy;
						if (td2 >= tSafeLo2)
						{
							if (std::sqrt(td2) > std::max(t, cfg.agreeRatio * std::sqrt(std::max(r2, p2))))
								++tIncoh;
						}
					}
				}
			}
		}
		// Spatial incoherence (right and lower neighbours that both disagree with the model) + whole-field
		// discrete vector curvature. No disagree >= minShare blind-spot gate: always computed whenever enough trusted blocks exist.
		int sCompared = 0, sIncoh = 0;
		int curvEvaluated = 0, curvIncoh = 0;
		if (trusted >= std::max(1, cfg.minBlocks))
		{
			for (int by = 0; by < gh; ++by)
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t a = static_cast<size_t>(by) * gw + bx;
					if (valid[a])
					{
						double curvMag = 0.0, curvSigma = 0.0;
						if (EvalSymmetricCurvature(bx, by, gw, gh, valid.data(), vx.data(), vy.data(), prec, &curvMag, &curvSigma))
						{
							++curvEvaluated;
							if (curvMag > cfg.absSigmas * curvSigma)
								++curvIncoh;
						}
					}
					if (!dis[a])
						continue;
					const double rxa = static_cast<double>(rx[a]), rya = static_cast<double>(ry[a]);
					const double ma2 = rxa * rxa + rya * rya;
					for (int n = 0; n < 2; ++n)
					{
						const int nx = bx + (n == 0 ? 1 : 0), ny = by + (n == 1 ? 1 : 0);
						if (nx >= gw || ny >= gh)
							continue;
						const size_t c = static_cast<size_t>(ny) * gw + nx;
						if (!dis[c])
							continue;
						++sCompared;
						const double rxc = static_cast<double>(rx[c]), ryc = static_cast<double>(ry[c]);
						const double ddx = rxa - rxc, ddy = rya - ryc;
						const double sd2 = ddx * ddx + ddy * ddy;
						const double sthr = static_cast<double>(std::max(thr[a], thr[c]));
						if (sd2 >= sthr * sthr * (1.0 - 1e-9))
						{
							const double mc2 = rxc * rxc + ryc * ryc;
							if (std::sqrt(sd2) > std::max(sthr, cfg.agreeRatio * std::sqrt(std::max(ma2, mc2))))
								++sIncoh;
						}
					}
				}
		}
		if (trusted >= std::max(1, cfg.minBlocks))
		{
			out.computed = true;
			out.share = static_cast<double>(disagree) / trusted;
			out.haveTemporal = tCompared >= cfg.minCompared;
			out.temporal = out.haveTemporal ? static_cast<double>(tIncoh) / tCompared : 0.0;
			out.field = fCompared >= cfg.minCompared ? static_cast<double>(fIncoh) / fCompared : 0.0;
			out.spatial = sCompared >= cfg.minCompared ? static_cast<double>(sIncoh) / sCompared : 0.0;
			// Diagnostic whole-field signals forwarded to CameraMotion::Signals (dynCurvature, dynRhoTemp); intentionally
			// not wired into out.detected so the camera_eval-calibrated whole-frame verdict stays invariant on non-water scenes.
			out.spatialCurvature = curvEvaluated >= cfg.minCompared ? static_cast<double>(curvIncoh) / curvEvaluated : 0.0;
			out.haveRhoTemp = rhoCompared >= cfg.minCompared && rhoDenCur > 1e-12 && rhoDenPrev > 1e-12;
			out.rhoTemp = out.haveRhoTemp ? std::max(-1.0, std::min(1.0, rhoNum / std::sqrt(rhoDenCur * rhoDenPrev))) : 0.0;
			const bool temporalOk = !out.haveTemporal || out.temporal >= cfg.minTemporal;
			out.detected = out.share >= cfg.minShare && temporalOk && out.spatial >= cfg.minSpatial;
			state.have = true;
			state.gridW = gw;
			state.gridH = gh;
			state.picture = in.picture;
			state.seconds = in.pairSeconds;
			state.prev.rx.swap(cb.rx); state.prev.ry.swap(cb.ry); state.prev.vx.swap(cb.vx); state.prev.vy.swap(cb.vy);
			state.prev.valid.swap(cb.valid);
		}
		else
			state.Reset();   // too few trusted blocks: the history is stale for the next pair
		return out;
	}

	WaterExcludeStats ComputeWaterExclusionMask(const DynTextureExcludeConfig& cfg, const PairInput& in,
		DynTextureState& state, double precPx, std::vector<uint8_t>& maskOut,
		const Params* prevCameraModel)
	{
		WaterExcludeStats stats;
		const int gw = in.gridW, gh = in.gridH;
		if (gw <= 0 || gh <= 0 || in.picture.Empty() || !(in.blockSize > 0) ||
			in.fwdX == nullptr || in.fwdY == nullptr || in.fwdTrust == nullptr)
		{
			maskOut.clear();
			state.scratchProb.clear();
			return stats;
		}
		const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
		maskOut.assign(nb, 0);
		state.scratchProb.assign(nb, 0.0f);
		const double prec = ResolvePrecision(in, precPx);
		const bool seqContinuous = !(in.pairFrom != 0 && state.lastPairTo != 0 && in.pairFrom != state.lastPairTo);
		const bool prevOk = !in.cut && seqContinuous && state.have && state.gridW == gw && state.gridH == gh &&
			state.picture == in.picture && state.seconds > 0 && in.pairSeconds > 0 &&
			state.prev.valid.size() == nb;
		const double k = prevOk ? in.pairSeconds / state.seconds : 1.0;
		// Derived temporal difference threshold: for i.i.d. noise sigma = prec on each pair,
		// std(v_t - k * v_{t-1}) = sqrt(1 + k^2) * prec (zero arbitrary rel * |v| scaling).
		const double temporalThr = cfg.curvatureSigmas * std::sqrt(1.0 + k * k) * prec;
		const bool haveCamModel = prevCameraModel != nullptr && prevCameraModel->type != ModelType::None;
		const double rigidAgreeThr = cfg.curvatureSigmas * prec;
		// Short motion-advected persistence decay via OnePole::AlphaFor (source-time seconds, frame-rate invariant).
		const bool havePrevProb = prevOk && cfg.persistenceSeconds > 0.0 && state.waterProb.size() == nb;
		const double decay = havePrevProb ? (1.0 - OnePole::AlphaFor(in.pairSeconds, cfg.persistenceSeconds)) : 0.0;

		// POD1-M7: reuse hoisted valid buffer on state (zero steady-state per-frame heap allocation).
		std::vector<uint8_t>& valid = state.scratchValid;
		valid.assign(nb, 0);
		for (int by = 0; by < gh; ++by)
		{
			const double cy = (by + 0.5) * in.blockSize;
			if (cy < in.picture.top || cy >= in.picture.bottom)
				continue;
			for (int bx = 0; bx < gw; ++bx)
			{
				const double cx = (bx + 0.5) * in.blockSize;
				if (cx < in.picture.left || cx >= in.picture.right)
					continue;
				const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
				if (in.textGuard != nullptr && in.textGuard[b] == 1)
					continue;
				const float tr = in.fwdTrust[b];
				if (tr > 0.0f && IsFiniteBits(tr) && IsFiniteBits(in.fwdX[b]) && IsFiniteBits(in.fwdY[b]))
					valid[b] = 1;
			}
		}

		const double diagPic = std::hypot(static_cast<double>(in.picture.Width()), static_cast<double>(in.picture.Height()));
		std::vector<uint8_t>& s1Flag = state.scratchRawMask;
		s1Flag.assign(nb, 0);
		for (int by = 0; by < gh; ++by)
		{
			for (int bx = 0; bx < gw; ++bx)
			{
				const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
				if (!valid[b])
					continue;
				double cMag = 0.0, cSig = 0.0;
				if (EvalSymmetricCurvature(bx, by, gw, gh, valid.data(), in.fwdX, in.fwdY, prec, &cMag, &cSig))
				{
					const double vMag = Len(static_cast<double>(in.fwdX[b]), static_cast<double>(in.fwdY[b]));
					const double sb = static_cast<double>(in.blockSize);
					const double betaS = (diagPic > 1.0) ? ((sb * sb) / (diagPic * diagPic)) * vMag : 0.0;
					if (cMag > cfg.curvatureSigmas * cSig + betaS)
						s1Flag[b] = 1;
				}
			}
		}

		for (int by = 0; by < gh; ++by)
		{
			for (int bx = 0; bx < gw; ++bx)
			{
				const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
				if (!valid[b])
					continue;
				++stats.evaluated;

				const double vMag = Len(static_cast<double>(in.fwdX[b]), static_cast<double>(in.fwdY[b]));
				const bool s1Incoh = (s1Flag[b] != 0);
				const bool smoothMultiIncoh = !s1Incoh && EvalSmoothMultiStrideCurvature(bx, by, gw, gh, in.blockSize, diagPic, vMag,
					valid.data(), s1Flag.data(), in.fwdX, in.fwdY, cfg.curvatureSigmas, prec);
				const bool spatialIncoh = s1Incoh || smoothMultiIncoh;
				const bool cycleIncoh = EvalFbCycleIncoherent(bx, by, gw, gh, in.blockSize,
					in.fwdX, in.fwdY, in.bwdX, in.bwdY, in.bwdTrust, cfg.curvatureSigmas, prec);
				const bool candIncoh = spatialIncoh || cycleIncoh;

				// Motion-advected lookup into the previous pair (serves both temporal incoherence and short persistence).
				// Avoids chaotic raw self-advection: uses the previous camera model when available for chaotic/camera-like
				// blocks, and the local 8-neighbour median when no camera model is available or when the block is locally
				// coherent with a rigid moving object (|v - med8| <= curvatureSigmas * prec).
				bool haveTemporal = false;
				bool temporalIncoh = false;
				double carriedProb = 0.0;
				if (prevOk && (candIncoh || havePrevProb))
				{
					const double vx = static_cast<double>(in.fwdX[b]), vy = static_cast<double>(in.fwdY[b]);
					double advX = vx, advY = vy;
					bool haveCamVec = false;
					double camX = 0.0, camY = 0.0;
					if (haveCamModel)
					{
						double x = 0.0, y = 0.0;
						BlockCentre(bx, by, in.blockSize, in.picture, &x, &y);
						Displacement(*prevCameraModel, x, y, &camX, &camY);
						haveCamVec = IsFiniteBits(camX) && IsFiniteBits(camY);
					}
					if (haveCamVec && !spatialIncoh && Len(vx - camX, vy - camY) <= rigidAgreeThr)
					{
						advX = camX;
						advY = camY;
					}
					else
					{
						double medX = 0.0, medY = 0.0;
						const bool haveMed8 = EvalNeighborMedian8(bx, by, gw, gh, valid.data(), in.fwdX, in.fwdY, &medX, &medY);
						if (haveCamVec && (!haveMed8 || Len(vx - medX, vy - medY) > rigidAgreeThr))
						{
							advX = camX;
							advY = camY;
						}
						else if (haveMed8)
						{
							advX = medX;
							advY = medY;
						}
					}
					const double cx = (bx + 0.5) * in.blockSize, cy = (by + 0.5) * in.blockSize;
					const double sx = (cx - advX / k) / in.blockSize - 0.5;
					const double sy = (cy - advY / k) / in.blockSize - 0.5;
					if (IsFiniteBits(sx) && IsFiniteBits(sy) && sx > -0.5 && sy > -0.5 && sx < gw - 0.5 && sy < gh - 0.5)
					{
						const int px0 = static_cast<int>(std::floor(sx + 0.5));
						const int py0 = static_cast<int>(std::floor(sy + 0.5));
						if (px0 >= 0 && px0 < gw && py0 >= 0 && py0 < gh)
						{
							const size_t pb = static_cast<size_t>(py0) * static_cast<size_t>(gw) + static_cast<size_t>(px0);
							if (state.prev.valid[pb] != 0)
							{
								if (candIncoh)
								{
									haveTemporal = true;
									const double qx = static_cast<double>(state.prev.vx[pb]) * k;
									const double qy = static_cast<double>(state.prev.vy[pb]) * k;
									temporalIncoh = Len(vx - qx, vy - qy) > temporalThr;
								}
								if (havePrevProb)
									carriedProb = static_cast<double>(state.waterProb[pb]) * decay;
							}
						}
					}
				}

				const bool rawDrop = smoothMultiIncoh || (candIncoh && (haveTemporal ? temporalIncoh : true));
				const double prob = std::max(rawDrop ? 1.0 : 0.0, carriedProb);
				state.scratchProb[b] = static_cast<float>(prob);
				if (rawDrop || prob >= 0.5)
				{
					maskOut[b] = 1;
					++stats.excluded;
				}
			}
		}

		// 3x3 cell-grid neighbor fill ("no rigid island in the middle of the ocean"):
		// Any single unflagged in-picture cell surrounded by >= neighborFillMin (6/8) flagged valid neighbors
		// is folded into the contiguous water sheet. Synchronous snapshot prevents runaway cascading; border /
		// active-rect edge cells have <= 5 valid neighbors so blanking never bleeds in.
		if (cfg.neighborFillMin > 0 && cfg.neighborFillMin <= 8 && stats.excluded > 0)
		{
			state.scratchRawMask.assign(maskOut.begin(), maskOut.end());
			const uint8_t* rawMask = state.scratchRawMask.data();
			for (int by = 1; by + 1 < gh; ++by)
			{
				for (int bx = 1; bx + 1 < gw; ++bx)
				{
					const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
					if (!valid[b] || rawMask[b] != 0)
						continue;
					int flaggedNbrs = 0;
					double flaggedProbSum = 0.0;
					for (int dy = -1; dy <= 1; ++dy)
					{
						const size_t row = static_cast<size_t>(by + dy) * static_cast<size_t>(gw);
						for (int dx = -1; dx <= 1; ++dx)
						{
							if (dx == 0 && dy == 0)
								continue;
							const size_t nbIdx = row + static_cast<size_t>(bx + dx);
							if (valid[nbIdx] && rawMask[nbIdx] != 0)
							{
								++flaggedNbrs;
								flaggedProbSum += static_cast<double>(state.scratchProb[nbIdx]);
							}
						}
					}
					if (flaggedNbrs >= cfg.neighborFillMin)
					{
						maskOut[b] = 1;
						// Fold filled interior hole into the surrounding water sheet's persistence probability
						// (mean of its Pass-1 flagged 8-neighbours, guaranteed >= 0.5; order-independent since
						// rawMask[nbIdx] != 0 only reads untouched Pass-1 cells).
						const double filledProb = flaggedProbSum / static_cast<double>(flaggedNbrs);
						if (filledProb > static_cast<double>(state.scratchProb[b]))
							state.scratchProb[b] = static_cast<float>(filledProb);
						++stats.excluded;
					}
				}
			}
		}
		return stats;
	}

	void RecordRawFieldForWaterExclusion(const PairInput& in, DynTextureState& state)
	{
		const int gw = in.gridW, gh = in.gridH;
		if (gw <= 0 || gh <= 0 || in.picture.Empty() || !(in.blockSize > 0) || !(in.pairSeconds > 0) ||
			in.fwdX == nullptr || in.fwdY == nullptr || in.fwdTrust == nullptr)
		{
			state.Reset();
			return;
		}
		const size_t nb = static_cast<size_t>(gw) * static_cast<size_t>(gh);
		if (state.prev.valid.size() != nb)
		{
			state.prev.vx.assign(nb, 0.0f);
			state.prev.vy.assign(nb, 0.0f);
			state.prev.valid.assign(nb, 0);
		}
		else
			std::fill(state.prev.valid.begin(), state.prev.valid.end(), static_cast<uint8_t>(0));
		int validCount = 0;
		for (int by = 0; by < gh; ++by)
		{
			const double cy = (by + 0.5) * in.blockSize;
			if (cy < in.picture.top || cy >= in.picture.bottom)
				continue;
			for (int bx = 0; bx < gw; ++bx)
			{
				const double cx = (bx + 0.5) * in.blockSize;
				if (cx < in.picture.left || cx >= in.picture.right)
					continue;
				const size_t b = static_cast<size_t>(by) * static_cast<size_t>(gw) + static_cast<size_t>(bx);
				if (in.textGuard != nullptr && in.textGuard[b] == 1)
					continue;
				const float tr = in.fwdTrust[b];
				if (!(tr > 0.0f) || !IsFiniteBits(tr) || !IsFiniteBits(in.fwdX[b]) || !IsFiniteBits(in.fwdY[b]))
					continue;
				state.prev.vx[b] = in.fwdX[b];
				state.prev.vy[b] = in.fwdY[b];
				state.prev.valid[b] = 1;
				++validCount;
			}
		}
		if (validCount > 0)
		{
			state.have = true;
			state.gridW = gw;
			state.gridH = gh;
			state.picture = in.picture;
			state.seconds = in.pairSeconds;
			state.lastPairTo = in.pairTo;
			if (state.scratchProb.size() == nb)
				state.waterProb.swap(state.scratchProb);
			else
				state.waterProb.assign(nb, 0.0f);
		}
		else
			state.Reset();
	}
}
