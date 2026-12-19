// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave P3 GPU VRAM & Kernel Optimization Red-Team Adversarial Parity & Negative-Control Tests (Rule 3 & Rule 8):
//   - REP-04: CrossfadeMix::Mixer idle VRAM reclaim (FeatureTextureIdle hysteresis, mid-mix capturedValid safety
//     guard, thrash-backoff doubling, memoryPressure override, and bit-identical re-alloc parity).
//   - REP-03: SourceRebase::Module::InversePlane shared-memory H/V tiling 0-ULP parity vs independent CPU
//     KernelInverse::InverseLine oracle on odd/non-multiple/sub-tile dims, 1-comp r16 & 4-comp rgba32f/rgba16f,
//     across 2-axis, X-only, and Y-only modes, plus high-frequency chirp negative control vs 2x2 box downscale.
//   - REP-08 + REP-09: NetFusion::FusedLayerGlsl workgroup-uniform early-out gate GLSL structure + GPU WARP parity
//     across all 4 modes (Direct/Winograd x fp32/fp16) covering closed-WG stale-output overwrite, open WG, straddling
//     WG, and NaN-open semantics vs CpuNetExecutor; plus PlNetRunner mul-keyed header cache across varying mul values.
//   - REP-02: TdV2::Gpu::Shaders (13 builders) & TdV2::Gpu::ChromaShaders (7 builders) Cached* / Build* stability,
//     pointer-identity cache verification, byte-exact parity, and pairwise distinctness negative control.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/vprenderer/FeatureTextureIdle.h>
#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2ChromaGpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Config.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Gpu.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Shaders.h>
#include <VP-V/modules/repair/texture_restore/CrossfadeMix.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/nets/CpuNetExecutor.h>
#include <VP-V/nets/NetFusion.h>
#include <VP-V/nets/NetPackage.h>
#include <VP-V/nets/NetRunner.h>
#include <VP-V/nets/PlNetRunner.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace WaveP3GpuVramKernelTestsNs
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		// Headless WARP (or VP_TEST_GPU=hardware) libplacebo D3D11 device + dispatch + optional renderer.
		struct WarpVramDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_renderer renderer = nullptr;
			std::string name;

			WarpVramDevice() = default;
			WarpVramDevice(const WarpVramDevice&) = delete;
			WarpVramDevice& operator=(const WarpVramDevice&) = delete;
			~WarpVramDevice()
			{
				if (renderer != nullptr)
					pl_renderer_destroy(&renderer);
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
				if (d3d11 != nullptr)
					pl_d3d11_destroy(&d3d11);
				if (log != nullptr)
					pl_log_destroy(&log);
			}

			bool Create(bool withRenderer = false)
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_ERR;
				lp.log_cb = [](void*, enum pl_log_level, const char* msg) {
					Logger::WriteMessage((std::string("libplacebo: ") + msg + "\n").c_str());
				};
				log = pl_log_create(PL_API_VER, &lp);
				if (!log)
					return false;
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&name);
				d3d11 = pl_d3d11_create(log, &dp);
				if (!d3d11 || !d3d11->gpu)
					return false;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				if (!dispatch)
					return false;
				if (withRenderer)
				{
					renderer = pl_renderer_create(log, gpu);
					if (!renderer)
						return false;
				}
				return true;
			}

			VpNets::NetDeviceContext NetDevice() const
			{
				VpNets::NetDeviceContext d;
				d.gpu = const_cast<pl_gpu_t*>(gpu);
				d.dispatch = dispatch;
				return d;
			}
		};

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard() = default;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
			~TexGuard()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
			}
		};

		float HalfBitsToFloat(uint16_t hb)
		{
			const int e = (hb >> 10) & 31;
			const int m = hb & 1023;
			float v = 0.0f;
			if (e == 0)
				v = std::ldexp(static_cast<float>(m), -24);
			else if (e == 31)
				v = (m == 0) ? std::numeric_limits<float>::infinity() : std::numeric_limits<float>::quiet_NaN();
			else
				v = std::ldexp(static_cast<float>(m + 1024), e - 25);
			return (hb & 0x8000u) ? -v : v;
		}

		// Downloads any sampleable/host_readable GPU texture into a packed w*h*4 RGBA float buffer.
		// Handles non-host_readable textures cleanly via blit or pl_shader_sample_direct staging.
		std::vector<float> DownloadTexAsRgbaFloat(pl_gpu gpu, pl_dispatch dispatch, pl_tex src)
		{
			Assert::IsNotNull(gpu, L"DownloadTexAsRgbaFloat: null gpu");
			Assert::IsNotNull(src, L"DownloadTexAsRgbaFloat: null src");
			const int w = src->params.w;
			const int h = src->params.h;
			const pl_fmt fmt = src->params.format;
			Assert::IsNotNull(fmt, L"DownloadTexAsRgbaFloat: null format");

			auto decodeRaw = [&](pl_tex readable) {
				const pl_fmt rfmt = readable->params.format;
				const int comps = rfmt->num_components;
				const int hbits = rfmt->host_bits[0];
				const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
				std::vector<uint8_t> raw(n * static_cast<size_t>(rfmt->texel_size), 0u);
				pl_tex_transfer_params dl{};
				dl.tex = readable;
				dl.ptr = raw.data();
				pl_gpu_finish(gpu);
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed");

				std::vector<float> out(n * 4u, 0.0f);
				for (size_t i = 0; i < n; ++i)
				{
					out[i * 4u + 3u] = 1.0f;
					for (int c = 0; c < comps && c < 4; ++c)
					{
						float v = 0.0f;
						if (rfmt->type == PL_FMT_UNORM && hbits == 16)
						{
							uint16_t u = 0;
							std::memcpy(&u, raw.data() + (i * static_cast<size_t>(comps) + static_cast<size_t>(c)) * 2u, 2u);
							v = static_cast<float>(static_cast<double>(u) / 65535.0);
						}
						else if (rfmt->type == PL_FMT_UNORM && hbits == 8)
						{
							const uint8_t u = raw[i * static_cast<size_t>(comps) + static_cast<size_t>(c)];
							v = static_cast<float>(static_cast<double>(u) / 255.0);
						}
						else if (rfmt->type == PL_FMT_FLOAT && hbits == 16)
						{
							uint16_t hb = 0;
							std::memcpy(&hb, raw.data() + (i * static_cast<size_t>(comps) + static_cast<size_t>(c)) * 2u, 2u);
							v = HalfBitsToFloat(hb);
						}
						else
						{
							std::memcpy(&v, raw.data() + (i * static_cast<size_t>(comps) + static_cast<size_t>(c)) * 4u, 4u);
						}
						out[i * 4u + static_cast<size_t>(c)] = v;
					}
				}
				return out;
			};

			if (src->params.host_readable)
				return decodeRaw(src);

			if (src->params.blit_src && (fmt->caps & PL_FMT_CAP_BLITTABLE))
			{
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt;
				tp.blit_dst = true;
				tp.host_readable = true;
				TexGuard staging(gpu, pl_tex_create(gpu, &tp));
				Assert::IsNotNull(staging.tex, L"staging blit texture create failed");
				pl_tex_blit_params bp{};
				bp.src = src;
				bp.dst = staging.tex;
				bp.src_rc = { 0, 0, 0, w, h, 1 };
				bp.dst_rc = { 0, 0, 0, w, h, 1 };
				bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
				pl_tex_blit(gpu, &bp);
				return decodeRaw(staging.tex);
			}

			// Fallback via pl_shader_sample_direct into rgba32f (lossless for r16/f16/f32).
			Assert::IsNotNull(dispatch, L"DownloadTexAsRgbaFloat: null dispatch for sample fallback");
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = pl_find_named_fmt(gpu, "rgba32f");
			tp.renderable = true;
			tp.host_readable = true;
			Assert::IsNotNull(tp.format, L"rgba32f format unavailable");
			TexGuard staging(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(staging.tex, L"staging sample texture create failed");
			pl_shader sh = pl_dispatch_begin(dispatch);
			pl_sample_src ss{};
			ss.tex = src;
			ss.components = fmt->num_components;
			Assert::IsTrue(pl_shader_sample_direct(sh, &ss), L"pl_shader_sample_direct failed");
			pl_dispatch_params dp{};
			dp.shader = &sh;
			dp.target = staging.tex;
			Assert::IsTrue(pl_dispatch_finish(dispatch, &dp), L"staging dispatch failed");
			return decodeRaw(staging.tex);
		}

		// Uploads a single-plane r16 UNORM texture from normalized [0,1] values (and writes back exact quantized values).
		pl_tex UploadR16Normalized(pl_gpu gpu, const std::vector<float>& src, int w, int h, std::vector<float>& outQuantized)
		{
			const pl_fmt fmt = pl_find_named_fmt(gpu, "r16");
			Assert::IsNotNull(fmt, L"r16 format unavailable");
			const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
			std::vector<uint16_t> u16(n, 0u);
			outQuantized.resize(n);
			for (size_t i = 0; i < n; ++i)
			{
				const double clamped = (std::min)(1.0, (std::max)(0.0, static_cast<double>(src[i])));
				const uint16_t q = static_cast<uint16_t>(std::lround(clamped * 65535.0));
				u16[i] = q;
				outQuantized[i] = static_cast<float>(static_cast<double>(q) / 65535.0);
			}
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.initial_data = u16.data();
			pl_tex tex = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(tex, L"UploadR16Normalized pl_tex_create failed");
			return tex;
		}

		// Uploads a single-plane 4-component float texture ("rgba32f" or "rgba16f").
		pl_tex UploadRgbaFloat(pl_gpu gpu, const std::vector<float>& rgba, int w, int h, const char* fmtName)
		{
			const pl_fmt fmt = pl_find_named_fmt(gpu, fmtName);
			Assert::IsNotNull(fmt, Wide(std::string("format unavailable: ") + fmtName).c_str());
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = fmt;
			tp.sampleable = true;
			// Note: libplacebo D3D11 rgba16f has host_bits[0] == 32 (accepts fp32 host data).
			std::vector<uint16_t> halfBuf;
			if (fmt->host_bits[0] == 16)
			{
				halfBuf.resize(rgba.size());
				for (size_t i = 0; i < rgba.size(); ++i)
				{
					// Round to IEEE fp16 via VpNets::RoundToHalf then pack bits.
					const float rf = VpNets::RoundToHalf(rgba[i]);
					uint32_t bits = 0;
					std::memcpy(&bits, &rf, sizeof(bits));
					const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
					const int exp32 = static_cast<int>((bits >> 23) & 0xFFu) - 127;
					const uint32_t mant = bits & 0x7FFFFFu;
					uint16_t h16 = sign;
					if (exp32 > 15)
						h16 = static_cast<uint16_t>(sign | 0x7C00u);
					else if (exp32 >= -14)
						h16 = static_cast<uint16_t>(sign | (static_cast<uint16_t>(exp32 + 15) << 10) | static_cast<uint16_t>(mant >> 13));
					halfBuf[i] = h16;
				}
				tp.initial_data = halfBuf.data();
			}
			else
			{
				tp.initial_data = rgba.data();
			}
			pl_tex tex = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(tex, Wide(std::string("UploadRgbaFloat failed: ") + fmtName).c_str());
			return tex;
		}

		// Uploads a CpuTexture (1-comp R32F or 4-comp RGBA32F) for PlNetRunner.
		pl_tex UploadNetTexture(pl_gpu gpu, const VpNets::CpuTexture& t)
		{
			const int comps = t.components >= 3 ? 4 : t.components;
			const char* fmtName = comps <= 1 ? "r32f" : (comps == 2 ? "rg32f" : "rgba32f");
			const pl_fmt fmt = pl_find_named_fmt(gpu, fmtName);
			Assert::IsNotNull(fmt, Wide(std::string("net float fmt unavailable: ") + fmtName).c_str());
			const size_t n = static_cast<size_t>(t.width) * static_cast<size_t>(t.height);
			std::vector<float> packed(n * static_cast<size_t>(comps), 0.0f);
			for (size_t i = 0; i < n; ++i)
				for (int c = 0; c < comps; ++c)
					packed[i * static_cast<size_t>(comps) + static_cast<size_t>(c)] = t.rgba[i * 4u + static_cast<size_t>(c)];
			pl_tex_params tp{};
			tp.w = t.width;
			tp.h = t.height;
			tp.format = fmt;
			tp.sampleable = true;
			tp.initial_data = packed.data();
			pl_tex tex = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(tex, L"UploadNetTexture pl_tex_create failed");
			return tex;
		}

		// Independent CPU separable KernelInverse oracle (exact KernelInverse::InverseLine per row/column).
		std::vector<float> CpuSeparableKernelInverse(const KernelInverse::Candidate& cand,
			const std::vector<float>& srcRgba, int inW, int inH, int comps, bool doX, bool doY)
		{
			const int midW = doX ? inW / 2 : inW;
			const int outH = doY ? inH / 2 : inH;
			std::vector<float> horiz(static_cast<size_t>(midW) * static_cast<size_t>(inH) * 4u, 0.0f);
			if (doX)
			{
				std::vector<float> rowIn(static_cast<size_t>(inW));
				std::vector<float> rowOut(static_cast<size_t>(midW));
				for (int c = 0; c < comps; ++c)
				{
					for (int y = 0; y < inH; ++y)
					{
						for (int x = 0; x < inW; ++x)
							rowIn[static_cast<size_t>(x)] = srcRgba[(static_cast<size_t>(y) * static_cast<size_t>(inW) + static_cast<size_t>(x)) * 4u + static_cast<size_t>(c)];
						KernelInverse::InverseLine(cand, rowIn.data(), inW, rowOut.data());
						for (int x = 0; x < midW; ++x)
							horiz[(static_cast<size_t>(y) * static_cast<size_t>(midW) + static_cast<size_t>(x)) * 4u + static_cast<size_t>(c)] = rowOut[static_cast<size_t>(x)];
					}
				}
			}
			else
			{
				horiz = srcRgba;
			}

			if (!doY)
				return horiz;

			std::vector<float> out(static_cast<size_t>(midW) * static_cast<size_t>(outH) * 4u, 0.0f);
			std::vector<float> colIn(static_cast<size_t>(inH));
			std::vector<float> colOut(static_cast<size_t>(outH));
			for (int c = 0; c < comps; ++c)
			{
				for (int x = 0; x < midW; ++x)
				{
					for (int y = 0; y < inH; ++y)
						colIn[static_cast<size_t>(y)] = horiz[(static_cast<size_t>(y) * static_cast<size_t>(midW) + static_cast<size_t>(x)) * 4u + static_cast<size_t>(c)];
					KernelInverse::InverseLine(cand, colIn.data(), inH, colOut.data());
					for (int y = 0; y < outH; ++y)
						out[(static_cast<size_t>(y) * static_cast<size_t>(midW) + static_cast<size_t>(x)) * 4u + static_cast<size_t>(c)] = colOut[static_cast<size_t>(y)];
				}
			}
			return out;
		}

		// Independent CPU separable 2x upscale using KernelInverse::UpscaleLine.
		std::vector<float> CpuSeparableUpscale2x(const KernelInverse::Candidate& cand,
			const std::vector<float>& src1Comp, int w, int h)
		{
			const int w2 = 2 * w;
			const int h2 = 2 * h;
			std::vector<float> horiz(static_cast<size_t>(w2) * static_cast<size_t>(h), 0.0f);
			std::vector<float> rowOut(static_cast<size_t>(w2));
			for (int y = 0; y < h; ++y)
			{
				KernelInverse::UpscaleLine(cand, &src1Comp[static_cast<size_t>(y) * static_cast<size_t>(w)], w, rowOut.data());
				std::copy(rowOut.begin(), rowOut.end(), &horiz[static_cast<size_t>(y) * static_cast<size_t>(w2)]);
			}
			std::vector<float> out(static_cast<size_t>(w2) * static_cast<size_t>(h2), 0.0f);
			std::vector<float> colIn(static_cast<size_t>(h));
			std::vector<float> colOut(static_cast<size_t>(h2));
			for (int x = 0; x < w2; ++x)
			{
				for (int y = 0; y < h; ++y)
					colIn[static_cast<size_t>(y)] = horiz[static_cast<size_t>(y) * static_cast<size_t>(w2) + static_cast<size_t>(x)];
				KernelInverse::UpscaleLine(cand, colIn.data(), h, colOut.data());
				for (int y = 0; y < h2; ++y)
					out[static_cast<size_t>(y) * static_cast<size_t>(w2) + static_cast<size_t>(x)] = colOut[static_cast<size_t>(y)];
			}
			return out;
		}

		// Helper to format a deterministic 16-entry GLSL mat4(...) literal with modest non-zero weights.
		std::string MakeMat4Literal(int seed, std::array<float, 16>* outWeights = nullptr)
		{
			std::ostringstream ss;
			ss << "mat4(";
			for (int i = 0; i < 16; ++i)
			{
				const int s = ((seed * 31 + i * 17) % 11) - 5;
				const float v = (s == 0 ? 0.025f : static_cast<float>(s) * 0.0125f);
				if (outWeights)
					(*outWeights)[static_cast<size_t>(i)] = v;
				char buf[32];
				std::snprintf(buf, sizeof(buf), "%.5f", static_cast<double>(v));
				if (i > 0)
					ss << ",";
				ss << buf;
			}
			ss << ")";
			return ss.str();
		}

		// Builds a synthetic ConvLayer directly for CPU GLSL structure checks (REP-08).
		VpNets::ConvLayer MakeSyntheticConvLayer(const std::string& gateName, int gateTile)
		{
			VpNets::ConvLayer L;
			L.hook = "LUMA";
			L.inputs = { "F0", "F1" };
			L.outputs = { "L1_0", "L1_1" };
			L.relu = true;
			L.skip = false;
			L.gate = gateName;
			L.gateTile = gateTile;
			L.bias = { std::array<float, 4>{ 0.125f, 0.250f, 0.1875f, 0.3125f },
				std::array<float, 4>{ 0.200f, 0.150f, 0.2750f, 0.1000f } };
			L.biasText = { "vec4(0.125,0.250,0.1875,0.3125)", "vec4(0.200,0.150,0.2750,0.1000)" };
			const size_t total = L.outputs.size() * L.inputs.size() * 9u;
			L.matText.resize(total);
			L.mat.resize(total);
			for (size_t o = 0; o < L.outputs.size(); ++o)
			{
				for (size_t g = 0; g < L.inputs.size(); ++g)
				{
					for (int k = 0; k < 9; ++k)
					{
						const size_t idx = L.Index(o, g, k);
						L.matText[idx] = MakeMat4Literal(static_cast<int>(o * 37u + g * 13u + static_cast<size_t>(k) + 1u), &L.mat[idx]);
					}
				}
			}
			return L;
		}

		// Builds a self-contained synthetic gated NetPackage parsed via ParseShaderText (matches NetFusion.cpp ParseConvPass
		// regexes exactly) with 1 fusable gated ConvLayer (F0 -> L1_0, L1_1, gate="G", gateTile=8) and a final output pass.
		VpNets::NetPackage MakeSyntheticGatedNetPackage()
		{
			std::ostringstream ss;
			ss << "// VP-NN T_gated: synthetic gated conv package for REP-08\n"
			   << "//   texture_formats: all net intermediates rgba32f (test)\n"
			   << "\n"
			   << "//!DESC Gated features\n"
			   << "//!HOOK LUMA\n"
			   << "//!BIND HOOKED\n"
			   << "//!SAVE F0\n"
			   << "//!COMPONENTS 4\n"
			   << "\n"
			   << "vec4 hook() {\n"
			   << "    ivec2 P = ivec2(gl_FragCoord.xy);\n"
			   << "    float c = texelFetch(HOOKED_raw, P, 0).x * HOOKED_mul;\n"
			   << "    return vec4(c, 0.4 + 0.5 * c, 0.8 - 0.4 * c, 0.25 + 0.5 * c * c);\n"
			   << "}\n\n";

			const char* saveNames[2] = { "L1_0", "L1_1" };
			const char* biases[2] = { "vec4(0.35, 0.40, 0.30, 0.45)", "vec4(0.32, 0.38, 0.42, 0.28)" };
			for (int o = 0; o < 2; ++o)
			{
				ss << "//!DESC Gated conv out " << o << "\n"
				   << "//!HOOK LUMA\n"
				   << "//!BIND F0\n"
				   << "//!BIND G\n"
				   << "//!COMPUTE 16 16\n"
				   << "//!SAVE " << saveNames[o] << "\n"
				   << "//!COMPONENTS 4\n"
				   << "\n"
				   << "ivec2 mi(ivec2 p, ivec2 s) { p = abs(p); return (s - 1) - abs((s - 1) - p); }\n"
				   << "void hook() {\n"
				   << "    ivec2 P = ivec2(gl_GlobalInvocationID.xy);\n"
				   << "    if (any(greaterThanEqual(P, imageSize(out_image)))) return;\n"
				   << "    if (texelFetch(G_raw, P / 8, 0).x * G_mul <= 0.0) { imageStore(out_image, P, vec4(0.0)); return; }\n"
				   << "    vec4 r = " << biases[o] << ";\n";
				int k = 0;
				for (int dy = -1; dy <= 1; ++dy)
				{
					for (int dx = -1; dx <= 1; ++dx, ++k)
					{
						ss << "    r += " << MakeMat4Literal(o * 53 + k * 7 + 3)
						   << " * (texelFetch(F0_raw, mi(P + ivec2(" << dx << ", " << dy
						   << "), ivec2(F0_size)), 0) * F0_mul);\n";
					}
				}
				ss << "    imageStore(out_image, P, max(r, vec4(0.0)));\n"
				   << "}\n\n";
			}

			ss << "//!DESC Gated output\n"
			   << "//!HOOK LUMA\n"
			   << "//!BIND L1_0\n"
			   << "//!BIND L1_1\n"
			   << "//!COMPONENTS 4\n"
			   << "\n"
			   << "vec4 hook() {\n"
			   << "    ivec2 P = ivec2(gl_FragCoord.xy);\n"
			   << "    vec4 a = texelFetch(L1_0_raw, P, 0) * L1_0_mul;\n"
			   << "    vec4 b = texelFetch(L1_1_raw, P, 0) * L1_1_mul;\n"
			   << "    return a + 0.5 * b;\n"
			   << "}\n";

			const VpNets::ParseResult pr = VpNets::ParseShaderText(ss.str(), "T_gated");
			Assert::IsTrue(pr.ok, Wide("ParseShaderText(T_gated) failed: " + pr.error).c_str());
			VpNets::NetPackage pkg = pr.package;
			pkg.fingerprint.intermediate = VpNets::TexFormat::Rgba32f;
			pkg.fingerprint.fp16Allowed = true;
			return pkg;
		}

		// Builds a non-fused synthetic NetPackage reading HOOKED_mul (via both HOOKED_texOff and explicit HOOKED_mul)
		// to test PlNetRunner's REP-09 mul-keyed header cache across changing NetTexture::mul values.
		VpNets::NetPackage MakeSyntheticMulCacheNetPackage()
		{
			const std::string text =
				"// VP-NN T_mul: synthetic mul-cache package for REP-09\n"
				"//   texture_formats: all net intermediates rgba32f (test)\n"
				"//!PARAM vpnn_gain\n"
				"//!TYPE float\n"
				"//!MINIMUM 0.0\n"
				"//!MAXIMUM 2.0\n"
				"0.5\n"
				"\n"
				"//!DESC Mul features\n"
				"//!HOOK LUMA\n"
				"//!BIND HOOKED\n"
				"//!SAVE MF0\n"
				"//!COMPONENTS 4\n"
				"\n"
				"vec4 hook() {\n"
				"    float c = HOOKED_texOff(vec2(0.0)).x;\n"
				"    return vec4(c, c * c, 0.25 * c, 1.0);\n"
				"}\n"
				"\n"
				"//!DESC Mul output\n"
				"//!HOOK LUMA\n"
				"//!BIND HOOKED\n"
				"//!BIND MF0\n"
				"//!COMPONENTS 1\n"
				"\n"
				"vec4 hook() {\n"
				"    ivec2 P = ivec2(gl_FragCoord.xy);\n"
				"    float raw = texelFetch(HOOKED_raw, P, 0).x * HOOKED_mul;\n"
				"    vec4 f = texelFetch(MF0_raw, P, 0) * MF0_mul;\n"
				"    float v = raw + vpnn_gain * (0.5 * f.x + 0.25 * f.y);\n"
				"    return vec4(v, 0.0, 0.0, 1.0);\n"
				"}\n";
			const VpNets::ParseResult pr = VpNets::ParseShaderText(text, "T_mul");
			Assert::IsTrue(pr.ok, Wide("ParseShaderText(T_mul) failed: " + pr.error).c_str());
			VpNets::NetPackage pkg = pr.package;
			pkg.fingerprint.intermediate = VpNets::TexFormat::Rgba32f;
			return pkg;
		}
	} // anonymous namespace

	// =========================================================================
	// Pure CPU Contract Tests (no GPU patterns, no GPU class/method names)
	// =========================================================================
	TEST_CLASS(WaveP3VramKernelContractTests)
	{
	public:
		// REP-04: CrossfadeMix::Mixer initial state, empty-texture idle ticks, and FeatureTextureIdle hysteresis contract.
		TEST_METHOD(CrossfadeMixerIdleStateInitialAndEmptyTick)
		{
			CrossfadeMix::Mixer mixer;
			Assert::IsFalse(mixer.HasTextures(), L"fresh Mixer must hold no textures");
			Assert::IsFalse(mixer.Captured(), L"fresh Mixer must have Captured() == false");
			Assert::AreEqual(static_cast<uint64_t>(0), mixer.IdleReleases(), L"initial IdleReleases must be 0");
			Assert::AreEqual(static_cast<uint64_t>(0), mixer.IdleThrashBackoffs(), L"initial IdleThrashBackoffs must be 0");
			Assert::AreEqual(0ull, mixer.Mixed(), L"initial Mixed() must be 0");
			Assert::AreEqual(0ull, mixer.Failures(), L"initial Failures() must be 0");

			FeatureTextureIdle::Settings cfg;
			cfg.idleSeconds = 10.0;
			cfg.maxIdleSeconds = 40.0;
			cfg.thrashWindowSeconds = 30.0;
			mixer.ConfigureIdle(cfg);
			Assert::AreEqual(10.0, mixer.IdleSeconds(), 1e-12, L"configured IdleSeconds must be 10.0");

			// Ticking idle with no textures held must never release, even after long idle or under memory pressure.
			for (double t : { 0.0, 5.0, 10.0, 25.0, 100.0 })
			{
				Assert::IsFalse(mixer.TickIdle(nullptr, false, t, false), L"TickIdle must return false when no textures held");
				Assert::IsFalse(mixer.TickIdle(nullptr, false, t, true), L"TickIdle(memoryPressure) must return false when no textures held");
			}
			Assert::IsFalse(mixer.HasTextures(), L"HasTextures must stay false");
			Assert::AreEqual(static_cast<uint64_t>(0), mixer.IdleReleases(), L"IdleReleases must stay 0");
			Assert::AreEqual(static_cast<uint64_t>(0), mixer.IdleThrashBackoffs(), L"IdleThrashBackoffs must stay 0");

			// Pure-CPU hysteresis & memory-pressure negative control on FeatureTextureIdle::Releaser.
			FeatureTextureIdle::Releaser rel(cfg);
			Assert::IsFalse(rel.Note(true, true, 10.0, false), L"active frame must not release");
			Assert::IsFalse(rel.Note(false, true, 19.5, false), L"below idleSeconds (9.5 < 10.0) must not release");
			Assert::IsTrue(rel.Note(false, true, 20.5, false), L"at/above idleSeconds (10.5 >= 10.0) must release");
			Assert::AreEqual(static_cast<uint64_t>(1), rel.Releases(), L"Releases must increment to 1");

			// Re-activation within thrashWindowSeconds (25.0 - 20.5 = 4.5s < 30s) doubles idleSeconds -> 20.0.
			Assert::IsFalse(rel.Note(true, false, 25.0, false), L"reactivation must not release");
			Assert::AreEqual(static_cast<uint64_t>(1), rel.ThrashBackoffs(), L"thrash backoff must increment to 1");
			Assert::AreEqual(20.0, rel.IdleSeconds(), 1e-12, L"idleSeconds must double to 20.0 after thrash");

			// At elapsed = 12.0s (between base 10.0s and backed-off 20.0s): normal idle holds, memoryPressure releases!
			Assert::IsFalse(rel.Note(false, true, 37.0, false), L"backed-off idle (12s < 20s) must keep textures");
			Assert::IsTrue(rel.Note(false, true, 37.0, true), L"negative control: memoryPressure=true must override backoff to base 10s");
			Assert::AreEqual(static_cast<uint64_t>(2), rel.Releases(), L"Releases must increment to 2 under memoryPressure");

			// Repeated thrashing caps strictly at maxIdleSeconds (40.0).
			Assert::IsFalse(rel.Note(true, false, 40.0, false));
			Assert::AreEqual(40.0, rel.IdleSeconds(), 1e-12, L"second backoff doubles to 40.0");
			Assert::IsTrue(rel.Note(false, true, 85.0, false));
			Assert::IsFalse(rel.Note(true, false, 90.0, false));
			Assert::AreEqual(40.0, rel.IdleSeconds(), 1e-12, L"backoff must cap strictly at maxIdleSeconds (40.0)");
		}

		// REP-08: NetFusion::FusedLayerGlsl workgroup-uniform gate structure, NaN-open check, barrier ordering,
		// zero-fill early-out, 32 KB shmem bound, and ungated negative control.
		TEST_METHOD(NetFusionWorkgroupUniformGateGlslStructure)
		{
			const VpNets::ConvLayer gated = MakeSyntheticConvLayer("G", 16);
			const VpNets::ConvLayer ungated = MakeSyntheticConvLayer("", 0);

			const VpNets::FusedKind kinds[2] = { VpNets::FusedKind::Direct, VpNets::FusedKind::Winograd };
			for (VpNets::FusedKind kind : kinds)
			{
				for (int fp16Idx = 0; fp16Idx < 2; ++fp16Idx)
				{
					const bool fp16 = (fp16Idx != 0);
					const std::string tag = std::string(kind == VpNets::FusedKind::Direct ? "Direct" : "Winograd")
						+ (fp16 ? "+fp16" : "+fp32");

					const VpNets::FusedShader fs = VpNets::FusedLayerGlsl(gated, kind, fp16);
					Assert::IsFalse(fs.glsl.empty(), Wide(tag + ": empty GLSL").c_str());
					Assert::IsTrue(fs.groupX > 0 && fs.groupY > 0 && fs.tileX > 0 && fs.tileY > 0,
						Wide(tag + ": invalid workgroup/tile dimensions").c_str());
					Assert::IsTrue(fs.sharedBytes <= 32768u,
						Wide(tag + ": sharedBytes exceeds 32 KB D3D11 CS 5.0 limit: " + std::to_string(fs.sharedBytes)).c_str());

					const size_t posDecl = fs.glsl.find("shared uint nf_wg_open");
					Assert::IsTrue(posDecl != std::string::npos,
						Wide(tag + ": missing 'shared uint nf_wg_open' declaration").c_str());

					const size_t posHook = fs.glsl.find("void hook()");
					Assert::IsTrue(posHook != std::string::npos && posDecl < posHook,
						Wide(tag + ": nf_wg_open must be declared at shader scope before void hook()").c_str());

					const size_t posEarlyIf = fs.glsl.find("if (nf_wg_open == 0u)", posHook);
					Assert::IsTrue(posEarlyIf != std::string::npos,
						Wide(tag + ": missing workgroup-uniform 'if (nf_wg_open == 0u)' early-out").c_str());

					// Verify IEEE-754 NaN-open gate helper nf_gate_open(...) is defined and used BEFORE early-out.
					const size_t posHelper = fs.glsl.find("bool nf_gate_open(float v)");
					Assert::IsTrue(posHelper != std::string::npos && posHelper < posHook,
						Wide(tag + ": missing IEEE-754 NaN-open helper nf_gate_open before hook()").c_str());
					const size_t posNegFetch = fs.glsl.find("nf_gate_open(texelFetch(NFG_raw", posHook);
					Assert::IsTrue(posNegFetch != std::string::npos && posNegFetch < posEarlyIf,
						Wide(tag + ": gate probe must call nf_gate_open(texelFetch(NFG_raw, ...).x) before early-out").c_str());

					// Verify workgroup-uniform barrier() appears AFTER gate probe and STRICTLY BEFORE 'if (nf_wg_open == 0u)'.
					const size_t posGateBarrier = fs.glsl.find("barrier();", posNegFetch);
					Assert::IsTrue(posGateBarrier != std::string::npos && posGateBarrier < posEarlyIf,
						Wide(tag + ": workgroup-uniform barrier() must precede 'if (nf_wg_open == 0u)'").c_str());

					// Verify early-out block explicitly zeroes ALL output textures (NFO0 and NFO1) before returning.
					const size_t posEarlyRet = fs.glsl.find("return;", posEarlyIf);
					Assert::IsTrue(posEarlyRet != std::string::npos,
						Wide(tag + ": early-out block missing return;").c_str());
					const std::string earlyBlock = fs.glsl.substr(posEarlyIf, posEarlyRet - posEarlyIf);
					Assert::IsTrue(earlyBlock.find("imageStore(NFO0") != std::string::npos
						&& earlyBlock.find("imageStore(NFO1") != std::string::npos
						&& earlyBlock.find("vec4(0.0)") != std::string::npos,
						Wide(tag + ": early-out block must write vec4(0.0) to both NFO0 and NFO1").c_str());

					// Verify early-out precedes the shared tile load nf_st(...) so closed WGs skip global tile loads & conv ALU.
					const size_t posTileLoad = fs.glsl.find("nf_st(", posHook);
					Assert::IsTrue(posTileLoad != std::string::npos && posEarlyRet < posTileLoad,
						Wide(tag + ": early-out must execute BEFORE shared tile load nf_st(...)").c_str());

					// Same-input negative control (Rule 3): ungated layer emits NO nf_wg_open / NFG_raw code.
					const VpNets::FusedShader fsUngated = VpNets::FusedLayerGlsl(ungated, kind, fp16);
					Assert::IsFalse(fsUngated.glsl.empty(), Wide(tag + " ungated: empty GLSL").c_str());
					Assert::IsTrue(fsUngated.sharedBytes <= 32768u,
						Wide(tag + " ungated: sharedBytes exceeds 32 KB").c_str());
					Assert::IsTrue(fsUngated.glsl.find("nf_wg_open") == std::string::npos,
						Wide(tag + " negative control: ungated shader must not emit nf_wg_open").c_str());
					Assert::IsTrue(fsUngated.glsl.find("NFG_raw") == std::string::npos,
						Wide(tag + " negative control: ungated shader must not reference NFG_raw").c_str());
				}
			}
		}

		// REP-02: All 13 TdV2::Gpu::Shaders and all 7 TdV2::Gpu::ChromaShaders builders & Cached* accessors
		// must be non-empty, byte-identical across repeated calls, pointer-stable in Cached*(), valid GLSL, and pairwise distinct.
		TEST_METHOD(TdV2ShaderStringCachesAreStableAndValid)
		{
			struct ShaderPair
			{
				const char* name;
				std::string (*buildFn)();
				const std::string& (*cachedFn)();
				const char* expectedToken;
			};

			const ShaderPair kBuilders[] = {
				// 13 Luma TdV2::Gpu::Shaders builders
				{ "Shaders::BandTapsHeader",          &TdV2::Gpu::Shaders::BuildBandTapsHeader,          &TdV2::Gpu::Shaders::CachedBandTapsHeader,          "float" },
				{ "Shaders::HalfBandTapsHeader",      &TdV2::Gpu::Shaders::BuildHalfBandTapsHeader,      &TdV2::Gpu::Shaders::CachedHalfBandTapsHeader,      "float" },
				{ "Shaders::FineTapHeader",           &TdV2::Gpu::Shaders::BuildFineTapHeader,           &TdV2::Gpu::Shaders::CachedFineTapHeader,           "float" },
				{ "Shaders::HalfDiffTapHeader",       &TdV2::Gpu::Shaders::BuildHalfDiffTapHeader,       &TdV2::Gpu::Shaders::CachedHalfDiffTapHeader,       "float" },
				{ "Shaders::FullDiffTapHeader",       &TdV2::Gpu::Shaders::BuildFullDiffTapHeader,       &TdV2::Gpu::Shaders::CachedFullDiffTapHeader,       "float" },
				{ "Shaders::DctBasisHeader",          &TdV2::Gpu::Shaders::BuildDctBasisHeader,          &TdV2::Gpu::Shaders::CachedDctBasisHeader,          "float" },
				{ "Shaders::Pass2CellStatsBody",      &TdV2::Gpu::Shaders::BuildPass2CellStatsBody,      &TdV2::Gpu::Shaders::CachedPass2CellStatsBody,      "barrier" },
				{ "Shaders::Pass2SolverHeader",       &TdV2::Gpu::Shaders::BuildPass2SolverHeader,       &TdV2::Gpu::Shaders::CachedPass2SolverHeader,       "float" },
				{ "Shaders::Pass2EbPriorPrepBody",    &TdV2::Gpu::Shaders::BuildPass2EbPriorPrepBody,    &TdV2::Gpu::Shaders::CachedPass2EbPriorPrepBody,    "imageStore" },
				{ "Shaders::Pass2MergeAndSolveBody",  &TdV2::Gpu::Shaders::BuildPass2MergeAndSolveBody,  &TdV2::Gpu::Shaders::CachedPass2MergeAndSolveBody,  "imageStore" },
				{ "Shaders::Pass3BlendAndBoundBody",  &TdV2::Gpu::Shaders::BuildPass3BlendAndBoundBody,  &TdV2::Gpu::Shaders::CachedPass3BlendAndBoundBody,  "td_store_delta" },
				{ "Shaders::Pass4FusedApplyGuardBody",&TdV2::Gpu::Shaders::BuildPass4FusedApplyGuardBody,&TdV2::Gpu::Shaders::CachedPass4FusedApplyGuardBody,"imageStore" },
				{ "Shaders::PassAnchorAuditFusedBody",&TdV2::Gpu::Shaders::BuildPassAnchorAuditFusedBody,&TdV2::Gpu::Shaders::CachedPassAnchorAuditFusedBody,"imageStore" },
				// 7 Chroma TdV2::Gpu::ChromaShaders builders
				{ "ChromaShaders::ChromaBandTapsHeader",    &TdV2::Gpu::ChromaShaders::BuildChromaBandTapsHeader,    &TdV2::Gpu::ChromaShaders::CachedChromaBandTapsHeader,    "float" },
				{ "ChromaShaders::ChromaHalfBaseTapHeader", &TdV2::Gpu::ChromaShaders::BuildChromaHalfBaseTapHeader, &TdV2::Gpu::ChromaShaders::CachedChromaHalfBaseTapHeader, "float" },
				{ "ChromaShaders::PassChromaCellStatsBody", &TdV2::Gpu::ChromaShaders::BuildPassChromaCellStatsBody, &TdV2::Gpu::ChromaShaders::CachedPassChromaCellStatsBody, "barrier" },
				{ "ChromaShaders::PassChromaEbPriorPrepBody",&TdV2::Gpu::ChromaShaders::BuildPassChromaEbPriorPrepBody,&TdV2::Gpu::ChromaShaders::CachedPassChromaEbPriorPrepBody,"imageStore" },
				{ "ChromaShaders::PassChromaMergeSolveBody",&TdV2::Gpu::ChromaShaders::BuildPassChromaMergeSolveBody,&TdV2::Gpu::ChromaShaders::CachedPassChromaMergeSolveBody,"imageStore" },
				{ "ChromaShaders::PassChromaBlendBoundBody",&TdV2::Gpu::ChromaShaders::BuildPassChromaBlendBoundBody,&TdV2::Gpu::ChromaShaders::CachedPassChromaBlendBoundBody,"imageStore" },
				{ "ChromaShaders::PassChromaGuardBody",     &TdV2::Gpu::ChromaShaders::BuildPassChromaGuardBody,     &TdV2::Gpu::ChromaShaders::CachedPassChromaGuardBody,     "imageStore" },
			};

			std::set<std::string> uniqueTexts;
			std::set<const std::string*> uniqueAddrs;
			for (const ShaderPair& sp : kBuilders)
			{
				const std::string b1 = sp.buildFn();
				const std::string b2 = sp.buildFn();
				const std::string& c1 = sp.cachedFn();
				const std::string& c2 = sp.cachedFn();

				const std::string label(sp.name);
				Assert::IsTrue(b1.size() >= 32u, Wide(label + ": Build* returned empty/too-short GLSL").c_str());
				Assert::IsTrue(b1 == b2, Wide(label + ": repeated Build* calls diverged").c_str());
				Assert::IsTrue(&c1 == &c2, Wide(label + ": Cached* must return stable static std::string address").c_str());
				Assert::IsTrue(c1 == b1, Wide(label + ": Cached* content must be byte-identical to Build*").c_str());
				Assert::IsTrue(c1.find(sp.expectedToken) != std::string::npos,
					Wide(label + ": missing expected GLSL token '" + sp.expectedToken + "'").c_str());
				Assert::IsTrue(c1.find(';') != std::string::npos || c1.find("#define") != std::string::npos,
					Wide(label + ": missing valid GLSL statements/directives").c_str());

				// Negative control (Rule 3): verify no two distinct builders accidentally alias the same static string/text.
				Assert::IsTrue(uniqueAddrs.insert(&c1).second,
					Wide(label + " negative control: Cached* aliased another shader's static address").c_str());
				Assert::IsTrue(uniqueTexts.insert(c1).second,
					Wide(label + " negative control: shader text duplicated another pass").c_str());
			}
			Assert::AreEqual(static_cast<size_t>(20), uniqueTexts.size(), L"all 20 TdV2 shader builders must be verified and distinct");
		}
	};

	// =========================================================================
	// GPU WARP Parity & Negative-Control Tests ([Category("GpuWarp")])
	// =========================================================================
	TEST_CLASS(WaveP3GpuVramKernelTests)
	{
	public:
		// REP-04: Real GPU WARP CrossfadeMix::Mixer VRAM reclaim, mid-mix capturedValid safety guard (#822),
		// thrash backoff doubling, memoryPressure override, and bit-identical pixel parity after re-allocation.
		BEGIN_TEST_METHOD_ATTRIBUTE(CrossfadeMixerIdleReclaimMidMixGuardBackoffAndParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CrossfadeMixerIdleReclaimMidMixGuardBackoffAndParity)
		{
			WarpVramDevice dev;
			Assert::IsTrue(dev.Create(true), L"create WARP D3D11 device + renderer");
			pl_gpu gpu = dev.gpu;
			pl_renderer renderer = dev.renderer;

			// Distinct from vs to ramps (including BTB/WTW codes) so weight=0.5 mix differs visibly from 'to' alone.
			const std::vector<int> toCodes   = { 4,  64, 240, 520, 820, 1019 };
			const std::vector<int> fromCodes = { 48, 180, 420, 700, 620,  900 };
			const int colW = 32;
			const int numCols = static_cast<int>(toCodes.size());
			const ExtendedRangeGpuProbe::Planes toPlanes = ExtendedRangeGpuProbe::Greys(toCodes, colW, 16);
			const ExtendedRangeGpuProbe::Planes fromPlanes = ExtendedRangeGpuProbe::Greys(fromCodes, colW / 2, 8);

			auto uploadLuma = [&](const ExtendedRangeGpuProbe::Planes& p) {
				pl_tex_params tp{};
				tp.w = p.width; tp.h = p.height;
				tp.format = pl_find_named_fmt(gpu, "r16");
				tp.sampleable = true;
				tp.initial_data = p.luma.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"crossfade luma plane create failed");
				return t;
			};
			auto uploadChroma = [&](const ExtendedRangeGpuProbe::Planes& p) {
				pl_tex_params tp{};
				tp.w = p.width / 2; tp.h = p.height / 2;
				tp.format = pl_find_named_fmt(gpu, "rg16");
				tp.sampleable = true;
				tp.initial_data = p.chroma.data();
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"crossfade chroma plane create failed");
				return t;
			};

			TexGuard toLuma(gpu, uploadLuma(toPlanes));
			TexGuard toChroma(gpu, uploadChroma(toPlanes));
			TexGuard fromLuma(gpu, uploadLuma(fromPlanes));
			TexGuard fromChroma(gpu, uploadChroma(fromPlanes));

			pl_tex_params outTp{};
			outTp.w = toPlanes.width;
			outTp.h = toPlanes.height;
			outTp.format = pl_find_named_fmt(gpu, "rgb10a2");
			outTp.renderable = true;
			outTp.host_readable = true;
			outTp.blit_dst = (outTp.format && (outTp.format->caps & PL_FMT_CAP_BLITTABLE));
			Assert::IsNotNull(outTp.format, L"rgb10_a2 format unavailable");
			TexGuard outTex(gpu, pl_tex_create(gpu, &outTp));
			Assert::IsNotNull(outTex.tex, L"crossfade target texture create failed");

			auto buildSourceFrame = [](pl_tex luma, pl_tex chroma, int w, int h) {
				pl_frame f{};
				f.num_planes = 2;
				f.planes[0].texture = luma;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = chroma;
				f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				f.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };
				pl_frame_set_chroma_location(&f, PL_CHROMA_LEFT);
				return f;
			};

			pl_frame toFrame = buildSourceFrame(toLuma.tex, toChroma.tex, toPlanes.width, toPlanes.height);
			pl_frame fromFrame = buildSourceFrame(fromLuma.tex, fromChroma.tex, fromPlanes.width, fromPlanes.height);

			pl_frame outFrame{};
			outFrame.num_planes = 1;
			outFrame.planes[0].texture = outTex.tex;
			outFrame.planes[0].components = 3;
			outFrame.planes[0].component_mapping[0] = PL_CHANNEL_R;
			outFrame.planes[0].component_mapping[1] = PL_CHANNEL_G;
			outFrame.planes[0].component_mapping[2] = PL_CHANNEL_B;
			outFrame.repr.sys = PL_COLOR_SYSTEM_RGB;
			outFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			outFrame.repr.bits.sample_depth = 10;
			outFrame.repr.bits.color_depth = 10;
			outFrame.color = pl_color_space_bt709;
			outFrame.color.transfer = PL_COLOR_TRC_GAMMA24;

			pl_render_params baseParams = pl_render_default_params;
			baseParams.dither_params = nullptr;
			baseParams.error_diffusion = nullptr;
#if defined(PL_RENDER_PARAMS_OUTPUT_FBO_FLOAT32)
			baseParams.output_fbo_float32 = true;
#endif
			ExtendedRange::Hooks erHooks;
			std::vector<const pl_hook*> baseHookList;
			const ExtendedRange::Decision decision = ExtendedRange::Decide(true, ExtendedRange::Settings{},
				toFrame.color, outFrame.color, nullptr, PL_LUT_UNKNOWN);
			pl_color_space preparedColor = toFrame.color;
			ExtendedRange::Prepare(decision, erHooks, preparedColor, outFrame.color, baseHookList, false);
			toFrame.color = fromFrame.color = preparedColor;
			const pl_hook* lateRestore = (decision.Active() && decision.LateRestore()) ? erHooks.LateRestore() : nullptr;

			OutputEncodingRepair::Hook repairHook;
			repairHook.SetTarget(outFrame.repr);
			if (OutputEncodingRepair::Needed(baseHookList, nullptr, PL_LUT_UNKNOWN))
				baseHookList.insert(baseHookList.begin(), repairHook.Get());
			baseParams.hooks = baseHookList.empty() ? nullptr : baseHookList.data();
			baseParams.num_hooks = static_cast<int>(baseHookList.size());

			auto downloadTarget = [&]() {
				pl_gpu_finish(gpu);
				std::vector<uint32_t> pixels(static_cast<size_t>(outTp.w) * static_cast<size_t>(outTp.h), 0u);
				pl_tex_transfer_params dl{};
				dl.tex = outTex.tex;
				dl.ptr = pixels.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"target download failed");
				return pixels;
			};

			auto sampleColGreen10 = [&](const std::vector<uint32_t>& px, int col) {
				const size_t idx = static_cast<size_t>(outTp.h / 2) * static_cast<size_t>(outTp.w)
					+ static_cast<size_t>(col * colW + colW / 2);
				return static_cast<int>((px[idx] >> 10) & 1023u);
			};

			const float clearBlack[3] = { 0.0f, 0.0f, 0.0f };

			// Baseline: render 'to' alone (same-input negative control proving crossfade actually blends 'from').
			pl_frame_clear(gpu, &outFrame, clearBlack);
			Assert::IsTrue(pl_render_image(renderer, &toFrame, &outFrame, &baseParams), L"baseline to-alone render failed");
			const std::vector<uint32_t> alonePixels = downloadTarget();

			CrossfadeMix::Mixer mixer;
			FeatureTextureIdle::Settings idleCfg;
			idleCfg.idleSeconds = 10.0;
			idleCfg.maxIdleSeconds = 40.0;
			idleCfg.thrashWindowSeconds = 30.0;
			mixer.ConfigureIdle(idleCfg);

			auto completeMixStep = [&](double weight) {
				std::vector<const pl_hook*> withMix = mixer.WithMix(baseParams.hooks, baseParams.num_hooks, lateRestore, weight);
				if (std::find(withMix.begin(), withMix.end(), repairHook.Get()) == withMix.end()
					&& OutputEncodingRepair::Needed(withMix, nullptr, PL_LUT_UNKNOWN))
				{
					withMix.insert(withMix.begin(), repairHook.Get());
				}
				pl_render_params p2 = baseParams;
				p2.hooks = withMix.data();
				p2.num_hooks = static_cast<int>(withMix.size());
				pl_frame_clear(gpu, &outFrame, clearBlack);
				Assert::IsTrue(pl_render_image(renderer, &toFrame, &outFrame, &p2), L"crossfade to+mix render failed");
				return downloadTarget();
			};

			// Step 1: First full crossfade render -> allocates scratch/captured/mixedTex -> HasTextures() == true.
			Assert::IsTrue(mixer.RenderFrom(renderer, gpu, fromFrame, outFrame, baseParams, lateRestore), L"RenderFrom #1 failed");
			Assert::IsTrue(mixer.Captured(), L"Captured() must be true after RenderFrom");
			Assert::IsTrue(mixer.HasTextures(), L"HasTextures() must be true after RenderFrom");
			const std::vector<uint32_t> mix1Pixels = completeMixStep(0.5);
			Assert::IsTrue(mixer.HasTextures(), L"HasTextures() must remain true after RunMix");
			Assert::IsFalse(mixer.Captured(), L"Captured() must clear after RunMix consumes it");
			Assert::AreEqual(1ull, mixer.Mixed(), L"Mixed() must be 1");

			int maxMixVsAlone = 0;
			for (int c = 0; c < numCols; ++c)
				maxMixVsAlone = (std::max)(maxMixVsAlone, std::abs(sampleColGreen10(mix1Pixels, c) - sampleColGreen10(alonePixels, c)));
			Assert::IsTrue(maxMixVsAlone >= 25,
				Wide("negative control: crossfade mix must differ from unmixed 'to' by >= 25 codes (got " + std::to_string(maxMixVsAlone) + ")").c_str());

			// Step 2: Mid-mix safety negative control (#822) — RenderFrom sets capturedValid=true; TickIdle MUST NOT release
			// BEFORE RunMix, even after +100s idle or memoryPressure=true!
			Assert::IsFalse(mixer.TickIdle(gpu, true, 100.0, false), L"active tick at t=100 must not release");
			Assert::IsTrue(mixer.RenderFrom(renderer, gpu, fromFrame, outFrame, baseParams, lateRestore), L"RenderFrom #2 failed");
			Assert::IsTrue(mixer.Captured(), L"Captured() must be true before mid-mix TickIdle probe");
			Assert::IsFalse(mixer.TickIdle(gpu, false, 200.0, false),
				L"mid-mix safety guard (#822): TickIdle must NOT release between RenderFrom and RunMix");
			Assert::IsFalse(mixer.TickIdle(gpu, false, 250.0, true),
				L"mid-mix safety guard (#822): TickIdle(memoryPressure) must NOT release between RenderFrom and RunMix");
			Assert::IsTrue(mixer.HasTextures(), L"textures must remain live while capturedValid is true");
			Assert::IsTrue(mixer.Captured(), L"captured picture must stay intact until RunMix");
			Assert::AreEqual(static_cast<uint64_t>(0), mixer.IdleReleases(), L"IdleReleases must stay 0 mid-mix");

			const std::vector<uint32_t> mix2Pixels = completeMixStep(0.5);
			Assert::IsTrue(mix2Pixels == mix1Pixels, L"mid-mix guarded render must be bit-identical to render #1");
			Assert::AreEqual(2ull, mixer.Mixed(), L"Mixed() must be 2");
			Assert::IsFalse(mixer.Captured(), L"Captured() must clear after RunMix #2");

			// Step 3: Post-mix idle release timing (t=300 active -> t=305 holds -> t=310.5 releases).
			Assert::IsFalse(mixer.TickIdle(gpu, true, 300.0, false), L"active tick at t=300 must not release");
			Assert::IsFalse(mixer.TickIdle(gpu, false, 305.0, false), L"5s idle (<10s) must keep textures");
			Assert::IsTrue(mixer.HasTextures(), L"HasTextures must stay true at t=305");
			Assert::IsTrue(mixer.TickIdle(gpu, false, 310.5, false), L"10.5s idle (>=10s) must release textures");
			Assert::IsFalse(mixer.HasTextures(), L"HasTextures must be false after idle release");
			Assert::AreEqual(static_cast<uint64_t>(1), mixer.IdleReleases(), L"IdleReleases must be 1");
			Assert::IsFalse(mixer.TickIdle(gpu, false, 312.0, false), L"idle tick after release must be idempotent false");
			Assert::AreEqual(static_cast<uint64_t>(1), mixer.IdleReleases(), L"IdleReleases must stay 1");

			// Step 4: Re-activation within thrashWindowSeconds (315.0 - 310.5 = 4.5s < 30s) -> backoff doubles to 20s,
			// and re-allocated textures produce BIT-IDENTICAL mixed pixels!
			Assert::IsFalse(mixer.TickIdle(gpu, true, 315.0, false), L"re-activation tick must not release");
			Assert::AreEqual(static_cast<uint64_t>(1), mixer.IdleThrashBackoffs(), L"IdleThrashBackoffs must be 1");
			Assert::AreEqual(20.0, mixer.IdleSeconds(), 1e-12, L"IdleSeconds must double from 10.0 to 20.0");

			Assert::IsTrue(mixer.RenderFrom(renderer, gpu, fromFrame, outFrame, baseParams, lateRestore), L"RenderFrom #3 after reclaim failed");
			const std::vector<uint32_t> mix3Pixels = completeMixStep(0.5);
			Assert::IsTrue(mixer.HasTextures(), L"HasTextures must be true after re-allocation");
			Assert::AreEqual(3ull, mixer.Mixed(), L"Mixed() must be 3");
			Assert::IsTrue(mix3Pixels == mix1Pixels, L"post-reclaim re-allocated render must be bit-identical to render #1");

			// Step 5: memoryPressure=true overrides backed-off 20s wait back to base 10s (elapsed 12s at t=327.0).
			Assert::IsFalse(mixer.TickIdle(gpu, false, 327.0, false), L"backed-off 20s wait must keep textures at elapsed=12s");
			Assert::IsTrue(mixer.HasTextures(), L"HasTextures must stay true before memoryPressure");
			Assert::IsTrue(mixer.TickIdle(gpu, false, 327.0, true), L"memoryPressure=true must release at elapsed=12s (>= base 10s)");
			Assert::IsFalse(mixer.HasTextures(), L"HasTextures must be false after memoryPressure release");
			Assert::AreEqual(static_cast<uint64_t>(2), mixer.IdleReleases(), L"IdleReleases must be 2");

			mixer.Release(gpu);
			erHooks.Release();
		}

		// REP-03: SourceRebase::Module::InversePlane shared-memory H/V tiling 0-ULP parity vs independent CPU
		// KernelInverse::InverseLine oracle across odd/non-multiple/sub-tile dims, 1-comp r16 & 4-comp rgba32f/rgba16f,
		// 2-axis / X-only / Y-only modes, plus high-frequency chirp negative control vs naive 2x2 box downscale.
		BEGIN_TEST_METHOD_ATTRIBUTE(SourceRebaseInversePlaneShmemMatchesCpuOracleOnOddDimsAndAxes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourceRebaseInversePlaneShmemMatchesCpuOracleOnOddDimsAndAxes)
		{
			WarpVramDevice dev;
			Assert::IsTrue(dev.Create(false), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int kLanczos4 = KernelInverse::Find("lanczos4");
			const int kLanczos3 = KernelInverse::Find("lanczos3");
			Assert::IsTrue(kLanczos4 >= 0 && kLanczos3 >= 0, L"lanczos4 and lanczos3 candidates must exist");
			const auto& cands = KernelInverse::Candidates();

			struct DimCase { int inW; int inH; int kernelIdx; };
			const DimCase kDims[] = {
				{ 130, 134, kLanczos4 },   // odd outW=65 (64+1), odd outH=67 (64+3), max 80 taps
				{ 194, 140, kLanczos3 },   // non-multiple outW=97, outH=70, 50 taps
				{  14,  18, kLanczos4 },   // sub-workgroup outW=7, outH=9, tests OOB load clamping
			};
			struct AxisCase { double fx; double fy; const char* tag; };
			const AxisCase kAxes[] = {
				{ 0.5, 0.5, "2axis" },
				{ 0.5, 1.0, "Xonly" },
				{ 1.0, 0.5, "Yonly" },
			};

			// Part A: Parity on 1-component r16 (UNORM) and 4-component rgba32f & rgba16f planes across all dims & axes.
			for (const DimCase& dc : kDims)
			{
				const KernelInverse::Candidate& cand = cands[static_cast<size_t>(dc.kernelIdx)];
				const size_t n = static_cast<size_t>(dc.inW) * static_cast<size_t>(dc.inH);

				// Build smooth-plus-structured multi-channel synthetic input kept well inside [0.15, 0.85]
				// so Lanczos inverse ringing never hits [0, 1] UNORM clamp.
				std::vector<float> r16Src(n, 0.0f);
				std::vector<float> rgbaSrc(n * 4u, 0.0f);
				for (int y = 0; y < dc.inH; ++y)
				{
					for (int x = 0; x < dc.inW; ++x)
					{
						const size_t i = static_cast<size_t>(y) * static_cast<size_t>(dc.inW) + static_cast<size_t>(x);
						const double fx = static_cast<double>(x) / static_cast<double>(dc.inW);
						const double fy = static_cast<double>(y) * 1.0 / static_cast<double>(dc.inH);
						const double v0 = 0.50 + 0.18 * std::sin(2.0 * kPi * (3.0 * fx + 2.0 * fy))
							+ 0.08 * std::cos(2.0 * kPi * (7.0 * fx - 5.0 * fy));
						const double v1 = 0.48 + 0.16 * std::cos(2.0 * kPi * (4.0 * fx - 3.0 * fy))
							+ 0.07 * std::sin(2.0 * kPi * (6.0 * fx + 4.0 * fy));
						const double v2 = 0.52 + 0.15 * std::sin(2.0 * kPi * (2.0 * fx - 6.0 * fy))
							+ 0.06 * std::cos(2.0 * kPi * (5.0 * fx + 7.0 * fy));
						const double v3 = 0.55 + 0.12 * std::cos(2.0 * kPi * (1.5 * fx + 3.5 * fy));
						r16Src[i] = static_cast<float>(v0);
						rgbaSrc[i * 4u + 0u] = static_cast<float>(v0);
						rgbaSrc[i * 4u + 1u] = static_cast<float>(v1);
						rgbaSrc[i * 4u + 2u] = static_cast<float>(v2);
						rgbaSrc[i * 4u + 3u] = static_cast<float>(v3);
					}
				}

				std::vector<float> r16Quant;
				TexGuard r16Tex(gpu, UploadR16Normalized(gpu, r16Src, dc.inW, dc.inH, r16Quant));
				std::vector<float> r16QuantRgba(n * 4u, 0.0f);
				for (size_t i = 0; i < n; ++i)
					r16QuantRgba[i * 4u] = r16Quant[i];

				TexGuard rgba32Tex(gpu, UploadRgbaFloat(gpu, rgbaSrc, dc.inW, dc.inH, "rgba32f"));
				TexGuard rgba16Tex(gpu, UploadRgbaFloat(gpu, rgbaSrc, dc.inW, dc.inH, "rgba16f"));
				std::vector<float> rgba16Quant(rgbaSrc.size());
				for (size_t i = 0; i < rgbaSrc.size(); ++i)
					rgba16Quant[i] = VpNets::RoundToHalf(rgbaSrc[i]);

				auto makeSinglePlaneFrame = [](pl_tex tex, int comps) {
					pl_frame f{};
					f.num_planes = 1;
					f.planes[0].texture = tex;
					f.planes[0].components = comps;
					if (comps == 1)
					{
						f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
						f.repr.sys = PL_COLOR_SYSTEM_BT_709;
					}
					else
					{
						f.planes[0].component_mapping[0] = PL_CHANNEL_R;
						f.planes[0].component_mapping[1] = PL_CHANNEL_G;
						f.planes[0].component_mapping[2] = PL_CHANNEL_B;
						f.planes[0].component_mapping[3] = PL_CHANNEL_A;
						f.repr.sys = PL_COLOR_SYSTEM_RGB;
					}
					f.repr.levels = PL_COLOR_LEVELS_FULL;
					f.color = pl_color_space_bt709;
					f.crop = { 0.0f, 0.0f, static_cast<float>(tex->params.w), static_cast<float>(tex->params.h) };
					return f;
				};

				SourceRebase::Module rebase;
				rebase.SetKernel(dc.kernelIdx);

				for (const AxisCase& ac : kAxes)
				{
					const bool doX = ac.fx < 1.0;
					const bool doY = ac.fy < 1.0;
					const int outW = doX ? dc.inW / 2 : dc.inW;
					const int outH = doY ? dc.inH / 2 : dc.inH;
					const size_t outN = static_cast<size_t>(outW) * static_cast<size_t>(outH);
					const std::string tag = cand.name + " " + std::to_string(dc.inW) + "x" + std::to_string(dc.inH) + " " + ac.tag;

					// 1. 1-component r16 UNORM
					{
						pl_frame rebased{};
						Assert::IsTrue(rebase.Apply(gpu, dev.dispatch, makeSinglePlaneFrame(r16Tex.tex, 1), ac.fx, ac.fy, rebased),
							Wide(tag + " r16 Apply failed: " + rebase.LastError()).c_str());
						Assert::IsTrue(rebase.KernelUsed(), Wide(tag + " r16 must use KernelInverse shmem path").c_str());
						Assert::AreEqual(outW, rebased.planes[0].texture->params.w, Wide(tag + " r16 outW").c_str());
						Assert::AreEqual(outH, rebased.planes[0].texture->params.h, Wide(tag + " r16 outH").c_str());

						const std::vector<float> got = DownloadTexAsRgbaFloat(gpu, dev.dispatch, rebased.planes[0].texture);
						const std::vector<float> ref = CpuSeparableKernelInverse(cand, r16QuantRgba, dc.inW, dc.inH, 1, doX, doY);
						double worst = 0.0;
						for (size_t i = 0; i < outN; ++i)
						{
							const double clampedRef = (std::min)(1.0, (std::max)(0.0, static_cast<double>(ref[i * 4u])));
							worst = (std::max)(worst, std::fabs(static_cast<double>(got[i * 4u]) - clampedRef));
						}
						Assert::IsTrue(worst <= (1.0 / 65535.0) + 1e-6,
							Wide(tag + " r16 max err must be <= 1 LSB (got " + std::to_string(worst) + ")").c_str());
					}

					// 2. 4-component rgba32f
					{
						pl_frame rebased{};
						Assert::IsTrue(rebase.Apply(gpu, dev.dispatch, makeSinglePlaneFrame(rgba32Tex.tex, 4), ac.fx, ac.fy, rebased),
							Wide(tag + " rgba32f Apply failed: " + rebase.LastError()).c_str());
						Assert::IsTrue(rebase.KernelUsed(), Wide(tag + " rgba32f must use KernelInverse shmem path").c_str());
						const std::vector<float> got = DownloadTexAsRgbaFloat(gpu, dev.dispatch, rebased.planes[0].texture);
						const std::vector<float> ref = CpuSeparableKernelInverse(cand, rgbaSrc, dc.inW, dc.inH, 4, doX, doY);
						double worst = 0.0;
						for (size_t i = 0; i < outN * 4u; ++i)
							worst = (std::max)(worst, std::fabs(static_cast<double>(got[i]) - static_cast<double>(ref[i])));
						Assert::IsTrue(worst <= 1e-4,
							Wide(tag + " rgba32f max err must be <= 1e-4 (got " + std::to_string(worst) + ")").c_str());
					}

					// 3. 4-component rgba16f (on the odd 130x134 case covering all 3 axes)
					if (dc.inW == 130)
					{
						pl_frame rebased{};
						Assert::IsTrue(rebase.Apply(gpu, dev.dispatch, makeSinglePlaneFrame(rgba16Tex.tex, 4), ac.fx, ac.fy, rebased),
							Wide(tag + " rgba16f Apply failed: " + rebase.LastError()).c_str());
						Assert::IsTrue(rebase.KernelUsed(), Wide(tag + " rgba16f must use KernelInverse shmem path").c_str());
						const std::vector<float> got = DownloadTexAsRgbaFloat(gpu, dev.dispatch, rebased.planes[0].texture);
						const std::vector<float> ref = CpuSeparableKernelInverse(cand, rgba16Quant, dc.inW, dc.inH, 4, doX, doY);
						double worst = 0.0;
						for (size_t i = 0; i < outN * 4u; ++i)
							worst = (std::max)(worst, std::fabs(static_cast<double>(got[i]) - static_cast<double>(ref[i])));
						Assert::IsTrue(worst <= 2e-3,
							Wide(tag + " rgba16f max err must be <= 2e-3 (got " + std::to_string(worst) + ")").c_str());
					}
				}
				rebase.Release(gpu);
			}

			// Part B: Same-input negative control (Rule 3) — 2:1 kernel-upscaled high-frequency 2D chirp (65x67 -> 130x134).
			// SourceRebase::Module recovers the original chirp near-exactly while naive 2x2 box downscale destroys contrast!
			{
				const int W1 = 65, H1 = 67;
				const int W2 = 2 * W1, H2 = 2 * H1;
				const KernelInverse::Candidate& lanczos4 = cands[static_cast<size_t>(kLanczos4)];
				std::vector<float> orig(static_cast<size_t>(W1) * static_cast<size_t>(H1), 0.0f);
				for (int y = 0; y < H1; ++y)
				{
					for (int x = 0; x < W1; ++x)
					{
						// Frequency sweep reaching ~0.46 cycles/pixel (inside Nyquist 0.5, heavily attenuated by 2x2 box).
						const double u = static_cast<double>(x) / static_cast<double>(W1);
						const double v = static_cast<double>(y) / static_cast<double>(H1);
						const double phX = 2.0 * kPi * (10.0 * u + 10.0 * u * u);
						const double phY = 2.0 * kPi * (10.0 * v + 10.0 * v * v);
						orig[static_cast<size_t>(y) * static_cast<size_t>(W1) + static_cast<size_t>(x)] =
							static_cast<float>(0.50 + 0.35 * std::cos(phX) * std::cos(phY));
					}
				}
				const std::vector<float> up = CpuSeparableUpscale2x(lanczos4, orig, W1, H1);
				std::vector<float> upRgba(static_cast<size_t>(W2) * static_cast<size_t>(H2) * 4u, 0.0f);
				for (size_t i = 0; i < up.size(); ++i)
					upRgba[i * 4u] = upRgba[i * 4u + 1u] = upRgba[i * 4u + 2u] = up[i];
				TexGuard upTex(gpu, UploadRgbaFloat(gpu, upRgba, W2, H2, "rgba32f"));

				pl_frame upFrame{};
				upFrame.num_planes = 1;
				upFrame.planes[0].texture = upTex.tex;
				upFrame.planes[0].components = 4;
				upFrame.planes[0].component_mapping[0] = PL_CHANNEL_R;
				upFrame.planes[0].component_mapping[1] = PL_CHANNEL_G;
				upFrame.planes[0].component_mapping[2] = PL_CHANNEL_B;
				upFrame.planes[0].component_mapping[3] = PL_CHANNEL_A;
				upFrame.repr.sys = PL_COLOR_SYSTEM_RGB;
				upFrame.repr.levels = PL_COLOR_LEVELS_FULL;
				upFrame.color = pl_color_space_bt709;
				upFrame.crop = { 0.0f, 0.0f, static_cast<float>(W2), static_cast<float>(H2) };

				SourceRebase::Module rebase;
				rebase.SetKernel(kLanczos4);
				pl_frame outFrame{};
				Assert::IsTrue(rebase.Apply(gpu, dev.dispatch, upFrame, 0.5, 0.5, outFrame),
					Wide("chirp Apply failed: " + rebase.LastError()).c_str());
				Assert::IsTrue(rebase.KernelUsed(), L"chirp must use KernelInverse");
				const std::vector<float> gotRebase = DownloadTexAsRgbaFloat(gpu, dev.dispatch, outFrame.planes[0].texture);

				double sqRebase = 0.0, sqBox = 0.0;
				int count = 0;
				for (int y = 8; y < H1 - 8; ++y)
				{
					for (int x = 8; x < W1 - 8; ++x)
					{
						const double refV = static_cast<double>(orig[static_cast<size_t>(y) * static_cast<size_t>(W1) + static_cast<size_t>(x)]);
						const double rebV = static_cast<double>(gotRebase[(static_cast<size_t>(y) * static_cast<size_t>(W1) + static_cast<size_t>(x)) * 4u]);
						const double boxV = 0.25 * (
							static_cast<double>(up[static_cast<size_t>(2 * y) * static_cast<size_t>(W2) + static_cast<size_t>(2 * x)]) +
							static_cast<double>(up[static_cast<size_t>(2 * y) * static_cast<size_t>(W2) + static_cast<size_t>(2 * x + 1)]) +
							static_cast<double>(up[static_cast<size_t>(2 * y + 1) * static_cast<size_t>(W2) + static_cast<size_t>(2 * x)]) +
							static_cast<double>(up[static_cast<size_t>(2 * y + 1) * static_cast<size_t>(W2) + static_cast<size_t>(2 * x + 1)]));
						sqRebase += (rebV - refV) * (rebV - refV);
						sqBox += (boxV - refV) * (boxV - refV);
						++count;
					}
				}
				const double rmsRebase = std::sqrt(sqRebase / static_cast<double>(count));
				const double rmsBox = std::sqrt(sqBox / static_cast<double>(count));

				// SW-SCALE S04 N3: both bars are DERIVED (the old absolute 0.01 / 0.03 were not, and the chirp had been changed
				// twice to clear the box control). The chirp is unchanged; the bars follow from the kernels' frequency responses.
				// Responses of the Lanczos-4 candidate (KernelInverse.h: phase p sits at i -/+ 0.25, weights at 4K 2i + first + t),
				// at omega radians per source pixel, from the candidate's own taps:
				//   H_p(w) = sum_t phase[p][t] e^{i w (phaseFirst + t)}        (one upscale phase)
				//   T(w)   = sum_t weights[t] e^{i w j_t} H_{p_t}(w), o_t = first + t = 2 j_t + p_t   (inverse after upscale)
				//   B(w)   = (H_0(w) + H_1(w)) / 2                              (the 2x2 box of the two phases; real: +/-0.25 mirror)
				// The chirp's local frequency is f(x) = (10 + 20 x / W) / W cycles per source pixel (phase 2 pi (10u + 10u^2)),
				// so the measured interior [8, size - 8) spans [f_lo, f_hi]; its top frequency f_hi is the one the old input was
				// tuned around. A chirp is not stationary: over the filters' reach (r + 1 source pixels for the upscale and the
				// box) the frequency moves by rate x reach, rate = 20 / W^2, so the band is widened by that on both ends.
				const auto respPhase = [&](int p, double om) {
					std::complex<double> acc(0.0, 0.0);
					for (size_t t = 0; t < lanczos4.phase[p].size(); ++t)
						acc += static_cast<double>(lanczos4.phase[p][t]) * std::polar(1.0, om * (lanczos4.phaseFirst + static_cast<int>(t)));
					return acc;
				};
				const auto respT = [&](double om) {
					std::complex<double> acc(0.0, 0.0);
					for (size_t t = 0; t < lanczos4.weights.size(); ++t)
					{
						const int o = lanczos4.first + static_cast<int>(t);
						const int j = static_cast<int>(std::floor(o / 2.0));
						acc += static_cast<double>(lanczos4.weights[t]) * std::polar(1.0, om * j) * respPhase(o - 2 * j, om);
					}
					return acc;
				};
				const auto respB = [&](double om) { return 0.5 * (respPhase(0, om) + respPhase(1, om)); };
				const int margin = 8;
				const int reach = static_cast<int>(lanczos4.phase[0].size() / 2);   // r + 1 source pixels
				const double rate = (std::max)(20.0 / (W1 * static_cast<double>(W1)), 20.0 / (H1 * static_cast<double>(H1)));
				const double fLo = (std::min)((10.0 + 20.0 * margin / W1) / W1, (10.0 + 20.0 * margin / H1) / H1) - rate * reach;
				const double fHi = (std::max)((10.0 + 20.0 * (W1 - margin - 1) / W1) / W1, (10.0 + 20.0 * (H1 - margin - 1) / H1) / H1) +
					rate * reach;
				double inBandErr = 0.0, inBandGain = 0.0, boxImag = 0.0;
				for (int k = 0; k <= 64; ++k)
				{
					const double om = 2.0 * kPi * (fLo + (fHi - fLo) * k / 64.0);
					inBandErr = (std::max)(inBandErr, std::abs(1.0 - respT(om)));
					inBandGain = (std::max)(inBandGain, std::abs(respT(om)));
					boxImag = (std::max)(boxImag, std::fabs(respB(om).imag()));
				}
				Assert::IsTrue(boxImag < 1e-6, L"N3 premise: the box of the two mirrored phases has a real (zero-phase) response");
				const double bTop = respB(2.0 * kPi * fHi).real();
				const double bLow = respB(2.0 * kPi * fLo).real();
				Logger::WriteMessage(("N3 chirp band f=[" + std::to_string(fLo) + ", " + std::to_string(fHi) + "] c/px: max|1-T|=" +
					std::to_string(inBandErr) + " B(f_hi)=" + std::to_string(bTop) + " B(f_lo)=" + std::to_string(bLow) + "\n").c_str());

				// Box bar (a LOWER bound; the box is the control that must lose contrast). With a real B, the box output of
				// 0.5 + 0.35 cos(px) cos(py) is 0.5 B(0)^2 + 0.35 B(wx) B(wy) cos(px) cos(py) (B(0) = 1: normalised phases), so
				// its error is 0.35 (1 - B(wx) B(wy)) cos(px) cos(py). B falls with frequency over the band, so 1 - B B >=
				// 1 - B(f_lo)^2 everywhere, and rmsBox >= 0.35 (1 - B(f_lo)^2) rms(cos(px) cos(py)) over the same pixels.
				double sumCc = 0.0;
				for (int y = margin; y < H1 - margin; ++y)
					for (int x = margin; x < W1 - margin; ++x)
					{
						const double u = static_cast<double>(x) / static_cast<double>(W1);
						const double v = static_cast<double>(y) / static_cast<double>(H1);
						const double cc = std::cos(2.0 * kPi * (10.0 * u + 10.0 * u * u)) * std::cos(2.0 * kPi * (10.0 * v + 10.0 * v * v));
						sumCc += cc * cc;
					}
				const double boxBar = 0.35 * (1.0 - bLow * bLow) * std::sqrt(sumCc / static_cast<double>(count));

				// Re-base bar (an UPPER bound). In band, per axis the inverse leaves |1 - T| <= e and |T| <= t, so the product
				// error is <= 0.35 (e + t e) (|a b - c d| <= |a - c| |b| + |c| |b - d|). That stationary MTF bound does not
				// model the picture edges: both stages clamp there and the inverse's taps reach 20 source pixels, beyond the
				// 8-pixel margin. The edge term is therefore taken from the CPU reference of the very same operator,
				// KernelInverse::InverseLine (CpuSeparableKernelInverse, the reference Part A pins the shader to at 1e-4 for
				// rgba32f): its RMS against the original on these pixels is the operator's own error, MTF and edges included.
				// The GPU may differ from it by Part A's 1e-4 per sample, so rebaseBar = max(MTF bound, CPU reference RMS) +
				// 1e-4. Nothing here is fitted to the GPU's result.
				const std::vector<float> cpuRebase = CpuSeparableKernelInverse(lanczos4, upRgba, W2, H2, 4, true, true);
				double sqCpu = 0.0;
				for (int y = margin; y < H1 - margin; ++y)
					for (int x = margin; x < W1 - margin; ++x)
					{
						const size_t i = static_cast<size_t>(y) * static_cast<size_t>(W1) + static_cast<size_t>(x);
						const double d = static_cast<double>(cpuRebase[i * 4u]) - static_cast<double>(orig[i]);
						sqCpu += d * d;
					}
				const double rmsCpu = std::sqrt(sqCpu / static_cast<double>(count));
				const double mtfBound = 0.35 * (inBandErr + inBandGain * inBandErr);
				const double kGpuParity = 1e-4;   // Part A of this test: rgba32f GPU vs CpuSeparableKernelInverse, max abs
				const double rebaseBar = (std::max)(mtfBound, rmsCpu) + kGpuParity;
				Logger::WriteMessage(("N3 bars: rebase <= " + std::to_string(rebaseBar) + " (MTF " + std::to_string(mtfBound) + ", CPU ref " +
					std::to_string(rmsCpu) + "), box >= " + std::to_string(boxBar) + "; got rebase " + std::to_string(rmsRebase) +
					" box " + std::to_string(rmsBox) + "\n").c_str());
				Assert::IsTrue(rmsRebase <= rebaseBar,
					Wide("SourceRebase chirp recovery RMS must be <= the derived bar " + std::to_string(rebaseBar) + " (got " +
						std::to_string(rmsRebase) + ")").c_str());
				Assert::IsTrue(rmsBox >= boxBar,
					Wide("the 2x2 box must lose at least the contrast its MTF removes: rms >= " + std::to_string(boxBar) + " (got " +
						std::to_string(rmsBox) + ")").c_str());
				// Negative control (rule 14): a box-kernel "re-base" run on the same input fails the re-base bar.
				Assert::IsTrue(rmsBox > rebaseBar,
					Wide("negative control: a box-kernel run must fail the re-base bar (box=" + std::to_string(rmsBox) + " bar=" +
						std::to_string(rebaseBar) + ")").c_str());
				rebase.Release(gpu);
			}
		}

		// REP-08 + REP-09: NetFusion gated workgroup-uniform early-out (closed WG stale-output overwrite, open WG,
		// straddling WG, NaN-open tile) across all 4 modes (Direct/Winograd x fp32/fp16) vs CpuNetExecutor,
		// PLUS PlNetRunner mul-keyed header cache across changing NetTexture::mul values!
		BEGIN_TEST_METHOD_ATTRIBUTE(NetFusionGatedWorkgroupEarlyOutStaleZeroNanOpenAndMulCache)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NetFusionGatedWorkgroupEarlyOutStaleZeroNanOpenAndMulCache)
		{
			WarpVramDevice dev;
			Assert::IsTrue(dev.Create(false), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;
			const VpNets::NetDeviceContext netDev = dev.NetDevice();

			// Part A (REP-08): 64x48 input, 8x6 gate tiles (gateTile=8) -> 4 quadrants exercising every WG state.
			{
				const int W = 64, H = 48;
				const int GW = W / 8, GH = H / 8;   // 8 x 6 gate tiles
				const VpNets::NetPackage pkg = MakeSyntheticGatedNetPackage();
				const std::vector<VpNets::ConvLayer> extracted = VpNets::ExtractConvLayers(pkg);
				Assert::AreEqual(static_cast<size_t>(1), extracted.size(), L"synthetic gated net must extract exactly 1 fusable ConvLayer");
				Assert::AreEqual(std::string("G"), extracted[0].gate, L"extracted layer must bind gate 'G'");
				Assert::AreEqual(8, extracted[0].gateTile, L"extracted layer gateTile must be 8");

				// Rich deterministic input image in [0.2, 0.85].
				VpNets::CpuTexture cpuIn(W, H, 1);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						const float v = 0.25f + 0.05f * static_cast<float>((x * 7 + y * 5) % 11)
							+ 0.08f * std::sin(static_cast<float>(x) * 0.27f + static_cast<float>(y) * 0.19f);
						cpuIn.rgba[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u] = v;
					}
				}

				// Frame 1 gate: all 1.0f (populates pooled L1_0 / L1_1 with strictly non-zero > 0.1f values everywhere!).
				VpNets::CpuTexture cpuGateOpen(GW, GH, 1);
				for (int gy = 0; gy < GH; ++gy)
					for (int gx = 0; gx < GW; ++gx)
						cpuGateOpen.rgba[(static_cast<size_t>(gy) * static_cast<size_t>(GW) + static_cast<size_t>(gx)) * 4u] = 1.0f;

				// Frame 2 gate: 4 adversarial quadrants:
				//   - Region A (gx 0..3, gy 0..2 -> px [0..31, 0..23]): all 0.0f (completely closed 16x16 & 32x16 WGs!)
				//   - Region B (gx 4..7, gy 0..2 -> px [32..63, 0..23]): all 1.0f (completely open WGs)
				//   - Region C (gx 0..3, gy 3..5 -> px [0..31, 24..47]): checkerboard 1.0f / 0.0f (straddling WGs!)
				//   - Region D (gx 4..7, gy 3..5 -> px [32..63, 24..47]):
				//       * gx 4..5: all quiet_NaN() (pure-NaN WG MUST stay OPEN!)
				//       * gx 6..7: alternating quiet_NaN() and -0.25f (NaN opens, negative closes in same WG!)
				const float qnan = std::numeric_limits<float>::quiet_NaN();
				VpNets::CpuTexture cpuGateMixed(GW, GH, 1);
				for (int gy = 0; gy < GH; ++gy)
				{
					for (int gx = 0; gx < GW; ++gx)
					{
						float gv = 0.0f;
						if (gy < 3 && gx < 4)
							gv = 0.0f;                                          // Region A: closed WGs
						else if (gy < 3 && gx >= 4)
							gv = 1.0f;                                          // Region B: open WGs
						else if (gy >= 3 && gx < 4)
							gv = ((gx + gy) % 2 == 0) ? 1.0f : 0.0f;           // Region C: straddling WGs
						else if (gx < 6)
							gv = qnan;                                          // Region D1: pure-NaN WG -> OPEN!
						else
							gv = ((gx + gy) % 2 == 0) ? qnan : -0.25f;         // Region D2: NaN open, -0.25 closed!
						cpuGateMixed.rgba[(static_cast<size_t>(gy) * static_cast<size_t>(GW) + static_cast<size_t>(gx)) * 4u] = gv;
					}
				}

				// Independent CPU oracle via CpuNetExecutor for Frame 1 (open) & Frame 2 (4-region), both fp32 and fp16.
				auto runCpuRef = [&](VpNets::CpuTexture& gateTex, VpNets::TexFormat interFmt, VpNets::CpuNetExecutor& exec) {
					std::string err;
					VpNets::NetPrepareParams pp;
					pp.intermediate = interFmt;
					Assert::IsTrue(exec.Prepare(VpNets::NetDeviceContext{}, pkg, pp, &err), Wide(err).c_str());
					VpNets::NetRunInputs in;
					in.textures["HOOKED"] = cpuIn.Ref(VpNets::TexFormat::R32f);
					in.textures["G"] = gateTex.Ref(VpNets::TexFormat::R32f);
					VpNets::NetTexture out;
					Assert::IsTrue(exec.Run(VpNets::NetDeviceContext{}, in, out, &err), Wide(err).c_str());
				};

				VpNets::CpuNetExecutor cpuOpen32, cpuMixed32, cpuMixed16;
				runCpuRef(cpuGateOpen, VpNets::TexFormat::Rgba32f, cpuOpen32);
				runCpuRef(cpuGateMixed, VpNets::TexFormat::Rgba32f, cpuMixed32);
				runCpuRef(cpuGateMixed, VpNets::TexFormat::Rgba16f, cpuMixed16);

				// Sanity check CPU oracle itself: Region A non-zero on Frame 1, exact 0 on Frame 2, NaN tiles open > 0.1f!
				for (int y = 0; y < 24; ++y)
				{
					for (int x = 0; x < 32; ++x)
					{
						Assert::IsTrue(cpuOpen32.Output().At(x, y, 0) > 0.1f, L"CPU Frame 1 Region A must be > 0.1");
						Assert::AreEqual(0.0f, cpuMixed32.Output().At(x, y, 0), L"CPU Frame 2 Region A must be exact 0.0");
					}
				}
				Assert::IsTrue(cpuMixed32.Output().At(36, 28, 0) > 0.1f, L"CPU NaN tile must stay OPEN (> 0.1)");
				Assert::AreEqual(0.0f, cpuMixed32.Output().At(52, 28, 0), L"CPU -0.25 gate tile (gx=6,gy=3 -> 6+3=9 odd) must close to 0.0");

				TexGuard gpuIn(gpu, UploadNetTexture(gpu, cpuIn));
				TexGuard gpuGateOpen(gpu, UploadNetTexture(gpu, cpuGateOpen));
				TexGuard gpuGateMixed(gpu, UploadNetTexture(gpu, cpuGateMixed));

				struct Mode { const char* label; VpNets::FusedKind kind; bool fp16; };
				const Mode kModes[] = {
					{ "Direct+fp32",   VpNets::FusedKind::Direct,   false },
					{ "Direct+fp16",   VpNets::FusedKind::Direct,   true  },
					{ "Winograd+fp32", VpNets::FusedKind::Winograd, false },
					{ "Winograd+fp16", VpNets::FusedKind::Winograd, true  },
				};

				for (const Mode& mode : kModes)
				{
					VpNets::PlNetRunner runner;
					runner.SetFusion(true, mode.kind, mode.fp16);
					VpNets::NetPrepareParams pp;
					pp.intermediate = VpNets::TexFormat::Rgba32f;
					std::string err;
					Assert::IsTrue(runner.Prepare(netDev, pkg, pp, &err),
						Wide(std::string(mode.label) + " Prepare failed: " + err).c_str());
					Assert::AreEqual(static_cast<size_t>(1), runner.FusedLayers(),
						Wide(std::string(mode.label) + " must fuse the gated conv layer").c_str());

					auto makeGpuInputs = [&](pl_tex gateTex) {
						VpNets::NetRunInputs in;
						in.textures["HOOKED"] = cpuIn.Ref(VpNets::TexFormat::R32f);
						in.textures["HOOKED"].handle = const_cast<pl_tex_t*>(gpuIn.tex);
						in.textures["G"] = cpuGateOpen.Ref(VpNets::TexFormat::R32f);
						in.textures["G"].handle = const_cast<pl_tex_t*>(gateTex);
						return in;
					};

					// Frame 1: All-open gate populates pooled L1_0 / L1_1 with non-zero values (> 0.1f everywhere).
					VpNets::NetTexture outF1;
					Assert::IsTrue(runner.Run(netDev, makeGpuInputs(gpuGateOpen.tex), outF1, &err),
						Wide(std::string(mode.label) + " Frame 1 Run failed: " + err).c_str());
					void* const poolL1_0_F1 = runner.Intermediate("L1_0");
					void* const poolL1_1_F1 = runner.Intermediate("L1_1");
					Assert::IsNotNull(poolL1_0_F1, Wide(std::string(mode.label) + " missing L1_0 intermediate").c_str());
					Assert::IsNotNull(poolL1_1_F1, Wide(std::string(mode.label) + " missing L1_1 intermediate").c_str());

					const std::vector<float> f1Out = DownloadTexAsRgbaFloat(gpu, dev.dispatch, static_cast<pl_tex>(outF1.handle));
					for (int y = 0; y < 24; ++y)
						for (int x = 0; x < 32; ++x)
							Assert::IsTrue(f1Out[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u] > 0.1f,
								Wide(std::string(mode.label) + " Frame 1 Region A must be > 0.1 to arm stale-output negative control").c_str());

					// Frame 2: Same PlNetRunner reusing exact same pooled L1_0 / L1_1 textures with 4-region adversarial gate!
					VpNets::NetTexture outF2;
					Assert::IsTrue(runner.Run(netDev, makeGpuInputs(gpuGateMixed.tex), outF2, &err),
						Wide(std::string(mode.label) + " Frame 2 Run failed: " + err).c_str());
					Assert::IsTrue(runner.Intermediate("L1_0") == poolL1_0_F1 && runner.Intermediate("L1_1") == poolL1_1_F1,
						Wide(std::string(mode.label) + " must reuse exact same pooled L1_0/L1_1 textures across Frame 1 -> Frame 2").c_str());

					const std::vector<float> f2L1_0 = DownloadTexAsRgbaFloat(gpu, dev.dispatch, static_cast<pl_tex>(runner.Intermediate("L1_0")));
					const std::vector<float> f2L1_1 = DownloadTexAsRgbaFloat(gpu, dev.dispatch, static_cast<pl_tex>(runner.Intermediate("L1_1")));
					const std::vector<float> f2Out  = DownloadTexAsRgbaFloat(gpu, dev.dispatch, static_cast<pl_tex>(outF2.handle));

					const VpNets::CpuNetExecutor& cpuRef = mode.fp16 ? cpuMixed16 : cpuMixed32;
					const double tol = mode.fp16 ? 5e-3 : 1e-4;
					double maxErr = 0.0;
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const size_t pxIdx = static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x);
							const int gx = x / 8;
							const int gy = y / 8;
							const float gv = cpuGateMixed.At(gx, gy, 0);
							const bool closed = (gv <= 0.0f);   // false for 1.0f AND false for NaN!
							for (int c = 0; c < 4; ++c)
							{
								const float gotVal = f2Out[pxIdx * 4u + static_cast<size_t>(c)];
								const float refVal = cpuRef.Output().At(x, y, c);
								Assert::IsTrue(std::isfinite(gotVal),
									Wide(std::string(mode.label) + " non-finite output pixel").c_str());
								maxErr = (std::max)(maxErr, std::fabs(static_cast<double>(gotVal) - static_cast<double>(refVal)));
								if (closed)
								{
									// Stale-output overwrite check: closed workgroups (Region A) and closed straddling tiles
									// MUST hold exact 0.0f in L1_0, L1_1, and net output (never stale Frame 1 data!).
									Assert::AreEqual(0.0f, f2L1_0[pxIdx * 4u + static_cast<size_t>(c)],
										Wide(std::string(mode.label) + " closed tile left stale non-zero value in L1_0").c_str());
									Assert::AreEqual(0.0f, f2L1_1[pxIdx * 4u + static_cast<size_t>(c)],
										Wide(std::string(mode.label) + " closed tile left stale non-zero value in L1_1").c_str());
									Assert::AreEqual(0.0f, gotVal,
										Wide(std::string(mode.label) + " closed tile output must be exact 0.0").c_str());
								}
								else if (std::isnan(gv))
								{
									// NaN-open check (Region D): pure-NaN WG and mixed NaN/-0.25 WG MUST compute open conv output!
									Assert::IsTrue(gotVal > 0.1f,
										Wide(std::string(mode.label) + " NaN gate tile erroneously closed instead of staying OPEN").c_str());
								}
							}
						}
					}
					Assert::IsTrue(maxErr <= tol,
						Wide(std::string(mode.label) + " GPU vs CpuNetExecutor max abs err " + std::to_string(maxErr)
							+ " exceeds tol " + std::to_string(tol)).c_str());
					runner.Release();
				}
			}

			// Part B (REP-09): PlNetRunner mul-keyed header cache must never serve a stale mul across consecutive Run() calls!
			{
				const int W = 32, H = 24;
				const VpNets::NetPackage mulPkg = MakeSyntheticMulCacheNetPackage();
				VpNets::CpuTexture cpuIn(W, H, 1);
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
						cpuIn.rgba[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u] =
							0.20f + 0.04f * static_cast<float>((x * 3 + y * 5) % 9);

				TexGuard gpuIn(gpu, UploadNetTexture(gpu, cpuIn));

				VpNets::PlNetRunner gpuRunner;
				VpNets::CpuNetExecutor cpuRunner;
				VpNets::NetPrepareParams pp;
				pp.intermediate = VpNets::TexFormat::Rgba32f;
				std::string err;
				Assert::IsTrue(gpuRunner.Prepare(netDev, mulPkg, pp, &err), Wide("mul GPU Prepare: " + err).c_str());
				Assert::IsTrue(cpuRunner.Prepare(VpNets::NetDeviceContext{}, mulPkg, pp, &err), Wide("mul CPU Prepare: " + err).c_str());

				const float mulSeq[4] = { 1.0f, 2.0f, 0.5f, 1.0f };
				std::vector<std::vector<float>> outputs(4);
				for (int step = 0; step < 4; ++step)
				{
					const float mul = mulSeq[step];
					VpNets::NetRunInputs cpuInputs;
					cpuInputs.textures["HOOKED"] = cpuIn.Ref(VpNets::TexFormat::R32f);
					cpuInputs.textures["HOOKED"].mul = mul;
					VpNets::NetTexture cpuOut;
					Assert::IsTrue(cpuRunner.Run(VpNets::NetDeviceContext{}, cpuInputs, cpuOut, &err), Wide("mul CPU Run: " + err).c_str());

					VpNets::NetRunInputs gpuInputs;
					gpuInputs.textures["HOOKED"] = cpuIn.Ref(VpNets::TexFormat::R32f);
					gpuInputs.textures["HOOKED"].handle = const_cast<pl_tex_t*>(gpuIn.tex);
					gpuInputs.textures["HOOKED"].mul = mul;
					VpNets::NetTexture gpuOut;
					Assert::IsTrue(gpuRunner.Run(netDev, gpuInputs, gpuOut, &err), Wide("mul GPU Run: " + err).c_str());

					outputs[static_cast<size_t>(step)] = DownloadTexAsRgbaFloat(gpu, dev.dispatch, static_cast<pl_tex>(gpuOut.handle));
					double maxErr = 0.0;
					for (int y = 0; y < H; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x);
							const double got = static_cast<double>(outputs[static_cast<size_t>(step)][idx * 4u]);
							const double ref = static_cast<double>(cpuRunner.Output().At(x, y, 0));
							maxErr = (std::max)(maxErr, std::fabs(got - ref));
						}
					}
					Assert::IsTrue(maxErr <= 1e-4,
						Wide("REP-09 mul=" + std::to_string(mul) + " GPU vs CPU max abs err=" + std::to_string(maxErr)).c_str());
				}

				// Negative control (Rule 3): verify mul=2.0 and mul=0.5 genuinely changed output vs mul=1.0,
				// and step 3 (returning to mul=1.0) reproduces step 0 bit-identically!
				double diff2v1 = 0.0, diffHalfv1 = 0.0, diffReturn = 0.0;
				for (size_t i = 0; i < static_cast<size_t>(W) * static_cast<size_t>(H); ++i)
				{
					const double v0 = static_cast<double>(outputs[0][i * 4u]);
					const double v1 = static_cast<double>(outputs[1][i * 4u]);
					const double v2 = static_cast<double>(outputs[2][i * 4u]);
					const double v3 = static_cast<double>(outputs[3][i * 4u]);
					diff2v1    = (std::max)(diff2v1,    std::fabs(v1 - v0));
					diffHalfv1 = (std::max)(diffHalfv1, std::fabs(v2 - v0));
					diffReturn = (std::max)(diffReturn, std::fabs(v3 - v0));
				}
				Assert::IsTrue(diff2v1 > 0.25 && diffHalfv1 > 0.10,
					Wide("REP-09 negative control: changing HOOKED.mul must visibly alter output (diff2="
						+ std::to_string(diff2v1) + " diff0.5=" + std::to_string(diffHalfv1) + ")").c_str());
				Assert::IsTrue(diffReturn == 0.0,
					Wide("REP-09 returning to mul=1.0 must match initial mul=1.0 exactly (diff=" + std::to_string(diffReturn) + ")").c_str());

				gpuRunner.Release();
			}
		}

		// P3-GPU-3 (audit HIGH #2): Real GPU WARP runtime verification for TdV2GpuEngine & TdV2ChromaGpuEngine:
		//   (A) Direct GPU export writes (chromaReuseLumaWeights + enableLeanChromaLumaReuse) vs non-directable
		//       external target fallback -> bit-exact / <= 1e-5 parity on luma, exported maps, and lean-reuse
		//       chroma outputs, AND strictly fewer GPU dispatches (direct eliminates 3 copy dispatches!).
		//   (B) CoreHeaderCache & ChromaCoreHeaderCache invalidation across config toggles (enableEmpiricalBayesShrinkage /
		//       enableA2eEmpiricalPrior false -> false -> true -> false exercising ebPriorIsZeroed_, plus compile-time
		//       enableBilinearHardwareWarp & enableCheckerboardCellStats toggles) and Release() + re-run -> <= 1e-5
		//       parity against cold-start fresh engines, with negative control proving toggled shaders alter output!
		BEGIN_TEST_METHOD_ATTRIBUTE(TdV2GpuDirectExportHeaderCacheInvalidationAndReleaseParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TdV2GpuDirectExportHeaderCacheInvalidationAndReleaseParity)
		{
			WarpVramDevice dev;
			Assert::IsTrue(dev.Create(false), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			constexpr int W = 64, H = 48, kCellPx = 16;
			constexpr int CW = W / kCellPx, CH = H / kCellPx;
			constexpr int cW = W / 2, cH = H / 2;
			const size_t nCells = static_cast<size_t>(CW) * static_cast<size_t>(CH);

			struct ScopedTdLuma
			{
				pl_gpu g = nullptr;
				TdV2::Gpu::TdV2GpuEngine engine;
				ScopedTdLuma(pl_gpu gpuIn, const TdV2::Config& c) : g(gpuIn), engine(c) {}
				~ScopedTdLuma() { if (g) engine.Release(g); }
			};
			struct ScopedTdChroma
			{
				pl_gpu g = nullptr;
				TdV2::Gpu::TdV2ChromaGpuEngine engine;
				ScopedTdChroma(pl_gpu gpuIn, const TdV2::Config& c) : g(gpuIn), engine(c) {}
				~ScopedTdChroma() { if (g) engine.Release(g); }
			};

			auto buildPlane = [](int w, int h, double sx, double sy) {
				std::vector<float> p(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						const double X = static_cast<double>(x) + sx;
						const double Y = static_cast<double>(y) + sy;
						const double edge = 90.0 / (1.0 + std::exp(-(X - 0.48 * w) * 1.15));
						const double tex = 34.0 * std::sin(0.55 * X + 0.24 * Y) + 20.0 * std::cos(1.08 * Y - 0.39 * X);
						const double val = (std::max)(64.0, (std::min)(940.0, 220.0 + 2.8 * X + 1.3 * Y + edge + tex));
						p[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = static_cast<float>(val);
					}
				}
				return p;
			};

			auto degradeValley = [](const std::vector<float>& master, int w, int h, double step, uint32_t seed) {
				std::mt19937 rng(seed);
				std::normal_distribution<double> nd(0.0, 1.2);
				std::vector<float> out(master.size(), 0.0f);
				for (int y = 0; y < h; ++y)
				{
					for (int x = 0; x < w; ++x)
					{
						double acc = 0.0;
						for (int dy = -1; dy <= 1; ++dy)
							for (int dx = -1; dx <= 1; ++dx)
								acc += static_cast<double>(master[
									static_cast<size_t>((std::max)(0, (std::min)(h - 1, y + dy))) * static_cast<size_t>(w)
									+ static_cast<size_t>((std::max)(0, (std::min)(w - 1, x + dx)))]);
						const double v = 0.45 * static_cast<double>(master[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)])
							+ 0.55 * (acc / 9.0);
						out[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
							static_cast<float>(std::round(v / step) * step + nd(rng));
					}
				}
				return out;
			};

			auto makeR32Tex = [&](int w, int h, const float* initData, bool sampleable, bool storable, bool readable) {
				pl_tex_params tp{};
				tp.w = w; tp.h = h;
				tp.format = pl_find_named_fmt(gpu, "r32f");
				tp.sampleable = sampleable;
				tp.storable = storable;
				tp.host_readable = readable;
				tp.initial_data = initData;
				Assert::IsNotNull(tp.format, L"r32f format unavailable");
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"create r32f tex failed");
				return t;
			};

			auto makeRg32Tex = [&](int w, int h, const float* initData, bool sampleable, bool storable, bool readable) {
				pl_tex_params tp{};
				tp.w = w; tp.h = h;
				tp.format = pl_find_named_fmt(gpu, "rg32f");
				tp.sampleable = sampleable;
				tp.storable = storable;
				tp.host_readable = readable;
				tp.initial_data = initData;
				Assert::IsNotNull(tp.format, L"rg32f format unavailable");
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"create rg32f tex failed");
				return t;
			};

			auto makeRgba32Tex = [&](int w, int h, const float* initData, bool sampleable, bool storable, bool readable) {
				pl_tex_params tp{};
				tp.w = w; tp.h = h;
				tp.format = pl_find_named_fmt(gpu, "rgba32f");
				tp.sampleable = sampleable;
				tp.storable = storable;
				tp.host_readable = readable;
				tp.initial_data = initData;
				Assert::IsNotNull(tp.format, L"rgba32f format unavailable");
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t, L"create rgba32f tex failed");
				return t;
			};

			auto packRg = [](const std::vector<float>& cb, const std::vector<float>& cr) {
				std::vector<float> rg(cb.size() * 2u, 0.0f);
				for (size_t i = 0; i < cb.size(); ++i)
				{
					rg[i * 2u + 0u] = cb[i];
					rg[i * 2u + 1u] = cr[i];
				}
				return rg;
			};

			auto maxDiffCh = [](const std::vector<float>& a, const std::vector<float>& b, int comps) {
				Assert::AreEqual(a.size(), b.size(), L"buffer size mismatch");
				double mx = 0.0;
				const size_t n = a.size() / 4u;
				for (size_t i = 0; i < n; ++i)
					for (int c = 0; c < comps; ++c)
						mx = (std::max)(mx, std::fabs(static_cast<double>(a[i * 4u + static_cast<size_t>(c)])
							- static_cast<double>(b[i * 4u + static_cast<size_t>(c)])));
				return mx;
			};

			const std::vector<float> masterY = buildPlane(W, H, 0.0, 0.0);
			const std::vector<float> valleyY = degradeValley(masterY, W, H, 10.0, 9101u);
			const std::vector<float> masterCb = buildPlane(cW, cH, 0.5, 1.0);
			const std::vector<float> masterCr = buildPlane(cW, cH, 2.0, 0.5);
			const std::vector<float> valleyCb = degradeValley(masterCb, cW, cH, 10.0, 9102u);
			const std::vector<float> valleyCr = degradeValley(masterCr, cW, cH, 10.0, 9103u);

			// Half-pel shifted master planes aligned with baseVx=0.5, baseVy=0.5 (chroma 4:2:0: +0.25, +0.25)
			// so warped reference registers cleanly onto master while stressing bicubic vs bilinear interpolation!
			const std::vector<float> shiftedMasterY  = buildPlane(W, H, -0.5, -0.5);
			const std::vector<float> shiftedMasterCb = buildPlane(cW, cH, 0.25, 0.75);
			const std::vector<float> shiftedMasterCr = buildPlane(cW, cH, 1.75, 0.25);

			const std::vector<float> masterUv = packRg(masterCb, masterCr);
			const std::vector<float> valleyUv = packRg(valleyCb, valleyCr);
			const std::vector<float> shiftedMasterUv = packRg(shiftedMasterCb, shiftedMasterCr);

			TexGuard recYTex(gpu, makeR32Tex(W, H, valleyY.data(), true, false, false));
			TexGuard refYTex(gpu, makeR32Tex(W, H, masterY.data(), true, false, false));
			TexGuard shiftRefYTex(gpu, makeR32Tex(W, H, shiftedMasterY.data(), true, false, false));
			TexGuard recUvTex(gpu, makeRg32Tex(cW, cH, valleyUv.data(), true, false, false));
			TexGuard refUvTex(gpu, makeRg32Tex(cW, cH, masterUv.data(), true, false, false));
			TexGuard shiftRefUvTex(gpu, makeRg32Tex(cW, cH, shiftedMasterUv.data(), true, false, false));

			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> lArenaRef(backend), lArenaRt(backend), cArena(backend);
			Assert::IsTrue(lArenaRef.Reserve(VpSkeleton::PlanArena(
				TdV2::Gpu::TdV2GpuEngine::ArenaRequests(gpu, W, H, kCellPx, TdV2::Preset::Reference), VpSkeleton::Tier::T2)));
			Assert::IsTrue(lArenaRt.Reserve(VpSkeleton::PlanArena(
				TdV2::Gpu::TdV2GpuEngine::ArenaRequests(gpu, W, H, kCellPx, TdV2::Preset::RealTime), VpSkeleton::Tier::T2)));
			Assert::IsTrue(cArena.Reserve(VpSkeleton::PlanArena(
				TdV2::Gpu::TdV2ChromaGpuEngine::ArenaRequests(gpu, W, H, TdV2::ChromaSubsampling::Yuv420,
					TdV2::DeliveredChromaFormat::Yuv420, kCellPx), VpSkeleton::Tier::T2)));

			// ---- Part A: Direct GPU export writes vs non-directable external target fallback ----
			{
				TdV2::CellMotionField stillMv = TdV2::CellMotionField::Uniform(CW, CH, 0.0, 0.0, 0.0, 0.0, TdV2::RegionMotionClass::Still);
				stillMv.confidence.assign(nCells, 0.95);
				stillMv.fbErrorPx.assign(nCells, 0.0);

				TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::Reference, TdV2::Mode::On);
				cfg.chromaReuseLumaWeights = true;
				cfg.enableLeanChromaLumaReuse = true;
				cfg.enablePerCornerHuber = true;
				cfg.pixelBoundKappa = 2.0;

				TdV2::Gpu::GpuFrameInput lIn{};
				lIn.seq = 1u;
				lIn.w = W; lIn.h = H;
				lIn.receivedYTex = recYTex.tex;
				lIn.hasStepPrior = true;
				lIn.estimatedStepDelta = 12.0;
				lIn.prevPeak.cleanTex = refYTex.tex;
				lIn.prevPeak.motion = &stillMv;
				lIn.nextPeak.cleanTex = refYTex.tex;
				lIn.nextPeak.motion = &stillMv;

				// Direct-safe targets: sampleable = true, storable = true -> directMg/directLw/directLd == true (0 copy passes!).
				TexGuard outYDir(gpu, makeR32Tex(W, H, nullptr, true, true, true));
				TexGuard dirMg(gpu, makeRgba32Tex(3 * CW, CH, nullptr, true, true, true));
				TexGuard dirLw(gpu, makeRgba32Tex(3 * CW, CH, nullptr, true, true, true));
				TexGuard dirLd(gpu, makeRgba32Tex(3 * CW, CH, nullptr, true, true, true));

				TdV2::Gpu::GpuFrameOutput gOutDir{};
				gOutDir.outputYTex = outYDir.tex;
				gOutDir.lumaMotionGateTex = dirMg.tex;
				gOutDir.lumaCellWeightsTex = dirLw.tex;
				gOutDir.lumaCellDiagCTex = dirLd.tex;

				ScopedTdLuma engDir(gpu, cfg);
				lArenaRef.BeginFrame();
				Assert::IsTrue(engDir.engine.ProcessFrameGpu(gpu, dev.dispatch, lIn, gOutDir, &lArenaRef),
					Wide("Direct export luma ProcessFrameGpu failed: " + gOutDir.lastError).c_str());
				Assert::IsTrue(gOutDir.succeeded, L"direct luma succeeded");

				// Non-directable external targets: sampleable = false, storable = true -> triggers all 3 fallback copy passes!
				TexGuard outYFb(gpu, makeR32Tex(W, H, nullptr, true, true, true));
				TexGuard fbMg(gpu, makeRgba32Tex(3 * CW, CH, nullptr, false, true, true));
				TexGuard fbLw(gpu, makeRgba32Tex(3 * CW, CH, nullptr, false, true, true));
				TexGuard fbLd(gpu, makeRgba32Tex(3 * CW, CH, nullptr, false, true, true));

				TdV2::Gpu::GpuFrameOutput gOutFb{};
				gOutFb.outputYTex = outYFb.tex;
				gOutFb.lumaMotionGateTex = fbMg.tex;
				gOutFb.lumaCellWeightsTex = fbLw.tex;
				gOutFb.lumaCellDiagCTex = fbLd.tex;

				ScopedTdLuma engFb(gpu, cfg);
				lArenaRef.BeginFrame();
				Assert::IsTrue(engFb.engine.ProcessFrameGpu(gpu, dev.dispatch, lIn, gOutFb, &lArenaRef),
					Wide("Fallback export luma ProcessFrameGpu failed: " + gOutFb.lastError).c_str());
				Assert::IsTrue(gOutFb.succeeded, L"fallback luma succeeded");

				// Verify direct export strictly saves the 3 copy dispatches!
				Assert::AreEqual(gOutDir.dispatchCount + 3, gOutFb.dispatchCount,
					Wide("Direct export must save 3 copy dispatches (direct=" + std::to_string(gOutDir.dispatchCount)
						+ " fallback=" + std::to_string(gOutFb.dispatchCount) + ")").c_str());

				const std::vector<float> yDir = DownloadTexAsRgbaFloat(gpu, dev.dispatch, outYDir.tex);
				const std::vector<float> yFb  = DownloadTexAsRgbaFloat(gpu, dev.dispatch, outYFb.tex);
				const std::vector<float> yRec = DownloadTexAsRgbaFloat(gpu, dev.dispatch, recYTex.tex);
				Assert::IsTrue(maxDiffCh(yDir, yFb, 1) <= 1e-5, L"Direct vs fallback luma outputY must match <= 1e-5");
				// Negative control: confirm real temporal fusion ran (outputY != receivedY).
				Assert::IsTrue(maxDiffCh(yDir, yRec, 1) > 0.25, L"negative control: luma temporal fusion must modify valley frame > 0.25 codes");

				const std::vector<float> mgDirV = DownloadTexAsRgbaFloat(gpu, dev.dispatch, dirMg.tex);
				const std::vector<float> mgFbV  = DownloadTexAsRgbaFloat(gpu, dev.dispatch, fbMg.tex);
				const std::vector<float> lwDirV = DownloadTexAsRgbaFloat(gpu, dev.dispatch, dirLw.tex);
				const std::vector<float> lwFbV  = DownloadTexAsRgbaFloat(gpu, dev.dispatch, fbLw.tex);
				const std::vector<float> ldDirV = DownloadTexAsRgbaFloat(gpu, dev.dispatch, dirLd.tex);
				const std::vector<float> ldFbV  = DownloadTexAsRgbaFloat(gpu, dev.dispatch, fbLd.tex);
				Assert::IsTrue(maxDiffCh(mgDirV, mgFbV, 4) <= 1e-5, L"Direct vs fallback lumaMotionGate must match <= 1e-5");
				Assert::IsTrue(maxDiffCh(lwDirV, lwFbV, 4) <= 1e-5, L"Direct vs fallback lumaCellWeights must match <= 1e-5");
				Assert::IsTrue(maxDiffCh(ldDirV, ldFbV, 4) <= 1e-5, L"Direct vs fallback lumaCellDiagC must match <= 1e-5");

				// Feed both direct-exported and fallback-copied luma maps into TdV2ChromaGpuEngine lean reuse path.
				TexGuard fbMgS(gpu, makeRgba32Tex(3 * CW, CH, mgFbV.data(), true, false, false));
				TexGuard fbLwS(gpu, makeRgba32Tex(3 * CW, CH, lwFbV.data(), true, false, false));
				TexGuard fbLdS(gpu, makeRgba32Tex(3 * CW, CH, ldFbV.data(), true, false, false));

				const TdV2::RefRole roles[3] = {
					static_cast<TdV2::RefRole>(gOutDir.lumaRefRoles[0]),
					static_cast<TdV2::RefRole>(gOutDir.lumaRefRoles[1]),
					static_cast<TdV2::RefRole>(gOutDir.lumaRefRoles[2])
				};
				auto runChromaLean = [&](pl_tex mgT, pl_tex lwT, pl_tex ldT, TdV2::Gpu::ChromaGpuOutput& cOut) {
					TexGuard outDelta(gpu, makeRg32Tex(cW, cH, nullptr, true, true, true));
					TdV2::Gpu::ChromaGpuInput cIn{};
					cIn.seq = 1u;
					cIn.lumaW = W; cIn.lumaH = H;
					cIn.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
					cIn.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
					cIn.gridStatus = TdV2::ChromaGridStatus::Identified;
					cIn.receivedTex = recUvTex.tex;
					cIn.hasStepPrior = true;
					cIn.estimatedStepDelta = 12.0;
					cIn.prevPeak.cleanUvTex = refUvTex.tex;
					cIn.prevPeak.lumaMotion = &stillMv;
					cIn.nextPeak.cleanUvTex = refUvTex.tex;
					cIn.nextPeak.lumaMotion = &stillMv;
					cIn.lumaMotionGateTex = mgT;
					cIn.lumaCellWeightsTex = lwT;
					cIn.lumaCellDiagCTex = ldT;
					cIn.lumaRefRoles = roles;
					cIn.lumaActiveRefCount = gOutDir.lumaActiveRefCount;
					cOut = TdV2::Gpu::ChromaGpuOutput{};
					cOut.outCodedDeltaTex = outDelta.tex;
					ScopedTdChroma cEng(gpu, cfg);
					cArena.BeginFrame();
					Assert::IsTrue(cEng.engine.ProcessChromaGpu(gpu, dev.dispatch, cIn, cOut, &cArena),
						Wide("Lean chroma ProcessChromaGpu failed: " + cOut.lastError).c_str());
					Assert::IsTrue(cOut.succeeded && cOut.usedLeanLumaReuse && cOut.reusedLumaMotionGate,
						L"Lean chroma must reuse luma weights & motionGate");
					return DownloadTexAsRgbaFloat(gpu, dev.dispatch, outDelta.tex);
				};

				TdV2::Gpu::ChromaGpuOutput cOutDir{}, cOutFb{};
				const std::vector<float> cDeltaDir = runChromaLean(dirMg.tex, dirLw.tex, dirLd.tex, cOutDir);
				const std::vector<float> cDeltaFb  = runChromaLean(fbMgS.tex, fbLwS.tex, fbLdS.tex, cOutFb);
				Assert::IsTrue(maxDiffCh(cDeltaDir, cDeltaFb, 2) <= 1e-5, L"Direct vs fallback lean chroma delta must match <= 1e-5");
				const std::vector<float> zeroDelta(cDeltaDir.size(), 0.0f);
				Assert::IsTrue(maxDiffCh(cDeltaDir, zeroDelta, 2) > 0.05,
					L"negative control: lean chroma fusion must produce non-zero delta (> 0.05 codes)");
			}

			// ---- Part B: CoreHeaderCache / ChromaCoreHeaderCache invalidation, ebPriorIsZeroed_ (false->false->true->false),
			//              compile-time flag toggles (enableBilinearHardwareWarp + enableCheckerboardCellStats), & Release() reset ----
			{
				TdV2::CellMotionField halfPelMv = TdV2::CellMotionField::Uniform(CW, CH, 0.5, 0.5, 0.5, 0.5, TdV2::RegionMotionClass::Camera);
				halfPelMv.confidence.assign(nCells, 0.95);
				halfPelMv.fbErrorPx.assign(nCells, 0.0);

				auto makeRtCfg = [](bool ebOn, bool bilinearWarpOn, bool checkerStatsOn) {
					TdV2::Config cfg = TdV2::MakePreset(TdV2::Preset::RealTime, TdV2::Mode::On);
					cfg.chromaReuseLumaWeights = false;
					cfg.enableLeanChromaLumaReuse = false;
					cfg.enableEmpiricalBayesShrinkage = ebOn;
					cfg.enableA2eEmpiricalPrior = ebOn;
					cfg.enableBilinearHardwareWarp = bilinearWarpOn;
					cfg.enableCheckerboardCellStats = checkerStatsOn;
					cfg.enablePerCornerHuber = true;
					cfg.pixelBoundKappa = 2.0;
					return cfg;
				};

				auto runOneStep = [&](TdV2::Gpu::TdV2GpuEngine& lEng, TdV2::Gpu::TdV2ChromaGpuEngine& cEng,
					const TdV2::Config& cfg, uint64_t seq, std::vector<float>& outY, std::vector<float>& outC) {
					lEng.SetConfig(cfg);
					cEng.SetConfig(cfg);

					TexGuard yTex(gpu, makeR32Tex(W, H, nullptr, true, true, true));
					TdV2::Gpu::GpuFrameInput lIn{};
					lIn.seq = seq;
					lIn.w = W; lIn.h = H;
					lIn.receivedYTex = recYTex.tex;
					lIn.hasStepPrior = true;
					lIn.estimatedStepDelta = 12.0;
					lIn.prevPeak.cleanTex = shiftRefYTex.tex;
					lIn.prevPeak.motion = &halfPelMv;
					lIn.nextPeak.cleanTex = shiftRefYTex.tex;
					lIn.nextPeak.motion = &halfPelMv;
					TdV2::Gpu::GpuFrameOutput lOut{};
					lOut.outputYTex = yTex.tex;
					lArenaRt.BeginFrame();
					Assert::IsTrue(lEng.ProcessFrameGpu(gpu, dev.dispatch, lIn, lOut, &lArenaRt) && lOut.succeeded,
						Wide("Part B luma ProcessFrameGpu failed: " + lOut.lastError).c_str());
					outY = DownloadTexAsRgbaFloat(gpu, dev.dispatch, yTex.tex);

					TexGuard cTex(gpu, makeRg32Tex(cW, cH, nullptr, true, true, true));
					TdV2::Gpu::ChromaGpuInput cIn{};
					cIn.seq = seq;
					cIn.lumaW = W; cIn.lumaH = H;
					cIn.deliveredFormat = TdV2::DeliveredChromaFormat::Yuv420;
					cIn.codedSubsampling = TdV2::ChromaSubsampling::Yuv420;
					cIn.gridStatus = TdV2::ChromaGridStatus::Identified;
					cIn.receivedTex = recUvTex.tex;
					cIn.hasStepPrior = true;
					cIn.estimatedStepDelta = 12.0;
					cIn.prevPeak.cleanUvTex = shiftRefUvTex.tex;
					cIn.prevPeak.lumaMotion = &halfPelMv;
					cIn.nextPeak.cleanUvTex = shiftRefUvTex.tex;
					cIn.nextPeak.lumaMotion = &halfPelMv;
					TdV2::Gpu::ChromaGpuOutput cOut{};
					cOut.outCodedDeltaTex = cTex.tex;
					cArena.BeginFrame();
					Assert::IsTrue(cEng.ProcessChromaGpu(gpu, dev.dispatch, cIn, cOut, &cArena) && cOut.succeeded,
						Wide("Part B chroma ProcessChromaGpu failed: " + cOut.lastError).c_str());
					outC = DownloadTexAsRgbaFloat(gpu, dev.dispatch, cTex.tex);
				};

				const TdV2::Config cfgEbOff     = makeRtCfg(false, false, false);
				const TdV2::Config cfgEbOn      = makeRtCfg(true,  false, false);
				const TdV2::Config cfgToggled   = makeRtCfg(false, true,  true);

				ScopedTdLuma reuseLuma(gpu, cfgEbOff);
				ScopedTdChroma reuseChroma(gpu, cfgEbOff);

				auto checkStepVsFresh = [&](const char* label, const TdV2::Config& cfg, uint64_t seq,
					std::vector<float>& outReuseY, std::vector<float>& outReuseC) {
					runOneStep(reuseLuma.engine, reuseChroma.engine, cfg, seq, outReuseY, outReuseC);
					ScopedTdLuma freshLuma(gpu, cfg);
					ScopedTdChroma freshChroma(gpu, cfg);
					std::vector<float> freshY, freshC;
					runOneStep(freshLuma.engine, freshChroma.engine, cfg, seq, freshY, freshC);
					const double errY = maxDiffCh(outReuseY, freshY, 1);
					const double errC = maxDiffCh(outReuseC, freshC, 2);
					Assert::IsTrue(errY <= 1e-5,
						Wide(std::string(label) + ": reused luma engine diverged from fresh engine (err=" + std::to_string(errY) + ")").c_str());
					Assert::IsTrue(errC <= 1e-5,
						Wide(std::string(label) + ": reused chroma engine diverged from fresh engine (err=" + std::to_string(errC) + ")").c_str());
				};

				std::vector<float> y1, c1, y2, c2, y3, c3, y4, c4, y5, c5;
				// Step 1: eb=false -> warms caches, sets ebPriorIsZeroed_ = true.
				checkStepVsFresh("step1_eb_false_cold", cfgEbOff, 10u, y1, c1);
				// Step 2: eb=false -> hits warm CoreHeaderCache/ChromaCoreHeaderCache + ebPriorIsZeroed_ == true fast path.
				checkStepVsFresh("step2_eb_false_warm", cfgEbOff, 11u, y2, c2);
				Assert::IsTrue(maxDiffCh(y1, y2, 1) <= 1e-5 && maxDiffCh(c1, c2, 2) <= 1e-5,
					L"warm steady-state step 2 must match step 1 <= 1e-5");
				// Step 3: eb=true -> clears ebPriorIsZeroed_, runs full EB prior (non-zero ebPriorTex_).
				checkStepVsFresh("step3_eb_true", cfgEbOn, 12u, y3, c3);
				// Step 4: eb=false + bilinearWarp=true + checkerboardStats=true -> MUST re-zero ebPriorTex_ AND
				// invalidate BOTH CoreHeaderCache & ChromaCoreHeaderCache!
				checkStepVsFresh("step4_eb_false_toggled_headers", cfgToggled, 13u, y4, c4);

				// Negative control (Rule 3): prove header-cache toggle actually changed compiled shader behavior vs step 1!
				const double toggleDiffY = maxDiffCh(y4, y1, 1);
				const double toggleDiffC = maxDiffCh(c4, c1, 2);
				Assert::IsTrue(toggleDiffY > 1e-3 && toggleDiffC > 1e-3,
					Wide("negative control: toggling bilinearWarp+checkerboardStats must visibly change luma & chroma output (dY="
						+ std::to_string(toggleDiffY) + " dC=" + std::to_string(toggleDiffC) + ")").c_str());

				// Step 5: Release() must free all persistent VRAM and clear header caches cleanly; re-run matches fresh & step 1!
				reuseLuma.engine.Release(gpu);
				reuseChroma.engine.Release(gpu);
				Assert::AreEqual(uint64_t(0u), reuseLuma.engine.AllocatedPersistentVramBytes(),
					L"TdV2GpuEngine::Release must free all persistent VRAM");
				Assert::AreEqual(uint64_t(0u), reuseChroma.engine.AllocatedPersistentVramBytes(),
					L"TdV2ChromaGpuEngine::Release must free all persistent VRAM");
				checkStepVsFresh("step5_post_release_rerun", cfgEbOff, 14u, y5, c5);
				Assert::IsTrue(maxDiffCh(y5, y1, 1) <= 1e-5 && maxDiffCh(c5, c1, 2) <= 1e-5,
					L"post-Release re-run must match initial step 1 <= 1e-5");
			}

			lArenaRef.Release();
			lArenaRt.Release();
			cArena.Release();
		}
	};
} // namespace WaveP3GpuVramKernelTestsNs
