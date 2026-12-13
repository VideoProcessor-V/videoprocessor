// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <limits>
#include "CppUnitTest.h"

// K7-1: OutputDomainMap (CPU). Source-plane points and vectors to output pixels: identity, crop / letterbox, the P0 re-base
// plane, the NLS stretch (the hook's law, inverted), block vectors, determinism. The shader mapping is a WARP test for K7-2.

#include <VP-V/modules/output/dither/OutputDomainMap.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include <VP-V/modules/output/dither/SigmaDeltaDomain.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace OutputDomainMapTestsNs
{
	using namespace OutputDomainMap;

	inline void Require(bool ok, const wchar_t* what) { Assert::IsTrue(ok, what); }
	inline bool Near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

	inline Box MakeBox(double l, double t, double r, double b) { Box x; x.left = l; x.top = t; x.right = r; x.bottom = b; return x; }

	// 1920x1080 raster, 2.39 letterbox active picture rows 140..940, scaled 2x into a 3840x2160 output with bars.
	inline Config Letterbox()
	{
		Config c = Config::Identity(1920, 1080);
		c.active = MakeBox(0, 140, 1920, 940);
		c.output = MakeBox(0, 280, 3840, 1880);
		return c;
	}

	inline Config WithNls(double ratio, double curve, int geometry, double protection, bool vertical)
	{
		Config c = Config::Identity(1920, 1080);
		c.nls.active = true;
		c.nls.ratio = ratio;
		c.nls.curve = curve;
		c.nls.geometry = geometry;
		c.nls.centerProtection = protection;
		c.nls.vertical = vertical;
		return c;
	}

	TEST_CLASS(OutputDomainMapTests)
	{
	public:
		TEST_METHOD(IdentityMapsPointsAndVectorsUnchanged)
		{
			const Config c = Config::Identity(1920, 1080);
			Require(IsValid(c) && IsIdentity(c), L"identity config");
			for (double x : { 0.0, 1.5, 960.0, 1919.0 })
				for (double y : { 0.0, 7.25, 540.0, 1079.0 })
				{
					const Result p = MapPoint(c, x, y);
					Require(p.x == x && p.y == y && p.inside && p.valid, L"point unchanged");
					const Result v = MapVector(c, x, y, -3.5, 2.0);
					Require(Near(v.x, -3.5, 1e-9) && Near(v.y, 2.0, 1e-9) && v.valid, L"vector unchanged (a raster-edge start or end may be flagged outside)");
				}
			Config bad;   // zero raster: not valid
			Require(!IsValid(bad) && IsIdentity(bad), L"an invalid map is the identity");
			const Result b = MapPoint(bad, 12.0, 34.0);
			Require(!b.valid && b.x == 12.0 && b.y == 34.0, L"invalid: input returned, flagged");
		}

		TEST_METHOD(CropAndOutputScale)
		{
			const Config c = Letterbox();
			Require(IsValid(c) && !IsIdentity(c), L"valid, not identity");
			Result p = MapPoint(c, 960.0, 540.0);
			Require(Near(p.x, 1920.0, 1e-9) && Near(p.y, 1080.0, 1e-9) && p.inside, L"active centre lands at the output centre");
			p = MapPoint(c, 0.0, 140.0);
			Require(Near(p.x, 0.0, 1e-9) && Near(p.y, 280.0, 1e-9), L"top-left of the active picture lands at the letterbox corner");
			p = MapPoint(c, 1920.0, 940.0);
			Require(Near(p.x, 3840.0, 1e-9) && Near(p.y, 1880.0, 1e-9), L"bottom-right");
			p = MapPoint(c, 960.0, 100.0);
			Require(!p.inside && Near(p.y, 200.0, 1e-9), L"a point in the bar is outside and extends linearly");
			const Result v = MapVector(c, 400.0, 500.0, 20.0, -4.0);
			Require(Near(v.x, 40.0, 1e-9) && Near(v.y, -8.0, 1e-9) && v.inside, L"a vector scales by the output scale");
			const Result out = MapVector(c, 400.0, 150.0, 0.0, -30.0);
			Require(!out.inside, L"a vector that leaves the active picture is flagged");
			const double nan = std::numeric_limits<double>::quiet_NaN();   // GEM-SD-VECTORS MUST-6
			const Result bad = MapVector(c, 400.0, 500.0, nan, 1.0);
			Require(!bad.valid && bad.x == 0.0 && bad.y == 0.0, L"a non-finite vector is invalid and zero");
			// A presentation crop left and right: only the inner picture is shown.
			Config pc = c;
			pc.active = MakeBox(48, 140, 1872, 940);
			p = MapPoint(pc, 48.0, 140.0);
			Require(Near(p.x, 0.0, 1e-9), L"presentation crop: the crop edge is the output edge");
			p = MapPoint(pc, 10.0, 540.0);
			Require(!p.inside, L"cropped-off columns are outside");
			// Default output = the active picture's size at the origin.
			Config d = Config::Identity(1920, 1080);
			d.active = MakeBox(0, 140, 1920, 940);
			p = MapPoint(d, 100.0, 240.0);
			Require(Near(p.x, 100.0, 1e-9) && Near(p.y, 100.0, 1e-9), L"no output box: crop only shifts the origin");
		}

		TEST_METHOD(RebaseChangesThePlaneNotTheOutputPosition)
		{
			Config c = Letterbox();
			const Result before = MapPoint(c, 700.0, 300.0);
			c.rebase.factorX = 0.5;
			c.rebase.factorY = 0.5;
			const Result after = MapPoint(c, 700.0, 300.0);
			Require(Near(before.x, after.x, 1e-9) && Near(before.y, after.y, 1e-9), L"the re-base cancels in the output position");
			const Result plane = PlanePoint(c, 700.0, 300.0);
			Require(Near(plane.x, 350.0, 1e-9) && Near(plane.y, 150.0, 1e-9), L"the working plane is the raster scaled by the factor");
			double pw, ph, sx, sy;
			PlaneSize(c, pw, ph);
			OutputScale(c, sx, sy);
			Require(Near(pw, 960.0, 1e-9) && Near(ph, 400.0, 1e-9), L"plane size");
			Require(Near(sx, 4.0, 1e-9) && Near(sy, 4.0, 1e-9), L"the scaler applies 4x on the half-size plane");
			Require(!after.rebaseFading, L"settled");
			c.rebase.fadeWeight = 0.4;
			Require(MapPoint(c, 1.0, 141.0).rebaseFading && MapVector(c, 1.0, 141.0, 1.0, 1.0).rebaseFading, L"a crossfading re-base is reported");
			c.rebase.factorX = 0.0;
			Require(!IsValid(c), L"a zero factor is invalid");
			// Per-axis factors.
			Config a = Letterbox();
			a.rebase.factorX = 0.5;
			a.rebase.factorY = 1.0;
			double w, h;
			PlaneSize(a, w, h);
			OutputScale(a, sx, sy);
			Require(Near(w, 960.0, 1e-9) && Near(h, 800.0, 1e-9) && Near(sx, 4.0, 1e-9) && Near(sy, 2.0, 1e-9), L"per-axis re-base");
		}

		TEST_METHOD(NlsEndpointsCentreAndInverse)
		{
			const double ratio = 1.4, curve = 2.0;
			for (int geometry = 0; geometry < 2; ++geometry)
			{
				const Config c = WithNls(ratio, curve, geometry, geometry ? 0.2 : 0.0, false);
				Require(IsValid(c) && !IsIdentity(c), L"NLS active is not identity");
				Require(Near(MapPoint(c, 0.0, 500.0).x, 0.0, 1e-6) && Near(MapPoint(c, 1920.0, 500.0).x, 1920.0, 1e-6), L"edges are fixed");
				Require(Near(MapPoint(c, 960.0, 500.0).x, 960.0, 1e-6), L"centre is fixed");
				double prev = -1.0;
				for (int i = 0; i <= 1920; i += 16)
				{
					const Result p = MapPoint(c, static_cast<double>(i), 500.0);
					Require(p.x > prev, L"strictly monotone");
					prev = p.x;
					// The inverse: pushing the output coordinate through the hook's forward law returns the source coordinate.
					const double back = detail::NlsForward(p.x / 1920.0, ratio, curve, geometry, geometry ? 0.2 : 0.0) * 1920.0;
					Require(Near(back, static_cast<double>(i), 1e-6), L"source -> output is the inverse of the hook's map");
					Require(Near(p.y, 500.0, 1e-9), L"the other axis is linear");
				}
			}
		}

		TEST_METHOD(NlsScalesVectorsByTheLocalSlope)
		{
			const Config c = WithNls(1.4, 2.0, 0, 0.0, false);
			// geometry 0, ratio 1.4, curve 2: hook slope at the centre 1.4 -> output slope 1/1.4; at the edge 1.4 - 0.4 * 2 = 0.6 -> 1/0.6.
			const Result centre = MapVector(c, 960.0 - 0.5, 540.0, 1.0, 0.0);
			Require(Near(centre.x, 1.0 / 1.4, 2e-4), L"centre: vectors shrink by the ratio");
			const Result edge = MapVector(c, 1919.0 - 0.5, 540.0, 1.0, 0.0);
			Require(Near(edge.x, 1.0 / 0.6, 0.02), L"edge: vectors grow by 1 / edge slope");
			const Result vert = MapVector(c, 960.0, 540.0, 0.0, 5.0);
			Require(Near(vert.y, 5.0, 1e-9), L"the unwarped axis is untouched");
			// Vertical warp.
			const Config v = WithNls(1.4, 2.0, 0, 0.0, true);
			const Result vc = MapVector(v, 960.0, 540.0 - 0.5, 0.0, 1.0);
			Require(Near(vc.y, 1.0 / 1.4, 2e-4) && Near(vc.x, 0.0, 1e-9), L"vertical axis warped");
		}

		TEST_METHOD(NlsInactiveAndStrengthAndClamps)
		{
			Config c = WithNls(1.4, 2.0, 0, 0.0, false);
			c.nls.active = false;
			Require(IsIdentity(c) && MapPoint(c, 300.0, 200.0).x == 300.0, L"inactive NLS is linear");
			c.nls.active = true;
			c.nls.strength = 0.0;
			Require(IsIdentity(c), L"strength 0 is linear");
			c.nls.strength = 1.0;
			c.nls.ratio = 1.0;
			Require(IsIdentity(c), L"ratio 1 is linear");
			Config big = WithNls(3.0, 2.0, 0, 0.0, false), cap = WithNls(1.5, 2.0, 0, 0.0, false);
			Require(Near(MapPoint(big, 400.0, 1.0).x, MapPoint(cap, 400.0, 1.0).x, 1e-9), L"the ratio is clamped to the hook's 1.5");
			Config half = WithNls(1.4, 2.0, 0, 0.0, false), full = WithNls(1.2, 2.0, 0, 0.0, false);
			half.nls.strength = 0.5;
			Require(Near(MapPoint(half, 400.0, 1.0).x, MapPoint(full, 400.0, 1.0).x, 1e-9), L"strength blends the ratio toward 1");
			// Outside the picture the map extends linearly and continuously.
			const Config c2 = WithNls(1.4, 2.0, 0, 0.0, false);
			const double a = MapPoint(c2, -1.0, 100.0).x, b = MapPoint(c2, 0.0, 100.0).x, d = MapPoint(c2, -2.0, 100.0).x;
			Require(!MapPoint(c2, -1.0, 100.0).inside && Near(b - a, a - d, 1e-6), L"linear extension left of the edge");
		}

		TEST_METHOD(BlockVectorsOfAPan)
		{
			// A pan of (+20, 0) px on every block, mapped through the letterbox: 2x, blocks outside the picture are dropped.
			const Config c = Letterbox();
			CameraModel::Rect pic;
			pic.left = 0; pic.top = 140; pic.right = 1920; pic.bottom = 940;
			const int gw = 120, gh = 50;
			std::vector<float> mx(static_cast<size_t>(gw) * gh, 20.0f), my(static_cast<size_t>(gw) * gh, 0.0f), ox, oy;
			std::vector<uint8_t> inside;
			Require(MapBlockVectors(c, pic, gw, gh, 16.0, mx, my, ox, oy, inside), L"mapped");
			Require(Near(ox[static_cast<size_t>(25) * gw + 60], 40.0, 1e-4) && Near(oy[static_cast<size_t>(25) * gw + 60], 0.0, 1e-4), L"mid block");
			Require(inside[static_cast<size_t>(25) * gw + 60] == 1, L"mid block inside");
			// The last column's vector ends beyond the right edge: flagged and zeroed.
			Require(inside[static_cast<size_t>(25) * gw + 119] == 0 && Near(ox[static_cast<size_t>(25) * gw + 119], 40.0, 1e-3), L"edge block leaving the picture: flagged, vector kept");
			// Invalid map: zeros and false.
			Config bad;
			Require(!MapBlockVectors(bad, pic, gw, gh, 16.0, mx, my, ox, oy, inside) && ox[0] == 0.0f, L"invalid map: no vectors");
			// Picture-centred points agree with raster points.
			const Result a = MapPictureCentred(c, pic, 0.0, 0.0), b = MapPoint(c, 960.0, 540.0);
			Require(a.x == b.x && a.y == b.y, L"picture centre is the raster point");
		}

		TEST_METHOD(NlsMonotoneAtTheParameterCorners)
		{
			for (double ratio : { 1.05, 1.5 })
				for (double curve : { 1.0, 2.9 })
					for (double prot : { 0.0, 0.2, 0.45 })
						for (int geometry = 0; geometry < 2; ++geometry)
						{
							double prev = -1.0;
							for (int i = 0; i <= 1000; ++i)
							{
								const double f = detail::NlsForward(i / 1000.0, ratio, curve, geometry, prot);
								Require(f >= prev - 1e-12, L"hook map is monotone at the corners");
								prev = f;
							}
						}
			Require(!MapPoint(Config::Identity(100, 100), std::nan(""), 1.0).valid, L"non-finite input: valid = false");
		}

		TEST_METHOD(Deterministic)
		{
			const Config c = WithNls(1.37, 2.4, 1, 0.15, false);
			for (double x : { 3.3, 411.7, 1500.2 })
			{
				const Result a = MapPoint(c, x, 77.0), b = MapPoint(c, x, 77.0);
				Require(std::memcmp(&a.x, &b.x, sizeof(double)) == 0, L"bit-identical");
			}
		}

		// GEM-SD-VECTORS MUST-6 adversarial test: MapVector MUST reject non-finite displacements (NaN, +-Inf) in vx/vy
		// and finite displacements that overflow or invalidate the endpoint, returning valid == false, inside == false,
		// and finite zero displacement (0.0, 0.0) so NaN/Inf never propagates downstream.
		TEST_METHOD(MapVectorRejectsNonFiniteDisplacementAndEndpoint)
		{
			const Config c = Letterbox();   // active (0,140)-(1920,940) -> output (0,280)-(3840,1880), 2x scale
			const double startX = 400.0, startY = 500.0;
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();
			const double maxD = (std::numeric_limits<double>::max)();

			// Same-input finite-vector positive control: identical config and start point map cleanly with 2x scale.
			const Result ok = MapVector(c, startX, startY, 20.0, -4.0);
			Require(ok.valid && ok.inside && detail::Fin(ok.x) && detail::Fin(ok.y), L"positive control: finite vector valid and inside");
			Require(Near(ok.x, 40.0, 1e-9) && Near(ok.y, -8.0, 1e-9), L"positive control: finite vector scales by 2x");

			// Same-input negative control (Rule 3): naive unguarded endpoint subtraction e.x - s.x produces non-finite
			// values on NaN, +Inf, and finite overflow displacements (proving the hazard is real on these inputs).
			{
				const Result s = MapPoint(c, startX, startY);
				Require(s.valid && s.inside, L"start point valid and inside");
				const Result eNan = MapPoint(c, startX + nan, startY);
				const Result eInf = MapPoint(c, startX + inf, startY);
				const Result eOvf = MapPoint(c, startX + maxD, startY);
				Require(!detail::Fin(eNan.x - s.x), L"Negative control: naive e.x - s.x leaks NaN");
				Require(!detail::Fin(eInf.x - s.x), L"Negative control: naive e.x - s.x leaks +Inf");
				Require(!detail::Fin(eOvf.x - s.x), L"Negative control: finite DBL_MAX on 2x scale overflows e.x - s.x to +Inf");
			}

			auto checkRejected = [](const Result& r, const wchar_t* label)
			{
				Require(!r.valid, label);
				Require(!r.inside, label);
				Require(detail::Fin(r.x) && detail::Fin(r.y), label);
				Require(r.x == 0.0 && r.y == 0.0, label);
			};

			// 1. Non-finite displacements in vx / vy (NaN, +Inf, -Inf):
			checkRejected(MapVector(c, startX, startY, nan, 0.0), L"NaN vx must be rejected with finite (0, 0)");
			checkRejected(MapVector(c, startX, startY, 0.0, nan), L"NaN vy must be rejected with finite (0, 0)");
			checkRejected(MapVector(c, startX, startY, nan, nan), L"NaN vx/vy must be rejected with finite (0, 0)");
			checkRejected(MapVector(c, startX, startY, inf, 0.0), L"+Inf vx must be rejected with finite (0, 0)");
			checkRejected(MapVector(c, startX, startY, 0.0, inf), L"+Inf vy must be rejected with finite (0, 0)");
			checkRejected(MapVector(c, startX, startY, -inf, 1.0), L"-Inf vx must be rejected with finite (0, 0)");
			checkRejected(MapVector(c, startX, startY, 1.0, -inf), L"-Inf vy must be rejected with finite (0, 0)");

			// Non-finite displacement on an invalid map config MUST still return finite (0, 0), never echo NaN/Inf.
			const Config invalidCfg;
			checkRejected(MapVector(invalidCfg, startX, startY, nan, 1.0), L"NaN vx on invalid config must not echo NaN");
			checkRejected(MapVector(invalidCfg, startX, startY, 1.0, inf), L"+Inf vy on invalid config must not echo +Inf");

			// 2. Finite displacement causing mapped endpoint overflow (!Fin(dx) / !Fin(dy)) on 2x output scale:
			checkRejected(MapVector(c, startX, startY, maxD, 0.0), L"finite +DBL_MAX vx overflowing mapped endpoint must be rejected");
			checkRejected(MapVector(c, startX, startY, -maxD, 0.0), L"finite -DBL_MAX vx overflowing mapped endpoint must be rejected");
			checkRejected(MapVector(c, startX, startY, 0.0, maxD), L"finite +DBL_MAX vy overflowing mapped endpoint must be rejected");
			checkRejected(MapVector(c, startX, startY, 0.0, -maxD), L"finite -DBL_MAX vy overflowing mapped endpoint must be rejected");

			// 3. Finite displacement causing endpoint sum overflow (x + vx == +Inf -> !e.valid) on valid identity map:
			const Config id = Config::Identity(1920, 1080);
			const double bigX = 1.0e308;
			Require(MapPoint(id, bigX, 500.0).valid, L"start point at 1e308 is finite and valid");
			Require(!MapPoint(id, bigX + bigX, 500.0).valid, L"Negative control: finite bigX + bigX overflows endpoint to invalid +Inf");
			const Result bigOk = MapVector(id, bigX, 500.0, -1.0e307, 2.0);
			Require(bigOk.valid && detail::Fin(bigOk.x) && detail::Fin(bigOk.y), L"positive control: finite non-overflowing step from bigX stays valid");
			checkRejected(MapVector(id, bigX, 500.0, bigX, 0.0), L"finite vx overflowing x + vx to +Inf (!e.valid) must be rejected");

			// 4. Downstream MapBlockVectors isolation: a NaN block produces finite (0, 0) and inside == 0 while its neighbor maps cleanly.
			Config scale2 = Config::Identity(1920, 1080);
			scale2.output = MakeBox(0, 0, 3840, 2160);
			CameraModel::Rect fullPic;
			fullPic.left = 0; fullPic.top = 0; fullPic.right = 1920; fullPic.bottom = 1080;
			const std::vector<float> mx = { 20.0f, std::numeric_limits<float>::quiet_NaN() };
			const std::vector<float> my = { 4.0f, 1.0f };
			std::vector<float> ox, oy;
			std::vector<uint8_t> inside;
			Require(MapBlockVectors(scale2, fullPic, 2, 1, 16.0, mx, my, ox, oy, inside), L"MapBlockVectors succeeds on valid config");
			Require(inside[0] == 1 && Near(ox[0], 40.0, 1e-4) && Near(oy[0], 8.0, 1e-4), L"finite neighbor block maps normally");
			Require(inside[1] == 0 && CameraModel::IsFiniteBits(ox[1]) && CameraModel::IsFiniteBits(oy[1]) && ox[1] == 0.0f && oy[1] == 0.0f,
				L"NaN block in MapBlockVectors must yield finite (0, 0) and inside == 0");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Audit04InvalidPointInsideFlagNanVectorOriginAndFloatCastOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Audit04InvalidPointInsideFlagNanVectorOriginAndFloatCastOverflow)
		{
			const Config c = Letterbox();
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();

			// 1. Invalid config or non-finite input point must set inside == false alongside valid == false.
			const Result badCfgPt = MapPoint(Config{}, 500.0, 500.0);
			Require(!badCfgPt.valid && !badCfgPt.inside, L"DITH-P1-04: MapPoint on invalid Config must report inside == false");
			const Result nanPt = MapPoint(c, nan, 500.0);
			Require(!nanPt.valid && !nanPt.inside, L"DITH-P1-04: MapPoint on NaN coordinate must report inside == false");

			// 2. Non-finite vector origin (x or y) on a valid 2x scaled Config must zero (x, y) and mark invalid (never return unscaled vx, vy).
			const Result nanStartX = MapVector(c, nan, 500.0, 20.0, -4.0);
			Require(!nanStartX.valid && !nanStartX.inside && nanStartX.x == 0.0 && nanStartX.y == 0.0,
				L"DITH-P1-04: NaN start x in MapVector must return finite (0, 0) instead of unscaled (vx, vy)");
			const Result infStartY = MapVector(c, 500.0, inf, 20.0, -4.0);
			Require(!infStartY.valid && !infStartY.inside && infStartY.x == 0.0 && infStartY.y == 0.0,
				L"DITH-P1-04: +Inf start y in MapVector must return finite (0, 0)");

			// Positive control: finite start + finite vector on the same 2x Letterbox config scales by 2x.
			const Result okVec = MapVector(c, 500.0, 500.0, 20.0, -4.0);
			Require(okVec.valid && okVec.inside && Near(okVec.x, 40.0, 1e-9) && Near(okVec.y, -8.0, 1e-9),
				L"Positive control: finite start and vector scale cleanly by 2x");

			// 3. MapBlockVectors must reject double->float overflow (2.0 * FLT_MAX -> +Inf float) to finite (0.0f, 0.0f) and inside == 0.
			Config scale2 = Config::Identity(1920, 1080);
			scale2.output = MakeBox(0, 0, 3840, 2160);
			CameraModel::Rect fullPic;
			fullPic.left = 0; fullPic.top = 0; fullPic.right = 1920; fullPic.bottom = 1080;
			const float fltMax = (std::numeric_limits<float>::max)();
			const std::vector<float> mx = { fltMax, 12.0f };
			const std::vector<float> my = { 1.0f, -3.0f };
			std::vector<float> ox, oy;
			std::vector<uint8_t> inside;
			Require(MapBlockVectors(scale2, fullPic, 2, 1, 16.0, mx, my, ox, oy, inside),
				L"MapBlockVectors returns true on valid config");
			Require(inside[0] == 0 && CameraModel::IsFiniteBits(ox[0]) && CameraModel::IsFiniteBits(oy[0]) &&
				ox[0] == 0.0f && oy[0] == 0.0f,
				L"DITH-P1-04: double->float overflow in MapBlockVectors must sanitize to (0.0f, 0.0f) and inside == 0");
			Require(inside[1] == 1 && Near(ox[1], 24.0, 1e-4) && Near(oy[1], -6.0, 1e-4),
				L"Positive control: neighboring finite block maps normally");

			// 4. Empty picture or non-positive blockSize must fail cleanly with zeroed output arrays.
			CameraModel::Rect emptyPic{};
			Require(!MapBlockVectors(scale2, emptyPic, 2, 1, 16.0, mx, my, ox, oy, inside) && ox.size() == 2 && ox[1] == 0.0f,
				L"Empty picture in MapBlockVectors must return false with zero-filled vectors");
			Require(!MapPictureCentred(scale2, emptyPic, 0.0, 0.0).valid,
				L"Empty picture in MapPictureCentred must return valid == false");
		}
	};

	TEST_CLASS(SigmaDeltaNonFiniteSanitizationTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(QuantiseStepSanitizesNonFiniteInputsToFiniteCodeAndResidual)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QuantiseStepSanitizesNonFiniteInputsToFiniteCodeAndResidual)
		{
			SigmaDeltaDomain::CodeLimits lim{};
			lim.min = 4.0;
			lim.black = 64.0;
			lim.max = 1019.0;
			double r = std::numeric_limits<double>::quiet_NaN();
			const double k = SigmaDeltaDomain::QuantiseStep(
				std::numeric_limits<double>::quiet_NaN(), r, std::numeric_limits<double>::infinity(), lim, 0.5);
			Assert::IsTrue(std::isfinite(k) && k >= lim.min && k <= lim.max);
			Assert::IsTrue(std::isfinite(r));
			Assert::AreEqual(64.0, k, 0.0);
		}
	};
}
