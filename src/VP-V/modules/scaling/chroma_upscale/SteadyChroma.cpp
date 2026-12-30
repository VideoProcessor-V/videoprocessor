// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.chroma_upscale (slot 120): STEADY CPU reference implementation (ENLARGE-02 section 7 / ref_enlarge2.py).
#include <pch.h>

#include <VP-V/modules/scaling/chroma_upscale/SteadyChroma.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCfl.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace SteadyChroma
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		inline int ClampIdx(int v, int lo, int hi)
		{
			return v < lo ? lo : (v > hi ? hi : v);
		}

		inline double ClampVal(double v, double lo, double hi)
		{
			return v < lo ? lo : (v > hi ? hi : v);
		}

		inline double FiniteOrZero(double v)
		{
			return std::isfinite(v) ? v : 0.0;
		}

                inline double FiniteOrMid(double v)
                {
                        return std::isfinite(v) ? v : Spec::kMidCode10;
                }

		using KernelFn = double (*)(double);

		// Separable 1D resample matching ref_enlarge2.py::resample exactly.
		Plane ResampleX(const Plane& src, const std::vector<double>& centres, KernelFn kernel, double step, double rad)
		{
			const int ow = static_cast<int>(centres.size());
			const int oh = src.h;
			const int n = src.w;
			const int r = static_cast<int>(std::ceil(rad * step)) + 1;
			Plane dst(ow, oh);
			if (n <= 0 || ow <= 0 || oh <= 0)
				return dst;

			std::vector<int> i0(static_cast<size_t>(ow));
			std::vector<double> wsum(static_cast<size_t>(ow), 0.0);
			std::vector<double> wtbl(static_cast<size_t>(ow) * static_cast<size_t>(2 * r + 1), 0.0);
			for (int x = 0; x < ow; ++x)
			{
				const double c = centres[static_cast<size_t>(x)];
				const int base = static_cast<int>(std::floor(c));
				i0[static_cast<size_t>(x)] = base;
				double ws = 0.0;
				for (int k = -r; k <= r; ++k)
				{
					const double w = kernel((static_cast<double>(base + k) - c) / step);
					wtbl[static_cast<size_t>(x) * static_cast<size_t>(2 * r + 1) + static_cast<size_t>(k + r)] = w;
					ws += w;
				}
				wsum[static_cast<size_t>(x)] = ws;
			}

			for (int y = 0; y < oh; ++y)
			{
				for (int x = 0; x < ow; ++x)
				{
					const int base = i0[static_cast<size_t>(x)];
					const double ws = wsum[static_cast<size_t>(x)];
					const double* wr = &wtbl[static_cast<size_t>(x) * static_cast<size_t>(2 * r + 1)];
					double acc = 0.0;
					for (int k = -r; k <= r; ++k)
					{
						const double w = wr[k + r];
						if (w != 0.0)
							acc += src.at(ClampIdx(base + k, 0, n - 1), y) * w;
					}
					dst.at(x, y) = (ws != 0.0) ? (acc / ws) : 0.0;
				}
			}
			return dst;
		}

		Plane ResampleY(const Plane& src, const std::vector<double>& centres, KernelFn kernel, double step, double rad)
		{
			const int ow = src.w;
			const int oh = static_cast<int>(centres.size());
			const int n = src.h;
			const int r = static_cast<int>(std::ceil(rad * step)) + 1;
			Plane dst(ow, oh);
			if (n <= 0 || ow <= 0 || oh <= 0)
				return dst;

			for (int y = 0; y < oh; ++y)
			{
				const double c = centres[static_cast<size_t>(y)];
				const int base = static_cast<int>(std::floor(c));
				double ws = 0.0;
				for (int k = -r; k <= r; ++k)
					ws += kernel((static_cast<double>(base + k) - c) / step);
				const double invW = (ws != 0.0) ? (1.0 / ws) : 0.0;
				for (int x = 0; x < ow; ++x)
					dst.at(x, y) = 0.0;
				for (int k = -r; k <= r; ++k)
				{
					const double w = kernel((static_cast<double>(base + k) - c) / step);
					if (w == 0.0) continue;
					const int yy = ClampIdx(base + k, 0, n - 1);
					const double wn = w * invW;
					for (int x = 0; x < ow; ++x)
						dst.at(x, y) += src.at(x, yy) * wn;
				}
			}
			return dst;
		}

		double ResampleClamped2D(const Plane& src, double cx, double cy, int xlo, int xhi, int ylo, int yhi, KernelFn kernel, int rad)
		{
			const int ix0 = static_cast<int>(std::floor(cx));
			const int iy0 = static_cast<int>(std::floor(cy));
			double wsx = 0.0, wsy = 0.0;
			for (int k = -rad - 1; k <= rad + 1; ++k)
			{
				wsx += kernel(static_cast<double>(ix0 + k) - cx);
				wsy += kernel(static_cast<double>(iy0 + k) - cy);
			}
			double acc = 0.0;
			for (int ky = -rad - 1; ky <= rad + 1; ++ky)
			{
				const double wy = kernel(static_cast<double>(iy0 + ky) - cy);
				if (wy == 0.0) continue;
				const int yy = ClampIdx(iy0 + ky, ylo, yhi);
				double row = 0.0;
				for (int kx = -rad - 1; kx <= rad + 1; ++kx)
				{
					const double wx = kernel(static_cast<double>(ix0 + kx) - cx);
					if (wx == 0.0) continue;
					row += wx * src.at(ClampIdx(ix0 + kx, xlo, xhi), yy);
				}
				acc += wy * row;
			}
			const double denom = wsx * wsy;
			return (denom != 0.0) ? (acc / denom) : 0.0;
		}

                Plane Shrink(const Plane& src, double sx, double sy, int fy, KernelFn kernel, double rad, int targetW = 0, int targetH = 0)
		{
                        const int ow = (targetW > 0) ? targetW : ((src.w + 1) / 2);
			std::vector<double> cx(static_cast<size_t>(ow));
			for (int i = 0; i < ow; ++i)
				cx[static_cast<size_t>(i)] = static_cast<double>(i) * 2.0 + sx;
			Plane tmp = ResampleX(src, cx, kernel, 2.0, rad);
			if (fy == 1)
				return tmp;
                        const int oh = (targetH > 0) ? targetH : ((src.h + 1) / 2);
			std::vector<double> cy(static_cast<size_t>(oh));
			for (int j = 0; j < oh; ++j)
				cy[static_cast<size_t>(j)] = static_cast<double>(j) * 2.0 + sy;
			return ResampleY(tmp, cy, kernel, 2.0, rad);
		}

		Plane Enlarge(const Plane& src, int H, int W, double sx, double sy, int fy, KernelFn kernel, double rad)
		{
			std::vector<double> cx(static_cast<size_t>(W));
			for (int x = 0; x < W; ++x)
				cx[static_cast<size_t>(x)] = (static_cast<double>(x) - sx) * 0.5;
			Plane tmp = ResampleX(src, cx, kernel, 1.0, rad);
			if (fy == 1)
				return tmp;
			std::vector<double> cy(static_cast<size_t>(H));
			for (int y = 0; y < H; ++y)
				cy[static_cast<size_t>(y)] = (static_cast<double>(y) - sy) * 0.5;
			return ResampleY(tmp, cy, kernel, 1.0, rad);
		}

		Plane Blur(const Plane& src, const double* k, int len)
		{
			const int r = len / 2;
			const int w = src.w, h = src.h;
			Plane hx(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					double acc = 0.0;
					for (int j = 0; j < len; ++j)
						acc += k[j] * src.at(ClampIdx(x + j - r, 0, w - 1), y);
					hx.at(x, y) = acc;
				}
			Plane dst(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					double acc = 0.0;
					for (int j = 0; j < len; ++j)
						acc += k[j] * hx.at(x, ClampIdx(y + j - r, 0, h - 1));
					dst.at(x, y) = acc;
				}
			return dst;
		}

		Plane SubPlane(const Plane& a, const Plane& b)
		{
			Plane o(a.w, a.h);
			for (size_t i = 0; i < a.v.size(); ++i) o.v[i] = a.v[i] - b.v[i];
			return o;
		}

		Plane MulPlane(const Plane& a, const Plane& b)
		{
			Plane o(a.w, a.h);
			for (size_t i = 0; i < a.v.size(); ++i) o.v[i] = a.v[i] * b.v[i];
			return o;
		}

		Plane AddScalar(const Plane& a, double s)
		{
			Plane o(a.w, a.h);
			for (size_t i = 0; i < a.v.size(); ++i) o.v[i] = a.v[i] + s;
			return o;
		}

		// ref_enlarge2.py::slope with safe zero/NaN guards for PULL=0 negative control.
		Plane ComputeSlope(const Plane& yl, const Plane& c, double pull)
		{
			const Plane y0 = AddScalar(yl, -Spec::kMidCode10);
			const Plane c0 = AddScalar(c, -Spec::kMidCode10);
			const Plane y = SubPlane(y0, Blur(y0, Spec::kB3, 3));
			const Plane ch = SubPlane(c0, Blur(c0, Spec::kB3, 3));
			const Plane yc = MulPlane(y, ch);
			const Plane yy = MulPlane(y, y);

			auto stats = [&](const double* k, int len, Plane& covOut, Plane& varOut) {
				const Plane m = Blur(y, k, len);
				const Plane mc = Blur(ch, k, len);
				const Plane myc = Blur(yc, k, len);
				const Plane myy = Blur(yy, k, len);
				covOut = Plane(y.w, y.h);
				varOut = Plane(y.w, y.h);
				for (size_t i = 0; i < y.v.size(); ++i)
				{
					covOut.v[i] = myc.v[i] - m.v[i] * mc.v[i];
					varOut.v[i] = (std::max)(0.0, myy.v[i] - m.v[i] * m.v[i]);
				}
			};

			Plane cn, vn, cw, vw;
			stats(Spec::kB3, 3, cn, vn);
			stats(Spec::kB7, 7, cw, vw);

			Plane raw(y.w, y.h);
			for (size_t i = 0; i < y.v.size(); ++i)
			{
				const double denomW = vw.v[i] + Spec::kEps;
				const double w = (denomW > 0.0) ? (cw.v[i] / denomW) : 0.0;
				const double denomN = vn.v[i] + pull;
				raw.v[i] = (denomN > 0.0) ? FiniteOrZero((cn.v[i] + pull * w) / denomN) : 0.0;
			}
			return Blur(raw, Spec::kB3, 3);
		}

		// ref_enlarge2.py::strength for one chroma channel.
		Plane ComputeStrength(const Plane& c, const Plane& yl, double sx, double sy, const DebugOverrides& overrides)
		{
			const int w = c.w, h = c.h;
			const int wt = (w + Spec::kTile - 1) / Spec::kTile;
			const int ht = (h + Spec::kTile - 1) / Spec::kTile;
			if (overrides.forceMZero) return Plane(wt, ht, 0.0);
			if (overrides.forceMOne) return Plane(wt, ht, 1.0);

			const Plane c2 = Shrink(c, sx, sy, 2, KernelCub, 2.0);
			const Plane y2 = Shrink(yl, sx, sy, 2, KernelHerm, 1.0);
			const Plane s2 = ComputeSlope(y2, c2, overrides.pull);
			const Plane a2 = Enlarge(s2, h, w, sx, sy, 2, KernelLin, 1.0);
			const Plane y2Up = Enlarge(y2, h, w, sx, sy, 2, KernelK4, static_cast<double>(Spec::kK4Radius));
			const Plane c2Up = Enlarge(c2, h, w, sx, sy, 2, KernelK4, static_cast<double>(Spec::kK4Radius));

			Plane tpd(wt, ht, 0.0);
			Plane tpp(wt, ht, 0.0);
			constexpr double kInvTileArea = 1.0 / static_cast<double>(Spec::kTile * Spec::kTile);
			for (int ty = 0; ty < ht; ++ty)
			{
				for (int tx = 0; tx < wt; ++tx)
				{
					double spd = 0.0, spp = 0.0;
					for (int ly = 0; ly < Spec::kTile; ++ly)
					{
						const int y = (std::min)(ty * Spec::kTile + ly, h - 1);
						for (int lx = 0; lx < Spec::kTile; ++lx)
						{
							const int x = (std::min)(tx * Spec::kTile + lx, w - 1);
							const double p = a2.at(x, y) * (yl.at(x, y) - y2Up.at(x, y));
							const double d = c.at(x, y) - c2Up.at(x, y);
							spd += p * d;
							spp += p * p;
						}
					}
					tpd.at(tx, ty) = spd * kInvTileArea;
					tpp.at(tx, ty) = spp * kInvTileArea;
				}
			}

			const Plane num = Blur(tpd, Spec::kB5, 5);
			const Plane den = Blur(tpp, Spec::kB5, 5);
			Plane m(wt, ht, 0.0);
			for (size_t i = 0; i < m.v.size(); ++i)
			{
				const double dd = den.v[i] + Spec::kReg;
				const double ratio = (dd > 0.0) ? FiniteOrZero(num.v[i] / dd) : 0.0;
				m.v[i] = std::pow(ClampVal(ratio, 0.0, 1.0), Spec::kPower);
			}
			return m;
		}

		// Upsample tile-grid M to chroma grid using ref_enlarge2.py line 87.
		Plane EnlargeStrength(const Plane& mTile, int w, int h)
		{
			std::vector<double> cx(static_cast<size_t>(w));
			for (int x = 0; x < w; ++x)
				cx[static_cast<size_t>(x)] = (static_cast<double>(x) + 0.5) / static_cast<double>(Spec::kTile) - 0.5;
			std::vector<double> cy(static_cast<size_t>(h));
			for (int y = 0; y < h; ++y)
				cy[static_cast<size_t>(y)] = (static_cast<double>(y) + 0.5) / static_cast<double>(Spec::kTile) - 0.5;
			return ResampleY(ResampleX(mTile, cx, KernelLin, 1.0, 1.0), cy, KernelLin, 1.0, 1.0);
		}

		// ref_enlarge2.py::ends: min/max of self and 4 direct neighbours.
		void ComputeEnds(const Plane& c, Plane& loOut, Plane& hiOut)
		{
			const int w = c.w, h = c.h;
			loOut = Plane(w, h);
			hiOut = Plane(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double v0 = c.at(x, y);
					const double vu = c.at(x, ClampIdx(y - 1, 0, h - 1));
					const double vd = c.at(x, ClampIdx(y + 1, 0, h - 1));
					const double vl = c.at(ClampIdx(x - 1, 0, w - 1), y);
					const double vr = c.at(ClampIdx(x + 1, 0, w - 1), y);
					loOut.at(x, y) = (std::min)({ v0, vu, vd, vl, vr });
					hiOut.at(x, y) = (std::max)({ v0, vu, vd, vl, vr });
				}
		}

		Plane Crop(const Plane& p, int x0, int y0, int w, int h, double scale)
		{
			Plane o(w, h);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					o.at(x, y) = p.at(x0 + x, y0 + y) * scale;
			return o;
		}
	}

	double BesselI0(double x)
	{
		const double t = 0.25 * x * x;
		double sum = 1.0;
		double term = 1.0;
		for (int k = 1; k <= 20; ++k)
		{
			term *= t / (static_cast<double>(k) * static_cast<double>(k));
			sum += term;
			if (term < 1e-16 * sum)
				break;
		}
		return sum;
	}

	double KernelK4(double d)
	{
		const double ad = std::fabs(d);
		if (ad >= static_cast<double>(Spec::kK4Radius))
			return 0.0;
		static const double kInvI0Beta = 1.0 / BesselI0(Spec::kK4Beta);
		const double sinc = (ad < 1e-12) ? 1.0 : (std::sin(kPi * ad) / (kPi * ad));
		const double u = ad / static_cast<double>(Spec::kK4Radius);
		const double root = std::sqrt((std::max)(0.0, 1.0 - u * u));
		return sinc * BesselI0(Spec::kK4Beta * root) * kInvI0Beta;
	}

	double KernelHerm(double d)
	{
		const double ad = (std::min)(std::fabs(d), 1.0);
		return (1.0 - ad) * (1.0 - ad) * (1.0 + 2.0 * ad);
	}

	double KernelCub(double d)
	{
		const double ad = std::fabs(d);
		if (ad < 1.0)
			return 1.5 * ad * ad * ad - 2.5 * ad * ad + 1.0;
		if (ad < 2.0)
			return -0.5 * ad * ad * ad + 2.5 * ad * ad - 4.0 * ad + 2.0;
		return 0.0;
	}

	double KernelLin(double d)
	{
		return (std::max)(0.0, 1.0 - std::fabs(d));
	}

	Result Upsample(
		const Plane& Y,
		const Plane& Cb,
		const Plane& Cr,
		double shiftX,
		double shiftY,
		const ActiveRect& activeRect,
		int colorDepth,
		const DebugOverrides& overrides)
	{
		Result res;
		res.cb = Cb;
		res.cr = Cr;
		const int W = Y.w, H = Y.h, cw = Cb.w, ch = Cb.h;
		if (W <= 0 || H <= 0 || cw <= 0 || ch <= 0 || Cr.w != cw || Cr.h != ch)
		{
			res.status = "steady chroma: invalid plane sizes";
			return res;
		}
		if (cw == W && ch == H)
		{
			res.status = "4:4:4: nothing to upsample";
			return res;
		}
		if (cw > W || ch > H)
		{
			res.status = "steady chroma: chroma plane larger than luma";
			return res;
		}
                if (!IsValidColorDepth(colorDepth))
                {
                        res.status = "steady chroma: unsupported color depth";
                        return res;
                }
                if (overrides.isInterlaced)
                {
                        res.status = "steady chroma: interlaced input not supported (progressive only)";
                        return res;
                }

                const bool okFx2 = (W >= 2) && ((cw == (W + 1) / 2) || (cw == W / 2));
                const bool okFy1or2 = (ch == H) || ((H >= 2) && ((ch == (H + 1) / 2) || (ch == H / 2)));
                if (!okFx2 || !okFy1or2)
                {
                        res.status = "steady chroma: unsupported subsampling factor (only 4:2:0 and 4:2:2 supported)";
                        return res;
                }
                const double fx = 2.0;
                const double fyRaw = (ch == H) ? 1.0 : 2.0;
                const int fy = (ch == H) ? 1 : 2;
		const ActiveRect r = activeRect.Resolve(W, H);
		const ChromaUpscale::Rect cr = ChromaUpscale::ChromaRect(r, fx, fyRaw, cw, ch, shiftX, shiftY, W, H);
		const int rw = r.Width(), rh = r.Height();
		const int pcw = cr.W(), pch = cr.H();

		// Local siting inside the active picture crop (matches ref_enlarge2.py: s = shift + 0.5 on whole frame).
		const double sxLocal = (static_cast<double>(cr.x0) + 0.5) * fx + shiftX - 0.5 - static_cast<double>(r.left);
		const double syLocal = (fy == 2)
			? ((static_cast<double>(cr.y0) + 0.5) * fyRaw + shiftY - 0.5 - static_cast<double>(r.top))
			: 0.0;

		const double to10 = DepthTo10BitScale(colorDepth);
		const double from10 = 1.0 / to10;

		const Plane yCrop = Crop(Y, r.left, r.top, rw, rh, to10);
		const Plane cbCrop = Crop(Cb, cr.x0, cr.y0, pcw, pch, to10);
		const Plane crCrop = Crop(Cr, cr.x0, cr.y0, pcw, pch, to10);

                const Plane yl = Shrink(yCrop, sxLocal, syLocal, fy, KernelHerm, 1.0, pcw, pch);
		const Plane ylUp = Enlarge(yl, rh, rw, sxLocal, syLocal, fy, KernelK4, static_cast<double>(Spec::kK4Radius));

		auto runChannel = [&](const Plane& cPlane) -> Plane {
			const Plane mTile = ComputeStrength(cPlane, yl, sxLocal, syLocal, overrides);
			const Plane m = EnlargeStrength(mTile, pcw, pch);
			const Plane s = ComputeSlope(yl, cPlane, overrides.pull);
			const Plane ma = MulPlane(m, s);
			const Plane aUp = Enlarge(ma, rh, rw, sxLocal, syLocal, fy, KernelLin, 1.0);
			Plane loC, hiC;
			ComputeEnds(cPlane, loC, hiC);
			const Plane lo = Enlarge(loC, rh, rw, sxLocal, syLocal, fy, KernelLin, 1.0);
			const Plane hi = Enlarge(hiC, rh, rw, sxLocal, syLocal, fy, KernelLin, 1.0);
			const Plane bRaw = Enlarge(cPlane, rh, rw, sxLocal, syLocal, fy, KernelK4, static_cast<double>(Spec::kK4Radius));
			Plane o(rw, rh);
			for (size_t i = 0; i < o.v.size(); ++i)
			{
				const double lv = lo.v[i];
				const double hv = hi.v[i];
				const double q = ClampVal(bRaw.v[i], lv, hv);
				const double b = q + Spec::kSoft * (bRaw.v[i] - q);
				const double z = Spec::kRoom * (hv - lv) + Spec::kFloor;
				const double pred = b + aUp.v[i] * (yCrop.v[i] - ylUp.v[i]);
                                o.v[i] = FiniteOrMid(ClampVal(pred, lv - z, hv + z)) * from10;
			}
			return o;
		};

		const Plane outCbActive = runChannel(cbCrop);
		const Plane outCrActive = runChannel(crCrop);

		res.cb = Plane(W, H);
		res.cr = Plane(W, H);
		for (int y = 0; y < H; ++y)
		{
			for (int x = 0; x < W; ++x)
			{
				if (x >= r.left && x < r.right && y >= r.top && y < r.bottom)
				{
					res.cb.at(x, y) = outCbActive.at(x - r.left, y - r.top);
					res.cr.at(x, y) = outCrActive.at(x - r.left, y - r.top);
				}
				else
				{
					// Bar region: clamp K4 taps strictly to the bar's own side (never pull from active picture).
					int xlo = 0, xhi = cw - 1, ylo = 0, yhi = ch - 1;
					if (x < r.left) xhi = (std::max)(cr.x0 - 1, 0);
					else if (x >= r.right) xlo = (std::min)(cr.x1, cw - 1);
					if (y < r.top) yhi = (std::max)(cr.y0 - 1, 0);
					else if (y >= r.bottom) ylo = (std::min)(cr.y1, ch - 1);
					const double uPlane = (static_cast<double>(x) + 0.5 - shiftX) / fx - 0.5;
					const double vPlane = (static_cast<double>(y) + 0.5 - shiftY) / fyRaw - 0.5;
                                        const double bCb = ResampleClamped2D(Cb, uPlane, vPlane, xlo, xhi, ylo, yhi, KernelK4, Spec::kK4Radius);
                                        const double bCr = ResampleClamped2D(Cr, uPlane, vPlane, xlo, xhi, ylo, yhi, KernelK4, Spec::kK4Radius);
                                        res.cb.at(x, y) = std::isfinite(bCb) ? bCb : (Spec::kMidCode10 * from10);
                                        res.cr.at(x, y) = std::isfinite(bCr) ? bCr : (Spec::kMidCode10 * from10);
				}
			}
		}

		res.status = "ok";
		return res;
	}
}
