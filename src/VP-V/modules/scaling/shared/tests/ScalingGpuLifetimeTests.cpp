// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-SCALE (tests): GPU-object lifetime of the scaling modules.
//  - ScalingGpuOwnerWarpTests (GpuWarp, WARP unless VP_TEST_GPU=hardware), SCO-S-3: Route4k, SourceRebase and ScalerPass
//    record the pl_gpu that created their GPU objects (contract: `pl_gpu OwnerGpu() const` on each module, nullptr when
//    none). Used on device B after device A WITHOUT a host Release in between, a module must not reuse A's textures on B
//    (at e25669215 `pl_tex_recreate(B, &staleA)` keeps A's texture when its params match: a cross-device use and, once A
//    goes, a use after free). Proof: the output on B is bit-identical to a fresh module's output on B, and OwnerGpu()
//    follows the device. Negative control (rule 14): on the SAME device a second Apply keeps the very same texture.
//    The tests do not assert what happens to A's handles (destroyed through A or forgotten: both are allowed by the spec).
//  - EntranceRoute4kReleaseWarpTests (GpuWarp), SCO-S-5: EntranceSegment's ReleaseRoute4kGpu with a null host.Gpu() must
//    leave the 4K route's bookkeeping unchanged (generation, logged status, gpuAllocated). The state is private (no test
//    hook, by rule), so the observable used is the one the base gets wrong: the logged-status memo. At e25669215 the
//    null-gpu call clears it (and advances the generation, so the entrance cache misses), and the next identical Route4k
//    run logs its unchanged status line a SECOND time. Negative control: a real release (gpu present) does clear the memo,
//    and the same sequence then logs the line again: the counter sees a clear when one happens.
#include "pch.h"
#include "CppUnitTest.h"

#include <DebugLog.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/modules/scaling/route_4k/Route4k.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/shaders/custom.h>

#include <cmath>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ScalingGpuLifetimeTest
{
	namespace
	{
		std::wstring Wide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		// One libplacebo device (WARP unless VP_TEST_GPU=hardware) with its own dispatch.
		struct Device
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_dispatch dispatch = nullptr;

			~Device()
			{
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d11) pl_d3d11_destroy(&d3d11);
				if (log) pl_log_destroy(&log);
			}
			bool Create()
			{
				pl_log_params lp{};
				lp.log_level = PL_LOG_WARN;
				log = pl_log_create(PL_API_VER, &lp);
				std::string name;
				const pl_d3d11_params params = ExtendedRangeGpuProbe::TestDeviceParams(&name);
				d3d11 = pl_d3d11_create(log, &params);
				if (!d3d11)
					return false;
				dispatch = pl_dispatch_create(log, d3d11->gpu);
				return dispatch != nullptr;
			}
			pl_gpu DeviceGpu() const { return d3d11 ? d3d11->gpu : nullptr; }
		};

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~TexGuard() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
		};

		template <class Mod>
		struct OwnerModGuard
		{
			Mod& mod;
			explicit OwnerModGuard(Mod& m) : mod(m) {}
			~OwnerModGuard()
			{
				if (pl_gpu g = mod.OwnerGpu())
					mod.Release(g);
			}
			OwnerModGuard(const OwnerModGuard&) = delete;
			OwnerModGuard& operator=(const OwnerModGuard&) = delete;
		};

		// The same deterministic picture on any device (values in 0.1 .. 0.9, no symmetry a scaler could hide).
		std::vector<float> Pattern(int w, int h, int components)
		{
			std::vector<float> px(static_cast<size_t>(w) * h * components, 0.0f);
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
					for (int c = 0; c < components; ++c)
					{
						const int k = (x * 7 + y * 13 + c * 5) % 17;
						px[(static_cast<size_t>(y) * w + x) * components + c] = 0.1f + 0.8f * static_cast<float>(k) / 16.0f;
					}
			return px;
		}

		pl_tex Upload(pl_gpu gpu, const char* format, int w, int h, const std::vector<float>& px)
		{
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = pl_find_named_fmt(gpu, format);
			p.sampleable = true;
			p.renderable = true;
			p.initial_data = px.data();
			return p.format ? pl_tex_create(gpu, &p) : nullptr;
		}

		// Read back any sampleable texture as RGBA floats through a compute copy on the texture's OWN device (no blit_src
		// needed). A texture of another device cannot be read here: the copy is the proof that `tex` belongs to `gpu`.
		bool ReadBack(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex, std::vector<float>& out)
		{
			if (!gpu || !dispatch || !tex || !tex->params.sampleable || tex->params.w <= 0 || tex->params.h <= 0)
				return false;
			const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_STORABLE | PL_FMT_CAP_HOST_READABLE));
			if (!fmt)
				return false;
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = fmt;
			rp.storable = true;
			rp.host_readable = true;
			TexGuard readable(gpu, pl_tex_create(gpu, &rp));
			if (!readable.tex)
				return false;
			pl_shader_desc desc[2]{};
			desc[0].desc.name = "src_t";
			desc[0].desc.type = PL_DESC_SAMPLED_TEX;
			desc[0].binding.object = tex;
			desc[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
			desc[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
			desc[1].desc.name = "dst_t";
			desc[1].desc.type = PL_DESC_STORAGE_IMG;
			desc[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
			desc[1].binding.object = readable.tex;
			pl_custom_shader cs{};
			cs.description = "ScalingGpuLifetimeTests: readback";
			cs.body = "ivec2 p = ivec2(gl_GlobalInvocationID.xy); ivec2 sz = imageSize(dst_t);\n"
				"if (p.x < sz.x && p.y < sz.y) imageStore(dst_t, p, texelFetch(src_t, p, 0));\n";
			cs.input = PL_SHADER_SIG_NONE;
			cs.output = PL_SHADER_SIG_NONE;
			cs.descriptors = desc;
			cs.num_descriptors = 2;
			cs.compute = true;
			cs.compute_group_size[0] = 16;
			cs.compute_group_size[1] = 16;
			pl_shader sh = pl_dispatch_begin(dispatch);
			if (!pl_shader_custom(sh, &cs))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			pl_dispatch_compute_params cp{};
			cp.shader = &sh;
			cp.dispatch_size[0] = (rp.w + 15) / 16;
			cp.dispatch_size[1] = (rp.h + 15) / 16;
			cp.dispatch_size[2] = 1;
			if (!pl_dispatch_compute(dispatch, &cp))
			{
				if (sh) pl_dispatch_abort(dispatch, &sh);
				return false;
			}
			out.assign(static_cast<size_t>(rp.w) * rp.h * 4u, 0.0f);
			pl_tex_transfer_params dp{};
			dp.tex = readable.tex;
			dp.ptr = out.data();
			return pl_tex_download(gpu, &dp);
		}

		// Bit identity of two read-backs (the same deterministic passes on the same kind of device give the same bits;
		// any reuse of A's texture on B would either fail or leave a different picture).
		bool Identical(const std::vector<float>& a, const std::vector<float>& b, std::wstring& why)
		{
			if (a.size() != b.size() || a.empty())
			{
				why = L"size " + std::to_wstring(a.size()) + L" vs " + std::to_wstring(b.size());
				return false;
			}
			for (size_t i = 0; i < a.size(); ++i)
				if (!(a[i] == b[i]))
				{
					why = L"first difference at float " + std::to_wstring(i) + L": " + std::to_wstring(a[i]) + L" vs " +
						std::to_wstring(b[i]);
					return false;
				}
			return true;
		}

		pl_frame RgbaFrame(pl_tex tex)
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = tex;
			f.planes[0].components = 4;
			f.planes[0].component_mapping[0] = PL_CHANNEL_R;
			f.planes[0].component_mapping[1] = PL_CHANNEL_G;
			f.planes[0].component_mapping[2] = PL_CHANNEL_B;
			f.planes[0].component_mapping[3] = PL_CHANNEL_A;
			f.repr.sys = PL_COLOR_SYSTEM_RGB;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color = pl_color_space_bt709;
			f.crop = { 0.0f, 0.0f, static_cast<float>(tex->params.w), static_cast<float>(tex->params.h) };
			return f;
		}

		pl_frame LumaFrame(pl_tex tex)
		{
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = tex;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			f.repr.sys = PL_COLOR_SYSTEM_BT_709;
			f.repr.levels = PL_COLOR_LEVELS_FULL;
			f.color.primaries = PL_COLOR_PRIM_BT_709;
			f.color.transfer = PL_COLOR_TRC_GAMMA22;
			f.crop = { 0.0f, 0.0f, static_cast<float>(tex->params.w), static_cast<float>(tex->params.h) };
			return f;
		}

		Route4k::Config Route4kConfig()
		{
			Route4k::Config cfg;
			cfg.mode = Route4k::Mode::Always4k;
			cfg.wBase = 0.5f;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", cfg.sharpFilter));
			Assert::IsTrue(Route4k::ParseKernel("hermite", cfg.safeFilter));
			cfg.sharpAntiring = 0.5f;
			cfg.safeAntiring = 0.5f;
			cfg.preferFloat32 = true;
			return cfg;
		}

		// DebugLog capture (synchronous external sink): the 4K route's status lines ("4K route: ...", Route4k.cpp Apply).
		std::mutex g_logMutex;
		std::vector<std::string> g_log;
		void __cdecl CollectLog(const char* message)
		{
			std::lock_guard<std::mutex> lock(g_logMutex);
			g_log.push_back(message ? message : "");
		}
		struct LogCapture
		{
			LogCapture()
			{
				{
					std::lock_guard<std::mutex> lock(g_logMutex);
					g_log.clear();
				}
				DebugLog::SetExternalSink(CollectLog);
			}
			~LogCapture() { DebugLog::SetExternalSink(nullptr); }
			int RouteStatusLines() const
			{
				std::lock_guard<std::mutex> lock(g_logMutex);
				int n = 0;
				for (const std::string& line : g_log)
					if (line.compare(0, 10, "4K route: ") == 0)
						++n;
				return n;
			}
		};
	}

	TEST_CLASS(ScalingGpuOwnerWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ScalerPassOnASecondDeviceDoesNotReuseTheFirstDevicesTextures)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ScalerPassOnASecondDeviceDoesNotReuseTheFirstDevicesTextures)
		{
			Device a, b;
			Assert::IsTrue(a.Create() && b.Create(), L"could not create two libplacebo devices");
			const int sw = 32, sh = 24, dw = 64, dh = 48;
			const std::vector<float> px = Pattern(sw, sh, 1);
			TexGuard srcA(a.DeviceGpu(), Upload(a.DeviceGpu(), "r32f", sw, sh, px));
			TexGuard srcB(b.DeviceGpu(), Upload(b.DeviceGpu(), "r32f", sw, sh, px));
			Assert::IsTrue(srcA.tex && srcB.tex, L"r32f source upload failed");
			ScalerPass::Settings st;
			Assert::IsTrue(Route4k::ParseKernel("lanczos3", st.filter));
			st.axis = ScalerPass::Axis::Both;
			st.precision = ScalerPass::Precision::F32;

			ScalerPass::Module m;
			OwnerModGuard<ScalerPass::Module> mGuard(m);
			Assert::IsTrue(m.OwnerGpu() == nullptr, L"S-3: no GPU objects yet, no owner");
			pl_tex outA1 = nullptr, outA2 = nullptr, outB = nullptr;
			Assert::IsTrue(m.Apply(a.DeviceGpu(), a.dispatch, { srcA.tex, 0.0f, 0.0f, 0.0f, 0.0f }, dw, dh, st, outA1, 0),
				Wide("ScalerPass on A: " + m.LastError()).c_str());
			Assert::IsTrue(m.OwnerGpu() == a.DeviceGpu(), L"S-3: the owner is the device that created the textures (A)");
			// Negative control: same device, same request -> the very same texture is kept.
			Assert::IsTrue(m.Apply(a.DeviceGpu(), a.dispatch, { srcA.tex, 0.0f, 0.0f, 0.0f, 0.0f }, dw, dh, st, outA2, 0));
			Assert::IsTrue(outA2 == outA1 && m.OwnerGpu() == a.DeviceGpu(), L"S-3 control: same-device reuse keeps its texture");

			// Device B, no Release in between (a skipped host release).
			Assert::IsTrue(m.Apply(b.DeviceGpu(), b.dispatch, { srcB.tex, 0.0f, 0.0f, 0.0f, 0.0f }, dw, dh, st, outB, 0),
				Wide("ScalerPass on B after A: " + m.LastError()).c_str());
			Assert::IsTrue(m.OwnerGpu() == b.DeviceGpu(), L"S-3: after the device change the owner is B");
			std::vector<float> got, ref;
			Assert::IsTrue(ReadBack(b.DeviceGpu(), b.dispatch, outB, got), L"S-3: B's output must be a texture of device B");
			ScalerPass::Module fresh;
			OwnerModGuard<ScalerPass::Module> freshGuard(fresh);
			pl_tex freshOut = nullptr;
			Assert::IsTrue(fresh.Apply(b.DeviceGpu(), b.dispatch, { srcB.tex, 0.0f, 0.0f, 0.0f, 0.0f }, dw, dh, st, freshOut, 0));
			Assert::IsTrue(ReadBack(b.DeviceGpu(), b.dispatch, freshOut, ref));
			std::wstring why;
			Assert::IsTrue(Identical(got, ref, why), (L"S-3: output on B must equal a fresh module on B: " + why).c_str());
			// Device A still works after the switch (its objects were not used on B).
			ScalerPass::Module onA;
			OwnerModGuard<ScalerPass::Module> onAGuard(onA);
			pl_tex onAOut = nullptr;
			Assert::IsTrue(onA.Apply(a.DeviceGpu(), a.dispatch, { srcA.tex, 0.0f, 0.0f, 0.0f, 0.0f }, dw, dh, st, onAOut, 0),
				L"S-3: device A must still render after the module moved to B");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SourceRebaseOnASecondDeviceDoesNotReuseTheFirstDevicesTextures)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourceRebaseOnASecondDeviceDoesNotReuseTheFirstDevicesTextures)
		{
			Device a, b;
			Assert::IsTrue(a.Create() && b.Create(), L"could not create two libplacebo devices");
			const int sw = 64, sh = 48;
			const std::vector<float> px = Pattern(sw, sh, 4);
			TexGuard srcA(a.DeviceGpu(), Upload(a.DeviceGpu(), "rgba32f", sw, sh, px));
			TexGuard srcB(b.DeviceGpu(), Upload(b.DeviceGpu(), "rgba32f", sw, sh, px));
			Assert::IsTrue(srcA.tex && srcB.tex, L"rgba32f source upload failed");

			SourceRebase::Module m;
			OwnerModGuard<SourceRebase::Module> mGuard(m);
			Assert::IsTrue(m.OwnerGpu() == nullptr, L"S-3: no GPU objects yet, no owner");
			pl_frame outA1{}, outA2{}, outB{};
			Assert::IsTrue(m.Apply(a.DeviceGpu(), a.dispatch, RgbaFrame(srcA.tex), 0.5, 0.5, outA1, 0),
				Wide("SourceRebase on A: " + m.LastError()).c_str());
			Assert::IsTrue(m.OwnerGpu() == a.DeviceGpu(), L"S-3: the owner is the device that created the textures (A)");
			Assert::IsTrue(m.Apply(a.DeviceGpu(), a.dispatch, RgbaFrame(srcA.tex), 0.5, 0.5, outA2, 0));
			Assert::IsTrue(outA2.planes[0].texture == outA1.planes[0].texture && m.OwnerGpu() == a.DeviceGpu(),
				L"S-3 control: same-device reuse keeps its texture");

			Assert::IsTrue(m.Apply(b.DeviceGpu(), b.dispatch, RgbaFrame(srcB.tex), 0.5, 0.5, outB, 0),
				Wide("SourceRebase on B after A: " + m.LastError()).c_str());
			Assert::IsTrue(m.OwnerGpu() == b.DeviceGpu(), L"S-3: after the device change the owner is B");
			std::vector<float> got, ref;
			Assert::IsTrue(ReadBack(b.DeviceGpu(), b.dispatch, outB.planes[0].texture, got), L"S-3: B's output must be a texture of device B");
			SourceRebase::Module fresh;
			OwnerModGuard<SourceRebase::Module> freshGuard(fresh);
			pl_frame freshOut{};
			Assert::IsTrue(fresh.Apply(b.DeviceGpu(), b.dispatch, RgbaFrame(srcB.tex), 0.5, 0.5, freshOut, 0));
			Assert::IsTrue(ReadBack(b.DeviceGpu(), b.dispatch, freshOut.planes[0].texture, ref));
			std::wstring why;
			Assert::IsTrue(Identical(got, ref, why), (L"S-3: output on B must equal a fresh module on B: " + why).c_str());
			SourceRebase::Module onA;
			OwnerModGuard<SourceRebase::Module> onAGuard(onA);
			pl_frame onAOut{};
			Assert::IsTrue(onA.Apply(a.DeviceGpu(), a.dispatch, RgbaFrame(srcA.tex), 0.5, 0.5, onAOut, 0),
				L"S-3: device A must still render after the module moved to B");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Route4kOnASecondDeviceDoesNotReuseTheFirstDevicesTextures)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Route4kOnASecondDeviceDoesNotReuseTheFirstDevicesTextures)
		{
			Device a, b;
			Assert::IsTrue(a.Create() && b.Create(), L"could not create two libplacebo devices");
			const int sw = 32, sh = 32, dw = 64, dh = 64;
			const std::vector<float> px = Pattern(sw, sh, 1);
			TexGuard srcA(a.DeviceGpu(), Upload(a.DeviceGpu(), "r32f", sw, sh, px));
			TexGuard srcB(b.DeviceGpu(), Upload(b.DeviceGpu(), "r32f", sw, sh, px));
			Assert::IsTrue(srcA.tex && srcB.tex, L"r32f source upload failed");
			const Route4k::Config cfg = Route4kConfig();
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, dw, dh, dw, dh, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun, L"precondition: the 4K route runs for a 2x request");

			Route4k::Module m;
			OwnerModGuard<Route4k::Module> mGuard(m);
			Assert::IsTrue(m.OwnerGpu() == nullptr, L"S-3: no GPU objects yet, no owner");
			pl_frame outA1{}, outA2{}, outB{};
			Assert::IsTrue(m.Apply(a.DeviceGpu(), a.dispatch, LumaFrame(srcA.tex), plan, cfg, outA1, 0),
				Wide("Route4k on A: " + m.LastError()).c_str());
			Assert::IsTrue(m.OwnerGpu() == a.DeviceGpu(), L"S-3: the owner is the device that created the textures (A)");
			Assert::IsTrue(m.Apply(a.DeviceGpu(), a.dispatch, LumaFrame(srcA.tex), plan, cfg, outA2, 0));
			Assert::IsTrue(outA2.planes[0].texture == outA1.planes[0].texture && m.OwnerGpu() == a.DeviceGpu(),
				L"S-3 control: same-device reuse keeps its texture");

			Assert::IsTrue(m.Apply(b.DeviceGpu(), b.dispatch, LumaFrame(srcB.tex), plan, cfg, outB, 0),
				Wide("Route4k on B after A: " + m.LastError()).c_str());
			Assert::IsTrue(m.OwnerGpu() == b.DeviceGpu(), L"S-3: after the device change the owner is B");
			std::vector<float> got, ref;
			Assert::IsTrue(ReadBack(b.DeviceGpu(), b.dispatch, outB.planes[0].texture, got), L"S-3: B's output must be a texture of device B");
			Route4k::Module fresh;
			OwnerModGuard<Route4k::Module> freshGuard(fresh);
			pl_frame freshOut{};
			Assert::IsTrue(fresh.Apply(b.DeviceGpu(), b.dispatch, LumaFrame(srcB.tex), plan, cfg, freshOut, 0));
			Assert::IsTrue(ReadBack(b.DeviceGpu(), b.dispatch, freshOut.planes[0].texture, ref));
			std::wstring why;
			Assert::IsTrue(Identical(got, ref, why), (L"S-3: output on B must equal a fresh module on B: " + why).c_str());
			Route4k::Module onA;
			OwnerModGuard<Route4k::Module> onAGuard(onA);
			pl_frame onAOut{};
			Assert::IsTrue(onA.Apply(a.DeviceGpu(), a.dispatch, LumaFrame(srcA.tex), plan, cfg, onAOut, 0),
				L"S-3: device A must still render after the module moved to B");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TwoPlaneYuvChromaPassesDoNotReuseDestroyedDeviceTexturesAcrossRecreate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TwoPlaneYuvChromaPassesDoNotReuseDestroyedDeviceTexturesAcrossRecreate)
		{
			// AUD04-G15 (F-21): 2-plane r16 + rg16 YUV420 device-A destroy -> device-B Apply without Release
			// across BOTH SourceRebase (chromaTempPasses[1] + scalerPasses[1]) and Route4k (chromaPasses[1]).
			const int sw = 64, sh = 48, cw = 32, ch = 24;
			std::vector<uint16_t> yRaw(static_cast<size_t>(sw) * sh);
			for (int y = 0; y < sh; ++y)
				for (int x = 0; x < sw; ++x)
					yRaw[static_cast<size_t>(y) * sw + x] = static_cast<uint16_t>(6000 + ((x * 11 + y * 17) % 23) * 2200);
			std::vector<uint16_t> uvRaw(static_cast<size_t>(cw) * ch * 2u);
			for (int y = 0; y < ch; ++y)
				for (int x = 0; x < cw; ++x)
				{
					uvRaw[(static_cast<size_t>(y) * cw + x) * 2u + 0u] = static_cast<uint16_t>(8000 + ((x * 7 + y * 13) % 19) * 2400);
					uvRaw[(static_cast<size_t>(y) * cw + x) * 2u + 1u] = static_cast<uint16_t>(10000 + ((x * 5 + y * 19) % 17) * 2600);
				}

			auto uploadU16 = [](pl_gpu g, const char* fmtName, int w, int h, const uint16_t* data) -> pl_tex
			{
				pl_tex_params p{};
				p.w = w; p.h = h; p.format = pl_find_named_fmt(g, fmtName); p.sampleable = true; p.initial_data = data;
				return p.format ? pl_tex_create(g, &p) : nullptr;
			};
			auto makeYuvFrame = [](pl_tex yT, pl_tex uvT) -> pl_frame
			{
				pl_frame f{};
				f.num_planes = 2;
				f.planes[0].texture = yT; f.planes[0].components = 1; f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = uvT; f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB; f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.planes[1].shift_x = -0.5f; f.planes[1].shift_y = 0.0f;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16; f.repr.bits.color_depth = 10; f.repr.bits.bit_shift = 6;
				f.color.primaries = PL_COLOR_PRIM_BT_709;
				f.color.transfer = PL_COLOR_TRC_GAMMA22;
				f.crop = { 0.0f, 0.0f, static_cast<float>(yT->params.w), static_cast<float>(yT->params.h) };
				return f;
			};

			SourceRebase::Module rebaseMod;
			Route4k::Module routeMod;
			const Route4k::Config cfg = Route4kConfig();
			const Route4k::PlanResult plan = Route4k::Plan(sw, sh, sw * 2, sh * 2, sw * 2, sh * 2, true, true, false, cfg);
			Assert::IsTrue(plan.shouldRun);

			Device devB;
			pl_gpu gpuA = nullptr;
			pl_gpu gpuB = nullptr;
			{
				Device devA;
				Assert::IsTrue(devA.Create(), L"device A");
				gpuA = devA.DeviceGpu();
				TexGuard yA(gpuA, uploadU16(gpuA, "r16", sw, sh, yRaw.data()));
				TexGuard uvA(gpuA, uploadU16(gpuA, "rg16", cw, ch, uvRaw.data()));
				Assert::IsTrue(yA.tex && uvA.tex);
				const pl_frame frameA = makeYuvFrame(yA.tex, uvA.tex);

				pl_frame rbA1{}, rbA2{}, r4A1{}, r4A2{};
				Assert::IsTrue(rebaseMod.Apply(gpuA, devA.dispatch, frameA, 0.5, 0.5, rbA1, 0),
					Wide("SourceRebase 2-plane on A: " + rebaseMod.LastError()).c_str());
				Assert::IsTrue(rebaseMod.Apply(gpuA, devA.dispatch, frameA, 0.5, 0.5, rbA2, 0));
				Assert::IsTrue(rbA1.planes[1].texture != nullptr && rbA2.planes[1].texture == rbA1.planes[1].texture,
					L"same-device SourceRebase 2-plane control keeps chroma texture");

				Assert::IsTrue(routeMod.Apply(gpuA, devA.dispatch, frameA, plan, cfg, r4A1, 0),
					Wide("Route4k 2-plane on A: " + routeMod.LastError()).c_str());
				Assert::IsTrue(routeMod.Apply(gpuA, devA.dispatch, frameA, plan, cfg, r4A2, 0));
				Assert::IsTrue(r4A1.planes[1].texture != nullptr && r4A2.planes[1].texture == r4A1.planes[1].texture,
					L"same-device Route4k 2-plane control keeps chroma texture");

				// Construct devB while devA is still alive to prevent Windows heap ABA address reuse (gpuB == gpuA),
				// then destroy devA without calling Release before applying on gpuB.
				Assert::IsTrue(devB.Create(), L"device B");
				gpuB = devB.DeviceGpu();
				Assert::IsTrue(gpuB != gpuA, L"device B must have a distinct pl_gpu handle from live device A");
				// Intentionally destroy devA here WITHOUT calling rebaseMod.Release or routeMod.Release!
			}
			struct ScopedModsB
			{
				pl_gpu g;
				SourceRebase::Module* rb;
				Route4k::Module* r4;
				~ScopedModsB()
				{
					if (r4 && g) r4->Release(g);
					if (rb && g) rb->Release(g);
				}
			} modCleanupB{ gpuB, &rebaseMod, &routeMod };

			TexGuard yB(gpuB, uploadU16(gpuB, "r16", sw, sh, yRaw.data()));
			TexGuard uvB(gpuB, uploadU16(gpuB, "rg16", cw, ch, uvRaw.data()));
			Assert::IsTrue(yB.tex && uvB.tex);
			const pl_frame frameB = makeYuvFrame(yB.tex, uvB.tex);

			pl_frame rbB{}, r4B{};
			Assert::IsTrue(rebaseMod.Apply(gpuB, devB.dispatch, frameB, 0.5, 0.5, rbB, 0),
				Wide("SourceRebase 2-plane on B after A destroy: " + rebaseMod.LastError()).c_str());
			Assert::IsTrue(rebaseMod.OwnerGpu() == gpuB);
			Assert::IsTrue(routeMod.Apply(gpuB, devB.dispatch, frameB, plan, cfg, r4B, 0),
				Wide("Route4k 2-plane on B after A destroy: " + routeMod.LastError()).c_str());
			Assert::IsTrue(routeMod.OwnerGpu() == gpuB);

			SourceRebase::Module freshRebase;
			Route4k::Module freshRoute;
			ScopedModsB freshCleanupB{ gpuB, &freshRebase, &freshRoute };
			pl_frame rbRef{}, r4Ref{};
			Assert::IsTrue(freshRebase.Apply(gpuB, devB.dispatch, frameB, 0.5, 0.5, rbRef, 0));
			Assert::IsTrue(freshRoute.Apply(gpuB, devB.dispatch, frameB, plan, cfg, r4Ref, 0));

			for (int p = 0; p < 2; ++p)
			{
				std::vector<float> gotRb, refRb, gotR4, refR4;
				Assert::IsTrue(ReadBack(gpuB, devB.dispatch, rbB.planes[p].texture, gotRb));
				Assert::IsTrue(ReadBack(gpuB, devB.dispatch, rbRef.planes[p].texture, refRb));
				std::wstring whyRb;
				Assert::IsTrue(Identical(gotRb, refRb, whyRb),
					(L"SourceRebase plane " + std::to_wstring(p) + L" on B must equal fresh module: " + whyRb).c_str());

				Assert::IsTrue(ReadBack(gpuB, devB.dispatch, r4B.planes[p].texture, gotR4));
				Assert::IsTrue(ReadBack(gpuB, devB.dispatch, r4Ref.planes[p].texture, refR4));
				std::wstring whyR4;
				Assert::IsTrue(Identical(gotR4, refR4, whyR4),
					(L"Route4k plane " + std::to_wstring(p) + L" on B must equal fresh module: " + whyR4).c_str());
			}
		}
	};

	TEST_CLASS(EntranceRoute4kReleaseWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(NullGpuRoute4kReleaseLeavesTheBookkeepingUnchanged)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(NullGpuRoute4kReleaseLeavesTheBookkeepingUnchanged)
		{
			struct SegHost final : public EntranceSegment::Host
			{
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				bool gpuGone = false;   // the device is being replaced: Gpu() answers null
				int stageRuns = 0;
				SegHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
				pl_gpu Gpu() const override { return gpuGone ? nullptr : gpu; }
				pl_dispatch Dispatch() override { return dispatch; }
				void EngageFallback(const std::string&, const std::string&) override {}
				void ReleaseFallback(const std::string&) override {}
				bool FieldAhead(uint64_t, uint64_t, std::string&) override { return true; }
				Field FieldOf(uint64_t) const override { return Field(); }
				NextUpload Next() const override { return NextUpload(); }
				void OnStagesRun() override { ++stageRuns; }
			};

			Vpv::Hub::ResetThisThreadFrameForTesting();   // no frame context: the 4K route runs on static terms
			Device dev;
			Assert::IsTrue(dev.Create(), L"could not create a libplacebo device");
			pl_gpu gpu = dev.DeviceGpu();
			const int sw = 32, sh = 32, dw = 64, dh = 64;
			TexGuard yTex(gpu, Upload(gpu, "r32f", sw, sh, Pattern(sw, sh, 1)));
			Assert::IsNotNull(yTex.tex);

			SegHost segHost(gpu, dev.dispatch);
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRoute4k, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRoute4k, true);
			bool entranceOnce = false;   // the plain per-source-frame cache (EpochFor), not the B3 ring
			double rebaseF = 1.0, rebaseFX = 1.0, fromF = 1.0, fromFX = 1.0, debandThr = 0.0;
			VpDebander::Params debandP{};
			DetailPulse::Params pulseP{};
			TextureRestore::Params restoreP{};
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInact, restoreInact;
			uint64_t pulseAhead = 0;
			EntranceSegment::Bindings bind{};
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnce;
			bind.rebaseFactor = &rebaseF;
			bind.rebaseFactorX = &rebaseFX;
			bind.rebaseFromFactor = &fromF;
			bind.rebaseFromFactorX = &fromFX;
			bind.debandThreshold = &debandThr;
			bind.vpDebandParams = &debandP;
			bind.detailPulseParams = &pulseP;
			bind.textureRestoreParams = &restoreP;
			bind.detailPulseRuns = &pulseRuns;
			bind.textureRestoreRuns = &restoreRuns;
			bind.detailPulseInactive = &pulseInact;
			bind.textureRestoreInactive = &restoreInact;
			bind.detailPulseAheadSequence = &pulseAhead;

			EntranceSegment::Segment seg(segHost, bind);
			struct SegGuard
			{
				EntranceSegment::Segment& s;
				SegHost& h;
				pl_gpu g;
				~SegGuard()
				{
					h.gpuGone = false;
					s.ReleaseDevice(g);
				}
			} segGuard{ seg, segHost, gpu };

			const pl_frame src = LumaFrame(yTex.tex);
			const pl_rect2df targetCrop{ 0.0f, 0.0f, static_cast<float>(dw), static_cast<float>(dh) };
			auto plan = [&](const char* mode) {
				seg.PlanRoute4k(mode, "lanczos3", "hermite", 0.0, 1, sw, sh, targetCrop, dw, dh, false, src.crop, nullptr, 1.0f / 24.0f, 1.0);
			};
			EntranceSegment::Request req{};
			req.path = EntranceSegment::Path::Main;
			req.sequence = 7u;
			req.source = &src;
			req.image = &src;

			LogCapture capture;
			// 1. The 4K route runs on a real device and logs its status line once.
			plan("always_4k");
			pl_frame out1 = src;
			Assert::IsTrue(seg.Run(req, out1), L"precondition: the entrance runs");
			Assert::IsTrue(out1.planes[0].texture != src.planes[0].texture, L"precondition: the 4K route replaced the picture");
			Assert::AreEqual(1, capture.RouteStatusLines(), L"precondition: the 4K route logs its status line once");

			// 2. The device is being replaced (host.Gpu() == null) and the route is switched off: ReleaseRoute4kGpu runs with
			//    no gpu, so nothing is released; the bookkeeping must stay as it is (SCO-S-5).
			segHost.gpuGone = true;
			plan("off");
			segHost.gpuGone = false;

			// 3. The same plan and the same picture again. Its status line is unchanged, so it must NOT be logged again: the
			//    memo still holds it. At e25669215 the null-gpu call cleared the memo (and moved the generation), so the line
			//    is logged a second time.
			plan("always_4k");
			pl_frame out3 = src;
			Assert::IsTrue(seg.Run(req, out3), L"the entrance runs after the null-gpu release");
			Assert::AreEqual(1, capture.RouteStatusLines(),
				L"S-5: a null-gpu ReleaseRoute4kGpu must leave the logged status (and the generation) unchanged");

			// Negative control (rule 14): a REAL release (gpu present) clears the memo, so the same sequence logs the line again.
			plan("off");
			plan("always_4k");
			pl_frame out4 = src;
			Assert::IsTrue(seg.Run(req, out4), L"the entrance runs after a real release");
			Assert::AreEqual(2, capture.RouteStatusLines(),
				L"S-5 control: a real release clears the memo, and the next run logs its status again");
		}
	};
}
