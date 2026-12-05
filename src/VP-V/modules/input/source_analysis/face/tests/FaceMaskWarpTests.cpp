// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face (brief C): CPU reference (ONNX Runtime CPU EP) vs DirectML EP on a D3D12 device created on the
// WARP software adapter (no hardware adapter touched):
//   - FaceMaskWarpTests (Category "GpuWarp", runs in every default WARP sweep without VP_FACE_MODEL):
//       * a PLUMBING smoke on the constant-head stub (StubKind::ValidTwoFaces: every head is a constant plus ReduceMean(input) * 0,
//         so no head depends on the input): DirectML-WARP session creation, WARP adapter selection, decode / map / pack. It is
//         NOT a parity check: identical constants on both backends say nothing about the arithmetic;
//       * the real CPU-vs-WARP parity on StubKind::InputDependentHeads (every head = Sigmoid(Conv(input))): both backends match
//         an analytical double-precision reference within a derived float32 bound, on two inputs whose heads differ.
//   - FaceMaskWarpCorpusTests (Category "Corpus", guarded 1:1 by HardwarePrerequisites::RequireOrSkip(Kind::Corpus)): verifies
//     CPU EP vs DirectML-WARP parity on the full YuNet 2026may ONNX model across the procedural two-face and no-face 1080p fixtures.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <VP-V/modules/input/source_analysis/face/FaceDetector.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <dxgi1_4.h>
#include <wrl/client.h>
#pragma comment(lib, "dxgi.lib")

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		FaceMask::DetectorConfig WarpTestConfig(FaceMask::Backend b, const std::wstring& modelPath, int maxModelWidth = 640)
		{
			FaceMask::DetectorConfig c;
			c.backend = b;
			c.runtimeDir = FaceFixture::RuntimeDir();
			c.modelPath = modelPath;
			c.maxModelWidth = maxModelWidth;
			return c;
		}

		std::wstring WarpWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		struct ParityRun {
			FaceMask::RawHeads raw;
			std::vector<FaceMask::Box> faces;
			std::vector<uint8_t> bytes;
		};

		ParityRun ExecuteDetectorRun(FaceMask::Detector& d, const FaceFixture::Plane& plane, int maxModelWidth = 640)
		{
			ParityRun r;
			FaceMask::ModelInput in;
			Assert::IsTrue(FaceMask::BuildModelInput(plane.View(1), maxModelWidth, in));
			Assert::IsTrue(d.RunRaw(in, r.raw), WarpWide("run: " + d.LastError()).c_str());
			Assert::IsTrue(FaceMask::DecodeYuNet(r.raw.View(), r.raw.modelW, r.raw.modelH, FaceMask::DecodeParams(), r.faces));
			FaceMask::MapToSource(r.faces, in, plane.width, plane.height);
			FaceMask::Grid g; g.width = plane.width; g.height = plane.height;
			FaceMask::Pack(g, r.faces, FaceMask::kDetectorRan, r.bytes);
			return r;
		}

		// D7: the DXGI LUID packed into DetectorConfig::adapterLuid as (HighPart << 32) | LowPart (0 = unknown).
		uint64_t PackLuid(const LUID& l)
		{
			return (static_cast<uint64_t>(static_cast<uint32_t>(l.HighPart)) << 32) | static_cast<uint64_t>(l.LowPart);
		}

		// The WARP adapter's packed LUID and description (the render adapter of a WARP-only rig).
		bool WarpAdapter(uint64_t* luid, std::string* description)
		{
			Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
			if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(factory.GetAddressOf()))))
				return false;
			Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
			DXGI_ADAPTER_DESC desc = {};
			if (FAILED(factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(warp.GetAddressOf())))
				|| FAILED(warp->GetDesc(&desc)))
				return false;
			*luid = PackLuid(desc.AdapterLuid);
			description->clear();
			for (const wchar_t* p = desc.Description; *p; ++p)
				description->push_back(*p < 128 ? static_cast<char>(*p) : '?');
			return true;
		}

		// A LUID that no adapter of this machine has (derived from the enumeration, not assumed): the largest packed value not taken.
		uint64_t UnusedLuid()
		{
			std::vector<uint64_t> taken;
			Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
			if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(factory.GetAddressOf()))))
			{
				Microsoft::WRL::ComPtr<IDXGIAdapter1> ad;
				for (UINT i = 0; factory->EnumAdapters1(i, ad.ReleaseAndGetAddressOf()) == S_OK; ++i)
				{
					DXGI_ADAPTER_DESC1 d = {};
					if (SUCCEEDED(ad->GetDesc1(&d)))
						taken.push_back(PackLuid(d.AdapterLuid));
				}
				Microsoft::WRL::ComPtr<IDXGIAdapter> warp;
				DXGI_ADAPTER_DESC wd = {};
				if (SUCCEEDED(factory->EnumWarpAdapter(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(warp.GetAddressOf())))
					&& SUCCEEDED(warp->GetDesc(&wd)))
					taken.push_back(PackLuid(wd.AdapterLuid));
			}
			uint64_t v = ~uint64_t(0);
			while (std::find(taken.begin(), taken.end(), v) != taken.end())
				--v;
			return v;
		}

		std::string ReadSource(const std::wstring& path)
		{
			std::ifstream in(path.c_str(), std::ios::binary);
			std::ostringstream ss;
			ss << in.rdbuf();
			return ss.str();
		}

		void AssertCpuWarpParity(const ParityRun& cpu, const ParityRun& warp, const wchar_t* what)
		{
			float maxDiff = 0.0f;
			for (int i = 0; i < 3; ++i)
			{
				const std::vector<float>* a[3] = { &cpu.raw.cls[i], &cpu.raw.obj[i], &cpu.raw.bbox[i] };
				const std::vector<float>* b[3] = { &warp.raw.cls[i], &warp.raw.obj[i], &warp.raw.bbox[i] };
				for (int k = 0; k < 3; ++k)
				{
					Assert::AreEqual(a[k]->size(), b[k]->size(), what);
					for (size_t j = 0; j < a[k]->size(); ++j)
						maxDiff = (std::max)(maxDiff, std::fabs((*a[k])[j] - (*b[k])[j]));
				}
			}
			Logger::WriteMessage((std::string("face.mask CPU vs DirectML-WARP max |head diff| = ") + std::to_string(maxDiff)).c_str());
			Assert::IsTrue(maxDiff < 2e-3f, (std::wstring(what) + L": raw heads agree").c_str());
			Assert::AreEqual(cpu.faces.size(), warp.faces.size(), (std::wstring(what) + L": same faces").c_str());
			for (size_t i = 0; i < cpu.faces.size(); ++i)
			{
				Assert::IsTrue(FaceMask::IoU(cpu.faces[i], warp.faces[i]) > 0.98f, L"same boxes");
				Assert::AreEqual(cpu.faces[i].score, warp.faces[i].score, 2e-3f, L"same scores");
			}
			Assert::AreEqual(cpu.bytes.size(), warp.bytes.size());
			int worst = 0;
			for (size_t i = FaceMask::kFixedBytes; i < cpu.bytes.size(); ++i)
				worst = (std::max)(worst, std::abs(int(cpu.bytes[i]) - int(warp.bytes[i])));
			Assert::IsTrue(worst <= 1, (std::wstring(what) + L": cells and soft mask within one code").c_str());
		}

		// ---- StubKind::InputDependentHeads: analytical reference and its derived float32 bound ---------------------------------
		const int kDependentStrides[3] = { 8, 16, 32 };

		const std::vector<float>& Head(const FaceMask::RawHeads& r, int head, int si)
		{
			return head == 0 ? r.cls[si] : head == 1 ? r.obj[si] : r.bbox[si];
		}

		// The law of FaceFixture::DependentLaw evaluated in double on the exact float32 input and float32 weights the sessions get.
		std::vector<double> DependentReference(const FaceMask::ModelInput& in, int head, int si)
		{
			const int s = kDependentStrides[si];
			const int cols = in.width / s, rows = in.height / s, m = FaceFixture::DependentHeadChannels(head);
			const size_t plane = size_t(in.width) * size_t(in.height);
			std::vector<double> out(size_t(m) * size_t(rows) * size_t(cols));
			for (int ch = 0; ch < m; ++ch)
			{
				const double w = double(FaceFixture::DependentWeight(head, ch, s));
				const double b = double(FaceFixture::DependentLaw(head, ch).bias);
				for (int r = 0; r < rows; ++r)
					for (int c = 0; c < cols; ++c)
					{
						double sum = 0.0;
						for (int p = 0; p < 3; ++p)
							for (int y = 0; y < s; ++y)
								for (int x = 0; x < s; ++x)
									sum += w * double(in.planes[size_t(p) * plane + size_t(r * s + y) * size_t(in.width) + size_t(c * s + x)]);
						const double z = sum + b;
						out[(size_t(ch) * size_t(rows) + size_t(r)) * size_t(cols) + size_t(c)] = 1.0 / (1.0 + std::exp(-z));
					}
			}
			return out;
		}

		// Derived bound for |backend - reference| on one head (one backend; not fitted to any run):
		//   pre-activation z = sum of N = 3 s^2 products w * x plus the bias. Any float32 evaluation order (sequential, pairwise,
		//   blocked GEMM, FMA) is within (N + 2) u (sum |w x| + |b|) of the exact value (first-order bound: N - 1 additions,
		//   one rounding per product, the bias add), u = 2^-24 the float32 unit roundoff. sum |w x| <= |gain| * max(x), because
		//   every weight is gain / (3 s^2) and x <= max over both inputs (<= 255).
		//   Sigmoid has slope <= 1/4, so the output error is <= errZ / 4, plus the activation's own approximation error.
		//   kActivationBudget = 2^-16 (~256 ulp at 1.0) is the assumed ceiling for the approximated float32 logistic
		//   implementations (ORT MLAS on CPU, DirectML on WARP); it is an assumption stated here, not a value read from a run.
		double DependentBound(const FaceMask::ModelInput& a, const FaceMask::ModelInput& b, int head, int si)
		{
			const double u = std::ldexp(1.0, -24);
			const double kActivationBudget = std::ldexp(1.0, -16);
			const int s = kDependentStrides[si];
			const double n = 3.0 * double(s) * double(s);
			double maxX = 0.0;
			for (float v : a.planes) maxX = (std::max)(maxX, double(std::fabs(v)));
			for (float v : b.planes) maxX = (std::max)(maxX, double(std::fabs(v)));
			double bound = 0.0;
			for (int ch = 0; ch < FaceFixture::DependentHeadChannels(head); ++ch)
			{
				const FaceFixture::DependentHeadLaw law = FaceFixture::DependentLaw(head, ch);
				const double zMag = std::fabs(double(law.gain)) * maxX + std::fabs(double(law.bias));
				const double errZ = (n + 2.0) * u * zMag;
				bound = (std::max)(bound, 0.25 * errZ + kActivationBudget);
			}
			return bound;
		}

		void AssertHeadNearReference(const std::vector<float>& got, const std::vector<double>& ref, double bound, const std::wstring& what)
		{
			Assert::AreEqual(ref.size(), got.size(), (what + L": head size").c_str());
			double worst = 0.0;
			for (size_t k = 0; k < ref.size(); ++k)
				worst = (std::max)(worst, std::fabs(double(got[k]) - ref[k]));
			Logger::WriteMessage((std::string("face.mask input-dependent stub |head - reference| = ") + std::to_string(worst) +
				" (bound " + std::to_string(bound) + ")").c_str());
			Assert::IsTrue(worst <= bound, (what + L": within the derived float32 bound of the reference").c_str());
		}
	}

	TEST_CLASS(FaceMaskWarpTests)
	{
	public:
		// Plumbing smoke only (formerly SyntheticYuNetHeadsMatchBetweenCpuAndDirectMlOnWarp, which claimed a parity it could not
		// test): the ValidTwoFaces stub's heads are constants (Add(const, ReduceMean(input) * 0)), so equal heads on CPU and WARP
		// prove the sessions open on the right adapters and the decode / map / pack path runs, not that the arithmetic agrees.
		// The parity check is InputDependentStubHeadsMatchCpuReferenceAndDirectMlOnWarp below.
		BEGIN_TEST_METHOD_ATTRIBUTE(ConstantHeadStubOpensAndDecodesOnCpuAndDirectMlWarpPlumbingSmoke)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConstantHeadStubOpensAndDecodesOnCpuAndDirectMlWarpPlumbingSmoke)
		{
			const FaceFixture::TempStubModel stub(128, 128, FaceFixture::StubKind::ValidTwoFaces);
			FaceMask::Detector cpu, warp;
			Assert::IsTrue(cpu.Open(WarpTestConfig(FaceMask::Backend::Cpu, stub.path, 128)),
				WarpWide("CPU stub opens: " + cpu.LastError()).c_str());
			Assert::IsTrue(warp.Open(WarpTestConfig(FaceMask::Backend::DirectMlWarp, stub.path, 128)),
				WarpWide("DirectML on WARP opens: " + warp.LastError()).c_str());
			Assert::IsTrue(warp.DeviceName().find("WARP") != std::string::npos, L"the WARP adapter, never a hardware one");

			const FaceFixture::Plane plane = FaceFixture::UniformPlane(256, 256, 502u);
			const ParityRun cRun = ExecuteDetectorRun(cpu, plane, 128);
			const ParityRun wRun = ExecuteDetectorRun(warp, plane, 128);
			Assert::AreEqual(size_t(2), cRun.faces.size(), L"synthetic graph emits two faces");
			AssertCpuWarpParity(cRun, wRun, L"synthetic two-face stub (plumbing: constant heads)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(InputDependentStubHeadsMatchCpuReferenceAndDirectMlOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(InputDependentStubHeadsMatchCpuReferenceAndDirectMlOnWarp)
		{
			const FaceFixture::TempStubModel stub(128, 128, FaceFixture::StubKind::InputDependentHeads);
			FaceMask::Detector cpu, warp;
			Assert::IsTrue(cpu.Open(WarpTestConfig(FaceMask::Backend::Cpu, stub.path, 128)),
				WarpWide("CPU input-dependent stub opens: " + cpu.LastError()).c_str());
			Assert::IsTrue(warp.Open(WarpTestConfig(FaceMask::Backend::DirectMlWarp, stub.path, 128)),
				WarpWide("DirectML on WARP opens: " + warp.LastError()).c_str());
			Assert::IsTrue(warp.DeviceName().find("WARP") != std::string::npos, L"the WARP adapter, never a hardware one");

			// Two inputs with different content: a flat mid-grey and a noisy diagonal gradient (both 256x256 -> model 128x128).
			const FaceFixture::Plane flat = FaceFixture::UniformPlane(256, 256, 502u);
			FaceFixture::Canvas canvas(256, 256, 0.0);
			canvas.Gradient(20.0, 230.0);
			canvas.Noise(16.0, 777u);
			const FaceFixture::Plane ramp = canvas.ToLuma10();
			FaceMask::ModelInput inFlat, inRamp;
			Assert::IsTrue(FaceMask::BuildModelInput(flat.View(1), 128, inFlat));
			Assert::IsTrue(FaceMask::BuildModelInput(ramp.View(2), 128, inRamp));

			FaceMask::RawHeads cFlat, wFlat, cRamp, wRamp;
			Assert::IsTrue(cpu.RunRaw(inFlat, cFlat), WarpWide("cpu run: " + cpu.LastError()).c_str());
			Assert::IsTrue(warp.RunRaw(inFlat, wFlat), WarpWide("warp run: " + warp.LastError()).c_str());
			Assert::IsTrue(cpu.RunRaw(inRamp, cRamp), WarpWide("cpu run: " + cpu.LastError()).c_str());
			Assert::IsTrue(warp.RunRaw(inRamp, wRamp), WarpWide("warp run: " + warp.LastError()).c_str());

			for (int head = 0; head < 3; ++head)
				for (int si = 0; si < 3; ++si)
				{
					const std::vector<double> refFlat = DependentReference(inFlat, head, si);
					const std::vector<double> refRamp = DependentReference(inRamp, head, si);
					const double bound = DependentBound(inFlat, inRamp, head, si);
					const std::wstring what = L"head " + std::to_wstring(head) + L" stride index " + std::to_wstring(si);

					// Negative control (input dependence): the two references differ by more than twice the bound somewhere, so a
					// backend whose heads ignored the input could not stay within the bound of both references.
					double interInput = 0.0;
					for (size_t k = 0; k < refFlat.size(); ++k)
						interInput = (std::max)(interInput, std::fabs(refFlat[k] - refRamp[k]));
					Assert::IsTrue(interInput > 2.0 * bound, (what + L": the two inputs give different heads").c_str());

					AssertHeadNearReference(Head(cFlat, head, si), refFlat, bound, what + L" cpu flat");
					AssertHeadNearReference(Head(wFlat, head, si), refFlat, bound, what + L" warp flat");
					AssertHeadNearReference(Head(cRamp, head, si), refRamp, bound, what + L" cpu ramp");
					AssertHeadNearReference(Head(wRamp, head, si), refRamp, bound, what + L" warp ramp");
				}

			// Negative control (why the old test was only plumbing): the constant-head stub gives bit-identical heads for these
			// two different inputs, so a parity check on it cannot see the arithmetic.
			const FaceFixture::TempStubModel constant(128, 128, FaceFixture::StubKind::ValidTwoFaces);
			FaceMask::Detector constCpu;
			Assert::IsTrue(constCpu.Open(WarpTestConfig(FaceMask::Backend::Cpu, constant.path, 128)),
				WarpWide("CPU constant stub opens: " + constCpu.LastError()).c_str());
			FaceMask::RawHeads kFlat, kRamp;
			Assert::IsTrue(constCpu.RunRaw(inFlat, kFlat), WarpWide("constant stub run: " + constCpu.LastError()).c_str());
			Assert::IsTrue(constCpu.RunRaw(inRamp, kRamp), WarpWide("constant stub run: " + constCpu.LastError()).c_str());
			for (int head = 0; head < 3; ++head)
				for (int si = 0; si < 3; ++si)
					Assert::IsTrue(Head(kFlat, head, si) == Head(kRamp, head, si), L"the constant-head stub ignores its input");
		}

		// D7 (P-MOTION 2026-12-05): the production DirectML backend opens ONLY on the render adapter, named by its LUID
		// (DetectorConfig::adapterLuid, 0 = unknown). On a WARP-only rig the render adapter is WARP: the session opens there and is
		// named by the adapter's own description; an unknown (0) or absent LUID is a visible absence with no session, never a walk
		// to another adapter (FaceDetector.h: no silent CPU run); a rebind re-opens on the LUID given. The 0..7 device-index probe
		// is gone (structural check on the source: the index-based EP export is never looked up, the adapter is found by LUID).
		BEGIN_TEST_METHOD_ATTRIBUTE(DirectMlOpensOnlyOnTheRenderAdapterLuidAndNeverProbesAnother)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DirectMlOpensOnlyOnTheRenderAdapterLuidAndNeverProbesAnother)
		{
			uint64_t warpLuid = 0;
			std::string warpDescription;
			Assert::IsTrue(WarpAdapter(&warpLuid, &warpDescription) && warpLuid != 0 && !warpDescription.empty(),
				L"premise: the WARP adapter and its LUID");
			const uint64_t absentLuid = UnusedLuid();
			Assert::IsTrue(absentLuid != 0 && absentLuid != warpLuid, L"premise: a LUID no adapter has");

			const FaceFixture::TempStubModel stub(128, 128, FaceFixture::StubKind::ValidTwoFaces);
			FaceMask::Detector cpu;
			Assert::IsTrue(cpu.Open(WarpTestConfig(FaceMask::Backend::Cpu, stub.path, 128)),
				WarpWide("CPU stub opens: " + cpu.LastError()).c_str());
			FaceMask::DetectorConfig onWarp = WarpTestConfig(FaceMask::Backend::DirectMl, stub.path, 128);
			onWarp.adapterLuid = warpLuid;
			FaceMask::DetectorConfig unknown = onWarp;
			unknown.adapterLuid = 0;
			FaceMask::DetectorConfig absent = onWarp;
			absent.adapterLuid = absentLuid;
			Assert::AreEqual(uint64_t(0), FaceMask::DetectorConfig().adapterLuid, L"the default is unknown (0)");

			// (1) The render adapter's LUID: the production backend opens on it and names it.
			FaceMask::Detector d;
			Assert::IsTrue(d.Open(onWarp), WarpWide("DirectML on the render adapter (WARP) opens: " + d.LastError()).c_str());
			Assert::IsTrue(d.IsOpen() && d.State() == FaceMask::Absence::None);
			Assert::IsTrue(d.DeviceName().find(warpDescription) != std::string::npos,
				WarpWide("the device is named by the adapter's description, got: " + d.DeviceName()).c_str());
			const FaceFixture::Plane plane = FaceFixture::UniformPlane(256, 256, 502u);
			AssertCpuWarpParity(ExecuteDetectorRun(cpu, plane, 128), ExecuteDetectorRun(d, plane, 128), L"DirectML on the render LUID");

			// (2) Unknown (0) and (3) absent LUIDs: Open fails visibly, no session, never another adapter. The same Detector that was
			// open on WARP is closed by a rebind it cannot honour (it never stays on the old adapter).
			const FaceMask::DetectorConfig* refused[2] = { &unknown, &absent };
			const wchar_t* refusedWhat[2] = { L"LUID 0 (render adapter unknown)", L"a LUID no adapter has (render adapter not found)" };
			for (int k = 0; k < 2; ++k)
			{
				Assert::IsFalse(d.Open(*refused[k]), refusedWhat[k]);
				Assert::IsFalse(d.IsOpen(), (std::wstring(refusedWhat[k]) + L": no session").c_str());
				Assert::IsTrue(d.State() != FaceMask::Absence::None, (std::wstring(refusedWhat[k]) + L": a visible absence").c_str());
				Assert::IsTrue(d.LastError().find("render adapter") != std::string::npos,
					WarpWide("the reason names the render adapter, got: " + d.LastError()).c_str());
				FaceMask::Detector fresh;
				Assert::IsFalse(fresh.Open(*refused[k]), refusedWhat[k]);
				Assert::IsFalse(fresh.IsOpen(), (std::wstring(refusedWhat[k]) + L": a fresh detector opens nothing either").c_str());
			}

			// (4) Rebind: the same Detector re-opens on the LUID it is given.
			Assert::IsTrue(d.Open(onWarp), WarpWide("rebind to the render adapter re-opens: " + d.LastError()).c_str());
			Assert::IsTrue(d.IsOpen() && d.DeviceName().find(warpDescription) != std::string::npos, L"re-opened on that adapter");

			// (5) Structural: no device-index probe remains. The index-based DirectML EP entry point is the only way to bind a device by
			// its DXGI enumeration index, so the production source never looks it up; the adapter is found by its LUID.
			const std::wstring src = FaceFixture::RepoRoot() + L"\\src\\VP-V\\modules\\input\\source_analysis\\face\\FaceDetector.cpp";
			const std::string text = ReadSource(src);
			Assert::IsFalse(text.empty(), L"premise: FaceDetector.cpp is readable from the repo tree");
			Assert::IsTrue(text.find("\"OrtSessionOptionsAppendExecutionProvider_DML\"") == std::string::npos,
				L"the index-based DirectML EP export is never looked up (no 0..7 probe)");
			Assert::IsTrue(text.find("EnumAdapterByLuid") != std::string::npos, L"the adapter is found by its LUID");
		}
	};

	TEST_CLASS(FaceMaskWarpCorpusTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FaceMaskCpuReferenceMatchesDirectMlOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FaceMaskCpuReferenceMatchesDirectMlOnWarp)
		{
			std::string missing;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"FaceMaskCpuReferenceMatchesDirectMlOnWarp", FaceFixture::HasModelFile(missing), missing))
				return;

			const std::wstring model = FaceFixture::ModelPath();
			FaceMask::Detector cpu, warp;
			Assert::IsTrue(cpu.Open(WarpTestConfig(FaceMask::Backend::Cpu, model, 640)),
				WarpWide("CPU reference opens: " + cpu.LastError()).c_str());
			Assert::IsTrue(warp.Open(WarpTestConfig(FaceMask::Backend::DirectMlWarp, model, 640)),
				WarpWide("DirectML on WARP opens: " + warp.LastError()).c_str());
			Assert::IsTrue(warp.DeviceName().find("WARP") != std::string::npos, L"the WARP adapter, never a hardware one");

			const FaceFixture::Plane face = FaceFixture::FacePlane1080();
			const ParityRun c1 = ExecuteDetectorRun(cpu, face, 640), w1 = ExecuteDetectorRun(warp, face, 640);
			Assert::AreEqual(size_t(2), c1.faces.size(), L"the reference finds the two drawn faces");
			AssertCpuWarpParity(c1, w1, L"face fixture");

			const FaceFixture::Plane none = FaceFixture::NoFacePlane1080();
			const ParityRun c0 = ExecuteDetectorRun(cpu, none, 640), w0 = ExecuteDetectorRun(warp, none, 640);
			Assert::AreEqual(size_t(0), c0.faces.size());
			AssertCpuWarpParity(c0, w0, L"no-face fixture");
		}
	};
}
