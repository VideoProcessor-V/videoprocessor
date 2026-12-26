// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave P3 GPU Optimization Red-Team Adversarial Parity & Negative-Control Tests (Rule 3 & Rule 8):
//   - P3-OPPORTUNITY-1a + REP-06a: GrainSplit::LevelGpu::ScaleForHeight, HeaderGlslUniforms crop-invariance,
//     4K scale=2.0 (B=32) Lane P10 reuse (zero duplicate 7-pass splits), and crop-uniform GPU parity + shift.
//   - P3-OPPORTUNITY-1b: 8-bit R8 & 12-bit MSB-aligned R16 Lane P10 Q6 depth-scaled reuse in GrainLevelGpu
//     and VpDebander, with negative controls rejecting LSB-aligned 10/12-bit, float, and full-range planes.
//   - P3-OPPORTUNITY-1c: Packed semi-planar vec2 CbCr split (ContextShapesOfPair, ChromaPairVariantFor,
//     Splitter::ComputePair, VariantOwner::ChromaPairComputes, VpDebander P010 parity) vs scalar Cb & Cr.
//   - P3-OPPORTUNITY-3: GrainSplit::Gpu::FullShaderFingerprint() lock, Options::p1Half P1 reuse, and
//     Options::keepLow / Targets::low exposure with perturbed-p1Half negative control.
//   - REP-05 + REP-15 + REP-06a + P3-OPPORTUNITY-2: BandMemoFill shmem parity on odd dims, TextureRestore
//     fused HALF+LOWH + tiled LOWV + crop-uniform + localSplit low reuse + ArenaRequests parity vs
//     TextureRestoreModel::P11CpuModel, and VpDebander !SPLIT corner-reuse border edge-stop & SPLIT shmem crop parity.
//
// OD-10 design decisions on the TextureRestore CPU oracles (owner rule OD-10: one untouched reference, never aligned to the
// GPU), recorded by SW-REPAIR S03 N11:
//   - 1c55a58a3 (WAVE-P3 tests): the cropped localSplit parity oracle changed from TextureRestoreModel::P11CpuModel to
//     TextureRestoreModel::Model. localSplit's block edge is TilePx(scale) = 16 (Model's ingestion), while P11CpuModel
//     ingests the P11 block grid RegionEvidence::BlockSizeFor(H) = 8: the oracle follows the law of the path under test.
//     The uncropped P11 path (Part A of TextureRestoreFusedShmemCropUniformAndLocalSplitParity) keeps P11CpuModel.
//   - 024be68f6 (WAVE-P3 tests): the CPU input was border-replicated to mimic the GPU's PIC_LO / PIC_HI clamp, i.e. the
//     reference was aligned to the GPU, and it still failed (31 vs 27 pixels over 0.5 code at cropB). Superseded by
//     P6-GRAIN-TESTS f3d009580: the reference gets the untouched frames; the replicated run only sizes the ring allowance.
//   Both parity bounds of that test are derived (R16 quantisation + the FP32 chain), never fitted: Part A per pixel against
//   P11CpuModel, Part B interior / ring against Model.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/skeleton/GpuProductTexBackend.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/deband/VpDebander.h>
#include <VP-V/modules/repair/grain_split/BandMemo.h>
#include <VP-V/modules/repair/grain_split/BandMemoFill.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/shared/BandFromBase.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/tests/support/TextureRestoreModel.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace WaveP3GpuParityTestsNs
{
	namespace
	{
		constexpr double kPi = 3.14159265358979323846;

		std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		// WARP (or VP_TEST_GPU=hardware) headless libplacebo D3D11 device + dispatch.
		struct WarpGpuDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			std::string name;

			WarpGpuDevice() = default;
			WarpGpuDevice(const WarpGpuDevice&) = delete;
			WarpGpuDevice& operator=(const WarpGpuDevice&) = delete;
			~WarpGpuDevice()
			{
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
				if (d3d11 != nullptr)
					pl_d3d11_destroy(&d3d11);
				if (log != nullptr)
					pl_log_destroy(&log);
			}

			bool Create()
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
				Logger::WriteMessage(("Wave P3 GPU parity tests on: " + name + "\n").c_str());
				d3d11 = pl_d3d11_create(log, &dp);
				if (!d3d11 || !d3d11->gpu)
					return false;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				return dispatch != nullptr;
			}
		};

		// OwnerGpuDevice twin that creates host-readable textures for pl_tex_download parity checks
		// and exposes OwnerMaxSharedMemory() for shared-memory compute kernels.
		struct ReadableOwnerDevice : VpSkeleton::IOwnerGpuDevice
		{
			explicit ReadableOwnerDevice(pl_gpu g)
				: gpu(g), backend(g, true), dispatch(pl_dispatch_create(g->log, g))
			{
			}
			~ReadableOwnerDevice() override
			{
				for (pl_tex& t : made)
					pl_tex_destroy(gpu, &t);
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
			}
			ReadableOwnerDevice(const ReadableOwnerDevice&) = delete;
			ReadableOwnerDevice& operator=(const ReadableOwnerDevice&) = delete;

			void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(gpu)); }
			void* OwnerDispatch() const override { return static_cast<void*>(dispatch); }
			uint64_t OwnerMaxSharedMemory() const override
			{
				return gpu != nullptr ? static_cast<uint64_t>(gpu->glsl.max_shmem_size) : uint64_t(0);
			}
			bool CreateOwnerTexture(const VpSkeleton::TexShape& shape, VpSkeleton::GpuMemoHandle& out, std::string& why) override
			{
				out = VpSkeleton::GpuMemoHandle();
				const pl_tex tex = backend.Create(shape);
				if (tex == nullptr)
				{
					why = backend.lastError;
					return false;
				}
				made.push_back(tex);
				out.resource = const_cast<void*>(static_cast<const void*>(tex));
				out.width = shape.w;
				out.height = shape.h;
				out.format = static_cast<uint32_t>(shape.fmt);
				out.bytes = VpSkeleton::ShapeBytes(shape);
				out.keepAlive = std::shared_ptr<void>(out.resource, [](void*) {});
				return true;
			}

			pl_gpu gpu;
			VpLaneProducts::GpuTexBackend backend;
			pl_dispatch dispatch;
			std::vector<pl_tex> made;
		};

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~TexGuard()
			{
				if (gpu != nullptr && tex != nullptr)
					pl_tex_destroy(gpu, &tex);
			}
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
		};

		struct SplitterGuard
		{
			pl_gpu gpu = nullptr;
			GrainSplit::Gpu::Splitter splitter;
			explicit SplitterGuard(pl_gpu g) : gpu(g) {}
			~SplitterGuard() { splitter.Release(gpu); }
			SplitterGuard(const SplitterGuard&) = delete;
			SplitterGuard& operator=(const SplitterGuard&) = delete;
		};

		struct DebanderGuard
		{
			pl_gpu gpu = nullptr;
			VpDebander::Module mod;
			explicit DebanderGuard(pl_gpu g) : gpu(g) {}
			~DebanderGuard() { mod.Release(gpu); }
			DebanderGuard(const DebanderGuard&) = delete;
			DebanderGuard& operator=(const DebanderGuard&) = delete;
		};

		struct TextureRestoreGuard
		{
			pl_gpu gpu = nullptr;
			TextureRestore::Module mod;
			explicit TextureRestoreGuard(pl_gpu g) : gpu(g) {}
			~TextureRestoreGuard() { mod.Release(gpu); }
			TextureRestoreGuard(const TextureRestoreGuard&) = delete;
			TextureRestoreGuard& operator=(const TextureRestoreGuard&) = delete;
		};

		// Synthetic 3-zone luma codes at exact bit depth (8, 10, or 12).
		std::vector<uint16_t> MakeSyntheticCodes(int w, int h, int bits, double sigma, uint32_t seed)
		{
			const double scale = GrainSplit::DepthScale(bits);
			const double texScale = bits == 8 ? 0.55 : scale;
			const double maxCode = static_cast<double>((1 << bits) - 1);
			std::vector<uint16_t> codes(static_cast<size_t>(w) * static_cast<size_t>(h));
			std::mt19937 rng(seed);
			std::normal_distribution<double> noise(0.0, sigma > 0.0 ? sigma : 1.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					double v = 0.0;
					if (x < w / 3)
					{
						v = 320.0 * scale;
					}
					else if (x < 2 * w / 3)
					{
						v = 360.0 * scale + texScale * (18.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 6.5)
							+ 12.0 * std::sin(2.0 * kPi * (x + y) / 9.0));
					}
					else
					{
						const double rx0 = 0.72 * w, rx1 = 0.92 * w, ry0 = 0.2 * h, ry1 = 0.8 * h;
						const double inX = 0.5 * (std::tanh((x - rx0) / 0.7) - std::tanh((x - rx1) / 0.7));
						const double inY = 0.5 * (std::tanh((y - ry0) / 0.7) - std::tanh((y - ry1) / 0.7));
						v = (300.0 + 240.0 * inX * inY + 80.0 * std::tanh((x * 0.6 + y * 0.8 - 0.70 * w) / 0.9)) * scale;
					}
					if (sigma > 0.0)
						v += noise(rng);
					const long q = std::lround((std::min)(maxCode, (std::max)(0.0, v)));
					codes[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = static_cast<uint16_t>(q);
				}
			}
			return codes;
		}

		GrainSplit::Plane CpuPlaneFromCodes(const std::vector<uint16_t>& codes, int w, int h)
		{
			GrainSplit::Plane p(w, h);
			for (size_t i = 0; i < codes.size(); ++i)
				p.v[i] = static_cast<double>(codes[i]);
			return p;
		}

		pl_tex UploadUnormLuma(pl_gpu gpu, const std::vector<uint16_t>& codes, int w, int h, int bits, int bitShiftOverride = -1)
		{
			if (bits == 8 && bitShiftOverride <= 0)
			{
				std::vector<uint8_t> data(codes.size());
				for (size_t i = 0; i < codes.size(); ++i)
					data[i] = static_cast<uint8_t>(codes[i] & 0xFFu);
				pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 8, 8, PL_FMT_CAP_SAMPLEABLE);
				Assert::IsNotNull(fmt, L"sampleable R8 UNORM format");
				pl_tex_params p{};
				p.w = w; p.h = h; p.format = fmt; p.sampleable = true; p.initial_data = data.data();
				pl_tex tex = pl_tex_create(gpu, &p);
				Assert::IsNotNull(tex, L"create R8 luma texture");
				return tex;
			}
			const int shift = bitShiftOverride >= 0 ? bitShiftOverride : (16 - bits);
			std::vector<uint16_t> data(codes.size());
			for (size_t i = 0; i < codes.size(); ++i)
				data[i] = static_cast<uint16_t>(codes[i] << shift);
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt, L"sampleable R16 UNORM format");
			pl_tex_params p{};
			p.w = w; p.h = h; p.format = fmt; p.sampleable = true; p.initial_data = data.data();
			pl_tex tex = pl_tex_create(gpu, &p);
			Assert::IsNotNull(tex, L"create R16 luma texture");
			return tex;
		}

		pl_tex UploadRg16(pl_gpu gpu, const std::vector<uint16_t>& cbCodes, const std::vector<uint16_t>& crCodes,
			int w, int h, int bitShift)
		{
			Assert::AreEqual(cbCodes.size(), crCodes.size());
			std::vector<uint16_t> interleaved(cbCodes.size() * 2u);
			for (size_t i = 0; i < cbCodes.size(); ++i)
			{
				interleaved[i * 2u + 0u] = static_cast<uint16_t>(cbCodes[i] << bitShift);
				interleaved[i * 2u + 1u] = static_cast<uint16_t>(crCodes[i] << bitShift);
			}
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(fmt, L"sampleable RG16 UNORM format");
			pl_tex_params p{};
			p.w = w; p.h = h; p.format = fmt; p.sampleable = true; p.initial_data = interleaved.data();
			pl_tex tex = pl_tex_create(gpu, &p);
			Assert::IsNotNull(tex, L"create RG16 chroma texture");
			return tex;
		}

		pl_tex UploadR32F(pl_gpu gpu, const std::vector<float>& vals, int w, int h)
		{
			pl_fmt fmt = pl_find_named_fmt(gpu, "r32f");
			Assert::IsNotNull(fmt, L"r32f format");
			pl_tex_params p{};
			p.w = w; p.h = h; p.format = fmt; p.sampleable = true; p.initial_data = vals.data();
			pl_tex tex = pl_tex_create(gpu, &p);
			Assert::IsNotNull(tex, L"create R32F texture");
			return tex;
		}

		// Downloads any sampleable texture as 4 floats per texel via a small RGBA32F compute copy.
		std::vector<float> DownloadRgba32F(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"source texture for RGBA32F download");
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = pl_find_named_fmt(gpu, "rgba32f");
			rp.host_readable = true;
			rp.storable = true;
			Assert::IsNotNull(rp.format, L"rgba32f readback format");
			TexGuard readable(gpu, pl_tex_create(gpu, &rp));
			Assert::IsNotNull(readable.tex, L"readable RGBA32F texture");
			const pl_shader_desc d[2] = { VpvGpu::Sampled("src", tex), VpvGpu::Storage("dst", readable.tex) };
			Assert::IsTrue(VpvGpu::Pass(dispatch, "wave_p3 test copy rgba32f", std::string(),
				"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y)\n"
				"    imageStore(dst, p, texelFetch(src, p, 0));\n",
				d, 2, nullptr, 0, (rp.w + 15) / 16, (rp.h + 15) / 16, 0),
				L"RGBA32F copy dispatch");
			pl_gpu_finish(gpu);
			std::vector<float> out(static_cast<size_t>(rp.w) * static_cast<size_t>(rp.h) * 4u, 0.0f);
			pl_tex_transfer_params tr{};
			tr.tex = readable.tex;
			tr.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &tr), L"RGBA32F download");
			return out;
		}

		std::vector<float> DownloadHostReadableFloat(pl_gpu gpu, pl_tex tex, int comps)
		{
			Assert::IsNotNull(tex, L"host-readable float texture");
			pl_gpu_finish(gpu);
			std::vector<float> out(static_cast<size_t>(tex->params.w) * static_cast<size_t>(tex->params.h) * static_cast<size_t>(comps), 0.0f);
			pl_tex_transfer_params tr{};
			tr.tex = tex;
			tr.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &tr), L"float texture download");
			return out;
		}

		double MaxAbsDiffChannels(const std::vector<float>& a, const std::vector<float>& b, int checkComps = 4)
		{
			Assert::AreEqual(a.size(), b.size(), L"buffer sizes match");
			double mx = 0.0;
			const size_t n = a.size() / 4u;
			for (size_t i = 0; i < n; ++i)
			{
				for (int c = 0; c < checkComps; ++c)
				{
					const float av = a[i * 4u + static_cast<size_t>(c)];
					const float bv = b[i * 4u + static_cast<size_t>(c)];
					Assert::IsTrue(std::isfinite(av) && std::isfinite(bv), L"non-finite value in GPU comparison");
					mx = (std::max)(mx, std::fabs(static_cast<double>(av) - static_cast<double>(bv)));
				}
			}
			return mx;
		}

		// Independent CPU GrainLevel single-frame reference at arbitrary (scale, B, bits).
		GrainLevel::Result ComputeCpuGrainLevelRef(const std::vector<uint16_t>& codes, int w, int h,
			double scale, int B, int bits, int& outBw, int& outBh)
		{
			GrainSplit::Params sp = GrainSplit::DefaultParams();
			sp.sourceBits = bits;
			const GrainSplit::Split split = GrainSplit::Compute(CpuPlaneFromCodes(codes, w, h), scale, B, sp);
			outBw = split.bw;
			outBh = split.bh;
			GrainLevel::Params lp;
			lp.split = sp;
			GrainLevel::Estimator est(lp);
			GrainLevel::Context ctx;
			ctx.engineOn = false;
			const GrainLevel::Result r = est.Step(split, ctx);
			Assert::IsTrue(r.mode == GrainLevel::Mode::SingleFrame, L"CPU GrainLevel single-frame mode");
			return r;
		}

		// No-cut deterministic scene reader for TextureRestore GPU vs CPU parity.
		bool NoCutSceneReader(uint64_t, FrameAnalysis::Scene& s)
		{
			s = FrameAnalysis::Scene();
			s.origin = FrameAnalysis::SceneOrigin::Vp;
			s.cut = false;
			s.fade = false;
			s.fadeKeep = 1.0f;
			s.confirmed = true;
			return true;
		}

		TextureRestoreModel::Image MakeTextureRestoreScene(int w, int h, uint32_t seed)
		{
			using TextureRestoreModel::Image;
			std::mt19937 rng(seed);
			std::uniform_real_distribution<double> u(0.0, 1.0);
			std::normal_distribution<double> n(0.0, 1.0);
			Image img(w, h, 480.0);
			for (int k = 0; k < 24; ++k)
			{
				const double cx = u(rng) * w, cy = u(rng) * h;
				const double r = 4.0 + 14.0 * u(rng);
				const double amp = -55.0 + 110.0 * u(rng);
				for (int y = (std::max)(0, static_cast<int>(cy - r) - 1); y < (std::min)(h, static_cast<int>(cy + r) + 2); ++y)
					for (int x = (std::max)(0, static_cast<int>(cx - r) - 1); x < (std::min)(w, static_cast<int>(cx + r) + 2); ++x)
						if (std::hypot(x - cx, y - cy) < r)
							img.at(x, y) += amp;
			}
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double tex = (x < w / 2)
						? (16.0 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 7.0)
							+ 10.0 * std::sin(2.0 * kPi * (x + y) / 11.0))
						: 0.0;
					const double g = 5.5 * n(rng);
					img.at(x, y) = (std::min)(940.0, (std::max)(64.0, std::round(img.at(x, y) + tex + g)));
				}
			return img;
		}

		// Coarse 8x8 block quantizer to simulate I->B compression loss for TextureRestore restoration.
		TextureRestoreModel::Image CoarseQuantize8x8(const TextureRestoreModel::Image& src, double q)
		{
			static double dct[8][8];
			static bool init = false;
			if (!init)
			{
				for (int u = 0; u < 8; ++u)
					for (int x = 0; x < 8; ++x)
						dct[u][x] = (u == 0 ? std::sqrt(1.0 / 8.0) : std::sqrt(2.0 / 8.0))
							* std::cos((2 * x + 1) * u * kPi / 16.0);
				init = true;
			}
			TextureRestoreModel::Image out = src;
			for (int by = 0; by + 8 <= src.h; by += 8)
				for (int bx = 0; bx + 8 <= src.w; bx += 8)
				{
					double tmp[8][8], co[8][8];
					for (int v = 0; v < 8; ++v)
						for (int x = 0; x < 8; ++x)
						{
							double acc = 0.0;
							for (int y = 0; y < 8; ++y) acc += dct[v][y] * src.at(bx + x, by + y);
							tmp[v][x] = acc;
						}
					for (int v = 0; v < 8; ++v)
						for (int u = 0; u < 8; ++u)
						{
							double acc = 0.0;
							for (int x = 0; x < 8; ++x) acc += dct[u][x] * tmp[v][x];
							if (u != 0 || v != 0)
							{
								const double a = std::floor(std::fabs(acc) / q + 1.0 / 6.0) * q;
								acc = acc < 0.0 ? -a : a;
							}
							co[v][u] = acc;
						}
					for (int v = 0; v < 8; ++v)
						for (int x = 0; x < 8; ++x)
						{
							double acc = 0.0;
							for (int u = 0; u < 8; ++u) acc += dct[u][x] * co[v][u];
							tmp[v][x] = acc;
						}
					for (int y = 0; y < 8; ++y)
						for (int x = 0; x < 8; ++x)
						{
							double acc = 0.0;
							for (int v = 0; v < 8; ++v) acc += dct[v][y] * tmp[v][x];
							out.at(bx + x, by + y) = (std::min)(1023.0, (std::max)(0.0, std::round(acc)));
						}
				}
			return out;
		}

		pl_tex UploadTextureRestoreImage(pl_gpu gpu, const TextureRestoreModel::Image& img)
		{
			std::vector<uint16_t> raw(img.v.size());
			for (size_t i = 0; i < img.v.size(); ++i)
			{
				const long c = (std::min)(1023L, (std::max)(0L, std::lround(img.v[i])));
				raw[i] = static_cast<uint16_t>(c << 6);
			}
			pl_tex_params p{};
			p.w = img.w; p.h = img.h;
			p.format = pl_find_named_fmt(gpu, "r16");
			p.sampleable = true;
			p.initial_data = raw.data();
			Assert::IsNotNull(p.format, L"r16 format");
			pl_tex tex = pl_tex_create(gpu, &p);
			Assert::IsNotNull(tex, L"create R16 luma texture for TextureRestore");
			return tex;
		}

		TextureRestoreModel::Image DownloadR16AsTenBitCodes(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"R16 output texture");
			const int w = tex->params.w, h = tex->params.h;
			const std::vector<float> rgba = DownloadRgba32F(gpu, dispatch, tex);
			TextureRestoreModel::Image img(w, h);
			for (size_t i = 0; i < img.v.size(); ++i)
				img.v[i] = static_cast<double>(rgba[i * 4u]) * (65535.0 / 64.0);
			return img;
		}

		pl_frame MakeLumaPlFrame(pl_tex tex, int sampleDepth, int colorDepth, int bitShift,
			enum pl_color_levels levels = PL_COLOR_LEVELS_LIMITED, pl_rect2df crop = {})
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = tex;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			f.repr.sys = PL_COLOR_SYSTEM_BT_709;
			f.repr.levels = levels;
			f.repr.bits.sample_depth = sampleDepth;
			f.repr.bits.color_depth = colorDepth;
			f.repr.bits.bit_shift = bitShift;
			f.color = pl_color_space_bt709;
			f.crop = crop;
			return f;
		}
	} // anonymous namespace

	// =========================================================================
	// Pure CPU Contract Tests (no GPU word in class/method names, zero GPU fixtures)
	// =========================================================================
	TEST_CLASS(WaveP3GrainContractTests)
	{
	public:
		TEST_METHOD(GrainLevelScaleForHeightMatchesBlockLadder)
		{
			namespace L = GrainSplit::LevelGpu;
			const int unitHeights[] = { 143, 480, 720, 768, 1080, 1440 };
			for (int h : unitHeights)
			{
				Assert::AreEqual(1.0, L::ScaleForHeight(h), 1e-12,
					Wide("ScaleForHeight(" + std::to_string(h) + ") must be 1.0").c_str());
				Assert::AreEqual(16, GrainSplit::Gpu::BlockFor(L::ScaleForHeight(h)),
					Wide("BlockFor(ScaleForHeight(" + std::to_string(h) + ")) must be 16").c_str());
			}
			Assert::AreEqual(2.0, L::ScaleForHeight(1536), 1e-12, L"1536 lines (> 1440) maps to scale 2.0");
			Assert::AreEqual(2.0, L::ScaleForHeight(2160), 1e-12, L"4K (2160 lines) must map to scale 2.0");
			Assert::AreEqual(32, GrainSplit::Gpu::BlockFor(L::ScaleForHeight(2160)), L"4K block size must be 32");
			Assert::AreEqual(4.0, L::ScaleForHeight(4320), 1e-12, L"8K (4320 lines) must map to scale 4.0");
			Assert::AreEqual(64, GrainSplit::Gpu::BlockFor(L::ScaleForHeight(4320)), L"8K block size must be 64");

			// Negative control (Rule 3): 4K must NOT remain pinned at 1.0 (which forced duplicate 4K P10 splits).
			Assert::IsTrue(L::ScaleForHeight(2160) > 1.5, L"negative control: 4K scale strictly exceeds 1.0");
		}

		TEST_METHOD(GrainLevelHeaderUniformsAreCropInvariant)
		{
			namespace L = GrainSplit::LevelGpu;
			GrainSplit::Gpu::Frame f{};
			f.w = 1920;
			f.h = 1080;
			f.B = 16;
			f.bw = 120;
			f.bh = 68;
			f.codeUnit = 64.0 / 65535.0;
			f.storage = GrainSplit::Storage::Full;

			const std::string hdrFullA = L::HeaderGlslUniforms(f);
			const std::string hdrFullB = L::HeaderGlslUniforms(f);
			Assert::AreEqual(hdrFullA, hdrFullB, L"HeaderGlslUniforms is deterministic and crop-independent");
			Assert::IsTrue(hdrFullA.find("#define GV_AX0") == std::string::npos
				&& hdrFullA.find("#define GV_AY0") == std::string::npos
				&& hdrFullA.find("#define GV_AX1") == std::string::npos
				&& hdrFullA.find("#define GV_AY1") == std::string::npos,
				L"HeaderGlslUniforms must NOT bake hardcoded GV_AX0..GV_AY1 crop coordinates into shader text");

			const std::string bodyUniform = L::kBodyGlslUniforms ? std::string(L::kBodyGlslUniforms) : std::string();
			Assert::IsFalse(bodyUniform.empty(), L"kBodyGlslUniforms must be non-empty");
			const std::string combined = hdrFullA + bodyUniform;
			Assert::IsTrue(combined.find("gv_active_rect") != std::string::npos,
				L"uniform shader (HeaderGlslUniforms + kBodyGlslUniforms) must use gv_active_rect");
			Assert::IsTrue(combined.find("gv_n_scale") != std::string::npos,
				L"uniform shader (HeaderGlslUniforms + kBodyGlslUniforms) must use gv_n_scale for Q6 scaling");

			// Compact storage variant also remains crop-invariant with zero hardcoded GV_AX0..GV_AY1.
			f.storage = GrainSplit::Storage::Compact;
			const std::string hdrCompact = L::HeaderGlslUniforms(f);
			Assert::IsTrue(hdrCompact.find("#define GV_AX0") == std::string::npos
				&& hdrCompact.find("#define GV_AY0") == std::string::npos,
				L"Compact HeaderGlslUniforms must also omit hardcoded crop coordinates");
			Assert::AreNotEqual(hdrFullA, hdrCompact, L"Full vs Compact storage still selects distinct ViewGlsl");

			// Same-input negative control (Rule 3): legacy HeaderGlsl(f, crop) bakes crop coordinates into
			// the shader string, causing two crops separated by 2 px to produce different shader headers (recompiles).
			f.storage = GrainSplit::Storage::Full;
			const std::string legacyCropA = L::HeaderGlsl(f, 0, 32, 1920, 1048);
			const std::string legacyCropB = L::HeaderGlsl(f, 0, 34, 1920, 1046);
			Assert::AreNotEqual(legacyCropA, legacyCropB,
				L"negative control: legacy HeaderGlsl(frame, cropA) != HeaderGlsl(frame, cropB) forces recompiles");
		}

		TEST_METHOD(ChromaPairVariantAndReserveContracts)
		{
			namespace G = GrainSplit::Gpu;
			Assert::AreEqual(uint16_t(1u), G::kChromaPairParam, L"kChromaPairParam must equal 1");
			Assert::IsTrue((G::VariantOwner::ChromaServedAxes() & VpSkeleton::VariantKey::kAxisParam0) != 0u,
				L"ChromaServedAxes must declare kAxisParam0 for packed CbCr pair keys");

			const VpSkeleton::VariantKey pk1080 = G::ChromaPairVariantFor(960, 540, 1.0, 10);
			Assert::AreEqual(uint8_t(1u), pk1080.plane, L"ChromaPairVariantFor sets plane == 1");
			Assert::AreEqual(G::kChromaPairParam, pk1080.param0, L"ChromaPairVariantFor sets param0 == kChromaPairParam");
			Assert::AreEqual(uint32_t(960u), pk1080.width);
			Assert::AreEqual(uint32_t(540u), pk1080.height);
			Assert::AreEqual(uint8_t(10u), pk1080.codeUnit);

			const auto pairShapes1080 = G::ContextShapesOfPair(960, 540, G::BlockFor(1.0), GrainSplit::DefaultParams());
			Assert::IsTrue(pairShapes1080.Valid(), L"ContextShapesOfPair(960x540, B=16) must be valid");
			Assert::IsTrue(pairShapes1080.Bytes() > uint64_t(0), L"ContextShapesOfPair bytes > 0");
			Assert::AreEqual(pairShapes1080.Bytes(), G::VariantOwner::ChromaReserveFor(pk1080),
				L"ChromaReserveFor(ChromaPairVariantFor) must equal ContextShapesOfPair().Bytes()");

			const VpSkeleton::VariantKey pk4k = G::ChromaPairVariantFor(1920, 1080, 2.0, 10);
			const auto pairShapes4k = G::ContextShapesOfPair(1920, 1080, G::BlockFor(2.0), GrainSplit::DefaultParams());
			Assert::IsTrue(pairShapes4k.Valid() && pairShapes4k.Bytes() > pairShapes1080.Bytes(),
				L"4K pair reserve is valid and strictly larger than 1080p");
			Assert::AreEqual(pairShapes4k.Bytes(), G::VariantOwner::ChromaReserveFor(pk4k));

			// Negative controls (Rule 3): invalid planes, unknown param0, mismatched plane on pair key, unrepresentable scale.
			Assert::AreEqual(uint64_t(0), G::VariantOwner::ChromaReserveFor(G::ChromaVariantFor(0, 960, 540, 1.0, 10)),
				L"negative control: plane 0 returns 0 reserve");
			Assert::AreEqual(uint64_t(0), G::VariantOwner::ChromaReserveFor(G::ChromaVariantFor(3, 960, 540, 1.0, 10)),
				L"negative control: plane 3 returns 0 reserve");

			VpSkeleton::VariantKey unknownParam = pk1080;
			unknownParam.param0 = 2u;
			Assert::AreEqual(uint64_t(0), G::VariantOwner::ChromaReserveFor(unknownParam),
				L"negative control: unknown param0 == 2 returns 0 reserve");

			VpSkeleton::VariantKey wrongPairPlane = pk1080;
			wrongPairPlane.plane = 2u;
			Assert::AreEqual(uint64_t(0), G::VariantOwner::ChromaReserveFor(wrongPairPlane),
				L"negative control: pair param0=1 on plane 2 returns 0 reserve");

			Assert::AreEqual(uint64_t(0), G::VariantOwner::ChromaReserveFor(G::ChromaPairVariantFor(960, 540, 1.3, 10)),
				L"negative control: non-eighth scale returns 0 reserve");
			Assert::AreEqual(uint64_t(0), G::VariantOwner::ChromaReserveFor(G::ChromaPairVariantFor(0, 540, 1.0, 10)),
				L"negative control: zero width returns 0 reserve");
		}

		// P6-GRAIN-TESTS item 3 (FP M-12): FullShaderFingerprintLockedAgainstDrift (a duplicate FullShaderFingerprint() pin with
		// no in-test check, re-pinned from new output in 1c55a58a3) was removed; the one pin is
		// GrainSplitV3GpuTests::V3PinnedPassTextMatchesCpuLawWithinDerivedFp32Bound, backed there by CPU-law parity.
	};

	// =========================================================================
	// GPU WARP Parity, Dispatch-Count & Negative-Control Tests
	// =========================================================================
	TEST_CLASS(WaveP3GpuParityTests)
	{
	public:
		// P3-OPPORTUNITY-1a: 4K-tier height (> 1440, e.g. 256x1536 => BlockSizeFor == 32, scale == 2.0)
		// reuses the bound Lane P10 slot with ZERO VariantOwner computes and matches CPU GrainLevel at B=32.
		// Negative control: unbound memo invokes VariantOwner::Computes() == 1 on the exact same input.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainLevel4kScale2ReusesLaneSlotAndMatchesCpuRef)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainLevel4kScale2ReusesLaneSlotAndMatchesCpuRef)
		{
			using namespace VpSkeleton;
			namespace G = GrainSplit::Gpu;
			namespace L = GrainSplit::LevelGpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 256, H = 1536;
			Assert::AreEqual(32, RegionEvidence::BlockSizeFor(H), L"precondition: H=1536 uses 4K block size 32");
			Assert::AreEqual(2.0, L::ScaleForHeight(H), 1e-12, L"precondition: H=1536 uses scale 2.0");

			const std::vector<uint16_t> codes = MakeSyntheticCodes(W, H, 10, 2.2, 7101u);
			TexGuard lumaTex(gpu, UploadUnormLuma(gpu, codes, W, H, 10));

			int cpuBw = 0, cpuBh = 0;
			const GrainLevel::Result cpuRef = ComputeCpuGrainLevelRef(codes, W, H, 2.0, 32, 10, cpuBw, cpuBh);
			Assert::AreEqual(W / 32, cpuBw);
			Assert::AreEqual(H / 32, cpuBh);

			// Precompute the Lane P10 GPU slot at scale=2.0, B=32 (exact lane geometry).
			const uint64_t seq = 701u;
			const double cu10 = 64.0 / 65535.0;
			SplitterGuard laneSplitter(gpu);
			G::Options laneOpt;
			laneOpt.seq = seq;
			laneOpt.storage = GrainSplit::Storage::Full;
			Assert::IsTrue(laneSplitter.splitter.Compute(gpu, dev.dispatch, lumaTex.tex, 0, cu10, 2.0, 32,
				GrainSplit::DefaultParams(), laneOpt), Wide(laneSplitter.splitter.LastError()).c_str());
			auto laneFrame = std::make_shared<G::Frame>(laneSplitter.splitter.Out());

			auto runScenario = [&](bool bindLane, uint64_t& outOwnerComputes, int& outLaneHits,
				int& outBlockPx, std::vector<float>& outRgba) {
				ReadableOwnerDevice ownerDev(gpu);
				SkeletonMemo memo;
				int hostTag = 0;
				struct ScopeClean {
					SkeletonMemo& m;
					const void* h;
					~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
				} clean{ memo, &hostTag };

				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 30);
				memo.SetGpuDevice(&ownerDev);
				Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
					== SkeletonMemo::Registration::Registered);

				G::VariantOwner variantOwner;
				Assert::IsTrue(variantOwner.Register(memo, W, H) == SkeletonMemo::Registration::Registered);
				auto counters = std::make_shared<L::Counters>();
				Dims lumaDims; lumaDims.width = static_cast<uint32_t>(W); lumaDims.height = static_cast<uint32_t>(H);
				Assert::IsTrue(memo.RegisterOwnerFill(kP10gGrainLevel, AcquireForm::Gpu, L::kOwnerUnit,
					L::MakeOwnerFill(L::ReserveBytes(lumaDims), counters)) == SkeletonMemo::Registration::Registered);

				outLaneHits = 0;
				int laneTok = 0, texSetTag = 0x7010;
				const VariantKey laneKey = G::VariantFor(W, H, 2.0, 10);
				if (bindLane)
				{
					LaneSlotSource lsrc;
					lsrc.token = &laneTok;
					lsrc.read = [laneFrame, &outLaneHits, &texSetTag, seq, W, H](
						ProductId id, uint64_t s, AcquireForm form, LaneSlotSource::Read* r) -> LaneSlotSource::State {
						if (id != kP10GrainSplit || form != AcquireForm::Gpu)
							return LaneSlotSource::State::NotLaneProduct;
						if (s != seq)
							return LaneSlotSource::State::Absent;
						++outLaneHits;
						r->gpu.resource = static_cast<void*>(laneFrame.get());
						r->gpu.textureSet = &texSetTag;
						r->gpu.keepAlive = laneFrame;
						r->gpu.width = static_cast<uint32_t>(W);
						r->gpu.height = static_cast<uint32_t>(H);
						r->gpu.seq = s;
						return LaneSlotSource::State::Present;
					};
					lsrc.matchesVariant = [laneKey](ProductId id, VariantKey v) -> bool {
						return id == kP10GrainSplit && v == laneKey;
					};
					memo.BindLane(std::move(lsrc), {});
				}

				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 1;
				set.tex[0] = lumaTex.tex;
				set.components[0] = 1;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = PL_COLOR_LEVELS_LIMITED;
				set.repr.bits.sample_depth = 16;
				set.repr.bits.color_depth = 10;
				set.repr.bits.bit_shift = 6;
				set.origin = "wave p3 4k scale=2 lane reuse";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

				const AcquireResult res = memo.Acquire(kP10gGrainLevel, seq, AcquireForm::Gpu);
				Assert::IsTrue(res.Ok(), Wide("kP10gGrainLevel failed: " + memo.LastCause(kP10gGrainLevel)).c_str());
				const L::GrainLevelFacts* facts = L::FactsOf(res);
				Assert::IsNotNull(facts, L"P10gFacts attached");
				Assert::AreEqual(10, facts->sourceBits);
				outBlockPx = facts->blockPx;
				outOwnerComputes = variantOwner.Computes();
				outRgba = DownloadHostReadableFloat(gpu, static_cast<pl_tex>(res.gpu.resource), 4);
				if (bindLane)
					memo.UnbindLane(&laneTok);
			};

			uint64_t laneOwnerComputes = 999u, noLaneOwnerComputes = 999u;
			int laneHits = 0, noLaneHits = 0, blockPxLane = 0, blockPxNoLane = 0;
			std::vector<float> rgbaLane, rgbaNoLane;
			runScenario(true, laneOwnerComputes, laneHits, blockPxLane, rgbaLane);
			runScenario(false, noLaneOwnerComputes, noLaneHits, blockPxNoLane, rgbaNoLane);

			Assert::AreEqual(32, blockPxLane, L"Lane-bound kP10gGrainLevel must report blockPx == 32 at H=1536");
			Assert::AreEqual(uint64_t(0), laneOwnerComputes, L"P3-OPPORTUNITY-1a: ZERO duplicate VariantOwner splits when Lane P10 is bound");
			Assert::AreEqual(1, laneHits, L"Lane P10 slot hit exactly once");

			// Same-input negative control (Rule 3): without Lane bound, VariantOwner runs 1 full split.
			Assert::AreEqual(32, blockPxNoLane, L"negative control: unbound kP10gGrainLevel also uses blockPx == 32");
			Assert::AreEqual(uint64_t(1), noLaneOwnerComputes, L"negative control: unbound memo runs VariantOwner once");

			// Numeric parity vs independent CPU GrainLevel reference at B=32, scale=2.0.
			const size_t nBlocks = static_cast<size_t>(cpuBw) * static_cast<size_t>(cpuBh);
			Assert::AreEqual(nBlocks * 4u, rgbaLane.size());
			Assert::AreEqual(rgbaLane.size(), rgbaNoLane.size());
			double worstN = 0.0, worstRet = 0.0, worstDiffLaneVsNoLane = 0.0;
			for (size_t i = 0; i < nBlocks; ++i)
			{
				const double denom = (std::max)(cpuRef.Nb[i], 1e-2);
				worstN = (std::max)(worstN, std::fabs(static_cast<double>(rgbaLane[i * 4u + 0u]) - cpuRef.Nb[i]) / denom);
				worstRet = (std::max)(worstRet, std::fabs(static_cast<double>(rgbaLane[i * 4u + 2u]) - cpuRef.retained[i]) / denom);
				Assert::AreEqual(0.0f, rgbaLane[i * 4u + 1u], L"coherence gate g == 0.0 in single-frame law");
				Assert::AreEqual(-1.0f, rgbaLane[i * 4u + 3u], L"rho1 == -1.0 when unmeasured");
				for (size_t c = 0; c < 4u; ++c)
					worstDiffLaneVsNoLane = (std::max)(worstDiffLaneVsNoLane,
						std::fabs(static_cast<double>(rgbaLane[i * 4u + c]) - static_cast<double>(rgbaNoLane[i * 4u + c])));
			}
			Assert::IsTrue(worstN <= 1e-3, Wide("4K scale=2.0 N_b rel err: " + std::to_string(worstN)).c_str());
			Assert::IsTrue(worstRet <= 1e-2, Wide("4K scale=2.0 retained rel err: " + std::to_string(worstRet)).c_str());
			Assert::IsTrue(worstDiffLaneVsNoLane <= 1e-4, L"Lane-reused and VariantOwner-computed P10g match");
		}

		// REP-06a: Crop-uniform GPU parity on odd letterboxed 257x179 frame, shifted crop by 2 px on next seq,
		// and negative control proving omitting crop collapses active border N_b toward 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainLevelCropUniformParityAndShiftNoBleed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainLevelCropUniformParityAndShiftNoBleed)
		{
			using namespace VpSkeleton;
			namespace G = GrainSplit::Gpu;
			namespace L = GrainSplit::LevelGpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 257, H = 179;
			const double sigma = 4.0;
			const double floorNb = 0.25 * sigma * sigma;
			const double collapseNb = 0.10 * sigma * sigma;

			auto makeLetterboxed = [&](int barPx, uint32_t seed) {
				std::vector<uint16_t> codes = MakeSyntheticCodes(W, H, 10, sigma, seed);
				for (int y = 0; y < H; ++y)
					if (y < barPx || y >= H - barPx)
						for (int x = 0; x < W; ++x)
							codes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = 64u;
				return codes;
			};

			const std::vector<uint16_t> codes32 = makeLetterboxed(32, 7201u);
			const std::vector<uint16_t> codes34 = makeLetterboxed(34, 7202u);
			TexGuard tex32(gpu, UploadUnormLuma(gpu, codes32, W, H, 10));
			TexGuard tex34(gpu, UploadUnormLuma(gpu, codes34, W, H, 10));

			ReadableOwnerDevice ownerDev(gpu);
			SkeletonMemo memo;
			int hostTag = 0;
			struct ScopeClean {
				SkeletonMemo& m;
				const void* h;
				~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
			} clean{ memo, &hostTag };

			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 30);
			memo.SetGpuDevice(&ownerDev);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);

			G::VariantOwner variantOwner;
			Assert::IsTrue(variantOwner.Register(memo, W, H) == SkeletonMemo::Registration::Registered);
			auto counters = std::make_shared<L::Counters>();
			Dims lumaDims; lumaDims.width = static_cast<uint32_t>(W); lumaDims.height = static_cast<uint32_t>(H);
			Assert::IsTrue(memo.RegisterOwnerFill(kP10gGrainLevel, AcquireForm::Gpu, L::kOwnerUnit,
				L::MakeOwnerFill(L::ReserveBytes(lumaDims), counters)) == SkeletonMemo::Registration::Registered);

			auto runCrop = [&](uint64_t seq, pl_tex tex, pl_rect2df crop) -> std::vector<float> {
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 1;
				set.tex[0] = tex;
				set.components[0] = 1;
				set.crop = crop;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = PL_COLOR_LEVELS_LIMITED;
				set.repr.bits.sample_depth = 16;
				set.repr.bits.color_depth = 10;
				set.repr.bits.bit_shift = 6;
				set.origin = "wave p3 crop-uniform parity";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));
				const AcquireResult r = memo.Acquire(kP10gGrainLevel, seq, AcquireForm::Gpu);
				Assert::IsTrue(r.Ok(), Wide("P10g crop acquire failed: " + memo.LastCause(kP10gGrainLevel)).c_str());
				const std::vector<float> out = DownloadHostReadableFloat(gpu, static_cast<pl_tex>(r.gpu.resource), 4);
				memo.OnSeal(seq);
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				return out;
			};

			const std::vector<float> gpuCrop32 = runCrop(711u, tex32.tex, pl_rect2df{ 0.0f, 32.0f, float(W), float(H - 32) });
			const std::vector<float> gpuCrop34 = runCrop(712u, tex34.tex, pl_rect2df{ 0.0f, 34.0f, float(W), float(H - 34) });
			const std::vector<float> gpuUncropped = runCrop(713u, tex32.tex, pl_rect2df{});

			const int bw = (W + 15) / 16;   // 17
			const int bh = (H + 15) / 16;   // 12
			const int crop32Bh = ((H - 64) + 15) / 16;   // 8 (B2 rect-anchored active grid)
			const int crop34Bh = ((H - 68) + 15) / 16;   // 7 (B2 rect-anchored active grid)
			Assert::AreEqual(static_cast<size_t>(bw) * static_cast<size_t>(crop32Bh) * 4u, gpuCrop32.size());
			Assert::AreEqual(static_cast<size_t>(bw) * static_cast<size_t>(crop34Bh) * 4u, gpuCrop34.size());
			Assert::AreEqual(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u, gpuUncropped.size());

			// Independent CPU cropped reference on the active sub-image [0, W) x [32, H-32) and [34, H-34).
			auto checkActiveCpuRef = [&](const std::vector<uint16_t>& fullCodes, int barPx, const std::vector<float>& gpuOut, const char* tag) {
				const int actH = H - 2 * barPx;
				std::vector<uint16_t> actCodes(static_cast<size_t>(W) * static_cast<size_t>(actH));
				for (int y = 0; y < actH; ++y)
					std::memcpy(&actCodes[static_cast<size_t>(y) * static_cast<size_t>(W)],
						&fullCodes[static_cast<size_t>(y + barPx) * static_cast<size_t>(W)],
						static_cast<size_t>(W) * sizeof(uint16_t));
				int refBw = 0, refBh = 0;
				const GrainLevel::Result ref = ComputeCpuGrainLevelRef(actCodes, W, actH, 1.0, 16, 10, refBw, refBh);
				Assert::AreEqual(static_cast<size_t>(refBw) * static_cast<size_t>(refBh) * 4u, gpuOut.size(),
					Wide(std::string(tag) + ": B2 rect-anchored P10g grid matches active sub-image block dimensions").c_str());

				// Top active border row (by = 0 in the B2 rect-anchored grid: covers y in [barPx, barPx+16)) must preserve planted grain floor.
				for (int bx = 0; bx < bw; ++bx)
				{
					const size_t idxTop = static_cast<size_t>(bx) * 4u;
					Assert::IsTrue(gpuOut[idxTop] >= floorNb,
						Wide(std::string(tag) + ": top active border block row must preserve planted grain N_b").c_str());
					Assert::AreEqual(0.0f, gpuOut[idxTop + 1u], L"g == 0.0");
					Assert::AreEqual(-1.0f, gpuOut[idxTop + 3u], L"rho1 == -1.0");
				}
				// Interior active blocks match independent CPU reference tightly (exact on barPx == 32 where block grid aligns!).
				if (barPx % 16 == 0)
				{
					double worstN = 0.0, worstRet = 0.0;
					for (int by = 0; by < refBh; ++by)
					{
						for (int bx = 0; bx < refBw; ++bx)
						{
							const size_t ri = static_cast<size_t>(by) * static_cast<size_t>(refBw) + static_cast<size_t>(bx);
							const size_t gi = ri * 4u;
							const double denom = (std::max)(ref.Nb[ri], 1e-2);
							worstN = (std::max)(worstN, std::fabs(static_cast<double>(gpuOut[gi]) - ref.Nb[ri]) / denom);
							worstRet = (std::max)(worstRet, std::fabs(static_cast<double>(gpuOut[gi + 2u]) - ref.retained[ri]) / denom);
						}
					}
					Assert::IsTrue(worstN <= 1e-3, Wide(std::string(tag) + ": aligned active N_b rel err=" + std::to_string(worstN)).c_str());
					Assert::IsTrue(worstRet <= 1e-2, Wide(std::string(tag) + ": aligned active retained rel err=" + std::to_string(worstRet)).c_str());
				}
				else
				{
					// Shifted crop (barPx=34): interior row by=2 of the rect-anchored grid stays consistent with CPU active mean N_b.
					double gpuSum = 0.0, refSum = 0.0;
					for (int bx = 0; bx < bw; ++bx)
						gpuSum += static_cast<double>(gpuOut[(static_cast<size_t>(2) * static_cast<size_t>(bw) + static_cast<size_t>(bx)) * 4u]);
					for (int bx = 0; bx < refBw; ++bx)
						refSum += ref.Nb[static_cast<size_t>(2) * static_cast<size_t>(refBw) + static_cast<size_t>(bx)];
					const double gpuMean = gpuSum / static_cast<double>(bw);
					const double refMean = refSum / static_cast<double>(refBw);
					Assert::IsTrue(std::fabs(gpuMean - refMean) / (std::max)(refMean, 1e-2) <= 0.15,
						Wide(std::string(tag) + ": shifted crop interior N_b tracks CPU cropped reference").c_str());
				}
			};

			checkActiveCpuRef(codes32, 32, gpuCrop32, "crop32");
			checkActiveCpuRef(codes34, 34, gpuCrop34, "crop34_shifted");

			// Same-input negative control (Rule 3): omitting crop on the exact same letterboxed texture collapses top active row by=2 N_b!
			for (int bx = 0; bx < bw; ++bx)
			{
				const size_t idxTop = (static_cast<size_t>(2) * static_cast<size_t>(bw) + static_cast<size_t>(bx)) * 4u;
				Assert::IsTrue(gpuUncropped[idxTop] < collapseNb,
					L"negative control: omitting crop collapses top active border row N_b below 0.10 * sigma^2");
			}
		}

		// P3-OPPORTUNITY-1b: 12-bit MSB-aligned R16 (bit_shift=4) and 8-bit R8 (bit_shift=0) limited-range
		// luma frames reuse the Q6 10-bit Lane P10 slot (AcquireSource::LaneSlot, VariantOwner::Computes() == 0)
		// in BOTH GrainLevelGpu and VpDebander with numeric parity vs native VariantOwner compute.
		// Negative controls: LSB-aligned 10-bit R16 (bit_shift=0) and float R32F MUST NOT silently reuse Q6 LaneSlot!
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneQ6DepthScaledReuseFor8BitAnd12BitWithNegativeControls)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneQ6DepthScaledReuseFor8BitAnd12BitWithNegativeControls)
		{
			using namespace VpSkeleton;
			namespace G = GrainSplit::Gpu;
			namespace L = GrainSplit::LevelGpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 128, H = 96;
			const double q6Cu = 64.0 / 65535.0;

			// Shared coherent P11 structure-tensor view (jxx=100, jyy=1, jxy=0, lap_e=0 -> coh ~ 0.98 >> 0.5,
			// along = (0, 1)) so VpDebander's coherent `ra` contour path executes and catches any -1/257 DC bias!
			const RegionEvidence::Grid p11Grid = RegionEvidence::MakeGrid(W, H, RegionEvidence::BlockSizeFor(H));
			const size_t p11Count = static_cast<size_t>(p11Grid.gw) * static_cast<size_t>(p11Grid.gh);
			std::vector<float> p11Coh(p11Count * 4u, 0.0f);
			for (size_t i = 0; i < p11Count; ++i)
			{
				p11Coh[i * 4u + 0u] = 100.0f;   // jxx (strong horizontal gradient -> vertical contour `along=(0,1)`)
				p11Coh[i * 4u + 1u] = 1.0f;     // jyy
				p11Coh[i * 4u + 2u] = 0.0f;     // jxy
				p11Coh[i * 4u + 3u] = 0.0f;     // lap_e (no texture damping of thr_local)
			}
			pl_tex_params s1p{};
			s1p.w = p11Grid.gw; s1p.h = p11Grid.gh; s1p.format = pl_find_named_fmt(gpu, "rgba32f");
			s1p.sampleable = true; s1p.initial_data = p11Coh.data();
			TexGuard p11Tex(gpu, pl_tex_create(gpu, &s1p));
			Assert::IsNotNull(p11Tex.tex);

			auto registerP11 = [&](SkeletonMemo& memo) {
				OwnerFill f;
				f.view = true;
				f.frameScoped = true;
				f.fill = [tex = p11Tex.tex, gw = p11Grid.gw, gh = p11Grid.gh](
					const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& o) {
					o.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
					o.gpu.view = const_cast<void*>(static_cast<const void*>(tex));
					o.gpu.width = static_cast<uint32_t>(gw);
					o.gpu.height = static_cast<uint32_t>(gh);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Gpu,
					SkeletonMemo::OwnerUnitOf(kP11RegionBlockStats), std::move(f)) == SkeletonMemo::Registration::Registered);
			};

			// Test BOTH 12-bit MSB-aligned R16 (bit_shift=4) and 8-bit R8 (bit_shift=0) with tight tolerances.
			struct DepthCase { const char* name; int bits; int sampleDepth; int bitShift; double grainRelTol; double debandMaxErr; };
			const DepthCase cases[] = {
				{ "12bit_r16_msb", 12, 16, 4, 2e-3, 1.5e-4 },
				{ "8bit_r8",        8,  8, 0, 2e-3, 2.0e-3 },
			};

			for (const DepthCase& dc : cases)
			{
				// Build synthetic codes with bright studio-white (v ~ 224-235 in 8-bit, scaled by DepthScale)
				// vertical-stripe smooth ramp in the left third (constant along Y matching J=(100,1,0) `along=(0,1)`
				// so VpDebander's coherent `ra` contour path fires at full white and catches any -1/257 DC bias),
				// plus sinusoidal texture & fine grain in the remaining thirds.
				std::vector<uint16_t> codes = MakeSyntheticCodes(W, H, dc.bits, 1.8 * GrainSplit::DepthScale(dc.bits),
					static_cast<uint32_t>(7300 + dc.bits));
				const double scaleFrom8 = 4.0 * GrainSplit::DepthScale(dc.bits);
				const long maxCode = (1L << dc.bits) - 1L;
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W / 3; ++x)
					{
						// Gentle 1-code/4px studio-white smooth ramp (224..234 in 8-bit, constant vertically).
						const double v8 = 224.0 + static_cast<double>(x / 4);
						const long q = std::lround((std::min)(static_cast<double>(maxCode), (std::max)(0.0, v8 * scaleFrom8)));
						codes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = static_cast<uint16_t>(q);
					}
				}
				TexGuard tex(gpu, UploadUnormLuma(gpu, codes, W, H, dc.bits, dc.bitShift));
				// TRUE Lane R16_UNORM tap: SkeletonModule rejects R8_UNORM so 8-bit limited-range YUV enters
				// the Lane R16_UNORM tap via CPU UploadTapRows as (codes[i] << 8) = 256*v/65535 (exact y_Q6 = 4*v),
				// while the consumer plane offered via P13 / pl_frame stays R8_UNORM (v/255 = 257*v/65535)!
				TexGuard laneTapTex(gpu, (dc.bits == 8 && dc.bitShift == 0)
					? UploadUnormLuma(gpu, codes, W, H, 8, 8)
					: nullptr);
				pl_tex q6SrcTex = laneTapTex.tex ? laneTapTex.tex : tex.tex;
				const uint64_t seq = static_cast<uint64_t>(730 + dc.bits);

				// Produce the Q6 10-bit Lane P10 slot on the true R16_UNORM tap (matching LaneGpuGrainKernel's Q6 law).
				SplitterGuard q6Split(gpu);
				G::Options q6Opt;
				q6Opt.seq = seq;
				q6Opt.storage = GrainSplit::Storage::Full;
				GrainSplit::Params q6Law = GrainSplit::DefaultParams();
				q6Law.sourceBits = 10;
				Assert::IsTrue(q6Split.splitter.Compute(gpu, dev.dispatch, q6SrcTex, 0, q6Cu, 1.0, 16, q6Law, q6Opt),
					Wide(q6Split.splitter.LastError()).c_str());
				auto q6Frame = std::make_shared<G::Frame>(q6Split.splitter.Out());

				auto runBothConsumers = [&](bool withLane, uint64_t& ownerComputes, std::vector<float>& outP10g,
					std::vector<float>& outDeband, unsigned long long& debandHits, unsigned long long& debandFallbacks) {
					ReadableOwnerDevice ownerDev(gpu);
					SkeletonMemo memo;
					int hostTag = 0;
					struct ScopeClean {
						SkeletonMemo& m; const void* h;
						~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
					} clean{ memo, &hostTag };

					memo.SetHost(&hostTag);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 30);
					memo.SetGpuDevice(&ownerDev);
					Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
						Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
						== SkeletonMemo::Registration::Registered);
					registerP11(memo);

					G::VariantOwner variantOwner;
					Assert::IsTrue(variantOwner.Register(memo, W, H) == SkeletonMemo::Registration::Registered);
					auto counters = std::make_shared<L::Counters>();
					Dims lumaDims; lumaDims.width = static_cast<uint32_t>(W); lumaDims.height = static_cast<uint32_t>(H);
					Assert::IsTrue(memo.RegisterOwnerFill(kP10gGrainLevel, AcquireForm::Gpu, L::kOwnerUnit,
						L::MakeOwnerFill(L::ReserveBytes(lumaDims), counters)) == SkeletonMemo::Registration::Registered);

					int laneTok = 0, texSetTag = 0x7301;
					if (withLane)
					{
						LaneSlotSource lsrc;
						lsrc.token = &laneTok;
						lsrc.read = [q6Frame, &texSetTag, seq, W, H](
							ProductId id, uint64_t s, AcquireForm form, LaneSlotSource::Read* r) -> LaneSlotSource::State {
							if (id != kP10GrainSplit || form != AcquireForm::Gpu)
								return LaneSlotSource::State::NotLaneProduct;
							if (s != seq)
								return LaneSlotSource::State::Absent;
							r->gpu.resource = static_cast<void*>(q6Frame.get());
							r->gpu.textureSet = &texSetTag;
							r->gpu.keepAlive = q6Frame;
							r->gpu.width = static_cast<uint32_t>(W);
							r->gpu.height = static_cast<uint32_t>(H);
							r->gpu.seq = s;
							return LaneSlotSource::State::Present;
						};
						lsrc.matchesVariant = [W, H](ProductId id, VariantKey v) -> bool {
							return id == kP10GrainSplit && v.width == uint32_t(W) && v.height == uint32_t(H)
								&& v.plane == 0u && v.scale == 0u && (v.codeUnit == 8u || v.codeUnit == 10u || v.codeUnit == 12u);
						};
						memo.BindLane(std::move(lsrc), {});
					}

					Vpv::Capture::SourcePlaneSet set;
					set.seq = seq;
					set.planes = 1;
					set.tex[0] = tex.tex;
					set.components[0] = 1;
					set.fullRange = false;
					set.repr.sys = PL_COLOR_SYSTEM_BT_709;
					set.repr.levels = PL_COLOR_LEVELS_LIMITED;
					set.repr.bits.sample_depth = dc.sampleDepth;
					set.repr.bits.color_depth = dc.bits;
					set.repr.bits.bit_shift = dc.bitShift;
					set.origin = dc.name;
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

					// Consumer 1: GrainLevelGpu (kP10gGrainLevel)
					const AcquireResult lvl = memo.Acquire(kP10gGrainLevel, seq, AcquireForm::Gpu);
					Assert::IsTrue(lvl.Ok(), Wide(std::string(dc.name) + ": P10g failed: " + memo.LastCause(kP10gGrainLevel)).c_str());
					outP10g = DownloadHostReadableFloat(gpu, static_cast<pl_tex>(lvl.gpu.resource), 4);

					// Consumer 2: VpDebander (grainSplit = true, grainGuard = true)
					DebanderGuard deb(gpu);
					VpDebander::Params dp;
					dp.thresholdCodes = 6.0 * GrainSplit::DepthScale(dc.bits);
					dp.colorDepth = dc.bits;
					dp.radiusScale = 1.0;
					dp.grainGuard = true;
					dp.grainSplit = true;
					dp.sequence = seq;
					dp.memo = &memo;
					pl_frame srcFrame = MakeLumaPlFrame(tex.tex, dc.sampleDepth, dc.bits, dc.bitShift);
					pl_frame debOut{};
					Assert::IsTrue(deb.mod.Apply(gpu, dev.dispatch, srcFrame, dp, debOut), Wide(deb.mod.LastError()).c_str());
					debandHits = deb.mod.GrainGuardHits();
					debandFallbacks = deb.mod.GrainGuardFallbacks();
					outDeband = DownloadRgba32F(gpu, dev.dispatch, debOut.planes[0].texture);

					ownerComputes = variantOwner.Computes();
					if (withLane)
						memo.UnbindLane(&laneTok);
				};

				uint64_t laneOwnerComputes = 99u, nativeOwnerComputes = 99u;
				unsigned long long laneDebHits = 0u, laneDebFb = 99u, natDebHits = 0u, natDebFb = 99u;
				std::vector<float> p10gLane, p10gNative, debLane, debNative;
				runBothConsumers(true, laneOwnerComputes, p10gLane, debLane, laneDebHits, laneDebFb);
				runBothConsumers(false, nativeOwnerComputes, p10gNative, debNative, natDebHits, natDebFb);

				Assert::AreEqual(uint64_t(0), laneOwnerComputes,
					Wide(std::string(dc.name) + ": Q6 LaneSlot reuse must execute 0 VariantOwner splits").c_str());
				Assert::AreEqual(1ull, laneDebHits, Wide(std::string(dc.name) + ": VpDebander hits Q6 LaneSlot").c_str());
				Assert::AreEqual(0ull, laneDebFb, Wide(std::string(dc.name) + ": VpDebander incurs 0 grain-guard fallbacks").c_str());
				Assert::AreEqual(uint64_t(1), nativeOwnerComputes,
					Wide(std::string(dc.name) + ": native baseline runs VariantOwner once").c_str());

				const double cs = GrainSplit::DepthScale(dc.bits);
				const double floorE = 1e-2 * cs * cs;
				double worstN = 0.0, worstRet = 0.0;
				const size_t nBlk = p10gLane.size() / 4u;
				for (size_t i = 0; i < nBlk; ++i)
				{
					const double denom = (std::max)(static_cast<double>(p10gNative[i * 4u]), floorE);
					worstN = (std::max)(worstN, std::fabs(static_cast<double>(p10gLane[i * 4u]) - static_cast<double>(p10gNative[i * 4u])) / denom);
					worstRet = (std::max)(worstRet, std::fabs(static_cast<double>(p10gLane[i * 4u + 2u]) - static_cast<double>(p10gNative[i * 4u + 2u])) / denom);
				}
				Assert::IsTrue(worstN <= dc.grainRelTol,
					Wide(std::string(dc.name) + ": P10g N_b Q6 parity err=" + std::to_string(worstN)).c_str());
				Assert::IsTrue(worstRet <= dc.grainRelTol + 2e-3,
					Wide(std::string(dc.name) + ": P10g retained Q6 parity err=" + std::to_string(worstRet)).c_str());

				const double debErr = MaxAbsDiffChannels(debLane, debNative, 1);
				Assert::IsTrue(debErr <= dc.debandMaxErr,
					Wide(std::string(dc.name) + ": VpDebander Q6 parity max err=" + std::to_string(debErr)).c_str());

				// Consumer 3: TextureRestore 8-bit R8_UNORM & 12-bit R16_UNORM Q6 LaneSlot reuse parity check
				// at BOTH <=720p canonical laneScale=0.5 (B=8, H=96) and 1080p-class laneScale=1.0 (B=16, H=768)
				// (0 VariantOwner computes on LaneSlot reuse, exact energy scaling vs native-depth P10).
				{
					auto runTrLaneQ6Case = [&](int trW, int trH, bool compareNativeVariantOwner) {
						// A2 / F17 (AUDIT-3-8-R2-A §3 granted waiver): lane scale is LumaSplitScaleForHeight(trH) (1.0 at H=96, B=16).
						const double laneScale = G::LumaSplitScaleForHeight(trH);
						const int laneB = G::BlockFor(laneScale);
						const uint32_t laneScaleCode = G::VariantFor(trW, trH, laneScale, 10).scale;
						const TextureRestoreModel::Image trScene = MakeTextureRestoreScene(trW, trH, static_cast<uint32_t>(7340 + dc.bits + trH));
						const TextureRestoreModel::Image trFine10 = CoarseQuantize8x8(trScene, 4.0);
						const TextureRestoreModel::Image trCoarse10 = CoarseQuantize8x8(trScene, 24.0);
						auto toDepthCodes = [&](const TextureRestoreModel::Image& img10) {
							std::vector<uint16_t> out(img10.v.size());
							const double dScale = GrainSplit::DepthScale(dc.bits);
							const double maxC = static_cast<double>((1 << dc.bits) - 1);
							for (size_t i = 0; i < img10.v.size(); ++i)
								out[i] = static_cast<uint16_t>(std::lround((std::min)(maxC, (std::max)(0.0, img10.v[i] * dScale))));
							return out;
						};
						const std::vector<uint16_t> trCodes1 = toDepthCodes(trFine10);
						const std::vector<uint16_t> trCodes2 = toDepthCodes(trCoarse10);
						TexGuard trTex1(gpu, UploadUnormLuma(gpu, trCodes1, trW, trH, dc.bits, dc.bitShift));
						TexGuard trTex2(gpu, UploadUnormLuma(gpu, trCodes2, trW, trH, dc.bits, dc.bitShift));
						TexGuard trTap1(gpu, (dc.bits == 8 && dc.bitShift == 0) ? UploadUnormLuma(gpu, trCodes1, trW, trH, 8, 8) : nullptr);
						TexGuard trTap2(gpu, (dc.bits == 8 && dc.bitShift == 0) ? UploadUnormLuma(gpu, trCodes2, trW, trH, 8, 8) : nullptr);

						const uint64_t seqTr1 = static_cast<uint64_t>(750 + dc.bits * 4 + (compareNativeVariantOwner ? 0 : 2));
						const uint64_t seqTr2 = seqTr1 + 1u;
						SplitterGuard trQ6Split1(gpu), trQ6Split2(gpu);
						G::Options trQ6Opt1, trQ6Opt2;
						trQ6Opt1.seq = seqTr1; trQ6Opt1.storage = GrainSplit::Storage::Full;
						trQ6Opt2.seq = seqTr2; trQ6Opt2.storage = GrainSplit::Storage::Full;
						Assert::IsTrue(trQ6Split1.splitter.Compute(gpu, dev.dispatch, trTap1.tex ? trTap1.tex : trTex1.tex,
							0, q6Cu, laneScale, laneB, q6Law, trQ6Opt1), Wide(trQ6Split1.splitter.LastError()).c_str());
						Assert::IsTrue(trQ6Split2.splitter.Compute(gpu, dev.dispatch, trTap2.tex ? trTap2.tex : trTex2.tex,
							0, q6Cu, laneScale, laneB, q6Law, trQ6Opt2), Wide(trQ6Split2.splitter.LastError()).c_str());
						auto trQ6Frame1 = std::make_shared<G::Frame>(trQ6Split1.splitter.Out());
						auto trQ6Frame2 = std::make_shared<G::Frame>(trQ6Split2.splitter.Out());

						// Native-depth split at the same canonical laneScale (used as reference when laneScale != Scale(trH), i.e. <=720p).
						SplitterGuard trNatSplit1(gpu), trNatSplit2(gpu);
						std::shared_ptr<G::Frame> trNatFrame1, trNatFrame2;
						if (!compareNativeVariantOwner)
						{
							pl_frame f1 = MakeLumaPlFrame(trTex1.tex, dc.sampleDepth, dc.bits, dc.bitShift);
							const double natCu = VpvGpu::CodeUnit(trTex1.tex, f1.repr.bits, dc.bits);
							GrainSplit::Params natLaw = GrainSplit::DefaultParams();
							natLaw.sourceBits = dc.bits;
							Assert::IsTrue(trNatSplit1.splitter.Compute(gpu, dev.dispatch, trTex1.tex,
								0, natCu, laneScale, laneB, natLaw, trQ6Opt1), Wide(trNatSplit1.splitter.LastError()).c_str());
							Assert::IsTrue(trNatSplit2.splitter.Compute(gpu, dev.dispatch, trTex2.tex,
								0, natCu, laneScale, laneB, natLaw, trQ6Opt2), Wide(trNatSplit2.splitter.LastError()).c_str());
							trNatFrame1 = std::make_shared<G::Frame>(trNatSplit1.splitter.Out());
							trNatFrame2 = std::make_shared<G::Frame>(trNatSplit2.splitter.Out());
						}

						auto runTextureRestorePair = [&](const std::shared_ptr<G::Frame>& f1Slot,
							const std::shared_ptr<G::Frame>& f2Slot, uint64_t& outComputes, std::vector<float>& outF2) {
							ReadableOwnerDevice ownerDev(gpu);
							SkeletonMemo memo;
							int hostTag = 0;
							struct ScopeClean {
								SkeletonMemo& m; const void* h;
								~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
							} clean{ memo, &hostTag };

							memo.SetHost(&hostTag);
							memo.SetRenderThread(std::this_thread::get_id());
							memo.SetGpuDispatcherPresent(true);
							memo.SetGpuBudget(true, uint64_t(1) << 30);
							memo.SetGpuDevice(&ownerDev);
							Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
								Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
								== SkeletonMemo::Registration::Registered);

							G::VariantOwner variantOwner;
							Assert::IsTrue(variantOwner.Register(memo, trW, trH) == SkeletonMemo::Registration::Registered);

							int laneTok = 0, texSetTag = 0x7351;
							const bool withLane = (f1Slot != nullptr && f2Slot != nullptr);
							if (withLane)
							{
								LaneSlotSource lsrc;
								lsrc.token = &laneTok;
								lsrc.read = [f1Slot, f2Slot, &texSetTag, seqTr1, seqTr2, trW, trH](
									ProductId id, uint64_t s, AcquireForm form, LaneSlotSource::Read* r) -> LaneSlotSource::State {
									if (id != kP10GrainSplit || form != AcquireForm::Gpu)
										return LaneSlotSource::State::NotLaneProduct;
									std::shared_ptr<G::Frame> f = (s == seqTr1) ? f1Slot : (s == seqTr2 ? f2Slot : nullptr);
									if (!f)
										return LaneSlotSource::State::Absent;
									r->gpu.resource = static_cast<void*>(f.get());
									r->gpu.textureSet = &texSetTag;
									r->gpu.keepAlive = f;
									r->gpu.width = static_cast<uint32_t>(trW);
									r->gpu.height = static_cast<uint32_t>(trH);
									r->gpu.seq = s;
									return LaneSlotSource::State::Present;
								};
								lsrc.matchesVariant = [trW, trH, laneScaleCode](ProductId id, VariantKey v) -> bool {
									return id == kP10GrainSplit && v.width == uint32_t(trW) && v.height == uint32_t(trH)
										&& v.plane == 0u && v.scale == laneScaleCode
										&& (v.codeUnit == 8u || v.codeUnit == 10u || v.codeUnit == 12u);
								};
								memo.BindLane(std::move(lsrc), {});
							}

							TextureRestoreGuard trMod(gpu);
							for (int step = 0; step < 2; ++step)
							{
								const uint64_t s = (step == 0) ? seqTr1 : seqTr2;
								pl_tex curTex = (step == 0) ? trTex1.tex : trTex2.tex;
								Vpv::Capture::SourcePlaneSet set;
								set.seq = s; set.planes = 1; set.tex[0] = curTex; set.components[0] = 1;
								set.fullRange = false;
								set.repr.sys = PL_COLOR_SYSTEM_BT_709;
								set.repr.levels = PL_COLOR_LEVELS_LIMITED;
								set.repr.bits.sample_depth = dc.sampleDepth;
								set.repr.bits.color_depth = dc.bits;
								set.repr.bits.bit_shift = dc.bitShift;
								set.origin = dc.name;
								Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

								TextureRestore::Params tp;
								tp.cap = 1.6;
								tp.colorDepth = dc.bits;
								tp.sourceHz = 24.0;
								tp.sequence = s;
								tp.sceneReader = &NoCutSceneReader;
								tp.memo = &memo;
								pl_frame trOut{};
								Assert::IsTrue(trMod.mod.Apply(gpu, dev.dispatch,
									MakeLumaPlFrame(curTex, dc.sampleDepth, dc.bits, dc.bitShift), tp, trOut),
									Wide(std::string(dc.name) + " TextureRestore Apply: " + trMod.mod.LastError()).c_str());
								if (step == 1)
									outF2 = DownloadRgba32F(gpu, dev.dispatch, trOut.planes[0].texture);
							}
							outComputes = variantOwner.Computes();
							if (withLane)
								memo.UnbindLane(&laneTok);
						};

						uint64_t trLaneComputes = 99u, trNativeComputes = 99u;
						std::vector<float> trLaneF2, trNativeF2;
						runTextureRestorePair(trQ6Frame1, trQ6Frame2, trLaneComputes, trLaneF2);
						if (compareNativeVariantOwner)
							runTextureRestorePair(nullptr, nullptr, trNativeComputes, trNativeF2);
						else
							runTextureRestorePair(trNatFrame1, trNatFrame2, trNativeComputes, trNativeF2);

						Assert::AreEqual(uint64_t(0), trLaneComputes,
							Wide(std::string(dc.name) + " (H=" + std::to_string(trH) + "): TextureRestore Q6 LaneSlot reuse must execute 0 VariantOwner splits").c_str());
						Assert::AreEqual(compareNativeVariantOwner ? uint64_t(2) : uint64_t(0), trNativeComputes,
							Wide(std::string(dc.name) + " (H=" + std::to_string(trH) + "): TextureRestore baseline VariantOwner count").c_str());
						const std::vector<float> trInF2 = DownloadRgba32F(gpu, dev.dispatch, trTex2.tex);
						const double trActiveDelta = MaxAbsDiffChannels(trLaneF2, trInF2, 1);
						Assert::IsTrue(trActiveDelta > 2e-3,
							Wide(std::string(dc.name) + " (H=" + std::to_string(trH) + "): TextureRestore must apply non-trivial restoration delta (got " + std::to_string(trActiveDelta) + ")").c_str());
						const double trErr = MaxAbsDiffChannels(trLaneF2, trNativeF2, 1);
						Assert::IsTrue(trErr <= 2.0e-3,
							Wide(std::string(dc.name) + " (H=" + std::to_string(trH) + "): TextureRestore Q6 LaneSlot parity err=" + std::to_string(trErr)).c_str());
					};
					// <=720p canonical laneScale = 0.5 (B = 8) AND 1080p-class canonical laneScale = 1.0 (B = 16).
					runTrLaneQ6Case(W, H, false);
					runTrLaneQ6Case(32, 768, true);
				}
			}

			// Negative controls (Rule 3): LSB-aligned 10-bit R16 (bit_shift=0), LSB-aligned 12-bit R16 (bit_shift=0),
			// and float R32F plane MUST NOT silently reuse a Q6 10-bit LaneSlot in GrainLevelGpu OR VpDebander!
			{
				const std::vector<uint16_t> codes10 = MakeSyntheticCodes(W, H, 10, 2.0, 7350u);
				TexGuard lsb10Tex(gpu, UploadUnormLuma(gpu, codes10, W, H, 10, 0));
				std::vector<float> floatVals(static_cast<size_t>(W) * static_cast<size_t>(H));
				for (size_t i = 0; i < codes10.size(); ++i)
					floatVals[i] = static_cast<float>(codes10[i]) / 1023.0f;
				TexGuard floatTex(gpu, UploadR32F(gpu, floatVals, W, H));

				SplitterGuard q6Split(gpu);
				G::Options q6Opt;
				q6Opt.seq = 740u;
				Assert::IsTrue(q6Split.splitter.Compute(gpu, dev.dispatch, lsb10Tex.tex, 0, q6Cu, 1.0, 16,
					GrainSplit::DefaultParams(), q6Opt));
				auto q6Frame = std::make_shared<G::Frame>(q6Split.splitter.Out());

				auto assertRejectsQ6Lane = [&](const char* label, pl_tex badTex, int sampleDepth, int colorDepth, int bitShift, uint64_t seq) {
					q6Frame->seq = seq;
					ReadableOwnerDevice ownerDev(gpu);
					SkeletonMemo memo;
					int hostTag = 0;
					struct ScopeClean {
						SkeletonMemo& m; const void* h;
						~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
					} clean{ memo, &hostTag };

					memo.SetHost(&hostTag);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 30);
					memo.SetGpuDevice(&ownerDev);
					Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
						Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
						== SkeletonMemo::Registration::Registered);
					registerP11(memo);

					auto counters = std::make_shared<L::Counters>();
					Dims lumaDims; lumaDims.width = static_cast<uint32_t>(W); lumaDims.height = static_cast<uint32_t>(H);
					Assert::IsTrue(memo.RegisterOwnerFill(kP10gGrainLevel, AcquireForm::Gpu, L::kOwnerUnit,
						L::MakeOwnerFill(L::ReserveBytes(lumaDims), counters)) == SkeletonMemo::Registration::Registered);

					int laneTok = 0, texSetTag = 0x7399;
					LaneSlotSource lsrc;
					lsrc.token = &laneTok;
					lsrc.read = [q6Frame, &texSetTag, seq, W, H](
						ProductId id, uint64_t s, AcquireForm form, LaneSlotSource::Read* r) -> LaneSlotSource::State {
						if (id != kP10GrainSplit || form != AcquireForm::Gpu)
							return LaneSlotSource::State::NotLaneProduct;
						if (s != seq)
							return LaneSlotSource::State::Absent;
						r->gpu.resource = static_cast<void*>(q6Frame.get());
						r->gpu.textureSet = &texSetTag;
						r->gpu.keepAlive = q6Frame;
						r->gpu.width = static_cast<uint32_t>(W);
						r->gpu.height = static_cast<uint32_t>(H);
						r->gpu.seq = s;
						return LaneSlotSource::State::Present;
					};
					lsrc.matchesVariant = [W, H](ProductId id, VariantKey v) -> bool {
						return id == kP10GrainSplit && v.width == uint32_t(W) && v.height == uint32_t(H)
							&& v.plane == 0u && v.scale == 0u;
					};
					memo.BindLane(std::move(lsrc), {});

					Vpv::Capture::SourcePlaneSet set;
					set.seq = seq;
					set.planes = 1;
					set.tex[0] = badTex;
					set.components[0] = 1;
					set.fullRange = false;
					set.repr.sys = PL_COLOR_SYSTEM_BT_709;
					set.repr.levels = PL_COLOR_LEVELS_LIMITED;
					set.repr.bits.sample_depth = sampleDepth;
					set.repr.bits.color_depth = colorDepth;
					set.repr.bits.bit_shift = bitShift;
					set.origin = label;
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

					// GrainLevelGpu must reject the mismatched Q6 LaneSlot visibly (declines, never accepts silently!).
					const AcquireResult lvl = memo.Acquire(kP10gGrainLevel, seq, AcquireForm::Gpu);
					Assert::IsFalse(lvl.Ok(), Wide(std::string("negative control ") + label + ": GrainLevelGpu must refuse Q6 LaneSlot").c_str());
					Assert::IsTrue(counters->declines.load() >= 1u, Wide(std::string(label) + ": decline counted visibly").c_str());

					// VpDebander must also reject the mismatched Q6 LaneSlot (0 hits, 1 fallback!).
					DebanderGuard deb(gpu);
					VpDebander::Params dp;
					dp.thresholdCodes = 6.0;
					dp.colorDepth = colorDepth;
					dp.radiusScale = 1.0;
					dp.grainGuard = true;
					dp.grainSplit = true;
					dp.sequence = seq;
					dp.memo = &memo;
					pl_frame srcFrame = MakeLumaPlFrame(badTex, sampleDepth, colorDepth, bitShift);
					pl_frame debOut{};
					Assert::IsTrue(deb.mod.Apply(gpu, dev.dispatch, srcFrame, dp, debOut), Wide(deb.mod.LastError()).c_str());
					Assert::AreEqual(0ull, deb.mod.GrainGuardHits(),
						Wide(std::string("negative control ") + label + ": VpDebander must NOT accept mismatched Q6 LaneSlot").c_str());
					Assert::AreEqual(1ull, deb.mod.GrainGuardFallbacks(),
						Wide(std::string("negative control ") + label + ": VpDebander must visibly record 1 fallback").c_str());

					memo.UnbindLane(&laneTok);
				};

				assertRejectsQ6Lane("lsb_10bit_r16", lsb10Tex.tex, 16, 10, 0, 741u);
				assertRejectsQ6Lane("float_r32f_12bit", floatTex.tex, 32, 12, 0, 742u);
			}
		}

		// P3-OPPORTUNITY-1c: Packed semi-planar vec2 CbCr split on odd 193x115 RG16 (distinct Cb vs Cr
		// patterns & grain levels, uncropped + letterbox-cropped), VariantOwner::RegisterChroma via
		// ChromaPairVariantFor (ChromaPairComputes == 1, ChromaComputes == 0), and VpDebander semi-planar P010 parity.
		BEGIN_TEST_METHOD_ATTRIBUTE(PackedSemiPlanarChromaPairMatchesScalarAndDebanderP010)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PackedSemiPlanarChromaPairMatchesScalarAndDebanderP010)
		{
			using namespace VpSkeleton;
			namespace G = GrainSplit::Gpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int CW = 193, CH = 115;   // odd semi-planar chroma dimensions
			const double cu10 = 64.0 / 65535.0;

			// Distinct Cb (quiet horizontal wave, sigma=1.1, mean ~420) vs Cr (strong diagonal texture, sigma=5.5, mean ~610).
			auto makeDistinctChroma = [&](bool withBars) {
				std::vector<uint16_t> cb(static_cast<size_t>(CW) * static_cast<size_t>(CH));
				std::vector<uint16_t> cr(static_cast<size_t>(CW) * static_cast<size_t>(CH));
				std::mt19937 rngCb(7501u), rngCr(7502u);
				std::normal_distribution<double> nCb(0.0, 1.1), nCr(0.0, 5.5);
				for (int y = 0; y < CH; ++y)
				{
					const bool bar = withBars && (y < 16 || y >= CH - 16);
					for (int x = 0; x < CW; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(CW) + static_cast<size_t>(x);
						if (bar)
						{
							cb[idx] = 512u;
							cr[idx] = 512u;
						}
						else
						{
							const double vCb = 420.0 + 30.0 * std::sin(2.0 * kPi * x / 17.0) + nCb(rngCb);
							const double vCr = 610.0 + 55.0 * std::cos(2.0 * kPi * (x * 0.7 + y * 1.1) / 9.0) + nCr(rngCr);
							cb[idx] = static_cast<uint16_t>((std::min)(960L, (std::max)(64L, std::lround(vCb))));
							cr[idx] = static_cast<uint16_t>((std::min)(960L, (std::max)(64L, std::lround(vCr))));
						}
					}
				}
				return std::make_pair(cb, cr);
			};

			// Part A: Splitter::ComputePair vs two independent scalar Splitter::Compute calls (uncropped AND cropped).
			for (int croppedCase = 0; croppedCase < 2; ++croppedCase)
			{
				const bool cropped = (croppedCase == 1);
				const auto planes = makeDistinctChroma(cropped);
				TexGuard uvTex(gpu, UploadRg16(gpu, planes.first, planes.second, CW, CH, 6));

				G::Options opt;
				opt.seq = static_cast<uint64_t>(750 + croppedCase);
				opt.isChroma = true;
				if (cropped)
				{
					opt.activeX0 = 0; opt.activeY0 = 16; opt.activeX1 = CW; opt.activeY1 = CH - 16;
				}
				const GrainSplit::Params law = GrainSplit::DefaultParams();

				SplitterGuard pairSplit(gpu), scalarCbSplit(gpu), scalarCrSplit(gpu);
				G::Frame pairCb{}, pairCr{};
				Assert::IsTrue(pairSplit.splitter.ComputePair(gpu, dev.dispatch, uvTex.tex, cu10, 1.0, 16, law, opt, pairCb, pairCr),
					Wide(pairSplit.splitter.LastError()).c_str());
				Assert::IsTrue(scalarCbSplit.splitter.Compute(gpu, dev.dispatch, uvTex.tex, 0, cu10, 1.0, 16, law, opt),
					Wide(scalarCbSplit.splitter.LastError()).c_str());
				Assert::IsTrue(scalarCrSplit.splitter.Compute(gpu, dev.dispatch, uvTex.tex, 1, cu10, 1.0, 16, law, opt),
					Wide(scalarCrSplit.splitter.LastError()).c_str());

				Assert::AreEqual(0, pairCb.component, L"pairCb component == 0");
				Assert::AreEqual(1, pairCr.component, L"pairCr component == 1");

				const std::vector<float> pCbS = DownloadRgba32F(gpu, dev.dispatch, pairCb.split);
				const std::vector<float> pCbB = DownloadRgba32F(gpu, dev.dispatch, pairCb.blocks);
				const std::vector<float> pCrS = DownloadRgba32F(gpu, dev.dispatch, pairCr.split);
				const std::vector<float> pCrB = DownloadRgba32F(gpu, dev.dispatch, pairCr.blocks);
				const std::vector<float> sCbS = DownloadRgba32F(gpu, dev.dispatch, scalarCbSplit.splitter.Out().split);
				const std::vector<float> sCbB = DownloadRgba32F(gpu, dev.dispatch, scalarCbSplit.splitter.Out().blocks);
				const std::vector<float> sCrS = DownloadRgba32F(gpu, dev.dispatch, scalarCrSplit.splitter.Out().split);
				const std::vector<float> sCrB = DownloadRgba32F(gpu, dev.dispatch, scalarCrSplit.splitter.Out().blocks);

				const double errCbS = MaxAbsDiffChannels(pCbS, sCbS);
				const double errCbB = MaxAbsDiffChannels(pCbB, sCbB);
				const double errCrS = MaxAbsDiffChannels(pCrS, sCrS);
				const double errCrB = MaxAbsDiffChannels(pCrB, sCrB);
				Assert::IsTrue(errCbS <= 1e-4 && errCbB <= 1e-4,
					Wide("ComputePair Cb parity err split=" + std::to_string(errCbS) + " blk=" + std::to_string(errCbB)).c_str());
				Assert::IsTrue(errCrS <= 1e-4 && errCrB <= 1e-4,
					Wide("ComputePair Cr parity err split=" + std::to_string(errCrS) + " blk=" + std::to_string(errCrB)).c_str());

				// Negative control (Rule 3): prove Cb and Cr did NOT alias or contaminate each other!
				const double cbVsCrSplitDiff = MaxAbsDiffChannels(pCbS, pCrS);
				Assert::IsTrue(cbVsCrSplitDiff > 50.0,
					L"negative control: packed Cb and Cr split outputs must differ strongly (>50 codes)");
				double meanNbCb = 0.0, meanNbCr = 0.0;
				const size_t nBlk = pCbB.size() / 4u;
				for (size_t i = 0; i < nBlk; ++i)
				{
					meanNbCb += static_cast<double>(pCbB[i * 4u]);
					meanNbCr += static_cast<double>(pCrB[i * 4u]);
				}
				meanNbCb /= static_cast<double>(nBlk);
				meanNbCr /= static_cast<double>(nBlk);
				Assert::IsTrue(meanNbCr > meanNbCb * 3.0,
					L"negative control: Cr (sigma=5.5) N_b must exceed Cb (sigma=1.1) N_b by >3x");

				// Contract check (audit MEDIUM #1): ComputePair must visibly reject keepLow=true and targets.low!=nullptr
				// (returning false with non-empty LastError(), never stamping mismatched RGBA32F or aliased m_low).
				if (!cropped)
				{
					SplitterGuard rejectSplit(gpu);
					G::Frame rejCb{}, rejCr{};
					G::Options badKeep = opt;
					badKeep.keepLow = true;
					Assert::IsFalse(rejectSplit.splitter.ComputePair(gpu, dev.dispatch, uvTex.tex, cu10, 1.0, 16,
						GrainSplit::DefaultParams(), badKeep, rejCb, rejCr),
						L"ComputePair must visibly reject options.keepLow == true");
					Assert::IsFalse(rejectSplit.splitter.LastError().empty(),
						L"ComputePair keepLow rejection must populate LastError()");

					pl_tex_params lp{};
					lp.w = (CW + 1) / 2; lp.h = (CH + 1) / 2;
					lp.format = pl_find_named_fmt(gpu, "rg32f");
					lp.sampleable = true; lp.storable = true;
					TexGuard dummyLow(gpu, pl_tex_create(gpu, &lp));
					Assert::IsNotNull(dummyLow.tex);
					G::Options badTarget = opt;
					badTarget.targets.low = dummyLow.tex;
					Assert::IsFalse(rejectSplit.splitter.ComputePair(gpu, dev.dispatch, uvTex.tex, cu10, 1.0, 16,
						GrainSplit::DefaultParams(), badTarget, rejCb, rejCr),
						L"ComputePair must visibly reject options.targets.low != nullptr");
					Assert::IsFalse(rejectSplit.splitter.LastError().empty(),
						L"ComputePair targets.low rejection must populate LastError()");
				}
			}

			// Part B: VariantOwner::RegisterChroma via ChromaPairVariantFor -> ChromaPairComputes()==1, ChromaComputes()==0.
			{
				const auto planes = makeDistinctChroma(false);
				const std::vector<uint16_t> yCodes = MakeSyntheticCodes(CW * 2, CH * 2, 10, 1.5, 7503u);
				TexGuard yTex(gpu, UploadUnormLuma(gpu, yCodes, CW * 2, CH * 2, 10));
				TexGuard uvTex(gpu, UploadRg16(gpu, planes.first, planes.second, CW, CH, 6));

				ReadableOwnerDevice ownerDev(gpu);
				SkeletonMemo memo;
				int hostTag = 0;
				struct ScopeClean {
					SkeletonMemo& m; const void* h;
					~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
				} clean{ memo, &hostTag };

				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 30);
				memo.SetGpuDevice(&ownerDev);
				Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
					== SkeletonMemo::Registration::Registered);

				G::VariantOwner owner;
				Assert::IsTrue(owner.RegisterChroma(memo, CW, CH) == SkeletonMemo::Registration::Registered);

				const uint64_t seq = 755u;
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 2;
				set.tex[0] = yTex.tex;
				set.tex[1] = uvTex.tex;
				set.components[0] = 1;
				set.components[1] = 2;
				set.rgb = false;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = PL_COLOR_LEVELS_LIMITED;
				set.repr.bits.sample_depth = 16;
				set.repr.bits.color_depth = 10;
				set.repr.bits.bit_shift = 6;
				set.origin = "wave p3 variant owner chroma pair";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

				const VariantKey pk = G::ChromaPairVariantFor(CW, CH, 1.0, 10);
				const AcquireResult r1 = memo.Acquire(kP10cGrainSplitChroma, seq, AcquireForm::Gpu, pk);
				Assert::IsTrue(r1.Ok(), Wide("ChromaPair acquire failed: " + memo.LastCause(kP10cGrainSplitChroma)).c_str());
				const G::ChromaPairFrame* pf1 = G::ChromaPairFrameOf(r1);
				Assert::IsNotNull(pf1, L"ChromaPairFrameOf non-null");
				Assert::AreEqual(0, pf1->cb.component);
				Assert::AreEqual(1, pf1->cr.component);
				Assert::AreEqual(uint64_t(1), owner.ChromaPairComputes(), L"ChromaPairComputes == 1 on first acquire");
				Assert::AreEqual(uint64_t(0), owner.ChromaComputes(), L"scalar ChromaComputes stays 0");

				const AcquireResult r2 = memo.Acquire(kP10cGrainSplitChroma, seq, AcquireForm::Gpu, pk);
				Assert::IsTrue(r2.Ok());
				Assert::IsTrue(G::ChromaPairFrameOf(r2) == pf1, L"second pair acquire reuses memo spot");
				Assert::AreEqual(uint64_t(1), owner.ChromaPairComputes(), L"second pair acquire does NOT recompute");
			}

			// Part C: VpDebander semi-planar P010 parity (ChromaPairVariantFor path vs scalar plane=1/plane=2 control).
			{
				const int LW = 128, LH = 96, PCW = 64, PCH = 48;
				const std::vector<uint16_t> yCodes = MakeSyntheticCodes(LW, LH, 10, 1.5, 7560u);
				std::vector<uint16_t> cbCodes(static_cast<size_t>(PCW) * static_cast<size_t>(PCH));
				std::vector<uint16_t> crCodes(static_cast<size_t>(PCW) * static_cast<size_t>(PCH));
				std::mt19937 rng(7561u);
				std::normal_distribution<double> nCb(0.0, 0.8), nCr(0.0, 3.5);
				for (int y = 0; y < PCH; ++y)
					for (int x = 0; x < PCW; ++x)
					{
						const size_t i = static_cast<size_t>(y) * static_cast<size_t>(PCW) + static_cast<size_t>(x);
						cbCodes[i] = static_cast<uint16_t>((std::min)(960L, (std::max)(64L, std::lround(440.0 + 4.0 * (x / 8) + nCb(rng)))));
						crCodes[i] = static_cast<uint16_t>((std::min)(960L, (std::max)(64L, std::lround(560.0 + 4.0 * (y / 8) + nCr(rng)))));
					}
				TexGuard yTex(gpu, UploadUnormLuma(gpu, yCodes, LW, LH, 10));
				TexGuard uvTex(gpu, UploadRg16(gpu, cbCodes, crCodes, PCW, PCH, 6));

				pl_frame p010{};
				p010.num_planes = 2;
				p010.planes[0].texture = yTex.tex; p010.planes[0].components = 1; p010.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				p010.planes[1].texture = uvTex.tex; p010.planes[1].components = 2;
				p010.planes[1].component_mapping[0] = PL_CHANNEL_CB; p010.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				p010.repr.sys = PL_COLOR_SYSTEM_BT_709; p010.repr.levels = PL_COLOR_LEVELS_LIMITED;
				p010.repr.bits.sample_depth = 16; p010.repr.bits.color_depth = 10; p010.repr.bits.bit_shift = 6;
				p010.color = pl_color_space_bt709;

				const RegionEvidence::Grid p11Grid = RegionEvidence::MakeGrid(LW, LH, RegionEvidence::BlockSizeFor(LH));
				std::vector<float> p11Z(static_cast<size_t>(p11Grid.gw) * static_cast<size_t>(p11Grid.gh) * 4u, 0.0f);
				pl_tex_params s1p{};
				s1p.w = p11Grid.gw; s1p.h = p11Grid.gh; s1p.format = pl_find_named_fmt(gpu, "rgba32f");
				s1p.sampleable = true; s1p.initial_data = p11Z.data();
				TexGuard p11Tex(gpu, pl_tex_create(gpu, &s1p));

				auto runP010Deband = [&](bool allowPair, std::vector<float>& outUv, uint64_t& pairCount, uint64_t& scalarCount) {
					ReadableOwnerDevice ownerDev(gpu);
					SkeletonMemo memo;
					int hostTag = 0;
					struct ScopeClean {
						SkeletonMemo& m; const void* h;
						~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
					} clean{ memo, &hostTag };

					memo.SetHost(&hostTag);
					memo.SetRenderThread(std::this_thread::get_id());
					memo.SetGpuDispatcherPresent(true);
					memo.SetGpuBudget(true, uint64_t(1) << 30);
					memo.SetGpuDevice(&ownerDev);
					Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
						Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
						== SkeletonMemo::Registration::Registered);

					OwnerFill p11Fill;
					p11Fill.view = true; p11Fill.frameScoped = true;
					p11Fill.fill = [tex = p11Tex.tex, gw = p11Grid.gw, gh = p11Grid.gh](
						const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& o) {
						o.gpu.resource = const_cast<void*>(static_cast<const void*>(tex));
						o.gpu.view = const_cast<void*>(static_cast<const void*>(tex));
						o.gpu.width = static_cast<uint32_t>(gw); o.gpu.height = static_cast<uint32_t>(gh);
						return true;
					};
					Assert::IsTrue(memo.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Gpu,
						SkeletonMemo::OwnerUnitOf(kP11RegionBlockStats), std::move(p11Fill)) == SkeletonMemo::Registration::Registered);

					G::VariantOwner owner;
					Assert::IsTrue(owner.Register(memo, LW, LH) == SkeletonMemo::Registration::Registered);
					if (allowPair)
					{
						Assert::IsTrue(owner.RegisterChroma(memo, PCW, PCH) == SkeletonMemo::Registration::Registered);
					}
					else
					{
						// Scalar-only control fill: refuses param0 == kChromaPairParam so VpDebander falls back to separate plane=1 + plane=2.
						OwnerFill scalarOnly = owner.MakeChromaOwnerFill(PCW, PCH);
						auto innerFill = scalarOnly.fill;
						scalarOnly.fill = [innerFill](const OwnerFillRequest& req, SkeletonMemo& m, OwnerFillOutput& o) {
							if (req.variant.param0 != 0u)
							{
								o.declineReason = "scalar-only test control";
								return false;
							}
							return innerFill(req, m, o);
						};
						Assert::IsTrue(memo.RegisterOwnerFill(kP10cGrainSplitChroma, AcquireForm::Gpu, G::kOwnerUnit,
							std::move(scalarOnly)) == SkeletonMemo::Registration::Registered);
					}

					const uint64_t seq = 758u;
					Vpv::Capture::SourcePlaneSet set;
					set.seq = seq; set.planes = 2;
					set.tex[0] = yTex.tex; set.tex[1] = uvTex.tex;
					set.components[0] = 1; set.components[1] = 2;
					set.rgb = false;
					set.repr = p010.repr;
					set.origin = "wave p3 p010 deband parity";
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

					DebanderGuard deb(gpu);
					VpDebander::Params dp;
					dp.thresholdCodes = 6.0; dp.colorDepth = 10; dp.radiusScale = 1.0;
					dp.grainGuard = true; dp.grainSplit = true; dp.sequence = seq; dp.memo = &memo;
					pl_frame out{};
					Assert::IsTrue(deb.mod.Apply(gpu, dev.dispatch, p010, dp, out), Wide(deb.mod.LastError()).c_str());
					Assert::AreEqual(2ull, deb.mod.GrainGuardHits(), L"both Y and CbCr hit P10/P10c");
					Assert::AreEqual(0ull, deb.mod.GrainGuardFallbacks(), L"zero grain guard fallbacks on P010");
					outUv = DownloadRgba32F(gpu, dev.dispatch, out.planes[1].texture);
					pairCount = owner.ChromaPairComputes();
					scalarCount = owner.ChromaComputes();
				};

				std::vector<float> uvPair, uvScalar;
				uint64_t pairC = 0u, scalarC = 0u, ctrlPairC = 0u, ctrlScalarC = 0u;
				runP010Deband(true, uvPair, pairC, scalarC);
				runP010Deband(false, uvScalar, ctrlPairC, ctrlScalarC);

				Assert::AreEqual(uint64_t(1), pairC, L"VpDebander P010 uses packed ChromaPairVariantFor (1 compute)");
				Assert::AreEqual(uint64_t(0), scalarC, L"VpDebander P010 runs 0 separate scalar chroma computes");
				Assert::AreEqual(uint64_t(0), ctrlPairC, L"control ran 0 pair computes");
				Assert::AreEqual(uint64_t(2), ctrlScalarC, L"control ran 2 separate scalar chroma computes (Cb + Cr)");

				const double uvErr = MaxAbsDiffChannels(uvPair, uvScalar, 2);
				Assert::IsTrue(uvErr <= 1e-4, Wide("VpDebander P010 packed vs scalar max err=" + std::to_string(uvErr)).c_str());
			}
		}

		// P3-OPPORTUNITY-3: GrainSplitGpu Options::p1Half P1 reuse + Options::keepLow / Targets::low
		// exposure match standard Splitter::Compute to <= 1e-5, with perturbed-p1Half negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainSplitP1HalfLumaReuseAndLowExposureMatchesStandard)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainSplitP1HalfLumaReuseAndLowExposureMatchesStandard)
		{
			namespace G = GrainSplit::Gpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 131, H = 89;   // odd dimensions exercise U3 Tap0/Tap1 replication
			const int HW = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(W)));
			const int HH = static_cast<int>(VpUnit::HalfLuma::HalfDim(static_cast<uint32_t>(H)));
			const double cu10 = 64.0 / 65535.0;

			const std::vector<uint16_t> codes = MakeSyntheticCodes(W, H, 10, 2.3, 7601u);
			TexGuard lumaTex(gpu, UploadUnormLuma(gpu, codes, W, H, 10));

			// Precompute exact P1 kPrecisionFloat32 half-luma via VpUnit::HalfLuma::MeanF<float>.
			std::vector<float> halfVals(static_cast<size_t>(HW) * static_cast<size_t>(HH));
			std::vector<float> badHalfVals(halfVals.size());
			auto normAt = [&](int x, int y) -> float {
				const uint16_t raw = static_cast<uint16_t>(codes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] << 6);
				return static_cast<float>(raw) / 65535.0f;
			};
			for (int j = 0; j < HH; ++j)
			{
				const int y0 = VpUnit::HalfLuma::Tap0(j, H);
				const int y1 = VpUnit::HalfLuma::Tap1(j, H);
				for (int i = 0; i < HW; ++i)
				{
					const int x0 = VpUnit::HalfLuma::Tap0(i, W);
					const int x1 = VpUnit::HalfLuma::Tap1(i, W);
					const float m = VpUnit::HalfLuma::MeanF<float>(
						normAt(x0, y0), normAt(x1, y0), normAt(x0, y1), normAt(x1, y1));
					const size_t idx = static_cast<size_t>(j) * static_cast<size_t>(HW) + static_cast<size_t>(i);
					halfVals[idx] = m;
					badHalfVals[idx] = (std::min)(1.0f, m + 0.15f);
				}
			}
			TexGuard halfTex(gpu, UploadR32F(gpu, halfVals, HW, HH));
			TexGuard badHalfTex(gpu, UploadR32F(gpu, badHalfVals, HW, HH));

			// Baseline: standard Compute with keepLow = true (no external p1Half).
			SplitterGuard baseSplit(gpu);
			G::Options baseOpt;
			baseOpt.seq = 761u;
			baseOpt.keepLow = true;
			Assert::IsTrue(baseSplit.splitter.Compute(gpu, dev.dispatch, lumaTex.tex, 0, cu10, 1.0, 16,
				GrainSplit::DefaultParams(), baseOpt), Wide(baseSplit.splitter.LastError()).c_str());
			Assert::IsNotNull(baseSplit.splitter.Out().low, L"Options::keepLow exposes Out().low");

			// P1-reuse path: pass precomputed p1Half + keepLow = true.
			SplitterGuard p1Split(gpu);
			G::Options p1Opt;
			p1Opt.seq = 761u;
			p1Opt.p1Half = halfTex.tex;
			p1Opt.keepLow = true;
			Assert::IsTrue(p1Split.splitter.Compute(gpu, dev.dispatch, lumaTex.tex, 0, cu10, 1.0, 16,
				GrainSplit::DefaultParams(), p1Opt), Wide(p1Split.splitter.LastError()).c_str());
			Assert::IsNotNull(p1Split.splitter.Out().low, L"P1-reuse keepLow exposes Out().low");

			// Caller-supplied Targets::low path.
			pl_tex_params lp{};
			lp.w = HW; lp.h = HH; lp.format = pl_find_named_fmt(gpu, "rg32f");
			lp.sampleable = true; lp.storable = true;
			TexGuard targetLow(gpu, pl_tex_create(gpu, &lp));
			Assert::IsNotNull(targetLow.tex);
			SplitterGuard tgtSplit(gpu);
			G::Options tgtOpt;
			tgtOpt.seq = 761u;
			tgtOpt.p1Half = halfTex.tex;
			tgtOpt.targets.low = targetLow.tex;
			Assert::IsTrue(tgtSplit.splitter.Compute(gpu, dev.dispatch, lumaTex.tex, 0, cu10, 1.0, 16,
				GrainSplit::DefaultParams(), tgtOpt), Wide(tgtSplit.splitter.LastError()).c_str());
			Assert::IsTrue(tgtSplit.splitter.Out().low == targetLow.tex, L"Targets::low is stamped onto Out().low");

			const std::vector<float> bS = DownloadRgba32F(gpu, dev.dispatch, baseSplit.splitter.Out().split);
			const std::vector<float> bB = DownloadRgba32F(gpu, dev.dispatch, baseSplit.splitter.Out().blocks);
			const std::vector<float> bL = DownloadRgba32F(gpu, dev.dispatch, baseSplit.splitter.Out().low);
			const std::vector<float> pS = DownloadRgba32F(gpu, dev.dispatch, p1Split.splitter.Out().split);
			const std::vector<float> pB = DownloadRgba32F(gpu, dev.dispatch, p1Split.splitter.Out().blocks);
			const std::vector<float> pL = DownloadRgba32F(gpu, dev.dispatch, p1Split.splitter.Out().low);
			const std::vector<float> tL = DownloadRgba32F(gpu, dev.dispatch, targetLow.tex);

			Assert::IsTrue(MaxAbsDiffChannels(pS, bS) <= 1e-5, L"P1 p1Half split matches standard <= 1e-5");
			Assert::IsTrue(MaxAbsDiffChannels(pB, bB) <= 1e-5, L"P1 p1Half blocks matches standard <= 1e-5");
			Assert::IsTrue(MaxAbsDiffChannels(pL, bL, 2) <= 1e-5, L"P1 p1Half low (Gb,G6) matches standard <= 1e-5");
			Assert::IsTrue(MaxAbsDiffChannels(tL, bL, 2) <= 1e-5, L"Targets::low matches standard <= 1e-5");

			// Same-input negative control (Rule 3): perturbed p1Half must materially alter Out().low,
			// proving Options::p1Half was genuinely consumed instead of recomputed from lumaTex.
			SplitterGuard badSplit(gpu);
			G::Options badOpt;
			badOpt.seq = 761u;
			badOpt.p1Half = badHalfTex.tex;
			badOpt.keepLow = true;
			Assert::IsTrue(badSplit.splitter.Compute(gpu, dev.dispatch, lumaTex.tex, 0, cu10, 1.0, 16,
				GrainSplit::DefaultParams(), badOpt), Wide(badSplit.splitter.LastError()).c_str());
			const std::vector<float> badL = DownloadRgba32F(gpu, dev.dispatch, badSplit.splitter.Out().low);
			const double badDelta = MaxAbsDiffChannels(badL, bL, 2);
			Assert::IsTrue(badDelta > 100.0,
				Wide("negative control: perturbed p1Half must shift low by >100 codes (got " + std::to_string(badDelta) + ")").c_str());
		}

		// REP-05: BandMemoFill shared-memory Across/Down passes on odd 131x89 plane match
		// independent CPU VpUnit::BandMemo::CpuBand<float> oracle to <= 1e-4 for both Law::Low & Law::Taps.
		BEGIN_TEST_METHOD_ATTRIBUTE(BandMemoFillShmemMatchesCpuOracleOnOddDimensions)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BandMemoFillShmemMatchesCpuOracleOnOddDimensions)
		{
			using namespace VpSkeleton;
			namespace BM = VpUnit::BandMemo;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 131, H = 89;
			std::vector<float> plane(static_cast<size_t>(W) * static_cast<size_t>(H));
			for (int y = 0; y < H; ++y)
			{
				for (int x = 0; x < W; ++x)
				{
					const double edge = (x >= W / 2) ? 0.35 : 0.0;
					const double wave = 0.18 * std::sin(2.0 * kPi * x / 5.0) * std::cos(2.0 * kPi * y / 7.0)
						+ 0.12 * std::sin(2.0 * kPi * (x * 0.4 + y * 0.9) / 13.0);
					plane[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
						static_cast<float>((std::min)(0.95, (std::max)(0.05, 0.32 + edge + wave)));
				}
			}
			TexGuard lumaTex(gpu, UploadR32F(gpu, plane, W, H));

			ReadableOwnerDevice ownerDev(gpu);
			SkeletonMemo memo;
			int hostTag = 0;
			struct ScopeClean {
				SkeletonMemo& m; const void* h;
				~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
			} clean{ memo, &hostTag };

			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 30);
			memo.SetGpuDevice(&ownerDev);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);

			Dims lumaDims; lumaDims.width = static_cast<uint32_t>(W); lumaDims.height = static_cast<uint32_t>(H);
			auto bmCounters = std::make_shared<Vpv::GrainBand::Counters>();
			Assert::IsTrue(memo.RegisterOwnerFill(kBandMemo, AcquireForm::Gpu, Vpv::GrainBand::kBandMemoUnit,
				Vpv::GrainBand::MakeBandMemoOwnerFill(Vpv::GrainBand::BandMemoReserveBytes(lumaDims), bmCounters))
				== SkeletonMemo::Registration::Registered);

			const uint64_t seq = 771u;
			Vpv::Capture::SourcePlaneSet set;
			set.seq = seq; set.planes = 1; set.tex[0] = lumaTex.tex; set.components[0] = 1;
			set.repr.sys = PL_COLOR_SYSTEM_BT_709; set.repr.levels = PL_COLOR_LEVELS_LIMITED;
			set.repr.bits.sample_depth = 32; set.repr.bits.color_depth = 10; set.repr.bits.bit_shift = 0;
			set.origin = "wave p3 band memo shmem parity";
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, set));

			auto checkKey = [&](const char* label, const BM::BandKey& key) {
				Assert::IsTrue(BM::Encodable(key), Wide(std::string(label) + ": key must be Encodable").c_str());
				const AcquireResult res = memo.Acquire(kBandMemo, seq, AcquireForm::Gpu, BM::ToVariant(key));
				Assert::IsTrue(res.Ok(), Wide(std::string(label) + " acquire failed: " + memo.LastCause(kBandMemo)).c_str());
				const std::vector<float> gpuOut = DownloadHostReadableFloat(gpu, static_cast<pl_tex>(res.gpu.resource), 1);
				const std::vector<float> cpuOracle = BM::CpuBand<float>(plane, W, H, key);
				Assert::AreEqual(cpuOracle.size(), gpuOut.size());

				double maxErr = 0.0, maxBlurDelta = 0.0;
				for (size_t i = 0; i < cpuOracle.size(); ++i)
				{
					Assert::IsTrue(std::isfinite(gpuOut[i]), L"BandMemo output finite");
					maxErr = (std::max)(maxErr, std::fabs(static_cast<double>(gpuOut[i]) - static_cast<double>(cpuOracle[i])));
					maxBlurDelta = (std::max)(maxBlurDelta, std::fabs(static_cast<double>(plane[i]) - static_cast<double>(cpuOracle[i])));
				}
				Assert::IsTrue(maxBlurDelta > 0.05,
					Wide(std::string("negative control ") + label + ": input vs blurred oracle must differ > 0.05").c_str());
				Assert::IsTrue(maxErr <= 1e-4,
					Wide(std::string(label) + ": GPU shmem BandMemo vs CpuBand max err=" + std::to_string(maxErr)).c_str());
			};

			BM::BandKey kLow;
			kLow.resolution = BM::Stage::Full; kLow.width = static_cast<uint32_t>(W); kLow.height = static_cast<uint32_t>(H);
			kLow.sigmaPx = 6.0; kLow.law = BM::Law::Low; kLow.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			checkKey("Law::Low sigma=6.0", kLow);

			BM::BandKey kTaps25;
			kTaps25.resolution = BM::Stage::Full; kTaps25.width = static_cast<uint32_t>(W); kTaps25.height = static_cast<uint32_t>(H);
			kTaps25.sigmaPx = 2.5; kTaps25.law = BM::Law::Taps; kTaps25.factor = 3.0; kTaps25.minOne = true; kTaps25.eps = 0.0;
			kTaps25.edge = VpUnit::BandFromBase::EdgeMode::Replicate;
			checkKey("Law::Taps sigma=2.5", kTaps25);

			BM::BandKey kTaps10 = kTaps25;
			kTaps10.sigmaPx = 1.0;
			checkKey("Law::Taps sigma=1.0", kTaps10);
		}

		// REP-05 + REP-06a + P3-OPPORTUNITY-2: TextureRestore fused HALF+LOWH + tiled LOWV + crop-uniform +
		// localSplit low-band reuse + ArenaRequests parity against independent CPU TextureRestoreModel::P11CpuModel,
		// across two different crops on consecutive frames, with uncropped bar-bleed negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreFusedShmemCropUniformAndLocalSplitParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreFusedShmemCropUniformAndLocalSplitParity)
		{
			using TextureRestoreModel::Image;
			using TextureRestoreModel::P11CpuModel;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 256, H = 144;
			const Image baseScene = MakeTextureRestoreScene(W, H, 7801u);
			const Image fineFrame = CoarseQuantize8x8(baseScene, 4.0);
			const Image coarseFrame = CoarseQuantize8x8(baseScene, 24.0);

			// SW-REPAIR S03 N11 (rest): Part A's GPU vs P11CpuModel bound, DERIVED per pixel. It was "worst <= 2.0 codes and at most
			// 0.1 % of the pixels over 0.5 code", not derived (the same P11CpuModel is held to <= 1.0 code by TextureRestoreTests'
			// TextureRestoreP11ReS4BitExactAndAbsentNeutralFallback). P11CpuModel is the float32 / R16 mirror of the shipped shader
			// (TextureRestoreModel.h): it reads the same R16 input, ingests the same P11 statistics (P11TestMemoRig and the model run
			// GrainSplit::Compute with the default law on the same image; the rig uploads them as float32) and rounds its own output
			// to R16. Its stated approximation is float precision, so the bound is R16 quantisation plus the FP32 chain:
			//   qOut   = 1.1 / 64 code: BOTH outputs are R16 (one unorm step = 1/64 code); the model rounds to nearest (0.5 step) and
			//            the GPU store is within the D3D11 float -> unorm tolerance (0.6 step).
			//   FP32   = Part B's interior terms (full derivation at Part B, u = 2^-24, M = 1023 codes): eExpr = 8 u M (1 + 3 cap), the
			//            band errors (cap - 1) (2 eD1 + eD2) (same tap counts n1, n2: the fused HALF + LOWH / LOWV low band), and the
			//            gain / Wiener-share term deltaS (cap (|dd1| + |dd2|) + 2 (cap - 1) |dd1|) with deltaS = 1e-3, Part B's
			//            relative statistics precision. Here both sides start from the SAME statistics up to the float32 upload
			//            (relative 2^-24), so 1e-3 is an upper bound on the relative error of the gains, not a fit.
			//   dd1 / dd2 = Y - G1 and G1 - L2 of the input (TextureRestoreModel::MakeBands, double): the band amplitudes the gains
			//            multiply. cap = EffectiveCap(kCapA), the cap Part A runs with.
			//   Assumed, not bounded (as in Part B): identical tile-level discrete decisions (restart flags); a flip is a real
			//   GPU-vs-reference difference and is reported here, never absorbed.
			// Negative control (perturbed output): the GPU output with one code added, away from the reference, at the pixel of the
			// smallest bound must exceed the bound there (precondition: that bound is below half a code).
			const double kCapA = 1.6;
			const double trScaleA = TextureRestore::Scale(static_cast<double>(H));
			auto derivedBoundA = [&](double dd1, double dd2) {
				const double cap = TextureRestore::EffectiveCap(kCapA);
				const double u = 1.0 / 16777216.0, M = 1023.0;
				const double n1 = 2.0 * TextureRestore::Radius1(trScaleA) + 1.0;
				const double n2 = 2.0 * TextureRestore::HalfRadius(VpUnit::BandFromBase::kSigmaBase * trScaleA) + 1.0;
				const double eY = 3.0 * u * M;
				const double eG1 = eY + 2.0 * (n1 + 2.0) * u * M;
				const double eLow = eY + 4.0 * u * M + 2.0 * (n2 + 2.0) * u * M + 6.0 * u * M + u * M;
				const double eD1 = eY + eG1 + 2.0 * u * M;
				const double eD2 = eG1 + eLow + 2.0 * u * M;
				const double eExpr = 8.0 * u * M * (1.0 + 3.0 * cap);
				const double qOut = 1.1 / 64.0;
				const double deltaS = 1e-3;
				const double a1 = std::fabs(dd1), a2 = std::fabs(dd2);
				return qOut + eExpr + (cap - 1.0) * (2.0 * eD1 + eD2) + deltaS * (cap * (a1 + a2) + 2.0 * (cap - 1.0) * a1);
			};
			struct ParityA
			{
				size_t violations = 0;
				double worst = 0.0, minBound = 1.0e9;
				int minX = 0, minY = 0;
				std::string first;
			};
			auto parityVsCpu = [&](const Image& gpuImg, const Image& cpuImg, const Image& inImg) {
				Assert::AreEqual(cpuImg.v.size(), gpuImg.v.size());
				const TextureRestoreModel::Bands b = TextureRestoreModel::MakeBands(inImg, trScaleA);
				ParityA r;
				for (int y = 0; y < H; ++y)
					for (int x = 0; x < W; ++x)
					{
						const double g1 = b.g1.at(x, y);
						const double bound = derivedBoundA(inImg.at(x, y) - g1, g1 - TextureRestoreModel::LowAt(b.low2, x, y));
						const double d = std::fabs(gpuImg.at(x, y) - cpuImg.at(x, y));
						r.worst = (std::max)(r.worst, d);
						if (bound < r.minBound)
						{
							r.minBound = bound;
							r.minX = x;
							r.minY = y;
						}
						if (!(d <= bound) && r.violations++ == 0)
						{
							char where[160];
							std::snprintf(where, sizeof where, "(%d,%d) gpu %.6f ref %.6f diff %.6f bound %.6f", x, y, gpuImg.at(x, y),
								cpuImg.at(x, y), d, bound);
							r.first = where;
						}
					}
				return r;
			};
			auto assertParityVsCpu = [&](const Image& gpuImg, const Image& cpuImg, const Image& inImg, const char* label) {
				const ParityA r = parityVsCpu(gpuImg, cpuImg, inImg);
				char line[200];
				std::snprintf(line, sizeof line, "%s: worst %.6f codes, %zu over the derived bound (smallest bound %.6f)\n", label, r.worst,
					r.violations, r.minBound);
				Logger::WriteMessage(line);
				Assert::AreEqual(static_cast<size_t>(0), r.violations,
					Wide(std::string(label) + ": GPU vs P11CpuModel within the derived R16 + FP32 bound; first " + r.first).c_str());

				// Negative control: +1 code away from the reference at the pixel of the smallest bound.
				Assert::IsTrue(r.minBound < 0.5, Wide(std::string(label) + ": control precondition, smallest bound < 0.5 code").c_str());
				Image perturbed = gpuImg;
				const double resid = gpuImg.at(r.minX, r.minY) - cpuImg.at(r.minX, r.minY);
				perturbed.at(r.minX, r.minY) += resid >= 0.0 ? 1.0 : -1.0;
				Assert::IsTrue(parityVsCpu(perturbed, cpuImg, inImg).violations > 0u,
					Wide(std::string(label) + ": negative control, a 1-code perturbation must exceed the derived bound").c_str());
			};

			// Part A: Uncropped P11 path (private + ScratchArena via ArenaRequests + ApplyForeign).
			{
				TexGuard tFine(gpu, UploadTextureRestoreImage(gpu, fineFrame));
				TexGuard tCoarse(gpu, UploadTextureRestoreImage(gpu, coarseFrame));
				VpvTestSupport::P11MemoRig p11Rig(gpu);
				p11Rig.Offer(801u, fineFrame);
				p11Rig.Offer(802u, coarseFrame);

				VpSkeleton::PlTexBackend backend(gpu);
				VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
				const auto reqs = TextureRestore::ArenaRequests(gpu, W, H, W / 2, H / 2);
				Assert::IsFalse(reqs.empty(), L"TextureRestore::ArenaRequests returns valid requests");
				Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T2)), L"arena reserve");

				TextureRestoreGuard modPriv(gpu), modArena(gpu);
				P11CpuModel cpuModel;

				for (int step = 0; step < 2; ++step)
				{
					const uint64_t seq = static_cast<uint64_t>(801 + step);
					const Image& inImg = (step == 0) ? fineFrame : coarseFrame;
					pl_tex inTex = (step == 0) ? tFine.tex : tCoarse.tex;

					TextureRestore::Params pp;
					pp.cap = kCapA;
					pp.colorDepth = 10;
					pp.sourceHz = 24.0;
					pp.sequence = seq;
					pp.sceneReader = &NoCutSceneReader;
					pp.memo = &p11Rig.memo;
					TextureRestore::Params pa = pp;
					pa.arena = &arena;

					arena.BeginFrame();
					pl_frame outP{}, outA{};
					Assert::IsTrue(modPriv.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(inTex, 16, 10, 6), pp, outP),
						Wide(modPriv.mod.LastError()).c_str());
					Assert::IsTrue(modArena.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(inTex, 16, 10, 6), pa, outA),
						Wide(modArena.mod.LastError()).c_str());
					Assert::IsFalse(modArena.mod.ScratchShort(), L"no arena shortage on P11 path");

					const Image gpuP = DownloadR16AsTenBitCodes(gpu, dev.dispatch, outP.planes[0].texture);
					const Image gpuA = DownloadR16AsTenBitCodes(gpu, dev.dispatch, outA.planes[0].texture);
					const Image cpuOut = cpuModel.Frame(inImg, pp);
					Assert::IsTrue(gpuP.v == gpuA.v, L"arena-backed fused/tiled TextureRestore is bit-identical to private");
					assertParityVsCpu(gpuP, cpuOut, inImg, step == 0 ? "uncropped P11 frame 1" : "uncropped P11 frame 2");
				}
				Assert::AreEqual(uint64_t(0), arena.Exhausted());
				Assert::AreEqual(uint64_t(0), arena.Shed());
				Assert::IsTrue(arena.Acquired() > uint64_t(0));
				arena.Release();
			}

			// Part B: Cropped localSplit reuse path (P3-OPPORTUNITY-2 + REP-06a crop uniforms) across two
			// consecutive different crops + ArenaRequests + dark-bar vs bright-bar bleed negative control.
			{
				auto applyBars = [&](const Image& src, int barPx, double barCode) {
					Image out = src;
					for (int y = 0; y < H; ++y)
						if (y < barPx || y >= H - barPx)
							for (int x = 0; x < W; ++x)
								out.at(x, y) = barCode;
					return out;
				};

				const Image f1Dark = applyBars(fineFrame, 16, 64.0);
				const Image f2DarkShift = applyBars(coarseFrame, 18, 64.0);
				const Image f1Bright = applyBars(fineFrame, 16, 880.0);
				const Image f2BrightShift = applyBars(coarseFrame, 18, 880.0);

				TexGuard t1Dark(gpu, UploadTextureRestoreImage(gpu, f1Dark));
				TexGuard t2Dark(gpu, UploadTextureRestoreImage(gpu, f2DarkShift));
				TexGuard t1Bright(gpu, UploadTextureRestoreImage(gpu, f1Bright));
				TexGuard t2Bright(gpu, UploadTextureRestoreImage(gpu, f2BrightShift));

				const pl_rect2df cropA{ 0.0f, 16.0f / float(H), 1.0f, float(H - 16) / float(H) };
				const pl_rect2df cropB{ 0.0f, 18.0f / float(H), 1.0f, float(H - 18) / float(H) };

				auto runCroppedPair = [&](const Image& img1, const Image& img2, pl_tex tex1, pl_tex tex2,
					bool useCrop, bool useArena, Image& out1, Image& out2) {
					VpvTestSupport::P11MemoRig p11Rig(gpu);
					p11Rig.Offer(811u, img1);
					p11Rig.Offer(812u, img2);
					GrainSplit::Gpu::VariantOwner variantOwner;
					Assert::IsTrue(variantOwner.Register(p11Rig.memo, W, H) == VpSkeleton::SkeletonMemo::Registration::Registered);

					VpSkeleton::PlTexBackend backend(gpu);
					VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
					if (useArena)
					{
						const auto reqs = TextureRestore::ArenaRequests(gpu, W, H, 0, 0, true);
						Assert::IsFalse(reqs.empty());
						Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(reqs, VpSkeleton::Tier::T2)));
					}
					TextureRestoreGuard mod(gpu);
					TextureRestore::Params p1, p2;
					p1.cap = p2.cap = 1.8;
					p1.colorDepth = p2.colorDepth = 10;
					p1.sourceHz = p2.sourceHz = 24.0;
					p1.sequence = 811u;
					p2.sequence = 812u;
					p1.sceneReader = p2.sceneReader = &NoCutSceneReader;
					p1.memo = p2.memo = &p11Rig.memo;   // cropped path triggers localSplit + P3-OPPORTUNITY-2 targets.low reuse
					if (useCrop) { p1.picture = cropA; p2.picture = cropB; }
					if (useArena) { p1.arena = p2.arena = &arena; }

					pl_frame o1{}, o2{};
					if (useArena) arena.BeginFrame();
					Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex1, 16, 10, 6), p1, o1, false),
						Wide(mod.mod.LastError()).c_str());
					out1 = DownloadR16AsTenBitCodes(gpu, dev.dispatch, o1.planes[0].texture);

					if (useArena) arena.BeginFrame();
					Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex2, 16, 10, 6), p2, o2, false),
						Wide(mod.mod.LastError()).c_str());
					out2 = DownloadR16AsTenBitCodes(gpu, dev.dispatch, o2.planes[0].texture);

					if (useArena)
					{
						Assert::IsFalse(mod.mod.ScratchShort(), L"arena-backed localSplit must not short");
						Assert::AreEqual(uint64_t(0), arena.Exhausted());
						Assert::AreEqual(uint64_t(0), arena.Shed());
						arena.Release();
					}
				};

				Image cropDark1, cropDark2, cropArena1, cropArena2, cropBright1, cropBright2;
				runCroppedPair(f1Dark, f2DarkShift, t1Dark.tex, t2Dark.tex, true, false, cropDark1, cropDark2);
				runCroppedPair(f1Dark, f2DarkShift, t1Dark.tex, t2Dark.tex, true, true, cropArena1, cropArena2);
				runCroppedPair(f1Bright, f2BrightShift, t1Bright.tex, t2Bright.tex, true, false, cropBright1, cropBright2);

				// The bit-exactness claim of this path rests on GPU-vs-GPU 0-ULP controls only: arena vs private here, and the
				// R16-bounded reuse vs non-reuse control (TextureRestoreLocalLowReuseMatchesFusedPathOnShiftedCrops). The CPU
				// comparison below is a tolerance check against an untouched reference, never a bit-exactness proof.
				Assert::IsTrue(cropDark1.v == cropArena1.v && cropDark2.v == cropArena2.v,
					L"cropped localSplit with ArenaRequests matches private bit-for-bit across crop shift");

				// P6-GRAIN-TESTS item 4 (FP M-11, owner rule OD-10: one untouched reference, never aligned to the GPU). 024be68f6
				// border-replicated the CPU input to mimic the GPU's PIC_LO / PIC_HI clamp and still failed (31 vs 27 pixels over
				// 0.5 code at cropB). The reference now gets the untouched frames (bars included), exactly what the GPU was given.
				// The active rect is split by the clamp/replicate support, computed in-test from the reference itself: RING = the
				// active pixels whose Model output differs between the untouched input and the bar-replicated input (the bars reach
				// the uncropped Model there); INTERIOR = the rest (bit-identical reference either way). The replicated run is used
				// ONLY to size the ring's allowance, never as the reference.
				// Interior bound per pixel (derived; u = 2^-24, M = 1023 codes, the 10-bit range every input and band value lies in):
				//   qOut  = 0.6 / 64 code: R16 output (one unorm step = 1/64 code; D3D11 float -> unorm tolerance 0.6 step); the
				//           Model's output is an unquantised double.
				//   eD1 / eD2: FP32 band errors: input read 3 u M; G1 = 2 passes of n1 = 2 Radius1 + 1 taps, (n1 + 2) u M each; the
				//           low band (localSplit's half plane 4 u M, 2 passes of n2 = 2 HalfRadius(kSigmaBase s) + 1 taps, bilinear 6 u M,
				//           low_scale 1 u M); one rounding per difference (2 u M). The gains multiply them: (cap - 1) (2 eD1 + eD2).
				//   eExpr = 8 u M (1 + 3 cap): the APPLY expression (eight roundings on terms <= M (1 + 3 cap)).
				//   deltaS = 1e-3: the relative precision to which the producer's block statistics (N, e1, e2, e3) are asserted
				//           against the CPU law (GrainSplitV3GpuTests::V3GpuMatchesCpuReference). The gains are square roots of
				//           ratios of smoothed statistics (first-order relative error <= deltaS) and f's relative sensitivity is
				//           <= 2 deltaS in its unclamped range (kappa N / e <= 1): deltaS (cap (|dd1| + |dd2|) + 2 (cap - 1) |dd1|).
				//   Assumed, not bounded: identical tile-level discrete decisions (restart flags, NLF keys). A flip there is a real
				//   GPU-vs-reference difference and is reported, never absorbed.
				// Ring bound = |Model(untouched) - Model(replicated)| + the interior bound (triangle inequality through the
				// replicated reference, which is what the GPU clamp approximates).
				// Negative control (production): the same GPU path on a frame 2 bumped by +1 code on interior rows must violate
				// the interior bound against the unbumped reference.
				const double trCap = 1.8;
				const double trScale = TextureRestore::Scale(static_cast<double>(H));
				const double u = 1.0 / 16777216.0, M = 1023.0;
				const double n1 = 2.0 * TextureRestore::Radius1(trScale) + 1.0;
				const double n2 = 2.0 * TextureRestore::HalfRadius(VpUnit::BandFromBase::kSigmaBase * trScale) + 1.0;
				const double eY = 3.0 * u * M;
				const double eG1 = eY + 2.0 * (n1 + 2.0) * u * M;
				const double eLow = eY + 4.0 * u * M + 2.0 * (n2 + 2.0) * u * M + 6.0 * u * M + u * M;
				const double eD1 = eY + eG1 + 2.0 * u * M;
				const double eD2 = eG1 + eLow + 2.0 * u * M;
				const double eExpr = 8.0 * u * M * (1.0 + 3.0 * trCap);
				const double qOut = 0.6 / 64.0;
				const double deltaS = 1e-3;
				auto interiorBound = [&](double dd1, double dd2) {
					const double a1 = std::fabs(dd1), a2 = std::fabs(dd2);
					return qOut + eExpr + (trCap - 1.0) * (2.0 * eD1 + eD2) + deltaS * (trCap * (a1 + a2) + 2.0 * (trCap - 1.0) * a1);
				};
				auto replicateCropBars = [&](const Image& src, int barPx) {
					Image out = src;
					for (int y = 0; y < barPx; ++y)
						for (int x = 0; x < W; ++x)
							out.at(x, y) = src.at(x, barPx);
					for (int y = H - barPx; y < H; ++y)
						for (int x = 0; x < W; ++x)
							out.at(x, y) = src.at(x, H - barPx - 1);
					return out;
				};
				struct CropParity
				{
					size_t interior = 0, ring = 0, interiorViolations = 0, ringViolations = 0;
					double worstInterior = 0.0, worstRing = 0.0;
					std::string firstInterior, firstRing;
				};
				auto cropParity = [&](const Image& gpuImg, const Image& cpuU, const Image& cpuR, const Image& inU, const Image& inR,
					int barPx) {
					CropParity r;
					const TextureRestoreModel::Bands bU = TextureRestoreModel::MakeBands(inU, trScale);
					const TextureRestoreModel::Bands bR = TextureRestoreModel::MakeBands(inR, trScale);
					for (int y = barPx; y < H - barPx; ++y)
						for (int x = 0; x < W; ++x)
						{
							const double g1u = bU.g1.at(x, y), g1r = bR.g1.at(x, y);
							const double dd1 = (std::max)(std::fabs(inU.at(x, y) - g1u), std::fabs(inR.at(x, y) - g1r));
							const double dd2 = (std::max)(std::fabs(g1u - TextureRestoreModel::LowAt(bU.low2, x, y)),
								std::fabs(g1r - TextureRestoreModel::LowAt(bR.low2, x, y)));
							const double bInt = interiorBound(dd1, dd2);
							const double d = std::fabs(gpuImg.at(x, y) - cpuU.at(x, y));
							char where[160];
							std::snprintf(where, sizeof where, "(%d,%d) gpu %.6f ref %.6f diff %.6f", x, y, gpuImg.at(x, y), cpuU.at(x, y), d);
							if (cpuU.at(x, y) == cpuR.at(x, y))
							{
								++r.interior;
								r.worstInterior = (std::max)(r.worstInterior, d);
								if (!(d <= bInt) && r.interiorViolations++ == 0)
									r.firstInterior = std::string(where) + " bound " + std::to_string(bInt);
							}
							else
							{
								++r.ring;
								r.worstRing = (std::max)(r.worstRing, d);
								const double bRing = std::fabs(cpuU.at(x, y) - cpuR.at(x, y)) + bInt;
								if (!(d <= bRing) && r.ringViolations++ == 0)
									r.firstRing = std::string(where) + " bound " + std::to_string(bRing);
							}
						}
					return r;
				};
				// expectRing: frame 1 (cropA, no history) and frame 2 (cropA -> cropB shift, history reset) restart (r = cur, every gain
				// clamps to exactly 1), so the reference is the input on active rows either way and the ring is NECESSARILY empty -
				// asserted strictly (ring == 0). Consecutive frame 3 on cropB (fine -> coarse, non-reset) carries high-energy history
				// with real gains > 1.0, so the bars must reach the untouched reference (ring non-empty).
				auto assertCropParity = [&](const CropParity& r, const char* label, bool expectRing) {
					char line[256];
					std::snprintf(line, sizeof line, "%s: interior %zu px (worst %.6f codes, %zu over), ring %zu px (worst %.6f codes, %zu over)",
						label, r.interior, r.worstInterior, r.interiorViolations, r.ring, r.worstRing, r.ringViolations);
					Logger::WriteMessage((std::string(line) + "\n").c_str());
					if (expectRing)
						Assert::IsTrue(r.ring > 0u, Wide(std::string(label) + ": the bars must reach the untouched reference (ring non-empty)").c_str());
					else
						Assert::AreEqual(static_cast<size_t>(0), r.ring,
							Wide(std::string(label) + ": no history, unit gains: the bars cannot reach the reference (ring empty)").c_str());
					Assert::IsTrue(r.interior > 0u, Wide(std::string(label) + ": interior non-empty").c_str());
					Assert::AreEqual(static_cast<size_t>(0), r.interiorViolations,
						Wide(std::string(label) + ": interior within the derived FP32 bound; first " + r.firstInterior).c_str());
					Assert::AreEqual(static_cast<size_t>(0), r.ringViolations,
						Wide(std::string(label) + ": ring within clamp-vs-replicate + FP32 bound; first " + r.firstRing).c_str());
				};
				TextureRestore::Params cp1, cp2;
				cp1.cap = cp2.cap = trCap; cp1.colorDepth = cp2.colorDepth = 10; cp1.sourceHz = cp2.sourceHz = 24.0;
				cp1.sequence = 811u; cp2.sequence = 812u;
				cp1.sceneReader = cp2.sceneReader = &NoCutSceneReader;
				cp1.picture = cropA; cp2.picture = cropB;
				const Image rep1 = replicateCropBars(f1Dark, 16);
				const Image rep2 = replicateCropBars(f2DarkShift, 18);
				TextureRestoreModel::Model cpuCrop;
				const Image cpu1 = cpuCrop.Frame(f1Dark, cp1);
				const Image cpu2 = cpuCrop.Frame(f2DarkShift, cp2);
				TextureRestoreModel::Model cpuCropReplicated;
				const Image rcpu1 = cpuCropReplicated.Frame(rep1, cp1);
				const Image rcpu2 = cpuCropReplicated.Frame(rep2, cp2);
				assertCropParity(cropParity(cropDark1, cpu1, rcpu1, f1Dark, rep1, 16), "cropped localSplit frame 1 (cropA)", false);
				{
					// Frame 1 (restart, unit gains): the GPU output is the input bit for bit on every active row (the stored R16 input
					// read back through the same download as the output, so both sides carry identical unorm -> code conversion).
					const Image in1 = DownloadR16AsTenBitCodes(gpu, dev.dispatch, t1Dark.tex);
					size_t changed = 0;
					std::string firstChanged;
					for (int y = 16; y < H - 16; ++y)
						for (int x = 0; x < W; ++x)
							if (cropDark1.at(x, y) != in1.at(x, y) && changed++ == 0)
							{
								char where[160];
								std::snprintf(where, sizeof where, "(%d,%d) gpu %.6f input %.6f", x, y, cropDark1.at(x, y), in1.at(x, y));
								firstChanged = where;
							}
					Assert::AreEqual(static_cast<size_t>(0), changed,
						Wide("cropped localSplit frame 1 (cropA): no history -> GPU output bit-identical to the input on active rows; first " +
							firstChanged).c_str());
				}
				// Frame 2 shifts cropA -> cropB, which must reset IIR history (matching DetailPulse / SWEEP2B-14).
				const CropParity p2 = cropParity(cropDark2, cpu2, rcpu2, f2DarkShift, rep2, 18);
				assertCropParity(p2, "cropped localSplit frame 2 (cropB shifted 2px, history reset)", false);

				// Consecutive cropB sequence ordered fine -> coarse: Frame 2 shifts cropA -> cropB (history reset) with fineFrame
				// to seed high-energy IIR history on cropB; Frame 3 continues consecutively on cropB with coarseFrame so
				// TextureRestore applies real gains > 1.0 and bars reach the untouched reference (non-zero ring).
				{
					const Image f2DarkFine = applyBars(fineFrame, 18, 64.0);
					const Image& f3Dark = f2DarkShift;   // applyBars(coarseFrame, 18, 64.0)
					const Image rep2Fine = replicateCropBars(f2DarkFine, 18);
					const Image& rep3 = rep2;
					TexGuard t2DarkFine(gpu, UploadTextureRestoreImage(gpu, f2DarkFine));
					VpvTestSupport::P11MemoRig p11Rig3(gpu);
					p11Rig3.Offer(811u, f1Dark);
					p11Rig3.Offer(812u, f2DarkFine);
					p11Rig3.Offer(813u, f3Dark);
					GrainSplit::Gpu::VariantOwner variantOwner3;
					Assert::IsTrue(variantOwner3.Register(p11Rig3.memo, W, H) == VpSkeleton::SkeletonMemo::Registration::Registered);
					TextureRestoreGuard mod3(gpu);
					TextureRestore::Params cp3 = cp2;
					cp3.sequence = 813u;
					cp3.picture = cropB;
					TextureRestore::Params gp1 = cp1, gp2 = cp2, gp3 = cp3;
					gp1.memo = gp2.memo = gp3.memo = &p11Rig3.memo;
					pl_frame o1{}, o2{}, o3{};
					Assert::IsTrue(mod3.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(t1Dark.tex, 16, 10, 6), gp1, o1, false),
						Wide(mod3.mod.LastError()).c_str());
					(void)DownloadR16AsTenBitCodes(gpu, dev.dispatch, o1.planes[0].texture);
					Assert::IsTrue(mod3.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(t2DarkFine.tex, 16, 10, 6), gp2, o2, false),
						Wide(mod3.mod.LastError()).c_str());
					const Image cropDark2Fine = DownloadR16AsTenBitCodes(gpu, dev.dispatch, o2.planes[0].texture);
					Assert::IsTrue(mod3.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(t2Dark.tex, 16, 10, 6), gp3, o3, false),
						Wide(mod3.mod.LastError()).c_str());
					const Image cropDark3 = DownloadR16AsTenBitCodes(gpu, dev.dispatch, o3.planes[0].texture);
					const Image in3 = DownloadR16AsTenBitCodes(gpu, dev.dispatch, t2Dark.tex);
					TextureRestoreModel::Model cpuSeq, cpuSeqReplicated;
					(void)cpuSeq.Frame(f1Dark, cp1);
					const Image cpu2Fine = cpuSeq.Frame(f2DarkFine, cp2);
					const Image cpu3 = cpuSeq.Frame(f3Dark, cp3);
					(void)cpuSeqReplicated.Frame(rep1, cp1);
					const Image rcpu2Fine = cpuSeqReplicated.Frame(rep2Fine, cp2);
					const Image rcpu3 = cpuSeqReplicated.Frame(rep3, cp3);
					const CropParity p2Fine = cropParity(cropDark2Fine, cpu2Fine, rcpu2Fine, f2DarkFine, rep2Fine, 18);
					assertCropParity(p2Fine, "cropped localSplit frame 2 (cropB shifted 2px, fine seed, history reset)", false);
					const CropParity p3 = cropParity(cropDark3, cpu3, rcpu3, f3Dark, rep3, 18);
					assertCropParity(p3, "cropped localSplit frame 3 (cropB consecutive, fine->coarse)", true);
					const CropParity p3NoGain = cropParity(in3, cpu3, rcpu3, f3Dark, rep3, 18);
					char line3[160];
					std::snprintf(line3, sizeof line3, "frame 3 no-gain control (unrestored input): interior violations %zu of %zu\n",
						p3NoGain.interiorViolations, p3NoGain.interior);
					Logger::WriteMessage(line3);
					Assert::IsTrue(p3NoGain.interiorViolations > 0u,
						L"cropped localSplit frame 3 (cropB consecutive, fine->coarse): unrestored input must exceed the derived interior bound");
				}

				// Negative control: frame 2 bumped by +1 code on rows H/2 - 8 .. H/2 + 7 (interior rows, 46 rows from either bar),
				// run through the same GPU path, against the unbumped reference: the interior bound must see it.
				{
					Image bumped = f2DarkShift;
					for (int y = H / 2 - 8; y < H / 2 + 8; ++y)
						for (int x = 0; x < W; ++x)
							bumped.at(x, y) = bumped.at(x, y) + 1.0;
					TexGuard tBumped(gpu, UploadTextureRestoreImage(gpu, bumped));
					Image bump1, bump2;
					runCroppedPair(f1Dark, bumped, t1Dark.tex, tBumped.tex, true, false, bump1, bump2);
					const CropParity nb = cropParity(bump2, cpu2, rcpu2, f2DarkShift, rep2, 18);
					char line[160];
					std::snprintf(line, sizeof line, "negative control (+1 code bump): interior violations %zu of %zu\n", nb.interiorViolations, nb.interior);
					Logger::WriteMessage(line);
					Assert::IsTrue(nb.interiorViolations > 0u, L"negative control: a +1-code interior bump must violate the interior bound");
				}

				// Verify ZERO bar bleed across active crop boundary (dark bar 64 vs bright bar 880).
				double maxBorderBleedCropped = 0.0;
				for (int y = 18; y < 22; ++y)
					for (int x = 0; x < W; ++x)
						maxBorderBleedCropped = (std::max)(maxBorderBleedCropped,
							std::fabs(cropDark2.at(x, y) - cropBright2.at(x, y)));
				Assert::IsTrue(maxBorderBleedCropped <= 0.05,
					Wide("cropped localSplit bar bleed must be <= 0.05 code (got " + std::to_string(maxBorderBleedCropped) + ")").c_str());

				// Same-input negative control (Rule 3): uncropped run on exact same dark vs bright bar textures bleeds strongly!
				Image uncropDark1, uncropDark2, uncropBright1, uncropBright2;
				runCroppedPair(f1Dark, f2DarkShift, t1Dark.tex, t2Dark.tex, false, false, uncropDark1, uncropDark2);
				runCroppedPair(f1Bright, f2BrightShift, t1Bright.tex, t2Bright.tex, false, false, uncropBright1, uncropBright2);
				double maxBorderBleedUncropped = 0.0;
				for (int y = 18; y < 22; ++y)
					for (int x = 0; x < W; ++x)
						maxBorderBleedUncropped = (std::max)(maxBorderBleedUncropped,
							std::fabs(uncropDark2.at(x, y) - uncropBright2.at(x, y)));
				Assert::IsTrue(maxBorderBleedUncropped > 1.5,
					Wide("negative control: uncropped dark vs bright bar must bleed > 1.5 codes into active border (got "
						+ std::to_string(maxBorderBleedUncropped) + ")").c_str());
			}
		}

		// Opus M-3 same-input GPU-vs-GPU control: prove P3-OPPORTUNITY-2 localSplit low-band reuse
		// (R16_UNORM, canReuseLocalLow=true) matches TextureRestore's own fused MakeLow2 path
		// (R32F, canReuseLocalLow=false) on the exact same cropA and cropB frames within the derived
		// R16_UNORM half-LSB quantization + float32 ULP bound ((0.5 / 64.0) + 1e-3 codes), while
		// applying a non-trivial active-crop restoration delta.
		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreLocalLowReuseMatchesFusedPathOnShiftedCrops)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreLocalLowReuseMatchesFusedPathOnShiftedCrops)
		{
			using TextureRestoreModel::Image;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 192, H = 180;
			const Image scene = MakeTextureRestoreScene(W, H, 7701u);
			const Image fineFrame = CoarseQuantize8x8(scene, 4.0);
			const Image coarseFrame = CoarseQuantize8x8(scene, 26.0);
			auto applyBars = [&](const Image& src, int barPx, double barCode) {
				Image out = src;
				for (int y = 0; y < H; ++y)
					if (y < barPx || y >= H - barPx)
						for (int x = 0; x < W; ++x)
							out.at(x, y) = barCode;
				return out;
			};
			const Image f1Dark = applyBars(fineFrame, 16, 64.0);
			const Image f2DarkCoarse = applyBars(coarseFrame, 18, 64.0);
			const Image f3DarkFine = applyBars(fineFrame, 18, 64.0);
			const Image f4DarkCoarse = applyBars(coarseFrame, 18, 64.0);

			auto uploadAsFloatCodes = [&](const Image& img) {
				std::vector<float> vals(static_cast<size_t>(W) * static_cast<size_t>(H));
				for (size_t i = 0; i < vals.size(); ++i)
				{
					const long q = std::lround((std::min)(1023.0, (std::max)(0.0, img.v[i])));
					vals[i] = static_cast<float>(q) / 1023.0f;
				}
				return UploadR32F(gpu, vals, W, H);
			};

			TexGuard t1Unorm(gpu, UploadTextureRestoreImage(gpu, f1Dark));
			TexGuard t2Unorm(gpu, UploadTextureRestoreImage(gpu, f2DarkCoarse));
			TexGuard t3Unorm(gpu, UploadTextureRestoreImage(gpu, f3DarkFine));
			TexGuard t4Unorm(gpu, UploadTextureRestoreImage(gpu, f4DarkCoarse));
			TexGuard t1Float(gpu, uploadAsFloatCodes(f1Dark));
			TexGuard t2Float(gpu, uploadAsFloatCodes(f2DarkCoarse));
			TexGuard t3Float(gpu, uploadAsFloatCodes(f3DarkFine));
			TexGuard t4Float(gpu, uploadAsFloatCodes(f4DarkCoarse));

			const pl_rect2df cropA{ 0.0f, 16.0f / float(H), 1.0f, float(H - 16) / float(H) };
			const pl_rect2df cropB{ 0.0f, 18.0f / float(H), 1.0f, float(H - 18) / float(H) };

			auto runSeq = [&](pl_tex tex1, pl_tex tex2, pl_tex tex3, pl_tex tex4, bool isFloat,
				Image& out1, Image& out2, Image& out3, Image& out4) {
				VpvTestSupport::P11MemoRig p11Rig(gpu);
				p11Rig.Offer(821u, f1Dark);
				p11Rig.Offer(822u, f2DarkCoarse);
				p11Rig.Offer(823u, f3DarkFine);
				p11Rig.Offer(824u, f4DarkCoarse);
				GrainSplit::Gpu::VariantOwner variantOwner;
				Assert::IsTrue(variantOwner.Register(p11Rig.memo, W, H) == VpSkeleton::SkeletonMemo::Registration::Registered);

				TextureRestoreGuard mod(gpu);
				TextureRestore::Params p1, p2, p3, p4;
				p1.cap = p2.cap = p3.cap = p4.cap = 1.8;
				p1.colorDepth = p2.colorDepth = p3.colorDepth = p4.colorDepth = 10;
				p1.sourceHz = p2.sourceHz = p3.sourceHz = p4.sourceHz = 24.0;
				p1.sequence = 821u; p2.sequence = 822u; p3.sequence = 823u; p4.sequence = 824u;
				p1.sceneReader = p2.sceneReader = p3.sceneReader = p4.sceneReader = &NoCutSceneReader;
				p1.memo = p2.memo = p3.memo = p4.memo = &p11Rig.memo;
				p1.picture = cropA; p2.picture = cropB; p3.picture = cropB; p4.picture = cropB;

				const int sDepth = isFloat ? 32 : 16;
				const int bShift = isFloat ? 0 : 6;
				auto dlCodes = [&](pl_tex t) {
					const std::vector<float> rgba = DownloadRgba32F(gpu, dev.dispatch, t);
					Image im(W, H);
					const double scaleToCodes = isFloat ? 1023.0 : (65535.0 / 64.0);
					for (int y = 0; y < H; ++y)
						for (int x = 0; x < W; ++x)
							im.at(x, y) = static_cast<double>(rgba[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4u]) * scaleToCodes;
					return im;
				};
				// Download immediately after each Apply because TextureRestore::Module::Apply reuses a single persistent output texture (m.out).
				pl_frame o1{}, o2{}, o3{}, o4{};
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex1, sDepth, 10, bShift), p1, o1, false),
					Wide(mod.mod.LastError()).c_str());
				out1 = dlCodes(o1.planes[0].texture);
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex2, sDepth, 10, bShift), p2, o2, false),
					Wide(mod.mod.LastError()).c_str());
				out2 = dlCodes(o2.planes[0].texture);
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex3, sDepth, 10, bShift), p3, o3, false),
					Wide(mod.mod.LastError()).c_str());
				out3 = dlCodes(o3.planes[0].texture);
				Assert::IsTrue(mod.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex4, sDepth, 10, bShift), p4, o4, false),
					Wide(mod.mod.LastError()).c_str());
				out4 = dlCodes(o4.planes[0].texture);
				Assert::AreEqual(4ull, mod.mod.LocalSplitRuns(), L"all 4 frames must execute the localSplit path");
			};

			Image reuse1, reuse2, reuse3, reuse4, fused1, fused2, fused3, fused4;
			runSeq(t1Unorm.tex, t2Unorm.tex, t3Unorm.tex, t4Unorm.tex, false, reuse1, reuse2, reuse3, reuse4);
			runSeq(t1Float.tex, t2Float.tex, t3Float.tex, t4Float.tex, true, fused1, fused2, fused3, fused4);

			auto maxActiveDiff = [&](const Image& a, const Image& b, int barPx) {
				double worst = 0.0;
				for (int y = barPx; y < H - barPx; ++y)
					for (int x = 0; x < W; ++x)
						worst = (std::max)(worst, std::fabs(a.at(x, y) - b.at(x, y)));
				return worst;
			};
			// Both cropA and cropB must agree to R16_UNORM half-LSB output quantization (0.5 / 64 = 0.0078125 codes)
			// plus 1e-3 float32 ULP margin (since UNORM writes R16_UNORM while R32F writes unquantized float32),
			// proving P3-OPPORTUNITY-2 localSplit low-band reuse is mathematically neutral vs non-reuse fused path.
			constexpr double kR16HalfLsbPlusUlp = (0.5 / 64.0) + 1e-3;
			const double diff1 = maxActiveDiff(reuse1, fused1, 16);
			const double diff2 = maxActiveDiff(reuse2, fused2, 18);
			const double diff3 = maxActiveDiff(reuse3, fused3, 18);
			const double diff4 = maxActiveDiff(reuse4, fused4, 18);
			// Frame 1 seeds high-energy fineFrame on cropA; Frame 2 shifts cropA -> cropB with coarseFrame,
			// non-vacuously proving the crop shift resets IIR history to unit gains instead of restoring from cropA.
			const double activeDelta2 = maxActiveDiff(reuse2, f2DarkCoarse, 18);
			Assert::IsTrue(activeDelta2 <= kR16HalfLsbPlusUlp,
				Wide("cropA -> cropB shift must reset history to unit gains (got " + std::to_string(activeDelta2) + " codes)").c_str());
			// Frame 3 re-seeds high-energy fineFrame on cropB; Frame 4 stays at cropB (fine -> coarse),
			// verifying non-unit IIR restoration delta (> 2.0 codes) and reuse parity.
			const double activeDelta4 = maxActiveDiff(reuse4, f4DarkCoarse, 18);
			Assert::IsTrue(activeDelta4 > 2.0,
				Wide("consecutive cropB frames must apply non-trivial restoration delta (got " + std::to_string(activeDelta4) + " codes)").c_str());
			Assert::IsTrue(diff1 <= kR16HalfLsbPlusUlp, Wide("cropA seed reuse vs non-reuse max diff=" + std::to_string(diff1) + " codes").c_str());
			Assert::IsTrue(diff2 <= kR16HalfLsbPlusUlp, Wide("cropB reset reuse vs non-reuse max diff=" + std::to_string(diff2) + " codes").c_str());
			Assert::IsTrue(diff3 <= kR16HalfLsbPlusUlp, Wide("cropB re-seed reuse vs non-reuse max diff=" + std::to_string(diff3) + " codes").c_str());
			Assert::IsTrue(diff4 <= kR16HalfLsbPlusUlp, Wide("cropB consecutive reuse vs non-reuse max diff=" + std::to_string(diff4) + " codes").c_str());
		}

		// REP-15 (!SPLIT corner-reuse edge-stop on odd 131x97 including borders x=0, w-1, y=0, h-1) +
		// REP-05 (SPLIT with active crop, grain preservation, & bar-bleed negative control). CF-D A: the private SplitLowBand is
		// deleted; part B now runs the split on the SHARED products (kBandMemo + P11; their crop variants on the cropped frames).
		BEGIN_TEST_METHOD_ATTRIBUTE(VpDebanderNotSplitEdgeStopBorderAndSplitShmemCropParity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpDebanderNotSplitEdgeStopBorderAndSplitShmemCropParity)
		{
			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			// Part A: REP-15 !SPLIT corner-reuse edge-stop on odd 131x97 including all 4 frame borders.
			{
				const int W = 131, H = 97;
				std::vector<uint16_t> codes(static_cast<size_t>(W) * static_cast<size_t>(H), 0u);
				for (int y = 0; y < H; ++y)
				{
					for (int x = 0; x < W; ++x)
					{
						int c = 0;
						if (x < 65)
							c = 4 * (90 + x / 16);   // smooth 4-code banding staircase (360, 364, 368, 372, 376)
						else
							c = 580;                 // sharp +204-code high-contrast step edge at x=65
						// Sharp 1-px border steps at all 4 image edges to catch unclamped pts-0.5 corner indexing!
						if (x == 0) c = 200;
						if (x == W - 1) c = 820;
						if (y == 0 && x >= 10 && x < 55) c = 760;
						if (y == H - 1 && x >= 10 && x < 55) c = 160;
						codes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] = static_cast<uint16_t>(c);
					}
				}
				TexGuard srcTex(gpu, UploadUnormLuma(gpu, codes, W, H, 10));

				DebanderGuard deb(gpu);
				VpDebander::Params p;
				p.thresholdCodes = 6.0;
				p.colorDepth = 10;
				p.radiusScale = 1.0;
				p.grainGuard = false;
				p.grainSplit = false;   // forces !SPLIT path (REP-15 corner-reuse bilinear + edge-stop)
				pl_frame out{};
				Assert::IsTrue(deb.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(srcTex.tex, 16, 10, 6), p, out),
					Wide(deb.mod.LastError()).c_str());
				const TextureRestoreModel::Image got = DownloadR16AsTenBitCodes(gpu, dev.dispatch, out.planes[0].texture);

				// (a) Smooth banding staircase in left interior IS reduced.
				auto staircaseRms = [&](const std::function<double(int, int)>& at) {
					std::vector<double> col;
					for (int x = 12; x < 52; ++x)
					{
						double s = 0.0;
						for (int y = 16; y < H - 16; ++y) s += at(x, y);
						col.push_back(s / static_cast<double>(H - 32));
					}
					double sx = 0, sy = 0, sxx = 0, sxy = 0;
					const double k = static_cast<double>(col.size());
					for (size_t i = 0; i < col.size(); ++i) { sx += i; sy += col[i]; sxx += double(i) * i; sxy += i * col[i]; }
					const double b = (k * sxy - sx * sy) / (k * sxx - sx * sx), a = (sy - b * sx) / k;
					double e = 0.0;
					for (size_t i = 0; i < col.size(); ++i) { const double d = col[i] - a - b * i; e += d * d; }
					return std::sqrt(e / k);
				};
				const double rmsIn = staircaseRms([&](int x, int y) { return static_cast<double>(codes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)]); });
				const double rmsOut = staircaseRms([&](int x, int y) { return got.at(x, y); });
				Assert::IsTrue(rmsOut < 0.70 * rmsIn,
					Wide("!SPLIT debander must reduce smooth banding ramp (in=" + std::to_string(rmsIn) + " out=" + std::to_string(rmsOut) + ")").c_str());

				// (b) Sharp step edge at x=64/65 AND all 4 border steps strictly preserved (<= 1.0 code drift).
				double worstEdgeDrift = 0.0;
				for (int y = 16; y < H - 16; ++y)
				{
					worstEdgeDrift = (std::max)(worstEdgeDrift, std::fabs(got.at(64, y) - static_cast<double>(codes[static_cast<size_t>(y) * static_cast<size_t>(W) + 64u])));
					worstEdgeDrift = (std::max)(worstEdgeDrift, std::fabs(got.at(65, y) - static_cast<double>(codes[static_cast<size_t>(y) * static_cast<size_t>(W) + 65u])));
					worstEdgeDrift = (std::max)(worstEdgeDrift, std::fabs(got.at(0, y) - 200.0));
					worstEdgeDrift = (std::max)(worstEdgeDrift, std::fabs(got.at(W - 1, y) - 820.0));
				}
				for (int x = 12; x < 52; ++x)
				{
					worstEdgeDrift = (std::max)(worstEdgeDrift, std::fabs(got.at(x, 0) - 760.0));
					worstEdgeDrift = (std::max)(worstEdgeDrift, std::fabs(got.at(x, H - 1) - 160.0));
				}
				Assert::IsTrue(worstEdgeDrift <= 1.0,
					Wide("REP-15 !SPLIT sharp step & border drift must be <= 1.0 code (got " + std::to_string(worstEdgeDrift) + ")").c_str());

				// (c) Same-input negative control (Rule 3): naive un-stopped 4-tap cross blur on exact same plane smears x=64/65 edge heavily!
				double naiveEdgeDrift = 0.0;
				auto sampleClamped = [&](int x, int y) {
					const int cx = (std::max)(0, (std::min)(W - 1, x));
					const int cy = (std::max)(0, (std::min)(H - 1, y));
					return static_cast<double>(codes[static_cast<size_t>(cy) * static_cast<size_t>(W) + static_cast<size_t>(cx)]);
				};
				for (int y = 16; y < H - 16; ++y)
				{
					const double naive = 0.25 * (sampleClamped(64 - 8, y) + sampleClamped(64 + 8, y)
						+ sampleClamped(64, y - 8) + sampleClamped(64, y + 8));
					naiveEdgeDrift = (std::max)(naiveEdgeDrift, std::fabs(naive - sampleClamped(64, y)));
				}
				Assert::IsTrue(naiveEdgeDrift > 25.0,
					Wide("negative control: un-stopped blur must smear sharp edge by >25 codes (got " + std::to_string(naiveEdgeDrift) + ")").c_str());
			}

			// Part B: REP-05 SPLIT on odd 193x115 with active crop, on the shared kBandMemo + P11 (CF-D A; was the private shmem
			// SplitLowBand). The bars and bleed bars are unchanged: the shared low band must honour the crop as the private one did.
			{
				const int W = 193, H = 115, BAR = 16;
				auto buildSplitPlane = [&](uint16_t barCode) {
					std::vector<uint16_t> codes(static_cast<size_t>(W) * static_cast<size_t>(H), barCode);
					std::mt19937 rng(7901u);
					std::normal_distribution<double> grain(0.0, 4.0);
					for (int y = BAR; y < H - BAR; ++y)
					{
						for (int x = 0; x < W; ++x)
						{
							double v = (x < W / 2)
								? (4.0 * (100 + x / 16))                           // smooth banded ramp
								: (460.0 + 4.0 * ((x - W / 2) / 16) + grain(rng)); // banded ramp + planted fine grain
							codes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)] =
								static_cast<uint16_t>((std::min)(960L, (std::max)(64L, std::lround(v))));
						}
					}
					return codes;
				};

				// Moderate +-14-code bar contrast stays inside the blurred edge-stop transition so uncropped
				// SplitLowBand measurably bleeds bar levels into y in [BAR, BAR + 12], while cropped mode stays 0.0.
				const std::vector<uint16_t> darkCodes = buildSplitPlane(386u);
				const std::vector<uint16_t> brightCodes = buildSplitPlane(414u);
				TexGuard darkTex(gpu, UploadUnormLuma(gpu, darkCodes, W, H, 10));
				TexGuard brightTex(gpu, UploadUnormLuma(gpu, brightCodes, W, H, 10));

				auto runSplitDeband = [&](pl_tex tex, const std::vector<uint16_t>& planeCodes, pl_rect2df crop) {
					std::vector<int> codes10(planeCodes.begin(), planeCodes.end());
					VpvTestSupport::DebandSharedProducts products(gpu, VpvTestSupport::DebandSharedProducts::kBandMemo
						| VpvTestSupport::DebandSharedProducts::kP11, W, H);
					products.Offer(1u, MakeLumaPlFrame(tex, 16, 10, 6, PL_COLOR_LEVELS_LIMITED), &codes10);
					DebanderGuard deb(gpu);
					VpDebander::Params p;
					p.thresholdCodes = 8.0;
					p.colorDepth = 10;
					p.radiusScale = 1.0;
					p.grainGuard = true;
					p.grainSplit = true;
					p.memo = products.Memo();
					p.sequence = 1u;
					pl_frame out{};
					Assert::IsTrue(deb.mod.Apply(gpu, dev.dispatch, MakeLumaPlFrame(tex, 16, 10, 6, PL_COLOR_LEVELS_LIMITED, crop), p, out),
						Wide(deb.mod.LastError()).c_str());
					Assert::IsTrue(VpvTestSupport::PauseReason(deb.mod).empty(), Wide("served: " + VpvTestSupport::PauseReason(deb.mod)).c_str());
					return DownloadR16AsTenBitCodes(gpu, dev.dispatch, out.planes[0].texture);
				};

				const pl_rect2df activeCrop{ 0.0f, float(BAR), float(W), float(H - BAR) };
				const TextureRestoreModel::Image outCropDark = runSplitDeband(darkTex.tex, darkCodes, activeCrop);
				const TextureRestoreModel::Image outCropBright = runSplitDeband(brightTex.tex, brightCodes, activeCrop);
				const TextureRestoreModel::Image outUncropDark = runSplitDeband(darkTex.tex, darkCodes, pl_rect2df{});
				const TextureRestoreModel::Image outUncropBright = runSplitDeband(brightTex.tex, brightCodes, pl_rect2df{});

				// 1. Smooth active ramp is debanded while right-half fine grain high-frequency energy is preserved.
				auto highFreqEnergy = [&](const std::function<double(int, int)>& at) {
					double e = 0.0;
					int n = 0;
					for (int y = BAR + 12; y < H - BAR - 12; ++y)
						for (int x = W / 2 + 12; x < W - 12; ++x)
						{
							const double lap = at(x, y) - 0.25 * (at(x - 1, y) + at(x + 1, y) + at(x, y - 1) + at(x, y + 1));
							e += lap * lap;
							++n;
						}
					return e / static_cast<double>(n);
				};
				const double hfIn = highFreqEnergy([&](int x, int y) { return static_cast<double>(darkCodes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)]); });
				const double hfOut = highFreqEnergy([&](int x, int y) { return outCropDark.at(x, y); });
				Assert::IsTrue(hfOut >= 0.70 * hfIn,
					Wide("SPLIT shmem debander must preserve >=70% of fine grain HF energy (in=" + std::to_string(hfIn) + " out=" + std::to_string(hfOut) + ")").c_str());

				// Smooth ramp (left half) staircase RMS reduced.
				auto leftRampRms = [&](const std::function<double(int, int)>& at) {
					std::vector<double> col;
					for (int x = 12; x < W / 2 - 12; ++x)
					{
						double s = 0.0;
						for (int y = BAR + 12; y < H - BAR - 12; ++y) s += at(x, y);
						col.push_back(s / static_cast<double>(H - 2 * BAR - 24));
					}
					double sx = 0, sy = 0, sxx = 0, sxy = 0;
					const double k = static_cast<double>(col.size());
					for (size_t i = 0; i < col.size(); ++i) { sx += i; sy += col[i]; sxx += double(i) * i; sxy += i * col[i]; }
					const double b = (k * sxy - sx * sy) / (k * sxx - sx * sx), a = (sy - b * sx) / k;
					double e = 0.0;
					for (size_t i = 0; i < col.size(); ++i) { const double d = col[i] - a - b * i; e += d * d; }
					return std::sqrt(e / k);
				};
				const double rampIn = leftRampRms([&](int x, int y) { return static_cast<double>(darkCodes[static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)]); });
				const double rampOut = leftRampRms([&](int x, int y) { return outCropDark.at(x, y); });
				Assert::IsTrue(rampOut < 0.70 * rampIn,
					Wide("SPLIT shmem debander must reduce smooth active ramp banding (in=" + std::to_string(rampIn) + " out=" + std::to_string(rampOut) + ")").c_str());

				// 2. Zero bar bleed across active crop boundary (dark bar 386 vs bright bar 414).
				double cropBleed = 0.0, uncropBleed = 0.0;
				for (int y = BAR; y < BAR + 12; ++y)
				{
					for (int x = 8; x < W / 2 - 8; ++x)
					{
						cropBleed = (std::max)(cropBleed, std::fabs(outCropDark.at(x, y) - outCropBright.at(x, y)));
						uncropBleed = (std::max)(uncropBleed, std::fabs(outUncropDark.at(x, y) - outUncropBright.at(x, y)));
					}
				}
				Assert::IsTrue(cropBleed <= 0.1,
					Wide("SPLIT shmem cropped bar bleed must be <= 0.1 code (got " + std::to_string(cropBleed) + ")").c_str());
				// Same-input negative control (Rule 3): the uncropped (whole-plane) low band bleeds bars across the boundary!
				Assert::IsTrue(uncropBleed > 1.0,
					Wide("negative control: the uncropped low band must bleed > 1.0 code from dark vs bright bar (got " + std::to_string(uncropBleed) + ")").c_str());
			}
		}

		// GSP-02 + GSP-03: VariantOwner::FillChroma serves swapped NV21 (VU componentMapping {CR, CB}) and YV12
		// (3-plane swapped tex[1]=Cr, tex[2]=Cb) with exact channel routing on both ChromaPairVariantFor and scalar
		// ChromaVariantFor(1/2), declines RGB frames visibly, and succeeds under a tight GPU budget equal to ChromaReserveBytes.
		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaVariantOwnerSwappedNv21AndTightBudgetReserve)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaVariantOwnerSwappedNv21AndTightBudgetReserve)
		{
			using namespace VpSkeleton;
			namespace G = GrainSplit::Gpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int LW = 256, LH = 144, CW = 128, CH = 72;
			const std::vector<uint16_t> yCodes = MakeSyntheticCodes(LW, LH, 10, 2.0, 8800u);
			const std::vector<uint16_t> cbCodes = MakeSyntheticCodes(CW, CH, 10, 1.6, 8801u);
			const std::vector<uint16_t> crCodes = MakeSyntheticCodes(CW, CH, 10, 3.8, 8802u);

			TexGuard yTex(gpu, UploadUnormLuma(gpu, yCodes, LW, LH, 10));
			TexGuard nv12UvTex(gpu, UploadRg16(gpu, cbCodes, crCodes, CW, CH, 6));
			TexGuard nv21VuTex(gpu, UploadRg16(gpu, crCodes, cbCodes, CW, CH, 6));
			TexGuard yv12CrTex(gpu, UploadUnormLuma(gpu, crCodes, CW, CH, 10));
			TexGuard yv12CbTex(gpu, UploadUnormLuma(gpu, cbCodes, CW, CH, 10));

			// GSP-03: ChromaReserveBytes covers worst-case ChromaPairVariantFor across scale=0.5 and scale=1.0.
			const Dims chromaDims{ static_cast<uint32_t>(CW), static_cast<uint32_t>(CH) };
			const uint64_t pairBytes10 = G::VariantOwner::ChromaReserveFor(G::ChromaPairVariantFor(CW, CH, 1.0, 10));
			const uint64_t pairBytes05 = G::VariantOwner::ChromaReserveFor(G::ChromaPairVariantFor(CW, CH, 0.5, 10));
			const uint64_t chromaReserve = G::ChromaReserveBytes(chromaDims);
			Assert::IsTrue(pairBytes05 > pairBytes10, L"precondition: scale=0.5 pair reserve exceeds scale=1.0 pair reserve");
			Assert::AreEqual(pairBytes05, chromaReserve, L"GSP-03: ChromaReserveBytes equals worst-case pair reserve");

			const Dims luma720{ 1280u, 720u }, luma4k{ 3840u, 2160u };
			Assert::IsTrue(G::LumaReserveBytes(luma720) * 8u < G::LumaReserveBytes(luma4k),
				L"GSP-03: LumaReserveBytes preserves 720p * 8 < 4K invariant while covering scale=0.5");

			ReadableOwnerDevice ownerDev(gpu);
			SkeletonMemo memo;
			int hostTag = 0;
			struct ScopeClean
			{
				SkeletonMemo& m;
				const void* h;
				~ScopeClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
			} clean{ memo, &hostTag };

			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(1) << 28);
			memo.SetGpuDevice(&ownerDev);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);

			G::VariantOwner owner;
			Assert::IsTrue(owner.RegisterChroma(memo, CW, CH) == SkeletonMemo::Registration::Registered);

			pl_color_repr ycbcrRepr{};
			ycbcrRepr.sys = PL_COLOR_SYSTEM_BT_709;
			ycbcrRepr.levels = PL_COLOR_LEVELS_LIMITED;
			ycbcrRepr.bits.sample_depth = 16;
			ycbcrRepr.bits.color_depth = 10;
			ycbcrRepr.bits.bit_shift = 6;

			// 1. NV12 reference (seq 9101) vs NV21 swapped VU (seq 9102).
			{
				Vpv::Capture::SourcePlaneSet nv12;
				nv12.seq = 9101u;
				nv12.planes = 2;
				nv12.tex[0] = yTex.tex;
				nv12.tex[1] = nv12UvTex.tex;
				nv12.components[0] = 1;
				nv12.components[1] = 2;
				nv12.componentMapping[1][0] = PL_CHANNEL_CB;
				nv12.componentMapping[1][1] = PL_CHANNEL_CR;
				nv12.repr = ycbcrRepr;
				nv12.sourceBits = 10;
				nv12.origin = "gsp-02 nv12";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, nv12));

				Vpv::Capture::SourcePlaneSet nv21 = nv12;
				nv21.seq = 9102u;
				nv21.tex[1] = nv21VuTex.tex;
				nv21.componentMapping[1][0] = PL_CHANNEL_CR;
				nv21.componentMapping[1][1] = PL_CHANNEL_CB;
				nv21.origin = "gsp-02 nv21";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, nv21));
			}

			const VariantKey pairKey = G::ChromaPairVariantFor(CW, CH, 1.0, 10);
			const AcquireResult rPairNv12 = memo.Acquire(kP10cGrainSplitChroma, 9101u, AcquireForm::Gpu, pairKey);
			const AcquireResult rPairNv21 = memo.Acquire(kP10cGrainSplitChroma, 9102u, AcquireForm::Gpu, pairKey);
			const G::ChromaPairFrame* pNv12 = G::ChromaPairFrameOf(rPairNv12);
			const G::ChromaPairFrame* pNv21 = G::ChromaPairFrameOf(rPairNv21);
			Assert::IsTrue(pNv12 != nullptr && pNv21 != nullptr, L"GSP-02: both NV12 and NV21 pair variants served");
			Assert::AreEqual(1, pNv21->cb.component, L"GSP-02: NV21 pair.cb stamps component 1");
			Assert::AreEqual(0, pNv21->cr.component, L"GSP-02: NV21 pair.cr stamps component 0");

			const std::vector<float> nv12CbSplit = DownloadRgba32F(gpu, dev.dispatch, pNv12->cb.split);
			const std::vector<float> nv12CrSplit = DownloadRgba32F(gpu, dev.dispatch, pNv12->cr.split);
			const std::vector<float> nv21CbSplit = DownloadRgba32F(gpu, dev.dispatch, pNv21->cb.split);
			const std::vector<float> nv21CrSplit = DownloadRgba32F(gpu, dev.dispatch, pNv21->cr.split);
			Assert::AreEqual(0.0, MaxAbsDiffChannels(nv12CbSplit, nv21CbSplit, 4), 0.0,
				L"GSP-02: NV21 pair.cb matches NV12 pair.cb bit-for-bit");
			Assert::AreEqual(0.0, MaxAbsDiffChannels(nv12CrSplit, nv21CrSplit, 4), 0.0,
				L"GSP-02: NV21 pair.cr matches NV12 pair.cr bit-for-bit");
			Assert::IsTrue(MaxAbsDiffChannels(nv12CbSplit, nv12CrSplit, 4) > 1.0,
				L"negative control: Cb and Cr splits are distinct (>1.0 code), so unswapped VU would mismatch");

			// Scalar plane=1 (Cb) and plane=2 (Cr) on NV21 also resolve through ComponentOfChannel.
			const VariantKey cbKey = G::ChromaVariantFor(1, CW, CH, 1.0, 10);
			const VariantKey crKey = G::ChromaVariantFor(2, CW, CH, 1.0, 10);
			const AcquireResult rScalarCbNv21 = memo.Acquire(kP10cGrainSplitChroma, 9102u, AcquireForm::Gpu, cbKey);
			const AcquireResult rScalarCrNv21 = memo.Acquire(kP10cGrainSplitChroma, 9102u, AcquireForm::Gpu, crKey);
			const G::Frame* fCbNv21 = G::FrameOf(rScalarCbNv21);
			const G::Frame* fCrNv21 = G::FrameOf(rScalarCrNv21);
			Assert::IsTrue(fCbNv21 != nullptr && fCrNv21 != nullptr, L"GSP-02: NV21 scalar Cb and Cr served");
			Assert::AreEqual(1, fCbNv21->component, L"GSP-02: NV21 scalar Cb reads component 1");
			Assert::AreEqual(0, fCrNv21->component, L"GSP-02: NV21 scalar Cr reads component 0");
			Assert::IsTrue(MaxAbsDiffChannels(nv12CbSplit, DownloadRgba32F(gpu, dev.dispatch, fCbNv21->split), 4) <= 1e-4,
				L"GSP-02: NV21 scalar Cb matches NV12 Cb");
			Assert::IsTrue(MaxAbsDiffChannels(nv12CrSplit, DownloadRgba32F(gpu, dev.dispatch, fCrNv21->split), 4) <= 1e-4,
				L"GSP-02: NV21 scalar Cr matches NV12 Cr");

			// 2. Planar 3-plane YV12 (tex[1]=Cr, tex[2]=Cb) resolves plane=1->tex[2] (Cb) and plane=2->tex[1] (Cr).
			{
				Vpv::Capture::SourcePlaneSet yv12;
				yv12.seq = 9103u;
				yv12.planes = 3;
				yv12.tex[0] = yTex.tex;
				yv12.tex[1] = yv12CrTex.tex;
				yv12.tex[2] = yv12CbTex.tex;
				yv12.components[0] = 1;
				yv12.components[1] = 1;
				yv12.components[2] = 1;
				yv12.componentMapping[1][0] = PL_CHANNEL_CR;
				yv12.componentMapping[1][1] = -1;
				yv12.componentMapping[2][0] = PL_CHANNEL_CB;
				yv12.componentMapping[2][1] = -1;
				yv12.repr = ycbcrRepr;
				yv12.sourceBits = 10;
				yv12.origin = "gsp-02 yv12";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, yv12));
			}
			const AcquireResult rYv12Cb = memo.Acquire(kP10cGrainSplitChroma, 9103u, AcquireForm::Gpu, cbKey);
			const AcquireResult rYv12Cr = memo.Acquire(kP10cGrainSplitChroma, 9103u, AcquireForm::Gpu, crKey);
			Assert::IsTrue(G::FrameOf(rYv12Cb) != nullptr && G::FrameOf(rYv12Cr) != nullptr, L"GSP-02: YV12 Cb and Cr served");
			Assert::IsTrue(MaxAbsDiffChannels(nv12CbSplit, DownloadRgba32F(gpu, dev.dispatch, G::FrameOf(rYv12Cb)->split), 4) <= 1e-4,
				L"GSP-02: YV12 plane=1 resolves swapped tex[2] (Cb)");
			Assert::IsTrue(MaxAbsDiffChannels(nv12CrSplit, DownloadRgba32F(gpu, dev.dispatch, G::FrameOf(rYv12Cr)->split), 4) <= 1e-4,
				L"GSP-02: YV12 plane=2 resolves swapped tex[1] (Cr)");

			// 3. RGB frame declines visibly with RGB reason.
			{
				Vpv::Capture::SourcePlaneSet rgbSet;
				rgbSet.seq = 9104u;
				rgbSet.planes = 1;
				rgbSet.rgb = true;
				rgbSet.tex[0] = yTex.tex;
				rgbSet.components[0] = 1;
				rgbSet.repr.sys = PL_COLOR_SYSTEM_RGB;
				rgbSet.origin = "gsp-02 rgb decline";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, rgbSet));
			}
			Assert::IsFalse(memo.Acquire(kP10cGrainSplitChroma, 9104u, AcquireForm::Gpu, cbKey).Ok(),
				L"GSP-02 negative control: RGB frame has no chroma plane");
			Assert::IsTrue(owner.LastChromaError().find("RGB") != std::string::npos,
				Wide("RGB decline reason: " + owner.LastChromaError()).c_str());

			// 4. GSP-03: Tight GPU budget equal to exact ChromaReserveBytes({CW, CH}) serves ChromaPairVariantFor at scale=0.5.
			{
				SkeletonMemo tightMemo;
				int tightHost = 0;
				struct TightClean
				{
					SkeletonMemo& m;
					const void* h;
					~TightClean() { m.ReleaseGpuSpots(); Vpv::Capture::SourcePlanes::Forget(h); }
				} tightClean{ tightMemo, &tightHost };

				tightMemo.SetHost(&tightHost);
				tightMemo.SetRenderThread(std::this_thread::get_id());
				tightMemo.SetGpuDispatcherPresent(true);
				tightMemo.SetGpuBudget(true, chromaReserve);
				tightMemo.SetGpuDevice(&ownerDev);
				Assert::IsTrue(tightMemo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
					== SkeletonMemo::Registration::Registered);

				G::VariantOwner tightOwner;
				Assert::IsTrue(tightOwner.RegisterChroma(tightMemo, CW, CH) == SkeletonMemo::Registration::Registered,
					L"GSP-03: RegisterChroma fits inside exact ChromaReserveBytes tight budget");

				Vpv::Capture::SourcePlaneSet set05;
				set05.seq = 9105u;
				set05.planes = 2;
				set05.tex[0] = yTex.tex;
				set05.tex[1] = nv12UvTex.tex;
				set05.components[0] = 1;
				set05.components[1] = 2;
				set05.repr = ycbcrRepr;
				set05.sourceBits = 10;
				set05.origin = "gsp-03 tight budget";
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&tightHost, set05));

				const AcquireResult rTight05 = tightMemo.Acquire(kP10cGrainSplitChroma, 9105u, AcquireForm::Gpu,
					G::ChromaPairVariantFor(CW, CH, 0.5, 10));
				Assert::IsTrue(rTight05.Ok() && G::ChromaPairFrameOf(rTight05) != nullptr,
					Wide("GSP-03: scale=0.5 pair succeeds under tight ChromaReserveBytes budget (" + tightOwner.LastChromaError() + ")").c_str());
			}
		}

		// GSP-04 + GSP-07 + GSP-09: GPU Options::scaleX matches CPU anisotropic Compute, StepOn rejects mid-step
		// device or dimension/grid changes cleanly, and Splitter::ArenaRequests honors custom subBlocks.
		BEGIN_TEST_METHOD_ATTRIBUTE(GrainSplitGpuAnisotropicScaleXStepGuardsAndArenaSubBlocks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GrainSplitGpuAnisotropicScaleXStepGuardsAndArenaSubBlocks)
		{
			namespace G = GrainSplit::Gpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			const int W = 96, H = 64, B = 16;
			const double cu10 = 64.0 / 65535.0;
			const std::vector<uint16_t> codes = MakeSyntheticCodes(W, H, 10, 2.1, 9201u);
			TexGuard tex96(gpu, UploadUnormLuma(gpu, codes, W, H, 10));
			const std::vector<uint16_t> smallCodes = MakeSyntheticCodes(64, 64, 10, 2.1, 9202u);
			TexGuard tex64(gpu, UploadUnormLuma(gpu, smallCodes, 64, 64, 10));

			// 1. GSP-04: GPU anisotropic scaleX=2.0 matches CPU GrainSplit::Compute(..., scaleX=2.0) and differs from isotropic scale=1.0.
			const GrainSplit::Params params = GrainSplit::DefaultParams();
			const GrainSplit::Split cpuAniso = GrainSplit::Compute(CpuPlaneFromCodes(codes, W, H), 1.0, B, params, false, 2.0);

			SplitterGuard spIso(gpu), spAniso(gpu);
			G::Options optIso;
			optIso.storage = GrainSplit::Storage::Full;
			optIso.scaleX = 0.0;
			Assert::IsTrue(spIso.splitter.Compute(gpu, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, params, optIso),
				Wide(spIso.splitter.LastError()).c_str());

			G::Options optAniso = optIso;
			optAniso.scaleX = 2.0;
			Assert::IsTrue(spAniso.splitter.Compute(gpu, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, params, optAniso),
				Wide(spAniso.splitter.LastError()).c_str());

			const std::vector<float> gpuIso = DownloadRgba32F(gpu, dev.dispatch, spIso.splitter.Out().split);
			const std::vector<float> gpuAniso = DownloadRgba32F(gpu, dev.dispatch, spAniso.splitter.Out().split);
			double maxGpuCpuErr = 0.0;
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
				{
					const size_t idx = static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x);
					maxGpuCpuErr = (std::max)(maxGpuCpuErr, std::fabs(static_cast<double>(gpuAniso[idx * 4u + 0u]) - cpuAniso.s1.at(x, y)));
					maxGpuCpuErr = (std::max)(maxGpuCpuErr, std::fabs(static_cast<double>(gpuAniso[idx * 4u + 1u]) - cpuAniso.s2.at(x, y)));
					maxGpuCpuErr = (std::max)(maxGpuCpuErr, std::fabs(static_cast<double>(gpuAniso[idx * 4u + 3u]) - cpuAniso.base.at(x, y)));
				}
			Assert::IsTrue(maxGpuCpuErr <= 1e-2,
				Wide("GSP-04: GPU anisotropic scaleX=2.0 matches CPU reference (max err=" + std::to_string(maxGpuCpuErr) + ")").c_str());
			Assert::IsTrue(MaxAbsDiffChannels(gpuAniso, gpuIso, 4) > 2.0,
				L"GSP-04 negative control: GPU scaleX=2.0 differs from isotropic scale=1.0 by >2.0 codes");

			// Negative control: negative scaleX is rejected visibly.
			G::Options optNeg = optIso;
			optNeg.scaleX = -1.0;
			SplitterGuard spBad(gpu);
			Assert::IsFalse(spBad.splitter.Compute(gpu, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, params, optNeg),
				L"GSP-04 negative control: negative scaleX rejected");

			// 2. GSP-07: Mid-step plane dimension change and mid-step GPU device change fail cleanly.
			SplitterGuard spStep(gpu);
			Assert::IsTrue(spStep.splitter.Step(gpu, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, params, optIso, 0),
				Wide(spStep.splitter.LastError()).c_str());
			Assert::IsFalse(spStep.splitter.Step(gpu, dev.dispatch, tex64.tex, 0, cu10, 1.0, B, params, optIso, 1),
				L"GSP-07: changing plane dimensions at step 1 must fail");
			Assert::IsTrue(spStep.splitter.LastError().find("changed mid-step") != std::string::npos,
				Wide("GSP-07 dim error: " + spStep.splitter.LastError()).c_str());

			Assert::IsTrue(spStep.splitter.Step(gpu, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, params, optIso, 0),
				Wide(spStep.splitter.LastError()).c_str());
			Assert::IsFalse(spStep.splitter.Step(nullptr, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, params, optIso, 1),
				L"GSP-07: changing GPU device handle at step 1 must fail");
			Assert::IsTrue(spStep.splitter.LastError().find("GPU device changed mid-step") != std::string::npos,
				Wide("GSP-07 gpu error: " + spStep.splitter.LastError()).c_str());

			// 3. GSP-09: ArenaRequests with custom subBlocks=3 matches WorkingBytes and runs cleanly in ScratchArena.
			GrainSplit::Params pSub3 = params;
			pSub3.subBlocks = 3;
			pSub3.quietSubBlocks = 3;
			const auto reqs3 = G::Splitter::ArenaRequests(gpu, W, H, B, GrainSplit::Storage::Full, pSub3.subBlocks);
			Assert::AreEqual(size_t(3), reqs3.size(), L"GSP-09: ArenaRequests returns 3 request entries");
			uint64_t arenaBytes3 = 0;
			for (const auto& ar : reqs3)
				arenaBytes3 += VpSkeleton::ShapeBytes(ar.shape) * uint64_t(ar.count);
			Assert::AreEqual(G::WorkingBytes(W, H, B, pSub3.subBlocks), arenaBytes3,
				L"GSP-09: ArenaRequests(..., subBlocks=3) byte total equals WorkingBytes(..., sub=3)");

			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend> arena(backend);
			Assert::IsTrue(arena.Reserve(VpSkeleton::PlanArena(reqs3, VpSkeleton::Tier::T2)), L"GSP-09: arena Reserve(subBlocks=3)");
			G::Options optArena = optIso;
			optArena.arena = &arena;
			SplitterGuard spArena(gpu);
			Assert::IsTrue(spArena.splitter.Compute(gpu, dev.dispatch, tex96.tex, 0, cu10, 1.0, B, pSub3, optArena),
				Wide(spArena.splitter.LastError()).c_str());
			arena.Release();

			// 4. GSP-05: Scalar Splitter::Compute on R32F luma with NaN/+Inf/-Inf texels stays 100% finite in split and blocks.
			std::vector<float> fClean(codes.size()), fPoison(codes.size());
			for (size_t i = 0; i < codes.size(); ++i)
			{
				fClean[i] = static_cast<float>(codes[i]);
				fPoison[i] = fClean[i];
			}
			const size_t pNan = static_cast<size_t>(12) * static_cast<size_t>(W) + 14u;
			const size_t pInf = static_cast<size_t>(18) * static_cast<size_t>(W) + 22u;
			const size_t pNInf = static_cast<size_t>(25) * static_cast<size_t>(W) + 9u;
			fClean[pNan] = 0.0f; fClean[pInf] = 0.0f; fClean[pNInf] = 0.0f;
			fPoison[pNan] = NAN; fPoison[pInf] = INFINITY; fPoison[pNInf] = -INFINITY;
			TexGuard texCleanF(gpu, UploadR32F(gpu, fClean, W, H));
			TexGuard texPoisonF(gpu, UploadR32F(gpu, fPoison, W, H));
			SplitterGuard spCleanF(gpu), spPoisonF(gpu);
			Assert::IsTrue(spCleanF.splitter.Compute(gpu, dev.dispatch, texCleanF.tex, 0, 1.0, 1.0, B, params, optIso),
				Wide(spCleanF.splitter.LastError()).c_str());
			Assert::IsTrue(spPoisonF.splitter.Compute(gpu, dev.dispatch, texPoisonF.tex, 0, 1.0, 1.0, B, params, optIso),
				Wide(spPoisonF.splitter.LastError()).c_str());
			const std::vector<float> splitCleanF = DownloadRgba32F(gpu, dev.dispatch, spCleanF.splitter.Out().split);
			const std::vector<float> splitPoisonF = DownloadRgba32F(gpu, dev.dispatch, spPoisonF.splitter.Out().split);
			const std::vector<float> blocksCleanF = DownloadRgba32F(gpu, dev.dispatch, spCleanF.splitter.Out().blocks);
			const std::vector<float> blocksPoisonF = DownloadRgba32F(gpu, dev.dispatch, spPoisonF.splitter.Out().blocks);
			for (size_t i = 0; i < splitPoisonF.size(); ++i)
			{
				Assert::IsTrue(std::isfinite(splitPoisonF[i]), L"GSP-05: Out().split finite under NaN/Inf R32F input");
				Assert::AreEqual(splitCleanF[i], splitPoisonF[i], 1e-4f, L"GSP-05: NaN/Inf sanitized identically to 0.0 before low/fine taps");
			}
			for (size_t i = 0; i < blocksPoisonF.size(); ++i)
			{
				Assert::IsTrue(std::isfinite(blocksPoisonF[i]), L"GSP-05: Out().blocks finite under NaN/Inf R32F input");
				Assert::AreEqual(blocksCleanF[i], blocksPoisonF[i], 1e-4f, L"GSP-05: Out().blocks matches zero-sanitized control");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaNeutralGreyBlocksExcludedFromGpuNlfInScalarAndPairWithLumaNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaNeutralGreyBlocksExcludedFromGpuNlfInScalarAndPairWithLumaNegativeControl)
		{
			namespace G = GrainSplit::Gpu;

			WarpGpuDevice dev;
			Assert::IsTrue(dev.Create(), L"create WARP D3D11 device");
			pl_gpu gpu = dev.gpu;

			// 192x128 = 12x8 = 96 blocks of B = 16:
			//   - 40% neutral-grey flat blocks (39/96 = 40.6% >= 25% active blocks, Cb = Cr = 512 in middle guard bin 4)
			//   - ~60% grainy colored blocks in the same bin 4 [512, 640) (Cb ~ 560, Cr ~ 600, sigma = 3.5 codes).
			// Interior grainy blocks bx >= 7 sit >= 3 blocks clear of bx <= 4 so the 5x5 NMIN window contains zero flat blocks;
			// thus only the NLF bin-4 cap distinguishes isChroma = true (guards neutral grey) from isChroma = false (collapses N -> 0).
			constexpr int CW = 192, CH = 128, B = 16;
			constexpr double cu10 = 64.0 / 65535.0;
			std::vector<uint16_t> cbCodes(static_cast<size_t>(CW * CH)), crCodes(static_cast<size_t>(CW * CH));
			std::mt19937 rngCb(20261214u), rngCr(20261215u);
			std::normal_distribution<double> noise(0.0, 3.5);
			for (int y = 0; y < CH; ++y)
			{
				for (int x = 0; x < CW; ++x)
				{
					const int bx = x / B, by = y / B;
					const bool neutralGrey = (bx < 4) || (bx == 4 && by < 7); // 39 / 96 blocks = 40.625%
					const size_t idx = static_cast<size_t>(y * CW + x);
					if (neutralGrey)
					{
						cbCodes[idx] = 512u;
						crCodes[idx] = 512u;
					}
					else
					{
						cbCodes[idx] = static_cast<uint16_t>(std::lround((std::min)(1023.0, (std::max)(0.0, 560.0 + noise(rngCb)))));
						crCodes[idx] = static_cast<uint16_t>(std::lround((std::min)(1023.0, (std::max)(0.0, 600.0 + noise(rngCr)))));
					}
				}
			}

			TexGuard uvTex(gpu, UploadRg16(gpu, cbCodes, crCodes, CW, CH, 6));
			const GrainSplit::Params law = GrainSplit::DefaultParams();
			const GrainSplit::Split cpuCbChroma = GrainSplit::Compute(CpuPlaneFromCodes(cbCodes, CW, CH), 1.0, B, law, true);
			const GrainSplit::Split cpuCrChroma = GrainSplit::Compute(CpuPlaneFromCodes(crCodes, CW, CH), 1.0, B, law, true);

			G::Options optChroma;
			optChroma.seq = 9401u;
			optChroma.isChroma = true;

			SplitterGuard spScalarCb(gpu), spScalarCr(gpu), spPair(gpu), spLumaNegCb(gpu), spLumaNegCr(gpu);
			G::Frame pairCb{}, pairCr{};
			Assert::IsTrue(spScalarCb.splitter.Compute(gpu, dev.dispatch, uvTex.tex, 0, cu10, 1.0, B, law, optChroma),
				Wide(spScalarCb.splitter.LastError()).c_str());
			Assert::IsTrue(spScalarCr.splitter.Compute(gpu, dev.dispatch, uvTex.tex, 1, cu10, 1.0, B, law, optChroma),
				Wide(spScalarCr.splitter.LastError()).c_str());
			Assert::IsTrue(spPair.splitter.ComputePair(gpu, dev.dispatch, uvTex.tex, cu10, 1.0, B, law, optChroma, pairCb, pairCr),
				Wide(spPair.splitter.LastError()).c_str());

			// Same-input negative control: isChroma = false treats the 40.6% zero-energy Cb=Cr=512 blocks as valid luma blocks and collapses bin-4 NLF to < 0.1!
			G::Options optLumaNeg = optChroma;
			optLumaNeg.isChroma = false;
			Assert::IsTrue(spLumaNegCb.splitter.Compute(gpu, dev.dispatch, uvTex.tex, 0, cu10, 1.0, B, law, optLumaNeg),
				Wide(spLumaNegCb.splitter.LastError()).c_str());
			Assert::IsTrue(spLumaNegCr.splitter.Compute(gpu, dev.dispatch, uvTex.tex, 1, cu10, 1.0, B, law, optLumaNeg),
				Wide(spLumaNegCr.splitter.LastError()).c_str());

			const std::vector<float> sCbBlk = DownloadRgba32F(gpu, dev.dispatch, spScalarCb.splitter.Out().blocks);
			const std::vector<float> sCrBlk = DownloadRgba32F(gpu, dev.dispatch, spScalarCr.splitter.Out().blocks);
			const std::vector<float> pCbBlk = DownloadRgba32F(gpu, dev.dispatch, pairCb.blocks);
			const std::vector<float> pCrBlk = DownloadRgba32F(gpu, dev.dispatch, pairCr.blocks);
			const std::vector<float> negCbBlk = DownloadRgba32F(gpu, dev.dispatch, spLumaNegCb.splitter.Out().blocks);
			const std::vector<float> negCrBlk = DownloadRgba32F(gpu, dev.dispatch, spLumaNegCr.splitter.Out().blocks);

			Assert::IsTrue(MaxAbsDiffChannels(pCbBlk, sCbBlk) <= 1e-4 && MaxAbsDiffChannels(pCrBlk, sCrBlk) <= 1e-4,
				L"AUD04-G13: ComputePair and scalar Compute(isChroma=true) block outputs must match within 1e-4");

			const int bw = CW / B, bh = CH / B;
			for (int by = 0; by < bh; ++by)
			{
				for (int bx = 7; bx < bw; ++bx)
				{
					const size_t bi = static_cast<size_t>(by * bw + bx);
					const double gCb = sCbBlk[bi * 4u], gCr = sCrBlk[bi * 4u];
					const double pCb = pCbBlk[bi * 4u], pCr = pCrBlk[bi * 4u];
					const double cCb = cpuCbChroma.N[bi], cCr = cpuCrChroma.N[bi];
					Assert::IsTrue(gCb >= 6.0 && pCb >= 6.0 && gCr >= 6.0 && pCr >= 6.0,
						L"AUD04-G13: isChroma=true and ComputePair must preserve grainy chroma N >= 6.0 despite >40% neutral grey");
					Assert::IsTrue(std::fabs(gCb - cCb) / cCb <= 0.02 && std::fabs(pCb - cCb) / cCb <= 0.02,
						L"AUD04-G13: GPU Cb chroma N matches CPU GrainSplit::Compute(..., isChroma=true)");
					Assert::IsTrue(std::fabs(gCr - cCr) / cCr <= 0.02 && std::fabs(pCr - cCr) / cCr <= 0.02,
						L"AUD04-G13: GPU Cr chroma N matches CPU GrainSplit::Compute(..., isChroma=true)");
					Assert::IsTrue(negCbBlk[bi * 4u] < 0.1f && negCrBlk[bi * 4u] < 0.1f,
						L"AUD04-G13 negative control: same-input isChroma=false collapses grainy N < 0.1");
				}
			}
		}
	};
} // namespace WaveP3GpuParityTestsNs
