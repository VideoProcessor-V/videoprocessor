// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-OUTPUT SCO-O-5 (spec p3-audit\sw-output-spec.md, pinned contract `bool Adapter::HasPatchTexture() const`):
// the calibration adapter's windowed-patch texture (`patchTexture`) belongs to the pl_gpu that created it.
// Root cause at the base (CalibrationLutHost.cpp Adapter::ReleaseGpu): `if (gpu) pl_tex_destroy(gpu, &patchTexture);`
// - ReleaseGpu(nullptr) keeps the pointer, and the next FillPattern on another device either destroys device A's
// texture through device B (size or format changed) or, at the same size, CLEARS AND BLITS device A's texture with
// device B's context (a cross-device use: undefined in D3D11, the window shows wrong codes or the device is lost).
// Fixed contract: the adapter records the creating gpu; ReleaseGpu always clears the pointer (destroying through the
// owner while it is live); a pattern on another device never uses or destroys the other device's texture.
//
// This file needs HasPatchTexture(): it does not compile on the base, so the red phase EXCLUDES it (the base defect
// is undefined behaviour on the same-size path - running it on the base could take the test host down, which would
// lose every later test of the run). At green it proves, on two real libplacebo D3D11 devices (WARP unless
// VP_TEST_GPU=hardware, as the neighbouring GpuWarp tests):
//   - device B after device A without a release: B's window shows the exact patch codes and the exact background
//     codes (a texture of A used through B's context would not), and A still shows exact codes afterwards (its own
//     state was not destroyed through B);
//   - ReleaseGpu(nullptr) forgets the texture (HasPatchTexture false), and B, after A is gone, shows exact codes;
//   - negative control, the same device: the texture is kept across presents (HasPatchTexture true) and the codes
//     stay exact; ReleaseGpu(own gpu) clears it.
// "No destroy through B of A's texture" itself has no observable on a non-debug D3D11 device (a release through the
// wrong pl_gpu only drops COM references); it is evidenced by the exact codes on both devices and is a review item.
// Bars: every pixel inside the window equals the patch code and every pixel outside equals the background code,
// exactly (derived: FillPattern clears with code / PatchMaxCode(format) and blits 1:1 with NEAREST, so a UNORM
// round trip returns the integer code; no tolerance).

#include <VP-V/modules/colour/extended_range/ExtendedRange.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHost.h>
#include <VP-V/modules/output/calibration_lut/CalibrationLutHostPolicy.h>
#include <VP-V/modules/output/calibration_lut/pattern_lib/CalibrationPattern.h>
#include <VP-V/modules/output/dither/OutputEncodingRepair.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/VpvTestText.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>
#include <libplacebo/swapchain.h>

#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CalibrationLutPatchOwnerTest
{
	namespace
	{
		bool Fail(std::string& why, const char* text)
		{
			why = text;
			return false;
		}

		void CollectLog(void* priv, enum pl_log_level level, const char* message)
		{
			if (level <= PL_LOG_WARN && message)
				static_cast<std::string*>(priv)->append(std::string(message) + "\n");
		}

		// One libplacebo D3D11 device with a hidden window and its swapchain (the renderer's own shape: libplacebo's
		// swapchain, Surface::vpOwned null).
		struct Device
		{
			std::string log;
			pl_log plLog = nullptr;
			pl_d3d11 d3d = nullptr;
			HWND window = nullptr;
			pl_swapchain swapchain = nullptr;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			int width = 0;
			int height = 0;

			Device() = default;
			Device(const Device&) = delete;
			Device& operator=(const Device&) = delete;
			~Device() { Destroy(); }

			bool Create(int w, int h, std::string& why)
			{
				pl_log_params logParams{};
				logParams.log_level = PL_LOG_WARN;
				logParams.log_cb = &CollectLog;
				logParams.log_priv = &log;
				plLog = pl_log_create(PL_API_VER, &logParams);
				const pl_d3d11_params deviceParams = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d = pl_d3d11_create(plLog, &deviceParams);
				if (!d3d)
					return Fail(why, "pl_d3d11_create failed");
				window = CreateWindowExW(0, L"STATIC", L"SCO-O-5 test", WS_POPUP, 0, 0, w, h, nullptr, nullptr,
					GetModuleHandleW(nullptr), nullptr);
				if (!window)
					return Fail(why, "CreateWindowExW failed");
				pl_d3d11_swapchain_params params{};
				params.window = window;
				swapchain = pl_d3d11_create_swapchain(d3d, &params);
				if (!swapchain)
					return Fail(why, "pl_d3d11_create_swapchain failed");
				width = w;
				height = h;
				if (!pl_swapchain_resize(swapchain, &width, &height))
					return Fail(why, "pl_swapchain_resize failed");
				IDXGISwapChain* chain = pl_d3d11_swapchain_unwrap(swapchain);
				if (!chain)
					return Fail(why, "pl_d3d11_swapchain_unwrap failed");
				DXGI_SWAP_CHAIN_DESC desc{};
				const bool described = SUCCEEDED(chain->GetDesc(&desc));
				chain->Release();
				if (!described)
					return Fail(why, "GetDesc failed");
				format = desc.BufferDesc.Format;
				return true;
			}

			void DestroySwapchain()
			{
				if (swapchain)
					pl_swapchain_destroy(&swapchain);
				if (window)
					DestroyWindow(window);
				window = nullptr;
			}

			void Destroy()
			{
				DestroySwapchain();
				if (d3d)
					pl_d3d11_destroy(&d3d);
				if (plLog)
					pl_log_destroy(&plLog);
			}

			pl_gpu Gpu() const { return d3d ? d3d->gpu : nullptr; }
		};

		// The backbuffer as the adapter's readback sees it (Surface::readR10; null texture = libplacebo's current
		// backbuffer, buffer 0 of the flip chain), copied whole for the test.
		struct Readback
		{
			const Device* device = nullptr;
			std::vector<uint32_t> words;
			D3D11_TEXTURE2D_DESC desc{};
			bool read = false;
		};

		bool ReadBackbuffer(Readback& rb, ID3D11Texture2D* given, std::vector<uint32_t>& out, D3D11_TEXTURE2D_DESC& desc,
			std::string& error)
		{
			ID3D11Texture2D* texture = given;
			if (!texture)
			{
				IDXGISwapChain* chain = pl_d3d11_swapchain_unwrap(rb.device->swapchain);
				if (!chain)
					return Fail(error, "no swapchain");
				const HRESULT got = chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture));
				chain->Release();
				if (FAILED(got) || !texture)
					return Fail(error, "GetBuffer failed");
			}
			else
				texture->AddRef();
			texture->GetDesc(&desc);
			D3D11_TEXTURE2D_DESC stagingDesc = desc;
			stagingDesc.Usage = D3D11_USAGE_STAGING;
			stagingDesc.BindFlags = 0;
			stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			stagingDesc.MiscFlags = 0;
			ID3D11Device* device = rb.device->d3d->device;
			ID3D11Texture2D* staging = nullptr;
			ID3D11DeviceContext* context = nullptr;
			bool ok = SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, &staging)) && staging;
			device->GetImmediateContext(&context);
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (ok)
			{
				context->CopyResource(staging, texture);
				ok = SUCCEEDED(context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped));
			}
			if (ok)
			{
				out.assign(static_cast<size_t>(desc.Width) * desc.Height, 0u);
				for (UINT y = 0; y < desc.Height; ++y)
					std::memcpy(out.data() + static_cast<size_t>(y) * desc.Width,
						static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, desc.Width * 4u);
				context->Unmap(staging, 0);
				rb.words = out;
				rb.desc = desc;
				rb.read = true;
			}
			else
				error = "staging copy failed";
			if (context)
				context->Release();
			if (staging)
				staging->Release();
			texture->Release();
			return ok;
		}

		struct Codes { uint32_t c[3]; };

		Codes Decode(uint32_t word, DXGI_FORMAT format)
		{
			if (format == DXGI_FORMAT_R10G10B10A2_UNORM)
				return Codes{ { word & 0x3FFu, (word >> 10) & 0x3FFu, (word >> 20) & 0x3FFu } };
			if (format == DXGI_FORMAT_B8G8R8A8_UNORM)
				return Codes{ { (word >> 16) & 0xFFu, (word >> 8) & 0xFFu, word & 0xFFu } };
			return Codes{ { word & 0xFFu, (word >> 8) & 0xFFu, (word >> 16) & 0xFFu } };
		}

		// The request: a 25% window (not full field, so the windowed path and patchTexture are used), distinct codes
		// per channel so a channel swap or a stale texture shows. Codes scale with the container depth.
		Calibration::PatternRequest Request(DXGI_FORMAT format, uint64_t generation)
		{
			const bool tenBit = CalibrationLutHost::PatchMaxCode(format) > 255.0;
			Calibration::PatternRequest r;
			r.active = true;
			r.generation = generation;
			const uint16_t patch10[3] = { 700, 300, 512 }, back10[3] = { 64, 80, 96 };
			const uint16_t patch8[3] = { 175, 75, 128 }, back8[3] = { 16, 20, 24 };
			for (int i = 0; i < 3; ++i)
			{
				r.patch[i] = tenBit ? patch10[i] : patch8[i];
				r.background[i] = tenBit ? back10[i] : back8[i];
			}
			r.windowAreaPercent = 25.0f;
			r.flags = Calibration::PatternReadback;
			return r;
		}

		// Presents the request on `device` through the adapter and checks every pixel of the read-back backbuffer.
		// "" = exact; otherwise what differed.
		std::string PresentAndCheck(CalibrationLutHost::Adapter& adapter, const Device& device, uint64_t generation)
		{
			Readback rb;
			rb.device = &device;
			CalibrationLutHost::Surface surface;
			surface.gpu = device.Gpu();
			surface.swapchain = device.swapchain;
			surface.format = device.format;
			surface.readR10 = [&rb](ID3D11Texture2D* t, std::vector<uint32_t>& out, D3D11_TEXTURE2D_DESC& d, std::string& e) {
				return ReadBackbuffer(rb, t, out, d, e);
			};
			const Calibration::PatternRequest request = Request(device.format, generation);
			adapter.SetPattern(request);
			const CalibrationLutHost::PresentResult result = adapter.Present(surface);
			if (!result.presented)
				return "not presented";
			if (result.patchWindow.engaged)
				return "the windowed patch fell back to full field: " + result.patchWindow.reason;
			if (!rb.read)
				return "no readback";
			const int w = static_cast<int>(rb.desc.Width), h = static_cast<int>(rb.desc.Height);
			const Calibration::PixelRect rect = Calibration::PatchWindowRect(w, h, request.windowAreaPercent);
			if (rect.left == 0 && rect.top == 0 && rect.right == w && rect.bottom == h)
				return "precondition: the window is full field";
			size_t wrongInside = 0, wrongOutside = 0;
			for (int y = 0; y < h; ++y)
				for (int x = 0; x < w; ++x)
				{
					const bool inside = x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom;
					const uint16_t* want = inside ? request.patch : request.background;
					const Codes got = Decode(rb.words[static_cast<size_t>(y) * w + x], rb.desc.Format);
					const bool exact = got.c[0] == want[0] && got.c[1] == want[1] && got.c[2] == want[2];
					if (!exact)
						++(inside ? wrongInside : wrongOutside);
				}
			if (wrongInside || wrongOutside)
				return "wrong codes: " + std::to_string(wrongInside) + " inside the window, " + std::to_string(wrongOutside) +
					" outside (" + std::to_string(w) + "x" + std::to_string(h) + ")";
			return std::string();
		}

		using VpvTestSupport::Wide;

		void RequireDevice(Device& device, int w, int h)
		{
			std::string why;
			Assert::IsTrue(device.Create(w, h, why), Wide("test device: " + why).c_str());
			Assert::IsTrue(CalibrationLutHost::PatchMaxCode(device.format) > 0.0,
				Wide("the swapchain format takes exact patch codes (DXGI_FORMAT " + std::to_string(device.format) + ")").c_str());
		}
	}

	TEST_CLASS(CalibrationLutPatchOwnerTests)
	{
	public:
		// Device B after device A, no ReleaseGpu in between (the spec's "pattern on B after A without release"), at the
		// SAME size: the base would reuse A's texture through B's context. B must show exact codes; A afterwards too.
		BEGIN_TEST_METHOD_ATTRIBUTE(PatternOnASecondDeviceWithoutReleaseNeverUsesTheFirstDevicesTexture)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PatternOnASecondDeviceWithoutReleaseNeverUsesTheFirstDevicesTexture)
		{
			Device a, b;
			RequireDevice(a, 64, 48);
			RequireDevice(b, 64, 48);
			CalibrationLutHost::Adapter adapter;
			uint64_t generation = 1;

			std::string bad = PresentAndCheck(adapter, a, generation++);
			Assert::IsTrue(bad.empty(), Wide("device A: " + bad).c_str());
			Assert::IsTrue(adapter.HasPatchTexture(), L"precondition: the windowed patch made a patch texture on A");

			bad = PresentAndCheck(adapter, b, generation++);
			Assert::IsTrue(bad.empty(), Wide("device B after A without a release: " + bad).c_str());
			Assert::IsTrue(adapter.HasPatchTexture(), L"B's windowed patch has its own texture");

			bad = PresentAndCheck(adapter, a, generation++);
			Assert::IsTrue(bad.empty(), Wide("device A again after B: " + bad).c_str());

			adapter.ReleaseGpu(a.Gpu());
			Assert::IsFalse(adapter.HasPatchTexture(), L"ReleaseGpu clears the texture");
			Logger::WriteMessage(("libplacebo A:\n" + a.log + "libplacebo B:\n" + b.log).c_str());
		}

		// The same at a different size on B (the base path that destroys A's texture through B), with A destroyed
		// after a ReleaseGpu(nullptr): the pointer is forgotten (the spec's HasPatchTexture false), and B is exact.
		BEGIN_TEST_METHOD_ATTRIBUTE(ReleaseGpuWithNullForgetsThePatchTextureAndTheNextDeviceIsExact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ReleaseGpuWithNullForgetsThePatchTextureAndTheNextDeviceIsExact)
		{
			Device b;
			RequireDevice(b, 80, 48);
			CalibrationLutHost::Adapter adapter;
			uint64_t generation = 1;
			{
				Device a;
				RequireDevice(a, 64, 48);
				const std::string bad = PresentAndCheck(adapter, a, generation++);
				Assert::IsTrue(bad.empty(), Wide("device A: " + bad).c_str());
				Assert::IsTrue(adapter.HasPatchTexture(), L"precondition: the windowed patch made a patch texture on A");
				adapter.ReleaseGpu(nullptr);
				Assert::IsFalse(adapter.HasPatchTexture(), L"ReleaseGpu(nullptr) must clear the pointer (SCO-O-5)");
			}   // device A destroyed here: nothing of it may be touched afterwards

			const std::string bad = PresentAndCheck(adapter, b, generation++);
			Assert::IsTrue(bad.empty(), Wide("device B after A was released and destroyed: " + bad).c_str());
			Assert::IsTrue(adapter.HasPatchTexture());
			adapter.ReleaseGpu(b.Gpu());
			Assert::IsFalse(adapter.HasPatchTexture());
		}

		// Negative control: one device. The texture is created once and kept across presents (no needless rebuild),
		// the codes stay exact, and ReleaseGpu(own gpu) clears it.
		BEGIN_TEST_METHOD_ATTRIBUTE(SameDeviceKeepsItsPatchTextureAndReleaseClearsIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SameDeviceKeepsItsPatchTextureAndReleaseClearsIt)
		{
			Device a;
			RequireDevice(a, 64, 48);
			CalibrationLutHost::Adapter adapter;
			Assert::IsFalse(adapter.HasPatchTexture(), L"a new adapter has no patch texture");
			for (uint64_t generation = 1; generation <= 3; ++generation)
			{
				const std::string bad = PresentAndCheck(adapter, a, generation);
				Assert::IsTrue(bad.empty(), Wide("same device, present " + std::to_string(generation) + ": " + bad).c_str());
				Assert::IsTrue(adapter.HasPatchTexture(), L"the same device keeps its patch texture");
			}
			adapter.ReleaseGpu(a.Gpu());
			Assert::IsFalse(adapter.HasPatchTexture(), L"ReleaseGpu(own gpu) clears it");
			const std::string again = PresentAndCheck(adapter, a, 4);
			Assert::IsTrue(again.empty(), Wide("after a release the next pattern rebuilds: " + again).c_str());
			adapter.ReleaseGpu(a.Gpu());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CpuStageReleaseReloadOrderExplicitVpFrameOneAndLifecycleSerialization)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuStageReleaseReloadOrderExplicitVpFrameOneAndLifecycleSerialization)
		{
			CalibrationLutStage::Hook hook;
			hook.Release(nullptr);

			CalibrationLutHost::Adapter adapter;
			adapter.ReleaseGpu(nullptr);

			adapter.Reload().RequestCalibrationReload();
			Assert::IsTrue(adapter.LastCalibrationReloadNotice().empty());
			Assert::IsFalse(adapter.LutReloadDue("", true, 100));
			Assert::IsFalse(adapter.LutReloadDue("luts/cal.cube", false, 100));
			Assert::IsTrue(adapter.LutReloadDue("luts/cal.cube", true, 100));
			Assert::IsTrue(adapter.LastCalibrationReloadNotice().find("no Config Apply") != std::string::npos);
			Assert::IsTrue(adapter.LastCalibrationReloadNotice().find("cal.cube") != std::string::npos);
			Assert::IsFalse(adapter.LutReloadDue("luts/cal.cube", true, 100));

			pl_custom_lut lut{};
			const pl_hook* h = hook.Get();
			hook.SetLut(&lut);
			Assert::IsTrue(h->hook(nullptr, nullptr).output == PL_HOOK_SIG_NONE &&
				h->hook(h->priv, nullptr).output == PL_HOOK_SIG_NONE);
			Assert::AreEqual(0ull, hook.Failures());
			struct pl_tex_t tex{};
			pl_hook_params hp{};
			hp.tex = &tex;
			hp.get_tex = [](void*, int, int) -> pl_tex { return nullptr; };
			Assert::IsTrue(h->hook(h->priv, &hp).failed);
			Assert::AreEqual(1ull, hook.Failures());
			hp.dispatch = reinterpret_cast<pl_dispatch>(&hp);
			hp.get_tex = nullptr;
			Assert::IsTrue(h->hook(h->priv, &hp).failed);
			Assert::AreEqual(2ull, hook.Failures());
			std::string status = "Loaded";
			const CalibrationLutHost::TakeResult frame1 = adapter.TakeLut(
				&lut, CalibrationLutHost::FrameStageFacts("vp", "vp", false, true), "luts/cal.cube", status);
			Assert::IsTrue(frame1.vpStage);
			Assert::AreEqual(std::string("Active (VP stage): cal.cube"), status);
			const CalibrationLutHost::TakeResult cleared = adapter.TakeLut(
				nullptr, CalibrationLutHost::FrameStageFacts("vp", "vp", false, true), "luts/cal.cube", status);
			Assert::IsFalse(cleared.vpStage);
			Assert::IsTrue(adapter.Stage().Lut() == nullptr);

			std::atomic_bool active{ false };
			int suspended = 0;
			int resumed = 0;
			CalibrationLutHost::PatternLifecycle lc;
			lc.suspendDrive = [&suspended]() { ++suspended; return true; };
			lc.beginQueueGeneration = [](const char*) {};
			lc.notifyQueue = []() {};
			lc.resumeDrive = [&resumed]() { ++resumed; };
			lc.releasePatchFallback = []() {};
			Calibration::PatternRequest on;
			on.active = true;
			on.generation = 1;
			Assert::IsTrue(adapter.SetPatterns(on, active, lc));
			Assert::IsTrue(active.load());
			Assert::AreEqual(1, suspended);
			Calibration::PatternRequest off;
			off.active = false;
			off.generation = 2;
			Assert::IsTrue(adapter.SetPatterns(off, active, lc));
			Assert::IsFalse(active.load());
			Assert::AreEqual(1, resumed);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(HookAndHostReleaseNullptrAfterLive3dLutAndSlopeAllocationSurvivesDestroyedFirstDevice)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(HookAndHostReleaseNullptrAfterLive3dLutAndSlopeAllocationSurvivesDestroyedFirstDevice)
		{
			constexpr int kSide = 17;
			std::vector<float> lutData(static_cast<size_t>(kSide * kSide * kSide * 3), 0.0f);
			for (int b = 0; b < kSide; ++b)
				for (int g = 0; g < kSide; ++g)
					for (int r = 0; r < kSide; ++r)
					{
						const size_t idx = (static_cast<size_t>(b * kSide + g) * static_cast<size_t>(kSide) + static_cast<size_t>(r)) * 3u;
						lutData[idx + 0] = 0.10f + 0.50f * (static_cast<float>(r) / static_cast<float>(kSide - 1));
						lutData[idx + 1] = 0.10f + 0.50f * (static_cast<float>(g) / static_cast<float>(kSide - 1));
						lutData[idx + 2] = 0.10f + 0.50f * (static_cast<float>(b) / static_cast<float>(kSide - 1));
					}

			pl_custom_lut carryLut{};
			carryLut.signature = 0xCA110401ull;
			carryLut.size[0] = carryLut.size[1] = carryLut.size[2] = kSide;
			carryLut.data = lutData.data();
			Assert::IsTrue(ExtendedRange::LutCarryable(&carryLut), L"17^3 affine LUT must be carryable so slopeTex is allocated");

			const std::vector<int> codes = { 16, 64, 502, 940, 1000 };
			const ExtendedRangeGpuProbe::Planes planes = ExtendedRangeGpuProbe::Greys(codes, 32, 16);

			CalibrationLutHost::Adapter adapter;
			std::string status = "Loaded";
			const CalibrationLutHost::TakeResult taken = adapter.TakeLut(
				&carryLut, CalibrationLutHost::FrameStageFacts("vp", "vp", false, true), "luts/cal_uaf.cube", status);
			Assert::IsTrue(taken.vpStage, L"VP calibration LUT stage must take the carryable 3D LUT");

			struct ScopedRenderDevice
			{
				pl_log log = nullptr;
				pl_d3d11 d3d = nullptr;
				pl_renderer rr = nullptr;
				~ScopedRenderDevice() { Destroy(); }
				void Destroy()
				{
					if (rr) pl_renderer_destroy(&rr);
					if (d3d) pl_d3d11_destroy(&d3d);
					if (log) pl_log_destroy(&log);
				}
				bool Create()
				{
					pl_log_params lp{};
					lp.log_level = PL_LOG_WARN;
					log = pl_log_create(PL_API_VER, &lp);
					pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					dp.debug = false;
					d3d = pl_d3d11_create(log, &dp);
					if (!d3d) return false;
					rr = pl_renderer_create(log, d3d->gpu);
					return rr != nullptr;
				}
			};

			auto renderFrame = [&](ScopedRenderDevice& dev) -> std::vector<int>
			{
				OutputEncodingRepair::Hook repair;
				pl_color_repr target{};
				target.sys = PL_COLOR_SYSTEM_RGB;
				target.levels = PL_COLOR_LEVELS_LIMITED;
				target.bits.sample_depth = 10;
				target.bits.color_depth = 10;
				repair.SetTarget(target);

				const pl_hook* hook = adapter.HookForFrame();
				Assert::IsNotNull(hook, L"Adapter::HookForFrame must return live calibration LUT hook");
				ExtendedRangeGpuProbe::Case c;
				c.outputPrimaries = PL_COLOR_PRIM_BT_709;
				c.extraHooks = { hook };
				if (OutputEncodingRepair::Needed(c.extraHooks))
					c.firstHook = repair.Get();
				const ExtendedRangeGpuProbe::Result res = ExtendedRangeGpuProbe::Render(dev.d3d->gpu, dev.rr, planes, c);
				Assert::IsTrue(res.ok, L"Render with live 3D LUT + slope texture must succeed");
				return ExtendedRangeGpuProbe::Columns(res, static_cast<int>(codes.size()), 1.0);
			};

			std::vector<int> colsA;
			{
				ScopedRenderDevice devA;
				Assert::IsTrue(devA.Create(), L"Could not create Device A");
				colsA = renderFrame(devA);
				Assert::AreEqual(1ull, adapter.Stage().Applied());
				Assert::AreEqual(1ull, adapter.Stage().SlopeApplied(),
					L"OUT-T1-01 precondition: live 3D LUT state and slopeTex must be allocated on Device A");
			}
			// Device A is ALREADY destroyed (matching DisplaySession teardown order): ReleaseGpu(nullptr) must orphan
			// live state/slopeTex without touching the destroyed pl_gpu.
			adapter.ReleaseGpu(nullptr);

			{
				ScopedRenderDevice devB;
				Assert::IsTrue(devB.Create(), L"Could not create Device B");
				const std::vector<int> colsB = renderFrame(devB);
				Assert::AreEqual(2ull, adapter.Stage().Applied());
				Assert::AreEqual(2ull, adapter.Stage().SlopeApplied());
				Assert::AreEqual(colsA.size(), colsB.size());
				for (size_t i = 0; i < colsA.size(); ++i)
					Assert::IsTrue(std::abs(colsA[i] - colsB[i]) <= 1,
						L"Device B output after dead-GPU ReleaseGpu(nullptr) must match Device A within 1 code");
				adapter.ReleaseGpu(devB.d3d->gpu);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CalibrationLutStageSanitizesNanAndSignedInfPixelsToFiniteBlack)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CalibrationLutStageSanitizesNanAndSignedInfPixelsToFiniteBlack)
		{
			pl_log_params lp{};
			lp.log_level = PL_LOG_WARN;
			pl_log log = pl_log_create(PL_API_VER, &lp);
			pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
			dp.debug = false;
			pl_d3d11 d3d = pl_d3d11_create(log, &dp);
			Assert::IsNotNull(d3d, L"pl_d3d11_create failed");
			pl_gpu gpu = d3d->gpu;
			pl_dispatch dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
			const pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
				static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(fmt, L"RGBA32F format unavailable");

			constexpr int kSide = 17;
			std::vector<float> lutData(static_cast<size_t>(kSide * kSide * kSide * 3), 0.0f);
			for (int b = 0; b < kSide; ++b)
				for (int g = 0; g < kSide; ++g)
					for (int r = 0; r < kSide; ++r)
					{
						const size_t idx = (static_cast<size_t>(b * kSide + g) * static_cast<size_t>(kSide) + static_cast<size_t>(r)) * 3u;
						lutData[idx + 0] = 0.10f + 0.50f * (static_cast<float>(r) / static_cast<float>(kSide - 1));
						lutData[idx + 1] = 0.10f + 0.50f * (static_cast<float>(g) / static_cast<float>(kSide - 1));
						lutData[idx + 2] = 0.10f + 0.50f * (static_cast<float>(b) / static_cast<float>(kSide - 1));
					}

			pl_custom_lut carryLut{};
			carryLut.signature = 0xCA110501ull;
			carryLut.size[0] = carryLut.size[1] = carryLut.size[2] = kSide;
			carryLut.data = lutData.data();

			pl_custom_lut fallbackLut = carryLut;
			fallbackLut.signature = 0xCA110502ull;
			fallbackLut.shaper_in.m[0][0] = 1.0f;
			fallbackLut.shaper_in.m[1][1] = 1.0f;
			fallbackLut.shaper_in.m[2][2] = 1.0f;

			const float qnan = std::numeric_limits<float>::quiet_NaN();
			const float pinf = std::numeric_limits<float>::infinity();
			const float ninf = -std::numeric_limits<float>::infinity();
			const float srcPixels[4 * 4] = {
				qnan, pinf, ninf, 1.0f,
				pinf, pinf, pinf, 1.0f,
				ninf, ninf, ninf, 1.0f,
				0.5f, 0.5f, 0.5f, 1.0f,
			};
			pl_tex_params tp{};
			tp.w = 4; tp.h = 1; tp.format = fmt;
			tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
			tp.initial_data = srcPixels;
			pl_tex inTex = pl_tex_create(gpu, &tp);
			tp.initial_data = nullptr;
			pl_tex outTex = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(inTex);
			Assert::IsNotNull(outTex);

			CalibrationLutStage::Hook hook;
			for (const pl_custom_lut* activeLut : { &carryLut, &fallbackLut })
			{
				hook.SetLut(activeLut);
				pl_hook_params hp{};
				hp.gpu = gpu;
				hp.dispatch = dispatch;
				hp.tex = inTex;
				hp.components = 4;
				hp.rect = { 0.0f, 0.0f, 4.0f, 1.0f };
				hp.priv = const_cast<void*>(static_cast<const void*>(outTex));
				hp.get_tex = [](void* priv, int, int) -> pl_tex { return static_cast<pl_tex>(priv); };
				const pl_hook* h = hook.Get();
				const pl_hook_res res = h->hook(h->priv, &hp);
				Assert::IsFalse(res.failed, L"CalibrationLutStage hook failed");
				Assert::IsTrue(res.output == PL_HOOK_SIG_TEX && res.tex == outTex);

				float dst[4 * 4]{};
				pl_tex_transfer_params dl{};
				dl.tex = outTex; dl.ptr = dst;
				Assert::IsTrue(pl_tex_download(gpu, &dl), L"pl_tex_download failed");
				for (int px = 0; px < 3; ++px)
					for (int c = 0; c < 3; ++c)
					{
						Assert::IsTrue(std::isfinite(dst[px * 4 + c]), L"non-finite output leaked from CalibrationLutStage");
						Assert::IsTrue(std::fabs(dst[px * 4 + c] - 0.10f) <= 1e-3f, L"sanitized pixel must map to lut(0.0) = 0.10");
					}
				for (int c = 0; c < 3; ++c)
					Assert::IsTrue(std::fabs(dst[3 * 4 + c] - 0.35f) <= 1e-3f, L"finite control pixel must map to lut(0.5) = 0.35");
				if (activeLut == &carryLut)
					Assert::AreEqual(1ull, hook.SlopeApplied(), L"carryLut must execute the slope path");
				else
					Assert::AreEqual(1ull, hook.SlopeFallbacks(), L"fallbackLut must execute the slope-1 fallback path");
			}
			hook.Release(gpu);
			pl_tex_destroy(gpu, &outTex);
			pl_tex_destroy(gpu, &inTex);
			pl_dispatch_destroy(&dispatch);
			pl_d3d11_destroy(&d3d);
			pl_log_destroy(&log);
		}
	};
}
