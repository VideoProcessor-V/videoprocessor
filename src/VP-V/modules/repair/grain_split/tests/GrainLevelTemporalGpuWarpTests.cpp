// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

// Wave A Track T-A4 Red-Team WARP GPU tests for GrainLevelTemporalGpu.{h,cpp}:
//   1. CPU-vs-GPU Parity (GrainLevel.h v5 vs TemporalEstimator on WARP): 128x96 synthetic textured + additive
//      Gaussian grain sequence with subpixel motion (8 back + 2 ahead), verifying RGBA32F kP10gGrainLevel
//      (N_b, g, retained, rho1), cleanD + grainD == D_t (<= 1e-5), Option B cleanD/keff parity, and same-input
//      ActiveGrainTier::Off negative control (0 temporal dispatches, bit-identical to Unit-4 single-frame law).
//   2. C8 Repeat-Frame Rejection (RepeatFact::Repeat + GPU block MSE test): mixed flagged + unflagged duplicate
//      neighbours alongside genuine independent-grain neighbours (readbackDiagnostics = true), plus frozen-frame
//      fallback and same-input repeatGate = false negative control proving grain is not mistaken for static detail.
//   3. Q6 12-Bit nScale=16.0 (baseScale=4.0) Parity & Cut/Fade Single-Frame Fallback (curD == nullptr):
//      exercises both GLT_HAS_D == 1 (curD == nullptr, curLuma != nullptr) and GLT_HAS_D == 0 (both null) with
//      temporalDispatches == 0, and verifies 12-bit Q6 extraction matches native 12-bit without 3 * base_10 DC
//      corruption (same-input nScale=1.0 negative control).
//   4. Device-Change Protection & Release Hygiene: Release(gpu) zeroes AllocatedTexBytes(), Compute() on a second
//      pl_gpu without Release() fails visibly without crashing or corrupting handles, and works cleanly after Release().
//   5. OD:605 Faint-Texture Preservation Negative Control (Blueprint 2.5 #4): on faint moving texture + grain,
//      ActiveGrainTier::Off (Unit-4 single-frame) loses > 50% of faint texture energy into grainD while 8+4 preserves it.
//   6. Live Host Module Path (GrainLevelModule + MakeOwnerFill + SetTemporalConfig + OfferTemporalFrame): P10g-only
//      (wantPixelOutputs == false) skips Option B & saves VRAM vs pixel-output mode, sequence gaps call Forget() to
//      prevent cross-scene stale m_prevD contamination, and Auto -> Off releases working VRAM cleanly.
//   7. Storage::Compact + VpComposed::Plane Bilinear Flow + glt_active_rect Letterbox Bar Masking: verifies Compact
//      storage & ComposedVectors parity against Full + BlockField, rejects missing splitB visibly, and proves cropped
//      activeRect prevents static letterbox bars from inflating PSD flatTiles or falsely tripping C8 repeat rejection.

#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/control/skeleton/GpuProductTexBackend.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/motion/estimation/composed/ComposedVectors.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainLevelTemporalGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainLevelTemporalGpuWarpTestsNs
{
	namespace
	{
		constexpr double kCodeUnit10 = 64.0 / 65535.0;   // 10-bit codes in R16 UNORM (code << 6)
		constexpr double kCodeUnit12 = 16.0 / 65535.0;   // 12-bit MSB-aligned codes in R16 UNORM (code << 4)

		inline void LogMsg(const std::string& s)
		{
			Logger::WriteMessage((s + "\n").c_str());
		}

		inline void Require(bool ok, const std::string& msg)
		{
			if (!ok)
				LogMsg("FAILED: " + msg);
			const std::wstring w(msg.begin(), msg.end());
			Assert::IsTrue(ok, w.c_str());
		}

		// Strict RAII guard for pl_log + pl_d3d11 + pl_dispatch + pl_renderer (reverse-order teardown).
		struct ScopedLibplaceboD3d11
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_renderer renderer = nullptr;
			std::string name;

			ScopedLibplaceboD3d11() = default;
			ScopedLibplaceboD3d11(const ScopedLibplaceboD3d11&) = delete;
			ScopedLibplaceboD3d11& operator=(const ScopedLibplaceboD3d11&) = delete;

			~ScopedLibplaceboD3d11()
			{
				if (renderer != nullptr)
					pl_renderer_destroy(&renderer);
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
				if (d3d11 != nullptr)
					pl_d3d11_destroy(&d3d11);
				if (log != nullptr)
					pl_log_destroy(&log);
				gpu = nullptr;
			}

			bool Create()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_ERR;
				lp.log_cb = [](void*, enum pl_log_level, const char* msg) {
					Logger::WriteMessage((std::string("libplacebo: ") + msg + "\n").c_str());
				};
				log = pl_log_create(PL_API_VER, &lp);
				if (log == nullptr)
					return false;
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&name);
				LogMsg("GrainLevelTemporalGpuWarpTests device: " + name);
				d3d11 = pl_d3d11_create(log, &dp);
				if (d3d11 == nullptr || d3d11->gpu == nullptr)
					return false;
				gpu = d3d11->gpu;
				dispatch = pl_dispatch_create(log, gpu);
				if (dispatch == nullptr)
					return false;
				renderer = pl_renderer_create(log, gpu);
				return renderer != nullptr;
			}
		};

		// Strict RAII guard for a single pl_tex (movable, non-copyable).
		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;

			ScopedPlTex() = default;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
			ScopedPlTex(ScopedPlTex&& o) noexcept : gpu(o.gpu), tex(o.tex)
			{
				o.gpu = nullptr;
				o.tex = nullptr;
			}
			ScopedPlTex& operator=(ScopedPlTex&& o) noexcept
			{
				if (this != &o)
				{
					Reset();
					gpu = o.gpu;
					tex = o.tex;
					o.gpu = nullptr;
					o.tex = nullptr;
				}
				return *this;
			}
			~ScopedPlTex() { Reset(); }

			void Reset()
			{
				if (gpu != nullptr && tex != nullptr)
					pl_tex_destroy(gpu, &tex);
				tex = nullptr;
				gpu = nullptr;
			}
		};

		struct ScopedSplitter
		{
			pl_gpu gpu = nullptr;
			GrainSplit::Gpu::Splitter splitter;
			explicit ScopedSplitter(pl_gpu g) : gpu(g) {}
			~ScopedSplitter() { if (gpu != nullptr) splitter.Release(gpu); }
			ScopedSplitter(const ScopedSplitter&) = delete;
			ScopedSplitter& operator=(const ScopedSplitter&) = delete;
		};

		struct ScopedTemporalEstimator
		{
			pl_gpu gpu = nullptr;
			GrainSplit::LevelGpu::TemporalEstimator estimator;
			explicit ScopedTemporalEstimator(pl_gpu g) : gpu(g) {}
			~ScopedTemporalEstimator() { if (gpu != nullptr) estimator.Release(gpu); }
			ScopedTemporalEstimator(const ScopedTemporalEstimator&) = delete;
			ScopedTemporalEstimator& operator=(const ScopedTemporalEstimator&) = delete;
		};

		// Synthetic 3-zone textured + additive Gaussian grain plane translated by (shiftX, shiftY):
		//   - Left third  (x < w/3):      flat pedestal + grain (clean L1 NLF_t + flat PSD tiles + C8 grain-leak probe)
		//   - Middle third (w/3..2w/3):   band-limited moderate 2D sine texture + grain (exercises L2 gate & Option B)
		//   - Right third (x >= 2w/3):    stronger structured 2D pattern + grain
		GrainSplit::Plane MakeSyntheticPlane(int w, int h, int bits, double shiftX, double shiftY, double sigmaCodes, uint32_t seed)
		{
			const double scale = GrainSplit::DepthScale(bits);
			const double maxCode = static_cast<double>((1 << bits) - 1);
			const double quantStep = (bits == 10) ? 64.0 : 1.0; // 10-bit: 1/64-code R16 exact; 12-bit: integer 12-bit MSB-aligned
			GrainSplit::Plane p(w, h);
			std::mt19937 rng(seed);
			std::normal_distribution<double> nd(0.0, sigmaCodes > 0.0 ? sigmaCodes : 1.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double xs = static_cast<double>(x) - shiftX;
					const double ys = static_cast<double>(y) - shiftY;
					double v = 0.0;
					if (xs < static_cast<double>(w) / 3.0)
					{
						v = 320.0 * scale;
					}
					else if (xs < 2.0 * static_cast<double>(w) / 3.0)
					{
						v = 360.0 * scale + scale * (
							10.0 * std::sin(0.28 * xs + 0.19 * ys) +
							7.0 * std::cos(0.21 * xs - 0.31 * ys) +
							4.5 * std::sin(0.45 * xs + 0.37 * ys));
					}
					else
					{
						v = 420.0 * scale + scale * (
							26.0 * std::sin(0.32 * xs - 0.18 * ys) +
							16.0 * std::cos(0.16 * xs + 0.27 * ys));
					}
					if (sigmaCodes > 0.0)
						v += nd(rng);
					v = (std::min)(maxCode, (std::max)(0.0, v));
					p.at(x, y) = std::round(v * quantStep) / quantStep;
				}
			}
			return p;
		}

		// Upload a 10-bit (1/64-code) or 12-bit (MSB-aligned integer code << 4) luma plane into R16 UNORM.
		ScopedPlTex UploadLumaR16(pl_gpu gpu, const GrainSplit::Plane& y, int bits)
		{
			const double mul = (bits == 12) ? 16.0 : 64.0;
			std::vector<uint16_t> raw(y.v.size());
			for (size_t i = 0; i < y.v.size(); ++i)
				raw[i] = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(y.v[i] * mul))));
			pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Require(fmt != nullptr, "R16 UNORM sampleable format required");
			pl_tex_params tp{};
			tp.w = y.w;
			tp.h = y.h;
			tp.format = fmt;
			tp.sampleable = true;
			tp.initial_data = raw.data();
			ScopedPlTex t(gpu, pl_tex_create(gpu, &tp));
			Require(t.tex != nullptr, "UploadLumaR16 pl_tex_create failed");
			return t;
		}

		ScopedPlTex MakeStorageTex(pl_gpu gpu, int w, int h, VpSkeleton::TexFormat fmt)
		{
			VpSkeleton::PlTexBackend backend(gpu);
			VpSkeleton::TexShape s;
			s.w = static_cast<uint32_t>(w);
			s.h = static_cast<uint32_t>(h);
			s.fmt = fmt;
			ScopedPlTex t(gpu, backend.Create(s));
			Require(t.tex != nullptr, "MakeStorageTex allocation failed");
			return t;
		}

		// Copy any sampleable texture into an RAII-guarded host-readable RGBA32F staging texture and download.
		std::vector<float> DownloadRGBA(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
		{
			Require(tex != nullptr, "DownloadRGBA: null texture");
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = VpvGpu::FloatFormat(gpu, 4);
			rp.host_readable = true;
			rp.storable = true;
			Require(rp.format != nullptr, "DownloadRGBA: RGBA32F format unavailable");
			ScopedPlTex staging(gpu, pl_tex_create(gpu, &rp));
			Require(staging.tex != nullptr, "DownloadRGBA: staging texture allocation failed");

			const pl_shader_desc desc[2] = {
				VpvGpu::Sampled("src", tex),
				VpvGpu::Storage("dst", staging.tex),
			};
			const bool okPass = VpvGpu::Pass(dispatch, "test download copy", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y)
    imageStore(dst, p, texelFetch(src, p, 0));
)GLSL", desc, 2, nullptr, 0,
				VpvGpu::DispatchGroups(rp.w, 16), VpvGpu::DispatchGroups(rp.h, 16), 0);
			Require(okPass, "DownloadRGBA: copy pass failed");
			pl_gpu_finish(gpu);

			std::vector<float> out(static_cast<size_t>(rp.w) * static_cast<size_t>(rp.h) * 4u, 0.0f);
			pl_tex_transfer_params tr{};
			tr.tex = staging.tex;
			tr.ptr = out.data();
			Require(pl_tex_download(gpu, &tr), "DownloadRGBA: pl_tex_download failed");
			return out;
		}

		std::vector<float> DownloadR32F(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
		{
			const std::vector<float> rgba = DownloadRGBA(gpu, dispatch, tex);
			const size_t n = rgba.size() / 4u;
			std::vector<float> out(n, 0.0f);
			for (size_t i = 0; i < n; ++i)
				out[i] = rgba[i * 4u];
			return out;
		}

		// Per-frame GPU bundle owning its luma texture and Full- or Compact-layout Unit-4 GrainSplit textures via RAII.
		struct GpuSplitFrame
		{
			ScopedPlTex luma;
			ScopedPlTex splitTex;
			ScopedPlTex splitBTex;
			ScopedPlTex blocksTex;
			GrainSplit::Gpu::Frame frame;
		};

		GpuSplitFrame ComputeGpuSplitFrame(pl_gpu gpu, pl_dispatch dispatch, GrainSplit::Gpu::Splitter& splitter,
			const GrainSplit::Plane& plane, int bits, double codeUnit, int B, const GrainSplit::Params& sp, uint64_t seq,
			GrainSplit::Storage storage = GrainSplit::Storage::Full)
		{
			GpuSplitFrame gf;
			gf.luma = UploadLumaR16(gpu, plane, bits);
			const int bw = (plane.w + B - 1) / B;
			const int bh = (plane.h + B - 1) / B;
			gf.blocksTex = MakeStorageTex(gpu, bw, bh, VpSkeleton::TexFormat::RGBA32F);

			GrainSplit::Gpu::Options opts;
			opts.storage = storage;
			opts.targets.blocks = gf.blocksTex.tex;
			opts.seq = seq;

			if (storage == GrainSplit::Storage::Compact)
			{
				gf.splitTex = MakeStorageTex(gpu, plane.w, plane.h, VpSkeleton::TexFormat::RG16F);
				gf.splitBTex = MakeStorageTex(gpu, plane.w, plane.h, VpSkeleton::TexFormat::RG16);
				opts.targets.split = gf.splitTex.tex;
				opts.targets.splitB = gf.splitBTex.tex;
			}
			else
			{
				gf.splitTex = MakeStorageTex(gpu, plane.w, plane.h, VpSkeleton::TexFormat::RGBA32F);
				opts.targets.split = gf.splitTex.tex;
			}

			const bool ok = splitter.Compute(gpu, dispatch, gf.luma.tex, 0, codeUnit, 1.0, B, sp, opts);
			Require(ok, "GrainSplit::Gpu::Splitter::Compute failed: " + splitter.LastError());
			gf.frame = splitter.Out();
			return gf;
		}

		// Faint moving texture + grain generator (OD:605): left third flat pedestal for true NLF_t floor,
		// right two-thirds band-limited faint 2D sine texture with amplitude derived near noise sigma so
		// Unit-4 single-frame Wiener loses >50% of texture into grainD while 8+4 preserves it in cleanD.
		GrainSplit::Plane MakeFaintTexturePlane(int w, int h, double shiftX, double shiftY, double sigmaCodes, uint32_t seed)
		{
			GrainSplit::Plane p(w, h);
			std::mt19937 rng(seed);
			std::normal_distribution<double> nd(0.0, sigmaCodes > 0.0 ? sigmaCodes : 1.0);
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x)
				{
					const double xs = static_cast<double>(x) - shiftX;
					const double ys = static_cast<double>(y) - shiftY;
					double v = 320.0;
					if (xs >= static_cast<double>(w) / 3.0)
					{
						v = 360.0 + 3.0 * std::sin(0.65 * xs + 0.40 * ys) + 3.0 * std::cos(0.45 * xs - 0.60 * ys);
					}
					if (sigmaCodes > 0.0)
						v += nd(rng);
					v = (std::min)(1023.0, (std::max)(0.0, v));
					p.at(x, y) = std::round(v * 64.0) / 64.0;
				}
			}
			return p;
		}

		// Uniform VpComposed::Plane helper at kBlockStep (8 px) for testing bilinear composed flow upload & warp.
		VpComposed::Plane MakeUniformComposedPlane(int srcW, int srcH, double dx, double dy, float trust = 1.0f)
		{
			VpComposed::Plane cp;
			cp.step = VpComposed::kBlockStep;
			cp.srcW = srcW;
			cp.srcH = srcH;
			cp.w = (srcW + cp.step - 1) / cp.step;
			cp.h = (srcH + cp.step - 1) / cp.step;
			const size_t n = static_cast<size_t>(cp.w) * static_cast<size_t>(cp.h);
			cp.dx.assign(n, static_cast<float>(dx));
			cp.dy.assign(n, static_cast<float>(dy));
			cp.trust.assign(n, trust);
			cp.unc.assign(n, 0.0f);
			return cp;
		}

		// Letterbox-bar test scene (w x h): static tiny-noise bars outside [ay0, ay1) identical across every frame,
		// and high-energy texture + independent Gaussian grain strictly inside [ay0, ay1) (zero flat active tiles).
		GrainSplit::Plane MakeLetterboxActiveStripPlane(int w, int h, int ay0, int ay1, double activeSigma, uint32_t activeSeed)
		{
			GrainSplit::Plane p(w, h);
			std::mt19937 barRng(9001u); // identical across frames -> static letterbox bar noise
			std::normal_distribution<double> barNoise(0.0, 0.25);
			std::mt19937 actRng(activeSeed);
			std::normal_distribution<double> actNoise(0.0, activeSigma);
			for (int y = 0; y < h; ++y)
			{
				const bool inActive = (y >= ay0 && y < ay1);
				for (int x = 0; x < w; ++x)
				{
					double v = 0.0;
					if (inActive)
					{
						v = 400.0
							+ 36.0 * std::sin(0.55 * static_cast<double>(x) + 0.35 * static_cast<double>(y))
							+ 28.0 * std::cos(0.37 * static_cast<double>(x) - 0.51 * static_cast<double>(y))
							+ actNoise(actRng);
					}
					else
					{
						v = 68.0 + barNoise(barRng);
					}
					v = (std::min)(1023.0, (std::max)(0.0, v));
					p.at(x, y) = std::round(v * 64.0) / 64.0;
				}
			}
			return p;
		}

		// Host-readable IOwnerGpuDevice twin + SkeletonMemo + GrainLevelModule RAII rig for testing the live host path.
		struct HostMemoDemand : Vpv::Skeleton::IExternalDemand
		{
			VpSkeleton::SkeletonMemo* memo = nullptr;
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			VpSkeleton::SkeletonMemo::Registration RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
				const std::string& unit, VpSkeleton::OwnerFill fill) override
			{
				return memo->RegisterOwnerFill(id, form, unit, std::move(fill));
			}
			bool UnregisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form, const std::string& unit) override
			{
				return memo->UnregisterOwnerFill(id, form, unit);
			}
		};

		struct ReadableHostOwnerDevice : VpSkeleton::IOwnerGpuDevice
		{
			explicit ReadableHostOwnerDevice(pl_gpu g)
				: gpu(g), backend(g, true), dispatch(pl_dispatch_create(g->log, g))
			{
			}
			~ReadableHostOwnerDevice() override
			{
				for (pl_tex& t : made)
					pl_tex_destroy(gpu, &t);
				if (dispatch != nullptr)
					pl_dispatch_destroy(&dispatch);
			}
			ReadableHostOwnerDevice(const ReadableHostOwnerDevice&) = delete;
			ReadableHostOwnerDevice& operator=(const ReadableHostOwnerDevice&) = delete;

			void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(gpu)); }
			void* OwnerDispatch() const override { return static_cast<void*>(dispatch); }
			uint64_t OwnerMaxSharedMemory() const override { return gpu != nullptr ? uint64_t(gpu->glsl.max_shmem_size) : 0u; }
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

		struct LiveHostGrainLevelRig
		{
			pl_gpu gpu = nullptr;
			ReadableHostOwnerDevice device;
			VpSkeleton::SkeletonMemo memo;
			HostMemoDemand demand;
			GrainSplit::Gpu::GrainSplitOwnerModule splitModule;
			GrainSplit::LevelGpu::GrainLevelModule module;

			explicit LiveHostGrainLevelRig(pl_gpu g) : gpu(g), device(g)
			{
				Require(device.dispatch != nullptr, "LiveHostGrainLevelRig: pl_dispatch creation failed");
				demand.memo = &memo;
				memo.SetHost(this);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(1) << 30);
				memo.SetGpuDevice(&device);
				Require(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
					== VpSkeleton::SkeletonMemo::Registration::Registered,
					"LiveHostGrainLevelRig: P13 source-plane owner registration failed");
			}
			~LiveHostGrainLevelRig()
			{
				RendererExtension::LifecycleFacts lf;
				lf.host = this;
				lf.kind = RendererExtension::Lifecycle::GpuReleased;
				module.OnLifecycle(lf);
				memo.ReleaseGpuSpots();
				Vpv::Capture::SourcePlanes::Forget(this);
			}
			LiveHostGrainLevelRig(const LiveHostGrainLevelRig&) = delete;
			LiveHostGrainLevelRig& operator=(const LiveHostGrainLevelRig&) = delete;

			void Observe(int w, int h)
			{
				VpSkeleton::Dims luma;
				luma.width = static_cast<uint32_t>(w);
				luma.height = static_cast<uint32_t>(h);
				Require(splitModule.Observe(this, luma, VpSkeleton::Dims{}, &demand),
					"LiveHostGrainLevelRig: P10 owner fill observe failed");
				Require(module.Observe(this, luma, &demand),
					"LiveHostGrainLevelRig: P10g owner fill observe failed");
			}

			void OfferLuma(uint64_t seq, pl_tex tex)
			{
				Vpv::Capture::SourcePlaneSet set;
				set.seq = seq;
				set.planes = 1;
				set.tex[0] = tex;
				set.components[0] = 1;
				set.repr.sys = PL_COLOR_SYSTEM_BT_709;
				set.repr.levels = PL_COLOR_LEVELS_LIMITED;
				set.repr.bits.sample_depth = 16;
				set.repr.bits.color_depth = 10;
				set.repr.bits.bit_shift = 6;
				set.origin = "T-A4 live host WARP test";
				Require(Vpv::Capture::SourcePlanes::Offer(this, set), "LiveHostGrainLevelRig: Offer P13 failed");
			}

			void EndFrame(uint64_t seq)
			{
				memo.OnSeal(seq);
				Vpv::Capture::SourcePlanes::BeginFrame(this);
			}
		};

		// Standalone Unit-4 single-frame kP10gGrainLevel pass (GrainLevelGpu.h law) for bit-exact negative control.
		std::vector<float> RunStandaloneUnit4P10g(pl_gpu gpu, pl_dispatch dispatch, const GrainSplit::Gpu::Frame& gs, float nScale)
		{
			ScopedPlTex dst = MakeStorageTex(gpu, gs.bw, gs.bh, VpSkeleton::TexFormat::RGBA32F);
			std::vector<pl_shader_desc> desc;
			GrainSplit::Gpu::BindView(gs, desc);
			desc.push_back(VpvGpu::Storage("gv_out", dst.tex));
			const int activeRect[4] = { 0, 0, gs.w, gs.h };
			const GrainSplit::Gpu::ActiveRect originRect = GrainSplit::Gpu::BlockOrigin(gs);
			const int originPx[2] = { originRect.x0, originRect.y0 };
			const pl_shader_var vars[3] = {
				{ pl_var_ivec4("gv_active_rect"), activeRect, true },
				{ pl_var_float("gv_n_scale"), &nScale, true },
				{ pl_var_ivec2("gv_origin"), originPx, true },
			};
			const std::string header = GrainSplit::LevelGpu::HeaderGlslUniforms(gs);
			const size_t shmem = 256u * 2u * sizeof(float);
			const bool ok = VpvGpu::Pass(dispatch, "standalone unit-4 P10g", header,
				GrainSplit::LevelGpu::OriginBodyGlslUniforms().c_str(),
				desc.data(), static_cast<int>(desc.size()), vars, 3,
				gs.bw, gs.bh, shmem, 16, 16);
			Require(ok, "standalone unit-4 P10g dispatch failed");
			return DownloadRGBA(gpu, dispatch, dst.tex);
		}

		// Independent CPU block-mean g and lag-1 rho1 matching kFinalizeP10gBody semantics.
		void ComputeCpuBlockGateAndRho1(const GrainSplit::Split& curSplit, const GrainSplit::Plane& prevD,
			const GrainLevel::BlockField& prevField, const GrainLevel::Result& cpuT1, const GrainLevel::Params& lp,
			std::vector<double>& outBlockG, std::vector<double>& outBlockRho1)
		{
			const int w = curSplit.w, h = curSplit.h, B = curSplit.B, bw = curSplit.bw, bh = curSplit.bh;
			const size_t nBlocks = static_cast<size_t>(bw) * static_cast<size_t>(bh);
			outBlockG.assign(nBlocks, 0.0);
			outBlockRho1.assign(nBlocks, -1.0);

			const GrainSplit::Plane dCur = GrainLevel::BandD(curSplit);
			const GrainLevel::Warped prevWarp = GrainLevel::WarpBicubic(prevD, prevField, w, h);
			const GrainLevel::Regions reg = GrainLevel::CrossRegions(dCur, prevWarp, curSplit.base, prevField, curSplit.N,
				nullptr, nullptr, lp, B);

			for (int by = 0; by < bh; ++by)
			{
				for (int bx = 0; bx < bw; ++bx)
				{
					const int x0 = bx * B, y0 = by * B;
					const int x1 = (std::min)(w, x0 + B), y1 = (std::min)(h, y0 + B);
					double gSum = 0.0;
					int gCnt = 0;
					for (int y = y0; y < y1; ++y)
						for (int x = x0; x < x1; ++x)
						{
							gSum += cpuT1.gate.at(x, y);
							++gCnt;
						}
					const size_t idx = static_cast<size_t>(by) * static_cast<size_t>(bw) + static_cast<size_t>(bx);
					outBlockG[idx] = gCnt > 0 ? (gSum / static_cast<double>(gCnt)) : 0.0;

					const int rx0 = (std::max)(0, x0 / reg.R);
					const int ry0 = (std::max)(0, y0 / reg.R);
					const int rx1 = (std::min)(reg.rw, (x0 + B + reg.R - 1) / reg.R);
					const int ry1 = (std::min)(reg.rh, (y0 + B + reg.R - 1) / reg.R);
					double rSum = 0.0;
					int rCnt = 0;
					for (int ry = ry0; ry < ry1; ++ry)
					{
						for (int rx = rx0; rx < rx1; ++rx)
						{
							const size_t ri = static_cast<size_t>(ry) * static_cast<size_t>(reg.rw) + static_cast<size_t>(rx);
							if (reg.trusted[ri] && !reg.skip[ri])
							{
								const double raw = reg.C[ri] / (std::max)(reg.E[ri], 1e-12);
								rSum += (std::max)(0.0, (std::min)(1.0, raw));
								++rCnt;
							}
						}
					}
					outBlockRho1[idx] = rCnt > 0 ? (rSum / static_cast<double>(rCnt)) : -1.0;
				}
			}
		}
	}

	TEST_CLASS(GrainLevelTemporalGpuWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpCpuVsGpuParityAndTierOffNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpCpuVsGpuParityAndTierOffNegativeControl)
		{
			ScopedLibplaceboD3d11 dev;
			Require(dev.Create(), "WARP D3D11 device creation failed");
			ScopedSplitter splitter(dev.gpu);
			ScopedTemporalEstimator est(dev.gpu);
			ScopedTemporalEstimator offEst(dev.gpu);

			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kB = 16;
			constexpr int kCurIdx = 8;        // 8 back (0..7) + 2 ahead (9..10)
			constexpr int kTotalFrames = 11;
			constexpr double kVx = 0.65;      // subpixel horizontal drift per frame
			constexpr double kVy = 0.35;      // subpixel vertical drift per frame
			constexpr double kSigma = 2.5;
			constexpr double kSourceHz = 24.0;

			GrainLevel::Params lp;
			lp.split = GrainSplit::DefaultParams();
			lp.split.sourceBits = 10;

			// Build synthetic 11-frame sequence + independent CPU GrainSplit + GPU GrainSplit.
			std::vector<GrainSplit::Plane> cpuY;
			std::vector<GrainSplit::Split> cpuSplits;
			std::vector<GrainSplit::Plane> cpuBandsD;
			std::vector<GpuSplitFrame> gpuFrames;
			cpuY.reserve(kTotalFrames);
			cpuSplits.reserve(kTotalFrames);
			cpuBandsD.reserve(kTotalFrames);
			gpuFrames.reserve(kTotalFrames);

			for (int k = 0; k < kTotalFrames; ++k)
			{
				cpuY.push_back(MakeSyntheticPlane(kW, kH, 10, kVx * k, kVy * k, kSigma, 1000u + static_cast<uint32_t>(k)));
				cpuSplits.push_back(GrainSplit::Compute(cpuY.back(), 1.0, kB, lp.split));
				cpuBandsD.push_back(GrainLevel::BandD(cpuSplits.back()));
				gpuFrames.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
					cpuY.back(), 10, kCodeUnit10, kB, lp.split, static_cast<uint64_t>(k + 1)));
			}

			// Constant subpixel lag-1 flow: current frame k -> previous frame k-1 is (-kVx, -kVy).
			GrainLevel::BlockField lag1Field;
			lag1Field.Init(kW, kH, kB, -kVx, -kVy, true);

			// Run independent CPU GrainLevel::Estimator over frames 0..kCurIdx.
			GrainLevel::Estimator cpuEst(lp);
			GrainLevel::Result cpuT1;
			for (int k = 0; k <= kCurIdx; ++k)
			{
				GrainLevel::Context ctx;
				ctx.sourceHz = kSourceHz;
				ctx.field = &lag1Field;
				cpuT1 = cpuEst.Step(cpuSplits[k], ctx);
			}
			Require(cpuT1.mode == GrainLevel::Mode::Temporal, "CPU reference must reach Temporal mode on frame 8");

			// Build 8 back + 2 ahead neighbours for CPU NeighbourWiener and GPU TemporalEstimator.
			std::vector<GrainLevel::BlockField> nbFields;
			std::vector<GrainLevel::Neighbour> cpuNeighbours;
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> gpuNeighbours;
			nbFields.reserve(kTotalFrames - 1);
			cpuNeighbours.reserve(kTotalFrames - 1);
			gpuNeighbours.reserve(kTotalFrames - 1);

			for (int k = 0; k < kTotalFrames; ++k)
			{
				if (k == kCurIdx)
					continue;
				const int offset = k - kCurIdx; // -8..-1, +1..+2
				GrainLevel::BlockField bf;
				bf.Init(kW, kH, kB, kVx * offset, kVy * offset, true);
				nbFields.push_back(std::move(bf));
			}
			size_t fIdx = 0;
			for (int k = 0; k < kTotalFrames; ++k)
			{
				if (k == kCurIdx)
					continue;
				const int offset = k - kCurIdx;

				GrainLevel::Neighbour cn;
				cn.d = &cpuBandsD[k];
				cn.field = nbFields[fIdx];
				cn.epoch = 0;
				cn.offset = offset;
				cn.fact = GrainLevel::RepeatFact::Unknown;
				cpuNeighbours.push_back(cn);

				GrainSplit::LevelGpu::TemporalNeighbourInput gn;
				gn.lumaTex = gpuFrames[k].luma.tex;
				gn.split = &gpuFrames[k].frame;
				gn.lumaComponent = 0;
				gn.lumaCodeUnit = kCodeUnit10;
				gn.nScale = 1.0f;
				gn.flow.blockField = &nbFields[fIdx];
				gn.epoch = 0;
				gn.offset = offset;
				gn.repeatFact = GrainLevel::RepeatFact::Unknown;
				gpuNeighbours.push_back(gn);
				++fIdx;
			}

			GrainLevel::Window win8plus2;
			win8plus2.back = 8;
			win8plus2.ahead = 2;
			const GrainLevel::NeighbourResult cpuNb = GrainLevel::NeighbourWiener(
				cpuSplits[kCurIdx], cpuT1, cpuNeighbours, 0, win8plus2, lp);
			Require(cpuNb.usedNeighbours == 10 && cpuNb.droppedRepeat == 0,
				"CPU reference NeighbourWiener kept all 10 genuine neighbours");

			std::vector<double> cpuBlockG, cpuBlockRho1;
			ComputeCpuBlockGateAndRho1(cpuSplits[kCurIdx], cpuBandsD[kCurIdx - 1], lag1Field, cpuT1, lp, cpuBlockG, cpuBlockRho1);

			// Run GPU TemporalEstimator sequentially over frames 0..kCurIdx (mirroring CPU L1 history buildup).
			GrainSplit::LevelGpu::TemporalResult gpuRes;
			for (int k = 0; k <= kCurIdx; ++k)
			{
				GrainSplit::LevelGpu::TemporalInput tin;
				tin.curSplit = &gpuFrames[k].frame;
				tin.curLuma = gpuFrames[k].luma.tex;
				tin.curLumaComponent = 0;
				tin.curLumaCodeUnit = kCodeUnit10;
				tin.prevFlow.blockField = &lag1Field;
				tin.sourceHz = kSourceHz;
				tin.curEpoch = 0;
				tin.sourceBits = 10;
				tin.activeTier = GrainLevel::ActiveGrainTier::Full;
				tin.queueAhead = 2; // clamps 8+4 -> 8+2
				tin.params = lp;
				if (k == kCurIdx)
				{
					tin.neighbours = gpuNeighbours.data();
					tin.neighbourCount = gpuNeighbours.size();
					tin.wantPixelOutputs = true;
					tin.readbackDiagnostics = true;
				}
				const bool ok = est.estimator.Compute(dev.gpu, dev.dispatch, tin, gpuRes);
				Require(ok && gpuRes.ok, "TemporalEstimator::Compute failed on frame " + std::to_string(k) + ": " + gpuRes.error);
			}

			Require(gpuRes.usedTemporal && gpuRes.usedOptionB && gpuRes.mode == GrainLevel::Mode::Temporal,
				"GPU frame 8 ran Temporal + Option B");
			Require(gpuRes.window.back == 8 && gpuRes.window.ahead == 2 && gpuRes.window.aheadClamped,
				"GPU Full tier clamped window to 8+2");
			Require(gpuRes.offered == 10 && gpuRes.usedNeighbours == 10 && gpuRes.droppedRepeat == 0,
				"GPU kept all 10 genuine subpixel-shifted neighbours");
			Require(gpuRes.temporalDispatches > 0, "GPU temporal frame recorded > 0 temporalDispatches");

			// Download GPU outputs (RGBA32F p10g + R32F cleanD, grainD, keff) and GPU Unit-4 split for D_t identity.
			const std::vector<float> gpuP10g = DownloadRGBA(dev.gpu, dev.dispatch, gpuRes.p10g);
			const std::vector<float> gpuCleanD = DownloadR32F(dev.gpu, dev.dispatch, gpuRes.cleanD);
			const std::vector<float> gpuGrainD = DownloadR32F(dev.gpu, dev.dispatch, gpuRes.grainD);
			const std::vector<float> gpuKeff = DownloadR32F(dev.gpu, dev.dispatch, gpuRes.keff);
			const std::vector<float> gpuSplitRgba = DownloadRGBA(dev.gpu, dev.dispatch, gpuFrames[kCurIdx].frame.split);

			// 1. Exact cleanD + grainD == D_t identity within 1e-5 across every pixel
			//    (using the exact UNORM16 -> FP32 code extraction performed on GPU, plus double-precision cross-check).
			double maxIdentityErr = 0.0;
			double maxExtractErr = 0.0;
			for (int y = 0; y < kH; ++y)
			{
				for (int x = 0; x < kW; ++x)
				{
					const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
					const uint16_t raw16 = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(cpuY[kCurIdx].at(x, y) * 64.0))));
					const float yCodesF = (static_cast<float>(raw16) / 65535.0f) / static_cast<float>(kCodeUnit10);
					const float dGpuF = yCodesF - gpuSplitRgba[i * 4u + 3u];
					const double dDouble = cpuY[kCurIdx].at(x, y) - static_cast<double>(gpuSplitRgba[i * 4u + 3u]);
					const double err = std::fabs((static_cast<double>(gpuCleanD[i]) + static_cast<double>(gpuGrainD[i])) - static_cast<double>(dGpuF));
					maxIdentityErr = (std::max)(maxIdentityErr, err);
					maxExtractErr = (std::max)(maxExtractErr, std::fabs(static_cast<double>(dGpuF) - dDouble));
				}
			}
			char diag[320];
			std::snprintf(diag, sizeof(diag), "T-A4 PARITY identity max|cleanD+grainD-D_t| = %.3e (fp32 extract diff %.3e)",
				maxIdentityErr, maxExtractErr);
			LogMsg(diag);
			Require(maxIdentityErr <= 1e-5, "cleanD + grainD must equal D_t within 1e-5 across every pixel");
			Require(maxExtractErr <= 1e-4, "FP32 extracted D_t must agree with double Y - base within FP32 ULP");

			// 2. kP10gGrainLevel (RGBA32F: N_b, g, retained, rho1) parity against independent CPU GrainLevel.h.
			const int bw = cpuSplits[kCurIdx].bw;
			const int bh = cpuSplits[kCurIdx].bh;
			const size_t nBlocks = static_cast<size_t>(bw) * static_cast<size_t>(bh);
			double sumRelN = 0.0, maxRelN = 0.0;
			double sumAbsG = 0.0, sumRelRet = 0.0, sumAbsRho = 0.0;
			int rhoChecked = 0;
			int texturedActiveBlocks = 0;
			for (size_t i = 0; i < nBlocks; ++i)
			{
				const double gN = gpuP10g[i * 4u + 0u];
				const double gG = gpuP10g[i * 4u + 1u];
				const double gRet = gpuP10g[i * 4u + 2u];
				const double gRho = gpuP10g[i * 4u + 3u];
				const double cN = cpuT1.Nb[i];
				const double cG = cpuBlockG[i];
				const double cRet = cpuT1.retained[i];
				const double cRho = cpuBlockRho1[i];

				const double denomN = (std::max)(cN, 1e-2);
				const double relN = std::fabs(gN - cN) / denomN;
				sumRelN += relN;
				maxRelN = (std::max)(maxRelN, relN);
				sumAbsG += std::fabs(gG - cG);
				sumRelRet += std::fabs(gRet - cRet) / denomN;
				Require(gG >= 0.0 && gG <= 1.0 + 1e-6, "p10g.y (g) must stay in [0, 1]");
				Require(gRet >= 0.0 && gRet <= gN * (1.0 + 1e-4), "p10g.z (retained) must stay in [0, N_b]");
				if (cRho >= 0.0)
				{
					Require(gRho >= 0.0 && gRho <= 1.0 + 1e-6, "p10g.w (rho1) on trusted block must stay in [0, 1]");
					sumAbsRho += std::fabs(gRho - cRho);
					++rhoChecked;
				}
				if (gG > 0.1 && gRho > 0.2)
					++texturedActiveBlocks;
			}
			const double meanRelN = sumRelN / static_cast<double>(nBlocks);
			const double meanAbsG = sumAbsG / static_cast<double>(nBlocks);
			const double meanRelRet = sumRelRet / static_cast<double>(nBlocks);
			const double meanAbsRho = rhoChecked > 0 ? (sumAbsRho / static_cast<double>(rhoChecked)) : 1.0;

			// 3. Option B cleanD & keff parity on interior (margin 16 px away from border warp rejections).
			double sumDiffSq = 0.0, sumRefSq = 0.0, sumKeffGpu = 0.0, sumKeffCpu = 0.0;
			int intCnt = 0;
			for (int y = 16; y < kH - 16; ++y)
			{
				for (int x = 16; x < kW - 16; ++x)
				{
					const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
					const double gd = gpuCleanD[i];
					const double cd = cpuNb.cleanD.at(x, y);
					sumDiffSq += (gd - cd) * (gd - cd);
					sumRefSq += cd * cd;
					sumKeffGpu += gpuKeff[i];
					sumKeffCpu += cpuNb.keff.at(x, y);
					++intCnt;
				}
			}
			const double cleanRelRms = std::sqrt(sumDiffSq / (std::max)(sumRefSq, 1e-12));
			const double meanKeffGpu = sumKeffGpu / static_cast<double>(intCnt);
			const double meanKeffCpu = sumKeffCpu / static_cast<double>(intCnt);

			std::snprintf(diag, sizeof(diag),
				"T-A4 PARITY meanRelN=%.4f maxRelN=%.4f meanAbsG=%.4f meanRelRet=%.4f meanAbsRho=%.4f cleanRelRms=%.4f keff(gpu=%.2f,cpu=%.2f) activeBlks=%d",
				meanRelN, maxRelN, meanAbsG, meanRelRet, meanAbsRho, cleanRelRms, meanKeffGpu, meanKeffCpu, texturedActiveBlocks);
			LogMsg(diag);

			Require(meanRelN <= 0.05 && maxRelN <= 0.15, "p10g N_b must match CPU GrainLevel.h within derived L1 bin tolerance");
			Require(meanAbsG <= 0.03, "p10g g must match CPU GrainLevel.h block-mean gate");
			Require(meanRelRet <= 0.06, "p10g retained must match CPU GrainLevel.h");
			Require(rhoChecked > 0 && meanAbsRho <= 0.03, "p10g rho1 must match CPU CrossRegions correlation");
			Require(cleanRelRms <= 0.08, "Option B cleanD must match CPU NeighbourWiener closely");
			Require(meanKeffGpu >= 6.0 && std::fabs(meanKeffGpu - meanKeffCpu) <= 0.5,
				"Option B interior keff must match CPU and keep warped neighbours");
			Require(texturedActiveBlocks >= 4, "temporal path must produce non-trivial g and rho1 on textured blocks");

			// 4. Same-input ActiveGrainTier::Off negative control: 0 temporal dispatches + bit-identical Unit-4 law!
			GrainSplit::LevelGpu::TemporalInput offIn;
			offIn.curSplit = &gpuFrames[kCurIdx].frame;
			offIn.curLuma = gpuFrames[kCurIdx].luma.tex;
			offIn.curLumaComponent = 0;
			offIn.curLumaCodeUnit = kCodeUnit10;
			offIn.prevFlow.blockField = &lag1Field;
			offIn.neighbours = gpuNeighbours.data();
			offIn.neighbourCount = gpuNeighbours.size();
			offIn.sourceHz = kSourceHz;
			offIn.curEpoch = 0;
			offIn.sourceBits = 10;
			offIn.activeTier = GrainLevel::ActiveGrainTier::Off;
			offIn.wantPixelOutputs = true;
			offIn.params = lp;

			GrainSplit::LevelGpu::TemporalResult offRes;
			Require(offEst.estimator.Compute(dev.gpu, dev.dispatch, offIn, offRes) && offRes.ok,
				"ActiveGrainTier::Off Compute failed: " + offRes.error);
			Require(!offRes.usedTemporal && !offRes.usedOptionB && offRes.temporalDispatches == 0 &&
				offRes.mode == GrainLevel::Mode::SingleFrame && offRes.reason == GrainLevel::Reason::None,
				"ActiveGrainTier::Off must run 0 temporal dispatches in SingleFrame mode");

			const std::vector<float> offP10g = DownloadRGBA(dev.gpu, dev.dispatch, offRes.p10g);
			const std::vector<float> unit4P10g = RunStandaloneUnit4P10g(dev.gpu, dev.dispatch, gpuFrames[kCurIdx].frame, 1.0f);
			Require(offP10g.size() == unit4P10g.size() &&
				std::memcmp(offP10g.data(), unit4P10g.data(), offP10g.size() * sizeof(float)) == 0,
				"ActiveGrainTier::Off p10g MUST be bit-identical to standalone Unit-4 single-frame law");

			// Confirm temporal p10g genuinely differs from Off p10g (non-vacuous proof).
			Require(std::memcmp(gpuP10g.data(), offP10g.data(), gpuP10g.size() * sizeof(float)) != 0,
				"temporal p10g must differ measurably from Off single-frame p10g");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpC8RepeatFrameRejectionWithGateOffNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpC8RepeatFrameRejectionWithGateOffNegativeControl)
		{
			ScopedLibplaceboD3d11 dev;
			Require(dev.Create(), "WARP D3D11 device creation failed");
			ScopedSplitter splitter(dev.gpu);
			ScopedTemporalEstimator estOn(dev.gpu);
			ScopedTemporalEstimator estOff(dev.gpu);
			ScopedTemporalEstimator estFrozenOn(dev.gpu);
			ScopedTemporalEstimator estFrozenOff(dev.gpu);

			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kB = 16;
			constexpr double kSigma = 3.0;
			constexpr double kSourceHz = 24.0;

			GrainLevel::Params lp;
			lp.split = GrainSplit::DefaultParams();
			lp.split.sourceBits = 10;

			// Static scene: previous frame (independent grain), current frame, and 4 genuine independent-grain neighbours.
			const GrainSplit::Plane yPrev = MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, kSigma, 2001u);
			const GrainSplit::Plane yCur = MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, kSigma, 2002u);
			const GpuSplitFrame gfPrev = ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, yPrev, 10, kCodeUnit10, kB, lp.split, 1u);
			const GpuSplitFrame gfCur = ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, yCur, 10, kCodeUnit10, kB, lp.split, 2u);

			std::vector<GpuSplitFrame> genuineNb;
			genuineNb.reserve(4);
			for (int i = 0; i < 4; ++i)
			{
				const GrainSplit::Plane yn = MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, kSigma, 2100u + static_cast<uint32_t>(i));
				genuineNb.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, yn, 10, kCodeUnit10, kB, lp.split, 10u + i));
			}

			GrainLevel::BlockField zeroField;
			zeroField.Init(kW, kH, kB, 0.0, 0.0, true);

			// 8 offered neighbours: 2 flagged RepeatFact::Repeat (exact duplicate of cur),
			// 2 unflagged RepeatFact::Unknown (exact duplicate of cur -> caught by GPU block MSE test),
			// 4 genuine temporally independent grain neighbours (Unknown / Distinct).
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> mixedNb;
			mixedNb.reserve(8);
			auto addNb = [&](const GpuSplitFrame& gf, int offset, GrainLevel::RepeatFact fact) {
				GrainSplit::LevelGpu::TemporalNeighbourInput nb;
				nb.lumaTex = gf.luma.tex;
				nb.split = &gf.frame;
				nb.lumaComponent = 0;
				nb.lumaCodeUnit = kCodeUnit10;
				nb.nScale = 1.0f;
				nb.flow.blockField = &zeroField;
				nb.epoch = 0;
				nb.offset = offset;
				nb.repeatFact = fact;
				mixedNb.push_back(nb);
			};
			addNb(gfCur, -1, GrainLevel::RepeatFact::Repeat);
			addNb(gfCur, -2, GrainLevel::RepeatFact::Repeat);
			addNb(gfCur, -3, GrainLevel::RepeatFact::Unknown);
			addNb(gfCur, -4, GrainLevel::RepeatFact::Unknown);
			addNb(genuineNb[0], -5, GrainLevel::RepeatFact::Unknown);
			addNb(genuineNb[1], -6, GrainLevel::RepeatFact::Distinct);
			addNb(genuineNb[2], -7, GrainLevel::RepeatFact::Unknown);
			addNb(genuineNb[3], -8, GrainLevel::RepeatFact::Distinct);

			auto runTwoFrames = [&](GrainSplit::LevelGpu::TemporalEstimator& te,
				const std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput>& nbs,
				bool gateEnabled, GrainSplit::LevelGpu::TemporalResult& outRes) {
				GrainLevel::Params p = lp;
				p.repeatGate = gateEnabled;
				// Frame 0 primes m_prevD
				GrainSplit::LevelGpu::TemporalInput t0;
				t0.curSplit = &gfPrev.frame;
				t0.curLuma = gfPrev.luma.tex;
				t0.curLumaCodeUnit = kCodeUnit10;
				t0.prevFlow.blockField = &zeroField;
				t0.sourceHz = kSourceHz;
				t0.sourceBits = 10;
				t0.activeTier = GrainLevel::ActiveGrainTier::Full;
				t0.queueAhead = 0;
				t0.params = p;
				GrainSplit::LevelGpu::TemporalResult r0;
				Require(te.Compute(dev.gpu, dev.dispatch, t0, r0) && r0.ok, "C8 frame 0 failed: " + r0.error);

				// Frame 1 evaluates Option B + C8 repeat gate with synchronous diagnostics readback
				GrainSplit::LevelGpu::TemporalInput t1 = t0;
				t1.curSplit = &gfCur.frame;
				t1.curLuma = gfCur.luma.tex;
				t1.neighbours = nbs.data();
				t1.neighbourCount = nbs.size();
				t1.wantPixelOutputs = true;
				t1.readbackDiagnostics = true;
				Require(te.Compute(dev.gpu, dev.dispatch, t1, outRes) && outRes.ok, "C8 frame 1 failed: " + outRes.error);
			};

			// Gate ON (C8 active): rejects 2 via RepeatFact::Repeat + 2 via GPU block MSE test, keeps 4 genuine.
			GrainSplit::LevelGpu::TemporalResult resOn;
			runTwoFrames(estOn.estimator, mixedNb, true, resOn);
			Require(resOn.usedTemporal && resOn.usedOptionB, "C8 gate-on ran Option B");
			Require(resOn.offered == 8, "C8 offered == 8");
			Require(resOn.droppedByFacts == 2, "C8 droppedByFacts == 2");
			Require(resOn.blockTestRuns == 6, "C8 blockTestRuns == 6 (every non-RepeatFact::Repeat neighbour)");
			Require(resOn.repeatJudged == 6, "C8 repeatJudged == 6");
			Require(resOn.droppedByBlockTest == 2, "C8 droppedByBlockTest == 2 (unflagged duplicates)");
			Require(resOn.droppedRepeat == 4, "C8 droppedRepeat == 4 total");
			Require(resOn.usedNeighbours == 4, "C8 usedNeighbours == 4 genuine neighbours");

			// Same-input negative control: repeatGate = false keeps all 8 (including the 4 duplicates!).
			GrainSplit::LevelGpu::TemporalResult resOff;
			runTwoFrames(estOff.estimator, mixedNb, false, resOff);
			Require(resOff.usedTemporal && resOff.usedOptionB, "C8 gate-off ran Option B");
			Require(resOff.offered == 8 && resOff.droppedByFacts == 0 && resOff.droppedByBlockTest == 0 &&
				resOff.blockTestRuns == 0 && resOff.droppedRepeat == 0 && resOff.usedNeighbours == 8,
				"negative control: repeatGate=false drops 0 repeats and keeps all 8 neighbours");

			// Prove the hazard on flat-zone pixels (where true detail D_true == 0, so any cleanD energy is grain leakage!):
			const std::vector<float> cleanOn = DownloadR32F(dev.gpu, dev.dispatch, resOn.cleanD);
			const std::vector<float> grainOn = DownloadR32F(dev.gpu, dev.dispatch, resOn.grainD);
			const std::vector<float> cleanOff = DownloadR32F(dev.gpu, dev.dispatch, resOff.cleanD);
			const std::vector<float> grainOff = DownloadR32F(dev.gpu, dev.dispatch, resOff.grainD);

			auto flatEnergy = [&](const std::vector<float>& buf) -> double {
				double s = 0.0;
				int c = 0;
				for (int y = 8; y < kH - 8; ++y)
					for (int x = 8; x < kW / 3 - 4; ++x)
					{
						const double v = buf[static_cast<size_t>(y) * kW + static_cast<size_t>(x)];
						s += v * v;
						++c;
					}
				return c > 0 ? s / static_cast<double>(c) : 0.0;
			};
			auto flatCorrWithD = [&](const std::vector<float>& cleanBuf, const std::vector<float>& grainBuf) -> double {
				double sCD = 0.0, sCC = 0.0, sDD = 0.0;
				for (int y = 8; y < kH - 8; ++y)
					for (int x = 8; x < kW / 3 - 4; ++x)
					{
						const size_t idx = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
						const double c = cleanBuf[idx];
						const double d = c + static_cast<double>(grainBuf[idx]);
						sCD += c * d;
						sCC += c * c;
						sDD += d * d;
					}
				const double den = std::sqrt(sCC * sDD);
				return den > 1e-12 ? (sCD / den) : 0.0;
			};
			const double flatCleanVarOn = flatEnergy(cleanOn);
			const double flatCleanVarOff = flatEnergy(cleanOff);
			const double flatGrainVarOn = flatEnergy(grainOn);
			const double flatGrainVarOff = flatEnergy(grainOff);
			const double flatCorrOn = flatCorrWithD(cleanOn, grainOn);
			const double flatCorrOff = flatCorrWithD(cleanOff, grainOff);

			char diag[320];
			std::snprintf(diag, sizeof(diag),
				"T-A4 C8 MIXED flatCleanVar(on=%.4f, off=%.4f) flatGrainVar(on=%.4f, off=%.4f) flatCorr(on=%.3f, off=%.3f)",
				flatCleanVarOn, flatCleanVarOff, flatGrainVarOn, flatGrainVarOff, flatCorrOn, flatCorrOff);
			LogMsg(diag);
			Require(flatCleanVarOff > 2.0 * flatCleanVarOn,
				"negative control: repeatGate=false must leak >2x grain energy into cleanD on flat zone");
			Require(flatGrainVarOn > flatGrainVarOff,
				"C8 gate-on must retain strictly more true grain energy in grainD than gate-off");
			Require(flatCorrOff > 0.35 && std::fabs(flatCorrOn) < 0.20,
				"C8 gate-on keeps flat cleanD uncorrelated with current-frame grain while gate-off pulls grain into cleanD");

			// All-repeat frozen frame: 4 unflagged duplicates of cur, 0 genuine neighbours.
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> frozenNb;
			frozenNb.reserve(4);
			for (int k = 1; k <= 4; ++k)
			{
				GrainSplit::LevelGpu::TemporalNeighbourInput nb;
				nb.lumaTex = gfCur.luma.tex;
				nb.split = &gfCur.frame;
				nb.lumaComponent = 0;
				nb.lumaCodeUnit = kCodeUnit10;
				nb.nScale = 1.0f;
				nb.flow.blockField = &zeroField;
				nb.epoch = 0;
				nb.offset = -k;
				nb.repeatFact = GrainLevel::RepeatFact::Unknown;
				frozenNb.push_back(nb);
			}
			GrainSplit::LevelGpu::TemporalResult fOn, fOff;
			runTwoFrames(estFrozenOn.estimator, frozenNb, true, fOn);
			runTwoFrames(estFrozenOff.estimator, frozenNb, false, fOff);

			Require(fOn.droppedByBlockTest == 4 && fOn.usedNeighbours == 0,
				"frozen frame with C8 on drops all 4 unflagged repeats (usedNeighbours == 0)");
			Require(fOff.droppedByBlockTest == 0 && fOff.usedNeighbours == 4,
				"negative control: frozen frame with C8 off keeps all 4 repeats");

			const std::vector<float> keffFrozenOn = DownloadR32F(dev.gpu, dev.dispatch, fOn.keff);
			const std::vector<float> cleanFrozenOn = DownloadR32F(dev.gpu, dev.dispatch, fOn.cleanD);
			const std::vector<float> cleanFrozenOff = DownloadR32F(dev.gpu, dev.dispatch, fOff.cleanD);
			double maxKeffOn = 0.0;
			for (float k : keffFrozenOn)
				maxKeffOn = (std::max)(maxKeffOn, static_cast<double>(k));
			Require(maxKeffOn == 0.0, "frozen frame with C8 on falls back cleanly to L1+L2 (keff == 0 everywhere)");
			Require(flatEnergy(cleanFrozenOff) > 4.0 * (std::max)(flatEnergy(cleanFrozenOn), 1e-6),
				"negative control: frozen frame with C8 off mistakes repeated grain for static detail (>4x flat clean energy)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpQ6TwelveBitNScaleParityAndCutFadeSingleFrameFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpQ6TwelveBitNScaleParityAndCutFadeSingleFrameFallback)
		{
			ScopedLibplaceboD3d11 dev;
			Require(dev.Create(), "WARP D3D11 device creation failed");
			ScopedSplitter splitter(dev.gpu);
			ScopedTemporalEstimator estFallback(dev.gpu);
			ScopedTemporalEstimator estNative12(dev.gpu);
			ScopedTemporalEstimator estQ6(dev.gpu);
			ScopedTemporalEstimator estBug(dev.gpu);

			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kB = 16;
			constexpr double kSourceHz = 24.0;

			// ---- Part A: Cut & Fade single-frame fallback with curD == nullptr (both GLT_HAS_D == 1 and 0) ----
			{
				GrainLevel::Params lp;
				lp.split = GrainSplit::DefaultParams();
				lp.split.sourceBits = 10;

				const GrainSplit::Plane y0 = MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, 2.5, 3001u);
				const GrainSplit::Plane y1 = MakeSyntheticPlane(kW, kH, 10, 0.5, 0.0, 2.5, 3002u);
				const GrainSplit::Plane yCut = MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, 2.5, 3003u);
				const GpuSplitFrame gf0 = ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, y0, 10, kCodeUnit10, kB, lp.split, 1u);
				const GpuSplitFrame gf1 = ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, y1, 10, kCodeUnit10, kB, lp.split, 2u);
				const GpuSplitFrame gfCut = ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, yCut, 10, kCodeUnit10, kB, lp.split, 3u);

				GrainLevel::BlockField bf;
				bf.Init(kW, kH, kB, -0.5, 0.0, true);

				// Prime temporal history on frames 0 and 1.
				GrainSplit::LevelGpu::TemporalInput tin;
				tin.curSplit = &gf0.frame;
				tin.curLuma = gf0.luma.tex;
				tin.curLumaCodeUnit = kCodeUnit10;
				tin.prevFlow.blockField = &bf;
				tin.sourceHz = kSourceHz;
				tin.sourceBits = 10;
				tin.activeTier = GrainLevel::ActiveGrainTier::Full;
				tin.params = lp;
				GrainSplit::LevelGpu::TemporalResult r0, r1;
				Require(estFallback.estimator.Compute(dev.gpu, dev.dispatch, tin, r0) && r0.ok, "prime frame 0 failed");
				tin.curSplit = &gf1.frame;
				tin.curLuma = gf1.luma.tex;
				Require(estFallback.estimator.Compute(dev.gpu, dev.dispatch, tin, r1) && r1.ok && r1.usedTemporal,
					"prime frame 1 must run temporal before cut");

				// Cut frame with curD == nullptr AND curLuma != nullptr -> GLT_HAS_D == 1 path!
				GrainSplit::LevelGpu::TemporalInput cutIn = tin;
				cutIn.curSplit = &gfCut.frame;
				cutIn.curLuma = gfCut.luma.tex;
				cutIn.curD = nullptr;
				cutIn.reset = GrainLevel::Reset::Cut;
				cutIn.wantPixelOutputs = true;

				GrainSplit::LevelGpu::TemporalResult cutRes;
				Require(estFallback.estimator.Compute(dev.gpu, dev.dispatch, cutIn, cutRes) && cutRes.ok,
					"Cut fallback with curD==nullptr, curLuma!=nullptr failed: " + cutRes.error);
				Require(!cutRes.usedTemporal && !cutRes.usedOptionB && cutRes.temporalDispatches == 0 &&
					cutRes.mode == GrainLevel::Mode::SingleFrame && cutRes.reason == GrainLevel::Reason::Cut &&
					cutRes.ageFrames == 0,
					"Cut fallback must run 0 temporal dispatches, reset ageFrames=0, and report Reason::Cut");

				// Verify p10g bit-identical to standalone Unit-4, cleanD == s1+s2, grainD == D_t - cleanD, keff == 0.
				const std::vector<float> cutP10g = DownloadRGBA(dev.gpu, dev.dispatch, cutRes.p10g);
				const std::vector<float> refUnit4 = RunStandaloneUnit4P10g(dev.gpu, dev.dispatch, gfCut.frame, 1.0f);
				Require(std::memcmp(cutP10g.data(), refUnit4.data(), cutP10g.size() * sizeof(float)) == 0,
					"Cut fallback p10g must be bit-identical to Unit-4 single-frame law");

				const std::vector<float> cutClean = DownloadR32F(dev.gpu, dev.dispatch, cutRes.cleanD);
				const std::vector<float> cutGrain = DownloadR32F(dev.gpu, dev.dispatch, cutRes.grainD);
				const std::vector<float> cutKeff = DownloadR32F(dev.gpu, dev.dispatch, cutRes.keff);
				const std::vector<float> splitRgba = DownloadRGBA(dev.gpu, dev.dispatch, gfCut.frame.split);

				double maxCleanDiff = 0.0, maxGrainIdDiff = 0.0, maxKeff = 0.0;
				double cleanEnergy = 0.0, grainEnergy = 0.0;
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
						const double expClean = static_cast<double>(splitRgba[i * 4u + 0u]) + static_cast<double>(splitRgba[i * 4u + 1u]);
						const uint16_t raw16 = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(yCut.at(x, y) * 64.0))));
						const float yCodesF = (static_cast<float>(raw16) / 65535.0f) / static_cast<float>(kCodeUnit10);
						const double dT = static_cast<double>(yCodesF - splitRgba[i * 4u + 3u]);
						maxCleanDiff = (std::max)(maxCleanDiff, std::fabs(static_cast<double>(cutClean[i]) - expClean));
						maxGrainIdDiff = (std::max)(maxGrainIdDiff, std::fabs(static_cast<double>(cutGrain[i]) - (dT - static_cast<double>(cutClean[i]))));
						maxKeff = (std::max)(maxKeff, static_cast<double>(cutKeff[i]));
						cleanEnergy += static_cast<double>(cutClean[i]) * static_cast<double>(cutClean[i]);
						grainEnergy += static_cast<double>(cutGrain[i]) * static_cast<double>(cutGrain[i]);
					}
				}
				Require(maxCleanDiff <= 1e-5 && cleanEnergy > 1.0, "Cut cleanD must equal s1 + s2 and be non-trivial");
				Require(maxGrainIdDiff <= 1e-5 && grainEnergy > 1.0, "Cut grainD must equal D_t - cleanD (curD==nullptr, curLuma!=nullptr)");
				Require(maxKeff == 0.0, "Cut keff must be 0 everywhere");

				// FadeStart & Fading with BOTH curD == nullptr AND curLuma == nullptr -> GLT_HAS_D == 0 path!
				GrainSplit::LevelGpu::TemporalInput fadeIn = cutIn;
				fadeIn.curLuma = nullptr;
				fadeIn.curD = nullptr;
				fadeIn.reset = GrainLevel::Reset::FadeStart;
				GrainSplit::LevelGpu::TemporalResult fadeRes;
				Require(estFallback.estimator.Compute(dev.gpu, dev.dispatch, fadeIn, fadeRes) && fadeRes.ok,
					"FadeStart fallback with curD==nullptr, curLuma==nullptr failed: " + fadeRes.error);
				Require(!fadeRes.usedTemporal && fadeRes.temporalDispatches == 0 && fadeRes.reason == GrainLevel::Reason::FadeStart,
					"FadeStart fallback runs 0 temporal dispatches with Reason::FadeStart");
				const std::vector<float> fadeClean = DownloadR32F(dev.gpu, dev.dispatch, fadeRes.cleanD);
				const std::vector<float> fadeGrain = DownloadR32F(dev.gpu, dev.dispatch, fadeRes.grainD);
				double maxFadeGrain = 0.0, fadeCleanEnergy = 0.0;
				for (size_t i = 0; i < fadeClean.size(); ++i)
				{
					fadeCleanEnergy += static_cast<double>(fadeClean[i]) * static_cast<double>(fadeClean[i]);
					maxFadeGrain = (std::max)(maxFadeGrain, std::fabs(static_cast<double>(fadeGrain[i])));
				}
				Require(fadeCleanEnergy > 1.0 && maxFadeGrain == 0.0,
					"FadeStart with curD==nullptr && curLuma==nullptr populates cleanD and zeroes grainD (GLT_HAS_D==0)");

				fadeIn.reset = GrainLevel::Reset::None;
				fadeIn.fading = true;
				GrainSplit::LevelGpu::TemporalResult fadingRes;
				Require(estFallback.estimator.Compute(dev.gpu, dev.dispatch, fadeIn, fadingRes) && fadingRes.ok,
					"Fading fallback failed: " + fadingRes.error);
				Require(!fadingRes.usedTemporal && fadingRes.temporalDispatches == 0 && fadingRes.reason == GrainLevel::Reason::Fading,
					"Fading fallback runs 0 temporal dispatches with Reason::Fading");
			}

			// ---- Part B: Q6 12-bit nScale=16.0 (baseScale=4.0) Parity + 3*base_10 DC-Corruption Negative Control ----
			{
				constexpr int kFrames12 = 6;
				constexpr int kCur12 = 5;
				constexpr double kVx12 = 0.5;
				constexpr double kSigma12 = 8.0; // 8.0 codes in 12-bit == 2.0 codes in 10-bit-equiv

				GrainSplit::Params spNative12 = GrainSplit::DefaultParams();
				spNative12.sourceBits = 12;
				GrainSplit::Params spQ6Lane10 = GrainSplit::DefaultParams();
				spQ6Lane10.sourceBits = 10;

				GrainLevel::Params lp12;
				lp12.split = spNative12;

				std::vector<GrainSplit::Plane> y12;
				std::vector<GpuSplitFrame> gfNative;
				std::vector<GpuSplitFrame> gfQ6;
				y12.reserve(kFrames12);
				gfNative.reserve(kFrames12);
				gfQ6.reserve(kFrames12);

				for (int k = 0; k < kFrames12; ++k)
				{
					y12.push_back(MakeSyntheticPlane(kW, kH, 12, kVx12 * k, 0.0, kSigma12, 4000u + static_cast<uint32_t>(k)));
					gfNative.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
						y12.back(), 12, kCodeUnit12, kB, spNative12, static_cast<uint64_t>(k + 1)));
					// Q6 LaneSlot reuse: same MSB-aligned 12-bit R16 UNORM plane split with 10-bit codeUnit (64/65535).
					gfQ6.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
						y12.back(), 12, kCodeUnit10, kB, spQ6Lane10, static_cast<uint64_t>(k + 1)));
				}

				GrainLevel::BlockField lag1;
				lag1.Init(kW, kH, kB, -kVx12, 0.0, true);
				std::vector<GrainLevel::BlockField> nbFields(4);
				for (int j = 0; j < 4; ++j)
					nbFields[j].Init(kW, kH, kB, -kVx12 * (j + 1), 0.0, true);

				auto runSequence12 = [&](GrainSplit::LevelGpu::TemporalEstimator& te,
					const std::vector<GpuSplitFrame>& frames, float nScaleVal,
					GrainSplit::LevelGpu::TemporalResult& outRes) {
					std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs(4);
					for (int j = 0; j < 4; ++j)
					{
						const int idx = kCur12 - (j + 1);
						nbs[j].lumaTex = frames[idx].luma.tex;
						nbs[j].split = &frames[idx].frame;
						nbs[j].lumaComponent = 0;
						nbs[j].lumaCodeUnit = kCodeUnit12;
						nbs[j].nScale = nScaleVal;
						nbs[j].flow.blockField = &nbFields[j];
						nbs[j].epoch = 0;
						nbs[j].offset = -(j + 1);
					}
					for (int k = 0; k <= kCur12; ++k)
					{
						GrainSplit::LevelGpu::TemporalInput tin;
						tin.curSplit = &frames[k].frame;
						tin.curLuma = frames[k].luma.tex;
						tin.curLumaComponent = 0;
						tin.curLumaCodeUnit = kCodeUnit12;
						tin.prevFlow.blockField = &lag1;
						tin.sourceHz = kSourceHz;
						tin.sourceBits = 12;
						tin.nScale = nScaleVal;
						tin.activeTier = GrainLevel::ActiveGrainTier::Full;
						tin.queueAhead = 0;
						tin.params = lp12;
						if (k == kCur12)
						{
							tin.neighbours = nbs.data();
							tin.neighbourCount = nbs.size();
							tin.wantPixelOutputs = true;
							tin.readbackDiagnostics = true;
						}
						Require(te.Compute(dev.gpu, dev.dispatch, tin, outRes) && outRes.ok,
							"12-bit sequence Compute failed at frame " + std::to_string(k) + ": " + outRes.error);
					}
				};

				GrainSplit::LevelGpu::TemporalResult resNative, resQ6, resBug;
				runSequence12(estNative12.estimator, gfNative, 1.0f, resNative);
				runSequence12(estQ6.estimator, gfQ6, 16.0f, resQ6);    // Q6 exact: DepthScale(12)^2 = 16.0, baseScale = 4.0
				runSequence12(estBug.estimator, gfQ6, 1.0f, resBug);   // Negative control: missing baseScale -> 3 * base_10 DC bug!

				const std::vector<float> p10gNat = DownloadRGBA(dev.gpu, dev.dispatch, resNative.p10g);
				const std::vector<float> p10gQ6 = DownloadRGBA(dev.gpu, dev.dispatch, resQ6.p10g);
				const std::vector<float> cleanNat = DownloadR32F(dev.gpu, dev.dispatch, resNative.cleanD);
				const std::vector<float> grainNat = DownloadR32F(dev.gpu, dev.dispatch, resNative.grainD);
				const std::vector<float> cleanQ6 = DownloadR32F(dev.gpu, dev.dispatch, resQ6.cleanD);
				const std::vector<float> grainQ6 = DownloadR32F(dev.gpu, dev.dispatch, resQ6.grainD);
				const std::vector<float> cleanBug = DownloadR32F(dev.gpu, dev.dispatch, resBug.cleanD);
				const std::vector<float> grainBug = DownloadR32F(dev.gpu, dev.dispatch, resBug.grainD);

				// Verify Q6 D_t = cleanD + grainD matches native 12-bit D_t with zero DC corruption.
				double sumAbsDDiff = 0.0, meanDQ6 = 0.0, meanDBug = 0.0;
				double sumCleanDiffSq = 0.0, sumCleanNatSq = 0.0;
				const size_t nPx = cleanNat.size();
				for (size_t i = 0; i < nPx; ++i)
				{
					const double dNat = static_cast<double>(cleanNat[i]) + static_cast<double>(grainNat[i]);
					const double dQ6 = static_cast<double>(cleanQ6[i]) + static_cast<double>(grainQ6[i]);
					const double dBug = static_cast<double>(cleanBug[i]) + static_cast<double>(grainBug[i]);
					sumAbsDDiff += std::fabs(dQ6 - dNat);
					meanDQ6 += dQ6;
					meanDBug += dBug;
					sumCleanDiffSq += (static_cast<double>(cleanQ6[i]) - static_cast<double>(cleanNat[i])) *
						(static_cast<double>(cleanQ6[i]) - static_cast<double>(cleanNat[i]));
					sumCleanNatSq += static_cast<double>(cleanNat[i]) * static_cast<double>(cleanNat[i]);
				}
				const double meanAbsDDiff = sumAbsDDiff / static_cast<double>(nPx);
				meanDQ6 /= static_cast<double>(nPx);
				meanDBug /= static_cast<double>(nPx);
				const double cleanQ6RelRms = std::sqrt(sumCleanDiffSq / (std::max)(sumCleanNatSq, 1e-12));

				const size_t nBlks = p10gNat.size() / 4u;
				double maxRelNbQ6 = 0.0, maxAbsGQ6 = 0.0, maxAbsRhoQ6 = 0.0;
				for (size_t b = 0; b < nBlks; ++b)
				{
					const double nbN = p10gNat[b * 4u + 0u];
					const double nbQ = p10gQ6[b * 4u + 0u];
					maxRelNbQ6 = (std::max)(maxRelNbQ6, std::fabs(nbQ - nbN) / (std::max)(nbN, 1e-2));
					maxAbsGQ6 = (std::max)(maxAbsGQ6, std::fabs(static_cast<double>(p10gQ6[b * 4u + 1u]) - static_cast<double>(p10gNat[b * 4u + 1u])));
					maxAbsRhoQ6 = (std::max)(maxAbsRhoQ6, std::fabs(static_cast<double>(p10gQ6[b * 4u + 3u]) - static_cast<double>(p10gNat[b * 4u + 3u])));
				}

				char diag[320];
				std::snprintf(diag, sizeof(diag),
					"T-A4 Q6-12BIT meanAbsDDiff=%.4e meanDQ6=%.3f meanDBug=%.1f cleanQ6RelRms=%.4e maxRelNb=%.4e maxAbsG=%.4e maxAbsRho=%.4e",
					meanAbsDDiff, meanDQ6, meanDBug, cleanQ6RelRms, maxRelNbQ6, maxAbsGQ6, maxAbsRhoQ6);
				LogMsg(diag);

				Require(meanAbsDDiff <= 1e-2, "Q6 12-bit D_t extraction must match native 12-bit without DC offset");
				Require(std::fabs(meanDQ6) < 10.0, "Q6 12-bit extracted D_t must stay zero-mean (no DC corruption)");
				Require(cleanQ6RelRms <= 1e-2, "Q6 12-bit Option B cleanD must match native 12-bit closely");
				Require(maxRelNbQ6 <= 1e-2 && maxAbsGQ6 <= 1e-2 && maxAbsRhoQ6 <= 1e-2,
					"Q6 12-bit p10g (N_b, g, rho1) must match native 12-bit");

				// Negative control: without nScale=16.0 (baseScale=4.0), D = Y_12 - base_10 = D_12 + 3 * base_10 (~1000+ codes DC corruption!).
				Require(meanDBug > 800.0,
					"negative control: missing Q6 nScale=16.0 must expose massive 3 * base_10 (>800 code) DC corruption");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpDeviceChangeProtectionAndReleaseHygiene)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpDeviceChangeProtectionAndReleaseHygiene)
		{
			ScopedLibplaceboD3d11 dev1;
			ScopedLibplaceboD3d11 dev2;
			Require(dev1.Create(), "WARP device 1 creation failed");
			Require(dev2.Create(), "WARP device 2 creation failed");
			Require(dev1.gpu != dev2.gpu, "two independent WARP devices must have distinct pl_gpu handles");

			ScopedSplitter split1(dev1.gpu);
			ScopedSplitter split2(dev2.gpu);

			// Custom RAII cleanup guard that releases whichever device owns `est` if an assertion throws.
			struct MultiDeviceEstGuard
			{
				pl_gpu activeGpu = nullptr;
				GrainSplit::LevelGpu::TemporalEstimator est;
				~MultiDeviceEstGuard()
				{
					if (activeGpu != nullptr)
						est.Release(activeGpu);
				}
			} guard;

			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr int kB = 16;
			GrainLevel::Params lp;
			lp.split = GrainSplit::DefaultParams();
			lp.split.sourceBits = 10;

			const GrainSplit::Plane y = MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, 2.0, 5001u);
			const GpuSplitFrame gf1 = ComputeGpuSplitFrame(dev1.gpu, dev1.dispatch, split1.splitter, y, 10, kCodeUnit10, kB, lp.split, 1u);
			const GpuSplitFrame gf2 = ComputeGpuSplitFrame(dev2.gpu, dev2.dispatch, split2.splitter, y, 10, kCodeUnit10, kB, lp.split, 1u);

			GrainLevel::BlockField bf;
			bf.Init(kW, kH, kB, 0.0, 0.0, true);

			auto makeIn = [&](const GpuSplitFrame& gf) {
				GrainSplit::LevelGpu::TemporalInput tin;
				tin.curSplit = &gf.frame;
				tin.curLuma = gf.luma.tex;
				tin.curLumaCodeUnit = kCodeUnit10;
				tin.prevFlow.blockField = &bf;
				tin.sourceHz = 24.0;
				tin.sourceBits = 10;
				tin.activeTier = GrainLevel::ActiveGrainTier::Full;
				tin.wantPixelOutputs = true;
				tin.params = lp;
				return tin;
			};

			// 1. Allocate textures on device 1 and verify AllocatedTexBytes() > 0.
			Require(guard.est.AllocatedTexBytes() == 0, "fresh TemporalEstimator starts at 0 allocated bytes");
			GrainSplit::LevelGpu::TemporalResult res1;
			guard.activeGpu = dev1.gpu;
			Require(guard.est.Compute(dev1.gpu, dev1.dispatch, makeIn(gf1), res1) && res1.ok,
				"Compute on device 1 failed: " + res1.error);
			const uint64_t bytesOnDev1 = guard.est.AllocatedTexBytes();
			Require(bytesOnDev1 > 0, "TemporalEstimator must account non-zero AllocatedTexBytes() after Compute");

			// 2. Calling Compute() on device 2 WITHOUT Release(dev1) MUST fail visibly and never corrupt device 1!
			GrainSplit::LevelGpu::TemporalResult mismatchRes;
			const bool mismatchOk = guard.est.Compute(dev2.gpu, dev2.dispatch, makeIn(gf2), mismatchRes);
			Require(!mismatchOk && !mismatchRes.ok, "Compute on second pl_gpu without Release() must fail");
			Require(!mismatchRes.error.empty() && !guard.est.LastError().empty(),
				"device-change refusal must populate explicit error text");
			Require(guard.est.AllocatedTexBytes() == bytesOnDev1,
				"device-change refusal must preserve device 1 allocations untouched");

			// 3. Calling Release(dev2) on mismatched device must safely no-op and leave device 1 valid.
			guard.est.Release(dev2.gpu);
			Require(guard.est.AllocatedTexBytes() == bytesOnDev1,
				"Release() with mismatched pl_gpu must not destroy device 1 handles");
			GrainSplit::LevelGpu::TemporalResult res1Again;
			Require(guard.est.Compute(dev1.gpu, dev1.dispatch, makeIn(gf1), res1Again) && res1Again.ok && res1Again.usedTemporal,
				"device 1 handles remain completely healthy after refused device-2 Compute/Release");

			// 4. Release(dev1) zeroes AllocatedTexBytes() cleanly.
			guard.est.Release(dev1.gpu);
			guard.activeGpu = nullptr;
			Require(guard.est.AllocatedTexBytes() == 0, "Release(dev1) must zero AllocatedTexBytes()");

			// 5. After Release(dev1), Compute() on device 2 succeeds cleanly and Release(dev2) returns to 0 bytes.
			GrainSplit::LevelGpu::TemporalResult res2;
			guard.activeGpu = dev2.gpu;
			Require(guard.est.Compute(dev2.gpu, dev2.dispatch, makeIn(gf2), res2) && res2.ok,
				"Compute on device 2 after Release(dev1) failed: " + res2.error);
			Require(guard.est.AllocatedTexBytes() > 0, "device 2 allocated textures cleanly");
			guard.est.Release(dev2.gpu);
			guard.activeGpu = nullptr;
			Require(guard.est.AllocatedTexBytes() == 0, "Release(dev2) must zero AllocatedTexBytes()");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpFaintTexturePreservationBeatsUnit4NegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpFaintTexturePreservationBeatsUnit4NegativeControl)
		{
			ScopedLibplaceboD3d11 dev;
			Require(dev.Create(), "WARP D3D11 device creation failed");
			ScopedSplitter splitter(dev.gpu);
			ScopedTemporalEstimator est84(dev.gpu);
			ScopedTemporalEstimator estOff(dev.gpu);

			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kB = 16;
			constexpr int kCurIdx = 8;        // 8 back (0..7) + 4 ahead (9..12)
			constexpr int kTotalFrames = 13;
			constexpr double kVx = 0.55;
			constexpr double kVy = 0.30;
			constexpr double kSigma = 3.0;
			constexpr double kSourceHz = 24.0;

			GrainLevel::Params lp;
			lp.split = GrainSplit::DefaultParams();
			lp.split.sourceBits = 10;

			// Independent noise-free ground truth for frame kCurIdx (never derived from GPU output).
			const GrainSplit::Plane yCleanCur = MakeFaintTexturePlane(kW, kH, kVx * kCurIdx, kVy * kCurIdx, 0.0, 1u);
			const GrainSplit::Plane dTrue = GrainLevel::BandD(GrainSplit::Compute(yCleanCur, 1.0, kB, lp.split));

			std::vector<GrainSplit::Plane> yFrames;
			std::vector<GpuSplitFrame> gpuFrames;
			yFrames.reserve(kTotalFrames);
			gpuFrames.reserve(kTotalFrames);
			for (int k = 0; k < kTotalFrames; ++k)
			{
				yFrames.push_back(MakeFaintTexturePlane(kW, kH, kVx * k, kVy * k, kSigma, 6000u + static_cast<uint32_t>(k)));
				gpuFrames.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
					yFrames.back(), 10, kCodeUnit10, kB, lp.split, static_cast<uint64_t>(k + 1)));
			}

			GrainLevel::BlockField lag1Field;
			lag1Field.Init(kW, kH, kB, -kVx, -kVy, true);

			std::vector<GrainLevel::BlockField> nbFields;
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> gpuNeighbours;
			nbFields.reserve(kTotalFrames - 1);
			gpuNeighbours.reserve(kTotalFrames - 1);
			for (int k = 0; k < kTotalFrames; ++k)
			{
				if (k == kCurIdx) continue;
				const int offset = k - kCurIdx;
				GrainLevel::BlockField bf;
				bf.Init(kW, kH, kB, kVx * offset, kVy * offset, true);
				nbFields.push_back(std::move(bf));
			}
			size_t fIdx = 0;
			for (int k = 0; k < kTotalFrames; ++k)
			{
				if (k == kCurIdx) continue;
				GrainSplit::LevelGpu::TemporalNeighbourInput gn;
				gn.lumaTex = gpuFrames[k].luma.tex;
				gn.split = &gpuFrames[k].frame;
				gn.lumaComponent = 0;
				gn.lumaCodeUnit = kCodeUnit10;
				gn.nScale = 1.0f;
				gn.flow.blockField = &nbFields[fIdx++];
				gn.epoch = 0;
				gn.offset = k - kCurIdx;
				gpuNeighbours.push_back(gn);
			}

			// Run Full 8+4 across frames 0..kCurIdx.
			GrainSplit::LevelGpu::TemporalResult res84;
			for (int k = 0; k <= kCurIdx; ++k)
			{
				GrainSplit::LevelGpu::TemporalInput tin;
				tin.curSplit = &gpuFrames[k].frame;
				tin.curLuma = gpuFrames[k].luma.tex;
				tin.curLumaCodeUnit = kCodeUnit10;
				tin.prevFlow.blockField = &lag1Field;
				tin.sourceHz = kSourceHz;
				tin.sourceBits = 10;
				tin.activeTier = GrainLevel::ActiveGrainTier::Full;
				tin.queueAhead = 4;
				tin.params = lp;
				if (k == kCurIdx)
				{
					tin.neighbours = gpuNeighbours.data();
					tin.neighbourCount = gpuNeighbours.size();
					tin.wantPixelOutputs = true;
					tin.readbackDiagnostics = true;
				}
				Require(est84.estimator.Compute(dev.gpu, dev.dispatch, tin, res84) && res84.ok,
					"OD:605 8+4 Compute failed at frame " + std::to_string(k) + ": " + res84.error);
			}
			Require(res84.usedTemporal && res84.usedOptionB && res84.usedNeighbours == 12,
				"OD:605 Full 8+4 used all 12 genuine neighbours");

			// Same-input negative control: ActiveGrainTier::Off (Unit-4 single-frame law).
			GrainSplit::LevelGpu::TemporalInput offIn;
			offIn.curSplit = &gpuFrames[kCurIdx].frame;
			offIn.curLuma = gpuFrames[kCurIdx].luma.tex;
			offIn.curLumaCodeUnit = kCodeUnit10;
			offIn.sourceHz = kSourceHz;
			offIn.sourceBits = 10;
			offIn.activeTier = GrainLevel::ActiveGrainTier::Off;
			offIn.wantPixelOutputs = true;
			offIn.params = lp;
			GrainSplit::LevelGpu::TemporalResult resOff;
			Require(estOff.estimator.Compute(dev.gpu, dev.dispatch, offIn, resOff) && resOff.ok,
				"OD:605 Off single-frame Compute failed: " + resOff.error);

			const std::vector<float> clean84 = DownloadR32F(dev.gpu, dev.dispatch, res84.cleanD);
			const std::vector<float> grain84 = DownloadR32F(dev.gpu, dev.dispatch, res84.grainD);
			const std::vector<float> cleanOff = DownloadR32F(dev.gpu, dev.dispatch, resOff.cleanD);
			const std::vector<float> grainOff = DownloadR32F(dev.gpu, dev.dispatch, resOff.grainD);

			// Measure faint-texture projection onto noise-free ground truth dTrue in the interior faint-texture zone.
			double sTT = 0.0, sClean84T = 0.0, sGrain84T = 0.0, sCleanOffT = 0.0, sGrainOffT = 0.0;
			for (int y = 16; y < kH - 16; ++y)
			{
				for (int x = kW / 3 + 12; x < kW - 16; ++x)
				{
					const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
					const double t = dTrue.at(x, y);
					sTT += t * t;
					sClean84T += static_cast<double>(clean84[i]) * t;
					sGrain84T += static_cast<double>(grain84[i]) * t;
					sCleanOffT += static_cast<double>(cleanOff[i]) * t;
					sGrainOffT += static_cast<double>(grainOff[i]) * t;
				}
			}
			Require(sTT > 100.0, "noise-free faint texture ground truth must carry non-trivial band energy");
			const double lostOff = sGrainOffT / sTT;
			const double keptOff = sCleanOffT / sTT;
			const double lost84 = sGrain84T / sTT;
			const double kept84 = sClean84T / sTT;

			char diag[320];
			std::snprintf(diag, sizeof(diag),
				"T-A4 OD:605 FAINT-TEX Unit4(kept=%.3f, lost=%.3f) vs Live8+4(kept=%.3f, lost=%.3f)",
				keptOff, lostOff, kept84, lost84);
			LogMsg(diag);

			Require(lostOff > 0.50,
				"OD:605 negative control: Unit-4 single-frame MUST lose >50% of faint texture energy into grainD");
			Require(kept84 > 0.75 && lost84 < 0.25,
				"OD:605 live 8+4 MUST preserve >75% of faint texture energy in cleanD (<25% lost to grainD)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpLiveHostModulePathP10gOnlyAndOffVramRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpLiveHostModulePathP10gOnlyAndOffVramRelease)
		{
			ScopedLibplaceboD3d11 dev;
			Require(dev.Create(), "WARP D3D11 device creation failed");
			ScopedSplitter splitter(dev.gpu);
			ScopedTemporalEstimator directP10gEst(dev.gpu);
			ScopedTemporalEstimator directPixEst(dev.gpu);
			LiveHostGrainLevelRig rig(dev.gpu);

			constexpr int kW = 128;
			constexpr int kH = 96;
			constexpr int kB = 16;
			constexpr double kSourceHz = 24.0;
			rig.Observe(kW, kH);

			GrainLevel::Params lp;
			lp.split = GrainSplit::DefaultParams();
			lp.split.sourceBits = 10;

			// Build synthetic frames for Scene A (seqs 1..3), post-gap Scene B (seqs 10..11), Off (seq 12), resume (seqs 13..14).
			std::vector<GpuSplitFrame> sceneA;
			for (int k = 0; k < 4; ++k)
			{
				const GrainSplit::Plane y = MakeSyntheticPlane(kW, kH, 10, 0.5 * k, 0.0, 2.5, 7000u + static_cast<uint32_t>(k));
				sceneA.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter, y, 10, kCodeUnit10, kB, lp.split, static_cast<uint64_t>(k + 1)));
			}
			const GrainSplit::Plane ySceneB0 = MakeSyntheticPlane(kW, kH, 10, 12.0, 8.0, 2.5, 7100u);
			const GrainSplit::Plane ySceneB1 = MakeSyntheticPlane(kW, kH, 10, 12.5, 8.0, 2.5, 7101u);
			const ScopedPlTex texSceneB0 = UploadLumaR16(dev.gpu, ySceneB0, 10);
			const ScopedPlTex texSceneB1 = UploadLumaR16(dev.gpu, ySceneB1, 10);
			const ScopedPlTex texOff = UploadLumaR16(dev.gpu, MakeSyntheticPlane(kW, kH, 10, 0.0, 0.0, 2.5, 7200u), 10);
			const ScopedPlTex texResume0 = UploadLumaR16(dev.gpu, MakeSyntheticPlane(kW, kH, 10, 3.0, 3.0, 2.5, 7300u), 10);
			const ScopedPlTex texResume1 = UploadLumaR16(dev.gpu, MakeSyntheticPlane(kW, kH, 10, 3.5, 3.0, 2.5, 7301u), 10);

			GrainLevel::BlockField lag1;
			lag1.Init(kW, kH, kB, -0.5, 0.0, true);
			std::vector<GrainLevel::BlockField> nbFields(3);
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs(3);
			for (int j = 0; j < 3; ++j)
			{
				nbFields[j].Init(kW, kH, kB, -0.5 * (j + 1), 0.0, true);
				nbs[j].lumaTex = sceneA[2 - j].luma.tex;
				nbs[j].split = &sceneA[2 - j].frame;
				nbs[j].lumaComponent = 0;
				nbs[j].lumaCodeUnit = kCodeUnit10;
				nbs[j].nScale = 1.0f;
				nbs[j].flow.blockField = &nbFields[j];
				nbs[j].epoch = 0;
				nbs[j].offset = -(j + 1);
			}

			// Part A (HIGH-1 direct proof): P10g-only (wantPixelOutputs=false) runs L1/L2 ONLY (0 Option B dispatches,
			// strictly fewer dispatches & strictly lower AllocatedTexBytes than wantPixelOutputs=true on the exact same input).
			{
				auto runPair = [&](GrainSplit::LevelGpu::TemporalEstimator& te, bool wantPix, GrainSplit::LevelGpu::TemporalResult& outRes) {
					GrainSplit::LevelGpu::TemporalInput tin;
					tin.curSplit = &sceneA[2].frame;
					tin.curLuma = sceneA[2].luma.tex;
					tin.curLumaCodeUnit = kCodeUnit10;
					tin.prevFlow.blockField = &lag1;
					tin.sourceHz = kSourceHz;
					tin.sourceBits = 10;
					tin.activeTier = GrainLevel::ActiveGrainTier::Full;
					tin.queueAhead = 0;
					tin.wantPixelOutputs = wantPix;
					tin.params = lp;
					GrainSplit::LevelGpu::TemporalResult r0;
					Require(te.Compute(dev.gpu, dev.dispatch, tin, r0) && r0.ok, "HIGH-1 frame 0 failed");
					tin.curSplit = &sceneA[3].frame;
					tin.curLuma = sceneA[3].luma.tex;
					tin.neighbours = nbs.data();
					tin.neighbourCount = nbs.size();
					Require(te.Compute(dev.gpu, dev.dispatch, tin, outRes) && outRes.ok, "HIGH-1 frame 1 failed");
				};
				GrainSplit::LevelGpu::TemporalResult resP10gOnly, resPix;
				runPair(directP10gEst.estimator, false, resP10gOnly);
				runPair(directPixEst.estimator, true, resPix);
				const uint64_t bytesP10gOnly = directP10gEst.estimator.AllocatedTexBytes();
				const uint64_t bytesPix = directPixEst.estimator.AllocatedTexBytes();

				char diag[256];
				std::snprintf(diag, sizeof(diag),
					"T-A4 HIGH-1 P10gOnly(disp=%d, optB=%d, bytes=%llu) vs PixelOut(disp=%d, optB=%d, bytes=%llu)",
					resP10gOnly.temporalDispatches, resP10gOnly.usedOptionB ? 1 : 0, static_cast<unsigned long long>(bytesP10gOnly),
					resPix.temporalDispatches, resPix.usedOptionB ? 1 : 0, static_cast<unsigned long long>(bytesPix));
				LogMsg(diag);

				Require(resP10gOnly.usedTemporal && !resP10gOnly.usedOptionB,
					"P10g-only path (wantPixelOutputs=false) must run L1/L2 only with zero Option B");
				Require(resPix.usedTemporal && resPix.usedOptionB,
					"negative control: wantPixelOutputs=true runs full Option B");
				Require(resP10gOnly.temporalDispatches < resPix.temporalDispatches,
					"P10g-only path must execute strictly fewer temporal dispatches than Option B");
				Require(bytesP10gOnly > 0 && bytesP10gOnly < bytesPix,
					"P10g-only path must allocate strictly less GPU VRAM than pixel-output Option B mode");
			}

			// Part B (HIGH-1 & HIGH-2 live GrainLevelModule + MakeOwnerFill host path):
			GrainSplit::LevelGpu::TemporalRuntimeConfig cfg;
			cfg.mode = GrainLevel::GrainSeparationMode::Auto;
			cfg.params = lp;
			cfg.queueAhead = 0;
			rig.module.SetTemporalConfig(cfg);

			auto acquireP10g = [&](uint64_t seq, pl_tex lumaTex, bool offerTemporal, bool wantPix,
				const std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput>* nbList) -> std::vector<float> {
				rig.OfferLuma(seq, lumaTex);
				if (offerTemporal)
				{
					GrainSplit::LevelGpu::TemporalFrameOffer offer;
					offer.nowMs = static_cast<double>(seq) * (1000.0 / kSourceHz);
					offer.sourceHz = kSourceHz;
					offer.sourcePeriodMs = 1000.0 / kSourceHz;
					offer.queueAhead = 0;
					offer.prevFlow.blockField = &lag1;
					offer.wantPixelOutputs = wantPix;
					if (nbList != nullptr)
						offer.neighbours = *nbList;
					rig.module.OfferTemporalFrame(&rig, seq, offer);
				}
				const VpSkeleton::AcquireResult res = rig.memo.Acquire(VpSkeleton::kP10gGrainLevel, seq, VpSkeleton::AcquireForm::Gpu);
				Require(res.Ok() && res.gpu.resource != nullptr,
					"Acquire(kP10gGrainLevel) failed at seq " + std::to_string(seq) + ": " + VpSkeleton::Token(res.cause));
				const std::vector<float> p10g = DownloadRGBA(dev.gpu, dev.dispatch, static_cast<pl_tex>(res.gpu.resource));
				rig.EndFrame(seq);
				return p10g;
			};

			auto allBlocksSingleFrame = [](const std::vector<float>& p10g) -> bool {
				for (size_t i = 0; i < p10g.size(); i += 4u)
					if (p10g[i + 1u] != 0.0f || p10g[i + 3u] != -1.0f)
						return false;
				return !p10g.empty();
			};
			auto anyBlockTemporal = [](const std::vector<float>& p10g) -> bool {
				for (size_t i = 0; i < p10g.size(); i += 4u)
					if (p10g[i + 3u] >= 0.0f)
						return true;
				return false;
			};

			// Seq 1 (prime) & Seq 2 (temporal P10g-only, wantPixelOutputs=false):
			const std::vector<float> p1 = acquireP10g(1u, sceneA[0].luma.tex, true, false, nullptr);
			Require(allBlocksSingleFrame(p1), "seq 1 (NoPrevious) runs single-frame");
			const std::vector<float> p2 = acquireP10g(2u, sceneA[1].luma.tex, true, false, &nbs);
			Require(anyBlockTemporal(p2), "seq 2 runs live temporal L1/L2 through GrainLevelModule");
			Require(rig.module.Stats().temporalActive.load() && rig.module.Stats().temporalFills.load() >= 1,
				"GrainLevelModule records active temporal fill");
			Require(rig.module.LastTemporalError(&rig).empty(), "no temporal error on healthy live host path");

			const std::shared_ptr<GrainSplit::LevelGpu::TemporalRuntime> rt = rig.module.TemporalForHost(&rig);
			Require(rt != nullptr, "TemporalForHost returned live runtime");
			uint64_t hostBytesP10gOnly = 0;
			{
				std::lock_guard<std::mutex> g(rt->mutex);
				Require(rt->lastCleanD == nullptr && rt->lastGrainD == nullptr && rt->lastKeff == nullptr,
					"P10g-only live host fill leaves pixel outputs null");
				hostBytesP10gOnly = rt->estimator.AllocatedTexBytes();
			}
			Require(hostBytesP10gOnly > 0, "live host temporal fill allocated working textures");

			// Seq 3 (wantPixelOutputs=true): allocates Option B pixel outputs -> VRAM grows cleanly.
			const std::vector<float> p3 = acquireP10g(3u, sceneA[2].luma.tex, true, true, &nbs);
			Require(anyBlockTemporal(p3), "seq 3 runs temporal with pixel outputs");
			uint64_t hostBytesWithPixels = 0;
			{
				std::lock_guard<std::mutex> g(rt->mutex);
				Require(rt->lastCleanD != nullptr && rt->lastGrainD != nullptr && rt->lastKeff != nullptr,
					"wantPixelOutputs=true populates cleanD, grainD, keff on live host runtime");
				hostBytesWithPixels = rt->estimator.AllocatedTexBytes();
			}
			Require(hostBytesWithPixels > hostBytesP10gOnly,
				"live host pixel-output mode allocates more VRAM than P10g-only mode");

			// Seq 10 (non-adjacent sequence gap 3 -> 10): MUST Forget() stale m_prevD so seq 10 is clean single-frame!
			const std::vector<float> p10 = acquireP10g(10u, texSceneB0.tex, true, false, nullptr);
			Require(allBlocksSingleFrame(p10) && !rig.module.Stats().temporalActive.load(),
				"HIGH-2: non-adjacent seq gap (3 -> 10) must call Forget() and avoid warping stale m_prevD");

			// Seq 11 (adjacent to seq 10): resumes temporal cleanly on Scene B!
			const std::vector<float> p11 = acquireP10g(11u, texSceneB1.tex, true, false, nullptr);
			Require(anyBlockTemporal(p11) && rig.module.Stats().temporalActive.load(),
				"adjacent seq 11 after gap resumes temporal cleanly");

			// Auto -> Off transition: frees working VRAM (ReleaseWorkingOpaque) immediately on next Off fill!
			cfg.mode = GrainLevel::GrainSeparationMode::Off;
			rig.module.SetTemporalConfig(cfg);
			const std::vector<float> p12 = acquireP10g(12u, texOff.tex, false, false, nullptr);
			Require(allBlocksSingleFrame(p12) && !rig.module.Stats().temporalActive.load(),
				"Auto -> Off runs single-frame Unit-4 law");
			{
				std::lock_guard<std::mutex> g(rt->mutex);
				Require(rt->estimator.AllocatedTexBytes() == 0,
					"HIGH-2: Auto -> Off transition must release working VRAM to 0 bytes");
				Require(rt->lastCleanD == nullptr && rt->lastGrainD == nullptr && rt->lastKeff == nullptr,
					"Auto -> Off clears pixel output handles");
			}

			// Resume Off -> Auto at seq 13: fresh history (no stale m_prevD contamination!), then temporal on seq 14!
			cfg.mode = GrainLevel::GrainSeparationMode::Auto;
			rig.module.SetTemporalConfig(cfg);
			const std::vector<float> p13 = acquireP10g(13u, texResume0.tex, true, false, nullptr);
			Require(allBlocksSingleFrame(p13) && !rig.module.Stats().temporalActive.load(),
				"HIGH-2: resuming Auto after Off starts with clean forgotten history (single-frame on first resumed frame)");
			const std::vector<float> p14 = acquireP10g(14u, texResume1.tex, true, false, nullptr);
			Require(anyBlockTemporal(p14) && rig.module.Stats().temporalActive.load(),
				"second frame after Off -> Auto resumes temporal cleanly");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuWarpCompactStorageComposedFlowAndActiveRectBarMasking)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuWarpCompactStorageComposedFlowAndActiveRectBarMasking)
		{
			ScopedLibplaceboD3d11 dev;
			Require(dev.Create(), "WARP D3D11 device creation failed");
			ScopedSplitter splitter(dev.gpu);
			ScopedTemporalEstimator estFull(dev.gpu);
			ScopedTemporalEstimator estCompact(dev.gpu);
			ScopedTemporalEstimator estCropped(dev.gpu);
			ScopedTemporalEstimator estUncropped(dev.gpu);

			// ---- Part A: Storage::Compact + VpComposed::Plane bilinear flow parity vs Storage::Full + BlockField ----
			{
				constexpr int kW = 128;
				constexpr int kH = 96;
				constexpr int kB = 16;
				constexpr int kFrames = 5;
				constexpr int kCur = 4;
				constexpr double kVx = 0.6;
				constexpr double kVy = 0.4;
				constexpr double kSourceHz = 24.0;

				GrainLevel::Params lp;
				lp.split = GrainSplit::DefaultParams();
				lp.split.sourceBits = 10;

				std::vector<GrainSplit::Plane> yFrames;
				std::vector<GpuSplitFrame> fullFrames, compactFrames;
				yFrames.reserve(kFrames);
				fullFrames.reserve(kFrames);
				compactFrames.reserve(kFrames);
				for (int k = 0; k < kFrames; ++k)
				{
					yFrames.push_back(MakeSyntheticPlane(kW, kH, 10, kVx * k, kVy * k, 2.5, 8000u + static_cast<uint32_t>(k)));
					fullFrames.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
						yFrames.back(), 10, kCodeUnit10, kB, lp.split, static_cast<uint64_t>(k + 1), GrainSplit::Storage::Full));
					compactFrames.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
						yFrames.back(), 10, kCodeUnit10, kB, lp.split, static_cast<uint64_t>(k + 1), GrainSplit::Storage::Compact));
					Require(compactFrames.back().frame.storage == GrainSplit::Storage::Compact &&
						compactFrames.back().frame.splitB != nullptr,
						"Compact split must use Storage::Compact with non-null splitB");
				}

				GrainLevel::BlockField lag1Bf;
				lag1Bf.Init(kW, kH, kB, -kVx, -kVy, true);
				const VpComposed::Plane lag1Cp = MakeUniformComposedPlane(kW, kH, -kVx, -kVy);

				std::vector<GrainLevel::BlockField> nbBfs(4);
				std::vector<VpComposed::Plane> nbCps(4);
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> fullNbs(4), compactNbs(4);
				for (int j = 0; j < 4; ++j)
				{
					const int idx = kCur - (j + 1);
					const int offset = -(j + 1);
					nbBfs[j].Init(kW, kH, kB, kVx * offset, kVy * offset, true);
					nbCps[j] = MakeUniformComposedPlane(kW, kH, kVx * offset, kVy * offset);

					fullNbs[j].lumaTex = fullFrames[idx].luma.tex;
					fullNbs[j].split = &fullFrames[idx].frame;
					fullNbs[j].lumaCodeUnit = kCodeUnit10;
					fullNbs[j].flow.blockField = &nbBfs[j];
					fullNbs[j].offset = offset;

					compactNbs[j].lumaTex = compactFrames[idx].luma.tex;
					compactNbs[j].split = &compactFrames[idx].frame;
					compactNbs[j].lumaCodeUnit = kCodeUnit10;
					compactNbs[j].flow.composedPlane = &nbCps[j];
					compactNbs[j].offset = offset;
				}

				GrainSplit::LevelGpu::TemporalResult resFull, resCompact;
				for (int k = 0; k <= kCur; ++k)
				{
					GrainSplit::LevelGpu::TemporalInput inF;
					inF.curSplit = &fullFrames[k].frame;
					inF.curLuma = fullFrames[k].luma.tex;
					inF.curLumaCodeUnit = kCodeUnit10;
					inF.prevFlow.blockField = &lag1Bf;
					inF.sourceHz = kSourceHz;
					inF.sourceBits = 10;
					inF.activeTier = GrainLevel::ActiveGrainTier::Full;
					inF.queueAhead = 0;
					inF.params = lp;
					if (k == kCur)
					{
						inF.neighbours = fullNbs.data();
						inF.neighbourCount = fullNbs.size();
						inF.wantPixelOutputs = true;
						inF.readbackDiagnostics = true;
					}
					Require(estFull.estimator.Compute(dev.gpu, dev.dispatch, inF, resFull) && resFull.ok,
						"Full+BlockField Compute failed: " + resFull.error);

					GrainSplit::LevelGpu::TemporalInput inC = inF;
					inC.curSplit = &compactFrames[k].frame;
					inC.curLuma = compactFrames[k].luma.tex;
					inC.prevFlow.blockField = nullptr;
					inC.prevFlow.composedPlane = &lag1Cp;
					if (k == kCur)
					{
						inC.neighbours = compactNbs.data();
						inC.neighbourCount = compactNbs.size();
					}
					Require(estCompact.estimator.Compute(dev.gpu, dev.dispatch, inC, resCompact) && resCompact.ok,
						"Compact+ComposedPlane Compute failed: " + resCompact.error);
				}

				Require(resCompact.usedTemporal && resCompact.usedOptionB && resCompact.usedNeighbours == 4,
					"Storage::Compact + VpComposed::Plane ran Option B with all 4 neighbours");

				const std::vector<float> p10gF = DownloadRGBA(dev.gpu, dev.dispatch, resFull.p10g);
				const std::vector<float> p10gC = DownloadRGBA(dev.gpu, dev.dispatch, resCompact.p10g);
				const std::vector<float> cleanF = DownloadR32F(dev.gpu, dev.dispatch, resFull.cleanD);
				const std::vector<float> cleanC = DownloadR32F(dev.gpu, dev.dispatch, resCompact.cleanD);
				const std::vector<float> grainC = DownloadR32F(dev.gpu, dev.dispatch, resCompact.grainD);
				const std::vector<float> splitBC = DownloadRGBA(dev.gpu, dev.dispatch, compactFrames[kCur].frame.splitB);

				// Verify cleanD + grainD == D_t identity within IEEE-754 FP32 rounding bound on Storage::Compact!
				// yCodesF and baseCompact are in [0, 1023] 10-bit code units where 1 FP32 ULP at 512..1023 is
				// 2^-15..2^-14 (3.05e-5..6.10e-5); comparing GPU FMA against scalar CPU subtraction yields <= 2 ULP.
				constexpr double kCompactIdBound = 1024.0 * static_cast<double>(std::numeric_limits<float>::epsilon()); // 2^-13 (~1.22e-4 codes)
				double maxCompactIdErr = 0.0;
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
						const uint16_t raw16 = static_cast<uint16_t>((std::min)(65535L, (std::max)(0L, std::lround(yFrames[kCur].at(x, y) * 64.0))));
						const float yCodesF = (static_cast<float>(raw16) / 65535.0f) / static_cast<float>(kCodeUnit10);
						const float baseCompact = splitBC[i * 4u + 1u] / static_cast<float>(kCodeUnit10);
						const float dCompactF = yCodesF - baseCompact;
						maxCompactIdErr = (std::max)(maxCompactIdErr,
							std::fabs((static_cast<double>(cleanC[i]) + static_cast<double>(grainC[i])) - static_cast<double>(dCompactF)));
					}
				}
				Require(maxCompactIdErr <= kCompactIdBound, "Storage::Compact cleanD + grainD must equal D_t within FP32 ULP bound");

				double sumRelN = 0.0, sumAbsG = 0.0, sumDiffSq = 0.0, sumRefSq = 0.0;
				const size_t nBlks = p10gF.size() / 4u;
				for (size_t b = 0; b < nBlks; ++b)
				{
					sumRelN += std::fabs(static_cast<double>(p10gC[b * 4u]) - static_cast<double>(p10gF[b * 4u])) /
						(std::max)(static_cast<double>(p10gF[b * 4u]), 1e-2);
					sumAbsG += std::fabs(static_cast<double>(p10gC[b * 4u + 1u]) - static_cast<double>(p10gF[b * 4u + 1u]));
				}
				for (int y = 16; y < kH - 16; ++y)
				{
					for (int x = 16; x < kW - 16; ++x)
					{
						const size_t i = static_cast<size_t>(y) * kW + static_cast<size_t>(x);
						const double d = static_cast<double>(cleanC[i]) - static_cast<double>(cleanF[i]);
						sumDiffSq += d * d;
						sumRefSq += static_cast<double>(cleanF[i]) * static_cast<double>(cleanF[i]);
					}
				}
				const double meanRelN = sumRelN / static_cast<double>(nBlks);
				const double meanAbsG = sumAbsG / static_cast<double>(nBlks);
				const double cleanRelRms = std::sqrt(sumDiffSq / (std::max)(sumRefSq, 1e-12));

				char diag[256];
				std::snprintf(diag, sizeof(diag),
					"T-A4 COMPACT+COMPOSED maxIdErr=%.3e meanRelN=%.4f meanAbsG=%.4f cleanRelRms=%.4f",
					maxCompactIdErr, meanRelN, meanAbsG, cleanRelRms);
				LogMsg(diag);
				Require(meanRelN <= 0.02 && meanAbsG <= 0.02 && cleanRelRms <= 0.02,
					"Storage::Compact + VpComposed::Plane must match Storage::Full + BlockField closely");

				// Negative control: Storage::Compact with null splitB must be visibly refused.
				GrainSplit::Gpu::Frame brokenCompact = compactFrames[kCur].frame;
				brokenCompact.splitB = nullptr;
				GrainSplit::LevelGpu::TemporalInput badIn;
				badIn.curSplit = &brokenCompact;
				badIn.curLuma = compactFrames[kCur].luma.tex;
				badIn.activeTier = GrainLevel::ActiveGrainTier::Off;
				GrainSplit::LevelGpu::TemporalResult badRes;
				Require(!estCompact.estimator.Compute(dev.gpu, dev.dispatch, badIn, badRes) && !badRes.ok && !badRes.error.empty(),
					"Storage::Compact with splitB == nullptr must fail visibly");
			}

			// ---- Part B (MEDIUM-3): glt_active_rect masks letterbox bars from PSD flatTiles & C8 repeat block test ----
			{
				// 64x960 (60 block rows = 240 blocks, 61,440 px): 1 active row [464, 480) (4 blocks) + 2 guard rows
				// per side for half-res G(sigmaBase) 18-px reach (16 blocks) leaves 55 pure static bar rows = 220/240
				// blocks (91.7% > 90% default repeatShare) strictly bit-identical across frames.
				constexpr int kW = 64;
				constexpr int kH = 960;
				constexpr int kAy0 = 464;
				constexpr int kAy1 = 480;
				constexpr int kB = 16;
				constexpr double kSourceHz = 24.0;

				GrainLevel::Params lp;
				lp.split = GrainSplit::DefaultParams();
				lp.split.sourceBits = 10;

				std::vector<GpuSplitFrame> lbFrames;
				lbFrames.reserve(6);
				for (int k = 0; k < 6; ++k)
				{
					const GrainSplit::Plane y = MakeLetterboxActiveStripPlane(kW, kH, kAy0, kAy1, 3.0, 9100u + static_cast<uint32_t>(k));
					lbFrames.push_back(ComputeGpuSplitFrame(dev.gpu, dev.dispatch, splitter.splitter,
						y, 10, kCodeUnit10, kB, lp.split, static_cast<uint64_t>(k + 1)));
				}

				const VpComposed::Plane zeroCp = MakeUniformComposedPlane(kW, kH, 0.0, 0.0);
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs(4);
				for (int j = 0; j < 4; ++j)
				{
					nbs[j].lumaTex = lbFrames[j].luma.tex;
					nbs[j].split = &lbFrames[j].frame;
					nbs[j].lumaCodeUnit = kCodeUnit10;
					nbs[j].flow.composedPlane = &zeroCp;
					nbs[j].offset = -(j + 1);
					nbs[j].repeatFact = GrainLevel::RepeatFact::Unknown;
				}

				auto runLetterbox = [&](GrainSplit::LevelGpu::TemporalEstimator& te, int ax0, int ay0, int ax1, int ay1,
					GrainSplit::LevelGpu::TemporalResult& outRes) {
					GrainSplit::LevelGpu::TemporalInput tin;
					tin.curSplit = &lbFrames[4].frame;
					tin.curLuma = lbFrames[4].luma.tex;
					tin.curLumaCodeUnit = kCodeUnit10;
					tin.prevFlow.composedPlane = &zeroCp;
					tin.sourceHz = kSourceHz;
					tin.sourceBits = 10;
					tin.activeX0 = ax0;
					tin.activeY0 = ay0;
					tin.activeX1 = ax1;
					tin.activeY1 = ay1;
					tin.activeTier = GrainLevel::ActiveGrainTier::Full;
					tin.queueAhead = 0;
					tin.params = lp;
					GrainSplit::LevelGpu::TemporalResult r0;
					Require(te.Compute(dev.gpu, dev.dispatch, tin, r0) && r0.ok, "letterbox frame 0 failed: " + r0.error);

					tin.curSplit = &lbFrames[5].frame;
					tin.curLuma = lbFrames[5].luma.tex;
					tin.neighbours = nbs.data();
					tin.neighbourCount = nbs.size();
					tin.wantPixelOutputs = true;
					tin.readbackDiagnostics = true;
					Require(te.Compute(dev.gpu, dev.dispatch, tin, outRes) && outRes.ok, "letterbox frame 1 failed: " + outRes.error);
				};

				// Masked to active picture strip [0, 112, 128, 128): static bars excluded -> 0 false repeats & psdWhite == true!
				GrainSplit::LevelGpu::TemporalResult resMasked;
				runLetterbox(estCropped.estimator, 0, kAy0, kW, kAy1, resMasked);

				// Same-input negative control (uncropped [0, 0, 128, 240)): static bar blocks (93.3% >= 90%) falsely trip C8
				// repeat rejection AND bar tiles inflate flatTiles so psdWhite becomes false!
				GrainSplit::LevelGpu::TemporalResult resUnmasked;
				runLetterbox(estUncropped.estimator, 0, 0, kW, kH, resUnmasked);

				char diag[256];
				std::snprintf(diag, sizeof(diag),
					"T-A4 MEDIUM-3 ACTIVE-RECT masked(droppedByBlock=%d, used=%d, psdWhite=%d) vs unmasked(droppedByBlock=%d, used=%d, psdWhite=%d)",
					resMasked.droppedByBlockTest, resMasked.usedNeighbours, resMasked.psdWhite ? 1 : 0,
					resUnmasked.droppedByBlockTest, resUnmasked.usedNeighbours, resUnmasked.psdWhite ? 1 : 0);
				LogMsg(diag);

				Require(resMasked.droppedByBlockTest == 0 && resMasked.usedNeighbours == 4,
					"MEDIUM-3: glt_active_rect must exclude static letterbox bars from C8 repeat block test (0 false drops)");
				Require(resMasked.psdWhite,
					"MEDIUM-3: glt_active_rect must exclude static letterbox bars from PSD flatTiles (active strip has 0 flat tiles -> psdWhite)");
				Require(resUnmasked.droppedByBlockTest == 4 && resUnmasked.usedNeighbours == 0,
					"MEDIUM-3 negative control: unmasked static letterbox bars (>90% of frame) falsely trip C8 repeat rejection on all 4 neighbours");
				Require(!resUnmasked.psdWhite,
					"MEDIUM-3 negative control: unmasked static letterbox bars flood PSD flatTiles and falsely clear psdWhite");
			}
		}
	};
}
