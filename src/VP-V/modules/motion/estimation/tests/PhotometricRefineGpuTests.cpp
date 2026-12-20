// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// GPU form of the direct photometric refinement (doc 103 s5 R3-GPU stage 1): every call of the CPU reference's cases
// (PhotometricRefineTests.cpp, same scenes) is run on the CPU and on the GPU and compared - model within 1e-4 engine px
// at the picture corners / centre, identical status, candidates and pixels, gain / offset within 1e-4 - and each GPU
// call is repeated and must be byte-equal. The device is the DXGI adapter whose description contains VP_TEST_ADAPTER
// (for example NVIDIA), else WARP. GpuCostLine (VP_R3_GPU_COST=1) logs the cost at Q / H / F for 1080 and 4K and gates
// each form's accuracy in SOURCE px (<= 0.02 at 1080, <= 0.04 at 4K; at least one form per resolution must pass).
#include "pch.h"
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefine.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricRefineGpu.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include "PhotometricRefineScenes.h"
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include "CppUnitTest.h"
#include <d3d11.h>
#include <dxgi.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using namespace CameraModel;
		using namespace R3Scenes;
		using Microsoft::WRL::ComPtr;

		void GLog(const char* text)
		{
			Logger::WriteMessage(text);
		}

		struct Rig
		{
			ComPtr<ID3D11Device> device;
			ComPtr<ID3D11DeviceContext> context;
			std::string adapter;
			std::string error;
			RefineUploadInput input;
		};

		// One device per test process: VP_TEST_ADAPTER selects an adapter by description substring (case-insensitive);
		// unset = WARP. A named adapter that is not present is an error (never a silent WARP run).
		// The rig is released by the class cleanup (ReleaseRig), never by a static destructor: that runs at DLL unload
		// under the loader lock, where a hardware driver's device teardown waits on its own threads (vstest hung on NVIDIA).
		std::unique_ptr<Rig>& RigSlot()
		{
			static std::unique_ptr<Rig> rig;
			return rig;
		}

		Rig& TheRig()
		{
			std::unique_ptr<Rig>& rig = RigSlot();
			if (rig)
				return *rig;
			rig.reset(new Rig());
			const std::string want = EnvText("VP_TEST_ADAPTER");
			const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			HRESULT hr = E_FAIL;
			if (!want.empty())
			{
				std::string lw = want;
				for (char& c : lw) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				ComPtr<IDXGIFactory1> factory;
				if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.GetAddressOf()))))
				{
					ComPtr<IDXGIAdapter1> ad;
					for (UINT i = 0; factory->EnumAdapters1(i, ad.ReleaseAndGetAddressOf()) == S_OK; ++i)
					{
						DXGI_ADAPTER_DESC1 d = {};
						ad->GetDesc1(&d);
						std::string name;
						for (const wchar_t* p = d.Description; *p; ++p)
							name += (*p < 128) ? static_cast<char>(*p) : '?';
						std::string ln = name;
						for (char& c : ln) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
						if (ln.find(lw) == std::string::npos)
							continue;
						hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &rig->device, nullptr, &rig->context);
						if (FAILED(hr))
							hr = D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels + 1, 1, D3D11_SDK_VERSION, &rig->device, nullptr, &rig->context);
						rig->adapter = name;
						break;
					}
				}
				if (FAILED(hr))
					rig->error = "adapter '" + want + "' not found or no device";
			}
			else
			{
				std::string devName;
				hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(0, levels, 2, &rig->device, nullptr, &rig->context, &devName);
				if (FAILED(hr))
					hr = ExtendedRangeGpuProbe::CreateTestD3d11Device(0, levels + 1, 1, &rig->device, nullptr, &rig->context, &devName);
				rig->adapter = devName.empty() ? "WARP" : devName;
				if (FAILED(hr))
					rig->error = "no D3D11 device (" + rig->adapter + ")";
			}
			if (SUCCEEDED(hr))
			{
				std::string why;
				if (!rig->input.Init(rig->device.Get(), &why))
					rig->error = why;
			}
			return *rig;
		}

		Rig& RequireRig()
		{
			Rig& g = TheRig();
			if (!g.error.empty())
			{
				const std::string m = "GPU rig: " + g.error + "\n";
				GLog(m.c_str());
			}
			Assert::IsTrue(g.error.empty(), L"no test device");
			return g;
		}

		// Equivalence record of one test.
		struct Eq
		{
			int calls = 0, gpuCalls = 0;
			double maxModel = 0, maxGain = 0, maxOffset = 0, maxResRel = 0, maxSigmaRel = 0;
		};

		bool SameBytes(const RefineResult& a, const RefineResult& b)
		{
			return std::memcmp(a.model.h, b.model.h, sizeof(a.model.h)) == 0 && a.model.type == b.model.type && a.status == b.status
				&& std::memcmp(&a.gain, &b.gain, sizeof(double)) == 0 && std::memcmp(&a.offset, &b.offset, sizeof(double)) == 0
				&& std::memcmp(&a.residualBefore, &b.residualBefore, sizeof(double)) == 0 && std::memcmp(&a.residualAfter, &b.residualAfter, sizeof(double)) == 0
				&& std::memcmp(&a.robustSigma, &b.robustSigma, sizeof(double)) == 0 && std::memcmp(&a.correctionPx, &b.correctionPx, sizeof(double)) == 0
				&& std::memcmp(&a.lastStepPx, &b.lastStepPx, sizeof(double)) == 0 && a.iterations == b.iterations && a.candidates == b.candidates
				&& a.pixels == b.pixels && a.maskUsed == b.maskUsed;
		}

		// One call on both: returns the GPU result (asserted equivalent to the CPU's; the GPU repeat byte-equal).
		RefineResult Both(Eq& eq, const char* name, const Params& model, const LumaPairView& view, const Rect& pic, const InlierMask& mask,
			const RefineOptions& o, RefineResult* cpuOut = nullptr)
		{
			Rig& g = RequireRig();
			const RefineResult rc = PhotometricRefine(model, view, pic, mask, o);
			PhotometricRefinerGpu gpu(o);
			std::string why;
			const bool init = gpu.Init(g.device.Get(), &why);
			if (!init)
			{
				const std::string m = std::string("GPU refiner unavailable: ") + why + "\n";
				GLog(m.c_str());
			}
			Assert::IsTrue(init, L"GPU refiner did not initialise");
			RefineGpuLuma gl;
			g.input.Set(view);
			if (!g.input.Prepare(g.context.Get(), &gl, &why))
				gl = RefineGpuLuma();
			const RefineResult r1 = gpu.Refine(g.context.Get(), model, gl, pic, mask);
			const RefineResult r2 = gpu.Refine(g.context.Get(), model, gl, pic, mask);
			++eq.calls;
			const double s = view.sourcePxPerPixel > 0 ? view.sourcePxPerPixel : 1.0;
			const double diag = std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
			const double dModel = pic.Empty() ? 0.0 : MaxCornerDifference(r1.model, rc.model, pic) * diag / s;
			const double dGain = std::fabs(r1.gain - rc.gain), dOffset = std::fabs(r1.offset - rc.offset);
			const double resRel = std::fabs(r1.residualAfter - rc.residualAfter) / (std::max)(1e-12, std::fabs(rc.residualAfter));
			if (r1.status != rc.status || dModel > 1e-4 || dGain > 1e-4 || dOffset > 1e-4 || r1.candidates != rc.candidates || r1.pixels != rc.pixels)
			{
				// Diagnostics: final sigma and step, and the final translation over s (an integer t/s puts whole sample
				// columns / rows exactly on the bicubic bound, where a rounding-level model difference flips the valid set).
				char msg[768];
				std::snprintf(msg, sizeof(msg), "MISMATCH %s: cpu %s / gpu %s, model %.3g engine px, gain %.3g, offset %.3g, cand %u/%u, px %u/%u, it %d/%d, "
					"cost %.9g/%.9g -> %.9g/%.9g, sigma %.12g/%.12g, step %.6g/%.6g, t/s cpu %.15g %.15g gpu %.15g %.15g, error '%s'\n", name,
					RefineStatusText(rc.status), RefineStatusText(r1.status), dModel, dGain, dOffset,
					rc.candidates, r1.candidates, rc.pixels, r1.pixels, rc.iterations, r1.iterations, rc.residualBefore, r1.residualBefore, rc.residualAfter,
					r1.residualAfter, rc.robustSigma, r1.robustSigma, rc.lastStepPx, r1.lastStepPx, rc.model.h[2] / s, rc.model.h[5] / s,
					r1.model.h[2] / s, r1.model.h[5] / s, gpu.LastError().c_str());
				GLog(msg);
				// Conditioning probe: the CPU reference against itself with the start nudged by a rounding-level amount.
				for (int pk = 0; pk < 2; ++pk)
				{
					Params nudged = model;
					nudged.h[2] += (pk == 0 ? 1e-9 : 1e-7) * s;
					const RefineResult rn = PhotometricRefine(nudged, view, pic, mask, o);
					char m2[400];
					std::snprintf(m2, sizeof(m2), "  cpu self-probe start +%g engine px: model %.3g engine px, gain %.3g, offset %.3g, sigma %.12g, it %d\n",
						pk == 0 ? 1e-9 : 1e-7, pic.Empty() ? 0.0 : MaxCornerDifference(rn.model, rc.model, pic) * diag / s, std::fabs(rn.gain - rc.gain),
						std::fabs(rn.offset - rc.offset), rn.robustSigma, rn.iterations);
					GLog(m2);
				}
			}
			Assert::IsTrue(r1.status == rc.status, L"GPU status differs from the CPU reference");
			Assert::AreEqual(rc.candidates, r1.candidates, L"candidates differ");
			Assert::AreEqual(rc.pixels, r1.pixels, L"pixels differ");
			Assert::IsTrue(r1.maskUsed == rc.maskUsed, L"maskUsed differs");
			Assert::IsTrue(r1.model.type == rc.model.type, L"model type differs");
			Assert::IsTrue(dModel <= 1e-4, L"GPU model differs from the CPU reference by more than 1e-4 engine px");
			Assert::IsTrue(dGain <= 1e-4 && dOffset <= 1e-4, L"GPU gain / offset differ by more than 1e-4");
			Assert::IsTrue(SameBytes(r1, r2), L"GPU repeat not byte-equal");
			eq.maxModel = (std::max)(eq.maxModel, dModel);
			eq.maxGain = (std::max)(eq.maxGain, dGain);
			eq.maxOffset = (std::max)(eq.maxOffset, dOffset);
			if (rc.status == RefineStatus::Refined || RefineFellBack(rc.status))
			{
				eq.maxResRel = (std::max)(eq.maxResRel, resRel);
				eq.maxSigmaRel = (std::max)(eq.maxSigmaRel, std::fabs(r1.robustSigma - rc.robustSigma) / (std::max)(1e-12, rc.robustSigma));
				++eq.gpuCalls;
			}
			if (cpuOut)
				*cpuOut = rc;
			return r1;
		}

		void Report(const char* name, const Eq& eq)
		{
			char msg[400];
			std::snprintf(msg, sizeof(msg), "gpu eq %s [%s]: %d calls (%d through the kernels), max model diff %.3g engine px, gain %.3g, offset %.3g, cost rel %.3g, sigma rel %.3g\n",
				name, TheRig().adapter.c_str(), eq.calls, eq.gpuCalls, eq.maxModel, eq.maxGain, eq.maxOffset, eq.maxResRel, eq.maxSigmaRel);
			GLog(msg);
		}

		void Pan(Eq& eq, const char* name, int frameW, int frameH, double s, double tx, double ty, double errX, double errY, int pairs, uint64_t seed)
		{
			const int w = (frameW + static_cast<int>(s) - 1) / static_cast<int>(s), h = (frameH + static_cast<int>(s) - 1) / static_cast<int>(s);
			const std::vector<Wave> waves = MakeWaves(seed, s, 90.0);
			const Rect pic = Pic(frameW, frameH);
			double sumErrX = 0.0, sumErrY = 0.0, maxAbs = 0.0;
			for (int k = 0; k < pairs; ++k)
			{
				std::vector<Layer> la(1, Shifted(waves, k * tx, k * ty));
				std::vector<Layer> lb(1, Shifted(waves, (k + 1) * tx, (k + 1) * ty));
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, la, 1.0, 0.0, seed * 31 + 2 * k, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, lb, 1.0, 0.0, seed * 31 + 2 * k + 1, 1.0));
				const RefineResult r = Both(eq, name, Translation(tx + errX, ty + errY), View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
				Assert::IsTrue(r.status == RefineStatus::Refined, L"GPU pan pair must refine");
				Assert::IsTrue(r.residualAfter < r.residualBefore, L"GPU pan must lower photometric residual");
				const double ex = r.model.h[2] - tx;
				const double ey = r.model.h[5] - ty;
				sumErrX += ex;
				sumErrY += ey;
				maxAbs = (std::max)(maxAbs, std::hypot(ex, ey));
			}
			const double biasBar = (s >= 4.0) ? 0.04 : 0.02;
			const double maxBar = (s >= 4.0) ? 0.10 : 0.05;
			Assert::AreEqual(pairs, eq.gpuCalls, L"every GPU pan pair must execute through the GPU kernels");
			Assert::IsTrue(std::fabs(sumErrX / pairs) <= biasBar && std::fabs(sumErrY / pairs) <= biasBar,
				L"GPU pan mean bias above ground-truth bar");
			Assert::IsTrue(maxAbs <= maxBar, L"GPU pan max per-pair error above ground-truth bar");
			Assert::IsTrue(std::hypot(errX, errY) > maxAbs, L"negative control: initial perturbation must exceed recovered error");
		}

		std::vector<uint16_t> To10(const std::vector<double>& v)
		{
			std::vector<uint16_t> o(v.size());
			for (size_t k = 0; k < v.size(); ++k)
				o[k] = static_cast<uint16_t>((std::min)(1023.0, (std::max)(0.0, std::floor(v[k] * (1023.0 / 255.0) + 0.5))));
			return o;
		}

		LumaPairView View16(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b, int w, int h, double s, double codeScale)
		{
			LumaPairView v;
			v.from.data16 = a.data();
			v.to.data16 = b.data();
			v.from.width = v.to.width = w;
			v.from.height = v.to.height = h;
			v.from.stride = v.to.stride = w;
			v.sourcePxPerPixel = s;
			v.codeScale = codeScale;
			return v;
		}
	}

	TEST_CLASS(PhotometricRefineGpuTests)
	{
	public:
		TEST_CLASS_CLEANUP(ReleaseRig)
		{
			std::unique_ptr<Rig>& rig = RigSlot();
			if (rig && rig->context)
			{
				rig->context->ClearState();
				rig->context->Flush();
			}
			rig.reset();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuPan1080Half)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuPan1080Half)
		{
			Eq eq;
			Pan(eq, "1080 pan", 1920, 1080, 2.0, 2.5, 0.0, 0.8, -0.5, 8, 11);
			Report("1080 pan", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuPan4KQuarter)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuPan4KQuarter)
		{
			Eq eq;
			Pan(eq, "4K pan", 3840, 2160, 4.0, 5.0, 0.0, 1.7, 0.6, 8, 12);
			Report("4K pan", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuDiagonalPan)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuDiagonalPan)
		{
			Eq eq;
			Pan(eq, "diagonal pan", 1920, 1080, 2.0, 2.5, 1.5, -0.7, 0.6, 6, 13);
			Report("diagonal pan", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuFadePan)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuFadePan)
		{
			const int w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> waves = MakeWaves(21, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 1, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 0.8, 10.0, 2, 1.0));
			Eq eq;
			const RefineResult r = Both(eq, "fade", Translation(tx + 0.8, -0.4), View8(A, B, w, h, s), Pic(1920, 1080), InlierMask(), RefineOptions());
			Assert::IsTrue(r.status == RefineStatus::Refined);
			Assert::IsTrue(std::fabs(r.model.h[2] - tx) <= 0.02 && std::fabs(r.model.h[5]) <= 0.02, L"GPU fade pan translation off ground truth");
			Assert::IsTrue(std::fabs(r.gain - 0.8) < 0.01, L"GPU fade gain off ground truth");
			Assert::IsTrue(std::fabs(r.offset - 10.0) < 1.5, L"GPU fade offset off ground truth");
			Assert::IsTrue(r.residualAfter < r.residualBefore, L"GPU fade must reduce residual");
			Report("fade", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuMoverMaskedAndUnmasked)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuMoverMaskedAndUnmasked)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> bg = MakeWaves(31, s, 90.0);
			const std::vector<Wave> fg = MakeWaves(32, s, 100.0);
			const double l = 700, t = 300, rw = 640, rh = 380, mx = 14, my = -9;
			std::vector<Layer> la(1, Shifted(bg, 0, 0)), lb(1, Shifted(bg, tx, 0));
			Layer ma = Shifted(fg, 0, 0);
			ma.clip = true; ma.l = l; ma.t = t; ma.r = l + rw; ma.b = t + rh;
			Layer mb = Shifted(fg, mx, my);
			mb.clip = true; mb.l = l + mx; mb.t = t + my; mb.r = l + rw + mx; mb.b = t + rh + my;
			la.push_back(ma);
			lb.push_back(mb);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, la, 1.0, 0.0, 3, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, lb, 1.0, 0.0, 4, 1.0));
			BlockData blocks;
			blocks.blockSize = 32;
			blocks.gridW = (frameW + 31) / 32;
			blocks.gridH = (frameH + 31) / 32;
			blocks.label.assign(static_cast<size_t>(blocks.gridW) * blocks.gridH, static_cast<uint8_t>(Label::Camera));
			blocks.excluded.assign(blocks.label.size(), 0);
			const double ul = (std::min)(l, l + mx) - 4, ut = (std::min)(t, t + my) - 4, ur = (std::max)(l + rw, l + rw + mx) + 4, ub = (std::max)(t + rh, t + rh + my) + 4;
			for (int by = 0; by < blocks.gridH; ++by)
				for (int bx = 0; bx < blocks.gridW; ++bx)
				{
					const double x0 = bx * 32.0, y0 = by * 32.0;
					if (x0 + 32 > ul && x0 < ur && y0 + 32 > ut && y0 < ub)
						blocks.label[static_cast<size_t>(by) * blocks.gridW + bx] = static_cast<uint8_t>(Label::Object);
				}
			// An excluded (bar / text-guard) row as well, so the GPU's excluded lookup is exercised.
			for (int bx = 0; bx < blocks.gridW; ++bx)
				blocks.excluded[static_cast<size_t>(2) * blocks.gridW + bx] = 1;
			Eq eq;
			const RefineResult masked = Both(eq, "mover masked", Translation(tx + 0.8, 0.5), View8(A, B, w, h, s), Pic(frameW, frameH), MaskOf(blocks), RefineOptions());
			const RefineResult unmasked = Both(eq, "mover unmasked", Translation(tx + 0.8, 0.5), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), RefineOptions());
			Assert::IsTrue(masked.maskUsed && !unmasked.maskUsed);
			Report("mover", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuSimilarityAndAffine)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuSimilarityAndAffine)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0;
			const Rect pic = Pic(frameW, frameH);
			Params truth;
			truth.type = ModelType::Similarity;
			const double zc = 1.002 * std::cos(0.001), zs = 1.002 * std::sin(0.001);
			truth.h[0] = zc; truth.h[1] = -zs; truth.h[2] = 2.5;
			truth.h[3] = zs; truth.h[4] = zc; truth.h[5] = -1.0;
			bool ok = false;
			const Params inv = Invert(truth, &ok);
			Assert::IsTrue(ok);
			const std::vector<Wave> waves = MakeWaves(41, s, 90.0);
			const double C[2] = { pic.CentreX(), pic.CentreY() };
			Layer lb;
			lb.waves = &waves;
			lb.m[0] = inv.h[0]; lb.m[1] = inv.h[1]; lb.m[2] = inv.h[3]; lb.m[3] = inv.h[4];
			lb.c[0] = inv.h[2] + C[0] - (inv.h[0] * C[0] + inv.h[1] * C[1]);
			lb.c[1] = inv.h[5] + C[1] - (inv.h[3] * C[0] + inv.h[4] * C[1]);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 5, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, lb), 1.0, 0.0, 6, 1.0));
			Params start = truth;
			start.h[2] += 0.7;
			start.h[5] -= 0.4;
			start.h[0] -= 0.0002;
			start.h[4] -= 0.0002;
			Params startAff = start;
			startAff.type = ModelType::Affine;
			Params startHom = start;
			startHom.type = ModelType::Homography;
			startHom.h[6] = 1e-7;
			Eq eq;
			Both(eq, "similarity", start, View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
			Both(eq, "affine", startAff, View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
			Both(eq, "homography", startHom, View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
			RefineOptions bil;
			bil.interp = RefineInterp::Bilinear;
			Both(eq, "similarity bilinear", start, View8(A, B, w, h, s), pic, InlierMask(), bil);
			Report("similarity / affine", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuFlatFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuFlatFrame)
		{
			const int w = 960, h = 540;
			const double s = 2.0;
			const std::vector<Wave> waves = MakeWaves(51, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 7, 1.0));
			const std::vector<uint8_t> flat(static_cast<size_t>(w) * h, 128);
			const Params start = Translation(2.9, -0.3);
			Eq eq;
			const RefineResult r1 = Both(eq, "flat r1", start, View8(A, flat, w, h, s), Pic(1920, 1080), InlierMask(), RefineOptions());
			Assert::IsTrue(std::memcmp(r1.model.h, start.h, sizeof(start.h)) == 0);
			RefineOptions o;
			o.fadeTerms = false;
			o.translationOnly = true;
			o.maxCorrectionLumaPx = 1000.0;
			const RefineResult r2 = Both(eq, "flat r2", start, View8(A, flat, w, h, s), Pic(1920, 1080), InlierMask(), o);
			Assert::IsTrue(r2.status == RefineStatus::FellBackNoImprovement);
			// The flat frame as the template: too few gradient pixels.
			Both(eq, "flat template", start, View8(flat, A, w, h, s), Pic(1920, 1080), InlierMask(), RefineOptions());
			Report("flat", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuTooFarSkipsAndCounters)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuTooFarSkipsAndCounters)
		{
			const int frameW = 1920, frameH = 1080, w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> waves = MakeWaves(61, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 8, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 9, 1.0));
			const std::vector<uint8_t> flat(static_cast<size_t>(w) * h, 128);
			const Params start = Translation(tx + 0.8, 0.0);
			Eq eq;
			RefineOptions tight;
			tight.maxCorrectionLumaPx = 0.05;
			Assert::IsTrue(Both(eq, "too far", start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), tight).status == RefineStatus::FellBackTooFar);
			Both(eq, "good", start, View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), RefineOptions());
			Both(eq, "no luma", start, LumaPairView(), Pic(frameW, frameH), InlierMask(), RefineOptions());
			LumaPairView mismatched = View8(A, B, w, h, s);
			mismatched.to.width = w - 1;
			Both(eq, "mismatched", start, mismatched, Pic(frameW, frameH), InlierMask(), RefineOptions());
			Both(eq, "model none", Params(), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), RefineOptions());
			Both(eq, "flat", start, View8(A, flat, w, h, s), Pic(frameW, frameH), InlierMask(), RefineOptions());
			Both(eq, "picture too large", start, View8(A, B, w, h, s), Pic(3840, 2160), InlierMask(), RefineOptions());

			// Counters on one GPU refiner, as the CPU test: 1 refined, 1 fell back, 3 no luma, 1 other.
			Rig& g = RequireRig();
			PhotometricRefinerGpu gpu;
			std::string why;
			Assert::IsTrue(gpu.Init(g.device.Get(), &why));
			RefineGpuLuma ab, af;
			g.input.Set(View8(A, B, w, h, s));
			Assert::IsTrue(g.input.Prepare(g.context.Get(), &ab, &why));
			Assert::IsTrue(gpu.Refine(g.context.Get(), start, ab, Pic(frameW, frameH), InlierMask()).status == RefineStatus::Refined);
			Assert::IsTrue(gpu.Refine(g.context.Get(), start, RefineGpuLuma(), Pic(frameW, frameH), InlierMask()).status == RefineStatus::SkippedNoLuma);
			Assert::IsTrue(gpu.Refine(g.context.Get(), Params(), ab, Pic(frameW, frameH), InlierMask()).status == RefineStatus::SkippedModel);
			Assert::IsTrue(gpu.Refine(g.context.Get(), start, ab, Pic(3840, 2160), InlierMask()).status == RefineStatus::SkippedNoLuma);
			Assert::IsTrue(gpu.LastFailure() == RefineGpuFailure::None, L"an input skip is not a GPU failure");
			Assert::IsTrue(gpu.Refine(nullptr, start, ab, Pic(frameW, frameH), InlierMask()).status == RefineStatus::SkippedNoLuma);
			Assert::IsTrue(gpu.LastFailure() == RefineGpuFailure::Unavailable, L"no context must count as a GPU failure (visible fallback)");
			g.input.Set(View8(A, flat, w, h, s));
			Assert::IsTrue(g.input.Prepare(g.context.Get(), &af, &why));
			Assert::IsTrue(RefineFellBack(gpu.Refine(g.context.Get(), start, af, Pic(frameW, frameH), InlierMask()).status));
			const RefineCounters& c = gpu.Counters();
			Assert::AreEqual(static_cast<uint64_t>(1), c.refined);
			Assert::AreEqual(static_cast<uint64_t>(1), c.fellBack);
			Assert::AreEqual(static_cast<uint64_t>(3), c.skippedNoLuma);
			Assert::AreEqual(static_cast<uint64_t>(1), c.skippedOther);
			// GPU-side failures counted apart from SkippedNoLuma: only the null-context call.
			const RefineGpuFailureCounters& f = gpu.Failures();
			Assert::AreEqual(static_cast<uint64_t>(1), f.Of(RefineGpuFailure::Unavailable));
			Assert::AreEqual(static_cast<uint64_t>(0), f.Of(RefineGpuFailure::Limit) + f.Of(RefineGpuFailure::Ensure) + f.Of(RefineGpuFailure::Readback));
			Assert::AreEqual(static_cast<uint64_t>(0), f.droppedPending);
			Report("too far / skips", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuDeterministicAndAsync)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuDeterministicAndAsync)
		{
			const int w = 960, h = 540;
			const double s = 2.0, tx = 2.5;
			const std::vector<Wave> waves = MakeWaves(71, s, 90.0);
			const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 10, 1.0));
			const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0.5)), 0.9, 5.0, 11, 1.0));
			Params start;
			start.type = ModelType::Similarity;
			start.h[2] = tx + 0.6;
			start.h[5] = 0.1;
			Eq eq;
			const RefineResult r1 = Both(eq, "deterministic", start, View8(A, B, w, h, s), Pic(1920, 1080), InlierMask(), RefineOptions());
			Assert::IsTrue(r1.status == RefineStatus::Refined);
			// A fresh refiner, polled asynchronously (Collect without waiting until it is ready), gives the same bytes.
			Rig& g = RequireRig();
			PhotometricRefinerGpu gpu;
			std::string why;
			Assert::IsTrue(gpu.Init(g.device.Get(), &why));
			RefineGpuLuma gl;
			g.input.Set(View8(A, B, w, h, s));
			Assert::IsTrue(g.input.Prepare(g.context.Get(), &gl, &why));
			Assert::IsTrue(gpu.Submit(g.context.Get(), start, gl, Pic(1920, 1080), InlierMask()));
			RefineResult r2;
			int polls = 0;
			while (!gpu.Collect(g.context.Get(), false, &r2))
				++polls;
			Assert::IsTrue(SameBytes(r1, r2), L"async collect differs");
			char msg[96];
			std::snprintf(msg, sizeof(msg), "async: %d polls before the result\n", polls);
			GLog(msg);
			Report("deterministic", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCostLineCases)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCostLineCases)
		{
			// The CPU CostLine's three cases (1080 half 8-bit, 4K quarter 8-bit, 4K half R16 = the non-unit code path).
			struct Case { const char* name; int frameW, frameH; double s; bool r16; };
			const Case cases[3] = { { "1080 half 8-bit", 1920, 1080, 2.0, false }, { "4K quarter 8-bit", 3840, 2160, 4.0, false }, { "4K half R16", 3840, 2160, 2.0, true } };
			Eq eq;
			for (int ci = 0; ci < 3; ++ci)
			{
				const Case& cs = cases[ci];
				const int si = static_cast<int>(cs.s);
				const int w = (cs.frameW + si - 1) / si, h = (cs.frameH + si - 1) / si;
				const double tx = 1.25 * cs.s;
				const std::vector<Wave> waves = MakeWaves(81 + ci, cs.s, 90.0);
				const std::vector<double> Ad = RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 12, 1.0);
				const std::vector<double> Bd = RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 13, 1.0);
				const std::vector<uint8_t> A8 = To8(Ad), B8 = To8(Bd);
				const std::vector<uint16_t> A16 = To16(Ad), B16 = To16(Bd);
				const LumaPairView v = cs.r16 ? View16(A16, B16, w, h, cs.s, 255.0 / 65535.0) : View8(A8, B8, w, h, cs.s);
				const RefineResult r = Both(eq, cs.name, Translation(tx + 0.4 * cs.s, 0.0), v, Pic(cs.frameW, cs.frameH), InlierMask(), RefineOptions());
				Assert::IsTrue(r.status == RefineStatus::Refined);
			}
			Report("cost-line cases", eq);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuRealTextureKnownShift)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuRealTextureKnownShift)
		{
			// The CPU test's real-texture pairs (VP_R3_REAL_GRAY / _W / _H) at s = 1, 2 and 4.
			const std::string path = EnvText("VP_R3_REAL_GRAY");
			const int fullW = std::atoi(EnvText("VP_R3_REAL_W").c_str()), fullH = std::atoi(EnvText("VP_R3_REAL_H").c_str());
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, "GpuRealTextureKnownShift",
				!path.empty() && fullW > 0 && fullH > 0, "VP_R3_REAL_GRAY / _W / _H not set"))
				return;
			std::vector<uint8_t> full(static_cast<size_t>(fullW) * fullH);
			{
				std::ifstream in(path, std::ios::binary);
				Assert::IsTrue(static_cast<bool>(in), L"real texture file not readable");
				in.read(reinterpret_cast<char*>(full.data()), static_cast<std::streamsize>(full.size()));
				Assert::IsTrue(in.gcount() == static_cast<std::streamsize>(full.size()), L"real texture file shorter than W x H");
			}
			const int margin = 16;
			const int shifts[6][2] = { { 3, 1 }, { 5, -2 }, { 7, 3 }, { -2, 5 }, { 1, -3 }, { 6, 2 } };
			const int scales[3] = { 1, 2, 4 };
			for (int si = 0; si < 3; ++si)
			{
				const int s = scales[si];
				const int cw = (fullW - 2 * margin) / s * s, ch = (fullH - 2 * margin) / s * s;
				const Rect pic = Pic(cw, ch);
				Eq eq;
				int refined = 0;
				for (int k = 0; k < 6; ++k)
				{
					const int sx = shifts[k][0], sy = shifts[k][1];
					const std::vector<uint8_t> A = BoxCrop(full, fullW, margin, margin, cw, ch, s, 900 + 2 * k, 1.0);
					const std::vector<uint8_t> B = BoxCrop(full, fullW, margin - sx, margin - sy, cw, ch, s, 901 + 2 * k, 1.0);
					const RefineResult r = Both(eq, "real texture", Translation(sx + 0.4 * s, sy - 0.3 * s), View8(A, B, cw / s, ch / s, s), pic, InlierMask(), RefineOptions());
					if (r.status == RefineStatus::Refined)
						++refined;
				}
				char name[96];
				std::snprintf(name, sizeof(name), "real texture %dx%d s %d (refined %d/6)", fullW, fullH, s, refined);
				Report(name, eq);
				Assert::AreEqual(6, refined, L"all 6 real-texture shifts must refine on GPU");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCostLine)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCostLine)
		{
			// Q / H / F for 1080 and 4K: Q = quarter 8-bit (s 4), H = HalfLuma8 (s 2), F = full-resolution 10-bit codes as R16
			// (the AnalysisLumaSource upload, codeScale 255 / 1023, s 1). Input path: CPU upload. Per call: wall ms (Submit to
			// the collected result), GPU ms (timestamps), upload ms (UpdateSubresource CPU time + the copy until the GPU is
			// idle), pixels, iterations; QUALITY 2 band: ns per unit (one candidate pixel, or one sampled pixel-iteration
			// counted as 16 taps) must lie in a sane GPU band. Opt-in (VP_TEST_BENCH=1 and VP_R3_GPU_COST=1): timing belongs under GPU-QUIET.
			const bool optedIn = HardwarePrerequisites::BenchOptedIn() || EnvText("VP_R3_GPU_COST") == "1";
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench, "GpuCostLine",
				optedIn, "VP_TEST_BENCH=1 or VP_R3_GPU_COST=1 not set"))
				return;
			Rig& g = RequireRig();
			struct Case { const char* name; int frameW, frameH; int s; bool full10; };
			const Case cases[6] = { { "1080 Q", 1920, 1080, 4, false }, { "1080 H", 1920, 1080, 2, false }, { "1080 F", 1920, 1080, 1, true },
				{ "4K Q", 3840, 2160, 4, false }, { "4K H", 3840, 2160, 2, false }, { "4K F", 3840, 2160, 1, true } };
			bool formPass[6] = {};
			double formErr[6] = {}, formGpuMs[6] = {};
			for (int ci = 0; ci < 6; ++ci)
			{
				const Case& cs = cases[ci];
				const int w = (cs.frameW + cs.s - 1) / cs.s, h = (cs.frameH + cs.s - 1) / cs.s;
				const double s = cs.s, tx = 1.25 * s;
				const std::vector<Wave> waves = MakeWaves(181 + ci, s, 90.0);
				const std::vector<double> Ad = RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 112, 1.0);
				const std::vector<double> Bd = RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 113, 1.0);
				const std::vector<uint8_t> A8 = To8(Ad), B8 = To8(Bd);
				const std::vector<uint16_t> A10 = To10(Ad), B10 = To10(Bd);
				const LumaPairView v = cs.full10 ? View16(A10, B10, w, h, s, 255.0 / 1023.0) : View8(A8, B8, w, h, s);
				PhotometricRefinerGpu gpu;
				std::string why;
				Assert::IsTrue(gpu.Init(g.device.Get(), &why));
				gpu.EnableTiming(true);
				ComPtr<ID3D11Query> idle;
				D3D11_QUERY_DESC qd = {};
				qd.Query = D3D11_QUERY_EVENT;
				Assert::IsTrue(SUCCEEDED(g.device->CreateQuery(&qd, &idle)));
				std::vector<double> wall, gms, ums;
				RefineResult r;
				for (int k = 0; k < 6; ++k)   // first call warms up (texture / buffer creation), not counted
				{
					RefineGpuLuma gl;
					const auto u0 = std::chrono::steady_clock::now();
					g.input.Set(v);
					Assert::IsTrue(g.input.Prepare(g.context.Get(), &gl, &why));
					g.context->End(idle.Get());
					g.context->Flush();
					while (g.context->GetData(idle.Get(), nullptr, 0, 0) == S_FALSE) {}
					const double up = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - u0).count();
					const auto t0 = std::chrono::steady_clock::now();
					r = gpu.Refine(g.context.Get(), Translation(tx + 0.4 * s, 0.0), gl, Pic(cs.frameW, cs.frameH), InlierMask());
					const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
					if (k == 0)
						continue;
					wall.push_back(ms);
					ums.push_back(up);
					gms.push_back(gpu.LastTiming().valid ? gpu.LastTiming().gpuMs : -1.0);
				}
				std::sort(wall.begin(), wall.end());
				std::sort(gms.begin(), gms.end());
				std::sort(ums.begin(), ums.end());
				const double work = static_cast<double>(w) * h + static_cast<double>(r.pixels) * (r.iterations + 1) * 16.0;
				const double nsPerUnit = gms[2] * 1e6 / work;
				// Accuracy per form: final translation against the true shift, GPU and the CPU reference side by side.
				const RefineResult rc = PhotometricRefine(Translation(tx + 0.4 * s, 0.0), v, Pic(cs.frameW, cs.frameH), InlierMask(), RefineOptions());
				const double eG = std::fabs(r.model.h[2] - tx), eC = std::fabs(rc.model.h[2] - tx);
				char acc[320];
				std::snprintf(acc, sizeof(acc), "gpu accuracy %s [%s] s %d: |t - true| gpu %.6g source px (%.6g engine px), cpu %.6g source px (%.6g engine px), "
					"ty gpu %.3g cpu %.3g, start error %.3g source px\n", cs.name, g.adapter.c_str(), cs.s, eG, eG / s, eC, eC / s, r.model.h[5], rc.model.h[5], 0.4 * s);
				GLog(acc);
				char msg[400];
				std::snprintf(msg, sizeof(msg), "gpu cost %s [%s] %dx%d s %d, cpu upload%s: wall %.3f ms (min %.3f max %.3f), gpu %.3f ms, upload %.3f ms, "
					"%u px, %d it, %s, %.4f ns/unit\n", cs.name, g.adapter.c_str(), w, h, cs.s, cs.full10 ? " (10-bit R16)" : " (8-bit)", wall[2], wall[0],
					wall[4], gms[2], ums[2], r.pixels, r.iterations, RefineStatusText(r.status), nsPerUnit);
				GLog(msg);
				// Per-form accuracy gate in SOURCE px (owner R3 acceptance): <= 0.02 at 1080, <= 0.04 at 4K.
				const double limit = cs.frameW <= 1920 ? 0.02 : 0.04;
				formPass[ci] = r.status == RefineStatus::Refined && eG <= limit;
				formErr[ci] = eG;
				formGpuMs[ci] = gms[2];
				char verdict[200];
				std::snprintf(verdict, sizeof(verdict), "R3 accuracy form %s: %s, |t - true| gpu %.4f source px (limit %.2f), gpu %.3f ms\n", cs.name,
					formPass[ci] ? "PASS" : "FAIL", eG, limit, gms[2]);
				GLog(verdict);
				Assert::IsTrue(r.status == RefineStatus::Refined);
				Assert::IsTrue(gms[2] > 0, L"no GPU timing");
				Assert::IsTrue(nsPerUnit > 0.0005 && nsPerUnit < 50.0, L"cost outside the plausible GPU band");
			}
			// Cheapest passing form per resolution (lowest median GPU ms among the passing forms); at least one must pass.
			for (int res = 0; res < 2; ++res)
			{
				int best = -1;
				for (int ci = 3 * res; ci < 3 * res + 3; ++ci)
					if (formPass[ci] && (best < 0 || formGpuMs[ci] < formGpuMs[best]))
						best = ci;
				char line[200];
				if (best >= 0)
					std::snprintf(line, sizeof(line), "R3 accuracy %s: cheapest passing form %s (%.4f source px, gpu %.3f ms)\n", res == 0 ? "1080" : "4K",
						cases[best].name, formErr[best], formGpuMs[best]);
				else
					std::snprintf(line, sizeof(line), "R3 accuracy %s: NO form passes\n", res == 0 ? "1080" : "4K");
				GLog(line);
				Assert::IsTrue(best >= 0, L"R3 accuracy: no form within the source-px limit at this resolution");
			}
		}

		// MC-PHOTO MUST 4(b) (verify-gemini-mc-81ee082cf.md:87-92): test-first WARP SameBytes digest pin across
		// every photometric GPU scenario (pan 1080/4K/diagonal, fade gain/offset, masked/unmasked mover with excluded row,
		// similarity/affine/homography/bilinear, flat fallback, too-far fallback, 1080-H/4K-Q/4K-H R16, odd 333x197 R16).
		// Captured on untouched PhotometricRefineGpu BEFORE MC-PHOTO optimizations; MUST hold bit-for-bit unchanged after
		// uPtGeom double cache, 16-bit uBin, 6-pass 11/10-bit median, 18x18 shared tile, verified swap, and colTab/rowTab cache.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuMcPhotoBaselineSameBytesDigestPin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuMcPhotoBaselineSameBytesDigestPin)
		{
			Rig& g = RequireRig();
			auto mixBytes = [](uint64_t& h, const void* data, size_t n)
			{
				const uint8_t* p = static_cast<const uint8_t*>(data);
				for (size_t i = 0; i < n; ++i)
				{
					h ^= static_cast<uint64_t>(p[i]);
					h *= 1099511628211ull;
				}
			};
			auto hashResult = [&](uint64_t& h, const RefineResult& r)
			{
				const uint32_t st = static_cast<uint32_t>(r.status);
				const uint32_t mt = static_cast<uint32_t>(r.model.type);
				const uint8_t mu = r.maskUsed ? 1 : 0;
				mixBytes(h, &st, sizeof(st));
				mixBytes(h, &mt, sizeof(mt));
				mixBytes(h, &mu, sizeof(mu));
				mixBytes(h, &r.candidates, sizeof(r.candidates));
				mixBytes(h, &r.pixels, sizeof(r.pixels));
				mixBytes(h, &r.iterations, sizeof(r.iterations));
				mixBytes(h, r.model.h, sizeof(r.model.h));
				mixBytes(h, &r.gain, sizeof(double));
				mixBytes(h, &r.offset, sizeof(double));
				mixBytes(h, &r.residualBefore, sizeof(double));
				mixBytes(h, &r.residualAfter, sizeof(double));
				mixBytes(h, &r.robustSigma, sizeof(double));
				mixBytes(h, &r.correctionPx, sizeof(double));
				mixBytes(h, &r.lastStepPx, sizeof(double));
			};

			uint64_t digest = 14695981039346656037ull;
			int totalCases = 0;
			double maxModel = 0.0, maxGain = 0.0, maxOffset = 0.0;
			auto runCase = [&](const char* tag, const Params& model, const LumaPairView& view, const Rect& pic,
				const InlierMask& mask, const RefineOptions& o)
			{
				PhotometricRefinerGpu gpu(o);
				std::string why;
				Assert::IsTrue(gpu.Init(g.device.Get(), &why), L"GPU refiner init failed");
				RefineGpuLuma gl;
				g.input.Set(view);
				Assert::IsTrue(g.input.Prepare(g.context.Get(), &gl, &why), L"input prepare failed");
				const RefineResult r1 = gpu.Refine(g.context.Get(), model, gl, pic, mask);
				const RefineResult r2 = gpu.Refine(g.context.Get(), model, gl, pic, mask);
				Assert::IsTrue(SameBytes(r1, r2), L"GPU repeat not byte-equal");
				hashResult(digest, r1);
				// Also verify tight CPU-vs-GPU parity (MUST 4a alongside MUST 4b).
				const RefineResult rc = PhotometricRefine(model, view, pic, mask, o);
				Assert::IsTrue(r1.status == rc.status, L"status differs from CPU");
				Assert::AreEqual(rc.candidates, r1.candidates, L"candidates differ from CPU");
				Assert::AreEqual(rc.pixels, r1.pixels, L"pixels differ from CPU");
				Assert::AreEqual(rc.iterations, r1.iterations, L"iterations differ from CPU");
				Assert::IsTrue(r1.maskUsed == rc.maskUsed, L"maskUsed differs from CPU");
				Assert::IsTrue(r1.model.type == rc.model.type, L"model type differs from CPU");
				const double s = view.sourcePxPerPixel > 0 ? view.sourcePxPerPixel : 1.0;
				const double diag = std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
				const double dM = pic.Empty() ? 0.0 : MaxCornerDifference(r1.model, rc.model, pic) * diag / s;
				const double dG = std::fabs(r1.gain - rc.gain), dO = std::fabs(r1.offset - rc.offset);
				maxModel = (std::max)(maxModel, dM);
				maxGain = (std::max)(maxGain, dG);
				maxOffset = (std::max)(maxOffset, dO);
				if (dM > 1e-9 || dG > 1e-9 || dO > 1e-9)
				{
					char msg[256];
					std::snprintf(msg, sizeof(msg), "TIGHT PARITY FAIL %s: dM=%.3g dG=%.3g dO=%.3g\n", tag, dM, dG, dO);
					GLog(msg);
				}
				Assert::IsTrue(dM <= 1e-9, L"MUST 4a: GPU model differs from CPU by > 1e-9 engine px");
				Assert::IsTrue(dG <= 1e-9 && dO <= 1e-9, L"MUST 4a: GPU gain/offset differs from CPU by > 1e-9");
				++totalCases;
			};

			// 1-3. Pan 1080 H, Pan 4K Q, Diagonal pan.
			auto runPan = [&](const char* tag, int frameW, int frameH, double s, double tx, double ty, double ex, double ey, int pairs, uint64_t seed)
			{
				const int w = (frameW + static_cast<int>(s) - 1) / static_cast<int>(s), h = (frameH + static_cast<int>(s) - 1) / static_cast<int>(s);
				const std::vector<Wave> waves = MakeWaves(seed, s, 90.0);
				for (int k = 0; k < pairs; ++k)
				{
					const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, k * tx, k * ty)), 1.0, 0.0, seed * 31 + 2 * k, 1.0));
					const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, (k + 1) * tx, (k + 1) * ty)), 1.0, 0.0, seed * 31 + 2 * k + 1, 1.0));
					runCase(tag, Translation(tx + ex, ty + ey), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), RefineOptions());
				}
			};
			runPan("1080 pan", 1920, 1080, 2.0, 2.5, 0.0, 0.8, -0.5, 2, 11);
			runPan("4K pan", 3840, 2160, 4.0, 5.0, 0.0, 1.7, 0.6, 2, 12);
			runPan("diag pan", 1920, 1080, 2.0, 2.5, 1.5, -0.7, 0.6, 2, 13);

			// 4. Fade pan (gain + offset).
			{
				const int w = 960, h = 540;
				const double s = 2.0, tx = 2.5;
				const std::vector<Wave> waves = MakeWaves(21, s, 90.0);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 1, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 0.8, 10.0, 2, 1.0));
				runCase("fade", Translation(tx + 0.8, -0.4), View8(A, B, w, h, s), Pic(1920, 1080), InlierMask(), RefineOptions());
			}

			// 5. Mover masked (with excluded row) + unmasked.
			{
				const int frameW = 1920, frameH = 1080, w = 960, h = 540;
				const double s = 2.0, tx = 2.5;
				const std::vector<Wave> bg = MakeWaves(31, s, 90.0), fg = MakeWaves(32, s, 100.0);
				const double l = 700, t = 300, rw = 640, rh = 380, mx = 14, my = -9;
				std::vector<Layer> la(1, Shifted(bg, 0, 0)), lb(1, Shifted(bg, tx, 0));
				Layer ma = Shifted(fg, 0, 0); ma.clip = true; ma.l = l; ma.t = t; ma.r = l + rw; ma.b = t + rh;
				Layer mb = Shifted(fg, mx, my); mb.clip = true; mb.l = l + mx; mb.t = t + my; mb.r = l + rw + mx; mb.b = t + rh + my;
				la.push_back(ma); lb.push_back(mb);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, la, 1.0, 0.0, 3, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, lb, 1.0, 0.0, 4, 1.0));
				BlockData blocks;
				blocks.blockSize = 32; blocks.gridW = (frameW + 31) / 32; blocks.gridH = (frameH + 31) / 32;
				blocks.label.assign(static_cast<size_t>(blocks.gridW) * blocks.gridH, static_cast<uint8_t>(Label::Camera));
				blocks.excluded.assign(blocks.label.size(), 0);
				const double ul = (std::min)(l, l + mx) - 4, ut = (std::min)(t, t + my) - 4, ur = (std::max)(l + rw, l + rw + mx) + 4, ub = (std::max)(t + rh, t + rh + my) + 4;
				for (int by = 0; by < blocks.gridH; ++by)
					for (int bx = 0; bx < blocks.gridW; ++bx)
						if (bx * 32.0 + 32 > ul && bx * 32.0 < ur && by * 32.0 + 32 > ut && by * 32.0 < ub)
							blocks.label[static_cast<size_t>(by) * blocks.gridW + bx] = static_cast<uint8_t>(Label::Object);
				for (int bx = 0; bx < blocks.gridW; ++bx)
					blocks.excluded[static_cast<size_t>(2) * blocks.gridW + bx] = 1;
				runCase("mover masked", Translation(tx + 0.8, 0.5), View8(A, B, w, h, s), Pic(frameW, frameH), MaskOf(blocks), RefineOptions());
				runCase("mover unmasked", Translation(tx + 0.8, 0.5), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), RefineOptions());
			}

			// 6. Similarity, Affine, Homography, Bilinear.
			{
				const int frameW = 1920, frameH = 1080, w = 960, h = 540;
				const double s = 2.0;
				const Rect pic = Pic(frameW, frameH);
				Params truth; truth.type = ModelType::Similarity;
				const double zc = 1.002 * std::cos(0.001), zs = 1.002 * std::sin(0.001);
				truth.h[0] = zc; truth.h[1] = -zs; truth.h[2] = 2.5;
				truth.h[3] = zs; truth.h[4] = zc; truth.h[5] = -1.0;
				bool ok = false;
				const Params inv = Invert(truth, &ok);
				Assert::IsTrue(ok);
				const std::vector<Wave> waves = MakeWaves(41, s, 90.0);
				const double C[2] = { pic.CentreX(), pic.CentreY() };
				Layer lb; lb.waves = &waves;
				lb.m[0] = inv.h[0]; lb.m[1] = inv.h[1]; lb.m[2] = inv.h[3]; lb.m[3] = inv.h[4];
				lb.c[0] = inv.h[2] + C[0] - (inv.h[0] * C[0] + inv.h[1] * C[1]);
				lb.c[1] = inv.h[5] + C[1] - (inv.h[3] * C[0] + inv.h[4] * C[1]);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 5, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, lb), 1.0, 0.0, 6, 1.0));
				Params start = truth; start.h[2] += 0.7; start.h[5] -= 0.4; start.h[0] -= 0.0002; start.h[4] -= 0.0002;
				Params startAff = start; startAff.type = ModelType::Affine;
				Params startHom = start; startHom.type = ModelType::Homography; startHom.h[6] = 1e-7;
				runCase("similarity", start, View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
				runCase("affine", startAff, View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
				runCase("homography", startHom, View8(A, B, w, h, s), pic, InlierMask(), RefineOptions());
				RefineOptions bil; bil.interp = RefineInterp::Bilinear;
				runCase("bilinear", start, View8(A, B, w, h, s), pic, InlierMask(), bil);
			}

			// 7-8. Flat fallback + too-far fallback.
			{
				const int w = 960, h = 540;
				const double s = 2.0, tx = 2.5;
				const std::vector<Wave> waves = MakeWaves(51, s, 90.0);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 7, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 8, 1.0));
				const std::vector<uint8_t> flat(static_cast<size_t>(w) * h, 128);
				RefineOptions oFlat; oFlat.fadeTerms = false; oFlat.translationOnly = true; oFlat.maxCorrectionLumaPx = 1000.0;
				runCase("flat no-improv", Translation(2.9, -0.3), View8(A, flat, w, h, s), Pic(1920, 1080), InlierMask(), oFlat);
				runCase("flat template", Translation(2.9, -0.3), View8(flat, A, w, h, s), Pic(1920, 1080), InlierMask(), RefineOptions());
				RefineOptions tight; tight.maxCorrectionLumaPx = 0.05;
				runCase("too far", Translation(tx + 0.8, 0.0), View8(A, B, w, h, s), Pic(1920, 1080), InlierMask(), tight);
			}

			// 9-10. Cost-line R16 (4K half R16) + odd non-16-aligned dimensions (333x197 R16).
			{
				struct R16Case { const char* name; int fw, fh; double s; uint64_t seed; };
				const R16Case rcs[2] = {
					{ "4K half R16", 3840, 2160, 2.0, 83 },
					{ "odd 333x197 R16", 666, 394, 2.0, 219 }
				};
				for (const R16Case& cs : rcs)
				{
					const int w = cs.fw / static_cast<int>(cs.s), h = cs.fh / static_cast<int>(cs.s);
					const double tx = 1.25 * cs.s;
					const std::vector<Wave> waves = MakeWaves(cs.seed, cs.s, 90.0);
					const std::vector<uint16_t> A16 = To16(RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 12, 1.0));
					const std::vector<uint16_t> B16 = To16(RenderD(w, h, cs.s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 13, 1.0));
					runCase(cs.name, Translation(tx + 0.4 * cs.s, 0.0), View16(A16, B16, w, h, cs.s, 255.0 / 65535.0), Pic(cs.fw, cs.fh), InlierMask(), RefineOptions());
				}
			}

			char msg[320];
			std::snprintf(msg, sizeof(msg),
				"MC-PHOTO parity [%s]: %d cases, digest=0x%016llx, maxCpuDiff(model=%.3g px, gain=%.3g, offset=%.3g)\n",
				g.adapter.c_str(), totalCases, static_cast<unsigned long long>(digest), maxModel, maxGain, maxOffset);
			GLog(msg);
			Assert::AreEqual(18, totalCases, L"all 18 photometric refinement cases executed with <= 1e-9 CPU parity");
		}

		// MC-PHOTO (GEM-142 / GEM-219 / GEM-220; verify-gemini-mc-81ee082cf.md:87-92,99,103):
		// tiled-vs-untiled byte-equality pin (standard & odd R16 + tight 1e-9 CPU parity),
		// verified consecutive frame-id texture swap pin (2 -> 1 -> 0 -> 2 + unverified invalidation + SameBytes),
		// and colTab/rowTab cache hit/miss pin across EVERY key field with cold-cache SameBytes on every hit (SHOULD 3).
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuMcPhotoCacheSwapAndTilePins)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuMcPhotoCacheSwapAndTilePins)
		{
			Rig& g = RequireRig();
			std::string why;

			// 1) GEM-219: Tiled (gsTile[18][18]) vs untiled CSCand byte-equality + tight 1e-9 CPU parity on standard & odd sizes.
			{
				struct Shape { const char* name; int w, h; double s; bool r16; };
				const Shape shapes[2] = {
					{ "standard 960x540 8-bit", 960, 540, 2.0, false },
					{ "odd 333x197 R16", 333, 197, 2.0, true }
				};
				for (const Shape& sh : shapes)
				{
					const int frameW = sh.w * static_cast<int>(sh.s), frameH = sh.h * static_cast<int>(sh.s);
					const double tx = 2.5, ty = -1.25;
					const std::vector<Wave> waves = MakeWaves(219 + sh.w, sh.s, 90.0);
					const std::vector<double> Ad = RenderD(sh.w, sh.h, sh.s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 31, 1.0);
					const std::vector<double> Bd = RenderD(sh.w, sh.h, sh.s, std::vector<Layer>(1, Shifted(waves, tx, ty)), 1.0, 0.0, 32, 1.0);
					const std::vector<uint8_t> A8 = To8(Ad), B8 = To8(Bd);
					const std::vector<uint16_t> A10 = To10(Ad), B10 = To10(Bd);
					const LumaPairView view = sh.r16 ? View16(A10, B10, sh.w, sh.h, sh.s, 255.0 / 1023.0) : View8(A8, B8, sh.w, sh.h, sh.s);
					const Rect pic = Pic(frameW, frameH);
					const Params start = Translation(tx + 0.6, ty - 0.4);
					const RefineResult rc = PhotometricRefine(start, view, pic, InlierMask(), RefineOptions());

					PhotometricRefinerGpu gpuTiled, gpuUntiled;
					Assert::IsTrue(gpuTiled.Init(g.device.Get(), &why));
					Assert::IsTrue(gpuUntiled.Init(g.device.Get(), &why));
					gpuTiled.SetCandTiledForTest(true);
					gpuUntiled.SetCandTiledForTest(false);
					RefineGpuLuma gl;
					g.input.Set(view);
					Assert::IsTrue(g.input.Prepare(g.context.Get(), &gl, &why));
					const RefineResult rTiled = gpuTiled.Refine(g.context.Get(), start, gl, pic, InlierMask());
					const RefineResult rUntiled = gpuUntiled.Refine(g.context.Get(), start, gl, pic, InlierMask());
					Assert::IsTrue(SameBytes(rTiled, rUntiled), L"GEM-219: tiled CSCand must be byte-identical to untiled CSCand");
					Assert::IsTrue(rTiled.status == rc.status && rTiled.candidates == rc.candidates && rTiled.pixels == rc.pixels && rTiled.iterations == rc.iterations,
						L"GEM-219: tiled GPU matches CPU status/candidates/pixels/iterations");
					const double diag = std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
					Assert::IsTrue(MaxCornerDifference(rTiled.model, rc.model, pic) * diag / sh.s <= 1e-9,
						L"GEM-219: tiled GPU model matches CPU within 1e-9 engine px");
					Assert::IsTrue(std::fabs(rTiled.gain - rc.gain) <= 1e-9 && std::fabs(rTiled.offset - rc.offset) <= 1e-9,
						L"GEM-219: tiled GPU gain/offset matches CPU within 1e-9");
				}
			}

			// 2) GEM-142: Verified consecutive frame-id texture swap (2 -> 1 -> 0 -> 2 + unverified invalidation) + SameBytes parity.
			{
				const int w = 480, h = 270;
				const double s = 2.0, tx = 2.5;
				const std::vector<Wave> waves = MakeWaves(142, s, 90.0);
				const std::vector<uint8_t> F1 = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0.0, 0.0)), 1.0, 0.0, 1, 1.0));
				const std::vector<uint8_t> F2 = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0.0)), 1.0, 0.0, 2, 1.0));
				const std::vector<uint8_t> F3 = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 2.0 * tx, 0.0)), 1.0, 0.0, 3, 1.0));
				const Rect pic = Pic(960, 540);
				const Params start = Translation(tx + 0.5, -0.3);

				RefineUploadInput swapIn, freshIn;
				Assert::IsTrue(swapIn.Init(g.device.Get(), &why));
				Assert::IsTrue(freshIn.Init(g.device.Get(), &why));
				PhotometricRefinerGpu gpu;
				Assert::IsTrue(gpu.Init(g.device.Get(), &why));

				RefineGpuLuma gl12, gl23Swap, gl23Fresh;
				swapIn.Set(View8(F1, F2, w, h, s), 100, 101);
				Assert::IsTrue(swapIn.Prepare(g.context.Get(), &gl12, &why));
				Assert::AreEqual(2, swapIn.LastUploadedPlanesForTest(), L"first pair uploads both planes");

				swapIn.Set(View8(F2, F3, w, h, s), 101, 102);
				Assert::IsTrue(swapIn.Prepare(g.context.Get(), &gl23Swap, &why));
				Assert::AreEqual(1, swapIn.LastUploadedPlanesForTest(), L"consecutive verified pair swaps tex[0]<->tex[1] and uploads 1 plane");
				const RefineResult rSwap = gpu.Refine(g.context.Get(), start, gl23Swap, pic, InlierMask());

				freshIn.Set(View8(F2, F3, w, h, s));
				Assert::IsTrue(freshIn.Prepare(g.context.Get(), &gl23Fresh, &why));
				Assert::AreEqual(2, freshIn.LastUploadedPlanesForTest(), L"unverified Set() uploads both planes");
				const RefineResult rFresh = gpu.Refine(g.context.Get(), start, gl23Fresh, pic, InlierMask());
				Assert::IsTrue(SameBytes(rSwap, rFresh), L"GEM-142: swapped texture pair must be byte-identical to fresh upload");

				// Same pair repeated -> 0 uploads.
				swapIn.Set(View8(F2, F3, w, h, s), 101, 102);
				Assert::IsTrue(swapIn.Prepare(g.context.Get(), &gl23Swap, &why));
				Assert::AreEqual(0, swapIn.LastUploadedPlanesForTest(), L"identical verified pair uploads 0 planes");

				// Non-consecutive jump -> 2 uploads.
				swapIn.Set(View8(F1, F3, w, h, s), 200, 201);
				Assert::IsTrue(swapIn.Prepare(g.context.Get(), &gl12, &why));
				Assert::AreEqual(2, swapIn.LastUploadedPlanesForTest(), L"non-consecutive pair uploads both planes");

				// Unverified call invalidates cached IDs so a later verified call never aliases stale planes.
				swapIn.Set(View8(F1, F2, w, h, s));
				Assert::IsTrue(swapIn.Prepare(g.context.Get(), &gl12, &why));
				Assert::AreEqual(2, swapIn.LastUploadedPlanesForTest());
				swapIn.Set(View8(F2, F3, w, h, s), 201, 202);
				Assert::IsTrue(swapIn.Prepare(g.context.Get(), &gl23Swap, &why));
				Assert::AreEqual(2, swapIn.LastUploadedPlanesForTest(), L"unverified call clears cached frame IDs");
			}

			// 3) GEM-220 + SHOULD 3: colTab/rowTab cache hit/miss across EVERY key field while cellTab still uploads
			// every frame, AND every cache hit is pinned SameBytes against a fresh cold-cache PhotometricRefinerGpu.
			{
				const int w = 320, h = 180;
				const double s = 2.0, tx = 2.0;
				const std::vector<Wave> waves = MakeWaves(220, s, 90.0);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 41, 1.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 42, 1.0));
				const std::vector<uint8_t> A2 = To8(RenderD(w - 16, h, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 43, 1.0));
				const std::vector<uint8_t> B2 = To8(RenderD(w - 16, h, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 44, 1.0));
				const std::vector<uint8_t> A3 = To8(RenderD(w, h - 16, s, std::vector<Layer>(1, Shifted(waves, 0, 0)), 1.0, 0.0, 45, 1.0));
				const std::vector<uint8_t> B3 = To8(RenderD(w, h - 16, s, std::vector<Layer>(1, Shifted(waves, tx, 0)), 1.0, 0.0, 46, 1.0));

				PhotometricRefinerGpu gpu;
				Assert::IsTrue(gpu.Init(g.device.Get(), &why));
				const Params start = Translation(tx + 0.5, 0.0);
				const Rect basePic = Pic(640, 360);

				auto runCall = [&](const LumaPairView& v, const Rect& pic, const InlierMask& mask, bool verifyColdCacheHit)
				{
					RefineGpuLuma gl;
					g.input.Set(v);
					Assert::IsTrue(g.input.Prepare(g.context.Get(), &gl, &why));
					const uint64_t beforeUploads = gpu.TabUploadsForTest();
					const RefineResult rg = gpu.Refine(g.context.Get(), start, gl, pic, mask);
					const RefineResult rc = PhotometricRefine(start, v, pic, mask, RefineOptions());
					Assert::AreEqual(rc.candidates, rg.candidates, L"GEM-220: cached colTab/rowTab must match CPU candidates");
					Assert::AreEqual(rc.pixels, rg.pixels, L"GEM-220: cached colTab/rowTab must match CPU pixels");
					if (verifyColdCacheHit)
					{
						Assert::AreEqual(beforeUploads, gpu.TabUploadsForTest(), L"SHOULD 3: expected colTab/rowTab cache hit");
						PhotometricRefinerGpu coldGpu;
						Assert::IsTrue(coldGpu.Init(g.device.Get(), &why));
						const RefineResult rCold = coldGpu.Refine(g.context.Get(), start, gl, pic, mask);
						Assert::AreEqual<uint64_t>(1, coldGpu.TabUploadsForTest(), L"cold refiner must upload tables");
						Assert::IsTrue(SameBytes(rg, rCold), L"SHOULD 3: table-cache hit must be SameBytes against fresh cold-cache refiner");
					}
					return rg;
				};

				const LumaPairView vBase = View8(A, B, w, h, s);
				runCall(vBase, basePic, InlierMask(), false);
				Assert::AreEqual<uint64_t>(1, gpu.TabUploadsForTest(), L"first call uploads colTab/rowTab");
				// Hit #1: identical call -> assert SameBytes vs cold refiner.
				runCall(vBase, basePic, InlierMask(), true);

				// Change picture rect (left, top, right, bottom).
				uint64_t expected = 1;
				Rect rLeft = basePic; rLeft.left += 16; runCall(vBase, rLeft, InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				Rect rTop = basePic; rTop.top += 16; runCall(vBase, rTop, InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				Rect rRight = basePic; rRight.right -= 16; runCall(vBase, rRight, InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				Rect rBot = basePic; rBot.bottom -= 16; runCall(vBase, rBot, InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				// Hit #2: repeat changed rect -> assert SameBytes vs cold refiner.
				runCall(vBase, rBot, InlierMask(), true);
				// Change s (keep picture inside w*s, h*s).
				runCall(View8(A, B, w, h, 3.0), basePic, InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				// Change w, then h.
				runCall(View8(A2, B2, w - 16, h, s), Pic(600, 360), InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				runCall(View8(A3, B3, w, h - 16, s), Pic(640, 320), InlierMask(), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());

				// Enable mask (useMask false -> true).
				BlockData blk;
				blk.blockSize = 32;
				blk.gridW = 20;
				blk.gridH = 12;
				blk.label.assign(static_cast<size_t>(blk.gridW) * blk.gridH, static_cast<uint8_t>(Label::Camera));
				blk.excluded.assign(blk.label.size(), 0);
				const RefineResult rAllCam = runCall(vBase, basePic, MaskOf(blk), false);
				Assert::AreEqual(++expected, gpu.TabUploadsForTest(), L"useMask flip misses tab cache");

				// Hit #3: mutate ONLY cellTab (exclude half the blocks): colTab/rowTab HIT, cellTab STILL uploads and matches cold refiner byte-for-byte!
				for (size_t c = 0; c < blk.excluded.size() / 2; ++c)
					blk.excluded[c] = 1;
				const RefineResult rHalfExcl = runCall(vBase, basePic, MaskOf(blk), true);
				Assert::AreEqual(expected, gpu.TabUploadsForTest(), L"cellTab-only mutation must hit colTab/rowTab cache");
				Assert::IsTrue(rHalfExcl.candidates < rAllCam.candidates, L"cellTab must still upload every frame");

				// Change blockSize, gridW, gridH.
				blk.blockSize = 16; runCall(vBase, basePic, MaskOf(blk), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				blk.gridW = 19; blk.label.assign(19 * 12, static_cast<uint8_t>(Label::Camera)); blk.excluded.assign(19 * 12, 0);
				runCall(vBase, basePic, MaskOf(blk), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
				blk.gridH = 11; blk.label.assign(19 * 11, static_cast<uint8_t>(Label::Camera)); blk.excluded.assign(19 * 11, 0);
				runCall(vBase, basePic, MaskOf(blk), false); Assert::AreEqual(++expected, gpu.TabUploadsForTest());
			}
		}

		// Camera M3 GPU parity: Mechanism 3C spatial stratification (quadrantMinShare > 0) AND Mechanism 3.1-C
		// redescending Tukey biweight (tukeyBiweight = true, kTukey = 4.685 on iter >= 1) must match the CPU
		// reference within <= 1e-9 across model h[], gain, offset, residualBefore/After, robustSigma, candidates,
		// pixels, and iterations — with same-input negative controls proving both 3C and Tukey genuinely engage.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuStratifiedAndTukeyParityMatchesCpu)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuStratifiedAndTukeyParityMatchesCpu)
		{
			Rig& g = RequireRig();
			std::string why;

			auto checkStrictParity = [&](const char* tag, const Params& start, const LumaPairView& view, const Rect& pic,
				const InlierMask& mask, const RefineOptions& opt) -> RefineResult
			{
				const RefineResult rc = PhotometricRefine(start, view, pic, mask, opt);
				PhotometricRefinerGpu gpu(opt);
				Assert::IsTrue(gpu.Init(g.device.Get(), &why), L"GPU refiner init failed");
				RefineGpuLuma gl;
				g.input.Set(view);
				Assert::IsTrue(g.input.Prepare(g.context.Get(), &gl, &why), L"GPU input prepare failed");
				const RefineResult r1 = gpu.Refine(g.context.Get(), start, gl, pic, mask);
				const RefineResult r2 = gpu.Refine(g.context.Get(), start, gl, pic, mask);
				Assert::IsTrue(SameBytes(r1, r2), L"GPU repeat not byte-equal");

				const double s = view.sourcePxPerPixel > 0 ? view.sourcePxPerPixel : 1.0;
				const double diag = std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
				const double dCorner = MaxCornerDifference(r1.model, rc.model, pic) * diag / s;
				double dH = 0.0;
				for (int q = 0; q < 9; ++q)
					dH = (std::max)(dH, std::fabs(r1.model.h[q] - rc.model.h[q]));
				const double dGain = std::fabs(r1.gain - rc.gain);
				const double dOffset = std::fabs(r1.offset - rc.offset);
				const double dBefore = std::fabs(r1.residualBefore - rc.residualBefore);
				const double dAfter = std::fabs(r1.residualAfter - rc.residualAfter);
				const double dSigma = std::fabs(r1.robustSigma - rc.robustSigma);

				char msg[512];
				std::snprintf(msg, sizeof(msg),
					"M3 parity %s [%s]: status %s/%s, cand %u/%u, px %u/%u, it %d/%d, dH=%.3g, dCorner=%.3g px, dGain=%.3g, dOff=%.3g, dCost=%.3g/%.3g, dSigma=%.3g\n",
					tag, g.adapter.c_str(), RefineStatusText(rc.status), RefineStatusText(r1.status),
					rc.candidates, r1.candidates, rc.pixels, r1.pixels, rc.iterations, r1.iterations,
					dH, dCorner, dGain, dOffset, dBefore, dAfter, dSigma);
				GLog(msg);

				Assert::IsTrue(r1.status == rc.status, L"GPU status differs from CPU");
				Assert::AreEqual(rc.candidates, r1.candidates, L"GPU candidates differ from CPU");
				Assert::AreEqual(rc.pixels, r1.pixels, L"GPU pixels differ from CPU");
				Assert::AreEqual(rc.iterations, r1.iterations, L"GPU iterations differ from CPU");
				Assert::IsTrue(r1.maskUsed == rc.maskUsed, L"GPU maskUsed differs from CPU");
				Assert::IsTrue(r1.model.type == rc.model.type, L"GPU model type differs from CPU");
				Assert::IsTrue(dH <= 1e-9, L"GPU model h[] differs from CPU by > 1e-9");
				Assert::IsTrue(dCorner <= 1e-9, L"GPU corner displacement differs from CPU by > 1e-9 engine px");
				Assert::IsTrue(dGain <= 1e-9, L"GPU gain differs from CPU by > 1e-9");
				Assert::IsTrue(dOffset <= 1e-9, L"GPU offset differs from CPU by > 1e-9");
				Assert::IsTrue(dBefore <= 1e-9 && dAfter <= 1e-9, L"GPU cost differs from CPU by > 1e-9");
				Assert::IsTrue(dSigma <= 1e-9, L"GPU robustSigma differs from CPU by > 1e-9");
				return r1;
			};

			// 1. Realistic 2-layer scene (panning background + high-contrast lower-band/corner moving crowd) with 2x2 ablation:
			//    default Huber vs 3C-only vs Tukey-only vs 3C+Tukey, proving <= 1e-9 CPU==GPU parity AND non-vacuous negative control.
			{
				const int frameW = 1920, frameH = 1080;
				const double s = 2.0;
				const int w = static_cast<int>(frameW / s), h = static_cast<int>(frameH / s);
				const Rect pic = Pic(frameW, frameH);
				const double diag = std::sqrt(static_cast<double>(pic.Width()) * pic.Width() + static_cast<double>(pic.Height()) * pic.Height());
				const double tx = 2.0, ty = -0.5;
				const double crowdRelX = 1.6;
				const double splitY = 0.60 * frameH;

				const std::vector<Wave> bgWaves = MakeWaves(801, s, 50.0);
				const std::vector<Wave> crowdMid = MakeWaves(801, s, 30.0);
				const std::vector<Wave> crowdHi = MakeWaves(801, s, 115.0);

				std::vector<Layer> lA(3), lB(3);
				lA[0] = Shifted(bgWaves, 0.0, 0.0);
				lA[1] = Shifted(crowdMid, 0.0, 0.0);
				lA[1].clip = true; lA[1].l = 0; lA[1].r = frameW; lA[1].t = splitY; lA[1].b = frameH;
				lA[2] = Shifted(crowdHi, 0.0, 0.0);
				lA[2].clip = true; lA[2].l = 0.667 * frameW; lA[2].r = frameW; lA[2].t = splitY; lA[2].b = frameH;

				lB[0] = Shifted(bgWaves, tx, ty);
				lB[1] = Shifted(crowdMid, tx + crowdRelX, ty);
				lB[1].clip = true; lB[1].l = 0; lB[1].r = frameW; lB[1].t = splitY; lB[1].b = frameH;
				lB[2] = Shifted(crowdHi, tx + crowdRelX, ty);
				lB[2].clip = true; lB[2].l = 0.667 * frameW; lB[2].r = frameW; lB[2].t = splitY; lB[2].b = frameH;

				const std::vector<uint8_t> A = To8(RenderD(w, h, s, lA, 1.0, 0.0, 910, 0.5));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, lB, 1.0, 0.0, 911, 0.5));
				const LumaPairView view = View8(A, B, w, h, s);
				const Params start = Translation(tx - 0.25, ty + 0.15);

				RefineOptions optBase;
				optBase.targetPixels = 20000;
				optBase.quadrantMinShare = 0.0;
				optBase.tukeyBiweight = false;

				RefineOptions opt3C = optBase;
				opt3C.quadrantMinShare = 0.05;

				RefineOptions optTukey = optBase;
				optTukey.tukeyBiweight = true;

				RefineOptions optBoth = optBase;
				optBoth.quadrantMinShare = 0.05;
				optBoth.tukeyBiweight = true;

				const RefineResult rBase = checkStrictParity("2-layer default huber", start, view, pic, InlierMask(), optBase);
				const RefineResult r3C = checkStrictParity("2-layer 3C only", start, view, pic, InlierMask(), opt3C);
				const RefineResult rTukey = checkStrictParity("2-layer Tukey only", start, view, pic, InlierMask(), optTukey);
				const RefineResult rBoth = checkStrictParity("2-layer 3C+Tukey", start, view, pic, InlierMask(), optBoth);

				const double errBase = std::hypot(rBase.model.h[2] - tx, rBase.model.h[5] - ty);
				const double err3C = std::hypot(r3C.model.h[2] - tx, r3C.model.h[5] - ty);
				const double errTukey = std::hypot(rTukey.model.h[2] - tx, rTukey.model.h[5] - ty);
				const double errBoth = std::hypot(rBoth.model.h[2] - tx, rBoth.model.h[5] - ty);
				const double diff3CvsBase = MaxCornerDifference(r3C.model, rBase.model, pic) * diag;
				const double diffBothVsTukey = MaxCornerDifference(rBoth.model, rTukey.model, pic) * diag;
				const double diffBothVs3C = MaxCornerDifference(rBoth.model, r3C.model, pic) * diag;
				const double diffBothVsBase = MaxCornerDifference(rBoth.model, rBase.model, pic) * diag;

				Assert::IsTrue(rTukey.status == RefineStatus::Refined, L"Tukey-only must refine cleanly on 2-layer scene");
				Assert::IsTrue(rBoth.status == RefineStatus::Refined, L"3C+Tukey must refine cleanly on 2-layer scene");
				Assert::IsTrue(errTukey > 0.5, L"negative control: unstratified Tukey cannot defeat >85% majority-crowd hijack without 3C");
				Assert::IsTrue(diff3CvsBase > 0.1, L"negative control: 3C spatial stratification must materially change model vs unstratified Huber");
				Assert::IsTrue(diffBothVsTukey > 0.02, L"negative control: 3C+Tukey must materially differ from Tukey-only");
				Assert::IsTrue(diffBothVs3C > 0.02, L"negative control: Tukey iter>=1 must materially change model vs 3C Huber");
				Assert::IsTrue(diffBothVsBase > 0.1, L"negative control: 3C+Tukey must materially differ from default Huber");
				Assert::IsTrue(errBoth < err3C && err3C < errBase, L"3C+Tukey must strictly reduce crowd-pull error vs 3C-only and default Huber");

				// Companion minority-outlier 2-layer scene (<30% crowd area at equal texture amplitude) where unstratified
				// quadrantMinShare=0 keeps background as the majority (>70% > 50% M-estimator breakdown point), proving
				// GPU==CPU parity AND that unstratified Tukey strictly outperforms unstratified Huber on minority outliers.
				const std::vector<Wave> minBgWaves = MakeWaves(801, s, 60.0);
				const std::vector<Wave> minCrowdWaves = MakeWaves(801, s, 60.0);
				const double minSplitY = 0.72 * frameH;
				std::vector<Layer> minLA(2), minLB(2);
				minLA[0] = Shifted(minBgWaves, 0.0, 0.0);
				minLA[1] = Shifted(minCrowdWaves, 0.0, 0.0);
				minLA[1].clip = true; minLA[1].l = 0; minLA[1].r = frameW; minLA[1].t = minSplitY; minLA[1].b = frameH;
				minLB[0] = Shifted(minBgWaves, tx, ty);
				minLB[1] = Shifted(minCrowdWaves, tx + crowdRelX, ty);
				minLB[1].clip = true; minLB[1].l = 0; minLB[1].r = frameW; minLB[1].t = minSplitY; minLB[1].b = frameH;

				const std::vector<uint8_t> minA = To8(RenderD(w, h, s, minLA, 1.0, 0.0, 912, 0.5));
				const std::vector<uint8_t> minB = To8(RenderD(w, h, s, minLB, 1.0, 0.0, 913, 0.5));
				const LumaPairView minView = View8(minA, minB, w, h, s);

				const RefineResult rMinBase = checkStrictParity("minority-outlier default huber", start, minView, pic, InlierMask(), optBase);
				const RefineResult rMinTukey = checkStrictParity("minority-outlier Tukey only", start, minView, pic, InlierMask(), optTukey);
				const double errMinBase = std::hypot(rMinBase.model.h[2] - tx, rMinBase.model.h[5] - ty);
				const double errMinTukey = std::hypot(rMinTukey.model.h[2] - tx, rMinTukey.model.h[5] - ty);
				const double diffMinTukeyVsBase = MaxCornerDifference(rMinTukey.model, rMinBase.model, pic) * diag;

				Assert::IsTrue(rMinTukey.status == RefineStatus::Refined,
					L"Tukey-only must refine cleanly on minority-outlier 2-layer scene");
				Assert::IsTrue(diffMinTukeyVsBase > 0.02,
					L"negative control: Tukey-only must materially change model vs default Huber on minority-outlier scene");
				Assert::IsTrue(errMinTukey < errMinBase,
					L"Tukey-only must strictly reduce crowd-pull error vs default Huber on minority-outlier scene");
			}

			// 2. Masked Similarity (4-param geometry + fade) with empty/partial cells exercising Phase B leftover fill.
			{
				const int frameW = 960, frameH = 540, w = 480, h = 270;
				const double s = 2.0;
				const Rect pic = Pic(frameW, frameH);
				Params truth;
				truth.type = ModelType::Similarity;
				const double zc = 1.0015 * std::cos(0.0008), zs = 1.0015 * std::sin(0.0008);
				truth.h[0] = zc; truth.h[1] = -zs; truth.h[2] = 2.2;
				truth.h[3] = zs; truth.h[4] = zc; truth.h[5] = -0.8;
				bool invOk = false;
				const Params inv = Invert(truth, &invOk);
				Assert::IsTrue(invOk);
				const std::vector<Wave> waves = MakeWaves(921, s, 90.0);
				const double C[2] = { pic.CentreX(), pic.CentreY() };
				Layer lb;
				lb.waves = &waves;
				lb.m[0] = inv.h[0]; lb.m[1] = inv.h[1]; lb.m[2] = inv.h[3]; lb.m[3] = inv.h[4];
				lb.c[0] = inv.h[2] + C[0] - (inv.h[0] * C[0] + inv.h[1] * C[1]);
				lb.c[1] = inv.h[5] + C[1] - (inv.h[3] * C[0] + inv.h[4] * C[1]);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0.0, 0.0)), 1.0, 0.0, 922, 0.8));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, lb), 0.92, 6.0, 923, 0.8));

				BlockData blk;
				blk.blockSize = 32;
				blk.gridW = (frameW + 31) / 32;
				blk.gridH = (frameH + 31) / 32;
				blk.label.assign(static_cast<size_t>(blk.gridW) * blk.gridH, static_cast<uint8_t>(Label::Camera));
				blk.excluded.assign(blk.label.size(), 0);
				// Exclude top 3 block rows and mark a mid-left mover patch so several stratification cells are empty / under-quota.
				for (int by = 0; by < 3; ++by)
					for (int bx = 0; bx < blk.gridW; ++bx)
						blk.excluded[static_cast<size_t>(by) * blk.gridW + bx] = 1;
				for (int by = 6; by < 12; ++by)
					for (int bx = 2; bx < 11; ++bx)
						blk.label[static_cast<size_t>(by) * blk.gridW + bx] = static_cast<uint8_t>(Label::Object);

				Params start = truth;
				start.h[2] += 0.6;
				start.h[5] -= 0.35;
				RefineOptions opt;
				opt.targetPixels = 10000;
				opt.quadrantMinShare = 0.05;
				opt.tukeyBiweight = true;
				const RefineResult rSim = checkStrictParity("masked similarity 3C+Tukey", start, View8(A, B, w, h, s), pic, MaskOf(blk), opt);
				Assert::IsTrue(rSim.status == RefineStatus::Refined && rSim.maskUsed, L"masked similarity 3C+Tukey must refine");
			}

			// 3. Heavy-grain noise-gated binomial filter path (CSGate -> S_FILT == 1) with 3C + Tukey enabled.
			{
				const int frameW = 960, frameH = 540, w = 480, h = 270;
				const double s = 2.0, tx = 2.25, ty = 0.75;
				const std::vector<Wave> waves = MakeWaves(931, s, 90.0);
				const std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0.0, 0.0)), 1.0, 0.0, 932, 8.0));
				const std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, ty)), 1.0, 0.0, 933, 8.0));
				RefineOptions opt;
				opt.targetPixels = 10000;
				opt.quadrantMinShare = 0.05;
				opt.tukeyBiweight = true;
				const RefineResult rGrain = checkStrictParity("heavy-grain filtered 3C+Tukey",
					Translation(tx + 0.5, ty - 0.35), View8(A, B, w, h, s), Pic(frameW, frameH), InlierMask(), opt);
				Assert::IsTrue(rGrain.robustSigma > (0.5 * std::sqrt(2.0)) * opt.minGradientCodes,
					L"heavy-grain case must exercise the CSGate binomial pre-filter path");
			}
		}

		// GAP-01 (Batch 3 GPU): GPU/CPU parity on letterboxed active strip with stationary checkerboard bars
		// (low-noise direct + high-grain binomial-filtered, Bicubic + Bilinear) and < 4x4 luma tap SkippedFewPixels.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuActivePictureBoundsParityAndTinyRectSkippedFewPixels)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuActivePictureBoundsParityAndTinyRectSkippedFewPixels)
		{
			const int frameW = 1920, frameH = 1080;
			const double s = 2.0;
			const int w = static_cast<int>(frameW / s), h = static_cast<int>(frameH / s);
			const double tx = 2.5, ty = 0.0;
			const int barSrc = 200;
			const int barEng = static_cast<int>(barSrc / s);
			Rect activePic;
			activePic.left = 0; activePic.top = barSrc; activePic.right = frameW; activePic.bottom = frameH - barSrc;
			const Rect fullPic = Pic(frameW, frameH);
			const std::vector<Wave> waves = MakeWaves(77, s, 90.0);

			auto stampCheckerBars = [&](std::vector<uint8_t>& img) {
				for (int y = 0; y < h; ++y)
				{
					if (y >= barEng && y < h - barEng) continue;
					for (int x = 0; x < w; ++x)
						img[static_cast<size_t>(y) * w + x] = (((x / 2) ^ (y / 2)) & 1) ? 235u : 20u;
				}
			};

			Eq eq;
			for (const double noise : { 1.0, 18.0 })
			{
				std::vector<uint8_t> A = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, 0.0, 0.0)), 1.0, 0.0, 501, noise));
				std::vector<uint8_t> B = To8(RenderD(w, h, s, std::vector<Layer>(1, Shifted(waves, tx, ty)), 1.0, 0.0, 502, noise));
				stampCheckerBars(A);
				stampCheckerBars(B);
				const LumaPairView view = View8(A, B, w, h, s);
				const Params start = Translation(tx + 0.7, -0.35);

				for (const RefineInterp interp : { RefineInterp::Bicubic, RefineInterp::Bilinear })
				{
					RefineOptions opt;
					opt.interp = interp;
					const RefineResult rActive = Both(eq, "active-strip", start, view, activePic, InlierMask(), opt);
					Assert::IsTrue(rActive.status == RefineStatus::Refined, L"GPU active-strip must refine cleanly");
					const double errActive = std::hypot(rActive.model.h[2] - tx, rActive.model.h[5] - ty);
					Assert::IsTrue(errActive <= (noise > 10.0 ? 0.20 : 0.06), L"GPU active-strip must recover sub-pixel pan");

					// Same-input negative control: full-frame rect suffers stationary matte pull.
					const RefineResult rFull = Both(eq, "full-matte-neg", start, view, fullPic, InlierMask(), opt);
					const double errFull = std::hypot(rFull.model.h[2] - tx, rFull.model.h[5] - ty);
					Assert::IsTrue(rFull.status != RefineStatus::Refined || errFull > errActive + 0.25,
						L"negative control: full-frame rect must suffer stationary matte pull on GPU");
				}

				// < 4x4 luma taps: Both() asserts GPU status == CPU status == SkippedFewPixels.
				Rect tinyPic;
				tinyPic.left = 0; tinyPic.top = 0; tinyPic.right = 6; tinyPic.bottom = 6;
				const RefineResult rTiny = Both(eq, "tiny-rect", start, view, tinyPic, InlierMask(), RefineOptions());
				Assert::IsTrue(rTiny.status == RefineStatus::SkippedFewPixels,
					L"GPU active rect with < 4x4 luma taps must return SkippedFewPixels");
			}
			Report("active-picture bounds", eq);
		}
	};
}
