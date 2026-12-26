// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Out-of-line CAM16, Cam16Uniforms, RoomLight, and AppearanceStage bodies
// (see Cam16.h, Cam16Uniforms.h, RoomLight.h, AppearanceStage.h).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/colour/appearance/AppearanceStage.h>
#include <VP-V/modules/colour/appearance/Cam16.h>
#include <VP-V/modules/colour/appearance/Cam16Uniforms.h>
#include <VP-V/modules/colour/appearance/RoomLight.h>

#include <VP-V/core/OnePole.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>

namespace Cam16
{
	Vec3 Mul3(const double m[3][3], const Vec3& v)
	{
		return { { m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2],
			m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2],
			m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2] } };
	}

	Vec3 XyzToM16(const Vec3& xyz)
	{
		static const double m[3][3] = { { 0.401288, 0.650173, -0.051461 }, { -0.250268, 1.204414, 0.045854 }, { -0.002079, 0.048952, 0.953127 } };
		return Mul3(m, xyz);
	}

	Vec3 M16ToXyz(const Vec3& rgb)
	{
		static const double m[3][3] = { { 1.862067855087233, -1.011254630531685, 0.149186775444452 },
			{ 0.387526542878237, 0.621447441346826, -0.008973984225064 }, { -0.015841498849333, -0.034122938028909, 1.049964436878243 } };
		return Mul3(m, rgb);
	}

	double Compress(double fl, double x)
	{
		const double p = std::pow(fl * std::fabs(x) / 100.0, 0.42);
		const double v = 400.0 * p / (27.13 + p);
		return (x < 0.0 ? -v : v) + 0.1;
	}

	double Uncompress(double fl, double ra)
	{
		const double d = ra - 0.1;
		const double ad = (std::min)(std::fabs(d), 400.0);
		const double den = 400.0 - ad;
		const double p = std::pow(27.13 * ad / (den > kUncompressDenomFloor ? den : kUncompressDenomFloor), 1.0 / 0.42);
		const double v = (std::min)(100.0 / (std::max)(fl, 1e-12) * p, 1e30);
		return d < 0.0 ? -v : v;
	}

	namespace
	{
		double ClampMinFinite(double x, double floorVal)
		{
			return (std::isfinite(x) && x > floorVal) ? x : floorVal;
		}
	}

	Prepared Prepare(const Conditions& cond)
	{
		Prepared p;
		const double la = ClampMinFinite(cond.adaptingNits, 1e-6);
		double d = cond.discount;
		if (d < 0.0)
			d = cond.surround.F * (1.0 - (1.0 / 3.6) * std::exp((-la - 42.0) / 92.0));
		d = (std::min)(1.0, (std::max)(0.0, d));
		const Vec3 rw = XyzToM16(cond.whiteXyz);
		for (int i = 0; i < 3; ++i)
			p.dc[i] = d * ((std::max)(cond.whiteXyz[1], 1e-12) / (std::max)(std::fabs(rw[i]), 1e-12)) + 1.0 - d;
		const double k = 1.0 / (5.0 * la + 1.0);
		const double k4 = k * k * k * k;
		p.fl = 0.2 * k4 * (5.0 * la) + 0.1 * (1.0 - k4) * (1.0 - k4) * std::cbrt(5.0 * la);
		p.n = ((std::max)(cond.backgroundY, 1e-12) / (std::max)(cond.whiteXyz[1], 1e-12));
		p.z = 1.48 + std::sqrt(p.n);
		p.nbb = 0.725 * std::pow(p.n, -0.2);
		p.c = cond.surround.c;
		p.nc = cond.surround.Nc;
		p.aw = (2.0 * Compress(p.fl, p.dc[0] * rw[0]) + Compress(p.fl, p.dc[1] * rw[1]) + 0.05 * Compress(p.fl, p.dc[2] * rw[2]) - 0.305) * p.nbb;
		return p;
	}

	Appearance Forward(const Prepared& p, const Vec3& xyz)
	{
		const Vec3 r = XyzToM16(xyz);
		const double ra = Compress(p.fl, p.dc[0] * r[0]);
		const double ga = Compress(p.fl, p.dc[1] * r[1]);
		const double ba = Compress(p.fl, p.dc[2] * r[2]);
		const double a = (ra - ga) + (ba - ga) / 11.0;
		const double b = (ra + ga - 2.0 * ba) / 9.0;
		const double aa = (2.0 * ra + ga + 0.05 * ba - 0.305) * p.nbb;
		Appearance o;
		double hDeg = (a == 0.0 && b == 0.0) ? 0.0 : (std::atan2(b, a) * 180.0 / kPi);
		if (hDeg < 0.0)
			hDeg += 360.0;
		if (hDeg >= 360.0)
			hDeg = 0.0;
		o.h = hDeg;
		const double ratio = ClampMinFinite(aa / ClampMinFinite(p.aw, 1e-12), 0.0);
		o.J = 100.0 * std::pow(ratio, p.c * p.z);
		const double denom = ra + ga + 1.05 * ba;
		const double et = Eccentricity(hDeg * kPi / 180.0);
		const double t = std::fabs(denom) > 1e-12 ? (50000.0 / 13.0 * p.nc * p.nbb * et * std::sqrt(a * a + b * b)) / denom : 0.0;
		o.C = std::pow(ClampMinFinite(t, 0.0), 0.9) * std::sqrt(ClampMinFinite(o.J, 0.0) / 100.0) * std::pow(1.64 - std::pow(0.29, p.n), 0.73);
		o.M = o.C * std::pow(p.fl, 0.25);
		return o;
	}

	Vec3 Inverse(const Prepared& p, double J, double M, double hDeg)
	{
		const double C = M / ClampMinFinite(std::pow(ClampMinFinite(p.fl, 1e-12), 0.25), 1e-12);
		const double jr = ClampMinFinite(J, 0.0) / 100.0;
		const double k = std::sqrt(jr) * std::pow(1.64 - std::pow(0.29, p.n), 0.73);
		const double t = (k > 1e-12 && C > 0.0) ? std::pow(C / k, 1.0 / 0.9) : 0.0;
		const double hr = hDeg * kPi / 180.0;
		const double et = Eccentricity(hr);
		const double aa = p.aw * std::pow(jr, 1.0 / (std::max)(p.c * p.z, 1e-12));
		const double p1 = (t > 1e-12) ? (50000.0 / 13.0 * p.nc * p.nbb * et) / t : 0.0;
		const double p2 = aa / (std::max)(p.nbb, 1e-12) + 0.305;
		const double p3 = 21.0 / 20.0;
		const double sn = std::sin(hr), cs = std::cos(hr);
		const double qnan = std::numeric_limits<double>::quiet_NaN();
		double a = 0.0, b = 0.0;
		if (t > 1e-12)
		{
			if (std::fabs(sn) >= std::fabs(cs))
			{
				const double p4 = p1 / sn;
				const double den = p4 + (2.0 + p3) * (220.0 / 1403.0) * (cs / sn) - 27.0 / 1403.0 + p3 * (6300.0 / 1403.0);
				if ((sn >= 0.0 ? den : -den) <= 1e-9)
					return { { qnan, qnan, qnan } };
				b = p2 * (2.0 + p3) * (460.0 / 1403.0) / den;
				a = b * (cs / sn);
			}
			else
			{
				const double p5 = p1 / cs;
				const double den = p5 + (2.0 + p3) * (220.0 / 1403.0) - (27.0 / 1403.0 - p3 * (6300.0 / 1403.0)) * (sn / cs);
				if ((cs >= 0.0 ? den : -den) <= 1e-9)
					return { { qnan, qnan, qnan } };
				a = p2 * (2.0 + p3) * (460.0 / 1403.0) / den;
				b = a * (sn / cs);
			}
		}
		const double ra = (460.0 * p2 + 451.0 * a + 288.0 * b) / 1403.0;
		const double ga = (460.0 * p2 - 891.0 * a - 261.0 * b) / 1403.0;
		const double ba = (460.0 * p2 - 220.0 * a - 6300.0 * b) / 1403.0;
		const Vec3 rgb = { {
			Uncompress(p.fl, ra) / (std::max)(p.dc[0], 1e-12),
			Uncompress(p.fl, ga) / (std::max)(p.dc[1], 1e-12),
			Uncompress(p.fl, ba) / (std::max)(p.dc[2], 1e-12) } };
		return M16ToXyz(rgb);
	}

	double CappedHuntGain(double trimSatGain, double huntGain)
	{
		if (!(trimSatGain > 0.0))
			return huntGain;
		return (std::min)(huntGain, (std::max)(trimSatGain, huntGain) / trimSatGain);
	}

	SideUniforms PackSide(const Prepared& p)
	{
		SideUniforms s = {};
		s.dc[0] = static_cast<float>(p.dc[0]);
		s.dc[1] = static_cast<float>(p.dc[1]);
		s.dc[2] = static_cast<float>(p.dc[2]);
		s.fl = static_cast<float>(p.fl);
		s.nbb = static_cast<float>(p.nbb);
		s.aw = static_cast<float>(p.aw);
		s.cz = static_cast<float>(p.c * p.z);
		s.nc = static_cast<float>(p.nc);
		s.n = static_cast<float>(p.n);
		s.tFactor = static_cast<float>(std::pow(1.64 - std::pow(0.29, p.n), 0.73));
		s.flQuarter = static_cast<float>(std::pow(p.fl, 0.25));
		return s;
	}

	Conditions MakeConditions(double whiteNits, const Surround& surround, double adaptingFraction, double backgroundY)
	{
		Conditions c;
		c.adaptingNits = adaptingFraction * (std::max)(whiteNits, 1e-6);
		c.backgroundY = backgroundY;
		c.surround = surround;
		return c;
	}

	Conditions MakeConditions(double whiteNits, const Surround& surround, double adaptingFraction, double backgroundY,
		const double whiteXyz[3])
	{
		Conditions c = MakeConditions(whiteNits, surround, adaptingFraction, backgroundY);
		if (whiteXyz[1] > 0.0)
			for (int i = 0; i < 3; ++i)
				c.whiteXyz[i] = whiteXyz[i] * (100.0 / whiteXyz[1]);
		return c;
	}

	Conditions ReferenceConditions(const UniformInputs& in)
	{
		return MakeConditions(in.referenceWhiteNits, in.referenceSurround, in.adaptingFraction, in.backgroundY,
			in.hasReferenceWhiteXyz ? in.referenceWhiteXyz : in.whiteXyz);
	}

	Conditions ScreenConditions(const UniformInputs& in)
	{
		Conditions screen = MakeConditions(in.screenWhiteNits, in.screenSurround, in.adaptingFraction, in.backgroundY, in.whiteXyz);
		screen.adaptingNits += (std::max)(0.0, in.veilNits);
		return screen;
	}

	double FlareToDisplayed(double o, double f, double upper)
	{
		if (!(f > 0.0))
			return o;
		o = (std::max)(0.0, o);
		const double u = upper > 0.0 ? upper : 1.0;
		const double g = o * (o + f) / (o + 2.0 * f);
		const double gu = (u + f) / (u + 2.0 * f);
		return g / gu;
	}

	Cam16Uniforms PackUniforms(const UniformInputs& in)
	{
		Cam16Uniforms u = {};
		u.reference = PackSide(Prepare(ReferenceConditions(in)));
		u.screen = PackSide(Prepare(ScreenConditions(in)));   // FIX1 MUST 5: the flare is in the screen's adapting field
		u.strength = static_cast<float>((std::min)(1.0, (std::max)(0.0, in.strength)));
		u.screenWhiteNits = static_cast<float>(in.screenWhiteNits);
		u.referenceWhiteNits = static_cast<float>(in.referenceWhiteNits);
		u.veil = static_cast<float>(std::isfinite(in.screenWhiteNits) && in.screenWhiteNits > 0.0 ? (std::max)(0.0, in.veilNits) / in.screenWhiteNits : 0.0);
		return u;
	}
}

namespace RoomLight
{
	Record MakeRecord(const AmbientAdapt::Filter& filter, uint64_t seq)
	{
		Record r;
		r.smoothedLux = filter.SmoothedLux();
		r.valid = filter.Valid();
		r.holding = filter.Holding();
		r.decaying = filter.Decaying();
		r.lost = filter.Lost();
		r.seq = seq;
		return r;
	}

	void HeldState::Reset()
	{
		std::lock_guard<std::mutex> g(m_);
		rec_ = Record();
		serial_ = 0;
	}

	uint64_t HeldState::Publish(Record r)
	{
		std::lock_guard<std::mutex> g(m_);
		r.seq = ++serial_;
		rec_ = r;
		return serial_;
	}

	bool HeldState::ReadLatest(Record& out) const
	{
		std::lock_guard<std::mutex> g(m_);
		if (serial_ == 0)
			return false;
		out = rec_;
		return true;
	}

	uint64_t HeldState::Serial() const
	{
		std::lock_guard<std::mutex> g(m_);
		return serial_;
	}

	Cam16::Surround Lerp(const Cam16::Surround& a, const Cam16::Surround& b, double t)
	{
		return { a.F + (b.F - a.F) * t, a.c + (b.c - a.c) * t, a.Nc + (b.Nc - a.Nc) * t };
	}

	Cam16::Surround SurroundForLux(double lux, const Anchors& a)
	{
		const double dark = (std::max)(0.0, a.luxDark);
		const double lit = (std::max)(dark, a.luxLit);
		lux = (std::max)(0.0, std::isfinite(lux) ? lux : 0.0);
		double t;
		if (!(lit > dark))
			t = lux >= lit ? 1.0 : 0.0;   // degenerate anchors: a step at the anchor
		else
		{
			const double off = AmbientAdapt::kLuxOffset;
			const double lo = std::log2(dark + off), hi = std::log2(lit + off);
			t = (std::min)(1.0, (std::max)(0.0, (std::log2(lux + off) - lo) / (hi - lo)));
		}
		return t <= 0.5 ? Lerp(Cam16::kSurroundDark, Cam16::kSurroundDim, t * 2.0)
		                : Lerp(Cam16::kSurroundDim, Cam16::kSurroundAverage, (t - 0.5) * 2.0);
	}

	Cam16::Surround PresetSurround(Room room)
	{
		switch (room)
		{
		case Room::LivingLow: return Cam16::kSurroundDim;
		case Room::LivingLit: return Cam16::kSurroundAverage;
		case Room::Cinema:
		case Room::Auto:
		default: return Cam16::kSurroundDark;
		}
	}

	double VeilNits(double lux, double reflectNitsPerLux, double maxBlackNits)
	{
		const double v = (std::max)(0.0, std::isfinite(lux) ? lux : 0.0) * (std::max)(0.0, reflectNitsPerLux);
		return (std::min)(v, (std::max)(0.0, maxBlackNits));
	}

	double Smoother::Step(double lux, bool atCut, double now, double tauUp, double tauDown)
	{
		if (!std::isfinite(now) || !std::isfinite(tauUp) || !std::isfinite(tauDown))
			return m_init && std::isfinite(m_applied) ? Lux() : 0.0;
		const double off = AmbientAdapt::kLuxOffset;
		const double target = std::log2((std::max)(0.0, std::isfinite(lux) ? lux : 0.0) + off);
		if (!m_init || !std::isfinite(m_ema) || !std::isfinite(m_applied) || !std::isfinite(m_last))
		{
			m_ema = m_applied = target;
			m_last = now;
			m_init = true;
			return Lux();
		}
		const double dt = (std::max)(0.0, now - m_last);
		m_last = now;
		const double tau = target > m_ema ? tauUp : tauDown;
		m_ema += (target - m_ema) * OnePole::AlphaFor(dt, tau, OnePole::DtRule::AsGiven);
		if (atCut)
			m_applied = m_ema;
		else
		{
			const double maxStep = std::log2(1.0 + AmbientAdapt::kSlewPerSecond) * dt;
			m_applied += (std::min)(maxStep, (std::max)(-maxStep, m_ema - m_applied));
		}
		if (!std::isfinite(m_ema) || !std::isfinite(m_applied))
		{
			m_ema = m_applied = target;
			m_last = now;
		}
		return Lux();
	}

	double Smoother::Lux() const
	{
		const double v = std::exp2(m_applied) - AmbientAdapt::kLuxOffset;
		return v < 1e-9 ? 0.0 : v;
	}

	Resolved Resolve(const Params& p, const Record& record, Smoother& smoother, bool atCut, double now)
	{
		Resolved r;
		if (p.room != Room::Auto)
		{
			smoother.Reset();
			r.surround = PresetSurround(p.room);
			r.status = p.room == Room::Cinema ? "room: cinema (dark)" : p.room == Room::LivingLow ? "room: living, low light (dim)" : "room: living, lit (average)";
			return r;
		}
		r.fromSensor = true;
		r.sensorHeld = record.holding && !record.decaying && !record.lost;
		r.sensorDecaying = record.decaying && !record.lost;
		r.sensorMissing = record.lost || (!record.valid && !record.holding && !record.decaying);
		if (r.sensorMissing)
		{
			if (smoother.Initialised())
			{
				r.appliedLux = smoother.Step(0.0, atCut, now);
				if (r.appliedLux < AmbientAdapt::kOffLux)
				{
					smoother.Reset();
					r.appliedLux = 0.0;
				}
			}
			else
			{
				r.appliedLux = 0.0;
			}
		}
		else
			r.appliedLux = smoother.Step(record.smoothedLux, atCut, now);
		r.surround = SurroundForLux(r.appliedLux, p.anchors);
		r.veilNits = VeilNits(r.appliedLux, p.reflectNitsPerLux, p.maxBlackNits);
		if (r.sensorMissing)
			r.status = "room: sensor (no reading; dark assumed)";
		else if (record.decaying)
			r.status = "room: sensor lost, value decaying toward dark";
		else if (record.holding)
			r.status = "room: sensor lost, last value held";
		else
			r.status = "room: sensor";
		return r;
	}
}

namespace AppearanceStage
{
	Inputs::Inputs()
	{
		DvMath::RgbToXyz(DvMath::kBt709Red, DvMath::kBt709Green, DvMath::kBt709Blue, DvMath::kD65, rgbToXyz);
	}

	double ReferenceWhite(const Inputs& in)
	{
		// Keep Lw_ref in matched diffuse-white units (never a 1000-nit HDR specular peak against
		// 48-nit diffuse screen white): SDR -> 100 nits; DV authored trim target (capped to
		// ITU-R BT.2408 diffuse white, 203 nits) takes precedence over sdr_target_nits when a
		// trim ran (refs/125 s3-4, W23-DV-H1); else configured sdr_target_nits; fallback 100 nits.
		if (in.sourceSdr)
			return 100.0;
		if (in.trimApplied && in.trimTargetNits > 0.0)
			return (std::min)(in.trimTargetNits, 203.0);
		if (std::isfinite(in.sdrTargetNits) && in.sdrTargetNits > 0.0)
			return in.sdrTargetNits;
		return 100.0;
	}

	void WhiteXyz(const double rgbToXyz[9], double out[3])
	{
		for (int r = 0; r < 3; ++r)
			out[r] = 100.0 * (rgbToXyz[r * 3 + 0] + rgbToXyz[r * 3 + 1] + rgbToXyz[r * 3 + 2]);
	}

	double HuntChromaGain(const Cam16::UniformInputs& ui, const double rgbToXyz[9])
	{
		const double rgb[3] = { 0.4, 0.2, 0.2 };
		Cam16::Vec3 xyz = { { 0.0, 0.0, 0.0 } };
		for (int r = 0; r < 3; ++r)
			xyz[r] = 100.0 * (rgbToXyz[r * 3 + 0] * rgb[0] + rgbToXyz[r * 3 + 1] * rgb[1] + rgbToXyz[r * 3 + 2] * rgb[2]);
		// Measure pure luminance/surround Hunt gain with matched output whitepoint so L11 CAT16 whitepoint shifts do not bias H.
		Cam16::UniformInputs huntUi = ui;
		huntUi.hasReferenceWhiteXyz = false;
		const Cam16::Appearance a = Cam16::Forward(Cam16::Prepare(Cam16::ReferenceConditions(huntUi)), xyz);
		const Cam16::Vec3 out = Cam16::Inverse(Cam16::Prepare(Cam16::ScreenConditions(ui)), a.J, a.M, a.h);
		const double ws = ui.whiteXyz[0] + ui.whiteXyz[1] + ui.whiteXyz[2];
		const double si = xyz[0] + xyz[1] + xyz[2], so = out[0] + out[1] + out[2];
		if (!(ws > 0.0) || !(si > 0.0) || !(so > 0.0))
			return 1.0;
		const double wx = ui.whiteXyz[0] / ws, wy = ui.whiteXyz[1] / ws;
		const double di = std::hypot(xyz[0] / si - wx, xyz[1] / si - wy), dout = std::hypot(out[0] / so - wx, out[1] / so - wy);
		return di > 1e-9 && std::isfinite(dout) ? dout / di : 1.0;
	}

	double HuntScale(bool trimApplied, double trimSaturationGain, double huntGain)
	{
		if (!trimApplied || !(trimSaturationGain > 0.0) || !(huntGain > 0.0))
			return 1.0;
		return Cam16::CappedHuntGain(trimSaturationGain, huntGain) / huntGain;
	}

	void AddSide(ParameterList& p, const char* const names[10], const Cam16::SideUniforms& s)
	{
		p.push_back({ names[0], s.dc[0] });
		p.push_back({ names[1], s.dc[1] });
		p.push_back({ names[2], s.dc[2] });
		p.push_back({ names[3], s.fl });
		p.push_back({ names[4], s.nbb });
		p.push_back({ names[5], s.aw });
		p.push_back({ names[6], s.cz });
		p.push_back({ names[7], s.nc });
		p.push_back({ names[8], s.tFactor });
		p.push_back({ names[9], s.flQuarter });
	}

	namespace
	{
		void ResolveRgbToXyz(const double candidate[9], double outToXyz[9], double outFromXyz[9])
		{
			bool finiteAll = true;
			for (int i = 0; i < 9; ++i)
				if (!std::isfinite(candidate[i]))
					finiteAll = false;
			double white[3] = { 0.0, 0.0, 0.0 };
			if (finiteAll)
				WhiteXyz(candidate, white);
			const bool whiteValid = finiteAll &&
				std::isfinite(white[0]) && std::isfinite(white[1]) && std::isfinite(white[2]) &&
				white[0] > 1e-6 && white[1] > 1e-6 && white[2] > 1e-6;
			if (whiteValid && DvMath::Invert(candidate, outFromXyz))
			{
				for (int i = 0; i < 9; ++i)
					outToXyz[i] = candidate[i];
				return;
			}
			const Inputs defIn;
			for (int i = 0; i < 9; ++i)
				outToXyz[i] = defIn.rgbToXyz[i];
			DvMath::Invert(defIn.rgbToXyz, outFromXyz);
		}
	}

	ParameterList ShaderParameters(const Cam16::Cam16Uniforms& u, const Inputs& in, double huntScale)
	{
		static const char* const ref[10] = { "apr_dc_r", "apr_dc_g", "apr_dc_b", "apr_fl", "apr_nbb", "apr_aw", "apr_cz", "apr_nc", "apr_t", "apr_flq" };
		static const char* const scr[10] = { "aps_dc_r", "aps_dc_g", "aps_dc_b", "aps_fl", "aps_nbb", "aps_aw", "aps_cz", "aps_nc", "aps_t", "aps_flq" };
		static const char* const mat[9] = { "apm_00", "apm_01", "apm_02", "apm_10", "apm_11", "apm_12", "apm_20", "apm_21", "apm_22" };
		static const char* const inv[9] = { "apn_00", "apn_01", "apn_02", "apn_10", "apn_11", "apn_12", "apn_20", "apn_21", "apn_22" };
		ParameterList p;
		p.reserve(LutCacheKey::kParamCount);
		AddSide(p, ref, u.reference);
		AddSide(p, scr, u.screen);
		p.push_back({ "apx_strength", u.strength });
		p.push_back({ "apx_veil", u.veil });
		p.push_back({ "apx_screen_nits", u.screenWhiteNits });
		p.push_back({ "apx_ref_nits", u.referenceWhiteNits });
		p.push_back({ "apx_pq", in.signalPq ? 1.0 : 0.0 });
		p.push_back({ "apx_gamma", (std::isfinite(in.outputGamma) && in.outputGamma > 0.0) ? in.outputGamma : 2.4 });
		p.push_back({ "apx_trc_kind", static_cast<double>(in.transferKind) });
		p.push_back({ "apx_trc_param", std::isfinite(in.transferParam) ? in.transferParam : 0.0 });
		const double safeKnee = std::isfinite(in.toeKnee) ? (std::min)(0.5, (std::max)(0.0, in.toeKnee)) : 0.0;
		p.push_back({ "apx_knee", safeKnee });   // FIX1 SHOULD 3: gamma_boost_knee, not a fixed 0
		// NIT 1: publish a consistent invertible (apm_*, apn_*) matrix pair; fall back to BT.709 on singular/non-finite primaries.
		double toXyz[9], fromXyz[9];
		ResolveRgbToXyz(in.rgbToXyz, toXyz, fromXyz);
		for (int i = 0; i < 9; ++i)
			p.push_back({ mat[i], toXyz[i] });
		for (int i = 0; i < 9; ++i)
			p.push_back({ inv[i], fromXyz[i] });
		p.push_back({ "apx_hunt_scale", huntScale });   // FIX1 SHOULD 2
		return p;
	}

	Decision Decide(const Inputs& in, RoomLight::Smoother& smoother)
	{
		Decision d;
		if (!in.on)
		{
			smoother.Reset();
			d.status = "appearance: off";
			return d;
		}
		d.referenceWhiteNits = ReferenceWhite(in);
		if (in.calibrationLutBefore)
		{
			// FIX1 MUST 2: the model would act on projector device codes after the LUT (wrong colour). calibration_lut_stage
			// auto moves the LUT to VP's last step; with libplacebo chosen explicitly the pass stays out, visibly.
			smoother.Reset();
			d.lutConflict = true;
			d.status = "appearance: off with a calibration LUT (it would act after the LUT)";
			return d;
		}
		if (!in.transferSupported)
		{
			smoother.Reset();
			d.transferUnsupported = true;
			d.status = "appearance: off for this output transfer (PQ, gamma, BT.1886 or sRGB outputs only)";
			return d;
		}
		if (in.l11ReferenceMode && in.honourL11)
		{
			// FIX1 MUST 4 (refs/125 s4, plan CAM-3): the picture asks for reference viewing conditions, so the ROOM becomes
			// the reference room (dim surround, no veil; its slow adaptation restarts). The pass stays on: the screen white
			// still differs from the reference white, and that Stevens/Hunt step is kept.
			smoother.Reset();
			d.l11Ignored = true;
			d.room.surround = Cam16::kSurroundDim;
			d.room.veilNits = 0.0;
			d.room.status = "room: L11 reference mode (dim, no veil; room light ignored)";
		}
		else
			d.room = RoomLight::Resolve(in.room, in.recordAvailable ? in.record : RoomLight::Record{}, smoother, in.atCut, in.now);
		Cam16::UniformInputs ui;
		ui.referenceWhiteNits = d.referenceWhiteNits;
		ui.screenWhiteNits = (std::isfinite(in.screenWhiteNits) && in.screenWhiteNits > 0.0) ? in.screenWhiteNits : d.referenceWhiteNits;
		ui.referenceSurround = Cam16::kSurroundDim;
		ui.screenSurround = d.room.surround;
		ui.veilNits = d.room.veilNits;
		ui.strength = in.strength;
		double effectiveToXyz[9], effectiveFromXyz[9];
		ResolveRgbToXyz(in.rgbToXyz, effectiveToXyz, effectiveFromXyz);
		WhiteXyz(effectiveToXyz, ui.whiteXyz);   // FIX1 SHOULD 3: matched to the resolved invertible apm_* matrix
		const int wpCct = (in.honourL11 && in.l11Whitepoint > 0) ? DvFidelity::L11WhitepointCct(in.l11Whitepoint) : 0;
		ui.hasReferenceWhiteXyz = wpCct > 0 && DvFidelity::L11WhitepointXyz(in.l11Whitepoint, ui.referenceWhiteXyz);
		d.uniforms = Cam16::PackUniforms(ui);
		d.huntGain = HuntChromaGain(ui, effectiveToXyz);
		d.huntScale = HuntScale(in.trimApplied, in.trimSaturationGain, d.huntGain);
		Inputs effIn = in;
		for (int i = 0; i < 9; ++i)
			effIn.rgbToXyz[i] = effectiveToXyz[i];
		d.parameters = ShaderParameters(d.uniforms, effIn, d.huntScale);
		d.active = d.uniforms.strength > 0.0f;
		static const char kStatusPrefix[] = "appearance on: ";
		static const char kStatusUnmeasured[] = " (screen white not measured)";
		char wpBuf[sizeof(" (L11 whitepoint K)") + std::numeric_limits<int>::digits10 + 2];
		size_t wpChars = 0;
		if (ui.hasReferenceWhiteXyz)
		{
			const int wpLen = std::snprintf(wpBuf, sizeof(wpBuf), " (L11 whitepoint %dK)", wpCct);
			if (wpLen > 0)
				wpChars = static_cast<size_t>(wpLen) < sizeof(wpBuf) ? static_cast<size_t>(wpLen) : sizeof(wpBuf) - 1u;
		}
		const size_t unmeasuredChars = in.screenWhiteMeasured ? 0u : (sizeof(kStatusUnmeasured) - 1u);
		d.status.reserve((sizeof(kStatusPrefix) - 1u) + d.room.status.size() + wpChars + unmeasuredChars);
		d.status.assign(kStatusPrefix, sizeof(kStatusPrefix) - 1u);
		d.status.append(d.room.status);
		if (wpChars > 0)
			d.status.append(wpBuf, wpChars);
		if (unmeasuredChars > 0)
			d.status.append(kStatusUnmeasured, unmeasuredChars);
		// CO-16: surface connected DV mastering display & curve provenance when valid.
		if (in.referenceConditionsValid && !in.referenceCurve.empty())
		{
			char refBuf[128];
			const int refLen = std::snprintf(refBuf, sizeof(refBuf), " (ref %s, master %.0f nits)",
				in.referenceCurve.c_str(), in.masteringPeakNits);
			if (refLen > 0)
				d.status.append(refBuf, static_cast<size_t>(refLen) < sizeof(refBuf) ? static_cast<size_t>(refLen) : sizeof(refBuf) - 1u);
		}
		return d;
	}
}
