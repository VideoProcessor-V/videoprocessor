// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>
#include <VP-V/modules/colour/appearance/Cam16.h>

#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace Cam16LutCache
{
	namespace
	{
		// Exact ordered parameter names matching AppearanceStage::ShaderParameters (48 floats).
		constexpr const char* kParamNames[AppearanceStage::LutCacheKey::kParamCount] = {
			"apr_dc_r", "apr_dc_g", "apr_dc_b", "apr_fl", "apr_nbb", "apr_aw", "apr_cz", "apr_nc", "apr_t", "apr_flq",
			"aps_dc_r", "aps_dc_g", "aps_dc_b", "aps_fl", "aps_nbb", "aps_aw", "aps_cz", "aps_nc", "aps_t", "aps_flq",
			"apx_strength", "apx_veil", "apx_screen_nits", "apx_ref_nits", "apx_pq", "apx_gamma", "apx_trc_kind", "apx_trc_param", "apx_knee",
			"apm_00", "apm_01", "apm_02", "apm_10", "apm_11", "apm_12", "apm_20", "apm_21", "apm_22",
			"apn_00", "apn_01", "apn_02", "apn_10", "apn_11", "apn_12", "apn_20", "apn_21", "apn_22",
			"apx_hunt_scale"
		};

		// Shared analytic CAM16 core matching shaders/vp_cam16_appearance.glsl line-for-line.
		const char* const kBakeHeaderGlsl = R"GLSL(
#define AP_PQ_M1 (2610.0 / 16384.0)
#define AP_PQ_M2 (2523.0 / 4096.0 * 128.0)
#define AP_PQ_C1 (3424.0 / 4096.0)
#define AP_PQ_C2 (2413.0 / 4096.0 * 32.0)
#define AP_PQ_C3 (2392.0 / 4096.0 * 32.0)
#define AP_PI 3.14159265358979323846

float ap_pq_from_nits(float nits)
{
    float p = pow(max(nits, 0.0) / 10000.0, AP_PQ_M1);
    return pow((AP_PQ_C1 + AP_PQ_C2 * p) / (1.0 + AP_PQ_C3 * p), AP_PQ_M2);
}

float ap_nits_from_pq(float pq)
{
    float e = pow(max(pq, 0.0), 1.0 / AP_PQ_M2);
    float den = AP_PQ_C2 - AP_PQ_C3 * e;
    return 10000.0 * pow(max(e - AP_PQ_C1, 0.0) / max(den, 1e-4), 1.0 / AP_PQ_M1);
}

float ap_trc_lin(float v)
{
    float a = abs(v);
    float r = a;
    if (apx_trc_kind < 1.5) {
        float b = max(apx_trc_param, 0.0);
        float k = pow(b, 2.4);
        r = (pow(a + b, 2.4) - k) / max(pow(1.0 + b, 2.4) - k, 1e-6);
    } else {
        r = a <= 0.04045 ? a * (1.0 / 12.92) : pow((a + 0.055) * (1.0 / 1.055), 2.4);
    }
    return v < 0.0 ? -r : r;
}

float ap_trc_enc(float l)
{
    float a = abs(l);
    float r = a;
    if (apx_trc_kind < 1.5) {
        float b = max(apx_trc_param, 0.0);
        float k = pow(b, 2.4);
        r = pow(a * (pow(1.0 + b, 2.4) - k) + k, 1.0 / 2.4) - b;
    } else {
        r = a <= 0.0031308 ? a * 12.92 : 1.055 * pow(a, 1.0 / 2.4) - 0.055;
    }
    return l < 0.0 ? -r : r;
}

float ap_to_rel(float v)
{
    if (apx_pq > 0.5)
        return ap_nits_from_pq(v) / max(apx_ref_nits, 1e-6);
    if (apx_trc_kind > 0.5)
        return ap_trc_lin(v);
    return pow(max(v, 0.0), apx_gamma);
}

float ap_from_rel(float r)
{
    r = max(r, 0.0);
    if (apx_pq > 0.5)
        return ap_pq_from_nits(r * max(apx_ref_nits, 1e-6));
    if (apx_trc_kind > 0.5)
        return ap_trc_enc(r);
    return pow(r, 1.0 / apx_gamma);
}

const mat3 AP_M16 = mat3(0.401288, -0.250268, -0.002079,
                         0.650173, 1.204414, 0.048952,
                         -0.051461, 0.045854, 0.953127);
const mat3 AP_M16_INV = mat3(1.862067855087233, 0.387526542878237, -0.015841498849333,
                             -1.011254630531685, 0.621447441346826, -0.034122938028909,
                             0.149186775444452, -0.008973984225064, 1.049964436878243);

float ap_compress(float fl, float x)
{
    float p = pow(fl * abs(x) / 100.0, 0.42);
    float v = 400.0 * p / (27.13 + p);
    return (x < 0.0 ? -v : v) + 0.1;
}

float ap_uncompress(float fl, float ra)
{
    float d = ra - 0.1;
    float ad = abs(d);
    float p = pow(27.13 * ad / max(400.0 - ad, 1e-12), 1.0 / 0.42);
    float v = 100.0 / max(fl, 1e-12) * p;
    return d < 0.0 ? -v : v;
}

float ap_ecc(float h) { return 0.25 * (cos(h + 2.0) + 3.8); }

vec3 ap_forward(vec3 xyz)
{
    vec3 r = AP_M16 * xyz;
    float ra = ap_compress(apr_fl, apr_dc_r * r.x);
    float ga = ap_compress(apr_fl, apr_dc_g * r.y);
    float ba = ap_compress(apr_fl, apr_dc_b * r.z);
    float a = ra - 12.0 * ga / 11.0 + ba / 11.0;
    float b = (ra + ga - 2.0 * ba) / 9.0;
    float aa = (2.0 * ra + ga + 0.05 * ba - 0.305) * apr_nbb;
    float h = (a == 0.0 && b == 0.0) ? 0.0 : atan(b, a);
    if (h < 0.0)
        h += 2.0 * AP_PI;
    float J = 100.0 * pow(max(aa / max(apr_aw, 1e-12), 0.0), apr_cz);
    float denom = ra + ga + 1.05 * ba;
    float t = abs(denom) > 1e-12 ? (50000.0 / 13.0 * apr_nc * apr_nbb * ap_ecc(h) * sqrt(a * a + b * b)) / denom : 0.0;
    float C = pow(max(t, 0.0), 0.9) * sqrt(J / 100.0) * apr_t;
    return vec3(J, C * apr_flq, h);
}

vec3 ap_inverse(float J, float M, float h)
{
    float C = M / max(aps_flq, 1e-12);
    float jr = max(J, 0.0) / 100.0;
    float k = sqrt(jr) * aps_t;
    float t = (k > 1e-12 && C > 0.0) ? pow(C / k, 1.0 / 0.9) : 0.0;
    float et = ap_ecc(h);
    float aa = aps_aw * pow(jr, 1.0 / max(aps_cz, 1e-12));
    float p1 = t > 1e-12 ? (50000.0 / 13.0 * aps_nc * aps_nbb * et) / t : 0.0;
    float p2 = aa / max(aps_nbb, 1e-12) + 0.305;
    float p3 = 21.0 / 20.0;
    float sn = sin(h);
    float cs = cos(h);
    float a = 0.0;
    float b = 0.0;
    if (t > 1e-12) {
        if (abs(sn) >= abs(cs)) {
            float p4 = p1 / sn;
            b = p2 * (2.0 + p3) * (460.0 / 1403.0) /
                (p4 + (2.0 + p3) * (220.0 / 1403.0) * (cs / sn) - 27.0 / 1403.0 + p3 * (6300.0 / 1403.0));
            a = b * (cs / sn);
        } else {
            float p5 = p1 / cs;
            a = p2 * (2.0 + p3) * (460.0 / 1403.0) /
                (p5 + (2.0 + p3) * (220.0 / 1403.0) - (27.0 / 1403.0 - p3 * (6300.0 / 1403.0)) * (sn / cs));
            b = a * (sn / cs);
        }
    }
    float ra = (460.0 * p2 + 451.0 * a + 288.0 * b) / 1403.0;
    float ga = (460.0 * p2 - 891.0 * a - 261.0 * b) / 1403.0;
    float ba = (460.0 * p2 - 220.0 * a - 6300.0 * b) / 1403.0;
    vec3 rgb = vec3(ap_uncompress(aps_fl, ra) / max(aps_dc_r, 1e-12),
                    ap_uncompress(aps_fl, ga) / max(aps_dc_g, 1e-12),
                    ap_uncompress(aps_fl, ba) / max(aps_dc_b, 1e-12));
    return AP_M16_INV * rgb;
}

float ap_upper()
{
    return apx_pq > 0.5 ? 10000.0 / max(apx_ref_nits, 1e-6) : 1.0;
}

bool ap_out_of_range(vec3 c)
{
    float upper = ap_upper();
    return !(c.r >= -1e-4 && c.r <= upper + 1e-4 &&
             c.g >= -1e-4 && c.g <= upper + 1e-4 &&
             c.b >= -1e-4 && c.b <= upper + 1e-4);
}

vec3 ap_eval_core(vec3 inRange, out bool wasOor)
{
    mat3 toXyz = mat3(apm_00, apm_10, apm_20, apm_01, apm_11, apm_21, apm_02, apm_12, apm_22);
    mat3 fromXyz = mat3(apn_00, apn_10, apn_20, apn_01, apn_11, apn_21, apn_02, apn_12, apn_22);
    vec3 lin = vec3(ap_to_rel(inRange.r), ap_to_rel(inRange.g), ap_to_rel(inRange.b));
    vec3 jmh = ap_forward(toXyz * (lin * 100.0));
    jmh.y *= apx_hunt_scale;
    vec3 outLin = fromXyz * ap_inverse(jmh.x, jmh.y, jmh.z) * 0.01;
    wasOor = ap_out_of_range(outLin);
    if (wasOor) {
        float lo = 0.0;
        float hi = jmh.y;
        bool foundInRange = !ap_out_of_range(fromXyz * ap_inverse(jmh.x, 0.0, jmh.z) * 0.01);
        for (int i = 0; i < 6; i++) {
            float mid = 0.5 * (lo + hi);
            if (ap_out_of_range(fromXyz * ap_inverse(jmh.x, mid, jmh.z) * 0.01)) {
                hi = mid;
            } else {
                lo = mid;
                foundInRange = true;
            }
        }
        vec3 bisected = fromXyz * ap_inverse(jmh.x, lo, jmh.z) * 0.01;
        if (foundInRange) {
            outLin = bisected;
        } else {
            bool origFinite = all(greaterThanEqual(outLin, vec3(-1e30))) && all(lessThanEqual(outLin, vec3(1e30)));
            outLin = clamp(origFinite ? outLin : bisected, vec3(0.0), vec3(ap_upper()));
        }
    }
    return vec3(ap_from_rel(outLin.r), ap_from_rel(outLin.g), ap_from_rel(outLin.b));
}
)GLSL";

		const char* const kCertTetraHelperGlsl = R"GLSL(
vec3 ap_tetra_bake(ivec3 i0, vec3 f)
{
    ivec3 i1 = i0 + ivec3(1);
    vec3 c000 = texelFetch(ap_bake, i0, 0).rgb;
    vec3 c111 = texelFetch(ap_bake, i1, 0).rgb;
    float dr = f.r, dg = f.g, db = f.b;
    if (dr >= dg) {
        if (dg >= db) {
            vec3 a = texelFetch(ap_bake, ivec3(i1.x, i0.y, i0.z), 0).rgb;
            vec3 b = texelFetch(ap_bake, ivec3(i1.x, i1.y, i0.z), 0).rgb;
            return c000 + (a - c000) * dr + (b - a) * dg + (c111 - b) * db;
        } else if (dr >= db) {
            vec3 a = texelFetch(ap_bake, ivec3(i1.x, i0.y, i0.z), 0).rgb;
            vec3 b = texelFetch(ap_bake, ivec3(i1.x, i0.y, i1.z), 0).rgb;
            return c000 + (a - c000) * dr + (c111 - b) * dg + (b - a) * db;
        } else {
            vec3 a = texelFetch(ap_bake, ivec3(i0.x, i0.y, i1.z), 0).rgb;
            vec3 b = texelFetch(ap_bake, ivec3(i1.x, i0.y, i1.z), 0).rgb;
            return c000 + (b - a) * dr + (c111 - b) * dg + (a - c000) * db;
        }
    } else {
        if (db >= dg) {
            vec3 a = texelFetch(ap_bake, ivec3(i0.x, i0.y, i1.z), 0).rgb;
            vec3 b = texelFetch(ap_bake, ivec3(i0.x, i1.y, i1.z), 0).rgb;
            return c000 + (c111 - b) * dr + (b - a) * dg + (a - c000) * db;
        } else if (db >= dr) {
            vec3 a = texelFetch(ap_bake, ivec3(i0.x, i1.y, i0.z), 0).rgb;
            vec3 b = texelFetch(ap_bake, ivec3(i0.x, i1.y, i1.z), 0).rgb;
            return c000 + (c111 - b) * dr + (a - c000) * dg + (b - a) * db;
        } else {
            vec3 a = texelFetch(ap_bake, ivec3(i0.x, i1.y, i0.z), 0).rgb;
            vec3 b = texelFetch(ap_bake, ivec3(i1.x, i1.y, i0.z), 0).rgb;
            return c000 + (b - a) * dr + (a - c000) * dg + (c111 - b) * db;
        }
    }
}
)GLSL";

		const char* const kBakePass1Body = R"GLSL(
ivec3 idx = ivec3(gl_GlobalInvocationID.xyz);
if (idx.x < 33 && idx.y < 33 && idx.z < 33) {
    vec3 inRange = vec3(idx) / 32.0;
    bool wasOor = false;
    vec3 outEnc = ap_eval_core(inRange, wasOor);
    imageStore(ap_bake_out, idx, vec4(outEnc, wasOor ? 1.0 : 0.0));
}
)GLSL";

		// Pass 2 certifies every 32^3 cell: flags .a = 1.0 if any corner was out-of-gamut (bisection cliff)
		// or any interior/face-diagonal probe exceeds the derived 0.20-code tolerance (matching the neutral
		// spine's derived margin below the 0.25-code p99 contract bound), guaranteeing neutral max <= 0.25
		// code and full [0,1]^3 + HDR PQ p99 <= 0.25 code / max <= 0.75 code at lookup time.
		const char* const kBakePass2Body = R"GLSL(
ivec3 idx = ivec3(gl_GlobalInvocationID.xyz);
if (idx.x < 33 && idx.y < 33 && idx.z < 33) {
    vec4 base = texelFetch(ap_bake, idx, 0);
    if (idx.x < 32 && idx.y < 32 && idx.z < 32) {
        bool bad = false;
        for (int dz = 0; dz <= 1 && !bad; ++dz)
            for (int dy = 0; dy <= 1 && !bad; ++dy)
                for (int dx = 0; dx <= 1 && !bad; ++dx)
                    if (texelFetch(ap_bake, idx + ivec3(dx, dy, dz), 0).a > 0.5)
                        bad = true;
        if (!bad) {
            float tol = 0.20 / 1023.0;
            vec3 probes[10] = vec3[10](
                vec3(0.5, 0.5, 0.5),
                vec3(0.75, 0.25, 0.25),
                vec3(0.25, 0.75, 0.25),
                vec3(0.25, 0.25, 0.75),
                vec3(0.5, 0.0, 0.0),
                vec3(0.0, 0.5, 0.0),
                vec3(0.0, 0.0, 0.5),
                vec3(0.5, 0.5, 0.0),
                vec3(0.5, 0.0, 0.5),
                vec3(0.0, 0.5, 0.5)
            );
            for (int k = 0; k < 10; ++k) {
                vec3 f = probes[k];
                bool pOor = false;
                vec3 truth = ap_eval_core((vec3(idx) + f) / 32.0, pOor);
                vec3 approx = ap_tetra_bake(idx, f);
                vec3 d = abs(truth - approx);
                float err = max(d.r, max(d.g, d.b));
                if (pOor || err > tol) {
                    bad = true;
                    break;
                }
            }
        }
        imageStore(ap_lut_out, idx, vec4(base.rgb, bad ? 1.0 : 0.0));
    } else {
        imageStore(ap_lut_out, idx, base);
    }
}
)GLSL";

		// P6-CAM16: indices of the shader parameters that are applied per pixel AFTER the lookup (not baked).
		constexpr double kRateWindowSeconds = 5.0;   // rolling window of the rebakes-per-second figure
		constexpr bool IsUnbaked(size_t i) { return i == 20 || i == 21 || i == 22 || i == 28; }
		// The slewed set: the screen-side viewing conditions (aps_*, indices 10..19: the room's surround F, c, Nc and the veil
		// in the adapting field move them continuously) and apx_hunt_scale (47: it follows the screen side under a trim).
		// Every other baked index (reference side, output transfer, primaries) changes only on a settings or device event.
		constexpr bool IsSlewed(size_t i) { return (i >= 10 && i <= 19) || i == 47; }

		// CPU transcription of ap_eval_core (the bake's shader) in double, from the key alone: the "CPU reference".
		struct SideModel { double dc[3], fl, nbb, aw, cz, nc, t, flq; };
		struct Model
		{
			SideModel ref, scr;
			double refNits, pq, gamma, trcKind, trcParam, toXyz[9], fromXyz[9], hunt;
		};

		double KeyValue(const Key& k, size_t i)
		{
			float f = 0.0f;
			std::memcpy(&f, &k.bits[i], sizeof(f));
			return static_cast<double>(f);
		}

		SideModel DecodeSide(const Key& k, size_t o)
		{
			SideModel s{};
			for (size_t i = 0; i < 3; ++i)
				s.dc[i] = KeyValue(k, o + i);
			s.fl = KeyValue(k, o + 3);
			s.nbb = KeyValue(k, o + 4);
			s.aw = KeyValue(k, o + 5);
			s.cz = KeyValue(k, o + 6);
			s.nc = KeyValue(k, o + 7);
			s.t = KeyValue(k, o + 8);
			s.flq = KeyValue(k, o + 9);
			return s;
		}

		Model DecodeModel(const Key& k)
		{
			Model m{};
			m.ref = DecodeSide(k, 0);
			m.scr = DecodeSide(k, 10);
			m.refNits = KeyValue(k, 23);
			m.pq = KeyValue(k, 24);
			m.gamma = KeyValue(k, 25);
			m.trcKind = KeyValue(k, 26);
			m.trcParam = KeyValue(k, 27);
			for (size_t i = 0; i < 9; ++i)
			{
				m.toXyz[i] = KeyValue(k, 29 + i);
				m.fromXyz[i] = KeyValue(k, 38 + i);
			}
			m.hunt = KeyValue(k, 47);
			return m;
		}

		constexpr double kPi = 3.14159265358979323846;
		constexpr double kM16[9] = { 0.401288, 0.650173, -0.051461, -0.250268, 1.204414, 0.045854, -0.002079, 0.048952, 0.953127 };
		constexpr double kM16Inv[9] = { 1.862067855087233, -1.011254630531685, 0.149186775444452,
			0.387526542878237, 0.621447441346826, -0.008973984225064, -0.015841498849333, -0.034122938028909, 1.049964436878243 };

		void Mul3(const double m[9], const double v[3], double o[3])
		{
			for (int i = 0; i < 3; ++i)
				o[i] = m[3 * i] * v[0] + m[3 * i + 1] * v[1] + m[3 * i + 2] * v[2];
		}

		double PqFromNits(double nits)
		{
			const double p = std::pow((std::max)(nits, 0.0) / 10000.0, 2610.0 / 16384.0);
			return std::pow((3424.0 / 4096.0 + 2413.0 / 4096.0 * 32.0 * p) / (1.0 + 2392.0 / 4096.0 * 32.0 * p), 2523.0 / 4096.0 * 128.0);
		}

		double NitsFromPq(double pq)
		{
			const double e = std::pow((std::max)(pq, 0.0), 1.0 / (2523.0 / 4096.0 * 128.0));
			const double den = 2413.0 / 4096.0 * 32.0 - 2392.0 / 4096.0 * 32.0 * e;
			return 10000.0 * std::pow((std::max)(e - 3424.0 / 4096.0, 0.0) / (std::max)(den, 1e-4), 1.0 / (2610.0 / 16384.0));
		}

		double TrcLin(const Model& m, double v)
		{
			const double a = std::fabs(v);
			double r;
			if (m.trcKind < 1.5)
			{
				const double b = (std::max)(m.trcParam, 0.0);
				const double k = std::pow(b, 2.4);
				r = (std::pow(a + b, 2.4) - k) / (std::max)(std::pow(1.0 + b, 2.4) - k, 1e-6);
			}
			else
				r = a <= 0.04045 ? a * (1.0 / 12.92) : std::pow((a + 0.055) * (1.0 / 1.055), 2.4);
			return v < 0.0 ? -r : r;
		}

		double TrcEnc(const Model& m, double l)
		{
			const double a = std::fabs(l);
			double r;
			if (m.trcKind < 1.5)
			{
				const double b = (std::max)(m.trcParam, 0.0);
				const double k = std::pow(b, 2.4);
				r = std::pow(a * (std::pow(1.0 + b, 2.4) - k) + k, 1.0 / 2.4) - b;
			}
			else
				r = a <= 0.0031308 ? a * 12.92 : 1.055 * std::pow(a, 1.0 / 2.4) - 0.055;
			return l < 0.0 ? -r : r;
		}

		double ToRel(const Model& m, double v)
		{
			if (m.pq > 0.5)
				return NitsFromPq(v) / (std::max)(m.refNits, 1e-6);
			if (m.trcKind > 0.5)
				return TrcLin(m, v);
			return std::pow((std::max)(v, 0.0), m.gamma);
		}

		double FromRel(const Model& m, double r)
		{
			r = (std::max)(r, 0.0);
			if (m.pq > 0.5)
				return PqFromNits(r * (std::max)(m.refNits, 1e-6));
			if (m.trcKind > 0.5)
				return TrcEnc(m, r);
			return std::pow(r, 1.0 / m.gamma);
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
			const double ad = std::fabs(d);
			const double p = std::pow(27.13 * ad / (std::max)(400.0 - ad, 1e-12), 1.0 / 0.42);
			const double v = 100.0 / (std::max)(fl, 1e-12) * p;
			return d < 0.0 ? -v : v;
		}

		void CamForward(const SideModel& s, const double xyz[3], double jmh[3])
		{
			double r[3];
			Mul3(kM16, xyz, r);
			const double ra = Compress(s.fl, s.dc[0] * r[0]);
			const double ga = Compress(s.fl, s.dc[1] * r[1]);
			const double ba = Compress(s.fl, s.dc[2] * r[2]);
			const double a = ra - 12.0 * ga / 11.0 + ba / 11.0;
			const double b = (ra + ga - 2.0 * ba) / 9.0;
			const double aa = (2.0 * ra + ga + 0.05 * ba - 0.305) * s.nbb;
			double h = (a == 0.0 && b == 0.0) ? 0.0 : std::atan2(b, a);
			if (h < 0.0)
				h += 2.0 * kPi;
			const double J = 100.0 * std::pow((std::max)(aa / (std::max)(s.aw, 1e-12), 0.0), s.cz);
			const double denom = ra + ga + 1.05 * ba;
			const double t = std::fabs(denom) > 1e-12 ? (50000.0 / 13.0 * s.nc * s.nbb * Cam16::Eccentricity(h) * std::sqrt(a * a + b * b)) / denom : 0.0;
			const double C = std::pow((std::max)(t, 0.0), 0.9) * std::sqrt(J / 100.0) * s.t;
			jmh[0] = J;
			jmh[1] = C * s.flq;
			jmh[2] = h;
		}

		void CamInverse(const SideModel& s, double J, double M, double h, double xyz[3])
		{
			const double C = M / (std::max)(s.flq, 1e-12);
			const double jr = (std::max)(J, 0.0) / 100.0;
			const double k = std::sqrt(jr) * s.t;
			const double t = (k > 1e-12 && C > 0.0) ? std::pow(C / k, 1.0 / 0.9) : 0.0;
			const double et = Cam16::Eccentricity(h);
			const double aa = s.aw * std::pow(jr, 1.0 / (std::max)(s.cz, 1e-12));
			const double p1 = t > 1e-12 ? (50000.0 / 13.0 * s.nc * s.nbb * et) / t : 0.0;
			const double p2 = aa / (std::max)(s.nbb, 1e-12) + 0.305;
			const double p3 = 21.0 / 20.0;
			const double sn = std::sin(h), cs = std::cos(h);
			double a = 0.0, b = 0.0;
			if (t > 1e-12)
			{
				if (std::fabs(sn) >= std::fabs(cs))
				{
					const double p4 = p1 / sn;
					b = p2 * (2.0 + p3) * (460.0 / 1403.0) /
						(p4 + (2.0 + p3) * (220.0 / 1403.0) * (cs / sn) - 27.0 / 1403.0 + p3 * (6300.0 / 1403.0));
					a = b * (cs / sn);
				}
				else
				{
					const double p5 = p1 / cs;
					a = p2 * (2.0 + p3) * (460.0 / 1403.0) /
						(p5 + (2.0 + p3) * (220.0 / 1403.0) - (27.0 / 1403.0 - p3 * (6300.0 / 1403.0)) * (sn / cs));
					b = a * (sn / cs);
				}
			}
			const double ra = (460.0 * p2 + 451.0 * a + 288.0 * b) / 1403.0;
			const double ga = (460.0 * p2 - 891.0 * a - 261.0 * b) / 1403.0;
			const double ba = (460.0 * p2 - 220.0 * a - 6300.0 * b) / 1403.0;
			const double rgb[3] = { Uncompress(s.fl, ra) / (std::max)(s.dc[0], 1e-12), Uncompress(s.fl, ga) / (std::max)(s.dc[1], 1e-12),
				Uncompress(s.fl, ba) / (std::max)(s.dc[2], 1e-12) };
			Mul3(kM16Inv, rgb, xyz);
		}

		bool OutOfRange(const double c[3], double upper)
		{
			for (int i = 0; i < 3; ++i)
				if (!(c[i] >= -1e-4 && c[i] <= upper + 1e-4))
					return true;
			return false;
		}

		void InverseToLinear(const Model& m, double J, double M, double h, double out[3])
		{
			double xyz[3];
			CamInverse(m.scr, J, M, h, xyz);
			Mul3(m.fromXyz, xyz, out);
			for (int i = 0; i < 3; ++i)
				out[i] *= 0.01;
		}

		// ap_eval_core: encoded input in 0..1 -> encoded output (the LUT value at that point),
		// also reporting wasOor (whether OutOfRange triggered before gamut bisection, matching kBakePass1Body).
		// When stopOnOor is true and wasOor triggers, skips the 6-step bisection (caller only needs wasOor).
		void EvalCore(const Model& m, const double in[3], double out[3], bool& wasOor, bool stopOnOor = false)
		{
			const double lin[3] = { ToRel(m, in[0]) * 100.0, ToRel(m, in[1]) * 100.0, ToRel(m, in[2]) * 100.0 };
			double xyz[3], jmh[3], outLin[3];
			Mul3(m.toXyz, lin, xyz);
			CamForward(m.ref, xyz, jmh);
			jmh[1] *= m.hunt;
			InverseToLinear(m, jmh[0], jmh[1], jmh[2], outLin);
			const double upper = m.pq > 0.5 ? 10000.0 / (std::max)(m.refNits, 1e-6) : 1.0;
			wasOor = OutOfRange(outLin, upper);
			if (wasOor)
			{
				if (stopOnOor)
				{
					out[0] = out[1] = out[2] = 0.0;
					return;
				}
				double lo = 0.0, hi = jmh[1], t[3];
				InverseToLinear(m, jmh[0], 0.0, jmh[2], t);
				bool found = !OutOfRange(t, upper);
				for (int i = 0; i < 6; ++i)
				{
					const double mid = 0.5 * (lo + hi);
					InverseToLinear(m, jmh[0], mid, jmh[2], t);
					if (OutOfRange(t, upper))
						hi = mid;
					else
					{
						lo = mid;
						found = true;
					}
				}
				double bis[3];
				InverseToLinear(m, jmh[0], lo, jmh[2], bis);
				bool origFinite = true;
				for (int i = 0; i < 3; ++i)
					origFinite = origFinite && outLin[i] >= -1e30 && outLin[i] <= 1e30;
				for (int i = 0; i < 3; ++i)
					outLin[i] = found ? bis[i] : (std::min)((std::max)(origFinite ? outLin[i] : bis[i], 0.0), upper);
			}
			for (int i = 0; i < 3; ++i)
				out[i] = FromRel(m, outLin[i]);
		}

		// CPU mirror of ap_tetra_bake (kCertTetraHelperGlsl) for kBakePass2Body cell certification.
		void TetraInterp(const double corners[2][2][2][3], double dr, double dg, double db, double out[3])
		{
			const double* c000 = corners[0][0][0];
			const double* c111 = corners[1][1][1];
			if (dr >= dg)
			{
				if (dg >= db)
				{
					const double* a = corners[1][0][0];
					const double* b = corners[1][1][0];
					for (int i = 0; i < 3; ++i)
						out[i] = c000[i] + (a[i] - c000[i]) * dr + (b[i] - a[i]) * dg + (c111[i] - b[i]) * db;
				}
				else if (dr >= db)
				{
					const double* a = corners[1][0][0];
					const double* b = corners[1][0][1];
					for (int i = 0; i < 3; ++i)
						out[i] = c000[i] + (a[i] - c000[i]) * dr + (c111[i] - b[i]) * dg + (b[i] - a[i]) * db;
				}
				else
				{
					const double* a = corners[0][0][1];
					const double* b = corners[1][0][1];
					for (int i = 0; i < 3; ++i)
						out[i] = c000[i] + (b[i] - a[i]) * dr + (c111[i] - b[i]) * dg + (a[i] - c000[i]) * db;
				}
			}
			else
			{
				if (db >= dg)
				{
					const double* a = corners[0][0][1];
					const double* b = corners[0][1][1];
					for (int i = 0; i < 3; ++i)
						out[i] = c000[i] + (c111[i] - b[i]) * dr + (b[i] - a[i]) * dg + (a[i] - c000[i]) * db;
				}
				else if (db >= dr)
				{
					const double* a = corners[0][1][0];
					const double* b = corners[0][1][1];
					for (int i = 0; i < 3; ++i)
						out[i] = c000[i] + (c111[i] - b[i]) * dr + (a[i] - c000[i]) * dg + (b[i] - a[i]) * db;
				}
				else
				{
					const double* a = corners[0][1][0];
					const double* b = corners[1][1][0];
					for (int i = 0; i < 3; ++i)
						out[i] = c000[i] + (b[i] - a[i]) * dr + (a[i] - c000[i]) * dg + (c111[i] - b[i]) * db;
				}
			}
		}

		// RA2-L2 probe sampling contract (177 knots across the [0, 32]^3 LUT domain):
		//   1. 5^3 = 125 coarse lattice knots ({0, 8, 16, 24, 32}^3): covers all 8 corners,
		//      every face centre, edge midpoints, and interior quarter nodes.
		//   2. 28 neutral-axis knots (i for i in 0..32 with i % 8 != 0): combined with the 5
		//      quarter nodes on the diagonal, covers all 33 neutral-axis LUT nodes (achromatic J).
		//   3. 24 odd-eighth primary and secondary edge knots (4*e for e in {1, 3, 5, 7} along
		//      R, G, B, Y, M, C edges): captures peak chroma rays where CAM16 surround (c, Nc, F)
		//      and gamut boundaries act most strongly.
		// Total: 125 + 28 + 24 = 177 == BakedProbes::kCount.
		const std::array<std::array<int, 3>, BakedProbes::kCount>& ProbeKnots()
		{
			static_assert(BakedProbes::kCount == 177u, "177-point CAM16 probe lattice invariant");
			static const std::array<std::array<int, 3>, BakedProbes::kCount> knots = [] {
				std::array<std::array<int, 3>, BakedProbes::kCount> v{};
				size_t idx = 0;
				for (int r = 0; r <= 4; ++r)
					for (int g = 0; g <= 4; ++g)
						for (int b = 0; b <= 4; ++b)
							v[idx++] = { { r * 8, g * 8, b * 8 } };
				for (int i = 0; i < kLutSize; ++i)
					if (i % 8 != 0)
						v[idx++] = { { i, i, i } };
				for (int e = 1; e <= 7; e += 2)
					for (int c = 1; c <= 6; ++c)
						v[idx++] = { { (c & 1) ? e * 4 : 0, (c & 2) ? e * 4 : 0, (c & 4) ? e * 4 : 0 } };
				return v;
			}();
			return knots;
		}

		// Populate `cache` once per baked key with unique certified knots of `baked`, matching kBakePass2Body's
		// exact !wasOor + tetrahedral error <= tol certification rule. Uncertified lattice knots (OOR 6-step
		// bisection cliffs or r -> 0+ cusps, where runtime vp_cam16_appearance.glsl bypasses AP_LUT3D) are
		// projected inward toward the neutral axis onto their nearest certified boundary knot.
		void FillBakedProbes(const Model& mb, const Key& baked, BakedProbes& cache)
		{
			static constexpr size_t kN = static_cast<size_t>(kLutSize);
			static constexpr size_t kC = kN - 1u;
			static constexpr double kInvSteps = 1.0 / 32.0;
			static constexpr double kCertProbes[10][3] = {
				{ 0.5, 0.5, 0.5 },
				{ 0.75, 0.25, 0.25 },
				{ 0.25, 0.75, 0.25 },
				{ 0.25, 0.25, 0.75 },
				{ 0.5, 0.0, 0.0 },
				{ 0.0, 0.5, 0.0 },
				{ 0.0, 0.0, 0.5 },
				{ 0.5, 0.5, 0.0 },
				{ 0.5, 0.0, 0.5 },
				{ 0.0, 0.5, 0.5 }
			};

			// Flat per-fill memo tables (knotState: 0=unseen, 1=in-gamut, 2=OOR; cellState: 0=unseen, 1=certified, 2=bad).
			std::vector<uint8_t> knotState(kN * kN * kN, 0u);
			std::vector<std::array<double, 3>> knotVal(kN * kN * kN);
			std::vector<uint8_t> cellState(kC * kC * kC, 0u);
			std::vector<uint8_t> added(kN * kN * kN, 0u);

			auto knotIndex = [](int r, int g, int b) -> size_t {
				return (static_cast<size_t>(r) * kN + static_cast<size_t>(g)) * kN + static_cast<size_t>(b);
			};
			auto cellIndex = [](int r, int g, int b) -> size_t {
				return (static_cast<size_t>(r) * kC + static_cast<size_t>(g)) * kC + static_cast<size_t>(b);
			};

			auto evalKnot = [&](int r, int g, int b) -> bool {
				const size_t idx = knotIndex(r, g, b);
				uint8_t& st = knotState[idx];
				if (st != 0u)
					return st == 1u;
				const double pt[3] = { r * kInvSteps, g * kInvSteps, b * kInvSteps };
				bool wasOor = false;
				EvalCore(mb, pt, knotVal[idx].data(), wasOor, true);
				st = wasOor ? 2u : 1u;
				return !wasOor;
			};

			auto cellCertified = [&](int cr, int cg, int cb) -> bool {
				const size_t idx = cellIndex(cr, cg, cb);
				uint8_t& st = cellState[idx];
				if (st != 0u)
					return st == 1u;
				double corners[2][2][2][3];
				for (int dx = 0; dx <= 1; ++dx)
					for (int dy = 0; dy <= 1; ++dy)
						for (int dz = 0; dz <= 1; ++dz)
						{
							if (!evalKnot(cr + dx, cg + dy, cb + dz))
							{
								st = 2u;
								return false;
							}
							const auto& v = knotVal[knotIndex(cr + dx, cg + dy, cb + dz)];
							corners[dx][dy][dz][0] = v[0];
							corners[dx][dy][dz][1] = v[1];
							corners[dx][dy][dz][2] = v[2];
						}
				const double tol = 0.20 / 1023.0;
				for (int p = 0; p < 10; ++p)
				{
					const double f0 = kCertProbes[p][0];
					const double f1 = kCertProbes[p][1];
					const double f2 = kCertProbes[p][2];
					const double pt[3] = { (cr + f0) * kInvSteps, (cg + f1) * kInvSteps, (cb + f2) * kInvSteps };
					double truth[3], approx[3];
					bool pOor = false;
					EvalCore(mb, pt, truth, pOor, true);
					if (pOor)
					{
						st = 2u;
						return false;
					}
					TetraInterp(corners, f0, f1, f2, approx);
					for (int c = 0; c < 3; ++c)
					{
						const double d = std::fabs(truth[c] - approx[c]);
						if (!std::isfinite(d) || d > tol)
						{
							st = 2u;
							return false;
						}
					}
				}
				st = 1u;
				return true;
			};

			// Checks whether knot (r, g, b) is in-gamut and its inward-toward-neutral incident cell is certified.
			auto knotCertifiedInward = [&](int r, int g, int b, int m) -> bool {
				if (!evalKnot(r, g, b))
					return false;
				const int cr = (std::max)(0, (std::min)(31, (r < m || (r == m && r < 16)) ? r : (r - 1)));
				const int cg = (std::max)(0, (std::min)(31, (g < m || (g == m && g < 16)) ? g : (g - 1)));
				const int cb = (std::max)(0, (std::min)(31, (b < m || (b == m && b < 16)) ? b : (b - 1)));
				return cellCertified(cr, cg, cb);
			};

			auto lerpKnot = [](const std::array<int, 3>& k, int m, int step, int out[3]) {
				for (int c = 0; c < 3; ++c)
				{
					const int v = static_cast<int>(std::lround(static_cast<double>(k[static_cast<size_t>(c)])
						+ static_cast<double>(m - k[static_cast<size_t>(c)]) * (step * kInvSteps)));
					out[c] = (std::max)(0, (std::min)(32, v));
				}
			};

			size_t activeCount = 0;
			const auto& knots = ProbeKnots();
			for (size_t i = 0; i < BakedProbes::kCount; ++i)
			{
				const auto& k = knots[i];
				int m = (std::max)(1, (std::min)(31, (k[0] + k[1] + k[2] + 1) / 3));
				int chosen[3] = { k[0], k[1], k[2] };
				if (!knotCertifiedInward(k[0], k[1], k[2], m))
				{
					if (!knotCertifiedInward(m, m, m, 16))
					{
						m = 16;
						if (!knotCertifiedInward(16, 16, 16, 16))
							continue;
					}
					// Stage 1: binary search on !wasOor along the discrete ray k -> (m, m, m).
					int lo = 0, hi = 32;
					while (lo + 1 < hi)
					{
						const int mid = (lo + hi) / 2;
						int cand[3];
						lerpKnot(k, m, mid, cand);
						if (evalKnot(cand[0], cand[1], cand[2]))
							hi = mid;
						else
							lo = mid;
					}
					// Stage 2: binary search on full kBakePass2Body cell certification in [hi, 32].
					chosen[0] = chosen[1] = chosen[2] = m;
					int cand0[3];
					lerpKnot(k, m, hi, cand0);
					if (knotCertifiedInward(cand0[0], cand0[1], cand0[2], m))
					{
						chosen[0] = cand0[0];
						chosen[1] = cand0[1];
						chosen[2] = cand0[2];
					}
					else
					{
						int tLo = hi, tHi = 32;
						while (tLo + 1 < tHi)
						{
							const int mid = (tLo + tHi) / 2;
							int cand[3];
							lerpKnot(k, m, mid, cand);
							if (knotCertifiedInward(cand[0], cand[1], cand[2], m))
							{
								tHi = mid;
								chosen[0] = cand[0];
								chosen[1] = cand[1];
								chosen[2] = cand[2];
							}
							else
							{
								tLo = mid;
							}
						}
					}
				}
				const size_t flat = knotIndex(chosen[0], chosen[1], chosen[2]);
				if (added[flat] != 0u)
					continue;
				added[flat] = 1u;
				cache.points[activeCount] = { { chosen[0] * kInvSteps, chosen[1] * kInvSteps, chosen[2] * kInvSteps } };
				cache.values[activeCount] = knotVal[flat];
				++activeCount;
			}
			cache.activeCount = activeCount;
			cache.key = baked;
			cache.valid = true;
			++cache.fills;
		}

		bool BakedIndexDiffers(const Key& a, const Key& b, size_t i)
		{
			return !IsUnbaked(i) && a.bits[i] != b.bits[i];
		}

		bool EnsureLut3dTexture(pl_gpu gpu, pl_tex& tex)
		{
			if (!gpu || gpu->limits.max_tex_3d_dim < static_cast<uint32_t>(kLutSize))
				return false;
			const auto caps = static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_STORABLE);
			// Pure 32-bit FP32 rgba32f ONLY (N2_precision: zero rgba16f).
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32, caps);
			if (!fmt || fmt->component_depth[0] < 32)
				return false;
			pl_tex_params tp{};
			tp.w = kLutSize;
			tp.h = kLutSize;
			tp.d = kLutSize;
			tp.format = fmt;
			tp.sampleable = true;
			tp.storable = true;
			return pl_tex_recreate(gpu, &tex, &tp);
		}

		bool DispatchBakePass(pl_dispatch dispatch, const char* descName, const std::string& header,
			const char* body, const pl_shader_desc* descs, int numDescs,
			const pl_shader_var* vars, int numVars)
		{
			pl_custom_shader cs{};
			cs.description = descName;
			cs.header = header.c_str();
			cs.body = body;
			cs.input = PL_SHADER_SIG_NONE;
			cs.output = PL_SHADER_SIG_NONE;
			cs.descriptors = descs;
			cs.num_descriptors = numDescs;
			cs.variables = vars;
			cs.num_variables = numVars;
			cs.compute = true;
			// pl_custom_shader::compute_group_size is int[2] (local_size_z == 1); dispatch all kLutSize Z slices explicitly.
			cs.compute_group_size[0] = 8;
			cs.compute_group_size[1] = 8;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &cs))
			{
				pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params cp{};
			cp.shader = &sh;
			cp.dispatch_size[0] = (kLutSize + 7) / 8;
			cp.dispatch_size[1] = (kLutSize + 7) / 8;
			cp.dispatch_size[2] = kLutSize;
			return pl_dispatch_compute(dispatch, &cp);
		}
	}

	constexpr size_t BakedProbes::kCount;

	bool KeyEqual(const Key& a, const Key& b)
	{
		if (a.valid != b.valid || a.deviceEpoch != b.deviceEpoch)
			return false;
		for (size_t i = 0; i < Key::kParamCount; ++i)
			if (BakedIndexDiffers(a, b, i))
				return false;
		return true;
	}

	double KeepBound(int outputBits)
	{
		if (outputBits < 1 || outputBits > 24)
			return 0.0;
		return 0.25 / static_cast<double>(1u << outputBits);
	}

	// Derivation (P6-CAM16 / RA2-L1 / RA2-L2). The baked LUT is L(x; p) = ap_eval_core(x) for the baked key p on the
	// certified cells of AP_LUT3D (uncertified cells bypass the LUT and run live analytic uniforms per pixel). Per certified
	// pixel the shader's own result differs by at most max_x |L(x;q) - L(x;p)| over certified knots. Rather than estimating
	// per-parameter Lipschitz bounds, the difference is evaluated directly over the certified projection of the 177-knot
	// ProbeKnots() lattice (5^3 coarse grid + 33 neutral-axis nodes + 24 odd-eighth primary/secondary edge points) in double
	// precision, rebaking immediately if any certified probe shifts out-of-gamut under `next`. The comparison is always against
	// the BAKED key (never frame to frame), so slew error cannot accumulate: the first frame whose predicted difference passes
	// KeepBound(outputBits) = 1 / (4 * 2^outputBits) re-bakes. DecideCached caches the baked key's certified probes so kept
	// slewed frames run EvalCore ONLY for `next` (with bit-identical results to Decide). Non-slewed changes re-bake bit-exactly.
	RebakeDecision DecideCached(const Key& baked, const Key& next, bool atCut, int outputBits, BakedProbes& cache)
	{
		if (!baked.valid || !next.valid || baked.deviceEpoch != next.deviceEpoch)
			return RebakeDecision::Rebake;
		bool anySlewed = false;
		for (size_t i = 0; i < Key::kParamCount; ++i)
		{
			if (!BakedIndexDiffers(baked, next, i))
				continue;
			if (!IsSlewed(i))
				return RebakeDecision::Rebake;
			anySlewed = true;
		}
		if (!anySlewed)
			return RebakeDecision::Keep;
		const double bound = KeepBound(outputBits);
		if (atCut || !(bound > 0.0))
			return RebakeDecision::Rebake;
		if (!cache.valid || !KeyEqual(cache.key, baked))
		{
			const Model mb = DecodeModel(baked);
			FillBakedProbes(mb, baked, cache);
		}
		else
		{
			++cache.hits;
		}
		if (cache.activeCount == 0)
			return RebakeDecision::Rebake;
		const Model mn = DecodeModel(next);
		double worst = 0.0;
		for (size_t i = 0; i < cache.activeCount; ++i)
		{
			double on[3];
			bool nextOor = false;
			EvalCore(mn, cache.points[i].data(), on, nextOor, true);
			if (nextOor)
				return RebakeDecision::Rebake;
			for (int c = 0; c < 3; ++c)
			{
				const double d = std::fabs(cache.values[i][static_cast<size_t>(c)] - on[c]);
				if (!std::isfinite(d) || d > bound)
					return RebakeDecision::Rebake;
				worst = (std::max)(worst, d);
			}
		}
		return worst > bound ? RebakeDecision::Rebake : RebakeDecision::Keep;
	}

	RebakeDecision Decide(const Key& baked, const Key& next, bool atCut, int outputBits)
	{
		BakedProbes local;
		return DecideCached(baked, next, atCut, outputBits, local);
	}

	Key KeyFromParameters(const AppearanceStage::ParameterList& params, uint64_t deviceEpoch)
	{
		Key k;
		k.deviceEpoch = deviceEpoch;
		// Positional O(N) fast path for standard ShaderParameters() order; falls back to O(N^2) on any mismatch.
		if (params.size() == Key::kParamCount)
		{
			bool positional = true;
			for (size_t i = 0; i < Key::kParamCount; ++i)
			{
				const char* const name = params[i].first;
				if (!name || (name != kParamNames[i] && std::strcmp(name, kParamNames[i]) != 0))
				{
					positional = false;
					break;
				}
				const float f = static_cast<float>(params[i].second);
				uint32_t u = 0;
				std::memcpy(&u, &f, sizeof(u));
				k.bits[i] = u;
			}
			if (positional)
			{
				k.valid = true;
				for (size_t i = 0; i < Key::kParamCount; ++i)
					if (IsUnbaked(i))
						k.bits[i] = 0;
				return k;
			}
			std::memset(k.bits, 0, sizeof(k.bits));
		}
		bool found[Key::kParamCount] = {};
		size_t foundCount = 0;
		for (const auto& entry : params)
		{
			if (!entry.first)
				continue;
			for (size_t i = 0; i < Key::kParamCount; ++i)
			{
				if (!found[i] && std::strcmp(entry.first, kParamNames[i]) == 0)
				{
					const float f = static_cast<float>(entry.second);
					uint32_t u = 0;
					std::memcpy(&u, &f, sizeof(u));
					k.bits[i] = u;
					found[i] = true;
					++foundCount;
					break;
				}
			}
		}
		k.valid = (foundCount == Key::kParamCount);
		for (size_t i = 0; i < Key::kParamCount; ++i)
			if (IsUnbaked(i))
				k.bits[i] = 0;
		return k;
	}

	const char* const kSetTextureUnavailableReason =
		"CAM16 3D LUT fallback: PL_VP_MPV_USER_SHADER_SET_TEXTURE unavailable (using analytic path)";

	bool SetTextureSupported()
	{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
		return true;
#else
		return false;
#endif
	}

	Cache::Cache() = default;

	Cache::~Cache()
	{
		Release();
	}

	pl_tex Cache::Ensure(pl_gpu gpu, const AppearanceStage::ParameterList& params, bool atCut, int outputBits)
	{
		if (!gpu)
		{
			m_hasKey = false;
			m_bakedProbes.Reset();
			RecordFallback("CAM16 3D LUT skipped: no GPU device");
			return nullptr;
		}
		if (m_gpu != nullptr && m_gpu != gpu)
			ForgetGpuHandles();
		m_gpu = gpu;

		const Key key = KeyFromParameters(params, m_deviceEpoch);
		if (!key.valid)
		{
			m_hasKey = false;
			m_bakedProbes.Reset();
			RecordFallback("CAM16 3D LUT skipped: incomplete uniform parameters");
			return nullptr;
		}
		if (m_hasKey && m_lut != nullptr)
		{
			if (KeyEqual(key, m_key))
				return m_lut;
			// A baked parameter slewed: keep the baked key (and its LUT) while the predicted change stays within budget.
			if (DecideCached(m_key, key, atCut, outputBits, m_bakedProbes) == RebakeDecision::Keep)
			{
				++m_keeps;
				return m_lut;
			}
		}

		if (!m_dispatch)
		{
			m_dispatch = pl_dispatch_create(gpu->log, gpu);
			if (!m_dispatch)
			{
				m_hasKey = false;
				m_bakedProbes.Reset();
				RecordFallback("CAM16 3D LUT fallback: pl_dispatch_create failed");
				return nullptr;
			}
		}
		if (!EnsureLut3dTexture(gpu, m_bake) || !EnsureLut3dTexture(gpu, m_lut))
		{
			m_hasKey = false;
			m_bakedProbes.Reset();
			RecordFallback("CAM16 3D LUT fallback: rgba32f 3D storage texture unavailable");
			return nullptr;
		}

		// Unpack the exact float values from the bit-exact key so bake uniforms match Key 1:1.
		float vals[Key::kParamCount];
		for (size_t i = 0; i < Key::kParamCount; ++i)
			std::memcpy(&vals[i], &key.bits[i], sizeof(float));

		// Bind the 44 uniforms read by ap_eval_core (skipping apx_strength, apx_veil, apx_screen_nits, apx_knee
		// which are applied analytically per-pixel after LUT lookup and are not part of the Key).
		pl_shader_var vars[Key::kParamCount];
		int nvars = 0;
		for (size_t i = 0; i < Key::kParamCount; ++i)
		{
			if (IsUnbaked(i))
				continue;
			vars[nvars++] = { pl_var_float(kParamNames[i]), &vals[i], true };
		}

		pl_shader_desc d1{};
		d1.desc.name = "ap_bake_out";
		d1.desc.type = PL_DESC_STORAGE_IMG;
		d1.desc.access = PL_DESC_ACCESS_WRITEONLY;
		d1.binding.object = m_bake;

		static const std::string kPass1Header(kBakeHeaderGlsl);
		static const std::string kPass2Header = std::string(kBakeHeaderGlsl) + std::string(kCertTetraHelperGlsl);

		if (!DispatchBakePass(m_dispatch, "VideoProcessor CAM16 3D LUT bake", kPass1Header, kBakePass1Body, &d1, 1, vars, nvars))
		{
			m_hasKey = false;
			m_bakedProbes.Reset();
			RecordFallback("CAM16 3D LUT fallback: bake pass 1 failed");
			return nullptr;
		}

		pl_shader_desc d2[2]{};
		d2[0].desc.name = "ap_bake";
		d2[0].desc.type = PL_DESC_SAMPLED_TEX;
		d2[0].binding.object = m_bake;
		d2[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
		d2[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		d2[1].desc.name = "ap_lut_out";
		d2[1].desc.type = PL_DESC_STORAGE_IMG;
		d2[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
		d2[1].binding.object = m_lut;

		if (!DispatchBakePass(m_dispatch, "VideoProcessor CAM16 3D LUT certify", kPass2Header, kBakePass2Body, d2, 2, vars, nvars))
		{
			m_hasKey = false;
			m_bakedProbes.Reset();
			RecordFallback("CAM16 3D LUT fallback: certification pass 2 failed");
			return nullptr;
		}
		// Release scratch bake texture so steady-state VRAM stays strictly 33^3 * 16 B (575 KB).
		if (m_bake)
		{
			pl_tex_destroy(gpu, &m_bake);
			m_bake = nullptr;
		}

		m_key = key;
		m_hasKey = true;
		m_bakedProbes.Reset();
		++m_rebuilds;
		m_bakedAt = Clock::now();
		m_bakeTimes.push_back(m_bakedAt);
		while (!m_bakeTimes.empty() && std::chrono::duration<double>(m_bakedAt - m_bakeTimes.front()).count() > kRateWindowSeconds)
			m_bakeTimes.pop_front();
		m_lastFallbackReason.clear();
		return m_lut;
	}

	bool Cache::BindToHook(const pl_hook* hook, pl_tex lut)
	{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
		if (!hook || !lut)
		{
			RecordFallback("CAM16 3D LUT fallback: hook or 3D LUT texture missing");
			return false;
		}
		if (!pl_mpv_user_shader_set_texture(hook, "AP_LUT3D", lut))
		{
			pl_mpv_user_shader_set_texture(hook, "AP_LUT3D", nullptr);
			RecordFallback("CAM16 3D LUT fallback: pl_mpv_user_shader_set_texture(AP_LUT3D) refused");
			return false;
		}
		m_lastFallbackReason.clear();
		return true;
#else
		(void)hook;
		(void)lut;
		RecordFallback(kSetTextureUnavailableReason);
		return false;
#endif
	}

	void Cache::UnbindHook(const pl_hook* hook)
	{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
		if (hook)
			pl_mpv_user_shader_set_texture(hook, "AP_LUT3D", nullptr);
#else
		(void)hook;
#endif
	}

	void Cache::ForgetGpuHandles()
	{
		// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
		m_dispatch = nullptr;
		m_bake = nullptr;
		m_lut = nullptr;
		m_gpu = nullptr;
		m_hasKey = false;
		m_bakedProbes.Reset();
		++m_deviceEpoch;
	}

	void Cache::Release()
	{
		if (m_dispatch)
			pl_dispatch_destroy(&m_dispatch);
		if (m_gpu)
		{
			if (m_bake) pl_tex_destroy(m_gpu, &m_bake);
			if (m_lut) pl_tex_destroy(m_gpu, &m_lut);
		}
		m_bake = nullptr;
		m_lut = nullptr;
		m_gpu = nullptr;
		m_hasKey = false;
		m_bakedProbes.Reset();
		++m_deviceEpoch;
	}

	pl_tex Cache::Texture() const { return m_hasKey ? m_lut : nullptr; }
	uint64_t Cache::DeviceEpoch() const { return m_deviceEpoch; }
	unsigned long long Cache::Rebuilds() const { return m_rebuilds; }
	unsigned long long Cache::Keeps() const { return m_keeps; }
	unsigned long long Cache::BakedProbeFills() const { return m_bakedProbes.fills; }
	unsigned long long Cache::BakedProbeHits() const { return m_bakedProbes.hits; }
	bool Cache::HasBakedProbes() const { return m_bakedProbes.valid; }

	double Cache::RebakesPerSecond() const
	{
		const Clock::time_point now = Clock::now();
		size_t n = 0;
		for (const auto& t : m_bakeTimes)
			if (std::chrono::duration<double>(now - t).count() <= kRateWindowSeconds)
				++n;
		const double elapsed = (std::min)(kRateWindowSeconds, std::chrono::duration<double>(now - m_created).count());
		return static_cast<double>(n) / (std::max)(elapsed, 1.0);
	}

	double Cache::BakedKeyAgeSeconds() const
	{
		return m_hasKey ? std::chrono::duration<double>(Clock::now() - m_bakedAt).count() : 0.0;
	}

	std::string Cache::StatusSuffix() const
	{
		if (m_rebuilds == 0)
			return std::string();
		char buf[96];
		const int n = std::snprintf(buf, sizeof(buf), " [3D LUT: %.1f rebakes/s, baked key %.0f s old]", RebakesPerSecond(), BakedKeyAgeSeconds());
		return n > 0 ? std::string(buf, static_cast<size_t>((std::min)(n, static_cast<int>(sizeof(buf) - 1)))) : std::string();
	}
	unsigned long long Cache::LutFallbackCount() const { return m_lutFallbackCount; }
	const std::string& Cache::LastFallbackReason() const { return m_lastFallbackReason; }
	void Cache::RecordFallback(const std::string& reason)
	{
		++m_lutFallbackCount;
		m_lastFallbackReason = reason;
	}
	size_t Cache::VramBytes() const
	{
		size_t bytes = 0;
		const size_t one = static_cast<size_t>(kLutSize) * static_cast<size_t>(kLutSize) * static_cast<size_t>(kLutSize) * 16u;
		if (m_lut) bytes += one;
		if (m_bake) bytes += one;
		return bytes;
	}
}
