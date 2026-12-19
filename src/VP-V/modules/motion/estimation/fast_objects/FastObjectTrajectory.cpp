// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Stage B implementation: camera-stabilized window mapping, Cramer-Rao covariance propagation,
// exact Hungarian GNN association, bounce/impulse stitching, BIC 4-model trajectory classifier,
// 2.5D perspective depth check, motion-blur tangent alignment, shutter estimation, 64x36 clutter
// hotspot auto-mask, and session ball appearance prior.
#include "FastObjectTrajectory.h"
#include "FastObjectRefineRef.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace FastObjects
{
	namespace
	{
		constexpr double kForbiddenCost = 1e12;
		// Clutter hotspot suppression threshold: 3 clutter rejections within decay window (matches 3-frame confirmation).
		constexpr float kHotspotSuppressThreshold = 3.0f;
		// Saturation ceiling: caps post-clutter recovery to 2*ln(2) ~ 1.39 s.
		constexpr float kHotspotMaxHeat = 2.0f * kHotspotSuppressThreshold;
		// Uniform 1-source-px quantization std floor for Cramer-Rao centroid localization.
		constexpr double kCentroidFloorPx = kInvSqrt12;

		// Analytical 2x2 Jacobian of 3x3 homography p at picture-centred (x, y).
		inline void HomographyJacobian(const CameraModel::Params& p, double x, double y, double j[4])
		{
			const double h8 = p.h[8];
			const double nx = p.h[0] * x + p.h[1] * y + p.h[2];
			const double ny = p.h[3] * x + p.h[4] * y + p.h[5];
			const double w = p.h[6] * x + p.h[7] * y + h8;
			if (!CameraModel::IsFiniteBits(w) || !CameraModel::IsFiniteBits(h8) ||
				!(std::fabs(h8) > 1e-12) || !((w * h8) > 1e-4 * (h8 * h8)))
			{
				j[0] = j[1] = j[2] = j[3] = 0.0;
				return;
			}
			const double iw = 1.0 / w;
			const double u = nx * iw;
			const double v = ny * iw;
			j[0] = (p.h[0] - p.h[6] * u) * iw;
			j[1] = (p.h[1] - p.h[7] * u) * iw;
			j[2] = (p.h[3] - p.h[6] * v) * iw;
			j[3] = (p.h[4] - p.h[7] * v) * iw;
		}

		// Inverse of a 2x2 symmetric positive-definite matrix; returns false if singular.
		inline bool InvertSym2x2(double a, double b, double d, double& ia, double& ib, double& id)
		{
			const double det = a * d - b * b;
			if (!CameraModel::IsFiniteBits(det) || !(det > 1e-12))
				return false;
			const double inv = 1.0 / det;
			ia = d * inv;
			ib = -b * inv;
			id = a * inv;
			return true;
		}

		// Small dense symmetric linear solver (Gaussian elimination with partial pivoting, N <= 8).
		template <int MaxN>
		bool SolveLinearSystem(int n, const double A_in[MaxN][MaxN], const double b_in[MaxN], double x_out[MaxN], double invDiag_out[MaxN] = nullptr)
		{
			double M[MaxN][MaxN * 2];
			for (int r = 0; r < n; ++r)
			{
				for (int c = 0; c < n; ++c)
				{
					M[r][c] = A_in[r][c];
					M[r][n + c] = (r == c) ? 1.0 : 0.0;
				}
			}
			double rhs[MaxN];
			for (int r = 0; r < n; ++r)
				rhs[r] = b_in[r];

			for (int col = 0; col < n; ++col)
			{
				int pivot = col;
				double bestAbs = std::fabs(M[col][col]);
				for (int r = col + 1; r < n; ++r)
				{
					const double v = std::fabs(M[r][col]);
					if (v > bestAbs)
					{
						bestAbs = v;
						pivot = r;
					}
				}
				if (!CameraModel::IsFiniteBits(bestAbs) || !(bestAbs > 1e-12))
					return false;
				if (pivot != col)
				{
					for (int c = col; c < 2 * n; ++c)
						std::swap(M[col][c], M[pivot][c]);
					std::swap(rhs[col], rhs[pivot]);
				}
				const double diag = M[col][col];
				const double invDiag = 1.0 / diag;
				for (int c = col; c < 2 * n; ++c)
					M[col][c] *= invDiag;
				rhs[col] *= invDiag;

				for (int r = 0; r < n; ++r)
				{
					if (r == col)
						continue;
					const double f = M[r][col];
					if (f == 0.0)
						continue;
					for (int c = col; c < 2 * n; ++c)
						M[r][c] -= f * M[col][c];
					rhs[r] -= f * rhs[col];
				}
			}

			for (int r = 0; r < n; ++r)
			{
				if (!CameraModel::IsFiniteBits(rhs[r]))
					return false;
				x_out[r] = rhs[r];
				if (invDiag_out)
					invDiag_out[r] = std::fmax(0.0, M[r][n + r]);
			}
			return true;
		}

		// Accumulate quadratic Mahalanobis residual sum (p - f)^T W (p - f).
		inline double Mahalanobis2D(double rx, double ry, double wxx, double wxy, double wyy)
		{
			return wxx * rx * rx + 2.0 * wxy * rx * ry + wyy * ry * ry;
		}

		struct SampleWeights
		{
			double wxx[kWindowRingCapacity];
			double wxy[kWindowRingCapacity];
			double wyy[kWindowRingCapacity];
			double tNorm[kWindowRingCapacity];
			double tScale = 1.0;
		};

		void BuildSampleWeights(const WindowSample* samples, int n, SampleWeights& sw)
		{
			double maxAbsTau = 0.0;
			for (int i = 0; i < n; ++i)
				maxAbsTau = std::fmax(maxAbsTau, std::fabs(samples[i].tauSec));
			sw.tScale = (maxAbsTau > 1e-4) ? maxAbsTau : 1.0;
			const double invScale = 1.0 / sw.tScale;

			for (int i = 0; i < n; ++i)
			{
				sw.tNorm[i] = samples[i].tauSec * invScale;
				double ia = 1.0, ib = 0.0, id = 1.0;
				if (!InvertSym2x2(samples[i].covXX, samples[i].covXY, samples[i].covYY, ia, ib, id))
				{
					ia = 1.0;
					ib = 0.0;
					id = 1.0;
				}
				sw.wxx[i] = ia;
				sw.wxy[i] = ib;
				sw.wyy[i] = id;
			}
		}

		// Fit Static model (d=2): p(t) = p0.
		bool FitStatic(const WindowSample* s, int n, const SampleWeights& sw, double& p0x, double& p0y, double& chi2)
		{
			double A[2][2] = { { 0, 0 }, { 0, 0 } };
			double b[2] = { 0, 0 };
			for (int i = 0; i < n; ++i)
			{
				A[0][0] += sw.wxx[i];
				A[0][1] += sw.wxy[i];
				A[1][0] += sw.wxy[i];
				A[1][1] += sw.wyy[i];
				b[0] += sw.wxx[i] * s[i].x + sw.wxy[i] * s[i].y;
				b[1] += sw.wxy[i] * s[i].x + sw.wyy[i] * s[i].y;
			}
			double sol[2];
			if (!SolveLinearSystem<2>(2, A, b, sol))
				return false;
			p0x = sol[0];
			p0y = sol[1];
			chi2 = 0.0;
			for (int i = 0; i < n; ++i)
				chi2 += Mahalanobis2D(s[i].x - p0x, s[i].y - p0y, sw.wxx[i], sw.wxy[i], sw.wyy[i]);
			return true;
		}

		// Fit LinearGlide CV model (d=4): p(t) = p0 + v * t.
		bool FitLinearCV(
			const WindowSample* s, int n, const SampleWeights& sw,
			double& p0x, double& p0y, double& vxSec, double& vySec, double& chi2)
		{
			double A[4][4];
			double b[4];
			std::memset(A, 0, sizeof(A));
			std::memset(b, 0, sizeof(b));

			for (int i = 0; i < n; ++i)
			{
				const double t = sw.tNorm[i];
				const double phi[2] = { 1.0, t };
				for (int r = 0; r < 2; ++r)
				{
					const double rx = phi[r];
					b[r] += rx * (sw.wxx[i] * s[i].x + sw.wxy[i] * s[i].y);
					b[2 + r] += rx * (sw.wxy[i] * s[i].x + sw.wyy[i] * s[i].y);
					for (int c = 0; c < 2; ++c)
					{
						const double rc = rx * phi[c];
						A[r][c] += rc * sw.wxx[i];
						A[r][2 + c] += rc * sw.wxy[i];
						A[2 + r][c] += rc * sw.wxy[i];
						A[2 + r][2 + c] += rc * sw.wyy[i];
					}
				}
			}

			double sol[4];
			if (!SolveLinearSystem<4>(4, A, b, sol))
				return false;
			p0x = sol[0];
			p0y = sol[2];
			vxSec = sol[1] / sw.tScale;
			vySec = sol[3] / sw.tScale;
			chi2 = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const double fx = p0x + vxSec * s[i].tauSec;
				const double fy = p0y + vySec * s[i].tauSec;
				chi2 += Mahalanobis2D(s[i].x - fx, s[i].y - fy, sw.wxx[i], sw.wxy[i], sw.wyy[i]);
			}
			return true;
		}

		// Fit LinearGlide with Tangential Drag (d=5): p(t) = p0 + v * t + 0.5 * a_par * u * t^2, a_par <= 0.
		bool FitLinearDrag(
			const WindowSample* s, int n, const SampleWeights& sw,
			double initVxSec, double initVySec,
			double& p0x, double& p0y, double& vxSec, double& vySec, double& axSec2, double& aySec2, double& chi2)
		{
			double speed = std::sqrt(initVxSec * initVxSec + initVySec * initVySec);
			if (!(speed > 1e-3))
				return false;
			double ux = initVxSec / speed;
			double uy = initVySec / speed;

			double sol[5] = { 0, 0, 0, 0, 0 };
			for (int iter = 0; iter < 2; ++iter)
			{
				double A[5][5];
				double b[5];
				std::memset(A, 0, sizeof(A));
				std::memset(b, 0, sizeof(b));

				for (int i = 0; i < n; ++i)
				{
					const double t = sw.tNorm[i];
					const double q = 0.5 * t * t;
					// Basis rows for x and y:
					// x = p0x + vxN * t + aParN * ux * q
					// y = p0y + vyN * t + aParN * uy * q
					const double jx[5] = { 1.0, t, 0.0, 0.0, ux * q };
					const double jy[5] = { 0.0, 0.0, 1.0, t, uy * q };
					for (int r = 0; r < 5; ++r)
					{
						const double wxr = sw.wxx[i] * jx[r] + sw.wxy[i] * jy[r];
						const double wyr = sw.wxy[i] * jx[r] + sw.wyy[i] * jy[r];
						b[r] += wxr * s[i].x + wyr * s[i].y;
						for (int c = 0; c < 5; ++c)
							A[r][c] += wxr * jx[c] + wyr * jy[c];
					}
				}
				if (!SolveLinearSystem<5>(5, A, b, sol))
					return false;
				const double nvx = sol[1] / sw.tScale;
				const double nvy = sol[3] / sw.tScale;
				const double nspd = std::sqrt(nvx * nvx + nvy * nvy);
				if (!(nspd > 1e-3))
					return false;
				ux = nvx / nspd;
				uy = nvy / nspd;
			}

			// Drag must decelerate (aPar <= 0 along velocity direction).
			const double aParSec2 = sol[4] / (sw.tScale * sw.tScale);
			if (aParSec2 >= 0.0)
				return false;

			p0x = sol[0];
			p0y = sol[2];
			vxSec = sol[1] / sw.tScale;
			vySec = sol[3] / sw.tScale;
			axSec2 = aParSec2 * ux;
			aySec2 = aParSec2 * uy;
			chi2 = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const double t = s[i].tauSec;
				const double fx = p0x + vxSec * t + 0.5 * axSec2 * t * t;
				const double fy = p0y + vySec * t + 0.5 * aySec2 * t * t;
				chi2 += Mahalanobis2D(s[i].x - fx, s[i].y - fy, sw.wxx[i], sw.wxy[i], sw.wyy[i]);
			}
			return true;
		}

		// Fit Ballistic / Parabolic model (d=6): p(t) = p0 + v * t + 0.5 * a * t^2.
		bool FitBallistic(
			const WindowSample* s, int n, const SampleWeights& sw,
			double& p0x, double& p0y, double& vxSec, double& vySec,
			double& axSec2, double& aySec2, double& sigmaAySec2, double& chi2)
		{
			double A[6][6];
			double b[6];
			std::memset(A, 0, sizeof(A));
			std::memset(b, 0, sizeof(b));

			for (int i = 0; i < n; ++i)
			{
				const double t = sw.tNorm[i];
				const double phi[3] = { 1.0, t, 0.5 * t * t };
				for (int r = 0; r < 3; ++r)
				{
					const double rx = phi[r];
					b[r] += rx * (sw.wxx[i] * s[i].x + sw.wxy[i] * s[i].y);
					b[3 + r] += rx * (sw.wxy[i] * s[i].x + sw.wyy[i] * s[i].y);
					for (int c = 0; c < 3; ++c)
					{
						const double rc = rx * phi[c];
						A[r][c] += rc * sw.wxx[i];
						A[r][3 + c] += rc * sw.wxy[i];
						A[3 + r][c] += rc * sw.wxy[i];
						A[3 + r][3 + c] += rc * sw.wyy[i];
					}
				}
			}

			double sol[6];
			double invDiag[6];
			if (!SolveLinearSystem<6>(6, A, b, sol, invDiag))
				return false;
			const double tScale2 = sw.tScale * sw.tScale;
			p0x = sol[0];
			p0y = sol[3];
			vxSec = sol[1] / sw.tScale;
			vySec = sol[4] / sw.tScale;
			axSec2 = sol[2] / tScale2;
			aySec2 = sol[5] / tScale2;
			sigmaAySec2 = std::sqrt(invDiag[5]) / tScale2;
			chi2 = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const double t = s[i].tauSec;
				const double fx = p0x + vxSec * t + 0.5 * axSec2 * t * t;
				const double fy = p0y + vySec * t + 0.5 * aySec2 * t * t;
				chi2 += Mahalanobis2D(s[i].x - fx, s[i].y - fy, sw.wxx[i], sw.wxy[i], sw.wyy[i]);
			}
			return true;
		}

		// Two-leg Impulse fit at fixed split time tauS between samples[splitK] and samples[splitK+1].
		// Solves 6 linear parameters (psX, vMinusX, vPlusX, psY, vMinusY, vPlusY) + optional shared gravity ay >= 0.
		struct ImpulseFitResult
		{
			bool ok = false;
			double tauS = 0.0;
			double psX = 0.0, psY = 0.0;
			double vMinusX = 0.0, vMinusY = 0.0;
			double vPlusX = 0.0, vPlusY = 0.0;
			double sharedAy = 0.0;
			double sigmaVMinus = 0.0;
			double sigmaVPlus = 0.0;
			double sigmaDeltaV = 0.0;
			double chi2 = 1e30;
			int dofParams = 7;
			int splitIndex = -1;
		};

		ImpulseFitResult SolveImpulseAtTau(
			const WindowSample* s, int n, const SampleWeights& sw, int splitK, double tauS, bool withGravity)
		{
			ImpulseFitResult res;
			res.tauS = tauS;
			res.splitIndex = splitK;
			res.dofParams = withGravity ? 8 : 7;

			const int dim = withGravity ? 7 : 6;
			double A[7][7];
			double b[7];
			std::memset(A, 0, sizeof(A));
			std::memset(b, 0, sizeof(b));

			const double invScale = 1.0 / sw.tScale;
			for (int i = 0; i < n; ++i)
			{
				const double dtN = (s[i].tauSec - tauS) * invScale;
				const bool isLeft = (i <= splitK);
				double jx[7] = { 1.0, isLeft ? dtN : 0.0, isLeft ? 0.0 : dtN, 0.0, 0.0, 0.0, 0.0 };
				double jy[7] = { 0.0, 0.0, 0.0, 1.0, isLeft ? dtN : 0.0, isLeft ? 0.0 : dtN, withGravity ? (0.5 * dtN * dtN) : 0.0 };
				for (int r = 0; r < dim; ++r)
				{
					const double wxr = sw.wxx[i] * jx[r] + sw.wxy[i] * jy[r];
					const double wyr = sw.wxy[i] * jx[r] + sw.wyy[i] * jy[r];
					b[r] += wxr * s[i].x + wyr * s[i].y;
					for (int c = 0; c < dim; ++c)
						A[r][c] += wxr * jx[c] + wyr * jy[c];
				}
			}

			double sol[7];
			double invDiag[7];
			if (!SolveLinearSystem<7>(dim, A, b, sol, invDiag))
				return res;

			const double tScale2 = sw.tScale * sw.tScale;
			double ay = withGravity ? (sol[6] / tScale2) : 0.0;
			if (withGravity && ay < 0.0)
				return res; // Gravity must point downward (y-down convention)

			res.ok = true;
			res.psX = sol[0];
			res.vMinusX = sol[1] / sw.tScale;
			res.vPlusX = sol[2] / sw.tScale;
			res.psY = sol[3];
			res.vMinusY = sol[4] / sw.tScale;
			res.vPlusY = sol[5] / sw.tScale;
			res.sharedAy = ay;
			res.sigmaVMinus = std::sqrt(invDiag[1] + invDiag[4]) / sw.tScale;
			res.sigmaVPlus = std::sqrt(invDiag[2] + invDiag[5]) / sw.tScale;
			res.sigmaDeltaV = std::sqrt(res.sigmaVMinus * res.sigmaVMinus + res.sigmaVPlus * res.sigmaVPlus);

			res.chi2 = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const double dt = s[i].tauSec - tauS;
				const bool isLeft = (i <= splitK);
				const double vx = isLeft ? res.vMinusX : res.vPlusX;
				const double vy = isLeft ? res.vMinusY : res.vPlusY;
				const double fx = res.psX + vx * dt;
				const double fy = res.psY + vy * dt + 0.5 * res.sharedAy * dt * dt;
				res.chi2 += Mahalanobis2D(s[i].x - fx, s[i].y - fy, sw.wxx[i], sw.wxy[i], sw.wyy[i]);
			}
			return res;
		}

		// Golden-section search for optimal vertex time tauS in [tau_k, tau_{k+1}].
		ImpulseFitResult OptimizeImpulseOnInterval(
			const WindowSample* s, int n, const SampleWeights& sw, int splitK, bool withGravity)
		{
			double lo = s[splitK].tauSec;
			double hi = s[splitK + 1].tauSec;
			if (!(hi > lo + 1e-6))
				return ImpulseFitResult{};

			constexpr double kPhi = 0.6180339887498949;
			double c = hi - kPhi * (hi - lo);
			double d = lo + kPhi * (hi - lo);
			ImpulseFitResult fc = SolveImpulseAtTau(s, n, sw, splitK, c, withGravity);
			ImpulseFitResult fd = SolveImpulseAtTau(s, n, sw, splitK, d, withGravity);

			for (int iter = 0; iter < 14; ++iter)
			{
				const double vc = fc.ok ? fc.chi2 : 1e30;
				const double vd = fd.ok ? fd.chi2 : 1e30;
				if (vc < vd)
				{
					hi = d;
					d = c;
					fd = fc;
					c = hi - kPhi * (hi - lo);
					fc = SolveImpulseAtTau(s, n, sw, splitK, c, withGravity);
				}
				else
				{
					lo = c;
					c = d;
					fc = fd;
					d = lo + kPhi * (hi - lo);
					fd = SolveImpulseAtTau(s, n, sw, splitK, d, withGravity);
				}
			}

			// Also check interval midpoint & endpoints (vertex can sit right on a frame timestamp).
			ImpulseFitResult best = (fc.ok && (!fd.ok || fc.chi2 <= fd.chi2)) ? fc : fd;
			const double endpoints[3] = { s[splitK].tauSec, 0.5 * (lo + hi), s[splitK + 1].tauSec };
			for (int e = 0; e < 3; ++e)
			{
				ImpulseFitResult cand = SolveImpulseAtTau(s, n, sw, splitK, endpoints[e], withGravity);
				if (cand.ok && (!best.ok || cand.chi2 < best.chi2))
					best = cand;
			}
			return best;
		}

		// Evaluate impulse curve position & instantaneous velocity at time tau.
		inline void EvalImpulseAt(const ImpulseFitResult& imp, double tau, double& ox, double& oy, double& vx, double& vy)
		{
			const double dt = tau - imp.tauS;
			const bool isLeft = (tau <= imp.tauS);
			const double v0x = isLeft ? imp.vMinusX : imp.vPlusX;
			const double v0y = isLeft ? imp.vMinusY : imp.vPlusY;
			ox = imp.psX + v0x * dt;
			oy = imp.psY + v0y * dt + 0.5 * imp.sharedAy * dt * dt;
			vx = v0x;
			vy = v0y + imp.sharedAy * dt;
		}

		// 2.5D Pinhole Perspective Depth model (spec C.4.3):
		// Tracks 1/r(t) = c0 + c1*t and projects (x/r, y/r) linearly or parabolically.
		struct PerspectiveFitResult
		{
			bool ok = false;
			TrajectoryType type = TrajectoryType::LinearGlide;
			double p0x = 0.0, p0y = 0.0;
			double vxSec = 0.0, vySec = 0.0;
			double axSec2 = 0.0, aySec2 = 0.0;
			double nextDispX = 0.0, nextDispY = 0.0;
			double radiusAtZero = 0.0;
			double radiusRatePerSec = 0.0;
			double chi2 = 1e30;
			int dofParams = 5;
		};

		PerspectiveFitResult FitPerspectiveDepth(
			const WindowSample* s, int n, const SampleWeights& sw,
			double pairSeconds, const CameraModel::Rect& picture,
			double maxSpeedPxSec, double maxPhysAccelPxSec2)
		{
			PerspectiveFitResult out;
			if (n < 4)
				return out;

			// Fit 1/r(tau) = c0 + c1 * tau_norm via weighted least squares.
			double A2[2][2] = { { 0, 0 }, { 0, 0 } };
			double b2[2] = { 0, 0 };
			for (int i = 0; i < n; ++i)
			{
				if (!(s[i].radiusPx > 0.5))
					return out;
				const double u = 1.0 / s[i].radiusPx;
				// Exact delta-method variance Var(1/r) = sigma_r^2 / r^4 from sample's own Cramer-Rao covariance.
				const double varR = std::fmax(0.5 * (s[i].covXX + s[i].covYY), kCentroidFloorPx * kCentroidFloorPx);
				const double r2 = s[i].radiusPx * s[i].radiusPx;
				const double wu = (r2 * r2) / varR;
				const double t = sw.tNorm[i];
				A2[0][0] += wu;
				A2[0][1] += wu * t;
				A2[1][0] += wu * t;
				A2[1][1] += wu * t * t;
				b2[0] += wu * u;
				b2[1] += wu * t * u;
			}

			double solU[2];
			double invDiagU[2];
			if (!SolveLinearSystem<2>(2, A2, b2, solU, invDiagU))
				return out;

			const double c0 = solU[0];
			const double c1N = solU[1];
			const double sigmaC1N = std::sqrt(invDiagU[1]);
			// Require non-trivial depth slope (|c1| > 1.5*sigma; BIC still penalizes the extra depth DOF by +ln(2N)).
			if (!(std::fabs(c1N) > 1.5 * sigmaC1N) || !(c0 > 1e-4))
				return out;

			for (int i = 0; i < n; ++i)
			{
				if (!(c0 + c1N * sw.tNorm[i] > 1e-4))
					return out;
			}

			const double picCx = picture.Empty() ? 0.0 : picture.CentreX();
			const double picCy = picture.Empty() ? 0.0 : picture.CentreY();

			// Fit 3D linear (d=5: X0, Vx, Y0, Vy, k) and 3D ballistic (d=7: + Ax, Ay) in image-plane WLS.
			// Notice x(t) - picCx = (X0 + Vx*t + 0.5*Ax*t^2) / (1 + k*t) is EXACTLY LINEAR in (X0, Vx, Ax) given k = c1/c0.
			auto evalProjPolyAtK = [&](double kVal, int order, double& outChi2, double solP[6], double invDiagP[6]) -> bool
			{
				for (int i = 0; i < n; ++i)
				{
					if (!(1.0 + kVal * sw.tNorm[i] > 0.25))
						return false;
				}
				if (std::isfinite(pairSeconds) && pairSeconds > 0.0 && !(1.0 + kVal * (pairSeconds / sw.tScale) > 0.25))
					return false;
				const int dim = 2 * order;
				double A[6][6];
				double b[6];
				std::memset(A, 0, sizeof(A));
				std::memset(b, 0, sizeof(b));
				for (int i = 0; i < n; ++i)
				{
					const double t = sw.tNorm[i];
					const double invU = 1.0 / (c0 * (1.0 + kVal * t));
					const double phi[3] = { invU, t * invU, 0.5 * t * t * invU };
					const double rx = s[i].x - picCx;
					const double ry = s[i].y - picCy;
					for (int r = 0; r < order; ++r)
					{
						b[r] += phi[r] * (sw.wxx[i] * rx + sw.wxy[i] * ry);
						b[order + r] += phi[r] * (sw.wxy[i] * rx + sw.wyy[i] * ry);
						for (int c = 0; c < order; ++c)
						{
							const double rc = phi[r] * phi[c];
							A[r][c] += rc * sw.wxx[i];
							A[r][order + c] += rc * sw.wxy[i];
							A[order + r][c] += rc * sw.wxy[i];
							A[order + r][order + c] += rc * sw.wyy[i];
						}
					}
				}
				if (!SolveLinearSystem<6>(dim, A, b, solP, invDiagP))
					return false;
				outChi2 = 0.0;
				for (int i = 0; i < n; ++i)
				{
					const double t = sw.tNorm[i];
					const double invU = 1.0 / (c0 * (1.0 + kVal * t));
					double px = solP[0] + solP[1] * t;
					double py = solP[order] + solP[order + 1] * t;
					if (order == 3)
					{
						px += 0.5 * solP[2] * t * t;
						py += 0.5 * solP[order + 2] * t * t;
					}
					const double fx = picCx + px * invU;
					const double fy = picCy + py * invU;
					outChi2 += Mahalanobis2D(s[i].x - fx, s[i].y - fy, sw.wxx[i], sw.wxy[i], sw.wyy[i]);
				}
				return true;
			};

			// Refine depth rate k = c1 / c0 within [0.5 * kInit, 2.0 * kInit] (strictly preserving observed dr/dt sign)
			// to eliminate half-res Sheppard radius bias while staying anchored to the measured apparent-size change.
			const double kInit = c1N / c0;
			double kBest = kInit;
			{
				double lo = (kInit < 0.0) ? (2.0 * kInit) : (0.5 * kInit);
				double hi = (kInit < 0.0) ? (0.5 * kInit) : (2.0 * kInit);
				constexpr double kPhi = 0.6180339887498949;
				double cK = hi - kPhi * (hi - lo);
				double dK = lo + kPhi * (hi - lo);
				double tmpSol[6] = {}, tmpInv[6] = {};
				double fc = 1e30, fd = 1e30;
				if (!evalProjPolyAtK(cK, 2, fc, tmpSol, tmpInv)) fc = 1e30;
				if (!evalProjPolyAtK(dK, 2, fd, tmpSol, tmpInv)) fd = 1e30;
				for (int iter = 0; iter < 10; ++iter)
				{
					if (fc < fd)
					{
						hi = dK;
						dK = cK;
						fd = fc;
						cK = hi - kPhi * (hi - lo);
						if (!evalProjPolyAtK(cK, 2, fc, tmpSol, tmpInv)) fc = 1e30;
					}
					else
					{
						lo = cK;
						cK = dK;
						fc = fd;
						dK = lo + kPhi * (hi - lo);
						if (!evalProjPolyAtK(dK, 2, fd, tmpSol, tmpInv)) fd = 1e30;
					}
				}
				const double kMid = 0.5 * (lo + hi);
				double fInit = 1e30, fMid = 1e30;
				if (!evalProjPolyAtK(kInit, 2, fInit, tmpSol, tmpInv)) fInit = 1e30;
				if (!evalProjPolyAtK(kMid, 2, fMid, tmpSol, tmpInv)) fMid = 1e30;
				kBest = (fMid < fInit) ? kMid : kInit;
			}
			const double c1Refined = c0 * kBest;

			double chi2Lin = 1e30, chi2Bal = 1e30;
			double solLin[6] = {}, invLin[6] = {};
			double solBal[6] = {}, invBal[6] = {};
			const bool okLin = evalProjPolyAtK(kBest, 2, chi2Lin, solLin, invLin);
			const bool okBal = (n >= 4) && evalProjPolyAtK(kBest, 3, chi2Bal, solBal, invBal);
			const double log2N = std::log(static_cast<double>(2 * n));

			const double bicLin = okLin ? (chi2Lin + 5.0 * log2N) : 1e30;
			double bicBal = 1e30;
			if (okBal)
			{
				const double Vx0Bal = solBal[1] / sw.tScale;
				const double Ax0Bal = solBal[2] / (sw.tScale * sw.tScale);
				const double Ay0Bal = solBal[5] / (sw.tScale * sw.tScale);
				const double sigmaAy3D = std::sqrt(invBal[5]);
				const double picW = picture.Empty() ? 1920.0 : static_cast<double>(picture.Width());
				const double picH = picture.Empty() ? 1080.0 : static_cast<double>(picture.Height());
				const double magnusFloor3D = (std::min)(0.0, picH - ((Vx0Bal / c0) * (Vx0Bal / c0)) / (std::max)(2.0 * picW, 1.0));
				if (Ay0Bal / c0 >= magnusFloor3D - 3.0 * (sigmaAy3D / (c0 * sw.tScale * sw.tScale)) &&
					std::hypot(Ax0Bal, Ay0Bal) / c0 <= maxPhysAccelPxSec2)
				{
					bicBal = chi2Bal + 7.0 * log2N;
				}
			}

			if (!okLin && !(bicBal < 1e29))
				return out;

			const bool pickBal = (bicBal < bicLin);
			const double* sol = pickBal ? solBal : solLin;
			const int ord = pickBal ? 3 : 2;
			const double c1Sec = c1Refined / sw.tScale;
			const double r0 = 1.0 / c0;

			auto evalImagePos = [&](double tauSec, double& ox, double& oy)
			{
				const double t = tauSec / sw.tScale;
				const double u = std::fmax(c0 + c1Refined * t, 1e-4);
				double px = sol[0] + sol[1] * t;
				double py = sol[ord] + sol[ord + 1] * t;
				if (pickBal)
				{
					px += 0.5 * sol[2] * t * t;
					py += 0.5 * sol[ord + 2] * t * t;
				}
				ox = picCx + px / u;
				oy = picCy + py / u;
			};

			double p0x = 0.0, p0y = 0.0, p1x = 0.0, p1y = 0.0;
			evalImagePos(0.0, p0x, p0y);
			evalImagePos(pairSeconds, p1x, p1y);

			// Exact analytical first/second image derivatives at tau = 0:
			// x(t) = picCx + P(t)/u(t) => x'(0) = (P'(0) - c1 * P(0)/c0) / c0.
			const double X0 = sol[0], Vx0 = sol[1] / sw.tScale, Ax0 = pickBal ? (sol[2] / (sw.tScale * sw.tScale)) : 0.0;
			const double Y0 = sol[ord], Vy0 = sol[ord + 1] / sw.tScale, Ay0 = pickBal ? (sol[ord + 2] / (sw.tScale * sw.tScale)) : 0.0;
			const double vx0 = (Vx0 - c1Sec * X0 / c0) / c0;
			const double vy0 = (Vy0 - c1Sec * Y0 / c0) / c0;
			const double ax0 = (Ax0 - 2.0 * c1Sec * vx0) / c0;
			const double ay0 = (Ay0 - 2.0 * c1Sec * vy0) / c0;

			const double nextDispX = p1x - p0x;
			const double nextDispY = p1y - p0y;
			if (!CameraModel::IsFiniteBits(vx0) || !CameraModel::IsFiniteBits(vy0) ||
				!CameraModel::IsFiniteBits(nextDispX) || !CameraModel::IsFiniteBits(nextDispY) ||
				std::hypot(vx0, vy0) > maxSpeedPxSec ||
				(std::isfinite(pairSeconds) && pairSeconds > 0.0 && std::hypot(nextDispX, nextDispY) > maxSpeedPxSec * pairSeconds))
			{
				return out;
			}

			out.ok = true;
			out.type = pickBal ? TrajectoryType::Ballistic : TrajectoryType::LinearGlide;
			out.p0x = p0x;
			out.p0y = p0y;
			out.vxSec = vx0;
			out.vySec = vy0;
			out.axSec2 = ax0;
			out.aySec2 = ay0;
			out.nextDispX = nextDispX;
			out.nextDispY = nextDispY;
			out.radiusAtZero = r0;
			out.radiusRatePerSec = -c1Sec * r0 * r0;
			out.chi2 = pickBal ? chi2Bal : chi2Lin;
			out.dofParams = pickBal ? 7 : 5;
			return out;
		}

		// Compute motion-blur tangent alignment factor g_blur and median online shutter estimate tau_s.
		// The 3-frame same-polarity residual of an object displaced by d per frame (relative to the background) keeps only the
		// part of frame t's footprint that neither neighbour covers. While d is below the footprint (d < max(2 r_est, L_est), the
		// residual's minor and major extents), that part is the pair of lenses ACROSS the motion: the blob is elongated
		// perpendicular to its path. Only once the object clears its footprint is the elongation the motion-blur streak along the
		// path. So the streak orientation carries motion information only in that regime (geometry only, no tuned constant).
		inline bool ResidualOrientationInformative(double stepDispPx, double radiusPx, double streakLenPx)
		{
			return stepDispPx >= std::fmax(2.0 * radiusPx, streakLenPx);
		}

		void EvaluateMotionBlurCoupling(
			const WindowSample* samples, int n,
			const TrajectoryClassification& cls,
			double& outGBlur, double& outShutterEst, bool& outBlurStretched)
		{
			outGBlur = 1.0;
			outShutterEst = 0.0;
			outBlurStretched = false;

			double logGSum = 0.0;
			int elongatedCount = 0;
			double shutterVals[kWindowRingCapacity];
			int shutterCount = 0;

			for (int i = 0; i < n; ++i)
			{
				const WindowSample& s = samples[i];
				if (!(s.streakLenPx > s.radiusPx) || !(s.streakLenPx > 1e-3))
					continue;
				outBlurStretched = true;

				double vx = cls.vxSec + cls.axSec2 * s.tauSec;
				double vy = cls.vySec + cls.aySec2 * s.tauSec;
				if (cls.type == TrajectoryType::Impulse && cls.hasImpulse)
				{
					const double dt = s.tauSec - cls.impulseTauSec;
					const bool isLeft = (s.tauSec <= cls.impulseTauSec);
					vx = isLeft ? cls.vMinusX : cls.vPlusX;
					vy = (isLeft ? cls.vMinusY : cls.vPlusY) + cls.aySec2 * dt;
				}
				// Sensor exposure blur forms along total sensor-plane image velocity v_img = v_stab + v_cam (never world velocity alone).
				if (s.hasCamFlow)
				{
					vx += s.camVxSec;
					vy += s.camVySec;
				}

				const double spd = std::sqrt(vx * vx + vy * vy);
				if (!(spd > 1e-3))
					continue;
				// Below one footprint per frame the elongation is the 3-frame residual geometry (across the motion), not blur.
				if (s.dtStepSec > 1e-6 && !ResidualOrientationInformative(spd * s.dtStepSec, s.radiusPx, s.streakLenPx))
					continue;

				const double dot = std::fabs((vx * s.streakDirX + vy * s.streakDirY) / spd);
				const double clampedDot = std::fmin(1.0, dot);
				const double dTheta = std::acos(clampedDot);
				const double snrScale = std::fmax(1.0, s.intSnr / kGrowSigma);
				const double sigmaTheta = s.radiusPx / (s.streakLenPx * snrScale);
				const double excess = std::fmax(0.0, dTheta - sigmaTheta);
				constexpr double kInvAngleScale = 6.0 / kPi; // 1 / (pi / 6)
				const double ratio = excess * kInvAngleScale;
				logGSum += -0.5 * ratio * ratio;
				++elongatedCount;

				if (s.dtStepSec > 1e-6)
				{
					const double rawTau = s.streakLenPx / (spd * s.dtStepSec);
					shutterVals[shutterCount++] = std::fmin(std::fmax(rawTau, 0.0), 1.0);
				}
			}

			if (elongatedCount > 0)
				outGBlur = std::exp(logGSum / static_cast<double>(elongatedCount));
			if (shutterCount > 0)
			{
				std::sort(shutterVals, shutterVals + shutterCount);
				if ((shutterCount & 1) == 1)
					outShutterEst = shutterVals[shutterCount / 2];
				else
					outShutterEst = 0.5 * (shutterVals[shutterCount / 2 - 1] + shutterVals[shutterCount / 2]);
			}
		}

		// Cramer-Rao centroid localization std in source px (spec B.1; M9: derived samplePitchPx / sqrt(12) floor).
		inline double CramerRaoCentroidSigmaPx(const BlobCandidate& b)
		{
			const double r = static_cast<double>(b.radiusPx);
			const double l = static_cast<double>(b.streakLenPx);
			const double lambda2 = (r * r) / 4.0;
			const double lambda1 = lambda2 + (l * l) / 12.0;
			const double sigma = std::sqrt(std::fmax(lambda1 + lambda2, 0.0)) / std::fmax(1.0, static_cast<double>(b.intSnr));
			const double pitch = (b.samplePitchPx > 1.0f && CameraModel::IsFiniteBits(b.samplePitchPx))
				? static_cast<double>(b.samplePitchPx)
				: 1.0;
			return std::fmax(sigma, pitch * kCentroidFloorPx);
		}

		// M9: Camera-epipolar depth-parallax rejection (rejects crowd/hoarding false locks drifting slowly along -v_cam).
		// Under camera flow v_cam = (camDx, camDy) of the dominant pitch plane, static 3D structure at depth Z > Z_pitch
		// drifts in the stabilized plane strictly along -v_cam with zero transverse speed and magnitude < |v_cam|.
		bool IsCameraEpipolarParallax(
			const Config& cfg,
			const FrameObservation& obs,
			const TrajectoryClassification& cls,
			const WindowSample* win,
			int winCount,
			double pairSeconds,
			bool hasStrongNvofBallSupport)
		{
			if (!cfg.enableEpipolarParallaxFilter || !obs.camPrevUsable || !std::isfinite(pairSeconds) || !(pairSeconds > 0.0) || winCount < 3)
				return false;
			// Never reject Ballistic gravity arcs, Impulse bounces, motion-blur stretched balls,
			// non-zero tangential acceleration fits, or physically corroborated balls.
			if (cls.type != TrajectoryType::LinearGlide || cls.blurStretched || hasStrongNvofBallSupport ||
				std::hypot(cls.axSec2, cls.aySec2) > 1e-3)
				return false;

			const double picCx = obs.picture.Empty() ? 0.0 : obs.picture.CentreX();
			const double picCy = obs.picture.Empty() ? 0.0 : obs.picture.CentreY();
			double camDx = 0.0, camDy = 0.0;
			CameraModel::Displacement(obs.camPrevToCur, cls.p0x - picCx, cls.p0y - picCy, &camDx, &camDy);
			const double camMag = std::hypot(camDx, camDy);
			const double panFloor = 2.0 * std::fmax(obs.camSigmaPx, 1.0);
			if (camMag < panFloor)
				return false;

			const double vStabX = cls.vxSec * pairSeconds;
			const double vStabY = cls.vySec * pairSeconds;
			const double vStabMag = std::hypot(vStabX, vStabY);
			if (vStabMag > kEpipolarMaxParallaxSpeedRatio * camMag)
				return false;

			const double cHatX = camDx / camMag;
			const double cHatY = camDy / camMag;
			// Positive vParAnti means drifting along -v_cam (static background/crowd/hoardings behind pitch plane).
			const double vParAnti = -(vStabX * cHatX + vStabY * cHatY);
			if (!(vParAnti > 0.0))
				return false;

			const double vPerp = std::fabs(vStabX * cHatY - vStabY * cHatX);
			double sigmaPosSum = 0.0;
			for (int i = 0; i < winCount; ++i)
				sigmaPosSum += std::sqrt(0.5 * (win[i].covXX + win[i].covYY));
			const double sigmaPosMean = sigmaPosSum / static_cast<double>(winCount);
			const double tSpanFrames = std::fmax(1.0, (win[winCount - 1].tauSec - win[0].tauSec) / pairSeconds);
			const double sigmaVPerp = (kSqrt2 * sigmaPosMean) / tSpanFrames;
			return vPerp <= std::fmax(2.0 * sigmaVPerp, 0.5);
		}
	}

	TrajectoryClassification ClassifyTrajectoryWindow(
		const Config& cfg,
		const WindowSample* samples,
		int count,
		double pairSeconds,
		const CameraModel::Rect& picture)
	{
		TrajectoryClassification out;
		if (!samples || count < 3 || !std::isfinite(pairSeconds) || !(pairSeconds > 0.0))
			return out;
		const int n = std::min(count, kWindowRingCapacity);

		// 1. Mask overlap rejection (> 50% of window inside P8 Overlay or CE-WATER).
		int maskHits = 0;
		double meanRadius = 0.0;
		double meanSigmaCent = 0.0;
		for (int i = 0; i < n; ++i)
		{
			if (samples[i].overlapsMask)
				++maskHits;
			meanRadius += samples[i].radiusPx;
			meanSigmaCent += std::sqrt(0.5 * (samples[i].covXX + samples[i].covYY));
		}
		meanRadius /= static_cast<double>(n);
		meanSigmaCent /= static_cast<double>(n);
		if (maskHits * 2 > n)
		{
			out.type = TrajectoryType::Clutter;
			out.rejectedMaskOverlap = true;
			return out;
		}

		// 2. Oscillatory / periodic motion check: >= 2 consecutive velocity direction reversals.
		int reversals = 0;
		double prevDx = 0.0, prevDy = 0.0;
		bool havePrevStep = false;
		const double stepNoiseFloor = 2.0 * meanSigmaCent;
		for (int i = 1; i < n; ++i)
		{
			const double dx = samples[i].x - samples[i - 1].x;
			const double dy = samples[i].y - samples[i - 1].y;
			const double len = std::sqrt(dx * dx + dy * dy);
			if (len > stepNoiseFloor)
			{
				if (havePrevStep && (prevDx * dx + prevDy * dy) < 0.0)
					++reversals;
				prevDx = dx;
				prevDy = dy;
				havePrevStep = true;
			}
		}
		out.velocityReversals = reversals;
		if (reversals >= 2)
		{
			out.type = TrajectoryType::Clutter;
			out.rejectedOscillatory = true;
			return out;
		}

		// 3. Max excursion floor check (stationary/blinking rejection; handles 180-deg rebounds returning near origin).
		double maxExcursion = 0.0;
		for (int i = 1; i < n; ++i)
		{
			const double dx = samples[i].x - samples[0].x;
			const double dy = samples[i].y - samples[0].y;
			maxExcursion = std::fmax(maxExcursion, std::sqrt(dx * dx + dy * dy));
		}
		const double minNetDisp = std::fmax(3.0 * meanSigmaCent, 2.0 * meanRadius);
		if (maxExcursion < minNetDisp)
		{
			out.type = TrajectoryType::Clutter;
			out.rejectedStationary = true;
			return out;
		}

		SampleWeights sw;
		BuildSampleWeights(samples, n, sw);
		const double log2N = std::log(static_cast<double>(2 * n));
		const double picH = picture.Empty() ? 1080.0 : static_cast<double>(picture.Height());
		const double picW = picture.Empty() ? 1920.0 : static_cast<double>(picture.Width());
		const double maxSpeedPxSec = cfg.maxSpeedWidthFracPerSec * picW;
		// Physical sport acceleration envelope derived from Plan 73's 0.5 s frame-crossing timescale:
		// H_pic = 0.5 * a_max * (0.5 s)^2 => a_max = 8.0 * H_pic px/s^2.
		const double maxPhysAccelPxSec2 = 8.0 * picH;

		// 4. Null Static model (d=2).
		double stP0x = 0.0, stP0y = 0.0, chi2Static = 1e30;
		const bool okStatic = FitStatic(samples, n, sw, stP0x, stP0y, chi2Static);
		const double bicStatic = okStatic ? (chi2Static + 2.0 * log2N) : 1e30;

		// 5. Type 2 — LinearGlide: CV (d=4) + optional tangential drag (d=5, n >= 4).
		double cvP0x = 0.0, cvP0y = 0.0, cvVx = 0.0, cvVy = 0.0, chi2Cv = 1e30;
		const bool okCv = FitLinearCV(samples, n, sw, cvP0x, cvP0y, cvVx, cvVy, chi2Cv);
		double bicGlide = okCv ? (chi2Cv + 4.0 * log2N) : 1e30;
		double glP0x = cvP0x, glP0y = cvP0y, glVx = cvVx, glVy = cvVy, glAx = 0.0, glAy = 0.0, chi2Glide = chi2Cv;
		int dofGlide = 4;

		if (okCv && n >= 4)
		{
			double dP0x = 0.0, dP0y = 0.0, dVx = 0.0, dVy = 0.0, dAx = 0.0, dAy = 0.0, chi2Drag = 1e30;
			if (FitLinearDrag(samples, n, sw, cvVx, cvVy, dP0x, dP0y, dVx, dVy, dAx, dAy, chi2Drag))
			{
				const double aMag = std::sqrt(dAx * dAx + dAy * dAy);
				const double bicDrag = chi2Drag + 5.0 * log2N;
				if (aMag <= maxPhysAccelPxSec2 && bicDrag < bicGlide)
				{
					bicGlide = bicDrag;
					glP0x = dP0x;
					glP0y = dP0y;
					glVx = dVx;
					glVy = dVy;
					glAx = dAx;
					glAy = dAy;
					chi2Glide = chi2Drag;
					dofGlide = 5;
				}
			}
		}
		if (okCv && std::sqrt(glVx * glVx + glVy * glVy) > maxSpeedPxSec)
			bicGlide = 1e30;

		// 6. Type 1 — Ballistic / Parabolic Arc (d=6; strictly requires n >= 4 so remDof = 2N - 6 >= 2).
		// At n == 3, CV (d=4, remDof=2) is the clean default (Owner CV-default ruling; prevents 0-DOF random-walk fits).
		double balP0x = 0.0, balP0y = 0.0, balVx = 0.0, balVy = 0.0, balAx = 0.0, balAy = 0.0, balSigAy = 0.0, chi2Bal = 1e30;
		double bicBal = 1e30;
		bool okBal = false;
		bool unconstrainedBalPasses99 = false;
		if (n >= 4 && FitBallistic(samples, n, sw, balP0x, balP0y, balVx, balVy, balAx, balAy, balSigAy, chi2Bal))
		{
			const double aMag = std::sqrt(balAx * balAx + balAy * balAy);
			const double vMag = std::sqrt(balVx * balVx + balVy * balVy);
			// If a smooth unconstrained parabola already fits within 99% chi^2, it is a smooth curve (never an Impulse kink).
			// If such a smooth parabola has unphysical upward anti-gravity (a_y < -3*sigma), it must be rejected as Clutter.
			if (chi2Bal <= Chi2Critical99(2 * n - 6))
				unconstrainedBalPasses99 = true;
			// Aerodynamic Kutta-Joukowski Magnus backspin lift + downward gravity envelope (y-down):
			// For any regulated spherical sports ball in air, minimum Magnus radius of curvature R_curv = 2*m/(rho*A*C_L,max) >= 2*W_FOV,
			// while downward broadcast gravity contributes >= 1.0 * H_pic px/s^2. Thus net upward acceleration (a_y < 0) can occur
			// ONLY when horizontal kinetic energy overcomes gravity: a_y >= min(0, H_pic - v_x^2 / (2 * W_pic)) - 3 * sigma_{a_y}.
			const double magnusLiftFloorAy = (std::min)(0.0, picH - (balVx * balVx) / (std::max)(2.0 * picW, 1.0));
			const bool gravOk = (balAy >= magnusLiftFloorAy - 3.0 * balSigAy);
			if (gravOk && aMag <= maxPhysAccelPxSec2 && vMag <= maxSpeedPxSec)
			{
				okBal = true;
				bicBal = chi2Bal + 6.0 * log2N;
			}
		}

		// Single-leg 99% chi^2 goodness-of-fit gates (Spec B.3.3: run Impulse split search ONLY when single-leg fails).
		const bool glidePasses99 = okCv && (bicGlide < 1e29) && (2 * n - dofGlide >= 1) && (chi2Glide <= Chi2Critical99(2 * n - dofGlide));

		// 7. Type 3 — Impulse / Bounce / Strike (d=7 piecewise-linear, optional d=8 shared downward gravity).
		ImpulseFitResult bestImp;
		double bicImp = 1e30;
		if (n >= 4 && !glidePasses99 && !unconstrainedBalPasses99)
		{
			for (int splitK = 1; splitK <= n - 3; ++splitK)
			{
				const bool nearObj = samples[splitK].nearLargeObject || samples[splitK + 1].nearLargeObject ||
					samples[splitK].nearObjectContact || samples[splitK + 1].nearObjectContact;
				for (int gMode = 0; gMode < ((n >= 5) ? 2 : 1); ++gMode)
				{
					const bool withGrav = (gMode == 1);
					ImpulseFitResult cand = OptimizeImpulseOnInterval(samples, n, sw, splitK, withGrav);
					if (!cand.ok)
						continue;

					const double dvx = cand.vPlusX - cand.vMinusX;
					const double dvy = cand.vPlusY - cand.vMinusY;
					const double dvMag = std::sqrt(dvx * dvx + dvy * dvy);
					const double vMinusMag = std::sqrt(cand.vMinusX * cand.vMinusX + cand.vMinusY * cand.vMinusY);
					const double vPlusMag = std::sqrt(cand.vPlusX * cand.vPlusX + cand.vPlusY * cand.vPlusY);

					if (vMinusMag > maxSpeedPxSec || vPlusMag > maxSpeedPxSec)
						continue;
					// Impulse velocity discontinuity must be statistically significant (> 3 sigma).
					if (!(dvMag > 3.0 * cand.sigmaDeltaV))
						continue;

					// Physical energy / contact check (spec B.3.3):
					// Passive bounce: ||v+|| <= ||v-|| + 3*sigma_v; active strike: allowed near P8 Label::Object.
					const double sigmaV = std::sqrt(cand.sigmaVMinus * cand.sigmaVMinus + cand.sigmaVPlus * cand.sigmaVPlus);
					const bool passiveBounce = (vPlusMag <= vMinusMag + 3.0 * sigmaV);
					const bool activeStrike = nearObj;
					if (!passiveBounce && !activeStrike)
						continue;

					const double candBic = cand.chi2 + static_cast<double>(cand.dofParams) * log2N;
					if (candBic < bicImp)
					{
						bicImp = candBic;
						bestImp = cand;
					}
				}
			}

			// Wave-2 Zero-Lag Post-Bounce Streak-Ray Intersection (splitK = n - 2, 1 post-bounce point with informative shutter streak):
			// Pre-bounce leg [0..n-2] (>= 3 points, >= 6 coords) determines incoming ray p_-(tau); post-bounce sample n-1 supplies
			// centroid x_{n-1} + shutter tangent e_{n-1} (2*n + 1 >= 9 scalar observations for d = 7 parameters -> remDof >= 2).
			const WindowSample& sPost = samples[n - 1];
			const WindowSample& sPreLast = samples[n - 2];
			const bool prevSplitClampedAtPreLast = bestImp.ok && bestImp.splitIndex == n - 3 &&
				bestImp.tauS >= sPreLast.tauSec - 0.05 * (std::max)(1e-6, sPreLast.tauSec - samples[n - 3].tauSec);
			if ((!(bicImp < 1e29) || prevSplitClampedAtPreLast) && sPost.streakLenPx >= 2.0 * (std::max)(1.0, sPost.radiusPx))
			{
				SampleWeights swPre;
				BuildSampleWeights(samples, n - 1, swPre);
				double preP0x = 0.0, preP0y = 0.0, preVx = 0.0, preVy = 0.0, chi2Pre = 1e30;
				if (FitLinearCV(samples, n - 1, swPre, preP0x, preP0y, preVx, preVy, chi2Pre) &&
					chi2Pre <= Chi2Critical99(2 * (n - 1) - 4))
				{
					auto acceptRayTauS = [&](double tauS) -> bool
					{
						if (!(tauS > sPreLast.tauSec + 1e-5 && tauS < sPost.tauSec - 1e-5))
							return false;
						const double impX = preP0x + preVx * tauS;
						const double impY = preP0y + preVy * tauS;
						const double dtPost = sPost.tauSec - tauS;
						const double vPx = (sPost.x - impX) / dtPost;
						const double vPy = (sPost.y - impY) / dtPost;
						const double vMinMag = std::hypot(preVx, preVy);
						const double vPlsMag = std::hypot(vPx, vPy);
						const double dvMag = std::hypot(vPx - preVx, vPy - preVy);
						const double sigPost = std::sqrt(0.5 * (sPost.covXX + sPost.covYY));
						const double sigV = (kSqrt2 * sigPost) / (std::max)(sPost.tauSec - sPreLast.tauSec, 1e-4);
						const bool nearObj = sPreLast.nearLargeObject || sPost.nearLargeObject ||
							sPreLast.nearObjectContact || sPost.nearObjectContact;
						const bool energyOk = (vPlsMag <= vMinMag + 3.0 * sigV) || nearObj;
						const double candRayBic = chi2Pre + 7.0 * log2N;
						const bool beatsPrevSplit = !(bicImp < 1e29) || (candRayBic < bicImp) ||
							(prevSplitClampedAtPreLast && chi2Pre <= bestImp.chi2 + 1.0);
						if (beatsPrevSplit && energyOk && vMinMag <= maxSpeedPxSec && vPlsMag <= maxSpeedPxSec && dvMag > 3.0 * sigV)
						{
							bestImp.ok = true;
							bestImp.tauS = tauS;
							bestImp.psX = impX;
							bestImp.psY = impY;
							bestImp.vMinusX = preVx;
							bestImp.vMinusY = preVy;
							bestImp.vPlusX = vPx;
							bestImp.vPlusY = vPy;
							bestImp.sharedAy = 0.0; bestImp.splitIndex = n - 2;
							bestImp.chi2 = chi2Pre;
							bestImp.dofParams = 7;
							bicImp = candRayBic;
							return true;
						}
						return false;
					};

					// Solve ray intersection in consistent sensor space (shutter-duty & polarity invariant):
					// physical exposure streak (ex, ey) aligns with total sensor velocity (v_stab,+ + v_cam).
					const double ex = sPost.streakDirX;
					const double ey = sPost.streakDirY;
					const double camVx = (sPost.hasCamFlow && std::isfinite(sPost.camVxSec)) ? sPost.camVxSec : 0.0;
					const double camVy = (sPost.hasCamFlow && std::isfinite(sPost.camVySec)) ? sPost.camVySec : 0.0;
					const double preVxImg = preVx + camVx;
					const double preVyImg = preVy + camVy;
					const double cross = preVxImg * ey - preVyImg * ex;
					if (std::fabs(cross) > 1e-3 * (std::max)(std::hypot(preVxImg, preVyImg), 1.0))
					{
						const double rx = (sPost.x - preP0x) + camVx * sPost.tauSec;
						const double ry = (sPost.y - preP0y) + camVy * sPost.tauSec;
						const double tauS = (rx * ey - ry * ex) / cross;
						(void)acceptRayTauS(tauS);
					}
					else if (std::fabs(camVx) > 1e-3 || std::fabs(camVy) > 1e-3)
					{
						// Degenerate follow-pan antiparallel sensor bounce (preV_sensor || e_sensor):
						// deblur camera exposure shift using median pre-bounce shutter duty and intersect in world space.
						double preShutters[kWindowRingCapacity] = {};
						int preShutterCnt = 0;
						for (int si = 0; si < n - 1; ++si)
						{
							const WindowSample& sp = samples[si];
							if (!(sp.streakLenPx > 0.0) || !(sp.dtStepSec > 1e-6))
								continue;
							const double svx = preVx + ((sp.hasCamFlow && std::isfinite(sp.camVxSec)) ? sp.camVxSec : 0.0);
							const double svy = preVy + ((sp.hasCamFlow && std::isfinite(sp.camVySec)) ? sp.camVySec : 0.0);
							const double sStep = std::hypot(svx, svy) * sp.dtStepSec;
							if (sStep > 1e-3)
								preShutters[preShutterCnt++] = std::fmin(1.0, std::fmax(0.05, sp.streakLenPx / sStep));
						}
						double shutterPre = 0.5;
						if (preShutterCnt > 0)
						{
							std::sort(preShutters, preShutters + preShutterCnt);
							shutterPre = (preShutterCnt & 1)
								? preShutters[preShutterCnt / 2]
								: (0.5 * (preShutters[preShutterCnt / 2 - 1] + preShutters[preShutterCnt / 2]));
						}
						const double dtPostFrame = (sPost.dtStepSec > 1e-6)
							? sPost.dtStepSec : (std::max)(1e-4, sPost.tauSec - sPreLast.tauSec);
						const double camBlurX = camVx * shutterPre * dtPostFrame;
						const double camBlurY = camVy * shutterPre * dtPostFrame;
						double bestCrossAbs = -1.0;
						for (int sgn = 0; sgn < 2; ++sgn)
						{
							const double dirSign = (sgn == 0) ? 1.0 : -1.0;
							const double wx = dirSign * sPost.streakLenPx * ex - camBlurX;
							const double wy = dirSign * sPost.streakLenPx * ey - camBlurY;
							const double wNorm = std::hypot(wx, wy);
							if (!(wNorm > 1e-6))
								continue;
							const double wEx = wx / wNorm;
							const double wEy = wy / wNorm;
							const double wCross = preVx * wEy - preVy * wEx;
							if (std::fabs(wCross) <= 1e-3 * (std::max)(std::hypot(preVx, preVy), 1.0))
								continue;
							const double rx = sPost.x - preP0x;
							const double ry = sPost.y - preP0y;
							const double tauS = (rx * wEy - ry * wEx) / wCross;
							const double impX = preP0x + preVx * tauS;
							const double impY = preP0y + preVy * tauS;
							if (((sPost.x - impX) * wx + (sPost.y - impY) * wy) <= 0.0)
								continue;
							if (std::fabs(wCross) > bestCrossAbs && acceptRayTauS(tauS))
								bestCrossAbs = std::fabs(wCross);
						}
					}
				}
			}
		}

		// 8. 2.5D Perspective Depth check (spec C.4.3).
		PerspectiveFitResult persp;
		double bicPersp = 1e30;
		if (cfg.enablePerspectiveDepth && n >= 4)
		{
			persp = FitPerspectiveDepth(samples, n, sw, pairSeconds, picture, maxSpeedPxSec, maxPhysAccelPxSec2);
			if (persp.ok)
			{
				const int pDof = 2 * n - persp.dofParams;
				if (pDof >= 1 && persp.chi2 <= Chi2Critical99(pDof))
					bicPersp = persp.chi2 + static_cast<double>(persp.dofParams) * log2N;
			}
		}

		// 9. BIC Model Selection + Explicit Null Static & Chi-Squared Coherence Gates.
		struct ModelCandidate
		{
			TrajectoryType type;
			double bic;
			double chi2;
			int dofParams;
			bool isPersp;
		};
		ModelCandidate cands[4] = {
			{ TrajectoryType::LinearGlide, bicGlide, chi2Glide, dofGlide, false },
			{ TrajectoryType::Ballistic, bicBal, chi2Bal, 6, false },
			{ TrajectoryType::Impulse, bicImp, bestImp.chi2, bestImp.dofParams, false },
			{ persp.type, bicPersp, persp.chi2, persp.dofParams, true }
		};

		int bestIdx = -1;
		double bestBic = 1e30;
		double runnerUpBic = 1e30;
		for (int i = 0; i < 4; ++i)
		{
			if (!(cands[i].bic < 1e29))
				continue;
			// Goodness-of-fit check: chi^2 <= chi^2_crit(2N - d, 0.99).
			const int remDof = 2 * n - cands[i].dofParams;
			if (remDof >= 1 && cands[i].chi2 > Chi2Critical99(remDof))
				continue;
			if (cands[i].bic < bestBic)
			{
				runnerUpBic = bestBic;
				bestBic = cands[i].bic;
				bestIdx = i;
			}
			else if (cands[i].bic < runnerUpBic)
			{
				runnerUpBic = cands[i].bic;
			}
		}

		// Incoherent / random walk rejection if no model passes the 99% chi^2 gate.
		if (bestIdx < 0)
		{
			out.type = TrajectoryType::Clutter;
			out.rejectedIncoherent = true;
			return out;
		}

		// Null Stationary BIC rejection (spec B.3.4).
		if (bicStatic <= bestBic)
		{
			out.type = TrajectoryType::Clutter;
			out.rejectedStationary = true;
			return out;
		}

		out.bic = bestBic;
		out.bicMargin = (runnerUpBic < 1e29) ? (runnerUpBic - bestBic) : (bicStatic - bestBic);
		out.chi2 = cands[bestIdx].chi2;
		out.modelDof = cands[bestIdx].dofParams;

		if (bestIdx == 0)
		{
			out.type = TrajectoryType::LinearGlide;
			out.p0x = glP0x;
			out.p0y = glP0y;
			out.vxSec = glVx;
			out.vySec = glVy;
			out.axSec2 = glAx;
			out.aySec2 = glAy;
			out.nextDispX = glVx * pairSeconds + 0.5 * glAx * pairSeconds * pairSeconds;
			out.nextDispY = glVy * pairSeconds + 0.5 * glAy * pairSeconds * pairSeconds;
		}
		else if (bestIdx == 1)
		{
			out.type = TrajectoryType::Ballistic;
			out.p0x = balP0x;
			out.p0y = balP0y;
			out.vxSec = balVx;
			out.vySec = balVy;
			out.axSec2 = balAx;
			out.aySec2 = balAy;
			out.nextDispX = balVx * pairSeconds + 0.5 * balAx * pairSeconds * pairSeconds;
			out.nextDispY = balVy * pairSeconds + 0.5 * balAy * pairSeconds * pairSeconds;
		}
		else if (bestIdx == 2)
		{
			out.type = TrajectoryType::Impulse;
			out.hasImpulse = true;
			out.impulseTauSec = bestImp.tauS;
			out.impulseX = bestImp.psX;
			out.impulseY = bestImp.psY;
			out.vMinusX = bestImp.vMinusX;
			out.vMinusY = bestImp.vMinusY;
			out.vPlusX = bestImp.vPlusX;
			out.vPlusY = bestImp.vPlusY;
			out.axSec2 = 0.0;
			out.aySec2 = bestImp.sharedAy;

			double p0x = 0.0, p0y = 0.0, v0x = 0.0, v0y = 0.0;
			double p1x = 0.0, p1y = 0.0, v1x = 0.0, v1y = 0.0;
			EvalImpulseAt(bestImp, 0.0, p0x, p0y, v0x, v0y);
			EvalImpulseAt(bestImp, pairSeconds, p1x, p1y, v1x, v1y);
			out.p0x = p0x;
			out.p0y = p0y;
			out.vxSec = v0x;
			out.vySec = v0y;
			out.nextDispX = p1x - p0x;
			out.nextDispY = p1y - p0y;
		}
		else
		{
			out.type = persp.type;
			out.usedPerspectiveDepth = true;
			out.p0x = persp.p0x;
			out.p0y = persp.p0y;
			out.vxSec = persp.vxSec;
			out.vySec = persp.vySec;
			out.axSec2 = persp.axSec2;
			out.aySec2 = persp.aySec2;
			out.nextDispX = persp.nextDispX;
			out.nextDispY = persp.nextDispY;
			out.radiusAtZero = persp.radiusAtZero;
			out.radiusRatePerSec = persp.radiusRatePerSec;
		}

		EvaluateMotionBlurCoupling(samples, n, out, out.blurAlignFactor, out.shutterEst, out.blurStretched);
		return out;
	}

	// Exact O(N^3) Hungarian algorithm (Kuhn-Munkres shortest-augmenting-path potentials, zero heap allocs).
	void SolveHungarian32(
		int nRows,
		int nCols,
		const double cost[kMaxTracksHardCap][kMaxBlobs],
		double forbiddenCost,
		int outRowToCol[kMaxTracksHardCap])
	{
		for (int r = 0; r < kMaxTracksHardCap; ++r)
			outRowToCol[r] = -1;
		if (nRows <= 0 || nCols <= 0)
			return;
		const int rows = std::min(nRows, static_cast<int>(kMaxTracksHardCap));   // VPV-FALLBACK none: array bounds of the fixed cost matrix
		const int cols = std::min(nCols, static_cast<int>(kMaxBlobs));   // VPV-FALLBACK none: array bounds of the fixed cost matrix
		// Pad to square dimension N = max(rows, cols) with dummy edges of cost = forbiddenCost.
		const int dim = std::max(rows, cols);
		constexpr int kMaxDim = 33; // 1-indexed [1..32]

		double u[kMaxDim] = {};
		double v[kMaxDim] = {};
		int p[kMaxDim] = {};
		int way[kMaxDim] = {};
		double minv[kMaxDim] = {};
		bool used[kMaxDim] = {};

		for (int i = 1; i <= dim; ++i)
		{
			p[0] = i;
			int j0 = 0;
			for (int j = 0; j <= dim; ++j)
			{
				minv[j] = 1e30;
				used[j] = false;
			}
			do
			{
				used[j0] = true;
				const int i0 = p[j0];
				double delta = 1e30;
				int j1 = 0;
				for (int j = 1; j <= dim; ++j)
				{
					if (used[j])
						continue;
					const double cval = (i0 <= rows && j <= cols) ? cost[i0 - 1][j - 1] : forbiddenCost;
					const double cur = cval - u[i0] - v[j];
					if (cur < minv[j])
					{
						minv[j] = cur;
						way[j] = j0;
					}
					if (minv[j] < delta)
					{
						delta = minv[j];
						j1 = j;
					}
				}
				for (int j = 0; j <= dim; ++j)
				{
					if (used[j])
					{
						u[p[j]] += delta;
						v[j] -= delta;
					}
					else
					{
						minv[j] -= delta;
					}
				}
				j0 = j1;
			} while (p[j0] != 0);

			do
			{
				const int j1 = way[j0];
				p[j0] = p[j1];
				j0 = j1;
			} while (j0 != 0);
		}

		for (int j = 1; j <= cols; ++j)
		{
			const int r = p[j] - 1;
			if (r >= 0 && r < rows && cost[r][j - 1] < forbiddenCost)
				outRowToCol[r] = j - 1;
		}
	}

	// =========================================================================
	// TrajectoryTracker
	// =========================================================================
	TrajectoryTracker::TrajectoryTracker()
	{
		ResetSession();
	}

	void TrajectoryTracker::ResetScene()
	{
		ringCount_ = 0;
		latestFrameIndex_ = 0;
		hasLatestFrame_ = false;
		for (int i = 0; i < kWindowRingCapacity; ++i)
			ring_[i] = FrameObservation{};
		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
			tracks_[i] = TrackRecord{};
		std::memset(hotspotHeat_, 0, sizeof(hotspotHeat_));
		lastHotspotPicture_ = CameraModel::Rect{};
		lastHotspotSuppressed_ = 0;
		lastBirthsRefused_ = 0;
		lastTemplateRejected_ = 0;
		lastPeriodicLatticeRejected_ = 0;
		lastBounceAssociations_ = 0;
		lastSprtOccludedCoasts_ = 0;
		debugRejectCount_ = 0;
	}

	void TrajectoryTracker::ResetSession()
	{
		ResetScene();
		sessionPrior_.Reset();
		nextTrackId_ = 1;
		stormSuppressed_ = 0;
	}

	int TrajectoryTracker::FindRingSlot(uint64_t frameIndex) const
	{
		for (int i = 0; i < ringCount_; ++i)
		{
			if (ring_[i].valid && ring_[i].frameIndex == frameIndex)
				return i;
		}
		return -1;
	}

	bool TrajectoryTracker::ComposeHomographyBetween(
		uint64_t fromFrame, uint64_t toFrame,
		CameraModel::Params& outH, double& outAccumCamVarPx2) const
	{
		outH = IdentityHomography();
		outAccumCamVarPx2 = 0.0;
		if (fromFrame == toFrame)
			return true;

		if (fromFrame < toFrame)
		{
			for (uint64_t f = fromFrame + 1; f <= toFrame; ++f)
			{
				const int slot = FindRingSlot(f);
				if (slot < 0 || !ring_[slot].camPrevUsable)
					return false;
				bool ok = false;
				outH = ComposeHomography(ring_[slot].camPrevToCur, outH, &ok);
				if (!ok)
					return false;
				outAccumCamVarPx2 += ring_[slot].camSigmaPx * ring_[slot].camSigmaPx;
			}
			return true;
		}

		// fromFrame > toFrame: compose forward from toFrame -> fromFrame, then invert.
		CameraModel::Params fwd = IdentityHomography();
		for (uint64_t f = toFrame + 1; f <= fromFrame; ++f)
		{
			const int slot = FindRingSlot(f);
			if (slot < 0 || !ring_[slot].camPrevUsable)
				return false;
			bool ok = false;
			fwd = ComposeHomography(ring_[slot].camPrevToCur, fwd, &ok);
			if (!ok)
				return false;
			outAccumCamVarPx2 += ring_[slot].camSigmaPx * ring_[slot].camSigmaPx;
		}
		bool invOk = false;
		outH = InvertHomography(fwd, &invOk);
		return invOk;
	}

	void TrajectoryTracker::DecayHotspots(double dtSec, double decaySec)
	{
		if (!(dtSec > 0.0) || !(decaySec > 0.0))
			return;
		const float factor = static_cast<float>(std::exp(-dtSec / decaySec));
		for (int i = 0; i < kHotspotGridCells; ++i)
			hotspotHeat_[i] *= factor;
	}

	void TrajectoryTracker::AddHotspotHeat(float x, float y, const CameraModel::Rect& picture, float amount)
	{
		if (picture.Empty() || !(amount > 0.0f) || !std::isfinite(x) || !std::isfinite(y))
			return;
		const float picLeft = static_cast<float>(picture.left);
		const float picRight = static_cast<float>(picture.right);
		const float picTop = static_cast<float>(picture.top);
		const float picBottom = static_cast<float>(picture.bottom);
		if (x < picLeft || x >= picRight || y < picTop || y >= picBottom)
			return;
		const float fx = (x - picLeft) / static_cast<float>(picture.Width());
		const float fy = (y - picTop) / static_cast<float>(picture.Height());
		const float fgx = std::fmin(std::fmax(std::floor(fx * static_cast<float>(kHotspotGridW)), 0.0f), static_cast<float>(kHotspotGridW - 1));
		const float fgy = std::fmin(std::fmax(std::floor(fy * static_cast<float>(kHotspotGridH)), 0.0f), static_cast<float>(kHotspotGridH - 1));
		const int gx = static_cast<int>(fgx);
		const int gy = static_cast<int>(fgy);
		hotspotHeat_[gy * kHotspotGridW + gx] = std::fmin(hotspotHeat_[gy * kHotspotGridW + gx] + amount, kHotspotMaxHeat);
	}

	float TrajectoryTracker::HotspotHeatAt(float x, float y, const CameraModel::Rect& picture) const
	{
		if (picture.Empty() || !std::isfinite(x) || !std::isfinite(y))
			return 0.0f;
		const float picLeft = static_cast<float>(picture.left);
		const float picRight = static_cast<float>(picture.right);
		const float picTop = static_cast<float>(picture.top);
		const float picBottom = static_cast<float>(picture.bottom);
		if (x < picLeft || x >= picRight || y < picTop || y >= picBottom)
			return 0.0f;
		const float fx = (x - picLeft) / static_cast<float>(picture.Width());
		const float fy = (y - picTop) / static_cast<float>(picture.Height());
		const float fgx = std::fmin(std::fmax(std::floor(fx * static_cast<float>(kHotspotGridW)), 0.0f), static_cast<float>(kHotspotGridW - 1));
		const float fgy = std::fmin(std::fmax(std::floor(fy * static_cast<float>(kHotspotGridH)), 0.0f), static_cast<float>(kHotspotGridH - 1));
		const int gx = static_cast<int>(fgx);
		const int gy = static_cast<int>(fgy);
		return hotspotHeat_[gy * kHotspotGridW + gx];
	}

	bool TrajectoryTracker::IsHotspotSuppressed(float x, float y, const CameraModel::Rect& picture) const
	{
		return HotspotHeatAt(x, y, picture) >= kHotspotSuppressThreshold;
	}

	void TrajectoryTracker::UpdateSessionPrior(const TrackRecord& trk)
	{
		constexpr double kAlpha = 0.1; // Exponential smoothing rate (10 confirmed updates time constant)
		if (sessionPrior_.updates == 0)
		{
			sessionPrior_.polarityScore = static_cast<double>(trk.polarity);
			sessionPrior_.meanRadiusPx = trk.emaRadiusPx;
			sessionPrior_.minRadiusPx = trk.emaRadiusPx;
			sessionPrior_.maxRadiusPx = trk.emaRadiusPx;
			if (trk.hasChroma)
			{
				sessionPrior_.meanCb = trk.emaCb;
				sessionPrior_.meanCr = trk.emaCr;
				sessionPrior_.hasChroma = true;
			}
		}
		else
		{
			sessionPrior_.polarityScore = (1.0 - kAlpha) * sessionPrior_.polarityScore + kAlpha * static_cast<double>(trk.polarity);
			sessionPrior_.meanRadiusPx = (1.0 - kAlpha) * sessionPrior_.meanRadiusPx + kAlpha * trk.emaRadiusPx;
			sessionPrior_.minRadiusPx = std::fmin(sessionPrior_.minRadiusPx, trk.emaRadiusPx);
			sessionPrior_.maxRadiusPx = std::fmax(sessionPrior_.maxRadiusPx, trk.emaRadiusPx);
			if (trk.hasChroma)
			{
				if (!sessionPrior_.hasChroma)
				{
					sessionPrior_.meanCb = trk.emaCb;
					sessionPrior_.meanCr = trk.emaCr;
					sessionPrior_.hasChroma = true;
				}
				else
				{
					sessionPrior_.meanCb = (1.0 - kAlpha) * sessionPrior_.meanCb + kAlpha * trk.emaCb;
					sessionPrior_.meanCr = (1.0 - kAlpha) * sessionPrior_.meanCr + kAlpha * trk.emaCr;
				}
			}
		}
		++sessionPrior_.updates;
	}

	double TrajectoryTracker::SessionPriorBonus(const Config& cfg, const BlobCandidate& b) const
	{
		if (!cfg.enableSessionPrior || sessionPrior_.updates < 3)
			return 0.0;
		double score = 0.0;
		if (b.polarity != 0 && std::fabs(sessionPrior_.polarityScore) > 0.5)
		{
			if ((b.polarity > 0 && sessionPrior_.polarityScore > 0.0) ||
				(b.polarity < 0 && sessionPrior_.polarityScore < 0.0))
				score += 0.25;
		}
		if (b.radiusPx >= 0.5f * static_cast<float>(sessionPrior_.minRadiusPx) &&
			b.radiusPx <= 2.0f * static_cast<float>(sessionPrior_.maxRadiusPx))
		{
			score += 0.25;
		}
		return score; // Bounded <= 0.5 chi^2 units: soft tie-breaker only, never hard-blocks any object.
	}

	bool TrajectoryTracker::HasActiveOrCoastingTracks() const
	{
		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
		{
			if (tracks_[i].active)
				return true;
		}
		return false;
	}

	bool TrajectoryTracker::HasConfirmedOrCoastingTracks() const
	{
		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
		{
			if (tracks_[i].active && tracks_[i].confirmed)
				return true;
		}
		return false;
	}

	bool TrajectoryTracker::HasPromisingTentativeTrack() const
	{
		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
		{
			const TrackRecord& t = tracks_[i];
			if (!t.active || t.confirmed || t.historyCount < 2 || t.historyCount > 3 || t.coastFrames != 0u)
				continue;
			const TrackPoint& cur = t.history[t.historyCount - 1];
			const TrackPoint& prev = t.history[t.historyCount - 2];
			const BlobCandidate& cb = cur.blob;
			const BlobCandidate& pb = prev.blob;
			if (cb.overlapsOverlay || cb.overlapsWater || pb.overlapsOverlay || pb.overlapsWater)
				continue;
			if ((cb.nearLargeObject && !cb.recoveredFromP8Split) || (pb.nearLargeObject && !pb.recoveredFromP8Split))
				continue;
			// Streak blobs must be motion blur along the track's own per-frame displacement. d is camera-relative: prev is mapped
			// into cur's frame by the composed prev->cur homography about each frame's picture centre (as the tracker's own step).
			// No usable camera chain means the camera-relative motion is unknown, so a streak is not a ball here (compact unchanged).
			double stepX = 0.0, stepY = 0.0;
			bool haveStep = false;
			const bool needStep = cb.circularity < static_cast<float>(kLargeBallMinCircularity) ||
				pb.circularity < static_cast<float>(kLargeBallMinCircularity);
			CameraModel::Params hPrevToCur;
			double camVar = 0.0;
			if (needStep && ComposeHomographyBetween(prev.frameIndex, cur.frameIndex, hPrevToCur, camVar))
			{
				const int pSlot = FindRingSlot(prev.frameIndex);
				const int cSlot = FindRingSlot(cur.frameIndex);
				const double pCx = (pSlot >= 0 && !ring_[pSlot].picture.Empty()) ? ring_[pSlot].picture.CentreX() : 0.0;
				const double pCy = (pSlot >= 0 && !ring_[pSlot].picture.Empty()) ? ring_[pSlot].picture.CentreY() : 0.0;
				const double cCx = (cSlot >= 0 && !ring_[cSlot].picture.Empty()) ? ring_[cSlot].picture.CentreX() : 0.0;
				const double cCy = (cSlot >= 0 && !ring_[cSlot].picture.Empty()) ? ring_[cSlot].picture.CentreY() : 0.0;
				double mx = 0.0, my = 0.0;
				if (ApplyHomographyGuarded(hPrevToCur, pb.cx - pCx, pb.cy - pCy, mx, my))
				{
					stepX = (cb.cx - cCx) - mx;
					stepY = (cb.cy - cCy) - my;
					haveStep = true;
				}
			}
			if (needStep && !haveStep)
				continue;
			const double rawStepX = static_cast<double>(cb.cx) - static_cast<double>(pb.cx);
			const double rawStepY = static_cast<double>(cb.cy) - static_cast<double>(pb.cy);
			const bool worldMoved = !needStep || (std::hypot(stepX, stepY) >= (std::max)(1.0, static_cast<double>(cb.radiusPx)));
			if (!worldMoved ||
				!(IsBallLike(cb, stepX, stepY) || IsBallLike(cb, rawStepX, rawStepY)) ||
				!(IsBallLike(pb, stepX, stepY) || IsBallLike(pb, rawStepX, rawStepY)))
				continue;
			const bool strongSnr = (EffectiveMotionBlurSnr(cb) >= static_cast<float>(kIsolatedWakeSigma) &&
				EffectiveMotionBlurSnr(pb) >= static_cast<float>(kIsolatedWakeSigma));
			const bool corroborated = cur.nvofSupported || cur.templateVerified || t.templateVerified;
			if (strongSnr || corroborated)
				return true;
		}
		return false;
	}

	bool TrajectoryTracker::IsPointHotspotSuppressed(float x, float y, const CameraModel::Rect& picture) const
	{
		return IsHotspotSuppressed(x, y, picture);
	}

	uint32_t TrajectoryTracker::CollectPredictedHints(
		const CameraModel::Params& camPrevToCur,
		bool camPrevUsable,
		double dtSec,
		const CameraModel::Rect& picture,
		PredictedTileHint* outHints,
		uint32_t cap,
		uint32_t lagSteps) const
	{
		if (!outHints || cap == 0u)
			return 0u;
		const double picCx = picture.Empty() ? 0.0 : picture.CentreX();
		const double picCy = picture.Empty() ? 0.0 : picture.CentreY();
		const double stepDt = (dtSec > 0.0) ? dtSec : 0.0;
		const uint32_t effLag = (lagSteps > 0u) ? lagSteps : 1u;
		const int latestSlot = hasLatestFrame_ ? FindRingSlot(latestFrameIndex_) : -1;

		uint32_t count = 0u;
		// Pass 0: confirmed / coasting tracks FIRST (priority 0: never evicted by clutter).
		// Pass 1: unconfirmed 2-point tracks second (priority 1).
		for (int pass = 0; pass < 2 && count < cap; ++pass)
		{
			for (uint32_t i = 0; i < kMaxTracksHardCap && count < cap; ++i)
			{
				const TrackRecord& trk = tracks_[i];
				if (!trk.active || trk.historyCount <= 0)
					continue;
				if (pass == 0 && !trk.confirmed)
					continue;
				if (pass == 1 && (trk.confirmed || trk.historyCount < 2))
					continue;

				const TrackPoint& lastPt = trk.history[trk.historyCount - 1];
				double px = static_cast<double>(lastPt.blob.cx);
				double py = static_cast<double>(lastPt.blob.cy);
				// Derived scale-invariant tile padding from sample pitch, 4x4 cell halo, and 64x64 active tile span (Rule 1).
				const double pitch = std::fmax(1.0, static_cast<double>(lastPt.blob.samplePitchPx));
				const double cellHaloSrc = static_cast<double>(kCellSizeHalfPx) * pitch;
				const double tileSpanSrc = static_cast<double>(kActiveTileSamples) * pitch;
				double pad = 2.0 * trk.emaRadiusPx + 2.0 * cellHaloSrc;

				auto projectAnchorToGpu = [&](uint64_t anchorFrame, double anchorX, double anchorY, double& outX, double& outY, double& outCamVar)
				{
					outCamVar = 0.0;
					const int aSlot = FindRingSlot(anchorFrame);
					const double aCx = (aSlot >= 0 && !ring_[aSlot].picture.Empty()) ? ring_[aSlot].picture.CentreX() : picCx;
					const double aCy = (aSlot >= 0 && !ring_[aSlot].picture.Empty()) ? ring_[aSlot].picture.CentreY() : picCy;
					CameraModel::Params hAnchorToLatest = IdentityHomography();
					bool hasChain = true;
					if (hasLatestFrame_ && anchorFrame < latestFrameIndex_)
						hasChain = ComposeHomographyBetween(anchorFrame, latestFrameIndex_, hAnchorToLatest, outCamVar);
					CameraModel::Params hTotal = hasChain ? hAnchorToLatest : IdentityHomography();
					bool useTotal = hasChain && (hasLatestFrame_ && anchorFrame < latestFrameIndex_);
					if (camPrevUsable)
					{
						if (useTotal)
						{
							bool compOk = false;
							const CameraModel::Params composed = ComposeHomography(camPrevToCur, hAnchorToLatest, &compOk);
							hTotal = compOk ? composed : camPrevToCur;
						}
						else
						{
							hTotal = camPrevToCur;
						}
						useTotal = true;
					}
					if (useTotal)
					{
						double mx = 0.0, my = 0.0;
						if (ApplyHomographyGuarded(hTotal, anchorX - aCx, anchorY - aCy, mx, my))
						{
							outX = mx + picCx;
							outY = my + picCy;
							return;
						}
					}
					outX = anchorX;
					outY = anchorY;
				};

				if (trk.confirmed && trk.hasFittedState && stepDt > 0.0)
				{
					const double dtToLatest = (latestSlot >= 0 && ring_[latestSlot].timestampSec >= trk.fittedTimestampSec)
						? (ring_[latestSlot].timestampSec - trk.fittedTimestampSec)
						: (static_cast<double>((hasLatestFrame_ && latestFrameIndex_ > trk.fittedFrameIndex) ? (latestFrameIndex_ - trk.fittedFrameIndex) : trk.coastFrames) * stepDt);
					const double totalDt = dtToLatest + static_cast<double>(effLag) * stepDt;
					const double sx = trk.fittedX + trk.fittedVxSec * totalDt + 0.5 * trk.fittedAxSec2 * totalDt * totalDt;
					const double sy = trk.fittedY + trk.fittedVySec * totalDt + 0.5 * trk.fittedAySec2 * totalDt * totalDt;
					double camVarFit = 0.0;
					projectAnchorToGpu(trk.fittedFrameIndex, sx, sy, px, py, camVarFit);
					const double dt2 = totalDt * totalDt;
					const double posSig = std::sqrt(std::fmax(
						trk.fittedPosVarPx2 + camVarFit + trk.fittedVelVarPx2PerSec2 * dt2 + 0.25 * trk.fittedAccVarPx2PerSec4 * dt2 * dt2, 1.0));
					pad = std::fmax(pad, 3.0 * posSig + trk.emaRadiusPx + cellHaloSrc);
				}
				else if (trk.historyCount >= 2 && stepDt > 0.0)
				{
					const TrackPoint& prevPt = trk.history[trk.historyCount - 2];
					const double dtPrev = lastPt.timestampSec - prevPt.timestampSec;
					if (dtPrev > 0.0)
					{
						const double dtToLatest = (latestSlot >= 0 && ring_[latestSlot].timestampSec >= lastPt.timestampSec)
							? (ring_[latestSlot].timestampSec - lastPt.timestampSec)
							: (static_cast<double>((hasLatestFrame_ && latestFrameIndex_ > lastPt.frameIndex) ? (latestFrameIndex_ - lastPt.frameIndex) : trk.coastFrames) * stepDt);
						const double totalDt = dtToLatest + static_cast<double>(effLag) * stepDt;
						double basePrevX = static_cast<double>(prevPt.blob.cx);
						double basePrevY = static_cast<double>(prevPt.blob.cy);
						CameraModel::Params hPrevToLast;
						double camVarTmp = 0.0;
						if (ComposeHomographyBetween(prevPt.frameIndex, lastPt.frameIndex, hPrevToLast, camVarTmp))
						{
							const int pSlot = FindRingSlot(prevPt.frameIndex);
							const int lSlot = FindRingSlot(lastPt.frameIndex);
							const double pCx = (pSlot >= 0 && !ring_[pSlot].picture.Empty()) ? ring_[pSlot].picture.CentreX() : picCx;
							const double pCy = (pSlot >= 0 && !ring_[pSlot].picture.Empty()) ? ring_[pSlot].picture.CentreY() : picCy;
							const double lCx = (lSlot >= 0 && !ring_[lSlot].picture.Empty()) ? ring_[lSlot].picture.CentreX() : picCx;
							const double lCy = (lSlot >= 0 && !ring_[lSlot].picture.Empty()) ? ring_[lSlot].picture.CentreY() : picCy;
							double pmx = 0.0, pmy = 0.0;
							if (ApplyHomographyGuarded(hPrevToLast, basePrevX - pCx, basePrevY - pCy, pmx, pmy))
							{
								basePrevX = pmx + lCx;
								basePrevY = pmy + lCy;
							}
						}
						const double vxStab = (static_cast<double>(lastPt.blob.cx) - basePrevX) / dtPrev;
						const double vyStab = (static_cast<double>(lastPt.blob.cy) - basePrevY) / dtPrev;
						const double sx = static_cast<double>(lastPt.blob.cx) + vxStab * totalDt;
						const double sy = static_cast<double>(lastPt.blob.cy) + vyStab * totalDt;
						double camVarLast = 0.0;
						projectAnchorToGpu(lastPt.frameIndex, sx, sy, px, py, camVarLast);
					}
				}
				else
				{
					double camVarLast = 0.0;
					projectAnchorToGpu(lastPt.frameIndex, px, py, px, py, camVarLast);
				}

				PredictedTileHint& h = outHints[count++];
				h.cx = static_cast<float>(px);
				h.cy = static_cast<float>(py);
				h.padPx = static_cast<float>(std::fmin(pad, tileSpanSrc));
				h.priority = (pass == 0) ? 0u : 1u;
				// Adaptive chroma inside active tiles: always enable on chroma/iso-luma or low-luma-SNR tracks,
				// and default ON for compact active tiles (microsecond cost at 64x64).
				h.wantChroma = true;
			}
		}
		return count;
	}

	namespace
	{
		bool IsPointOccludedByP8(const FrameObservation& obs, double sx, double sy)
		{
			if ((!obs.blockLabels && !obs.blockExcluded) ||
				obs.guardGridW <= 0 || obs.guardGridH <= 0 || !(obs.guardBlockSrcPx > 0.0) ||
				!CameraModel::IsFiniteBits(sx) || !CameraModel::IsFiniteBits(sy))
				return false;
			if (!obs.picture.Empty())
			{
				if (!(sx >= static_cast<double>(obs.picture.left) && sx < static_cast<double>(obs.picture.right) &&
					sy >= static_cast<double>(obs.picture.top) && sy < static_cast<double>(obs.picture.bottom)))
					return false;
			}
			const double fgx = std::fmin(std::fmax(std::floor(sx / obs.guardBlockSrcPx), 0.0), static_cast<double>(obs.guardGridW - 1));
			const double fgy = std::fmin(std::fmax(std::floor(sy / obs.guardBlockSrcPx), 0.0), static_cast<double>(obs.guardGridH - 1));
			const int gbx = static_cast<int>(fgx);
			const int gby = static_cast<int>(fgy);
			const size_t gidx = static_cast<size_t>(gby) * static_cast<size_t>(obs.guardGridW) + static_cast<size_t>(gbx);
			if (obs.blockExcluded && obs.blockExcluded[gidx] != 0)
				return true;
			if (obs.blockLabels && obs.blockLabels[gidx] == static_cast<uint8_t>(CameraModel::Label::Object))
				return true;
			return false;
		}

		// Wave-2 thin static mesh / goalpost / court-net partial-occlusion detector:
		// Thin stadium structures (tennis nets, goalposts, hockey glass stanchions) stay Label::Camera in 16x16 P8 blocks
		// yet exhibit sharp local contrast edges |grad Y| >= 0.08 full-scale that attenuate or slice a passing ball's 3-frame residual.
		bool IsPointOnHighContrastStaticStructure(const FrameObservation& obs, const Config& cfg, double sx, double sy)
		{
			if (obs.assocLumaW < 3 || obs.assocLumaH < 3 || !(obs.assocLumaScale > 0.0f) ||
				!CameraModel::IsFiniteBits(sx) || !CameraModel::IsFiniteBits(sy))
				return false;
			const bool hasF = (obs.assocLumaCur != nullptr);
			const bool hasU = (!hasF && obs.assocLumaCurU16 != nullptr);
			if (!hasF && !hasU)
				return false;
			const double fhx = std::floor(sx / static_cast<double>(obs.assocLumaScale));
			const double fhy = std::floor(sy / static_cast<double>(obs.assocLumaScale));
			if (!(fhx >= 1.0 && fhx < static_cast<double>(obs.assocLumaW - 1) &&
				fhy >= 1.0 && fhy < static_cast<double>(obs.assocLumaH - 1)))
				return false;
			const int hx = static_cast<int>(fhx);
			const int hy = static_cast<int>(fhy);
			const double fullScale = (cfg.lumaFullScale > 0.0) ? cfg.lumaFullScale : 1.0;
			auto rd = [&](int x, int y) -> double {
				const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(obs.assocLumaW) + static_cast<size_t>(x);
				return hasF ? (static_cast<double>(obs.assocLumaCur[idx]) / fullScale)
					: (static_cast<double>(obs.assocLumaCurU16[idx]) * (1.0 / 65535.0));
			};
			const double gx = 0.5 * (rd(hx + 1, hy) - rd(hx - 1, hy));
			const double gy = 0.5 * (rd(hx, hy + 1) - rd(hx, hy - 1));
			// Elementary 1/8 full-scale local contrast gradient threshold across 2 working samples (net cord / goalpost / bright line).
			return std::hypot(gx, gy) >= 0.125;
		}

		// M7-3: Overdetermined (DOF >= 1) 2-frame high-SNR streak-aligned airborne birth promotion.
		// Two positions supply 4 measurements for 4 CV parameters (0 DOF); requiring measurable motion-blur
		// elongation (streakLenPx > radiusPx) aligned within 30 deg (|u.e| >= sqrt(3)/2) plus causal shutter
		// physics (streakLenPx <= 1.25*d + 2.0) supplies >= 1 independent geometric degree of freedom while
		// rejecting unstreaked 2-frame clutter, near-player limbs, and stationary flicker.
		bool TryFastTwoFrameStreakBirth(
			const Config& cfg,
			const WindowSample& s0,
			const WindowSample& s1,
			const BlobCandidate& b0,
			const BlobCandidate& b1,
			bool pairTemplateVerified,
			double camSigmaPx,
			double pairSeconds,
			const CameraModel::Rect& picture,
			TrajectoryClassification& outCls,
			bool& outCorroboratedSharpBall)
		{
			outCorroboratedSharpBall = false;
			if (!cfg.enableFastTwoFrameBirth)
				return false;
			const double dt = s1.tauSec - s0.tauSec;
			if (!(dt > 0.0))
				return false;
			// Strict airspace isolation: never promote a 2-frame birth near a P8 player, overlay, or water.
			if (s0.overlapsMask || s1.overlapsMask || s0.nearLargeObject || s1.nearLargeObject)
				return false;
			// Polarity must agree when both luma polarities are non-zero.
			if (b0.polarity != 0 && b1.polarity != 0 && b0.polarity != b1.polarity)
				return false;

			const double dx = s1.x - s0.x;
			const double dy = s1.y - s0.y;
			const double dist = std::hypot(dx, dy);
			const double r0 = std::fmax(1.0, s0.radiusPx);
			const double r1 = std::fmax(1.0, s1.radiusPx);
			const double rRef = std::fmax(2.0, 0.5 * (r0 + r1));
			const double picW = picture.Empty() ? 1920.0 : static_cast<double>(picture.Width());
			const double maxJump = cfg.maxSpeedWidthFracPerSec * picW * dt;
			// Must move >= 2 full object diameters (d >= 4*r, matching L_est >= 2*r at tau_s <= 0.5)
			// and stay within physical speed ceiling.
			if (!(dist >= 4.0 * rRef) || dist > maxJump)
				return false;

			// Geometric radius invariance (2x perspective bound + 1.0 source px half-res Nyquist slack).
			const double rMin = std::fmin(r0, r1);
			const double rMax = std::fmax(r0, r1);
			if (rMax > 2.0 * rMin + 1.0)
				return false;

			// Log-flux conservation (<= 4 sigma, matching association gate).
			double f0 = 0.0, f1 = 0.0;
			if (b0.polarity != 0 && b1.polarity != 0)
			{
				f0 = std::fabs(static_cast<double>(b0.flux));
				f1 = std::fabs(static_cast<double>(b1.flux));
			}
			else if (b0.hasChroma && b1.hasChroma)
			{
				f0 = static_cast<double>(b0.chromaFlux);
				f1 = static_cast<double>(b1.chromaFlux);
			}
			if (f0 > 1e-6 && f1 > 1e-6)
			{
				const double lnDiff = std::log(f1) - std::log(f0);
				const double minSnrB = std::fmin(s0.intSnr, s1.intSnr);
				const double invSnr2 = 1.0 / std::fmax(1.0, minSnrB * minSnrB);
				const double minArea = std::fmin(std::fmax(1.0, static_cast<double>(b0.areaHalfPx)),
					std::fmax(1.0, static_cast<double>(b1.areaHalfPx)));
				const double varLnFlux = 2.0 * invSnr2 + 2.0 / minArea;
				if ((lnDiff * lnDiff) / std::fmax(varLnFlux, 0.04) > 16.0)
					return false;
			}

			// High-SNR Bonferroni threshold: >= max(1.5 * seedSigma, sqrt(seedSigma^2 + 2 * ln(1 + d / rRef))).
			const double minSnr = std::fmin(s0.intSnr, s1.intSnr);
			const double bonfSnr = std::sqrt(cfg.seedSigma * cfg.seedSigma + 2.0 * std::log(1.0 + dist / rRef));
			const double reqSnr = std::fmax(1.5 * cfg.seedSigma, bonfSnr);
			if (minSnr < reqSnr)
				return false;

			// Path A: Full-diameter comet-streak overdetermination gate (DOF >= 4):
			// Require BOTH blobs to translate by >= 1 full object diameter during a single shutter exposure
			// (streakLenPx >= 2*r), BOTH principal axes aligned within 30 deg (|u.e| >= sqrt(3)/2) of (p1 - p0),
			// causal shutter bound (streakLenPx <= 1.25*d + 2.0), and consistent shutter speed across the pair
			// (max(L0, L1) <= 2.0 * min(L0, L1)) so waving hands and random-walk confetti cannot mimic fast serves.
			constexpr double kCos30 = 0.8660254037844386;
			double minAlign = 1.0;
			bool streakPathOk = true;
			const WindowSample* pairSamples[2] = { &s0, &s1 };
			for (int i = 0; i < 2; ++i)
			{
				const WindowSample& s = *pairSamples[i];
				const double minDiam = 2.0 * std::fmax(1.0, s.radiusPx);
				if (!(s.streakLenPx >= minDiam))
				{
					streakPathOk = false;
					break;
				}
				const double expDx = s.hasCamFlow ? (dx + s.camVxSec * dt) : dx;
				const double expDy = s.hasCamFlow ? (dy + s.camVySec * dt) : dy;
				const double expDist = (std::max)(1e-6, std::hypot(expDx, expDy));
				const double ux = expDx / expDist;
				const double uy = expDy / expDist;
				const double align = std::fabs(ux * s.streakDirX + uy * s.streakDirY);
				if (align < kCos30)
				{
					streakPathOk = false;
					break;
				}
				if (s.streakLenPx > 1.25 * expDist + 2.0)
				{
					streakPathOk = false;
					break;
				}
				minAlign = std::fmin(minAlign, align);
			}
			const double minStreak = std::fmin(s0.streakLenPx, s1.streakLenPx);
			const double maxStreak = std::fmax(s0.streakLenPx, s1.streakLenPx);
			if (streakPathOk && maxStreak > 2.0 * minStreak)
				streakPathOk = false;

			// Path B (Det-M1): Sharp high-shutter fast ball (L = 0) strictly corroborated by BOTH
			// independent Stage B.5 masked template correlation >= 0.5 AND P7 NVOF velocity agreement on BOTH blobs!
			bool sharpBallCorroborated = false;
			if (!streakPathOk)
			{
				const bool bothCompact =
					(b0.circularity >= static_cast<float>(kLargeBallMinCircularity)) &&
					(b1.circularity >= static_cast<float>(kLargeBallMinCircularity));
				if (pairTemplateVerified && bothCompact)
				{
					const double rawStepX = static_cast<double>(b1.cx) - static_cast<double>(b0.cx);
					const double rawStepY = static_cast<double>(b1.cy) - static_cast<double>(b0.cy);
					const double stepSpd = std::hypot(rawStepX, rawStepY);
					const double nvofFloor = std::fmax(3.0 * std::fmax(camSigmaPx, 1.0), 1.0);
					const double agreeTol = std::fmax(nvofFloor, 0.5 * stepSpd);
					auto nvofAgrees = [&](const BlobCandidate& b) -> bool
					{
						if (!b.hasNvofVector || static_cast<double>(b.nvofResSpeedPx) < nvofFloor)
							return false;
						const double err = std::hypot(
							rawStepX - static_cast<double>(b.nvofDispX),
							rawStepY - static_cast<double>(b.nvofDispY));
						return err <= agreeTol;
					};
					sharpBallCorroborated = nvofAgrees(b0) && nvofAgrees(b1);
				}
				if (!sharpBallCorroborated)
					return false;
			}

			const double vxSec = dx / dt;
			const double vySec = dy / dt;
			// Evaluate p0 at tau = 0 (target frame t): s1.tauSec == 0 in causal mode, s0.tauSec == 0 with look-ahead.
			const double p0x = s0.x - vxSec * s0.tauSec;
			const double p0y = s0.y - vySec * s0.tauSec;

			outCls = TrajectoryClassification{};
			outCls.type = TrajectoryType::LinearGlide;
			outCls.p0x = p0x;
			outCls.p0y = p0y;
			outCls.vxSec = vxSec;
			outCls.vySec = vySec;
			outCls.axSec2 = 0.0;
			outCls.aySec2 = 0.0;
			outCls.nextDispX = vxSec * pairSeconds;
			outCls.nextDispY = vySec * pairSeconds;
			outCls.chi2 = 0.0;
			outCls.bic = 0.0;
			outCls.bicMargin = 0.0;
			outCls.modelDof = 4;
			outCls.blurAlignFactor = streakPathOk ? minAlign : 1.0;
			outCls.shutterEst = streakPathOk ? std::fmin(1.0, std::fmax(0.0, maxStreak / dist)) : 0.0;
			outCls.blurStretched = streakPathOk;
			outCorroboratedSharpBall = sharpBallCorroborated;
			return true;
		}
	}

	void TrajectoryTracker::PushFrame(const Config& cfg, const FrameObservation& obs)
	{
		if (!obs.valid)
			return;
		if (hasLatestFrame_ && obs.frameIndex <= latestFrameIndex_)
		{
			// Out-of-order or reset stream.
			ResetScene();
		}

		if (!obs.picture.Empty())
		{
			if (!lastHotspotPicture_.Empty() && !(obs.picture == lastHotspotPicture_))
				std::memset(hotspotHeat_, 0, sizeof(hotspotHeat_));
			lastHotspotPicture_ = obs.picture;
		}

		if (cfg.enableHotspotAutoMask && obs.dtFromPrevSec > 0.0)
			DecayHotspots(obs.dtFromPrevSec, cfg.hotspotDecaySec);

		// Insert into ordered fixed-capacity ring (evicting oldest when full).
		int slot = 0;
		if (!std::isfinite(obs.timestampSec) || !std::isfinite(obs.dtFromPrevSec) || obs.dtFromPrevSec < 0.0)
			return;
		if (ringCount_ < kWindowRingCapacity)
		{
			slot = ringCount_++;
		}
		else
		{
			for (int i = 0; i < kWindowRingCapacity - 1; ++i)
				ring_[i] = ring_[i + 1];
			slot = kWindowRingCapacity - 1;
		}
		ring_[slot] = obs;
		latestFrameIndex_ = obs.frameIndex;
		hasLatestFrame_ = true;

		// M7-2: Camera-only bridge frame (e.g. 1-frame clutterOverflow with valid camera):
		// preserve homography chaining across the gap and coast active tracks cleanly without spawning blobs.
		if (obs.cameraBridgeOnly)
		{
			lastHotspotSuppressed_ = 0;
			lastBirthsRefused_ = 0;
			lastTemplateRejected_ = 0;
			lastPeriodicLatticeRejected_ = 0;
			lastBounceAssociations_ = 0;
			lastSprtOccludedCoasts_ = 0;
			debugRejectCount_ = 0;
			ring_[slot].blobCount = 0;
			ring_[slot].blockLabels = nullptr;
			ring_[slot].blockExcluded = nullptr;
			ring_[slot].assocLumaPrev = nullptr;
			ring_[slot].assocLumaCur = nullptr;
			ring_[slot].assocLumaPrevU16 = nullptr;
			ring_[slot].assocLumaCurU16 = nullptr;
			if (ringCount_ > 1 && std::isfinite(obs.dtFromPrevSec) && obs.dtFromPrevSec > 0.0)
			{
				for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
				{
					TrackRecord& trk = tracks_[i];
					if (!trk.active)
						continue;
					++trk.coastFrames;
					trk.coastElapsedSec += obs.dtFromPrevSec;
					if (trk.occludedByP8)
						++trk.occludedCoastFrames;
				}
				PruneExpiredTracks(cfg);
			}
			return;
		}

		// Repeat frame (dt == 0): do not advance kinematic prediction or add duplicate zero-dt samples.
		if (ringCount_ > 1 && (!std::isfinite(obs.dtFromPrevSec) || !(obs.dtFromPrevSec > 0.0) || !std::isfinite(obs.timestampSec)))
		{
			lastHotspotSuppressed_ = 0;
			lastBirthsRefused_ = 0;
			lastTemplateRejected_ = 0;
			lastPeriodicLatticeRejected_ = 0;
			lastBounceAssociations_ = 0;
			lastSprtOccludedCoasts_ = 0;
			debugRejectCount_ = 0;
			ring_[slot].blockLabels = nullptr;
			ring_[slot].blockExcluded = nullptr;
			ring_[slot].assocLumaPrev = nullptr;
			ring_[slot].assocLumaCur = nullptr;
			ring_[slot].assocLumaPrevU16 = nullptr;
			ring_[slot].assocLumaCurU16 = nullptr;
			return;
		}

		AssociateLatestFrame(cfg, slot);
		AttemptImpulseStitching(cfg, slot);
		PruneExpiredTracks(cfg);
		// Clear non-owning P8 guard-grid and working-luma pointers once synchronous PushFrame work finishes.
		ring_[slot].blockLabels = nullptr;
		ring_[slot].blockExcluded = nullptr;
		ring_[slot].assocLumaPrev = nullptr;
		ring_[slot].assocLumaCur = nullptr;
		ring_[slot].assocLumaPrevU16 = nullptr;
		ring_[slot].assocLumaCurU16 = nullptr;
	}

	void TrajectoryTracker::UpdateTrackFittedStateFromClassification(
		const WindowSample* win, int winCount, const TrajectoryClassification& cls,
		uint64_t frameIdx, double timestampSec, double dtStep, TrackRecord& trk)
	{
		if (!win || winCount <= 0)
			return;

		int selIdx[kWindowRingCapacity];
		int selCount = 0;
		const bool postImpulseOnly = (cls.type == TrajectoryType::Impulse && cls.hasImpulse && cls.impulseTauSec < 0.0);
		if (postImpulseOnly)
		{
			for (int w = 0; w < winCount && selCount < kWindowRingCapacity; ++w)
			{
				if (win[w].tauSec > cls.impulseTauSec)
					selIdx[selCount++] = w;
			}
		}
		if (selCount == 0)
		{
			for (int w = 0; w < winCount && selCount < kWindowRingCapacity; ++w)
				selIdx[selCount++] = w;
		}

		const bool hasAccelFit = (std::fabs(cls.axSec2) > 1e-6 || std::fabs(cls.aySec2) > 1e-6);
		trk.hasFittedState = true;
		trk.fittedFrameIndex = frameIdx;
		trk.fittedTimestampSec = timestampSec;
		trk.fittedX = cls.p0x;
		trk.fittedY = cls.p0y;
		trk.fittedVxSec = cls.vxSec;
		trk.fittedVySec = cls.vySec;
		trk.fittedAxSec2 = cls.axSec2;
		trk.fittedAySec2 = cls.aySec2;

		if (postImpulseOnly && selCount == 1)
		{
			const WindowSample& s0 = win[selIdx[0]];
			const double meanVar = 0.5 * (s0.covXX + s0.covYY);
			const double dtPost = std::fmax(-cls.impulseTauSec, 0.5 * std::fmax(dtStep, 1e-4));
			const double tauMean = -0.5 * dtPost;
			const double sumTau2 = 0.5 * dtPost * dtPost;
			trk.fittedPosVarPx2 = meanVar;
			trk.fittedVelVarPx2PerSec2 = meanVar / std::fmax(sumTau2, 1e-12);
			trk.fittedAccVarPx2PerSec4 = 0.0;
			trk.fittedSpanSec = dtPost;
			trk.fittedTauMeanSec = tauMean;
			trk.fittedQMeanSec2 = 0.0;
			trk.fittedBetaQSec = 0.0;
			return;
		}

		double meanVar = 0.0;
		double tauMean = 0.0;
		for (int si = 0; si < selCount; ++si)
		{
			const WindowSample& s = win[selIdx[si]];
			meanVar += 0.5 * (s.covXX + s.covYY);
			tauMean += s.tauSec;
		}
		meanVar /= static_cast<double>(selCount);
		tauMean /= static_cast<double>(selCount);
		double sumTau2 = 0.0;
		double qMean = 0.0;
		for (int si = 0; si < selCount; ++si)
		{
			const WindowSample& s = win[selIdx[si]];
			const double d = s.tauSec - tauMean;
			sumTau2 += d * d;
			qMean += 0.5 * s.tauSec * s.tauSec;
		}
		qMean /= static_cast<double>(selCount);
		double covTauQ = 0.0;
		for (int si = 0; si < selCount; ++si)
		{
			const WindowSample& s = win[selIdx[si]];
			const double d = s.tauSec - tauMean;
			const double q = 0.5 * s.tauSec * s.tauSec - qMean;
			covTauQ += d * q;
		}
		const double betaQ = (sumTau2 > 1e-12) ? (covTauQ / sumTau2) : 0.0;
		double sumQPerp2 = 0.0;
		for (int si = 0; si < selCount; ++si)
		{
			const WindowSample& s = win[selIdx[si]];
			const double d = s.tauSec - tauMean;
			const double qPerp = (0.5 * s.tauSec * s.tauSec - qMean) - betaQ * d;
			sumQPerp2 += qPerp * qPerp;
		}
		trk.fittedPosVarPx2 = meanVar / static_cast<double>(selCount);
		trk.fittedVelVarPx2PerSec2 = meanVar / std::fmax(sumTau2, dtStep * dtStep);
		trk.fittedAccVarPx2PerSec4 = (hasAccelFit && sumQPerp2 > 1e-12)
			? (meanVar / sumQPerp2)
			: 0.0;
		trk.fittedSpanSec = std::fmax(0.0, win[selIdx[selCount - 1]].tauSec - win[selIdx[0]].tauSec);
		trk.fittedTauMeanSec = tauMean;
		trk.fittedQMeanSec2 = qMean;
		trk.fittedBetaQSec = betaQ;
	}

	void TrajectoryTracker::ConfirmTrackIncrementally(const Config& cfg, int latestSlot, TrackRecord& trk)
	{
		if (!trk.active || trk.historyCount < 3)
			return;
		const FrameObservation& curObs = ring_[latestSlot];
		const double curCx = curObs.picture.Empty() ? 0.0 : curObs.picture.CentreX();
		const double curCy = curObs.picture.Empty() ? 0.0 : curObs.picture.CentreY();

		WindowSample win[kWindowRingCapacity];
		int winCount = 0;
		for (int h = 0; h < trk.historyCount && winCount < kWindowRingCapacity; ++h)
		{
			const TrackPoint& pt = trk.history[h];
			CameraModel::Params hToCur;
			double camVar = 0.0;
			if (!ComposeHomographyBetween(pt.frameIndex, curObs.frameIndex, hToCur, camVar))
				continue;
			const int rSlot = FindRingSlot(pt.frameIndex);
			const double pCx = (rSlot >= 0 && !ring_[rSlot].picture.Empty()) ? ring_[rSlot].picture.CentreX() : curCx;
			const double pCy = (rSlot >= 0 && !ring_[rSlot].picture.Empty()) ? ring_[rSlot].picture.CentreY() : curCy;
			const double relX = static_cast<double>(pt.blob.cx) - pCx;
			const double relY = static_cast<double>(pt.blob.cy) - pCy;
			double mx = 0.0, my = 0.0;
			if (!ApplyHomographyGuarded(hToCur, relX, relY, mx, my))
				continue;
			double jac[4];
			HomographyJacobian(hToCur, relX, relY, jac);
			const double sig = CramerRaoCentroidSigmaPx(pt.blob);
			const double c2 = sig * sig;

			WindowSample& ws = win[winCount++];
			ws.tauSec = pt.timestampSec - curObs.timestampSec;
			ws.dtStepSec = pt.dtFromPrevSec;
			ws.x = mx + curCx;
			ws.y = my + curCy;
			ws.covXX = c2 + camVar * (jac[0] * jac[0] + jac[1] * jac[1]);
			ws.covXY = camVar * (jac[0] * jac[2] + jac[1] * jac[3]);
			ws.covYY = c2 + camVar * (jac[2] * jac[2] + jac[3] * jac[3]);
			if (pt.lensCorroborated && pt.lensVarPx2 > 0.0 && (trk.confirmed || pt.nvofSupported))
			{
				const double lax = jac[0] * pt.lensAxisX + jac[1] * pt.lensAxisY;
				const double lay = jac[2] * pt.lensAxisX + jac[3] * pt.lensAxisY;
				ws.covXX += pt.lensVarPx2 * lax * lax;
				ws.covXY += pt.lensVarPx2 * lax * lay;
				ws.covYY += pt.lensVarPx2 * lay * lay;
			}
			const double ex0 = std::cos(static_cast<double>(pt.blob.streakAngleRad));
			const double ey0 = std::sin(static_cast<double>(pt.blob.streakAngleRad));
			double ex = jac[0] * ex0 + jac[1] * ey0;
			double ey = jac[2] * ex0 + jac[3] * ey0;
			const double eNorm = std::hypot(ex, ey);
			if (eNorm > 1e-6) { ex /= eNorm; ey /= eNorm; } else { ex = 1.0; ey = 0.0; }
			ws.radiusPx = static_cast<double>(pt.blob.radiusPx);
			ws.streakLenPx = static_cast<double>(pt.blob.streakLenPx);
			ws.streakDirX = ex;
			ws.streakDirY = ey;
			ws.intSnr = static_cast<double>(pt.blob.intSnr);
			ws.overlapsMask = pt.blob.overlapsOverlay || pt.blob.overlapsWater;
			ws.nearLargeObject = pt.blob.nearLargeObject;
			ws.nearObjectContact = pt.blob.nearObjectContact;
			if (rSlot >= 0 && ring_[rSlot].camPrevUsable && pt.dtFromPrevSec > 1e-6)
			{
				bool invOk = false;
				const CameraModel::Params camInv = InvertHomography(ring_[rSlot].camPrevToCur, &invOk);
				if (invOk)
				{
					double prevRelX = 0.0, prevRelY = 0.0;
					if (ApplyHomographyGuarded(camInv, relX, relY, prevRelX, prevRelY))
					{
						const double cVx = -(prevRelX - relX) / pt.dtFromPrevSec;
						const double cVy = -(prevRelY - relY) / pt.dtFromPrevSec;
						ws.camVxSec = jac[0] * cVx + jac[1] * cVy;
						ws.camVySec = jac[2] * cVx + jac[3] * cVy;
						ws.hasCamFlow = CameraModel::IsFiniteBits(ws.camVxSec) && CameraModel::IsFiniteBits(ws.camVySec);
					}
				}
			}
		}
		if (winCount < 3)
			return;
		// M4: the measured pair duration only; unknown -> no confirmation this frame (never an assumed rate).
		if (!(curObs.dtFromPrevSec > 0.0))
			return;
		const double dtStep = curObs.dtFromPrevSec;
		const TrajectoryClassification cls = ClassifyTrajectoryWindow(cfg, win, winCount, dtStep, curObs.picture);
		int nvofBallHits = 0;
		bool hasBallCorroboration = trk.polarityFlipSurvived;
		for (int h = 0; h < trk.historyCount; ++h)
		{
			if (trk.history[h].nvofSupported)
				++nvofBallHits;
			if (trk.history[h].blob.recoveredFromP8Split || trk.history[h].blob.largeNearBallGated)
				hasBallCorroboration = true;
		}
		if (nvofBallHits >= 1)
			hasBallCorroboration = true;
		const bool strongNvofBall = (nvofBallHits * 2 >= winCount && nvofBallHits >= 2);
		const double sprtA = WaldSprtConfirmBound();
		const double sprtB = WaldSprtRejectBound();
		const bool isParallax = (cls.type != TrajectoryType::Clutter && cls.type != TrajectoryType::Unknown) &&
			IsCameraEpipolarParallax(cfg, curObs, cls, win, winCount, dtStep, strongNvofBall || hasBallCorroboration);
		if (cls.type != TrajectoryType::Clutter && cls.type != TrajectoryType::Unknown && !isParallax)
		{
			const int remDof = (std::max)(1, 2 * winCount - cls.modelDof);
			const double chi2Crit = Chi2Critical99(remDof);
			const double llrTraj = 0.5 * (chi2Crit - (std::min)(chi2Crit, (std::max)(0.0, cls.chi2)));
			trk.sprtLlr = (std::min)(sprtA, trk.sprtLlr + llrTraj);
			if (!trk.confirmed && !(trk.sprtLlr >= sprtA))
				return;
			trk.confirmed = true;
			if (trk.sprtLlr >= sprtA)
				trk.sprtConfirmedOnce = true;
			trk.lastType = cls.type;
			// M7-2 / FO-09: Cache WLS fitted kinematic state for accurate multi-frame occlusion coasting.
			// Preserve an existing clean open-air fitted state if the latest detection is grazing a P8 player
			// border (nearLargeObject), EXCEPT on a fresh post-impulse strike/bounce where pre-strike v_- is stale.
			const bool latestNearLargeObj = (trk.historyCount > 0 && trk.history[trk.historyCount - 1].blob.nearLargeObject);
			const bool freshPostImpulse = (cls.type == TrajectoryType::Impulse && cls.hasImpulse && cls.impulseTauSec < 0.0);
			if (!trk.hasFittedState || !latestNearLargeObj || freshPostImpulse)
			{
				UpdateTrackFittedStateFromClassification(
					win, winCount, cls, curObs.frameIndex, curObs.timestampSec, dtStep, trk);
			}
		}
		else if (!trk.confirmed)
		{
			if (!isParallax && winCount >= 4)
				trk.sprtLlr = (std::max)(sprtB, trk.sprtLlr + std::log(kSprtOpenAirMissProb));
			if (winCount > kWindowBackMax)
				trk = TrackRecord{};
		}
	}

	void TrajectoryTracker::PruneExpiredTracks(const Config& cfg)
	{
		const CameraModel::Rect latestPic = (ringCount_ > 0) ? ring_[ringCount_ - 1].picture : CameraModel::Rect{};
		const double latestDt = (ringCount_ > 0) ? ring_[ringCount_ - 1].dtFromPrevSec : 0.0;
		const double sprtB = WaldSprtRejectBound();
		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
		{
			TrackRecord& trk = tracks_[i];
			if (!trk.active)
				continue;
			const bool sprtTerminated = (trk.sprtLlr <= sprtB) &&
				(trk.confirmed || trk.coastFrames == 0 || trk.coastFrames > 2);
			if (trk.coastFrames == 0 && !sprtTerminated)
				continue;
			// Unconfirmed 1-point seeds expire immediately on miss; unconfirmed 2-point seeds survive
			// 2 frames so AttemptImpulseStitching can bridge a bounce across frames (k, k+1);
			// confirmed tracks coast up to cfg.coastMaxSec (default 200 ms), and P8-occluded tracks cap at
			// kOcclusionCoastSec (M4: 4 f at 60p, 2 f at 30p, from the measured dt; ring-capped) so a caught ball retires promptly.
			// Unknown dt -> cap 0 -> an occluded track expires (never an assumed rate).
			const uint32_t occlusionCap = FramesForSeconds(kOcclusionCoastSec, latestDt, 1u, static_cast<uint32_t>(kWindowBackMax));
			const bool expire = (!trk.confirmed && trk.historyCount < 2) ||
				(!trk.confirmed && trk.coastFrames > 2) ||
				(trk.occludedByP8 && trk.occludedCoastFrames > occlusionCap) ||
				sprtTerminated ||
				(trk.coastElapsedSec > cfg.coastMaxSec);
			if (expire)
			{
				// Repeatedly aborted unconfirmed clutter births in the same spatial cell (e.g. flashing/oscillating
				// LED ad boards) heat the 64x36 clutter-hotspot auto-mask without ever touching confirmed balls.
				if (cfg.enableHotspotAutoMask && !trk.confirmed && trk.historyCount > 0 && !latestPic.Empty())
				{
					AddHotspotHeat(trk.history[0].blob.cx, trk.history[0].blob.cy, latestPic, 0.5f);
				}
				trk = TrackRecord{};
			}
		}
	}

	void TrajectoryTracker::AssociateLatestFrame(const Config& cfg, int latestSlot)
	{
		debugRejectCount_ = 0;
		lastBirthsRefused_ = 0;
		lastTemplateRejected_ = 0;
		lastBounceAssociations_ = 0;
		lastSprtOccludedCoasts_ = 0;
		const FrameObservation& curObs = ring_[latestSlot];
		const uint32_t blobCount = std::min(curObs.blobCount, kMaxBlobs);   // VPV-FALLBACK none: array bound (Stage A already counts droppedBlobs)
		const double picW = curObs.picture.Empty() ? 1920.0 : static_cast<double>(curObs.picture.Width());
		const double picH = curObs.picture.Empty() ? 1080.0 : static_cast<double>(curObs.picture.Height());
		const double maxSpeedPxSec = cfg.maxSpeedWidthFracPerSec * picW;
		const double maneuverSigmaA = kManeuverAccelHeightFracPerSec2 * picH;
		const double curCx = curObs.picture.Empty() ? 0.0 : curObs.picture.CentreX();
		const double curCy = curObs.picture.Empty() ? 0.0 : curObs.picture.CentreY();

		// Gather active track indices.
		int activeTrackSlots[kMaxTracksHardCap];
		int activeCount = 0;
		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
		{
			if (tracks_[i].active)
				activeTrackSlots[activeCount++] = static_cast<int>(i);
		}

		double cost[kMaxTracksHardCap][kMaxBlobs];
		double kinCost[kMaxTracksHardCap][kMaxBlobs];
		double appCost[kMaxTracksHardCap][kMaxBlobs] = {};
		bool pairPolarityFlip[kMaxTracksHardCap][kMaxBlobs] = {};
		bool pairTemplateVerified[kMaxTracksHardCap][kMaxBlobs] = {};
		bool pairNvofSupported[kMaxTracksHardCap][kMaxBlobs] = {};
		bool pairLensCorroborated[kMaxTracksHardCap][kMaxBlobs] = {};
		bool pairUsedLensTolerance[kMaxTracksHardCap][kMaxBlobs] = {};
		bool pairUsedBounceGate[kMaxTracksHardCap][kMaxBlobs] = {};
		double pairLensVar[kMaxTracksHardCap][kMaxBlobs] = {};
		double pairLensAxisX[kMaxTracksHardCap][kMaxBlobs] = {};
		double pairLensAxisY[kMaxTracksHardCap][kMaxBlobs] = {};
		double predX[kMaxTracksHardCap] = {};
		double predY[kMaxTracksHardCap] = {};
		double predStd[kMaxTracksHardCap] = {};
		bool predValid[kMaxTracksHardCap] = {};
		bool predIsSinglePoint[kMaxTracksHardCap] = {};

		for (int m = 0; m < kMaxTracksHardCap; ++m)
		{
			for (int k = 0; k < static_cast<int>(kMaxBlobs); ++k)
			{
				cost[m][k] = kForbiddenCost;
				kinCost[m][k] = kForbiddenCost;
			}
		}

		// Build predicted position & innovation covariance S for every active track in current frame coords.
		for (int m = 0; m < activeCount; ++m)
		{
			const TrackRecord& trk = tracks_[activeTrackSlots[m]];
			if (trk.historyCount <= 0)
				continue;

			const TrackPoint& lastPt = trk.history[trk.historyCount - 1];
			const double dtSinceLast = curObs.timestampSec - lastPt.timestampSec;
			if (!(dtSinceLast > 0.0))
				continue;

			CameraModel::Params hLastToCur;
			double camVarLast = 0.0;
			if (!ComposeHomographyBetween(lastPt.frameIndex, curObs.frameIndex, hLastToCur, camVarLast))
				continue;

			const int lastRingSlot = FindRingSlot(lastPt.frameIndex);
			const double lastPicCx = (lastRingSlot >= 0 && !ring_[lastRingSlot].picture.Empty()) ? ring_[lastRingSlot].picture.CentreX() : curCx;
			const double lastPicCy = (lastRingSlot >= 0 && !ring_[lastRingSlot].picture.Empty()) ? ring_[lastRingSlot].picture.CentreY() : curCy;

			double lMappedX = 0.0, lMappedY = 0.0;
			const bool lastMapFinite = ApplyHomographyGuarded(
				hLastToCur, lastPt.blob.cx - lastPicCx, lastPt.blob.cy - lastPicCy, lMappedX, lMappedY);
			lMappedX += curCx;
			lMappedY += curCy;

			double px = lMappedX;
			double py = lMappedY;
			double sVar = CramerRaoCentroidSigmaPx(lastPt.blob);
			sVar = sVar * sVar + camVarLast;
			bool isSeedSinglePoint = (trk.historyCount == 1);

			// Optional 2.5D pinhole projective prediction (under r(t) ~ 1/Z(t), u(t) = 1/r(t) and q(t)/r(t) are linear).
			bool hasProjPred = false;
			double projP3x = 0.0, projP3y = 0.0; // Predicted projective 3D coord q(t)/r(t) at current frame
			double uPred = 0.0;
			double uPredVar = 0.0;
			double projExtraVar = 0.0;
			double rPred = trk.emaRadiusPx;

			bool usedWlsCoastPred = false;
			double priorLensPropVar = 0.0;
			// M7-2 / M7-AUD-L2: For confirmed coasting tracks (or 0-frame P8 jersey-edge grazes), predict using
			// the clean open-air full-window WLS fitted kinematic state with exact orthogonal Gauss-Markov variance (M7-AUD-M1).
			if (trk.confirmed && trk.hasFittedState &&
				(trk.coastFrames > 0 || lastPt.blob.nearLargeObject ||
				 (trk.lastType == TrajectoryType::Impulse && trk.fittedFrameIndex == lastPt.frameIndex)))
			{
				const double dtFit = curObs.timestampSec - trk.fittedTimestampSec;
				CameraModel::Params hFitToCur;
				double camVarFit = 0.0;
				if (dtFit > 0.0 && ComposeHomographyBetween(trk.fittedFrameIndex, curObs.frameIndex, hFitToCur, camVarFit))
				{
					const int fitSlot = FindRingSlot(trk.fittedFrameIndex);
					const double fitCx = (fitSlot >= 0 && !ring_[fitSlot].picture.Empty()) ? ring_[fitSlot].picture.CentreX() : curCx;
					const double fitCy = (fitSlot >= 0 && !ring_[fitSlot].picture.Empty()) ? ring_[fitSlot].picture.CentreY() : curCy;
					const double relFx = trk.fittedX - fitCx;
					const double relFy = trk.fittedY - fitCy;
					double fMx = 0.0, fMy = 0.0, vxMapped = 0.0, vyMapped = 0.0, axMapped = 0.0, ayMapped = 0.0;
					if (HomographyPushforwardKinematics(
						hFitToCur, relFx, relFy,
						trk.fittedVxSec, trk.fittedVySec,
						trk.fittedAxSec2, trk.fittedAySec2,
						fMx, fMy, vxMapped, vyMapped, axMapped, ayMapped))
					{
						px = (fMx + curCx) + vxMapped * dtFit + 0.5 * axMapped * dtFit * dtFit;
						py = (fMy + curCy) + vyMapped * dtFit + 0.5 * ayMapped * dtFit * dtFit;
						const double dt2 = dtFit * dtFit;
						// Exact Legendre-polynomial unmodeled-acceleration remainder:
						// for a linear fit over [-T, 0] extrapolated to +dt, error = 0.5*a*(dt^2 + T*dt + T^2/6);
						// for a quadratic fit, acceleration is modeled explicitly so remainder is 0.5*sigma_a*dt^2.
						const bool hasAcc = (trk.fittedAccVarPx2PerSec4 > 0.0);
						const double tSpan = trk.fittedSpanSec;
						const double procStd = hasAcc
							? (0.5 * maneuverSigmaA * dt2)
							: (0.5 * maneuverSigmaA * (dt2 + tSpan * dtFit + (tSpan * tSpan) / 6.0));
						// M7-AUD-M1: Exact orthogonal Gram-Schmidt extrapolation variance evaluated at dtFit:
						// u1 = dtFit - tauMean, u2 = 0.5*dtFit^2 - qMean - betaQ*u1 (exact Gauss-Markov for endpoint tau=0!).
						const double u1 = dtFit - trk.fittedTauMeanSec;
						const double u2 = 0.5 * dt2 - trk.fittedQMeanSec2 - trk.fittedBetaQSec * u1;
						sVar = trk.fittedPosVarPx2 + camVarFit
							+ trk.fittedVelVarPx2PerSec2 * (u1 * u1)
							+ (hasAcc ? (trk.fittedAccVarPx2PerSec4 * (u2 * u2)) : 0.0)
							+ procStd * procStd;
						isSeedSinglePoint = false;
						usedWlsCoastPred = true;
					}
				}
			}

			if (!usedWlsCoastPred && !lastMapFinite)
				continue;
			if (!usedWlsCoastPred && lastMapFinite && trk.historyCount >= 2)
			{
				const TrackPoint& prevPt = trk.history[trk.historyCount - 2];
				const double dtPrev = lastPt.timestampSec - prevPt.timestampSec;
				CameraModel::Params hPrevToCur;
				double camVarPrev = 0.0;
				if (dtPrev > 0.0 && ComposeHomographyBetween(prevPt.frameIndex, curObs.frameIndex, hPrevToCur, camVarPrev))
				{
					const int prevRingSlot = FindRingSlot(prevPt.frameIndex);
					const double prevPicCx = (prevRingSlot >= 0 && !ring_[prevRingSlot].picture.Empty()) ? ring_[prevRingSlot].picture.CentreX() : curCx;
					const double prevPicCy = (prevRingSlot >= 0 && !ring_[prevRingSlot].picture.Empty()) ? ring_[prevRingSlot].picture.CentreY() : curCy;
					double pMappedX = 0.0, pMappedY = 0.0;
					if (ApplyHomographyGuarded(hPrevToCur, prevPt.blob.cx - prevPicCx, prevPt.blob.cy - prevPicCy, pMappedX, pMappedY))
					{
					pMappedX += curCx;
					pMappedY += curCy;

					double vx = (lMappedX - pMappedX) / dtPrev;
					double vy = (lMappedY - pMappedY) / dtPrev;
					double ax = 0.0, ay = 0.0;

					// Use parabolic prediction when track has >= 3 points and was classified Ballistic.
					if (trk.historyCount >= 3 && trk.lastType == TrajectoryType::Ballistic)
					{
						const TrackPoint& prev2Pt = trk.history[trk.historyCount - 3];
						const double dtPrev2 = prevPt.timestampSec - prev2Pt.timestampSec;
						CameraModel::Params hPrev2ToCur;
						double camVarPrev2 = 0.0;
						if (dtPrev2 > 0.0 && ComposeHomographyBetween(prev2Pt.frameIndex, curObs.frameIndex, hPrev2ToCur, camVarPrev2))
						{
							const int p2Slot = FindRingSlot(prev2Pt.frameIndex);
							const double p2Cx = (p2Slot >= 0 && !ring_[p2Slot].picture.Empty()) ? ring_[p2Slot].picture.CentreX() : curCx;
							const double p2Cy = (p2Slot >= 0 && !ring_[p2Slot].picture.Empty()) ? ring_[p2Slot].picture.CentreY() : curCy;
							double p2Mx = 0.0, p2My = 0.0;
							if (ApplyHomographyGuarded(hPrev2ToCur, prev2Pt.blob.cx - p2Cx, prev2Pt.blob.cy - p2Cy, p2Mx, p2My))
							{
								p2Mx += curCx;
								p2My += curCy;
								const double vxOld = (pMappedX - p2Mx) / dtPrev2;
								const double vyOld = (pMappedY - p2My) / dtPrev2;
								const double dtMid = 0.5 * (dtPrev + dtPrev2);
								ax = (vx - vxOld) / dtMid;
								ay = (vy - vyOld) / dtMid;
							}
						}
					}

					px = lMappedX + vx * dtSinceLast + 0.5 * ax * dtSinceLast * dtSinceLast;
					py = lMappedY + vy * dtSinceLast + 0.5 * ay * dtSinceLast * dtSinceLast;

					// Exact Gaussian error propagation + quadratic maneuver Taylor remainder.
					const double sigPrev = CramerRaoCentroidSigmaPx(prevPt.blob);
					const double ratio = dtSinceLast / dtPrev;
					const double velPropVar = ratio * ratio * (sVar + sigPrev * sigPrev + camVarPrev);
					const double procStd = 0.5 * maneuverSigmaA * dtSinceLast * (dtPrev + dtSinceLast);
					sVar = sVar + velPropVar + procStd * procStd;
					// Propagate prior corroborated lens-regime along-axis variance through px = (1+ratio)*x_last - ratio*x_prev.
					if (lastPt.lensCorroborated && lastPt.lensVarPx2 > 0.0)
						priorLensPropVar += (1.0 + ratio) * (1.0 + ratio) * lastPt.lensVarPx2;
					if (prevPt.lensCorroborated && prevPt.lensVarPx2 > 0.0)
						priorLensPropVar += ratio * ratio * prevPt.lensVarPx2;

					// 2.5D pinhole projective prediction: under r(t) ~ 1/Z(t), u(t) = 1/r(t) and P(t) = q(t)/r(t) are linear.
					if (cfg.enablePerspectiveDepth && lastPt.blob.radiusPx > 0.5f && prevPt.blob.radiusPx > 0.5f)
					{
						const double rLast = static_cast<double>(lastPt.blob.radiusPx);
						const double rPrev = static_cast<double>(prevPt.blob.radiusPx);
						const double uLast = 1.0 / rLast;
						const double uPrev = 1.0 / rPrev;
						const double uDot = (uLast - uPrev) / dtPrev;
						const double uP = uLast + uDot * dtSinceLast;
						if (uP > 0.25 * uLast && uP < 4.0 * uLast)
						{
							const double qLastX = lMappedX - curCx;
							const double qLastY = lMappedY - curCy;
							const double qPrevX = pMappedX - curCx;
							const double qPrevY = pMappedY - curCy;
							const double pLastX = qLastX * uLast;
							const double pLastY = qLastY * uLast;
							const double pPrevX = qPrevX * uPrev;
							const double pPrevY = qPrevY * uPrev;
							projP3x = pLastX + (pLastX - pPrevX) * ratio;
							projP3y = pLastY + (pLastY - pPrevY) * ratio;
							uPred = uP;
							rPred = 1.0 / uP;
							const double varULast = 0.5 / (rLast * rLast * rLast * rLast);
							const double varUPrev = 0.5 / (rPrev * rPrev * rPrev * rPrev);
							uPredVar = varULast + ratio * ratio * (varULast + varUPrev);
							// Tight projective prediction variance (only scales with local step variance, never full frame offset).
							const double stepDisp = std::hypot(lMappedX - pMappedX, lMappedY - pMappedY);
							const double relRStd = std::sqrt(0.5) / std::fmax(rLast, 1.0);
							const double projPosStd = std::fmax(1.0, relRStd * stepDisp);
							projExtraVar = projPosStd * projPosStd;
							hasProjPred = true;
						}
					}
					}
				}
				else
				{
					isSeedSinglePoint = true;
				}
			}

			predX[m] = px;
			predY[m] = py;
			predStd[m] = std::sqrt(std::fmax(sVar, 1e-6));
			predValid[m] = true;
			predIsSinglePoint[m] = isSeedSinglePoint;

			for (uint32_t k = 0; k < blobCount; ++k)
			{
				const BlobCandidate& b = curObs.blobs[k];
				const bool diagNear = std::hypot(static_cast<double>(b.cx) - px, static_cast<double>(b.cy) - py) <=
					4.0 * std::fmax(trk.emaRadiusPx, static_cast<double>(b.radiusPx)) + 8.0;
				auto diagReject = [&](uint8_t reason) {
					if (diagNear && debugRejectCount_ < kDebugRejectCap)
						debugRejects_[debugRejectCount_++] = DebugReject{ trk.id, k, reason, trk.historyCount };
				};

				// Polarity veto (unless isoluminant or background luma crossed object luma).
				// Unconfirmed luma-only births require a full 1.0x background contrast crossing to flip polarity.
				// M9: On already-confirmed tracks (spinning patterned balls like black/white soccer panels),
				// convert the hard same-polarity veto into a soft 1-sigma appearance penalty while preserving
				// kinematic, radius, and template gates.
				double dPolarity2 = 0.0;
				bool polarityFlipped = false;
				if (trk.polarity != 0 && b.polarity != 0 && trk.polarity != b.polarity)
				{
					const double bgShift = std::fabs(static_cast<double>(b.meanBgLuma) - trk.lastBgLuma);
					const double avgContrast = std::fabs(trk.emaFlux) / std::fmax(1.0, static_cast<double>(b.areaHalfPx));
					const double bgCrossMult = (!trk.confirmed && !(trk.hasChroma && b.hasChroma)) ? 1.0 : 0.5;
					if (!(bgShift > bgCrossMult * avgContrast))
					{
						if (trk.confirmed && cfg.enableConfirmedPolarityRelax)
						{
							dPolarity2 = 1.0;
							polarityFlipped = true;
						}
						else
						{
							diagReject(1);
							continue;
						}
					}
				}

				const double sigObs = CramerRaoCentroidSigmaPx(b);
				const double varR = sigObs * sigObs + 1.0; // Half-res discretization variance
				const double dx = static_cast<double>(b.cx) - px;
				const double dy = static_cast<double>(b.cy) - py;
				const double dist2 = dx * dx + dy * dy;

				// Exact 1D uniform lens-regime crescent-shift geometry (step < 2*r along motion axis):
				// applied ONLY when independently corroborated by Stage B.5 template (>= 0.5) or P7 NVOF agreement.
				const double stepX = isSeedSinglePoint ? dx : (px - lMappedX);
				const double stepY = isSeedSinglePoint ? dy : (py - lMappedY);
				const double stepMag = std::hypot(stepX, stepY);
				const double rLens = std::fmax(trk.emaRadiusPx, static_cast<double>(b.radiusPx));
				const bool inLensRegime = (stepMag > 1e-6 && stepMag < 2.0 * rLens);
				const double lensHalfShift = inLensRegime ? (0.5 * (2.0 * rLens - stepMag)) : 0.0;
				const double lensVar = (lensHalfShift * lensHalfShift) / 12.0;
				const double lensAxisX = (stepMag > 1e-6) ? (stepX / stepMag) : 1.0;
				const double lensAxisY = (stepMag > 1e-6) ? (stepY / stepMag) : 0.0;

				// M9: Shared P7 NVOF vector agreement evidence (O(1); evaluated before flux/lens gates for corroboration).
				double dNvof2 = 0.0;
				bool nvofOk = false;
				if (b.hasNvofVector && lastPt.frameIndex + 1u == curObs.frameIndex)
				{
					const double nvofFloor = std::fmax(3.0 * std::fmax(curObs.camSigmaPx, 1.0), 1.0);
					if (static_cast<double>(b.nvofResSpeedPx) >= nvofFloor)
					{
						const double rawStepX = static_cast<double>(b.cx) - static_cast<double>(lastPt.blob.cx);
						const double rawStepY = static_cast<double>(b.cy) - static_cast<double>(lastPt.blob.cy);
						const double stepSpd = std::hypot(rawStepX, rawStepY);
						const double nvofX = static_cast<double>(b.nvofDispX);
						const double nvofY = static_cast<double>(b.nvofDispY);
						const double nvofSpd = std::hypot(nvofX, nvofY);
						const double err = std::hypot(rawStepX - nvofX, rawStepY - nvofY);
						// Elementary half-speed agreement bound (consistent with P8NvofEdgeDiscontinuous's 0.5 * maxSpd).
						const double agreeTol = std::fmax(nvofFloor, 0.5 * stepSpd);
						if (err <= agreeTol)
						{
							dNvof2 = -0.5;
							nvofOk = true;
						}
						else if (stepSpd > 2.0 * agreeTol && nvofSpd > 2.0 * agreeTol &&
							(rawStepX * nvofX + rawStepY * nvofY) < 0.0)
						{
							dNvof2 = 2.0;
						}
					}
				}

				double dKin2 = 0.0;
				double dKin2Lens = 0.0;
				bool bounceGateOk = false;
				double dKin2Bounce = kForbiddenCost;
				bool usedProjGate = false;
				if (isSeedSinglePoint)
				{
					// Birth seed pairing within derived speed bound v_max = 2.0 * W_pic px/s.
					const double maxJump = maxSpeedPxSec * dtSinceLast;
					if (dist2 > maxJump * maxJump)
						{
							diagReject(3);
							continue;
						}

					// First-principles Bonferroni spatial-trial plausibility for long-jump unconfirmed seed births:
					// searching distance d around radius r tests M = (d / r)^2 resolution cells -> require
					// min(SNR_1, SNR_2) >= sqrt(growSigma^2 + 2 * ln(1 + d / max(r, 2))) when d > 4 * r.
					const double dist = std::sqrt(dist2);
					const double rRef = std::fmax(2.0, 0.5 * (static_cast<double>(lastPt.blob.radiusPx) + static_cast<double>(b.radiusPx)));
					if (dist > 4.0 * rRef)
					{
						const double reqSnr = std::sqrt(cfg.growSigma * cfg.growSigma + 2.0 * std::log(1.0 + dist / rRef));
						const double pairMinSnr = std::fmin(static_cast<double>(lastPt.blob.intSnr), static_cast<double>(b.intSnr));
						if (pairMinSnr < reqSnr)
							{
								diagReject(4);
								continue;
							}
					}

					// If either blob is motion-blur elongated, require raw sensor displacement (or stabilized displacement)
					// to align with the sensor exposure streak axis (handles fast whip-pans perpendicular to ball flight).
					if (dist2 > 4.0)
					{
						const double ux = dx / dist;
						const double uy = dy / dist;
						const double rawDx = static_cast<double>(b.cx) - static_cast<double>(lastPt.blob.cx);
						const double rawDy = static_cast<double>(b.cy) - static_cast<double>(lastPt.blob.cy);
						const double rawDist = std::hypot(rawDx, rawDy);
						const double rux = (rawDist > 1e-6) ? (rawDx / rawDist) : ux;
						const double ruy = (rawDist > 1e-6) ? (rawDy / rawDist) : uy;
						auto checkStreakSeed = [&](const BlobCandidate& sb) -> bool
						{
							if (!(sb.streakLenPx > sb.radiusPx))
								return true;
							if (!ResidualOrientationInformative((std::max)(dist, rawDist), sb.radiusPx, sb.streakLenPx))
								return true;   // residual lenses across the motion: orientation says nothing about the path
							const double ex = std::cos(static_cast<double>(sb.streakAngleRad));
							const double ey = std::sin(static_cast<double>(sb.streakAngleRad));
							const double dotStab = std::fabs(ux * ex + uy * ey);
							const double dotRaw = std::fabs(rux * ex + ruy * ey);
							return (std::max)(dotStab, dotRaw) >= 0.5; // Within 60 deg (exact cos(pi/3) = 1/2)
						};
						if (!checkStreakSeed(b) || !checkStreakSeed(lastPt.blob))
							{
								diagReject(5);
								continue;
							}
					}
					dKin2 = dist2 / std::fmax(maxJump * maxJump / kChi2Dof2_99, 1.0);
					dKin2Lens = dKin2;
				}
				else
				{
					const double totalVar = std::fmax(sVar + sigObs * sigObs, 1e-6);
					dKin2 = dist2 / totalVar;
					dKin2Lens = dKin2;
					if (inLensRegime || priorLensPropVar > 0.0)
					{
						const double ePar = dx * lensAxisX + dy * lensAxisY;
						const double ePerp = -dx * lensAxisY + dy * lensAxisX;
						const double parVar = totalVar + (inLensRegime ? lensVar : 0.0) + priorLensPropVar;
						dKin2Lens = (ePar * ePar) / parVar + (ePerp * ePerp) / totalVar;
					}

					// Check 2.5D pinhole projective gate when radius is evolving consistently with approaching/receding motion.
					if (hasProjPred && b.radiusPx > 0.5f)
					{
						const double rObs = static_cast<double>(b.radiusPx);
						const double uObs = 1.0 / rObs;
						const double varUObs = 0.5 / (rObs * rObs * rObs * rObs);
						const double du = uObs - uPred;
						if (du * du <= 9.0 * (uPredVar + varUObs))
						{
							// Evaluate projective prediction using candidate's own radius (and predicted radius), taking tighter fit.
							const double p1x = curCx + projP3x * rObs;
							const double p1y = curCy + projP3y * rObs;
							const double p2x = curCx + projP3x * rPred;
							const double p2y = curCy + projP3y * rPred;
							const double d1 = (static_cast<double>(b.cx) - p1x) * (static_cast<double>(b.cx) - p1x) +
								(static_cast<double>(b.cy) - p1y) * (static_cast<double>(b.cy) - p1y);
							const double d2 = (static_cast<double>(b.cx) - p2x) * (static_cast<double>(b.cx) - p2x) +
								(static_cast<double>(b.cy) - p2y) * (static_cast<double>(b.cy) - p2y);
							const double pVar = sVar + projExtraVar + sigObs * sigObs;
							const double pKin2 = std::fmin(d1, d2) / std::fmax(pVar, 1e-6);
							if (pKin2 < dKin2)
							{
								dKin2 = pKin2;
								if (pKin2 < dKin2Lens) dKin2Lens = pKin2;
								usedProjGate = true;
							}
						}
					}
					// Wave-2 Newtonian Passive Restitution Bounce Gate for confirmed adjacent-frame tracks:
					// Under any passive elastic impact tau_s = t_{k-1} + xi*dt (xi in [0, 1]) with ||v_+|| <= ||v_-||,
					// by the triangle inequality ||p(t_k) - p(t_{k-1})|| <= ||v_-||*dt. When smooth prediction fails chi^2(2, 0.99),
					// keep confirmed tracks unbroken across court/board/goalpost bounces if b lies inside the restitution disc AND is
					// corroborated by post-bounce shutter-streak ray intersection xi in (0, 1) (or contact nearObjectContact).
					if (std::fmin(dKin2, dKin2Lens) > kChi2Dof2_99 &&
						trk.confirmed && trk.coastFrames == 0u && !polarityFlipped &&
						lastPt.frameIndex + 1u == curObs.frameIndex && stepMag > 4.0 * rLens)
					{
						const double bxStep = static_cast<double>(b.cx) - lMappedX;
						const double byStep = static_cast<double>(b.cy) - lMappedY;
						const double bStepDist = std::hypot(bxStep, byStep);
						const double posSig = std::sqrt(totalVar);
						const bool nearContact = b.nearLargeObject || b.nearObjectContact || lastPt.blob.nearLargeObject || lastPt.blob.nearObjectContact;
						const double maxReach = (nearContact ? 1.5 : 1.0) * stepMag + 3.0 * posSig;
						if (bStepDist <= maxReach && bStepDist >= 2.0 * rLens)
						{
							bool rayHit = false;
							double rayErr2 = 0.0;
							if (b.streakLenPx >= 2.0f * (std::max)(1.0f, b.radiusPx))
							{
								double camStepX = 0.0;
								double camStepY = 0.0;
								bool hasCamStep = false;
								if (curObs.camPrevUsable)
								{
									bool invCamOk = false;
									const CameraModel::Params invCam = InvertHomography(curObs.camPrevToCur, &invCamOk);
									if (invCamOk)
									{
										double cdx = 0.0, cdy = 0.0;
										CameraModel::Displacement(invCam,
											static_cast<double>(b.cx) - curCx,
											static_cast<double>(b.cy) - curCy,
											&cdx, &cdy);
										if (std::isfinite(cdx) && std::isfinite(cdy))
										{
											camStepX = -cdx;
											camStepY = -cdy;
											hasCamStep = (std::fabs(camStepX) > 1e-4 || std::fabs(camStepY) > 1e-4);
										}
									}
								}
								const double ex = std::cos(static_cast<double>(b.streakAngleRad));
								const double ey = std::sin(static_cast<double>(b.streakAngleRad));
								const double stepImgX = stepX + camStepX;
								const double stepImgY = stepY + camStepY;
								const double stepImgMag = std::hypot(stepImgX, stepImgY);
								const double cross = stepImgX * ey - stepImgY * ex;
								auto evalBounceXi = [&](double xi)
								{
									if (!(xi > 0.02 && xi < 0.98))
										return;
									const double impX = lMappedX + xi * stepX;
									const double impY = lMappedY + xi * stepY;
									const double postDx = static_cast<double>(b.cx) - impX;
									const double postDy = static_cast<double>(b.cy) - impY;
									const double postLeg = std::hypot(postDx, postDy);
									const double impliedPostStep = postLeg / (1.0 - xi);
									const double impliedPostImgStep = std::hypot(
										postDx / (1.0 - xi) + camStepX,
										postDy / (1.0 - xi) + camStepY);
									if (impliedPostStep <= (nearContact ? 1.75 : 1.05) * stepMag + 3.0 * posSig &&
										static_cast<double>(b.streakLenPx) <= 1.25 * (std::max)(impliedPostImgStep, impliedPostStep) + 2.0 * rLens)
									{
										const double candErr2 = 4.5 + 2.0 * (postLeg / (std::max)(stepMag, 1.0));
										if (!rayHit || candErr2 < rayErr2)
										{
											rayHit = true;
											rayErr2 = candErr2;
										}
									}
								};
								if (std::fabs(cross) > 1e-3 * (std::max)(stepImgMag, 1.0))
								{
									const double bxImgStep = bxStep + camStepX;
									const double byImgStep = byStep + camStepY;
									evalBounceXi((bxImgStep * ey - byImgStep * ex) / cross);
								}
								else if (hasCamStep)
								{
									const double shutterEst = (lastPt.blob.streakLenPx > 0.5f && stepImgMag > 1e-3)
										? std::fmin(1.0, std::fmax(0.05, static_cast<double>(lastPt.blob.streakLenPx) / stepImgMag))
										: 0.5;
									const double camBlurX = shutterEst * camStepX;
									const double camBlurY = shutterEst * camStepY;
									for (int sgn = 0; sgn < 2; ++sgn)
									{
										const double dirSign = (sgn == 0) ? 1.0 : -1.0;
										const double wx = dirSign * static_cast<double>(b.streakLenPx) * ex - camBlurX;
										const double wy = dirSign * static_cast<double>(b.streakLenPx) * ey - camBlurY;
										const double wNorm = std::hypot(wx, wy);
										if (!(wNorm > 1e-6))
											continue;
										const double wEx = wx / wNorm;
										const double wEy = wy / wNorm;
										const double wCross = stepX * wEy - stepY * wEx;
										if (std::fabs(wCross) <= 1e-3 * (std::max)(stepMag, 1.0))
											continue;
										const double xi = (bxStep * wEy - byStep * wEx) / wCross;
										const double postDx = static_cast<double>(b.cx) - (lMappedX + xi * stepX);
										const double postDy = static_cast<double>(b.cy) - (lMappedY + xi * stepY);
										if ((postDx * wx + postDy * wy) <= 0.0)
											continue;
										evalBounceXi(xi);
									}
								}
							}
							if (rayHit)
							{
								bounceGateOk = true;
								dKin2Bounce = (std::min)(rayErr2, kChi2Dof2_99 - 0.5);
							}
						}
					}

					// Fast kinematic pre-reject before Stage B.5 template correlation (impossible even with lens/bounce corroboration).
					if (std::fmin(std::fmin(dKin2, dKin2Lens), dKin2Bounce) > kChi2Dof2_99)
					{
						diagReject(6);
						continue;
					}
				}

				// M9: Stage B.5 masked template continuity check during association (adjacent frame pairs).
				double dTemplate2 = 0.0;
				bool templateOk = false;
				const bool hasAssocFloat = (curObs.assocLumaPrev != nullptr && curObs.assocLumaCur != nullptr);
				const bool hasAssocU16 = (!hasAssocFloat && curObs.assocLumaPrevU16 != nullptr && curObs.assocLumaCurU16 != nullptr);
				if (cfg.enableAssociationTemplateCheck &&
					(hasAssocFloat || hasAssocU16) &&
					curObs.assocLumaW > 0 && curObs.assocLumaH > 0 && curObs.assocLumaScale > 0.0f &&
					lastPt.frameIndex + 1u == curObs.frameIndex &&
					!polarityFlipped)
				{
					float tplCorr = 0.0f;
					const bool tplOk = hasAssocFloat
						? ComputeMaskedTemplateCorrelation(
							curObs.assocLumaPrev, curObs.assocLumaCur,
							curObs.assocLumaW, curObs.assocLumaH, curObs.assocLumaScale,
							lastPt.blob, b, tplCorr)
						: ComputeMaskedTemplateCorrelationU16(
							curObs.assocLumaPrevU16, curObs.assocLumaCurU16,
							curObs.assocLumaW, curObs.assocLumaH, curObs.assocLumaScale,
							lastPt.blob, b, tplCorr);
					if (tplOk)
					{
						if (tplCorr >= 0.5f)
						{
							dTemplate2 = -0.5 * static_cast<double>(tplCorr);
							templateOk = true;
						}
						else if (tplCorr < 0.0f)
						{
							if (!trk.confirmed)
							{
								++lastTemplateRejected_;
								diagReject(9);
								continue;
							}
							dTemplate2 = 4.0 * static_cast<double>(-tplCorr);
						}
					}
				}

				// Independent corroboration gates for Det-M1 lens-regime & background-shift tolerance.
				// Allow templateOk during association (so oscillatory clutter associates and heats the hotspot
				// auto-mask via Stage B rejection, while balls crossing sharp court lines get background-shift
				// flux tolerance), and gate WLS R_k lens-variance inflation strictly on confirmed/NVOF tracks.
				const bool edgeCorroborated = trk.confirmed || templateOk || nvofOk;
				const bool lensCorroborated = inLensRegime && (templateOk || nvofOk);
				bool usedLensTolerance = lensCorroborated;

				bool usedBounceGate = false;
				if (!isSeedSinglePoint)
				{
					if ((lensCorroborated || priorLensPropVar > 0.0) && dKin2Lens < dKin2)
					{
						dKin2 = dKin2Lens;
						if (lensCorroborated)
							usedLensTolerance = true;
					}
					if (dKin2 > kChi2Dof2_99 && bounceGateOk)
					{
						dKin2 = dKin2Bounce;
						usedBounceGate = true;
					}
					if (dKin2 > kChi2Dof2_99)
					{
						diagReject(6);
						continue;
					}
				}

				// Unconfirmed birth 2.5D geometric size consistency (Rule 1: elementary 2x perspective factor bound
				// plus exact Nyquist 0.5-half-res-pixel (+1.0 source px = 1 half-res pixel diameter) contour
				// quantization slack; softened only when corroborated in the lens regime where crescent erosion shrinks r).
				if (!trk.confirmed && trk.historyCount < 3)
				{
					constexpr double kRadiusQuantSlackPx = 1.0; // Half of one half-res working pixel pitch (sourceScale / 2)
					const double rPrevEff = std::fmax(1.0, trk.emaRadiusPx);
					const double rObsEff = std::fmax(1.0, static_cast<double>(b.radiusPx));
					const double rMin = std::fmin(rPrevEff, rObsEff);
					const double rMax = std::fmax(rPrevEff, rObsEff);
					if (rMax > 2.0 * rMin + kRadiusQuantSlackPx)
					{
						if (!lensCorroborated)
						{
							diagReject(2);
							continue;
						}
						usedLensTolerance = true;
					}
				}

				// Conserved flux term: luma flux for luma-dominant balls; chroma flux for isoluminant chroma balls.
				// Note: for approaching/receding 2.5D balls, flux scales with area ~ r^2, so normalize by r^2 when usedProjGate.
				double dFlux2 = 0.0;
				const bool lumaReliable = (trk.polarity != 0 && b.polarity != 0);
				double obsFluxMag = 0.0;
				double trkFluxMag = 0.0;
				if (lumaReliable)
				{
					obsFluxMag = std::fabs(static_cast<double>(b.flux));
					trkFluxMag = std::fabs(trk.emaFlux);
				}
				else if (trk.hasChroma && b.hasChroma)
				{
					obsFluxMag = static_cast<double>(b.chromaFlux);
					trkFluxMag = trk.emaChromaFlux;
				}
				if (obsFluxMag > 1e-6 && trkFluxMag > 1e-6)
				{
					if (usedProjGate && b.radiusPx > 0.5f && trk.emaRadiusPx > 0.5)
					{
						const double rScale = trk.emaRadiusPx / static_cast<double>(b.radiusPx);
						obsFluxMag *= (rScale * rScale);
					}
					const double lnDiff = std::log(obsFluxMag) - std::log(trkFluxMag);
					const double invSnr2 = 1.0 / std::fmax(1.0, static_cast<double>(b.intSnr * b.intSnr));
					double varLnFlux = 2.0 * invSnr2 + 2.0 / std::fmax(1.0, static_cast<double>(b.areaHalfPx));
					if (lumaReliable && edgeCorroborated)
					{
						// Exact physics: F = (I_obj - I_bg) * A => delta(ln F) ~ dBg / max(avgContrast, sigma_Y).
						const double dBg = std::fabs(static_cast<double>(b.meanBgLuma) - trk.lastBgLuma);
						if (dBg > 0.0)
						{
							const double refArea = std::fmax(1.0, static_cast<double>(lastPt.blob.areaHalfPx));
							const double avgContrast = std::fabs(trk.emaFlux) / refArea;
							const double obsArea = std::fmax(1.0, static_cast<double>(b.areaHalfPx));
							const double effSnr = std::fmax(1.0, static_cast<double>(b.lumaIntSnr > 0.0f ? b.lumaIntSnr : b.intSnr));
							const double estSigmaY = std::fmax(
								obsFluxMag / (effSnr * std::sqrt(obsArea)),
								std::fmax(cfg.QuantizationSigma(), 1e-6));
							const double bgRatio = dBg / std::fmax(avgContrast, estSigmaY);
							varLnFlux += bgRatio * bgRatio;
							if (dBg > estSigmaY)
								usedLensTolerance = true;
						}
					}
					dFlux2 = (lnDiff * lnDiff) / std::fmax(varLnFlux, 0.04);
					if (polarityFlipped)
					{
						// Spinning patterned panel flips (white <-> black on green pitch) naturally shift
						// residual contrast magnitude; keep soft flux cost without hard-breaking confirmed lock.
						dFlux2 = std::fmin(dFlux2, 4.0);
					}
					else if (dFlux2 > 16.0)
					{
						// Reject extreme flux mismatch (> 4 sigma in log-flux).
						diagReject(7);
						continue;
					}
				}

				// Minor-axis radius invariance term (uses projective predicted radius when depth is changing).
				const double refRadius = (hasProjPred && usedProjGate) ? rPred : trk.emaRadiusPx;
				const double dr = static_cast<double>(b.radiusPx) - refRadius;
				double dRad2 = (dr * dr) / varR;
				if (dRad2 > 16.0)
				{
					if (lensCorroborated)
					{
						// Corroborated lens-regime crescent erosion softens hard radius veto into bounded soft cost.
						dRad2 = 4.0;
						usedLensTolerance = true;
					}
					else
					{
						diagReject(8);
						continue;
					}
				}

				// Optional chroma contrast distance.
				double dChroma2 = 0.0;
				if (trk.hasChroma && b.hasChroma && b.chromaSigma > 1e-6f)
				{
					const double dcb = static_cast<double>(b.cbContrast) - trk.emaCb;
					const double dcr = static_cast<double>(b.crContrast) - trk.emaCr;
					const double cVar = 2.0 * static_cast<double>(b.chromaSigma * b.chromaSigma);
					dChroma2 = (dcb * dcb + dcr * dcr) / cVar;
				}

				pairPolarityFlip[m][k] = polarityFlipped;
				pairTemplateVerified[m][k] = templateOk;
				pairNvofSupported[m][k] = nvofOk;
				pairLensCorroborated[m][k] = lensCorroborated;
				pairUsedLensTolerance[m][k] = usedLensTolerance;
				pairUsedBounceGate[m][k] = usedBounceGate;
				// Wave-2 Poisson spatial point-process clutter intensity penalty on unconfirmed births in busy multi-blob frames:
				double dClutter2 = 0.0;
				if (!trk.confirmed && blobCount > StormCeilingFor(cfg))
				{
					const double gateRad = 3.0 * (std::max)(predStd[m], 4.0 * (std::max)(1.0, static_cast<double>(b.radiusPx)));
					const double gateRad2 = gateRad * gateRad;
					uint32_t localNeighbors = 0u;
					for (uint32_t j = 0; j < blobCount; ++j)
					{
						if (j == k) continue;
						const double ndx = static_cast<double>(curObs.blobs[j].cx) - static_cast<double>(b.cx);
						const double ndy = static_cast<double>(curObs.blobs[j].cy) - static_cast<double>(b.cy);
						if (ndx * ndx + ndy * ndy <= gateRad2)
							++localNeighbors;
					}
					if (localNeighbors >= 2u)
						dClutter2 = 2.0 * std::log(1.0 + static_cast<double>(localNeighbors));
				}
				pairLensVar[m][k] = lensCorroborated ? lensVar : 0.0;
				pairLensAxisX[m][k] = lensAxisX;
				pairLensAxisY[m][k] = lensAxisY;
				kinCost[m][k] = isSeedSinglePoint ? 0.0 : dKin2;
				appCost[m][k] = dFlux2 + dRad2;
				cost[m][k] = std::fmax(0.0, dKin2 + dFlux2 + dRad2 + dChroma2 + dPolarity2 + dTemplate2 + dNvof2 + dClutter2 - SessionPriorBonus(cfg, b));
			}
		}

		// Exact Hungarian Global Nearest Neighbor assignment.
		int assignment[kMaxTracksHardCap];
		SolveHungarian32(activeCount, static_cast<int>(blobCount), cost, kForbiddenCost, assignment);

		// Crossing-ball ambiguity check (spec C.3):
		// Flag both tracks Uncertain if an assigned blob falls inside another track's gate with < 2 sigma (4.0) separation,
		// OR two confirmed tracks' predicted positions cross within r_1 + r_2 + 2*sigma_pred.
		bool crossingFlag[kMaxTracksHardCap] = {};
		for (int m1 = 0; m1 < activeCount; ++m1)
		{
			const TrackRecord& t1 = tracks_[activeTrackSlots[m1]];
			const int k1 = assignment[m1];
			if (k1 >= 0 && !predIsSinglePoint[m1])
			{
				for (int m2 = 0; m2 < activeCount; ++m2)
				{
					if (m1 == m2 || predIsSinglePoint[m2])
						continue;
					const TrackRecord& t2 = tracks_[activeTrackSlots[m2]];
					if (kinCost[m2][k1] <= kChi2Dof2_99 && std::fabs(cost[m2][k1] - cost[m1][k1]) < 4.0)
					{
						if (!t1.confirmed || (t2.confirmed && t2.coastFrames <= 1u))
							crossingFlag[m1] = true;
						if (!t2.confirmed || (t1.confirmed && t1.coastFrames <= 1u))
							crossingFlag[m2] = true;
					}
				}
			}
			for (int m2 = m1 + 1; m2 < activeCount; ++m2)
			{
				if (!predValid[m1] || !predValid[m2] || predIsSinglePoint[m1] || predIsSinglePoint[m2])
					continue;
				const TrackRecord& t2 = tracks_[activeTrackSlots[m2]];
				if (t1.historyCount < 2 || t2.historyCount < 2)
					continue;
				const double dx = predX[m1] - predX[m2];
				const double dy = predY[m1] - predY[m2];
				const double sep = std::sqrt(dx * dx + dy * dy);
				const double mergeDist = t1.emaRadiusPx + t2.emaRadiusPx + 2.0 * std::fmax(predStd[m1], predStd[m2]);
				if (sep <= mergeDist)
				{
					if (!t1.confirmed || (t2.confirmed && t2.coastFrames <= 1u))
						crossingFlag[m1] = true;
					if (!t2.confirmed || (t1.confirmed && t1.coastFrames <= 1u))
						crossingFlag[m2] = true;
				}
			}
		}

		bool blobUsed[kMaxBlobs] = {};
		for (int m = 0; m < activeCount; ++m)
		{
			TrackRecord& trk = tracks_[activeTrackSlots[m]];
			const int k = assignment[m];
			if (k >= 0 && k < static_cast<int>(blobCount))
			{
				blobUsed[k] = true;
				// If a confirmed track hits a crossing-ball ambiguity (merged/overlapping blob),
				// coast cleanly across the 1 ambiguous frame so the contaminated merged centroid/flux
				// never poisons velocity or causes post-crossing track loss / ID swaps!
				if (crossingFlag[m] && trk.confirmed)
				{
					++trk.coastFrames;
					trk.coastElapsedSec += std::fmax(0.0, curObs.dtFromPrevSec);
					continue;
				}
				const BlobCandidate& b = curObs.blobs[k];
				if (trk.confirmed && trk.coastFrames > 0)
				{
					trk.relockFrameIndex = curObs.frameIndex;
					trk.hasRelockFrame = true;
				}
				trk.coastFrames = 0;
				trk.coastElapsedSec = 0.0;
				trk.occludedByP8 = false;
				trk.occludedCoastFrames = 0;
				trk.lastNis = kinCost[m][k];

				if (trk.historyCount >= kWindowRingCapacity)
				{
					for (int h = 0; h < kWindowRingCapacity - 1; ++h)
						trk.history[h] = trk.history[h + 1];
					trk.historyCount = kWindowRingCapacity - 1;
				}
				TrackPoint& pt = trk.history[trk.historyCount++];
				pt.frameIndex = curObs.frameIndex;
				pt.timestampSec = curObs.timestampSec;
				pt.dtFromPrevSec = curObs.dtFromPrevSec;
				pt.blob = b;
				pt.nis = kinCost[m][k];
				pt.crossingAmbiguous = crossingFlag[m];
				pt.templateVerified = pairTemplateVerified[m][k];
				pt.nvofSupported = pairNvofSupported[m][k];
				pt.polarityFlipped = pairPolarityFlip[m][k];
				pt.lensCorroborated = pairLensCorroborated[m][k];
				pt.usedLensTolerance = pairUsedLensTolerance[m][k];
				pt.bounceRestitutionUsed = pairUsedBounceGate[m][k];
				if (pt.bounceRestitutionUsed)
					++lastBounceAssociations_;
				pt.lensVarPx2 = pairLensVar[m][k];
				pt.lensAxisX = pairLensAxisX[m][k];
				pt.lensAxisY = pairLensAxisY[m][k];
				pt.valid = true;
				// Sequential Wald SPRT log-likelihood ratio update: excess photometric SNR + chi^2(2) innovation LLR.
				{
					const double chromaSnr = (b.hasChroma && b.chromaSigma > 1e-6f)
						? (std::hypot(static_cast<double>(b.cbContrast), static_cast<double>(b.crContrast)) / static_cast<double>(b.chromaSigma))
						: 0.0;
					const double snrObs = (std::min)(8.0, (std::max)(0.0, (std::max)(static_cast<double>(b.intSnr), chromaSnr)));
					const double llrSnr = 0.5 * (snrObs * snrObs - cfg.growSigma * cfg.growSigma);
					const double innovDof2 = (trk.historyCount <= 2) ? appCost[m][k] : pt.nis;
					const double llrInnov = 0.5 * (kChi2Dof2_99 - (std::min)(kChi2Dof2_99, (std::max)(0.0, innovDof2)));
					const double sprtA = WaldSprtConfirmBound();
					const double preConfirmCap = (!trk.confirmed && trk.historyCount < static_cast<int>(kTentativeConfirmationFrames))
						? ((static_cast<double>(trk.historyCount) / static_cast<double>(kTentativeConfirmationFrames)) * sprtA)
						: sprtA;
					trk.sprtLlr = (std::min)(preConfirmCap, trk.sprtLlr + 0.5 * llrSnr + llrInnov);
					if (trk.confirmed && trk.sprtLlr >= sprtA)
						trk.sprtConfirmedOnce = true;
				}
				if (pt.polarityFlipped)
					trk.polarityFlipSurvived = true;
				if (pt.templateVerified)
					trk.templateVerified = true;

				// Update appearance EMAs (magnitude-preserving flux update when a confirmed track flips panel polarity).
				constexpr double kAppAlpha = 0.25;
				if (b.polarity != 0)
					trk.polarity = b.polarity;
				if (pt.polarityFlipped)
				{
					const double mag = (1.0 - kAppAlpha) * std::fabs(trk.emaFlux) + kAppAlpha * std::fabs(static_cast<double>(b.flux));
					trk.emaFlux = (b.flux >= 0.0f) ? mag : -mag;
				}
				else
				{
					trk.emaFlux = (1.0 - kAppAlpha) * trk.emaFlux + kAppAlpha * static_cast<double>(b.flux);
				}
				trk.emaRadiusPx = (1.0 - kAppAlpha) * trk.emaRadiusPx + kAppAlpha * static_cast<double>(b.radiusPx);
				trk.lastBgLuma = static_cast<double>(b.meanBgLuma);
				if (b.hasChroma)
				{
					if (!trk.hasChroma)
					{
						trk.emaCb = static_cast<double>(b.cbContrast);
						trk.emaCr = static_cast<double>(b.crContrast);
						trk.emaChromaFlux = static_cast<double>(b.chromaFlux);
						trk.hasChroma = true;
					}
					else
					{
						trk.emaCb = (1.0 - kAppAlpha) * trk.emaCb + kAppAlpha * static_cast<double>(b.cbContrast);
						trk.emaCr = (1.0 - kAppAlpha) * trk.emaCr + kAppAlpha * static_cast<double>(b.crContrast);
						trk.emaChromaFlux = (1.0 - kAppAlpha) * trk.emaChromaFlux + kAppAlpha * static_cast<double>(b.chromaFlux);
					}
				}

				// Incrementally confirm/classify tracks during PushFrame once historyCount >= 3
				// so valid tracks survive bounces and occlusions across look-ahead windows!
				if (trk.historyCount >= 3)
				{
					ConfirmTrackIncrementally(cfg, latestSlot, trk);
					if (trk.confirmed && trk.sprtLlr >= WaldSprtConfirmBound())
						trk.sprtConfirmedOnce = true;
				}
			}
			else
			{
				// Unassociated track: increment coast counters; pruning runs AFTER AttemptImpulseStitching.
				++trk.coastFrames;
				trk.coastElapsedSec += std::fmax(0.0, curObs.dtFromPrevSec);
				// M7-2 + Wave-2 Wald SPRT occlusion-aware coasting: detect P8 player/excluded masks AND thin high-contrast
				// static stadium structures (tennis nets, goalposts, glass stanchions) at predicted centroid.
				bool sprtOccluded = false;
				if (trk.confirmed && predValid[m])
				{
					const bool predInP8 = IsPointOccludedByP8(curObs, predX[m], predY[m]);
					const bool nearBorder = (trk.coastFrames == 1 && trk.historyCount > 0 &&
						trk.history[trk.historyCount - 1].blob.nearLargeObject);
					const bool onThinStructure = IsPointOnHighContrastStaticStructure(curObs, cfg, predX[m], predY[m]);
					if (predInP8 || nearBorder || trk.occludedByP8)
					{
						trk.occludedByP8 = true;
						++trk.occludedCoastFrames;
						sprtOccluded = true;
					}
					else if (onThinStructure)
					{
						sprtOccluded = true;
					}
				}
				{
					const double sprtSpan = WaldSprtConfirmBound() - WaldSprtRejectBound();
					const double openAirHorizonSec = (cfg.coastMaxSec > 0.0)
						? (2.0 * (kOcclusionCoastSec / kCoastMaxSec) * cfg.coastMaxSec)
						: (2.0 * kOcclusionCoastSec);
					const double dtMiss = std::fmax(0.0, curObs.dtFromPrevSec);
					const double openAirMissLlr = (openAirHorizonSec > 1e-6 && dtMiss > 0.0)
						? std::fmin(std::log(kSprtOpenAirMissProb), -(sprtSpan * dtMiss) / openAirHorizonSec)
						: std::log(kSprtOpenAirMissProb);
					if (trk.confirmed && (sprtOccluded || crossingFlag[m]))
					{
						trk.sprtLlr += std::log(kSprtOccludedMissProb);
						++lastSprtOccludedCoasts_;
					}
					else if (trk.confirmed)
					{
						trk.sprtLlr += openAirMissLlr;
					}
					else
					{
						trk.sprtLlr += std::log(kSprtOpenAirMissProb);
					}
				}
			}
		}

		// Spawn tentative tracks for unassociated blobs (filtered by Clutter-Hotspot Auto-Mask).
		// Pass 0 prioritizes high-SNR (>= kIsolatedWakeSigma) compact open-air / P8-split ball candidates before
		// weak clutter / nearLargeObject / low-circularity player fragments (Pass 1) so moving players cannot starve
		// the ball out of the live-track birth cap while weak clutter retains natural intSnr ordering.
		auto isBallLikeBirth = [](const BlobCandidate& b) -> bool
		{
			if (b.overlapsOverlay || b.overlapsWater)
				return false;
			if (b.nearLargeObject && !b.recoveredFromP8Split)
				return false;
			const bool compact = b.circularity >= static_cast<float>(kLargeBallMinCircularity);
			return (compact && b.peakSnr >= static_cast<float>(kIsolatedWakeSigma)) || StreakIsMotionBlur(b);
		};

		// Count unassociated ball-like candidates first: promote compact open-air / P8-split balls ahead of
		// nearLargeObject / low-circularity player fragments ONLY when <= 4 ball-like candidates are present
		// (real sports scenes have 1-4 balls amidst many player fragments; dense > 4 compact-speck confetti
		// storms retain natural descending intSnr ordering without promoting arbitrary clutter specks).
		uint32_t unassocBallLikeCount = 0u;
		uint32_t openAirNonThinStormCount = 0u;
		for (uint32_t k = 0; k < blobCount; ++k)
		{
			const BlobCandidate& bk = curObs.blobs[k];
			if (!bk.overlapsOverlay && !bk.overlapsWater && (!bk.nearLargeObject || bk.recoveredFromP8Split) &&
				(bk.circularity >= static_cast<float>(0.5 * kLargeBallMinCircularity) || StreakIsMotionBlur(bk)) &&
				EffectiveMotionBlurSnr(bk) >= static_cast<float>(kIsolatedWakeSigma))
				++openAirNonThinStormCount;
			if (!blobUsed[k] && isBallLikeBirth(bk))
				++unassocBallLikeCount;
		}
		const uint32_t stormCeiling = StormCeilingFor(cfg);
		const bool prioritizeBalls = (unassocBallLikeCount >= 1u && openAirNonThinStormCount <= stormCeiling);
		if (unassocBallLikeCount >= 1u && openAirNonThinStormCount > stormCeiling)
			++stormSuppressed_;

		uint32_t suppressed = 0;
		const uint32_t capTracks = std::min(std::max(cfg.maxTracks, 1u), kMaxTracksHardCap);   // VPV-FALLBACK none: config clamp; refused births are counted (birthsRefusedCap)
		const uint32_t liveBirthCap = std::min(kMaxTracksHardCap, capTracks * 2u);
		bool birthCapHit = false;
		// Reserve internal slots up to kMaxTracksHardCap so tentative seeds do not starve valid tracks.
		const int numPasses = prioritizeBalls ? 2 : 1;
		for (int pass = 0; pass < numPasses && !birthCapHit; ++pass)
		{
			const bool wantBallLike = (pass == 0);
			for (uint32_t k = 0; k < blobCount; ++k)
			{
				if (blobUsed[k])
					continue;
				const BlobCandidate& b = curObs.blobs[k];
				if (prioritizeBalls && (isBallLikeBirth(b) != wantBallLike))
					continue;
				if (cfg.enableHotspotAutoMask && IsHotspotSuppressed(b.cx, b.cy, curObs.picture))
				{
					++suppressed;
					continue;
				}

				int freeSlot = -1;
				uint32_t liveCount = 0;
				for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
				{
					if (tracks_[i].active)
						++liveCount;
					else if (freeSlot < 0)
						freeSlot = static_cast<int>(i);
				}
				// VPV-FALLBACK none: births refused at the live-track cap are counted (Diagnostics::birthsRefusedCap, FormatStatus)
				if (freeSlot < 0 || liveCount >= liveBirthCap)
				{
					++lastBirthsRefused_;
					birthCapHit = true;
					break;
				}

				TrackRecord& nt = tracks_[freeSlot];
				nt = TrackRecord{};
				nt.id = nextTrackId_++;
				nt.active = true;
				nt.confirmed = false;
				nt.priorMatched = (SessionPriorBonus(cfg, b) > 0.0);
				nt.polarity = b.polarity;
				nt.emaFlux = static_cast<double>(b.flux);
				nt.emaRadiusPx = static_cast<double>(b.radiusPx);
				nt.lastBgLuma = static_cast<double>(b.meanBgLuma);
				if (b.hasChroma)
				{
					nt.emaCb = static_cast<double>(b.cbContrast);
					nt.emaCr = static_cast<double>(b.crContrast);
					nt.emaChromaFlux = static_cast<double>(b.chromaFlux);
					nt.hasChroma = true;
				}
				nt.historyCount = 1;
				nt.history[0].frameIndex = curObs.frameIndex;
				nt.history[0].timestampSec = curObs.timestampSec;
				nt.history[0].dtFromPrevSec = curObs.dtFromPrevSec;
				nt.history[0].blob = b;
				nt.history[0].nis = 0.0;
				nt.history[0].crossingAmbiguous = false;
				nt.history[0].valid = true;
				const double sprtA = WaldSprtConfirmBound();
				const double sprtB = WaldSprtRejectBound();
				const double seedChromaSnr = (b.hasChroma && b.chromaSigma > 1e-6f)
					? (std::hypot(static_cast<double>(b.cbContrast), static_cast<double>(b.crContrast)) / static_cast<double>(b.chromaSigma))
					: 0.0;
				const double seedSnr = (std::min)(8.0, (std::max)(0.0, (std::max)(static_cast<double>(b.intSnr), seedChromaSnr)));
				const double seedLlr = 0.25 * (seedSnr * seedSnr - cfg.growSigma * cfg.growSigma);
				nt.sprtLlr = (std::max)(sprtB, (std::min)(sprtA / static_cast<double>(kTentativeConfirmationFrames), seedLlr));
			}
		}
		lastHotspotSuppressed_ = suppressed;
		ring_[latestSlot].frameHotspotSuppressed = lastHotspotSuppressed_;
		ring_[latestSlot].frameBirthsRefused = lastBirthsRefused_;
		ring_[latestSlot].frameTemplateRejected = lastTemplateRejected_;
		ring_[latestSlot].frameBounceAssociations = lastBounceAssociations_;
		ring_[latestSlot].frameSprtOccludedCoasts = lastSprtOccludedCoasts_;
	}

	// Recovers sharp bounce / strike Impulse tracks that momentarily broke across the vertex:
	// stitches a coasting incoming track (>= 2 pts) with an outgoing track (>= 2 pts) when their
	// combined window passes exact Impulse WLS + energy/contact consistency + appearance match.
	void TrajectoryTracker::AttemptImpulseStitching(const Config& cfg, int latestSlot)
	{
		const FrameObservation& curObs = ring_[latestSlot];
		const double curCx = curObs.picture.Empty() ? 0.0 : curObs.picture.CentreX();
		const double curCy = curObs.picture.Empty() ? 0.0 : curObs.picture.CentreY();

		for (uint32_t i = 0; i < kMaxTracksHardCap; ++i)
		{
			TrackRecord& inTrk = tracks_[i];
			if (!inTrk.active || inTrk.historyCount < 2 || inTrk.coastFrames == 0)
				continue;
			const TrackPoint& inLast = inTrk.history[inTrk.historyCount - 1];

			for (uint32_t j = 0; j < kMaxTracksHardCap; ++j)
			{
				if (i == j)
					continue;
				TrackRecord& outTrk = tracks_[j];
				if (!outTrk.active || outTrk.historyCount < 2 || outTrk.coastFrames > 0)
					continue;
				const TrackPoint& outFirst = outTrk.history[0];
				if (outFirst.frameIndex <= inLast.frameIndex)
					continue;
				if (inTrk.confirmed && curObs.dtFromPrevSec > 0.0)
				{
					const uint64_t occCap = static_cast<uint64_t>(
						FramesForSeconds(kOcclusionCoastSec, curObs.dtFromPrevSec, 1u, static_cast<uint32_t>(kWindowBackMax)));
					const uint64_t maxGap = std::max<uint64_t>(2u, occCap + 1u);
					const double gapSec = outFirst.timestampSec - inLast.timestampSec;
					if (outFirst.frameIndex > inLast.frameIndex + maxGap ||
						gapSec > kOcclusionCoastSec + curObs.dtFromPrevSec + 1e-6)
						continue;
				}
				else if (outFirst.frameIndex > inLast.frameIndex + 2)
				{
					continue;
				}

				// Appearance compatibility check (polarity, luma/chroma flux, radius).
				// Det-M1: Respect enableConfirmedPolarityRelax / background-crossing polarity flip for confirmed tracks.
				bool stitchPolarityFlip = false;
				if (inTrk.polarity != 0 && outTrk.polarity != 0 && inTrk.polarity != outTrk.polarity)
				{
					const double bgShift = std::fabs(static_cast<double>(outFirst.blob.meanBgLuma) - inTrk.lastBgLuma);
					const double avgContrast = std::fabs(inTrk.emaFlux) / std::fmax(1.0, static_cast<double>(inLast.blob.areaHalfPx));
					const bool bgCrossed = (bgShift > 0.5 * avgContrast);
					if (inTrk.confirmed && (cfg.enableConfirmedPolarityRelax || bgCrossed))
					{
						stitchPolarityFlip = true;
					}
					else
					{
						continue;
					}
				}
				if (!stitchPolarityFlip && inTrk.polarity != 0 && outTrk.polarity != 0)
				{
					const double fluxRatio = std::fabs(inTrk.emaFlux) / std::fmax(1e-6, std::fabs(outTrk.emaFlux));
					if (fluxRatio < 0.25 || fluxRatio > 4.0)
						continue;
				}
				else if (!stitchPolarityFlip && inTrk.hasChroma && outTrk.hasChroma && inTrk.emaChromaFlux > 1e-6 && outTrk.emaChromaFlux > 1e-6)
				{
					const double fluxRatio = inTrk.emaChromaFlux / outTrk.emaChromaFlux;
					if (fluxRatio < 0.25 || fluxRatio > 4.0)
						continue;
				}
				if (std::fabs(inTrk.emaRadiusPx - outTrk.emaRadiusPx) > std::fmax(2.0, 0.5 * inTrk.emaRadiusPx))
					continue;

				// Build combined stabilized window in curObs coordinates.
				WindowSample combined[kWindowRingCapacity];
				int combCount = 0;
				auto appendTrackPts = [&](const TrackRecord& tr) -> bool
				{
					for (int h = 0; h < tr.historyCount && combCount < kWindowRingCapacity; ++h)
					{
						const TrackPoint& pt = tr.history[h];
						CameraModel::Params hToCur;
						double camVar = 0.0;
						if (!ComposeHomographyBetween(pt.frameIndex, curObs.frameIndex, hToCur, camVar))
							return false;
						const int rSlot = FindRingSlot(pt.frameIndex);
						const double pCx = (rSlot >= 0 && !ring_[rSlot].picture.Empty()) ? ring_[rSlot].picture.CentreX() : curCx;
						const double pCy = (rSlot >= 0 && !ring_[rSlot].picture.Empty()) ? ring_[rSlot].picture.CentreY() : curCy;
						double mx = 0.0, my = 0.0;
						if (!ApplyHomographyGuarded(hToCur, pt.blob.cx - pCx, pt.blob.cy - pCy, mx, my))
							return false;
						WindowSample& ws = combined[combCount++];
						ws.tauSec = pt.timestampSec - curObs.timestampSec;
						ws.dtStepSec = pt.dtFromPrevSec;
						ws.x = mx + curCx;
						ws.y = my + curCy;
						const double sig = CramerRaoCentroidSigmaPx(pt.blob);
						ws.covXX = sig * sig + camVar;
						ws.covXY = 0.0;
						ws.covYY = sig * sig + camVar;
						double jac[4];
						HomographyJacobian(hToCur, pt.blob.cx - pCx, pt.blob.cy - pCy, jac);
						const double ex0 = std::cos(static_cast<double>(pt.blob.streakAngleRad));
						const double ey0 = std::sin(static_cast<double>(pt.blob.streakAngleRad));
						double ex = jac[0] * ex0 + jac[1] * ey0;
						double ey = jac[2] * ex0 + jac[3] * ey0;
						const double eNorm = std::hypot(ex, ey);
						if (eNorm > 1e-6) { ex /= eNorm; ey /= eNorm; } else { ex = 1.0; ey = 0.0; }
						ws.radiusPx = pt.blob.radiusPx;
						ws.streakLenPx = pt.blob.streakLenPx;
						ws.streakDirX = ex;
						ws.streakDirY = ey;
						ws.intSnr = pt.blob.intSnr;
						ws.overlapsMask = pt.blob.overlapsOverlay || pt.blob.overlapsWater;
						ws.nearLargeObject = pt.blob.nearLargeObject;
						ws.nearObjectContact = pt.blob.nearObjectContact;
						if (rSlot >= 0 && rSlot < ringCount_ && ring_[rSlot].camPrevUsable && pt.dtFromPrevSec > 1e-6)
						{
							bool invOk = false;
							const CameraModel::Params camInv = InvertHomography(ring_[rSlot].camPrevToCur, &invOk);
							if (invOk)
							{
								const double relX = pt.blob.cx - pCx;
								const double relY = pt.blob.cy - pCy;
								double prevRelX = 0.0, prevRelY = 0.0;
								if (ApplyHomographyGuarded(camInv, relX, relY, prevRelX, prevRelY))
								{
									const double rawCamVx = -(prevRelX - relX) / pt.dtFromPrevSec;
									const double rawCamVy = -(prevRelY - relY) / pt.dtFromPrevSec;
									ws.camVxSec = jac[0] * rawCamVx + jac[1] * rawCamVy;
									ws.camVySec = jac[2] * rawCamVx + jac[3] * rawCamVy;
									ws.hasCamFlow = CameraModel::IsFiniteBits(ws.camVxSec) && CameraModel::IsFiniteBits(ws.camVySec);
								}
							}
						}
					}
					return true;
				};

				if (!appendTrackPts(inTrk) || !appendTrackPts(outTrk) || combCount < 4)
					continue;
				if (!(curObs.dtFromPrevSec > 0.0))
					continue;   // M4: the measured pair duration only

				const TrajectoryClassification cls = ClassifyTrajectoryWindow(
					cfg, combined, combCount, curObs.dtFromPrevSec, curObs.picture);
				if (cls.type == TrajectoryType::Impulse && cls.hasImpulse)
				{
					// Stitch outTrk onto inTrk while preserving inTrk's persistent ID!
					for (int h = 0; h < outTrk.historyCount; ++h)
					{
						if (inTrk.historyCount >= kWindowRingCapacity)
						{
							for (int s = 0; s < kWindowRingCapacity - 1; ++s)
								inTrk.history[s] = inTrk.history[s + 1];
							inTrk.historyCount = kWindowRingCapacity - 1;
						}
						TrackPoint appended = outTrk.history[h];
						if (h == 0 && stitchPolarityFlip)
							appended.polarityFlipped = true;
						inTrk.history[inTrk.historyCount++] = appended;
					}
					inTrk.coastFrames = 0;
					inTrk.coastElapsedSec = 0.0;
					inTrk.occludedByP8 = false;
					inTrk.occludedCoastFrames = 0;
					inTrk.lastType = TrajectoryType::Impulse;
					inTrk.confirmed = true;
					const double sprtA = WaldSprtConfirmBound();
					inTrk.sprtLlr = (std::min)(sprtA, (std::max)(inTrk.sprtLlr, 0.0) + (std::max)(outTrk.sprtLlr, 0.0));
					if (inTrk.sprtLlr >= sprtA || outTrk.sprtConfirmedOnce)
						inTrk.sprtConfirmedOnce = true;
					if (outTrk.polarity != 0)
						inTrk.polarity = outTrk.polarity;
					inTrk.emaRadiusPx = outTrk.emaRadiusPx;
					inTrk.emaFlux = outTrk.emaFlux;
					inTrk.lastBgLuma = outTrk.lastBgLuma;
					if (outTrk.hasChroma)
					{
						inTrk.emaCb = outTrk.emaCb;
						inTrk.emaCr = outTrk.emaCr;
						inTrk.emaChromaFlux = outTrk.emaChromaFlux;
						inTrk.hasChroma = true;
					}
					if (outTrk.templateVerified)
						inTrk.templateVerified = true;
					if (stitchPolarityFlip)
					{
						inTrk.polarityFlipSurvived = true;
						inTrk.polarityFlipStitched = true;
					}
					UpdateTrackFittedStateFromClassification(
						combined, combCount, cls, curObs.frameIndex, curObs.timestampSec, curObs.dtFromPrevSec, inTrk);
					outTrk = TrackRecord{};
					break;
				}
			}
		}
	}

	bool TrajectoryTracker::ResolveAt(const Config& cfg, uint64_t targetFrameIndex, FastObjectTrackSet& outSet)
	{
		const int targetSlot = FindRingSlot(targetFrameIndex);
		if (targetSlot < 0)
			return false;

		const FrameObservation& targetObs = ring_[targetSlot];
		if (targetObs.cameraBridgeOnly)
			return false;
		// Audit H1: look-ahead means an OBSERVED later frame (not a camera-only bridge, not a zero-duration repeat).
		bool hasLookAhead = false;
		for (int s = targetSlot + 1; s < ringCount_; ++s)
		{
			if (!ring_[s].cameraBridgeOnly && std::isfinite(ring_[s].dtFromPrevSec) && ring_[s].dtFromPrevSec > 0.0)
			{
				hasLookAhead = true;
				break;
			}
		}
		const bool causalMode = !hasLookAhead || targetObs.causalMode;
		const double targetCx = targetObs.picture.Empty() ? 0.0 : targetObs.picture.CentreX();
		const double targetCy = targetObs.picture.Empty() ? 0.0 : targetObs.picture.CentreY();

		// Inter-frame duration for pair (t, t+1): exact if t+1 is in ring, else fallback to dtFromPrevSec.
		double pairSeconds = (std::isfinite(targetObs.dtFromPrevSec) && targetObs.dtFromPrevSec > 0.0)
			? targetObs.dtFromPrevSec : 0.0;
		if (targetSlot + 1 < ringCount_ &&
			std::isfinite(ring_[targetSlot + 1].dtFromPrevSec) &&
			ring_[targetSlot + 1].dtFromPrevSec > 0.0)
		{
			pairSeconds = ring_[targetSlot + 1].dtFromPrevSec;
		}
		if (!(std::isfinite(pairSeconds) && pairSeconds > 0.0))
		{
			// M4 (vp-general-not-fixed): no measured pair duration -> abstain visibly; never assume 1/60 s.
			outSet.count = 0;
			outSet.abstainReason |= AbstainReason::UnknownPairDuration;
			return false;
		}
		// M4: look-back span in seconds from the measured duration, capped by the ring (kWindowBackMax frames); the relock
		// extension adds the occlusion coast span the same way.
		const uint64_t backSpanFrames = FramesForSeconds(kWindowBackSec, pairSeconds, 2u, static_cast<uint32_t>(kWindowBackMax));
		const uint64_t relockExtraFrames = FramesForSeconds(kOcclusionCoastSec, pairSeconds, 1u, static_cast<uint32_t>(kWindowBackMax));

		outSet.count = 0;
		outSet.diag.causalMode = causalMode;
		outSet.diag.chromaUsed = targetObs.chromaUsed;
		outSet.diag.usedCameraFallback = targetObs.usedCameraFallback;
		const bool isLatestTarget = (targetFrameIndex == latestFrameIndex_);
		outSet.diag.hotspotSuppressedBlobs = isLatestTarget ? lastHotspotSuppressed_ : targetObs.frameHotspotSuppressed;
		outSet.diag.birthsRefusedCap = isLatestTarget ? lastBirthsRefused_ : targetObs.frameBirthsRefused;
		if (causalMode)
			outSet.abstainReason |= AbstainReason::CausalNoLookAhead;

		const bool applyClutterEffects = !ring_[targetSlot].resolveClutterEffectsApplied;
		const bool applyPriorEffects = !ring_[targetSlot].resolvePriorEffectsApplied;
		bool clutterEffectAppliedThisCall = false;
		uint32_t targetBounceAssocs = 0u;
		const uint32_t maxOutTracks = std::min(std::max(cfg.maxTracks, 1u), kMaxTracksHardCap);   // VPV-FALLBACK none: tracks beyond it are counted (tracksDroppedCap)
		uint32_t outSrcTrackIdx[kMaxTracksHardCap] = {};

		for (uint32_t ti = 0; ti < kMaxTracksHardCap; ++ti)
		{
			const TrackRecord& trk = tracks_[ti];
			if (!trk.active || trk.historyCount <= 0)
				continue;

			// Map track's window points within [target - W_b, target + W_a] into frame t's stabilized plane.
			// M7-2 / M7-AUD-M2: If a confirmed track just re-acquired after a P8 occlusion coast, keep the
			// extended look-back span (kWindowBackMax + the kOcclusionCoastSec frames, capped by ring availability)
			// active across [relockFrameIndex, relockFrameIndex + 2] so causal Ballistic/LinearGlide tracks
			// never blink out on relock + 1 while keeping kOcclusionRelock strictly on relockFrameIndex.
			const bool isRelockAtTarget = (trk.confirmed && trk.hasRelockFrame && trk.relockFrameIndex == targetFrameIndex);
			const bool extendRelockWindow = (trk.confirmed && trk.hasRelockFrame &&
				targetFrameIndex >= trk.relockFrameIndex &&
				targetFrameIndex <= trk.relockFrameIndex + 2u);
			const uint64_t backSpan = extendRelockWindow ? (backSpanFrames + relockExtraFrames) : backSpanFrames;

			WindowSample win[kWindowRingCapacity];
			int winHistIdx[kWindowRingCapacity] = {};
			int winCount = 0;
			int targetPtIdx = -1;
			uint64_t lastSeenFrameAtOrBeforeTarget = 0;
			bool hasAtOrBeforeTarget = false;
			bool hasAfterTarget = false;   // H1: the track itself was measured after t (its t -> t+1 vector is then not extrapolated)

			for (int h = 0; h < trk.historyCount; ++h)
			{
				const TrackPoint& pt = trk.history[h];
				if (pt.frameIndex + backSpan < targetFrameIndex)
					continue;
				if (pt.frameIndex > targetFrameIndex + static_cast<uint64_t>(kWindowAheadMax))
					continue;

				CameraModel::Params hToTarget;
				double camVar = 0.0;
				if (!ComposeHomographyBetween(pt.frameIndex, targetFrameIndex, hToTarget, camVar))
					continue;

				const int pSlot = FindRingSlot(pt.frameIndex);
				const double pCx = (pSlot >= 0 && !ring_[pSlot].picture.Empty()) ? ring_[pSlot].picture.CentreX() : targetCx;
				const double pCy = (pSlot >= 0 && !ring_[pSlot].picture.Empty()) ? ring_[pSlot].picture.CentreY() : targetCy;

				const double relX = static_cast<double>(pt.blob.cx) - pCx;
				const double relY = static_cast<double>(pt.blob.cy) - pCy;
				double mx = 0.0, my = 0.0;
				if (!ApplyHomographyGuarded(hToTarget, relX, relY, mx, my))
					continue;

				double jac[4];
				HomographyJacobian(hToTarget, relX, relY, jac);
				// Transform streak unit axis through local Jacobian.
				const double ex0 = std::cos(static_cast<double>(pt.blob.streakAngleRad));
				const double ey0 = std::sin(static_cast<double>(pt.blob.streakAngleRad));
				double ex = jac[0] * ex0 + jac[1] * ey0;
				double ey = jac[2] * ex0 + jac[3] * ey0;
				const double eNorm = std::sqrt(ex * ex + ey * ey);
				if (eNorm > 1e-6)
				{
					ex /= eNorm;
					ey /= eNorm;
				}
				else
				{
					ex = 1.0;
					ey = 0.0;
				}

				// Propagated measurement covariance R_k = sigma_cent^2 * I + J_H * (camVar * I) * J_H^T (+ 1D lens axis variance if corroborated).
				const double sigCent = CramerRaoCentroidSigmaPx(pt.blob);
				const double c2 = sigCent * sigCent;
				double rXX = c2 + camVar * (jac[0] * jac[0] + jac[1] * jac[1]);
				double rXY = camVar * (jac[0] * jac[2] + jac[1] * jac[3]);
				double rYY = c2 + camVar * (jac[2] * jac[2] + jac[3] * jac[3]);
				if (pt.lensCorroborated && pt.lensVarPx2 > 0.0 && (trk.confirmed || pt.nvofSupported))
				{
					const double lax = jac[0] * pt.lensAxisX + jac[1] * pt.lensAxisY;
					const double lay = jac[2] * pt.lensAxisX + jac[3] * pt.lensAxisY;
					rXX += pt.lensVarPx2 * lax * lax;
					rXY += pt.lensVarPx2 * lax * lay;
					rYY += pt.lensVarPx2 * lay * lay;
				}

				WindowSample& ws = win[winCount];
				ws.tauSec = pt.timestampSec - targetObs.timestampSec;
				ws.dtStepSec = pt.dtFromPrevSec;
				ws.x = mx + targetCx;
				ws.y = my + targetCy;
				ws.covXX = rXX;
				ws.covXY = rXY;
				ws.covYY = rYY;
				ws.radiusPx = static_cast<double>(pt.blob.radiusPx);
				ws.streakLenPx = static_cast<double>(pt.blob.streakLenPx);
				ws.streakDirX = ex;
				ws.streakDirY = ey;
				ws.intSnr = static_cast<double>(pt.blob.intSnr);
				ws.overlapsMask = pt.blob.overlapsOverlay || pt.blob.overlapsWater;
				ws.nearLargeObject = pt.blob.nearLargeObject;
				ws.nearObjectContact = pt.blob.nearObjectContact;
				if (pSlot >= 0 && ring_[pSlot].camPrevUsable && pt.dtFromPrevSec > 1e-6)
				{
					bool invOk = false;
					const CameraModel::Params camInv = InvertHomography(ring_[pSlot].camPrevToCur, &invOk);
					if (invOk)
					{
						double prevRelX = 0.0, prevRelY = 0.0;
						if (ApplyHomographyGuarded(camInv, relX, relY, prevRelX, prevRelY))
						{
							const double cVx = -(prevRelX - relX) / pt.dtFromPrevSec;
							const double cVy = -(prevRelY - relY) / pt.dtFromPrevSec;
							ws.camVxSec = jac[0] * cVx + jac[1] * cVy;
							ws.camVySec = jac[2] * cVx + jac[3] * cVy;
							ws.hasCamFlow = CameraModel::IsFiniteBits(ws.camVxSec) && CameraModel::IsFiniteBits(ws.camVySec);
						}
					}
				}
				winHistIdx[winCount] = h;

				if (pt.frameIndex == targetFrameIndex)
					targetPtIdx = h;
				if (pt.frameIndex > targetFrameIndex)
					hasAfterTarget = true;
				if (pt.frameIndex <= targetFrameIndex)
				{
					hasAtOrBeforeTarget = true;
					lastSeenFrameAtOrBeforeTarget = pt.frameIndex;
				}
				++winCount;
			}

			// Ignore tracks that haven't started by targetFrameIndex.
			if (!hasAtOrBeforeTarget)
				continue;

			// Is the track currently occluded/coasting at targetFrameIndex?
			const bool isCoastingAtTarget = (targetPtIdx < 0 && lastSeenFrameAtOrBeforeTarget < targetFrameIndex);

			TrajectoryClassification cls;
			bool fastTwoFrameBirth = false;
			bool corroboratedSharpBirth = false;
			if (winCount == 2)
			{
				// M7-3 + Det-M1: Overdetermined 2-frame high-SNR streak-aligned OR NVOF+template corroborated sharp-ball birth.
				// Never coast a 2-frame birth and never promote trk.confirmed until >= 3 frames pass BIC.
				if (isCoastingAtTarget || targetPtIdx < 0 ||
					!TryFastTwoFrameStreakBirth(
						cfg,
						win[0], win[1],
						trk.history[winHistIdx[0]].blob,
						trk.history[winHistIdx[1]].blob,
						trk.history[winHistIdx[1]].templateVerified,
						targetObs.camSigmaPx,
						pairSeconds,
						targetObs.picture,
						cls,
						corroboratedSharpBirth))
				{
					continue;
				}
				fastTwoFrameBirth = true;
				if (corroboratedSharpBirth)
					++outSet.diag.corroboratedTwoFrameBirths;
			}
			else if (winCount < 3)
			{
				continue;
			}
			else
			{
				cls = ClassifyTrajectoryWindow(cfg, win, winCount, pairSeconds, targetObs.picture);

				int nvofBallHits = 0;
				bool hasBallCorroboration = trk.polarityFlipSurvived;
				for (int w = 0; w < winCount; ++w)
				{
					const TrackPoint& hpt = trk.history[winHistIdx[w]];
					if (hpt.nvofSupported)
						++nvofBallHits;
					if (hpt.blob.recoveredFromP8Split || hpt.blob.largeNearBallGated)
						hasBallCorroboration = true;
				}
				if (nvofBallHits >= 1)
					hasBallCorroboration = true;
				const bool strongNvofBall = (nvofBallHits * 2 >= winCount && nvofBallHits >= 2);
				const bool epipolarParallax = (cls.type != TrajectoryType::Clutter) &&
					IsCameraEpipolarParallax(cfg, targetObs, cls, win, winCount, pairSeconds, strongNvofBall || hasBallCorroboration);
				if (epipolarParallax)
				{
					cls.type = TrajectoryType::Clutter;
					++outSet.diag.epipolarParallaxRejected;
				}

				if (cls.type == TrajectoryType::Clutter)
				{
					++outSet.diag.clutterRejected;
					if (applyClutterEffects && cfg.enableHotspotAutoMask &&
						(cls.rejectedStationary || cls.rejectedOscillatory || cls.rejectedIncoherent))
					{
						clutterEffectAppliedThisCall = true;
						const float picW = static_cast<float>(targetObs.picture.Width());
						const float picH = static_cast<float>(targetObs.picture.Height());
						// FO-12: Stamp at most +1.0 per overlapped cell per rejected track on resolved frame t
						// (using the target-frame sample, or nearest tauSec == 0 when coasting at target).
						int heatW = 0;
						double bestAbsTau = std::fabs(win[0].tauSec);
						for (int w = 0; w < winCount; ++w)
						{
							if (targetPtIdx >= 0 && winHistIdx[w] == targetPtIdx)
							{
								heatW = w;
								break;
							}
							const double absTau = std::fabs(win[w].tauSec);
							if (absTau < bestAbsTau)
							{
								bestAbsTau = absTau;
								heatW = w;
							}
						}
						if (!targetObs.picture.Empty() && picW > 0.0f && picH > 0.0f)
						{
							const float r = static_cast<float>(std::fmax(0.0, win[heatW].radiusPx));
							const float cx = static_cast<float>(win[heatW].x);
							const float cy = static_cast<float>(win[heatW].y);
							if (std::isfinite(cx) && std::isfinite(cy) && std::isfinite(r))
							{
								const float picLeft = static_cast<float>(targetObs.picture.left);
								const float picRight = static_cast<float>(targetObs.picture.right);
								const float picTop = static_cast<float>(targetObs.picture.top);
								const float picBottom = static_cast<float>(targetObs.picture.bottom);
								if (!(cx + r < picLeft || cx - r >= picRight || cy + r < picTop || cy - r >= picBottom))
								{
									const float maxGx = static_cast<float>(kHotspotGridW - 1);
									const float maxGy = static_cast<float>(kHotspotGridH - 1);
									const float fgx0 = std::fmin(std::fmax(std::floor(((cx - r) - picLeft) / picW * static_cast<float>(kHotspotGridW)), 0.0f), maxGx);
									const float fgx1 = std::fmin(std::fmax(std::floor(((cx + r) - picLeft) / picW * static_cast<float>(kHotspotGridW)), 0.0f), maxGx);
									const float fgy0 = std::fmin(std::fmax(std::floor(((cy - r) - picTop) / picH * static_cast<float>(kHotspotGridH)), 0.0f), maxGy);
									const float fgy1 = std::fmin(std::fmax(std::floor(((cy + r) - picTop) / picH * static_cast<float>(kHotspotGridH)), 0.0f), maxGy);
									const int gx0 = static_cast<int>(fgx0);
									const int gx1 = static_cast<int>(fgx1);
									const int gy0 = static_cast<int>(fgy0);
									const int gy1 = static_cast<int>(fgy1);
									for (int gy = gy0; gy <= gy1; ++gy)
										for (int gx = gx0; gx <= gx1; ++gx)
											hotspotHeat_[gy * kHotspotGridW + gx] = std::fmin(
												hotspotHeat_[gy * kHotspotGridW + gx] + 1.0f, kHotspotMaxHeat);
								}
							}
						}
						else
						{
							AddHotspotHeat(static_cast<float>(win[heatW].x), static_cast<float>(win[heatW].y), targetObs.picture, 1.0f);
						}
					}
					continue;
				}

				if (!trk.confirmed)
					continue;
			}

			// Transform stabilized next position p(pairSeconds) from frame t back into frame t+1 image coords!
			// Notice: in frame t's stabilized plane, the object moves from p0 to p1 = p0 + nextDisp.
			// In raw image coordinates of frame t+1, that point appears at H_{t -> t+1}(p1), so the raw
			// image-plane motion vector from frame t to frame t+1 is H_{t -> t+1}(p1) - p0!
			double rawVx = cls.nextDispX;
			double rawVy = cls.nextDispY;
			if (targetSlot + 1 < ringCount_ && ring_[targetSlot + 1].camPrevUsable)
			{
				const FrameObservation& nextObs = ring_[targetSlot + 1];
				const double nextCx = nextObs.picture.Empty() ? targetCx : nextObs.picture.CentreX();
				const double nextCy = nextObs.picture.Empty() ? targetCy : nextObs.picture.CentreY();
				const double p1xStab = cls.p0x + cls.nextDispX;
				const double p1yStab = cls.p0y + cls.nextDispY;
				double p1ImgX = 0.0, p1ImgY = 0.0;
				if (ApplyHomographyGuarded(nextObs.camPrevToCur, p1xStab - targetCx, p1yStab - targetCy, p1ImgX, p1ImgY))
				{
					rawVx = (p1ImgX + nextCx) - cls.p0x;
					rawVy = (p1ImgY + nextCy) - cls.p0y;
				}
			}
			else if (targetObs.camPrevUsable)
			{
				// Causal mode (no t+1 camera yet): predict camera displacement from H_{t-1 -> t}.
				const double p1xStab = cls.p0x + cls.nextDispX;
				const double p1yStab = cls.p0y + cls.nextDispY;
				double p1ImgX = 0.0, p1ImgY = 0.0;
				if (ApplyHomographyGuarded(targetObs.camPrevToCur, p1xStab - targetCx, p1yStab - targetCy, p1ImgX, p1ImgY))
				{
					rawVx = (p1ImgX + targetCx) - cls.p0x;
					rawVy = (p1ImgY + targetCy) - cls.p0y;
				}
			}

			// Derived confidence (spec C.3):
			// c = clamp(snrFactor * g_NIS * g_blur * g_age * h_agree, 0, 1).
			// Combine target-frame NIS with normalized window goodness-of-fit (2-DOF equivalent) so 2-point birth
			// frames (where targetNis == 0 before velocity exists) still reflect the multi-frame trajectory chi^2.
			// When a confirmed two-leg Impulse fit places the bounce discontinuity inside the causal association
			// predictor stencil feeding targetPtIdx (spanning up to 3 prior history points for parabolic Ballistic
			// prediction, or the latest 3 history points when coasting after a bounce), the causal association NIS
			// straddled the velocity discontinuity and is physically invalid; use the two-leg Impulse window fit directly.
			const int nisPtIdx = (targetPtIdx >= 0) ? targetPtIdx : (trk.historyCount - 1);
			const double stencilTauSec = (trk.historyCount >= 1)
				? (trk.history[std::max(0, nisPtIdx - 3)].timestampSec - targetObs.timestampSec)
				: -std::fmax(targetObs.dtFromPrevSec, pairSeconds);
			const bool postImpulseJump = (cls.type == TrajectoryType::Impulse && cls.hasImpulse &&
				cls.impulseTauSec <= 0.0 && cls.impulseTauSec >= stencilTauSec - 1e-6);
			const double targetNis = postImpulseJump
				? 0.0
				: ((targetPtIdx >= 0) ? trk.history[targetPtIdx].nis : trk.lastNis);
			const int fitRemDof = 2 * winCount - cls.modelDof;
			const double windowNisDof2 = (fitRemDof >= 1) ? (2.0 * cls.chi2 / static_cast<double>(fitRemDof)) : 0.0;
			const double effNis = std::fmax(targetNis, windowNisDof2);
			const bool targetCrossing = (targetPtIdx >= 0) ? trk.history[targetPtIdx].crossingAmbiguous : false;
			const double gNis = std::exp(-std::fmax(0.0, effNis - 2.0) / 4.0);
			const double gAge = std::fmin(1.0, static_cast<double>(winCount) / 3.0);
			const double gBlur = cls.blurAlignFactor;
			const double obsIntSnr = (targetPtIdx >= 0) ? static_cast<double>(trk.history[targetPtIdx].blob.intSnr) : 6.0;
			// On newly promoted 2/3-frame births with large per-frame jump (d > 4*r), apply the exact Gaussian
			// Bonferroni spatial-trial SNR floor sqrt(growSigma^2 + 2*ln(1 + d/max(r,2))) so marginal low-SNR
			// cross-frame clutter pairs demote to Uncertain while genuine high-SNR fast serves/slapshots lock Valid.
			double effGrowSigma = cfg.growSigma;
			if (winCount == 2 || winCount == 3)
			{
				const double stepDisp = std::hypot(cls.nextDispX, cls.nextDispY);
				const double rRef = std::fmax(2.0, cls.usedPerspectiveDepth ? cls.radiusAtZero : trk.emaRadiusPx);
				if (stepDisp > 4.0 * rRef)
					effGrowSigma = std::sqrt(cfg.growSigma * cfg.growSigma + 2.0 * std::log(1.0 + stepDisp / rRef));
			}
			const double snrMargin = std::fmin(1.0, std::fmax(0.0, 1.0 - effGrowSigma / std::fmax(effGrowSigma, obsIntSnr)));
			const float baseConfidence = static_cast<float>(std::fmin(1.0, std::fmax(0.0, snrMargin * gNis * gBlur * gAge)));

			if (outSet.count >= kMaxTracksHardCap)
			{
				++outSet.diag.tracksDroppedCap;   // visible: never a silent drop
				continue;
			}

			outSrcTrackIdx[outSet.count] = ti;
			FastObjectTrack& outTrk = outSet.tracks[outSet.count++];
			outTrk = FastObjectTrack{};
			outTrk.id = trk.id;
			outTrk.type = cls.type;
			outTrk.cx = static_cast<float>(cls.p0x);
			outTrk.cy = static_cast<float>(cls.p0y);
			outTrk.vx = static_cast<float>(rawVx);
			outTrk.vy = static_cast<float>(rawVy);
			outTrk.velXPerSec = static_cast<float>(cls.vxSec);
			outTrk.velYPerSec = static_cast<float>(cls.vySec);
			outTrk.ax = static_cast<float>(cls.axSec2);
			outTrk.ay = static_cast<float>(cls.aySec2);
			outTrk.pairSeconds = static_cast<float>(pairSeconds);
			outTrk.radiusPx = static_cast<float>(cls.usedPerspectiveDepth ? cls.radiusAtZero : trk.emaRadiusPx);
			outTrk.radiusRate = static_cast<float>(cls.radiusRatePerSec);
			outTrk.shutterEst = static_cast<float>(cls.shutterEst);
			outTrk.blurAlignFactor = static_cast<float>(cls.blurAlignFactor);
			outTrk.confidence = baseConfidence;
			outTrk.nis = static_cast<float>(effNis);
			outTrk.bicMargin = static_cast<float>(cls.bicMargin);
			outTrk.ageFrames = static_cast<uint32_t>(winCount);
			outTrk.coastFrames = isCoastingAtTarget ? static_cast<uint32_t>(targetFrameIndex - lastSeenFrameAtOrBeforeTarget) : 0u;

			if (causalMode)
				outTrk.flags |= TrackFlags::kCausalMode;
			if (cls.blurStretched)
				outTrk.flags |= TrackFlags::kBlurStretched;
			if (cls.usedPerspectiveDepth)
				outTrk.flags |= TrackFlags::kDepthPerspective;
			if (trk.hasChroma)
				outTrk.flags |= TrackFlags::kChromaAssisted;
			if (trk.hasChroma && (trk.polarity == 0 || (targetPtIdx >= 0 && trk.history[targetPtIdx].blob.polarity == 0)))
				outTrk.flags |= TrackFlags::kIsoLumaChroma;
			if (trk.priorMatched)
				outTrk.flags |= TrackFlags::kSessionPriorMatch;
			if (targetCrossing)
				outTrk.flags |= TrackFlags::kCrossingAmbiguity;
			if (targetObs.usedCameraFallback)
				outTrk.flags |= TrackFlags::kCameraFallback2Dof;
			if (isRelockAtTarget && !isCoastingAtTarget)
				outTrk.flags |= TrackFlags::kOcclusionRelock;
			if (fastTwoFrameBirth)
				outTrk.flags |= TrackFlags::kFastTwoFrameBirth;
			if (trk.templateVerified || (targetPtIdx >= 0 && trk.history[targetPtIdx].templateVerified))
				outTrk.flags |= TrackFlags::kTemplateVerified;
			if (trk.polarityFlipSurvived || (targetPtIdx >= 0 && trk.history[targetPtIdx].polarityFlipped))
				outTrk.flags |= TrackFlags::kPolarityFlipSurvived;
			if (trk.sprtConfirmedOnce)
				outTrk.flags |= TrackFlags::kSprtConfirmed;
			if (targetPtIdx >= 0 && trk.history[targetPtIdx].bounceRestitutionUsed)
			{
				outTrk.flags |= TrackFlags::kBounceRestitutionAssoc;
				++targetBounceAssocs;
			}
			if (targetPtIdx >= 0 && trk.history[targetPtIdx].usedLensTolerance)
				++outSet.diag.lensCorroboratedAssociations;
			if (trk.polarityFlipStitched)
				++outSet.diag.polarityFlipStitches;

			if (targetPtIdx >= 0)
			{
				const BlobCandidate& tb = trk.history[targetPtIdx].blob;
				if (tb.largeNearBallGated)
					outTrk.flags |= TrackFlags::kLargeNearBall;
				if (tb.recoveredFromP8Split)
					outTrk.flags |= TrackFlags::kRecoveredFromP8Split;
				outTrk.streakLenPx = tb.streakLenPx;
				outTrk.streakAngleRad = tb.streakAngleRad;
				outTrk.maskBox = tb.maskBox;
				for (int bi = 0; bi < 4; ++bi)
					outTrk.maskBits[bi] = tb.maskBits[bi];
				outTrk.hasMaskBits = tb.hasMaskBits;
			}
			else
			{
				const int rInt = std::max(1, static_cast<int>(std::ceil(outTrk.radiusPx)));
				outTrk.maskBox.left = static_cast<int>(std::floor(outTrk.cx)) - rInt;
				outTrk.maskBox.top = static_cast<int>(std::floor(outTrk.cy)) - rInt;
				outTrk.maskBox.right = static_cast<int>(std::ceil(outTrk.cx)) + rInt + 1;
				outTrk.maskBox.bottom = static_cast<int>(std::ceil(outTrk.cy)) + rInt + 1;
				outTrk.hasMaskBits = false;
			}

			// Impulse vertex bracketing check for pair (t, t+1).
			if (cls.type == TrajectoryType::Impulse && cls.hasImpulse &&
				std::isfinite(pairSeconds) && cls.impulseTauSec > 0.0 && cls.impulseTauSec < pairSeconds)
			{
				const double tauFrac = cls.impulseTauSec / pairSeconds;
				double impImgX = cls.impulseX;
				double impImgY = cls.impulseY;
				if (targetSlot + 1 < ringCount_ && ring_[targetSlot + 1].camPrevUsable)
				{
					const FrameObservation& nextObs = ring_[targetSlot + 1];
					const double nextCx = nextObs.picture.Empty() ? targetCx : nextObs.picture.CentreX();
					const double nextCy = nextObs.picture.Empty() ? targetCy : nextObs.picture.CentreY();
					double mappedX = 0.0, mappedY = 0.0;
					if (ApplyHomographyGuarded(nextObs.camPrevToCur, cls.impulseX - targetCx, cls.impulseY - targetCy, mappedX, mappedY))
					{
						const double endX = mappedX + nextCx;
						const double endY = mappedY + nextCy;
						impImgX = (1.0 - tauFrac) * cls.impulseX + tauFrac * endX;
						impImgY = (1.0 - tauFrac) * cls.impulseY + tauFrac * endY;
					}
				}
				outTrk.hasImpulse = true;
				outTrk.impulseTau = static_cast<float>(tauFrac);
				outTrk.impulseX = static_cast<float>(impImgX);
				outTrk.impulseY = static_cast<float>(impImgY);
				outTrk.flags |= TrackFlags::kImpulsePair;
			}

			// Endpoint t+1 (or post-impulse leg) shutter-capsule parameters for SampleObjectWarp & TD protection.
			outTrk.nextStreakLenPx = outTrk.streakLenPx;
			outTrk.nextStreakAngleRad = outTrk.streakAngleRad;
			outTrk.hasNextStreak = false;
			{
				int nextPtIdx = -1;
				for (int h = 0; h < trk.historyCount; ++h)
				{
					if (trk.history[h].valid && trk.history[h].frameIndex == targetFrameIndex + 1u)
					{
						nextPtIdx = h;
						break;
					}
				}
				if (nextPtIdx >= 0)
				{
					const BlobCandidate& nb = trk.history[nextPtIdx].blob;
					outTrk.nextStreakLenPx = nb.streakLenPx;
					outTrk.nextStreakAngleRad = nb.streakAngleRad;
					outTrk.hasNextStreak = true;
				}
				else if (outTrk.type == TrajectoryType::Impulse && cls.hasImpulse && pairSeconds > 1e-6)
				{
					double postSensorVx = cls.vPlusX;
					double postSensorVy = cls.vPlusY;
					if (targetSlot + 1 < ringCount_ && ring_[targetSlot + 1].camPrevUsable)
					{
						const FrameObservation& nextObs = ring_[targetSlot + 1];
						const double nextCx = nextObs.picture.Empty() ? targetCx : nextObs.picture.CentreX();
						const double nextCy = nextObs.picture.Empty() ? targetCy : nextObs.picture.CentreY();
						bool invNextOk = false;
						const CameraModel::Params invNext = InvertHomography(nextObs.camPrevToCur, &invNextOk);
						if (invNextOk)
						{
							const double endRelX = static_cast<double>(outTrk.cx + outTrk.vx) - nextCx;
							const double endRelY = static_cast<double>(outTrk.cy + outTrk.vy) - nextCy;
							double prevRelX = 0.0, prevRelY = 0.0;
							if (ApplyHomographyGuarded(invNext, endRelX, endRelY, prevRelX, prevRelY))
							{
								const double dtNext = (nextObs.dtFromPrevSec > 1e-6) ? nextObs.dtFromPrevSec : pairSeconds;
								postSensorVx += (endRelX - prevRelX) / dtNext;
								postSensorVy += (endRelY - prevRelY) / dtNext;
							}
						}
					}
					const double effShutter = (cls.shutterEst > 1e-3) ? cls.shutterEst : 0.5;
					outTrk.nextStreakLenPx = static_cast<float>(effShutter * std::hypot(postSensorVx, postSensorVy) * pairSeconds);
					outTrk.nextStreakAngleRad = static_cast<float>(std::atan2(postSensorVy, postSensorVx));
					outTrk.hasNextStreak = true;
				}
			}

			// Swept disocclusion capsule from frame t to frame t+1.
			outTrk.disocclusionCapsule.x0 = outTrk.cx;
			outTrk.disocclusionCapsule.y0 = outTrk.cy;
			outTrk.disocclusionCapsule.x1 = outTrk.cx + outTrk.vx;
			outTrk.disocclusionCapsule.y1 = outTrk.cy + outTrk.vy;
			outTrk.disocclusionCapsule.radiusPx = outTrk.radiusPx;

			// Audit H1 / vp-low-latency-vectors: the MEASURED backward displacement t-1 -> t (raw image coordinates of both frames).
			outTrk.positionMeasured = (targetPtIdx >= 0);
			if (targetPtIdx > 0 && targetFrameIndex > 0 &&
				trk.history[targetPtIdx - 1].frameIndex + 1u == targetFrameIndex)
			{
				const BlobCandidate& b1 = trk.history[targetPtIdx].blob;
				const BlobCandidate& b0 = trk.history[targetPtIdx - 1].blob;
				outTrk.backVx = b1.cx - b0.cx;
				outTrk.backVy = b1.cy - b0.cy;
				outTrk.hasBackVector = true;
			}

			// M2: 1-sigma position uncertainty at t. Measured: the propagated measurement covariance of the target sample.
			// Coasting: the cached WLS state's Gauss-Markov extrapolation over the coast time (position + velocity + acceleration).
			{
				double var = -1.0;
				for (int w = 0; w < winCount; ++w)
				{
					if (winHistIdx[w] == targetPtIdx && targetPtIdx >= 0)
					{
						var = 0.5 * (win[w].covXX + win[w].covYY);
						break;
					}
				}
				if (var < 0.0 && trk.hasFittedState)
				{
					const double dtc = std::fmax(0.0, targetObs.timestampSec - trk.fittedTimestampSec);
					var = trk.fittedPosVarPx2 + trk.fittedVelVarPx2PerSec2 * dtc * dtc +
						0.25 * trk.fittedAccVarPx2PerSec4 * dtc * dtc * dtc * dtc;
				}
				if (var < 0.0)
					var = static_cast<double>(outTrk.radiusPx) * static_cast<double>(outTrk.radiusPx);
				outTrk.posSigmaPx = static_cast<float>(std::sqrt(std::fmax(var, 0.0)));
			}

			// Initial validity state machine (spec C.3: Coasting & Uncertain emit ZERO vectors to consumers).
			// Audit H1: without look-ahead (no t+1 observation) the t -> t+1 vector is an extrapolation of the fitted model, so a
			// track that would be Valid is Predicted: consumers that need a measured vector never receive it (they require Valid).
			if (isCoastingAtTarget)
			{
				outTrk.state = ValidityState::Coasting;
				outTrk.confidence = 0.0f;
			}
			else if (targetCrossing || baseConfidence < cfg.minConfidence)
			{
				outTrk.state = ValidityState::Uncertain;
			}
			else if (causalMode || !hasAfterTarget)
			{
				outTrk.state = ValidityState::Predicted;
			}
			else
			{
				outTrk.state = ValidityState::Valid;
			}
		}

		// Wave-2 / FO-13: Collinear Co-Moving Periodic Lattice Rejection runs BEFORE pairwise crossing
		// so scrolling LED ticker trains are deleted before they can falsely demote nearby Valid balls to Uncertain.
		{
			auto isLatticeCandidate = [](const FastObjectTrack& t) -> bool {
				return t.type == TrajectoryType::LinearGlide &&
					t.positionMeasured &&
					(t.state == ValidityState::Valid || t.state == ValidityState::Predicted) &&
					t.ageFrames >= 3u &&
					std::isfinite(t.pairSeconds) && t.pairSeconds > 0.0f;
			};
			auto spanVelSigma = [](const FastObjectTrack& t) -> double {
				const double spanFrames = static_cast<double>(t.ageFrames > 1u ? (t.ageFrames - 1u) : 1u);
				const double spanSec = (std::max)(spanFrames * static_cast<double>(t.pairSeconds), 1e-4);
				return (kSqrt2 * (std::max)(1.0, static_cast<double>(t.posSigmaPx))) / spanSec;
			};
			bool latticeVeto[kMaxTracksHardCap] = {};
			for (uint32_t i = 0; i < outSet.count; ++i)
			{
				const FastObjectTrack& ti = outSet.tracks[i];
				if (!isLatticeCandidate(ti))
					continue;
				const double spdI = std::hypot(static_cast<double>(ti.velXPerSec), static_cast<double>(ti.velYPerSec));
				if (!(spdI > 1.0))
					continue;
				const double vHatX = static_cast<double>(ti.velXPerSec) / spdI;
				const double vHatY = static_cast<double>(ti.velYPerSec) / spdI;
				const double sigVi = spanVelSigma(ti);

				uint32_t members[kMaxTracksHardCap];
				uint32_t mCnt = 0u;
				members[mCnt++] = i;
				for (uint32_t j = 0; j < outSet.count; ++j)
				{
					if (j == i) continue;
					const FastObjectTrack& tj = outSet.tracks[j];
					if (!isLatticeCandidate(tj))
						continue;
					const double dvx = static_cast<double>(tj.velXPerSec) - static_cast<double>(ti.velXPerSec);
					const double dvy = static_cast<double>(tj.velYPerSec) - static_cast<double>(ti.velYPerSec);
					const double sigVj = spanVelSigma(tj);
					if (dvx * dvx + dvy * dvy > kChi2Dof2_99 * (sigVi * sigVi + sigVj * sigVj))
						continue;
					const double dpx = static_cast<double>(tj.cx) - static_cast<double>(ti.cx);
					const double dpy = static_cast<double>(tj.cy) - static_cast<double>(ti.cy);
					const double perp = std::fabs(dpx * vHatY - dpy * vHatX);
					const double along = std::fabs(dpx * vHatX + dpy * vHatY);
					const double rMax = (std::max)(static_cast<double>(ti.radiusPx), static_cast<double>(tj.radiusPx));
					const double sigP = (std::max)(1.0, std::hypot(static_cast<double>(ti.posSigmaPx), static_cast<double>(tj.posSigmaPx)));
					if (perp <= 2.0 * rMax + 3.0 * sigP && along >= 2.0 * rMax)
						members[mCnt++] = j;
				}
				if (mCnt >= 3u)
				{
					for (uint32_t q = 0u; q < mCnt; ++q)
						latticeVeto[members[q]] = true;
				}
			}
			uint32_t writeIdx = 0u;
			for (uint32_t i = 0; i < outSet.count; ++i)
			{
				if (latticeVeto[i])
				{
					++outSet.diag.periodicLatticeRejected;
					++outSet.diag.clutterRejected;
					if (applyClutterEffects)
					{
						clutterEffectAppliedThisCall = true;
						++lastPeriodicLatticeRejected_;
						if (cfg.enableHotspotAutoMask && !targetObs.picture.Empty())
							AddHotspotHeat(outSet.tracks[i].cx, outSet.tracks[i].cy, targetObs.picture, 1.0f);
					}
					continue;
				}
				if (writeIdx != i)
				{
					outSet.tracks[writeIdx] = outSet.tracks[i];
					outSrcTrackIdx[writeIdx] = outSrcTrackIdx[i];
				}
				++writeIdx;
			}
			outSet.count = writeIdx;
		}

		// Frame-aligned pairwise crossing-ball ambiguity check at targetFrameIndex (eliminates look-ahead skew!):
		// Skip stale multi-frame coasting ghosts (coastFrames > 1) while preserving 1-frame Coasting -> Uncertain promotion;
		// evaluate piecewise two-leg segments through (impulseX, impulseY) whenever hasImpulse is true.
		{
			auto evalTrackAtPhi = [](const FastObjectTrack& t, float phi, float& ox, float& oy) {
				if (t.hasImpulse && t.impulseTau > 1e-5f && t.impulseTau < 1.0f - 1e-5f)
				{
					if (phi <= t.impulseTau)
					{
						const float u = phi / t.impulseTau;
						ox = t.cx + u * (t.impulseX - t.cx);
						oy = t.cy + u * (t.impulseY - t.cy);
					}
					else
					{
						const float u = (phi - t.impulseTau) / (1.0f - t.impulseTau);
						ox = t.impulseX + u * ((t.cx + t.vx) - t.impulseX);
						oy = t.impulseY + u * ((t.cy + t.vy) - t.impulseY);
					}
				}
				else
				{
					ox = t.cx + phi * t.vx;
					oy = t.cy + phi * t.vy;
				}
			};
			for (uint32_t i = 0; i < outSet.count; ++i)
			{
				for (uint32_t j = i + 1; j < outSet.count; ++j)
				{
					FastObjectTrack& a = outSet.tracks[i];
					FastObjectTrack& b = outSet.tracks[j];
					if (a.coastFrames > 1u || b.coastFrames > 1u)
						continue;
					float knots[4];
					int kCnt = 0;
					knots[kCnt++] = 0.0f;
					if (a.hasImpulse && a.impulseTau > 1e-5f && a.impulseTau < 1.0f - 1e-5f)
						knots[kCnt++] = a.impulseTau;
					if (b.hasImpulse && b.impulseTau > 1e-5f && b.impulseTau < 1.0f - 1e-5f)
						knots[kCnt++] = b.impulseTau;
					knots[kCnt++] = 1.0f;
					std::sort(knots, knots + kCnt);
					float minSep = 1e30f;
					for (int ki = 0; ki + 1 < kCnt; ++ki)
					{
						const float k0 = knots[ki];
						const float k1 = knots[ki + 1];
						if (k1 - k0 <= 1e-6f)
							continue;
						float ax0 = 0.0f, ay0 = 0.0f, ax1 = 0.0f, ay1 = 0.0f;
						float bx0 = 0.0f, by0 = 0.0f, bx1 = 0.0f, by1 = 0.0f;
						evalTrackAtPhi(a, k0, ax0, ay0);
						evalTrackAtPhi(a, k1, ax1, ay1);
						evalTrackAtPhi(b, k0, bx0, by0);
						evalTrackAtPhi(b, k1, bx1, by1);
						const float dx0 = ax0 - bx0;
						const float dy0 = ay0 - by0;
						const float dvx = (ax1 - ax0) - (bx1 - bx0);
						const float dvy = (ay1 - ay0) - (by1 - by0);
						const float dv2 = dvx * dvx + dvy * dvy;
						float uStar = 0.0f;
						if (dv2 > 1e-6f)
							uStar = std::min(std::max(-(dx0 * dvx + dy0 * dvy) / dv2, 0.0f), 1.0f);
						const float mdx = dx0 + uStar * dvx;
						const float mdy = dy0 + uStar * dvy;
						const float segSep = std::sqrt(mdx * mdx + mdy * mdy);
						if (segSep < minSep)
							minSep = segSep;
					}
					const float thresh = a.radiusPx + b.radiusPx + 2.0f;
					if (minSep <= thresh)
					{
						a.flags |= TrackFlags::kCrossingAmbiguity;
						b.flags |= TrackFlags::kCrossingAmbiguity;
						if (a.state == ValidityState::Valid || a.state == ValidityState::Coasting || a.state == ValidityState::Predicted)
							a.state = ValidityState::Uncertain;
						if (b.state == ValidityState::Valid || b.state == ValidityState::Coasting || b.state == ValidityState::Predicted)
							b.state = ValidityState::Uncertain;
					}
				}
			}
		}

		// FO-13: Sort surviving resolved tracks by (validityRank, -confidence, -ageFrames, id) before truncating to maxOutTracks.
		if (outSet.count > 1u)
		{
			auto validityRank = [](ValidityState s) -> int {
				switch (s)
				{
				case ValidityState::Valid:     return 0;
				case ValidityState::Predicted: return 1;
				case ValidityState::Uncertain: return 2;
				case ValidityState::Coasting:  return 3;
				default:                       return 4;
				}
			};
			uint32_t order[kMaxTracksHardCap];
			for (uint32_t i = 0; i < outSet.count; ++i)
				order[i] = i;
			std::sort(order, order + outSet.count, [&](uint32_t lhs, uint32_t rhs) {
				const FastObjectTrack& a = outSet.tracks[lhs];
				const FastObjectTrack& b = outSet.tracks[rhs];
				const int ra = validityRank(a.state);
				const int rb = validityRank(b.state);
				if (ra != rb) return ra < rb;
				if (a.confidence != b.confidence) return a.confidence > b.confidence;
				if (a.ageFrames != b.ageFrames) return a.ageFrames > b.ageFrames;
				return a.id < b.id;
			});
			FastObjectTrack sortedTracks[kMaxTracksHardCap];
			uint32_t sortedSrcIdx[kMaxTracksHardCap];
			for (uint32_t i = 0; i < outSet.count; ++i)
			{
				sortedTracks[i] = outSet.tracks[order[i]];
				sortedSrcIdx[i] = outSrcTrackIdx[order[i]];
			}
			for (uint32_t i = 0; i < outSet.count; ++i)
			{
				outSet.tracks[i] = sortedTracks[i];
				outSrcTrackIdx[i] = sortedSrcIdx[i];
			}
		}
		if (outSet.count > maxOutTracks)
		{
			outSet.diag.tracksDroppedCap += (outSet.count - maxOutTracks);
			outSet.count = maxOutTracks;
		}

		if (!causalMode || clutterEffectAppliedThisCall)
			ring_[targetSlot].resolveClutterEffectsApplied = true;

		// Enforce strict zero-vector emission contract for non-Valid tracks and tally final diagnostics.
		outSet.diag.templateRejectedAssociations = isLatestTarget ? lastTemplateRejected_ : targetObs.frameTemplateRejected;
		outSet.diag.bounceRestitutionAssociations = (std::max)(targetBounceAssocs,
			isLatestTarget ? lastBounceAssociations_ : targetObs.frameBounceAssociations);
		outSet.diag.sprtOccludedCoasts = isLatestTarget ? lastSprtOccludedCoasts_ : targetObs.frameSprtOccludedCoasts;
		outSet.diag.validTracks = 0;
		outSet.diag.uncertainTracks = 0;
		outSet.diag.coastingTracks = 0;
		outSet.diag.ballisticTracks = 0;
		outSet.diag.linearGlideTracks = 0;
		outSet.diag.impulseTracks = 0;
		outSet.diag.predictedTracks = 0;
		for (uint32_t i = 0; i < outSet.count; ++i)
		{
			FastObjectTrack& outTrk = outSet.tracks[i];
			if (outTrk.state == ValidityState::Predicted)
			{
				// H1: the prediction is kept (labelled, opt-in) but never counted as Valid and never fed to the session prior.
				++outSet.diag.predictedTracks;
				continue;
			}
			if (outTrk.state == ValidityState::Valid)
			{
				++outSet.diag.validTracks;
				if (outTrk.type == TrajectoryType::Ballistic) ++outSet.diag.ballisticTracks;
				else if (outTrk.type == TrajectoryType::LinearGlide) ++outSet.diag.linearGlideTracks;
				else if (outTrk.type == TrajectoryType::Impulse) ++outSet.diag.impulseTracks;
				if (applyPriorEffects && cfg.enableSessionPrior)
				{
					UpdateSessionPrior(tracks_[outSrcTrackIdx[i]]);
					ring_[targetSlot].resolvePriorEffectsApplied = true;
				}
			}
			else
			{
				outTrk.vx = 0.0f;
				outTrk.vy = 0.0f;
				outTrk.disocclusionCapsule = Capsule{};
				if (outTrk.state == ValidityState::Coasting)
					++outSet.diag.coastingTracks;
				else if (outTrk.state == ValidityState::Uncertain)
					++outSet.diag.uncertainTracks;
			}
		}

		return true;
	}
}
