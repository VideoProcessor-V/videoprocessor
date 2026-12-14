// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model: geometry solvers. Deterministic, double precision, fixed accumulation
// order, no pixel constants (all thresholds are dimensionless or relative to the picture size).
#include "GlobalModelGeometry.h"

#include <algorithm>
#include <cmath>

namespace CameraModel
{
	namespace
	{
		const double kPivotTiny = 1e-11;      // relative pivot floor in the Gaussian eliminations
		const double kCollinearTiny = 1e-9;   // |cross| relative to the squared extent
		const double kSpreadTiny = 1e-6;      // point spread relative to the picture half diagonal
		const double kHomogeneousTiny = 1e-12;
		const double kSqrt2 = 1.4142135623730951;

		// Solve a (n x n, row-major, destroyed) * x = b (b overwritten with x). Partial pivoting;
		// false when a pivot is tiny relative to the largest matrix entry or the result is not finite.
		bool SolveLinear(double* a, double* b, int n, double relTiny)
		{
			double maxAbs = 0;
			for (int i = 0; i < n * n; ++i)
				maxAbs = std::max(maxAbs, std::fabs(a[i]));
			if (!(maxAbs > 0) || !std::isfinite(maxAbs))
				return false;
			for (int c = 0; c < n; ++c)
			{
				int piv = c;
				double best = std::fabs(a[c * n + c]);
				for (int r = c + 1; r < n; ++r)
				{
					const double v = std::fabs(a[r * n + c]);
					if (v > best) { best = v; piv = r; }
				}
				if (!(best > relTiny * maxAbs))
					return false;
				if (piv != c)
				{
					for (int k = 0; k < n; ++k)
						std::swap(a[c * n + k], a[piv * n + k]);
					std::swap(b[c], b[piv]);
				}
				for (int r = c + 1; r < n; ++r)
				{
					const double f = a[r * n + c] / a[c * n + c];
					if (f == 0.0)
						continue;
					for (int k = c; k < n; ++k)
						a[r * n + k] -= f * a[c * n + k];
					b[r] -= f * b[c];
				}
			}
			for (int r = n - 1; r >= 0; --r)
			{
				double s = b[r];
				for (int k = r + 1; k < n; ++k)
					s -= a[r * n + k] * b[k];
				b[r] = s / a[r * n + r];
				if (!std::isfinite(b[r]))
					return false;
			}
			return true;
		}

		void Mul3(const double* a, const double* b, double* out)
		{
			double t[9];
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					t[r * 3 + c] = a[r * 3 + 0] * b[0 * 3 + c] + a[r * 3 + 1] * b[1 * 3 + c] + a[r * 3 + 2] * b[2 * 3 + c];
			for (int i = 0; i < 9; ++i)
				out[i] = t[i];
		}

		double MaxAbs9(const double* h)
		{
			double m = 0;
			for (int i = 0; i < 9; ++i)
				m = std::max(m, std::fabs(h[i]));
			return m;
		}

		bool AllFinite9(const double* h)
		{
			for (int i = 0; i < 9; ++i)
				if (!std::isfinite(h[i]))
					return false;
			return true;
		}

		// Divide by h[8] when it is not tiny. Returns false when h[8] is (relatively) zero.
		bool NormaliseH8(double* h)
		{
			const double m = MaxAbs9(h);
			if (!(std::fabs(h[8]) > kHomogeneousTiny * m))
				return false;
			const double inv = 1.0 / h[8];
			for (int i = 0; i < 9; ++i)
				h[i] *= inv;
			h[8] = 1.0;
			return true;
		}

		double Cross(double ax, double ay, double bx, double by) { return ax * by - ay * bx; }

		// True when the three points are (near) collinear: |cross| relative to the squared extent.
		bool Collinear(double x0, double y0, double x1, double y1, double x2, double y2)
		{
			const double ux = x1 - x0, uy = y1 - y0, vx = x2 - x0, vy = y2 - y0;
			const double ext2 = std::max(ux * ux + uy * uy, std::max(vx * vx + vy * vy, (ux - vx) * (ux - vx) + (uy - vy) * (uy - vy)));
			if (!(ext2 > 0))
				return true;
			return !(std::fabs(Cross(ux, uy, vx, vy)) > kCollinearTiny * ext2);
		}

		// Hartley normalisation: centroid to the origin, mean distance sqrt(2).
		struct Norm
		{
			double cx = 0, cy = 0, s = 1;
		};

		void CorrectedCorners(const Rect& r, double* cx, double* cy)
		{
			const double hw = 0.5 * r.Width(), hh = 0.5 * r.Height();
			cx[0] = -hw; cy[0] = -hh;
			cx[1] = hw;  cy[1] = -hh;
			cx[2] = hw;  cy[2] = hh;
			cx[3] = -hw; cy[3] = hh;
		}

		double Diagonal(const Rect& r)
		{
			return std::sqrt(static_cast<double>(r.Width()) * r.Width() + static_cast<double>(r.Height()) * r.Height());
		}

		// Homography through samples (exact for count == 4 minimal; weighted DLT otherwise).
		bool SolveHomography(const Sample* s, int n, bool minimal, double scale, Params& out)
		{
			if (n <= 0 || (minimal && n != 4))
				return false;
			double sumW = 0, maxCoord = 0;
			Norm ns, nd;
			for (int i = 0; i < n; ++i)
			{
				const double sxi = s[i].x;
				const double syi = s[i].y;
				const double dxi = s[i].x + s[i].dx;
				const double dyi = s[i].y + s[i].dy;
				const double wi = minimal ? 1.0 : (s[i].w > 0 ? s[i].w : 0.0);
				if (!IsFiniteBits(sxi) || !IsFiniteBits(syi) || !IsFiniteBits(dxi) || !IsFiniteBits(dyi) || !IsFiniteBits(wi))
					return false;
				if (wi > 0)
				{
					sumW += wi;
					maxCoord = std::max(maxCoord, std::max(std::max(std::fabs(sxi), std::fabs(syi)), std::max(std::fabs(dxi), std::fabs(dyi))));
					ns.cx += wi * sxi; ns.cy += wi * syi;
					nd.cx += wi * dxi; nd.cy += wi * dyi;
				}
			}
			if (!(sumW > 1e-300) || !std::isfinite(sumW))
				return false;
			ns.cx /= sumW; ns.cy /= sumW; nd.cx /= sumW; nd.cy /= sumW;

			double ms = 0, md = 0;
			for (int i = 0; i < n; ++i)
			{
				const double wi = minimal ? 1.0 : (s[i].w > 0 ? s[i].w : 0.0);
				if (!(wi > 0)) continue;
				const double sxi = s[i].x;
				const double syi = s[i].y;
				const double dxi = s[i].x + s[i].dx;
				const double dyi = s[i].y + s[i].dy;
				ms += wi * std::sqrt((sxi - ns.cx) * (sxi - ns.cx) + (syi - ns.cy) * (syi - ns.cy));
				md += wi * std::sqrt((dxi - nd.cx) * (dxi - nd.cx) + (dyi - nd.cy) * (dyi - nd.cy));
			}
			ms /= sumW; md /= sumW;
			const double spreadTol = std::max(kSpreadTiny * scale, 1e-12 * maxCoord);
			if (!(ms > spreadTol) || !(md > spreadTol))
				return false;
			const double root2 = std::sqrt(2.0);
			ns.s = root2 / ms;
			nd.s = root2 / md;

			double sol[8];
			if (minimal)
			{
				double X[4], Y[4], U[4], V[4];
				for (int i = 0; i < 4; ++i)
				{
					X[i] = (s[i].x - ns.cx) * ns.s;
					Y[i] = (s[i].y - ns.cy) * ns.s;
					U[i] = ((s[i].x + s[i].dx) - nd.cx) * nd.s;
					V[i] = ((s[i].y + s[i].dy) - nd.cy) * nd.s;
				}
				for (int i = 0; i < 4; ++i)
					for (int j = i + 1; j < 4; ++j)
						for (int k = j + 1; k < 4; ++k)
							if (Collinear(X[i], Y[i], X[j], Y[j], X[k], Y[k]) || Collinear(U[i], V[i], U[j], V[j], U[k], V[k]))
								return false;
				double a[64] = {};
				for (int i = 0; i < 4; ++i)
				{
					double* r1 = a + (2 * i) * 8;
					double* r2 = a + (2 * i + 1) * 8;
					r1[0] = X[i]; r1[1] = Y[i]; r1[2] = 1;
					r1[6] = -U[i] * X[i]; r1[7] = -U[i] * Y[i];
					r2[3] = X[i]; r2[4] = Y[i]; r2[5] = 1;
					r2[6] = -V[i] * X[i]; r2[7] = -V[i] * Y[i];
					sol[2 * i] = U[i];
					sol[2 * i + 1] = V[i];
				}
				if (!SolveLinear(a, sol, 8, kPivotTiny))
					return false;
			}
			else
			{
				// Symmetric upper-triangle accumulators for the 21 non-zero normal-equation entries and 8 RHS entries.
				// Preserves exact w[i] * (r1[p] * r1[q] + r2[p] * r2[q]) grouping and sample order i = 0..n-1.
				double a00 = 0, a01 = 0, a02 = 0, a11 = 0, a12 = 0, a22 = 0;
				double a06 = 0, a07 = 0, a16 = 0, a17 = 0, a26 = 0, a27 = 0;
				double a36 = 0, a37 = 0, a46 = 0, a47 = 0, a56 = 0, a57 = 0;
				double a66 = 0, a67 = 0, a77 = 0;
				double b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0, b7 = 0;
				for (int i = 0; i < n; ++i)
				{
					const double wi = s[i].w > 0 ? s[i].w : 0.0;
					if (!(wi > 0)) continue;
					const double Xi = (s[i].x - ns.cx) * ns.s;
					const double Yi = (s[i].y - ns.cy) * ns.s;
					const double Ui = ((s[i].x + s[i].dx) - nd.cx) * nd.s;
					const double Vi = ((s[i].y + s[i].dy) - nd.cy) * nd.s;
					const double u6 = -Ui * Xi;
					const double u7 = -Ui * Yi;
					const double v6 = -Vi * Xi;
					const double v7 = -Vi * Yi;

					a00 += wi * (Xi * Xi);
					a01 += wi * (Xi * Yi);
					a02 += wi * Xi;
					a11 += wi * (Yi * Yi);
					a12 += wi * Yi;
					a22 += wi;

					a06 += wi * (Xi * u6);
					a07 += wi * (Xi * u7);
					a16 += wi * (Yi * u6);
					a17 += wi * (Yi * u7);
					a26 += wi * u6;
					a27 += wi * u7;

					a36 += wi * (Xi * v6);
					a37 += wi * (Xi * v7);
					a46 += wi * (Yi * v6);
					a47 += wi * (Yi * v7);
					a56 += wi * v6;
					a57 += wi * v7;

					a66 += wi * (u6 * u6 + v6 * v6);
					a67 += wi * (u6 * u7 + v6 * v7);
					a77 += wi * (u7 * u7 + v7 * v7);

					b0 += wi * (Xi * Ui);
					b1 += wi * (Yi * Ui);
					b2 += wi * Ui;
					b3 += wi * (Xi * Vi);
					b4 += wi * (Yi * Vi);
					b5 += wi * Vi;
					b6 += wi * (u6 * Ui + v6 * Vi);
					b7 += wi * (u7 * Ui + v7 * Vi);
				}
				double nrm[64] = {};
				nrm[0 * 8 + 0] = a00; nrm[0 * 8 + 1] = a01; nrm[0 * 8 + 2] = a02; nrm[0 * 8 + 6] = a06; nrm[0 * 8 + 7] = a07;
				nrm[1 * 8 + 0] = a01; nrm[1 * 8 + 1] = a11; nrm[1 * 8 + 2] = a12; nrm[1 * 8 + 6] = a16; nrm[1 * 8 + 7] = a17;
				nrm[2 * 8 + 0] = a02; nrm[2 * 8 + 1] = a12; nrm[2 * 8 + 2] = a22; nrm[2 * 8 + 6] = a26; nrm[2 * 8 + 7] = a27;
				nrm[3 * 8 + 3] = a00; nrm[3 * 8 + 4] = a01; nrm[3 * 8 + 5] = a02; nrm[3 * 8 + 6] = a36; nrm[3 * 8 + 7] = a37;
				nrm[4 * 8 + 3] = a01; nrm[4 * 8 + 4] = a11; nrm[4 * 8 + 5] = a12; nrm[4 * 8 + 6] = a46; nrm[4 * 8 + 7] = a47;
				nrm[5 * 8 + 3] = a02; nrm[5 * 8 + 4] = a12; nrm[5 * 8 + 5] = a22; nrm[5 * 8 + 6] = a56; nrm[5 * 8 + 7] = a57;
				nrm[6 * 8 + 0] = a06; nrm[6 * 8 + 1] = a16; nrm[6 * 8 + 2] = a26;
				nrm[6 * 8 + 3] = a36; nrm[6 * 8 + 4] = a46; nrm[6 * 8 + 5] = a56;
				nrm[6 * 8 + 6] = a66; nrm[6 * 8 + 7] = a67;
				nrm[7 * 8 + 0] = a07; nrm[7 * 8 + 1] = a17; nrm[7 * 8 + 2] = a27;
				nrm[7 * 8 + 3] = a37; nrm[7 * 8 + 4] = a47; nrm[7 * 8 + 5] = a57;
				nrm[7 * 8 + 6] = a67; nrm[7 * 8 + 7] = a77;

				sol[0] = b0; sol[1] = b1; sol[2] = b2; sol[3] = b3;
				sol[4] = b4; sol[5] = b5; sol[6] = b6; sol[7] = b7;
				if (!SolveLinear(nrm, sol, 8, kPivotTiny))
					return false;
			}

			// De-normalise: H = Td^-1 * Hn * Ts.
			double hn[9] = { sol[0], sol[1], sol[2], sol[3], sol[4], sol[5], sol[6], sol[7], 1.0 };
			const double ts[9] = { ns.s, 0, -ns.s * ns.cx, 0, ns.s, -ns.s * ns.cy, 0, 0, 1 };
			const double tdi[9] = { 1.0 / nd.s, 0, nd.cx, 0, 1.0 / nd.s, nd.cy, 0, 0, 1 };
			double t[9], h[9];
			Mul3(hn, ts, t);
			Mul3(tdi, t, h);
			if (!AllFinite9(h) || !NormaliseH8(h))
				return false;
			if (!AllFinite9(h))
				return false;
			out.type = ModelType::Homography;
			for (int i = 0; i < 9; ++i)
				out.h[i] = h[i];
			return true;
		}

		Params MakeTranslation(double tx, double ty)
		{
			Params p = IdentityParams(ModelType::Translation);
			p.h[2] = tx;
			p.h[5] = ty;
			return p;
		}

		Params MakeSimilarity(double a, double b, double tx, double ty)
		{
			Params p = IdentityParams(ModelType::Similarity);
			p.h[0] = a; p.h[1] = -b; p.h[2] = tx;
			p.h[3] = b; p.h[4] = a;  p.h[5] = ty;
			return p;
		}

		// Shared rule behind Interpolate and TimeScale.
		Params ScaleMotion(const Params& p, double f, const Rect& picture)
		{
			if (p.type == ModelType::None)
				return p;
			if (f == 1.0)
				return p;
			if (f == 0.0)
				return IdentityParams(p.type);
			if (!AllFinite9(p.h) || !std::isfinite(f))
				return IdentityParams(p.type);

			const bool hasPersp = (p.type == ModelType::Homography || p.type == ModelType::Rotation3D || p.h[6] != 0.0 || p.h[7] != 0.0);
			if (!hasPersp && (p.type == ModelType::Translation || p.type == ModelType::Similarity))
			{
				if (!(std::fabs(p.h[8]) > 1e-12))
					return IdentityParams(p.type);
				const double invW = 1.0 / p.h[8];
				if (p.type == ModelType::Translation)
				{
					Params o = IdentityParams(ModelType::Translation);
					o.h[2] = (p.h[2] * invW) * f;
					o.h[5] = (p.h[5] * invW) * f;
					return o;
				}
				const double a = p.h[0] * invW, b = p.h[3] * invW;
				const double s = std::sqrt(a * a + b * b);
				if (!(s > 0) || !std::isfinite(s))
					return IdentityParams(p.type);
				const double ls = std::log(s) * f;
				const double th = std::atan2(b, a) * f;
				const double sf = std::exp(ls);
				return MakeSimilarity(sf * std::cos(th), sf * std::sin(th), (p.h[2] * invW) * f, (p.h[5] * invW) * f);
			}

			if (picture.Empty())
				return IdentityParams(p.type);
			double cx[4], cy[4];
			CorrectedCorners(picture, cx, cy);
			Sample smp[4];
			for (int i = 0; i < 4; ++i)
			{
				const double w = p.h[6] * cx[i] + p.h[7] * cy[i] + p.h[8];
				if (!(w > 0))
					return IdentityParams(p.type);
				double dx = 0, dy = 0;
				Displacement(p, cx[i], cy[i], &dx, &dy);
				smp[i].x = cx[i];
				smp[i].y = cy[i];
				smp[i].dx = dx * f;
				smp[i].dy = dy * f;
				smp[i].w = 1.0;
			}
			const double diag = Diagonal(picture);
			const double sigmaV = 0.25 * (std::max)(1.0, (0.5 * diag) / 1101.4547);
			Params o;
			bool ok;
			if (p.type == ModelType::Rotation3D)
				ok = FitRotation3DWeighted(smp, 4, diag, sigmaV, picture.Width(), picture.Height(), o, nullptr);
			else if (p.type == ModelType::Homography || p.h[6] != 0.0 || p.h[7] != 0.0)
				ok = SolveMinimal(ModelType::Homography, smp, 4, o);
			else
				ok = FitWeighted(p.type, smp, 4, 0.5 * diag, o);
			if (ok && !IsDegenerate(o, picture))
				return o;
			if (p.type == ModelType::Rotation3D || p.type == ModelType::Homography || p.h[6] != 0.0 || p.h[7] != 0.0)
			{
				Params aff;
				if (SolveMinimal(ModelType::Affine, smp, 3, aff) && !IsDegenerate(aff, picture))
					return aff;
			}
			return IdentityParams(ModelType::Translation);
		}
	}

	Params IdentityParams(ModelType type)
	{
		Params p;
		p.type = type;
		return p;
	}

	Params ComposeRotation3D(double wx, double wy, double wz, double f, bool* okOut)
	{
		if (okOut) *okOut = false;
		if (!std::isfinite(wx) || !std::isfinite(wy) || !std::isfinite(wz) || !std::isfinite(f) || !(f > 0.0)) return IdentityParams(ModelType::Rotation3D);
		const double th = std::sqrt(wx * wx + wy * wy + wz * wz);
		double R[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		if (th > 1e-12)
		{
			const double kx = wx / th, ky = wy / th, kz = wz / th;
			const double c = std::cos(th), s = std::sin(th), v = 1.0 - c;
			R[0] = c + kx * kx * v;      R[1] = kx * ky * v - kz * s; R[2] = kx * kz * v + ky * s;
			R[3] = ky * kx * v + kz * s; R[4] = c + ky * ky * v;      R[5] = ky * kz * v - kx * s;
			R[6] = kz * kx * v - ky * s; R[7] = kz * ky * v + kx * s; R[8] = c + kz * kz * v;
		}
		if (!AllFinite9(R) || !(R[8] > 0.2)) return IdentityParams(ModelType::Rotation3D);
		Params out;
		out.type = ModelType::Rotation3D;
		const double invR22 = 1.0 / R[8];
		out.h[0] = R[0] * invR22;       out.h[1] = R[1] * invR22;       out.h[2] = (f * R[2]) * invR22;
		out.h[3] = R[3] * invR22;       out.h[4] = R[4] * invR22;       out.h[5] = (f * R[5]) * invR22;
		out.h[6] = (R[6] / f) * invR22; out.h[7] = (R[7] / f) * invR22; out.h[8] = 1.0;
		if (!AllFinite9(out.h)) return IdentityParams(ModelType::Rotation3D);
		if (okOut) *okOut = true;
		return out;
	}

	bool FitRotation3DMinimal(const Sample* s, double f0, Params& out)
	{
		if (!s || !(f0 > 1.0)) return false;
		auto norm3 = [](double& x, double& y, double& z) -> bool {
			const double n = std::sqrt(x * x + y * y + z * z);
			if (!(n > 1e-12)) return false;
			x /= n; y /= n; z /= n;
			return true;
		};
		double p1x = s[0].x, p1y = s[0].y, p1z = f0, p2x = s[1].x, p2y = s[1].y, p2z = f0;
		double q1x = s[0].x + s[0].dx, q1y = s[0].y + s[0].dy, q1z = f0, q2x = s[1].x + s[1].dx, q2y = s[1].y + s[1].dy, q2z = f0;
		if (!norm3(p1x, p1y, p1z) || !norm3(p2x, p2y, p2z) || !norm3(q1x, q1y, q1z) || !norm3(q2x, q2y, q2z)) return false;
		double e1x = p1x + p2x, e1y = p1y + p2y, e1z = p1z + p2z;
		double e2x = p1y * p2z - p1z * p2y, e2y = p1z * p2x - p1x * p2z, e2z = p1x * p2y - p1y * p2x;
		double g1x = q1x + q2x, g1y = q1y + q2y, g1z = q1z + q2z;
		double g2x = q1y * q2z - q1z * q2y, g2y = q1z * q2x - q1x * q2z, g2z = q1x * q2y - q1y * q2x;
		if (!norm3(e1x, e1y, e1z) || !norm3(e2x, e2y, e2z) || !norm3(g1x, g1y, g1z) || !norm3(g2x, g2y, g2z)) return false;
		const double e3x = e1y * e2z - e1z * e2y, e3y = e1z * e2x - e1x * e2z, e3z = e1x * e2y - e1y * e2x;
		const double g3x = g1y * g2z - g1z * g2y, g3y = g1z * g2x - g1x * g2z, g3z = g1x * g2y - g1y * g2x;
		const double E[3][3] = { { e1x, e2x, e3x }, { e1y, e2y, e3y }, { e1z, e2z, e3z } };
		const double G[3][3] = { { g1x, g2x, g3x }, { g1y, g2y, g3y }, { g1z, g2z, g3z } };
		double R[9];
		for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) R[r * 3 + c] = G[r][0] * E[c][0] + G[r][1] * E[c][1] + G[r][2] * E[c][2];
		if (!AllFinite9(R) || !(R[8] > 0.2)) return false;
		const double inv = 1.0 / R[8];
		out.type = ModelType::Rotation3D;
		out.h[0] = R[0] * inv; out.h[1] = R[1] * inv; out.h[2] = (f0 * R[2]) * inv;
		out.h[3] = R[3] * inv; out.h[4] = R[4] * inv; out.h[5] = (f0 * R[5]) * inv;
		out.h[6] = (R[6] / f0) * inv; out.h[7] = (R[7] / f0) * inv; out.h[8] = 1.0;
		return true;
	}

	bool FitRotation3DWeighted(const Sample* s, int count, double f0, double sigmaV, double picW, double picH, Params& out, double* fisherCondOut)
	{
		if (!s || count < 2 || !(f0 > 1.0)) return false;
		double wx = 0.0, wy = 0.0, wz = 0.0, u = 0.0;
		const double sigmaU = 0.6931471805599453;
		const double effSigV = (sigmaV > 1e-3) ? sigmaV : 0.25;
		const double priorPrec = (effSigV * effSigV) / (sigmaU * sigmaU);
		double M4[4][4] = {};
		bool cOk = false;
		for (int iter = 0; iter < 10; ++iter)
		{
			const double f = f0 * std::exp(u);
			const Params cur = ComposeRotation3D(wx, wy, wz, f, &cOk);
			if (!cOk) return false;
			double A[4][4] = {}, b[4] = {};
			A[3][3] = priorPrec; b[3] = -priorPrec * u;
			for (int i = 0; i < count; ++i)
			{
				const Sample& pt = s[i];
				if (!(pt.w > 0.0)) continue;
				double pdx = 0.0, pdy = 0.0;
				Displacement(cur, pt.x, pt.y, &pdx, &pdy);
				const double rx = pdx - pt.dx, ry = pdy - pt.dy, invF = 1.0 / f;
				const double Jx[4] = { -(pt.x * pt.y) * invF, f + (pt.x * pt.x) * invF, -pt.y, f * wy + (wx * pt.x * pt.y - wy * pt.x * pt.x) * invF };
				const double Jy[4] = { -f - (pt.y * pt.y) * invF, (pt.x * pt.y) * invF, pt.x, -f * wx + (wx * pt.y * pt.y - wy * pt.x * pt.y) * invF };
				const double rNorm = std::sqrt(rx * rx + ry * ry);
				const double wt = pt.w * ((rNorm > 3.0 * effSigV) ? ((3.0 * effSigV) / rNorm) : 1.0);
				for (int r = 0; r < 4; ++r) { b[r] -= wt * (Jx[r] * rx + Jy[r] * ry); for (int c = 0; c < 4; ++c) A[r][c] += wt * (Jx[r] * Jx[c] + Jy[r] * Jy[c]); }
			}
			std::memcpy(M4, A, sizeof(A));
			double aug[4][5];
			for (int r = 0; r < 4; ++r) { for (int c = 0; c < 4; ++c) aug[r][c] = A[r][c]; aug[r][4] = b[r]; }
			for (int col = 0; col < 4; ++col)
			{
				int piv = col;
				for (int r = col + 1; r < 4; ++r) if (std::fabs(aug[r][col]) > std::fabs(aug[piv][col])) piv = r;
				if (std::fabs(aug[piv][col]) < 1e-15) return false;
				if (piv != col) for (int c = col; c < 5; ++c) std::swap(aug[col][c], aug[piv][c]);
				for (int r = col + 1; r < 4; ++r) { const double fMul = aug[r][col] / aug[col][col]; for (int c = col; c < 5; ++c) aug[r][c] -= fMul * aug[col][c]; }
			}
			double d[4];
			for (int r = 3; r >= 0; --r) { double sVal = aug[r][4]; for (int c = r + 1; c < 4; ++c) sVal -= aug[r][c] * d[c]; d[r] = sVal / aug[r][r]; if (!std::isfinite(d[r])) return false; }
			wx += d[0]; wy += d[1]; wz += d[2];
			u = (std::max)(-1.38629436, (std::min)(1.38629436, u + d[3]));
			if (std::fabs(d[0]) < 1e-11 && std::fabs(d[1]) < 1e-11 && std::fabs(d[2]) < 1e-11 && std::fabs(d[3]) < 1e-11)
				break;
		}
		const double fFinal = f0 * std::exp(u);
		out = ComposeRotation3D(wx, wy, wz, fFinal, &cOk);
		if (!cOk) return false;
		if (fisherCondOut != nullptr && picW > 0.0 && picH > 0.0)
		{
			M4[3][3] = (std::max)(0.0, M4[3][3] - priorPrec);
			double a4[4][8] = {}, md = 0.0;
			for (int r = 0; r < 4; ++r) { md = (std::max)(md, std::fabs(M4[r][r])); for (int c = 0; c < 4; ++c) a4[r][c] = M4[r][c]; a4[r][4 + r] = 1.0; }
			bool ok4 = (md > 1e-12) && std::isfinite(md);
			for (int col = 0; col < 4 && ok4; ++col)
			{
				int piv = col;
				for (int r = col + 1; r < 4; ++r) if (std::fabs(a4[r][col]) > std::fabs(a4[piv][col])) piv = r;
				if (!(std::fabs(a4[piv][col]) > 1e-12 * md) || !std::isfinite(a4[piv][col])) { ok4 = false; break; }
				if (piv != col) for (int c = 0; c < 8; ++c) std::swap(a4[col][c], a4[piv][c]);
				const double ip = 1.0 / a4[col][col];
				for (int c = 0; c < 8; ++c) a4[col][c] *= ip;
				for (int r = 0; r < 4; ++r) if (r != col) { const double fm = a4[r][col]; for (int c = 0; c < 8; ++c) a4[r][c] -= fm * a4[col][c]; }
			}
			if (!ok4) { *fisherCondOut = 0.0; return true; }
			double nEff = 0.0; for (int i = 0; i < count; ++i) if (s[i].w > 0.0) nEff += s[i].w;
			const double cx[4] = { -0.5 * picW, 0.5 * picW, -0.5 * picW, 0.5 * picW };
			const double cy[4] = { -0.5 * picH, -0.5 * picH, 0.5 * picH, 0.5 * picH };
			const double invF = 1.0 / fFinal;
			double tr = 0.0;
			for (int k = 0; k < 4; ++k)
			{
				const double Jx[4] = { -(cx[k]*cy[k])*invF, fFinal + (cx[k]*cx[k])*invF, -cy[k], fFinal*wy + (wx*cx[k]*cy[k] - wy*cx[k]*cx[k])*invF };
				const double Jy[4] = { -fFinal - (cy[k]*cy[k])*invF, (cx[k]*cy[k])*invF, cx[k], -fFinal*wx + (wx*cy[k]*cy[k] - wy*cx[k]*cy[k])*invF };
				for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) tr += Jx[r]*a4[r][4 + c]*Jx[c] + Jy[r]*a4[r][4 + c]*Jy[c];
			}
			const double traceAvg = tr / 4.0;
			*fisherCondOut = (std::isfinite(traceAvg) && traceAvg > 1e-12 && nEff > 0.0) ? (std::min)(1.0, std::sqrt(5.0 / (traceAvg * nEff))) : 0.0;
		}
		return true;
	}

	int MinimalCount(ModelType type)
	{
		switch (type)
		{
		case ModelType::Translation: return 1;
		case ModelType::Rotation3D: return 2;
		case ModelType::Similarity: return 2;
		case ModelType::Affine: return 3;
		case ModelType::Homography: return 4;
		default: return 0;
		}
	}

	bool SolveMinimal(ModelType type, const Sample* s, int count, Params& out)
	{
		if (s == nullptr || count != MinimalCount(type) || count <= 0)
			return false;
		for (int i = 0; i < count; ++i)
			if (!std::isfinite(s[i].x) || !std::isfinite(s[i].y) || !std::isfinite(s[i].dx) || !std::isfinite(s[i].dy))
				return false;

		switch (type)
		{
		case ModelType::Translation:
			out = MakeTranslation(s[0].dx, s[0].dy);
			return true;
		case ModelType::Rotation3D:
		{
			const double estF0 = std::max(512.0, 2.0 * std::hypot(std::max(std::fabs(s[0].x), std::fabs(s[1].x)), std::max(std::fabs(s[0].y), std::fabs(s[1].y))));
			return FitRotation3DMinimal(s, estF0, out);
		}

		case ModelType::Similarity:
		{
			const double dpx = s[1].x - s[0].x, dpy = s[1].y - s[0].y;
			const double dqx = (s[1].x + s[1].dx) - (s[0].x + s[0].dx), dqy = (s[1].y + s[1].dy) - (s[0].y + s[0].dy);
			const double d2 = dpx * dpx + dpy * dpy;
			const double ext2 = std::max(s[0].x * s[0].x + s[0].y * s[0].y, s[1].x * s[1].x + s[1].y * s[1].y);
			if (d2 == 0.0 || d2 <= 1e-18 * ext2)
				return false;
			const double a = (dqx * dpx + dqy * dpy) / d2;
			const double b = (dqy * dpx - dqx * dpy) / d2;
			const double tx = (s[0].x + s[0].dx) - (a * s[0].x - b * s[0].y);
			const double ty = (s[0].y + s[0].dy) - (b * s[0].x + a * s[0].y);
			if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(tx) || !std::isfinite(ty))
				return false;
			out = MakeSimilarity(a, b, tx, ty);
			return true;
		}

		case ModelType::Affine:
		{
			const double ux = s[1].x - s[0].x, uy = s[1].y - s[0].y;
			const double vx = s[2].x - s[0].x, vy = s[2].y - s[0].y;
			if (Collinear(s[0].x, s[0].y, s[1].x, s[1].y, s[2].x, s[2].y))
				return false;
			const double det = Cross(ux, uy, vx, vy);
			const double Ux = ux + s[1].dx - s[0].dx, Uy = uy + s[1].dy - s[0].dy;
			const double Vx = vx + s[2].dx - s[0].dx, Vy = vy + s[2].dy - s[0].dy;
			// A = [U V] * [u v]^-1
			const double a = (Ux * vy - Vx * uy) / det;
			const double b = (-Ux * vx + Vx * ux) / det;
			const double c = (Uy * vy - Vy * uy) / det;
			const double d = (-Uy * vx + Vy * ux) / det;
			const double tx = (s[0].x + s[0].dx) - (a * s[0].x + b * s[0].y);
			const double ty = (s[0].y + s[0].dy) - (c * s[0].x + d * s[0].y);
			if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || !std::isfinite(d) || !std::isfinite(tx) || !std::isfinite(ty))
				return false;
			out = IdentityParams(ModelType::Affine);
			out.h[0] = a; out.h[1] = b; out.h[2] = tx;
			out.h[3] = c; out.h[4] = d; out.h[5] = ty;
			return true;
		}

		case ModelType::Homography:
		{
			Params tmp;
			if (!SolveHomography(s, count, true, 0.0, tmp))
				return false;
			out = tmp;
			return true;
		}

		default:
			return false;
		}
	}

	bool FitWeighted(ModelType type, const Sample* s, int count, double scale, Params& out)
	{
		if (s == nullptr || count < MinimalCount(type) || count <= 0 || MinimalCount(type) == 0)
			return false;
		if (type == ModelType::Homography)
		{
			Params tmp;
			if (!SolveHomography(s, count, false, scale, tmp))
				return false;
			out = tmp;
			return true;
		}
		if (type == ModelType::Rotation3D)
		{
			const double estDim = (std::max)(128.0, kSqrt2 * scale);
			const double sigmaV = 0.25 * (std::max)(1.0, scale / 1101.4547);
			return FitRotation3DWeighted(s, count, (std::max)(256.0, 2.0 * scale), sigmaV, estDim, estDim, out, nullptr);
		}

		double sumW = 0;
		double pcx = 0, pcy = 0, dcx = 0, dcy = 0;   // weighted centroid of positions / displacements
		for (int i = 0; i < count; ++i)
		{
			if (!(s[i].w > 0))
				continue;
			if (!std::isfinite(s[i].x) || !std::isfinite(s[i].y) || !std::isfinite(s[i].dx) || !std::isfinite(s[i].dy) || !std::isfinite(s[i].w))
				return false;
			sumW += s[i].w;
			pcx += s[i].w * s[i].x; pcy += s[i].w * s[i].y;
			dcx += s[i].w * s[i].dx; dcy += s[i].w * s[i].dy;
		}
		if (!(sumW > 1e-300) || !std::isfinite(sumW))
			return false;
		pcx /= sumW; pcy /= sumW; dcx /= sumW; dcy /= sumW;

		if (type == ModelType::Translation)
		{
			out = MakeTranslation(dcx, dcy);
			return std::isfinite(dcx) && std::isfinite(dcy);
		}

		// Centred second moments. Positions P = p - pc; displacements D = d - dc (the target
		// offsets Q = P + D, since the centroid of q is pc + dc).
		double sxx = 0, sxy = 0, syy = 0;
		double cxx = 0, cxy = 0, cyx = 0, cyy = 0;   // sum w * P * Q^T  (Q = P + D)
		double sSimA = 0, sSimB = 0;
		for (int i = 0; i < count; ++i)
		{
			if (!(s[i].w > 0))
				continue;
			const double px = s[i].x - pcx, py = s[i].y - pcy;
			const double qx = px + (s[i].dx - dcx), qy = py + (s[i].dy - dcy);
			const double w = s[i].w;
			sxx += w * px * px; sxy += w * px * py; syy += w * py * py;
			cxx += w * px * qx; cxy += w * px * qy;
			cyx += w * py * qx; cyy += w * py * qy;
			sSimA += w * (px * qx + py * qy);
			sSimB += w * (px * qy - py * qx);
		}
		const double trace = sxx + syy;
		const double spreadTol = kSpreadTiny * scale;
		if (!(trace > spreadTol * spreadTol * sumW) || !(trace > 0))
			return false;

		if (type == ModelType::Similarity)
		{
			const double a = sSimA / trace, b = sSimB / trace;
			const double tx = (pcx + dcx) - (a * pcx - b * pcy);
			const double ty = (pcy + dcy) - (b * pcx + a * pcy);
			if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(tx) || !std::isfinite(ty))
				return false;
			out = MakeSimilarity(a, b, tx, ty);
			return true;
		}

		// Affine: [a b] = S^-1 * (sum w P Qx), [c d] = S^-1 * (sum w P Qy)
		const double det = sxx * syy - sxy * sxy;
		if (!(det > 1e-10 * trace * trace))
			return false;
		const double a = (syy * cxx - sxy * cyx) / det;
		const double b = (-sxy * cxx + sxx * cyx) / det;
		const double c = (syy * cxy - sxy * cyy) / det;
		const double d = (-sxy * cxy + sxx * cyy) / det;
		const double tx = (pcx + dcx) - (a * pcx + b * pcy);
		const double ty = (pcy + dcy) - (c * pcx + d * pcy);
		if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c) || !std::isfinite(d) || !std::isfinite(tx) || !std::isfinite(ty))
			return false;
		out = IdentityParams(ModelType::Affine);
		out.h[0] = a; out.h[1] = b; out.h[2] = tx;
		out.h[3] = c; out.h[4] = d; out.h[5] = ty;
		return true;
	}

	Params Invert(const Params& p, bool* ok)
	{
		if (ok) *ok = false;
		const double* h = p.h;
		if (!AllFinite9(h))
			return IdentityParams(p.type);
		const double c00 = h[4] * h[8] - h[5] * h[7];
		const double c01 = h[5] * h[6] - h[3] * h[8];
		const double c02 = h[3] * h[7] - h[4] * h[6];
		const double det = h[0] * c00 + h[1] * c01 + h[2] * c02;
		const double m = MaxAbs9(h);
		if (!std::isfinite(det) || !(std::fabs(det) > 1e-14 * m * m * m))
			return IdentityParams(p.type);
		const double id = 1.0 / det;
		Params o;
		o.type = p.type;
		o.h[0] = c00 * id;
		o.h[1] = (h[2] * h[7] - h[1] * h[8]) * id;
		o.h[2] = (h[1] * h[5] - h[2] * h[4]) * id;
		o.h[3] = c01 * id;
		o.h[4] = (h[0] * h[8] - h[2] * h[6]) * id;
		o.h[5] = (h[2] * h[3] - h[0] * h[5]) * id;
		o.h[6] = c02 * id;
		o.h[7] = (h[1] * h[6] - h[0] * h[7]) * id;
		o.h[8] = (h[0] * h[4] - h[1] * h[3]) * id;
		if (!AllFinite9(o.h))
			return IdentityParams(p.type);
		const bool hasPerspective = (p.type == ModelType::Homography || p.type == ModelType::Rotation3D || p.h[6] != 0.0 || p.h[7] != 0.0 || p.h[8] != 1.0);
		if (hasPerspective)
		{
			if (!NormaliseH8(o.h))
				return IdentityParams(p.type);
		}
		else
		{
			o.h[6] = 0; o.h[7] = 0; o.h[8] = 1;
		}
		if (ok) *ok = true;
		return o;
	}

	ModelType PromoteComposedModelType(ModelType a, ModelType b)
	{
		if (a == ModelType::None) return b;
		if (b == ModelType::None || a == b) return a;
		if (a == ModelType::Homography || b == ModelType::Homography || a == ModelType::Rotation3D || b == ModelType::Rotation3D) return ModelType::Homography;
		return (static_cast<int>(a) >= static_cast<int>(b)) ? a : b;
	}

	double WrapArc(double radians)
	{
		return std::isfinite(radians) ? std::atan2(std::sin(radians), std::cos(radians)) : 0.0;
	}

	Params Compose(const Params& a, const Params& b, bool* ok)
	{
		if (ok) *ok = true;
		static const double kIdentity[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		const double* ha = (a.type == ModelType::None) ? kIdentity : a.h;
		const double* hb = (b.type == ModelType::None) ? kIdentity : b.h;
		Params o;
		const ModelType effA = (a.type != ModelType::None && a.type != ModelType::Rotation3D && (a.h[6] != 0.0 || a.h[7] != 0.0))
			? ModelType::Homography : a.type;
		const ModelType effB = (b.type != ModelType::None && b.type != ModelType::Rotation3D && (b.h[6] != 0.0 || b.h[7] != 0.0))
			? ModelType::Homography : b.type;
		o.type = PromoteComposedModelType(effA, effB);
		Mul3(ha, hb, o.h);
		if (!NormaliseH8(o.h))   // GEM-136 AMEND-2: reported through `ok` (callers refuse it); never an identity returned as a result
		{
			if (ok) *ok = false;
			return o;
		}
		return o;
	}

	bool IsDegenerate(const Params& p, const Rect& picture)
	{
		if (!AllFinite9(p.h) || picture.Empty())
			return true;
		const double diag = Diagonal(picture);
		const double picArea = static_cast<double>(picture.Width()) * picture.Height();
		double cx[4], cy[4], mx[4], my[4];
		CorrectedCorners(picture, cx, cy);
		for (int i = 0; i < 4; ++i)
		{
			const double w = p.h[6] * cx[i] + p.h[7] * cy[i] + p.h[8];
			if (!(w > 0) || !std::isfinite(w))
				return true;
			mx[i] = (p.h[0] * cx[i] + p.h[1] * cy[i] + p.h[2]) / w;
			my[i] = (p.h[3] * cx[i] + p.h[4] * cy[i] + p.h[5]) / w;
			if (!std::isfinite(mx[i]) || !std::isfinite(my[i]))
				return true;
			if (std::sqrt(mx[i] * mx[i] + my[i] * my[i]) > 8.0 * diag)
				return true;
		}
		// Convex with the original (positive) orientation at every vertex.
		for (int i = 0; i < 4; ++i)
		{
			const int j = (i + 1) & 3, k = (i + 2) & 3;
			if (!(Cross(mx[j] - mx[i], my[j] - my[i], mx[k] - mx[j], my[k] - my[j]) > 0))
				return true;
		}
		double area2 = 0;
		for (int i = 0; i < 4; ++i)
		{
			const int j = (i + 1) & 3;
			area2 += mx[i] * my[j] - mx[j] * my[i];
		}
		const double ratio = 0.5 * area2 / picArea;
		if (!(ratio >= 1.0 / 64.0) || !(ratio <= 64.0))
			return true;
		return false;
	}

	bool ToSimilarity(const Params& p, const Rect& picture, double pairSeconds, SimilarityRates& out)
	{
		if (!(pairSeconds > 0) || !std::isfinite(pairSeconds) || IsDegenerate(p, picture))
			return false;
		const bool hasPersp = (p.type == ModelType::Homography || p.type == ModelType::Rotation3D || p.h[6] != 0.0 || p.h[7] != 0.0);
		const double invW = (!hasPersp && std::fabs(p.h[8]) > 1e-12) ? (1.0 / p.h[8]) : 1.0;
		double a = 1, b = 0, tx = 0, ty = 0;
		if (p.type == ModelType::None) {}
		else if (!hasPersp && std::fabs(p.h[8]) > 1e-12 && p.type == ModelType::Translation) { tx = p.h[2] * invW; ty = p.h[5] * invW; }
		else if (!hasPersp && std::fabs(p.h[8]) > 1e-12 && p.type == ModelType::Similarity) { a = p.h[0] * invW; b = p.h[3] * invW; tx = p.h[2] * invW; ty = p.h[5] * invW; }
		else
		{
			double cx[4], cy[4];
			CorrectedCorners(picture, cx, cy);
			Sample smp[5];
			for (int i = 0; i < 4; ++i)
			{
				double dx = 0, dy = 0;
				Displacement(p, cx[i], cy[i], &dx, &dy);
				smp[i].x = cx[i]; smp[i].y = cy[i]; smp[i].dx = dx; smp[i].dy = dy; smp[i].w = 1.0;
			}
			double cdx = 0, cdy = 0;
			Displacement(p, 0.0, 0.0, &cdx, &cdy);
			smp[4] = { 0.0, 0.0, cdx, cdy, 1.0 };
			Params sim;
			if (!FitWeighted(ModelType::Similarity, smp, 5, 0.5 * Diagonal(picture), sim))
				return false;
			a = sim.h[0]; b = sim.h[3]; tx = sim.h[2]; ty = sim.h[5];
		}
		const double s = std::sqrt(a * a + b * b);
		if (!(s > 0) || !std::isfinite(s))
			return false;
		out.logScale = std::log(s) / pairSeconds;
		out.angle = std::atan2(b, a) / pairSeconds;
		out.tx = tx / pairSeconds;
		out.ty = ty / pairSeconds;
		return true;
	}

	Params FromSimilarity(const SimilarityRates& r, double seconds)
	{
		const double s = std::exp(r.logScale * seconds);
		const double th = r.angle * seconds;
		return MakeSimilarity(s * std::cos(th), s * std::sin(th), r.tx * seconds, r.ty * seconds);
	}

	Params Interpolate(const Params& p, double fraction, const Rect& picture)
	{
		return ScaleMotion(p, fraction, picture);
	}

	Params TimeScale(const Params& p, double ratio, const Rect& picture)
	{
		return ScaleMotion(p, ratio, picture);
	}

	double MaxCornerDifference(const Params& a, const Params& b, const Rect& picture)
	{
		if (picture.Empty())
			return 0.0;
		double cx[5], cy[5];
		CorrectedCorners(picture, cx, cy);
		cx[4] = 0; cy[4] = 0;
		double worst = 0;
		for (int i = 0; i < 5; ++i)
		{
			double ax = 0, ay = 0, bx = 0, by = 0;
			Displacement(a, cx[i], cy[i], &ax, &ay);
			Displacement(b, cx[i], cy[i], &bx, &by);
			const double d = std::sqrt((ax - bx) * (ax - bx) + (ay - by) * (ay - by));
			worst = std::max(worst, d);
		}
		return worst / Diagonal(picture);
	}
}
