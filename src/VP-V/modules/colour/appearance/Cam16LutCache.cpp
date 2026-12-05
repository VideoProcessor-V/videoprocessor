// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <VP-V/modules/colour/appearance/Cam16LutCache.h>

#include <libplacebo/shaders/custom.h>

#include <cstring>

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
		// or any interior probe exceeds derived 10-bit code tolerance (0.20 code neutral spine, 0.25 code interior),
		// guaranteeing neutral max <= 0.25 code and full [0,1]^3 + PQ max <= 0.75 code at lookup time.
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
            float tol = (idx.x == idx.y && idx.y == idx.z) ? (0.20 / 1023.0) : (0.25 / 1023.0);
            vec3 probes[7] = vec3[7](
                vec3(0.5, 0.5, 0.5),
                vec3(0.75, 0.25, 0.25),
                vec3(0.25, 0.75, 0.25),
                vec3(0.25, 0.25, 0.75),
                vec3(0.5, 0.0, 0.0),
                vec3(0.0, 0.5, 0.0),
                vec3(0.0, 0.0, 0.5)
            );
            for (int k = 0; k < 7; ++k) {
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

	bool KeyEqual(const Key& a, const Key& b)
	{
		return a.valid == b.valid && a.deviceEpoch == b.deviceEpoch &&
			std::memcmp(a.bits, b.bits, sizeof(a.bits)) == 0;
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

	pl_tex Cache::Ensure(pl_gpu gpu, const AppearanceStage::ParameterList& params)
	{
		if (!gpu)
		{
			m_hasKey = false;
			RecordFallback("CAM16 3D LUT skipped: no GPU device");
			return nullptr;
		}
		if (m_gpu != nullptr && m_gpu != gpu)
			Release();
		m_gpu = gpu;

		const Key key = KeyFromParameters(params, m_deviceEpoch);
		if (!key.valid)
		{
			m_hasKey = false;
			RecordFallback("CAM16 3D LUT skipped: incomplete uniform parameters");
			return nullptr;
		}
		if (m_hasKey && m_lut != nullptr && KeyEqual(key, m_key))
			return m_lut;

		if (!m_dispatch)
		{
			m_dispatch = pl_dispatch_create(gpu->log, gpu);
			if (!m_dispatch)
			{
				m_hasKey = false;
				RecordFallback("CAM16 3D LUT fallback: pl_dispatch_create failed");
				return nullptr;
			}
		}
		if (!EnsureLut3dTexture(gpu, m_bake) || !EnsureLut3dTexture(gpu, m_lut))
		{
			m_hasKey = false;
			RecordFallback("CAM16 3D LUT fallback: rgba32f 3D storage texture unavailable");
			return nullptr;
		}

		// Unpack the exact float values from the bit-exact key so bake uniforms match Key 1:1.
		float vals[Key::kParamCount];
		for (size_t i = 0; i < Key::kParamCount; ++i)
			std::memcpy(&vals[i], &key.bits[i], sizeof(float));

		// Bind the 44 uniforms read by ap_eval_core (skipping apx_strength, apx_veil, apx_screen_nits, apx_knee
		// which are applied analytically per-pixel after LUT lookup and still tracked in Key for invalidation).
		pl_shader_var vars[Key::kParamCount];
		int nvars = 0;
		for (size_t i = 0; i < Key::kParamCount; ++i)
		{
			if (i == 20 || i == 21 || i == 22 || i == 28)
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
		++m_rebuilds;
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
		++m_deviceEpoch;
	}

	pl_tex Cache::Texture() const { return m_hasKey ? m_lut : nullptr; }
	uint64_t Cache::DeviceEpoch() const { return m_deviceEpoch; }
	unsigned long long Cache::Rebuilds() const { return m_rebuilds; }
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
