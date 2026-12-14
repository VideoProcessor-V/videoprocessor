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
//   - FaceMaskWarpTests::FaceOpenRetriesAtReconcileNeverPerFrameAndALuidChangeRecreates (GpuWarp, P-MOTION PORT2): the face producer
//     whose DirectML open failed for the render adapter (LUID unknown / not found) re-opens only at a Reconcile, never per frame,
//     and keeps the "render adapter" reason visible until it opens; a LUID change recreates it on exactly that adapter.
//   - FaceMaskWarpCorpusTests (Category "Corpus", guarded 1:1 by HardwarePrerequisites::RequireOrSkip(Kind::Corpus)): verifies
//     CPU EP vs DirectML-WARP parity on the full YuNet 2026may ONNX model across the procedural two-face and no-face 1080p fixtures.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <ConfigFile.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/face/FaceDetector.h>
#include <VP-V/modules/input/source_analysis/face/FaceMaskFill.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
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

		// P-MOTION PORT2: the face half of SkeletonModule::ApplyFace (the Reconcile), as the contract states it, on a producer the test
		// owns: no producer or a changed render-adapter LUID makes a new producer for that LUID (the old one stops); an unchanged LUID
		// re-opens the producer only when NeedsReopen(). The wiring of the real ApplyFace is checked on the source below (a unit-test
		// host cannot reach the device step there: the production producer resolves the runtime and model from the exe's directory).
		// Returns true when it made a new producer.
		bool ReconcileFace(std::shared_ptr<FaceMask::Producer>& p, const FaceMask::DetectorConfig& base, uint64_t luid)
		{
			if (!p || p->Config().adapterLuid != luid)
			{
				if (p)
					p->Stop();
				FaceMask::DetectorConfig cfg = base;
				cfg.adapterLuid = luid;
				p = std::make_shared<FaceMask::Producer>(cfg, false);
				return true;
			}
			if (p->NeedsReopen())
				p->Reopen(luid);
			return false;
		}

		// One frame through the producer (synchronous producer: Offer runs it) and its stored result.
		FaceMask::Producer::Result OfferFrame(FaceMask::Producer& p, const FaceFixture::Plane& plane, uint64_t seq)
		{
			p.Offer(plane.View(seq));
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(seq, r), L"a synchronous producer has a result for the frame it was offered");
			return r;
		}

		// A test-owned copy of the stub model that can be hidden and restored (the producer's model path stays the same).
		struct MovableModel {
			std::wstring source, path;
			explicit MovableModel(const std::wstring& from) : source(from), path(from + L".reopen.onnx") { Restore(); }
			~MovableModel() { DeleteFileW(path.c_str()); }
			bool Restore() const { return CopyFileW(source.c_str(), path.c_str(), FALSE) != 0; }
			bool Hide() const { return DeleteFileW(path.c_str()) != 0; }
			MovableModel(const MovableModel&) = delete;
			MovableModel& operator=(const MovableModel&) = delete;
		};

		// The visible absence of a producer whose open failed for the render adapter: no product for the frame, the detector state
		// and its reason name the render adapter, the Fallbacks decision is engaged with it, the producer asks for a re-open, nothing
		// ran, and the device is never the WARP adapter.
		void AssertRenderAdapterAbsence(const FaceMask::Producer& p, const FaceMask::Producer::Result& r, const std::string& warpDescription,
			const wchar_t* what)
		{
			const std::wstring w(what);
			Assert::IsTrue(r.absence != FaceMask::Absence::None && r.bytes.empty(), (w + L": no product").c_str());
			Assert::IsTrue(p.DetectorState() != FaceMask::Absence::None, (w + L": the detector is not open").c_str());
			Assert::IsTrue(p.DetectorError().find("render adapter") != std::string::npos,
				(w + L": the reason names the render adapter, got: " + WarpWide(p.DetectorError())).c_str());
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, &p, true, false);
			Assert::IsTrue(d.engaged && d.reason.find("render adapter") != std::string::npos,
				(w + L": the Fallbacks line shows it, got: " + WarpWide(d.reason)).c_str());
			Assert::IsTrue(p.NeedsReopen(), (w + L": the producer asks for a re-open at the next Reconcile").c_str());
			Assert::AreEqual(uint64_t(0), p.Stats()->ran.load(), (w + L": the detector never ran").c_str());
			Assert::IsTrue(p.DeviceName().find(warpDescription) == std::string::npos, (w + L": never another adapter").c_str());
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

		// P-MOTION PORT2 (2026-12-05): a DirectML open that failed because the render adapter was unknown (LUID 0) or not found is
		// retried at the next Reconcile (SkeletonModule::ApplyFace: Producer::NeedsReopen() -> Producer::Reopen(luid)), never per frame,
		// and its "render adapter" reason stays visible until it opens; a LUID change recreates the producer on exactly that adapter.
		// Per-frame retries are made observable by hiding the model file between Reconciles: an open attempt then reports the
		// missing model instead of the render adapter (that sensitivity is shown by the Reconcile that does retry).
		BEGIN_TEST_METHOD_ATTRIBUTE(FaceOpenRetriesAtReconcileNeverPerFrameAndALuidChangeRecreates)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FaceOpenRetriesAtReconcileNeverPerFrameAndALuidChangeRecreates)
		{
			uint64_t warpLuid = 0;
			std::string warpDescription;
			Assert::IsTrue(WarpAdapter(&warpLuid, &warpDescription) && warpLuid != 0 && !warpDescription.empty(),
				L"premise: the WARP adapter and its LUID");
			const uint64_t absentLuid = UnusedLuid();
			Assert::IsTrue(absentLuid != 0 && absentLuid != warpLuid, L"premise: a LUID no adapter has");

			const FaceFixture::TempStubModel stub(128, 128, FaceFixture::StubKind::ValidTwoFaces);
			const MovableModel model(stub.path);
			Assert::IsTrue(GetFileAttributesW(model.path.c_str()) != INVALID_FILE_ATTRIBUTES, L"premise: the model copy exists");
			const FaceMask::DetectorConfig base = WarpTestConfig(FaceMask::Backend::DirectMl, model.path, 128);
			const FaceFixture::Plane plane = FaceFixture::UniformPlane(256, 256, 502u);
			uint64_t seq = 0;

			// (1) First Reconcile, render adapter unknown (LUID 0): a producer for LUID 0; its open fails visibly, no session.
			std::shared_ptr<FaceMask::Producer> p;
			Assert::IsTrue(ReconcileFace(p, base, 0), L"the first Reconcile makes the producer");
			FaceMask::Producer::Result r = OfferFrame(*p, plane, ++seq);
			AssertRenderAdapterAbsence(*p, r, warpDescription, L"(1) LUID 0");
			const FaceMask::Absence adapterAbsence = r.absence;

			// (2) Second Reconcile, LUID still 0: the same producer (no recreation), the retry fails the same way, still visible.
			const FaceMask::Producer* first = p.get();
			Assert::IsFalse(ReconcileFace(p, base, 0), L"an unchanged LUID keeps the producer");
			Assert::IsTrue(p.get() == first);
			r = OfferFrame(*p, plane, ++seq);
			AssertRenderAdapterAbsence(*p, r, warpDescription, L"(2) LUID 0 again");

			// (3) Frames without a Reconcile never re-open: with the model hidden, every frame keeps the render-adapter absence (an open
			// attempt would now report the missing model).
			Assert::IsTrue(model.Hide(), L"premise: the model copy can be hidden");
			const int framesWithoutReconcile = 4;
			for (int k = 0; k < framesWithoutReconcile; ++k)
			{
				r = OfferFrame(*p, plane, ++seq);
				Assert::IsTrue(r.absence == adapterAbsence, L"(3) a frame never re-opens: the absence is unchanged");
				AssertRenderAdapterAbsence(*p, r, warpDescription, L"(3) frames without a Reconcile");
			}
			Assert::AreEqual(uint64_t(seq), p->Stats()->offered.load(), L"(3) every frame reached the producer");

			// (3b) Sensitivity of (3): the next Reconcile does retry the open, and that attempt sees the hidden model.
			Assert::IsFalse(ReconcileFace(p, base, 0));
			Assert::IsTrue(p.get() == first);
			r = OfferFrame(*p, plane, ++seq);
			Assert::IsTrue(r.absence == FaceMask::Absence::NoModel,
				WarpWide("(3b) the Reconcile re-opened and found the model missing, got: " + p->DetectorError()).c_str());
			Assert::IsTrue(p->DetectorError().find("render adapter") == std::string::npos, L"(3b) the reason is the new one");
			Assert::IsTrue(model.Restore(), L"premise: the model copy is restored");

			// (4) The LUID becomes WARP's (the renderer's adapter is now known): a new producer for that LUID opens on WARP, the absence
			// is released, and nothing asks for a re-open.
			Assert::IsTrue(ReconcileFace(p, base, warpLuid), L"(4) a LUID change recreates the producer");
			Assert::AreEqual(warpLuid, p->Config().adapterLuid, L"(4) the new producer is for the render adapter's LUID");
			r = OfferFrame(*p, plane, ++seq);
			Assert::IsTrue(r.absence == FaceMask::Absence::None && !r.bytes.empty(),
				WarpWide("(4) the product is made on the render adapter: " + p->DetectorError()).c_str());
			Assert::IsTrue(p->DetectorState() == FaceMask::Absence::None);
			Assert::IsTrue(p->DeviceName().find(warpDescription) != std::string::npos,
				WarpWide("(4) on WARP, got: " + p->DeviceName()).c_str());
			Assert::IsFalse(p->NeedsReopen(), L"(4) open: no re-open asked");
			Assert::IsFalse(FaceMask::StatusDecision(true, p.get(), true, false).engaged, L"(4) the absence is released once open");
			Assert::IsFalse(ReconcileFace(p, base, warpLuid), L"(4) an unchanged LUID keeps the open producer");
			r = OfferFrame(*p, plane, ++seq);
			Assert::IsTrue(r.absence == FaceMask::Absence::None, L"(4) still served");
			Assert::AreEqual(uint64_t(2), p->Stats()->ran.load(), L"(4) both frames since the open ran");

			// (5) Negative control: the LUID changes from WARP to one no adapter has: the producer is recreated, its open fails visibly
			// and it never falls back to WARP (or any other adapter).
			const FaceMask::Producer* onWarp = p.get();
			Assert::IsTrue(ReconcileFace(p, base, absentLuid), L"(5) a LUID change recreates the producer");
			Assert::IsTrue(p.get() != onWarp && p->Config().adapterLuid == absentLuid, L"(5) a new producer for the new LUID");
			r = OfferFrame(*p, plane, ++seq);
			AssertRenderAdapterAbsence(*p, r, warpDescription, L"(5) a LUID no adapter has");

			// (6) Behavioral wiring check on the real SkeletonModule::ApplyFace via SetFaceDetectorFactoryForTesting:
			// SettingsApplied (LUID 0) + frame 1 -> openCalls == 1; frames 2..5 without reconcile -> openCalls == 1;
			// SettingsApplied (LUID 0) + frame 6 -> openCalls == 2 (NeedsReopen() -> Reopen(0));
			// GpuCreated(warpDevice) + frame 7 -> recreated producer with lastOpenedLuid == warpLuid.
			{
				struct ProbeState
				{
					std::atomic<int> made{ 0 };
					std::atomic<int> alive{ 0 };
					std::atomic<int> openCalls{ 0 };
					std::atomic<int> detectCalls{ 0 };
					std::atomic<uint64_t> lastOpenedLuid{ 0 };
				};
				class ProbeDetector final : public FaceMask::DetectorInterface
				{
				public:
					explicit ProbeDetector(std::shared_ptr<ProbeState> st) : st_(std::move(st))
					{
						++st_->made;
						++st_->alive;
					}
					~ProbeDetector() override { --st_->alive; }
					bool Open(const FaceMask::DetectorConfig& cfg) override
					{
						st_->lastOpenedLuid.store(cfg.adapterLuid, std::memory_order_release);
						++st_->openCalls;
						if (cfg.adapterLuid == 0)
						{
							open_ = false;
							state_ = FaceMask::Absence::NoDevice;
							error_ = FaceMask::kAdapterUnknownText;
							return false;
						}
						open_ = true;
						state_ = FaceMask::Absence::None;
						error_.clear();
						return true;
					}
					bool IsOpen() const override { return open_; }
					FaceMask::Absence State() const override { return state_; }
					std::string LastError() const override { return error_; }
					std::string DeviceName() const override { return open_ ? "probe-warp" : std::string(); }
					bool Detect(const FaceMask::ModelInput&, int, int, std::vector<FaceMask::Box>& faces, bool* truncated) override
					{
						faces.clear();
						if (truncated) *truncated = false;
						++st_->detectCalls;
						return true;
					}
					void RequestTerminate() override {}
				private:
					std::shared_ptr<ProbeState> st_;
					bool open_ = false;
					FaceMask::Absence state_ = FaceMask::Absence::None;
					std::string error_;
				};
				auto waitUntil = [](const std::function<bool()>& pred, std::chrono::milliseconds cap) {
					const auto end = std::chrono::steady_clock::now() + cap;
					while (!pred())
					{
						if (std::chrono::steady_clock::now() >= end) return pred();
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
					return true;
				};
				const FaceMask::RetireState retireBefore = FaceMask::RetireStatus();
				const std::shared_ptr<ProbeState> st = std::make_shared<ProbeState>();
				{
					struct ScopedApplyFaceHarness
					{
						int hostObj = 0;
						std::string cfgPath;
						std::atomic<uint64_t> clockUs{ 1000 };
						Vpv::Skeleton::SkeletonModule sk;
						ScopedApplyFaceHarness()
							: cfgPath(MakePath()),
							  sk([this](ConfigFile& c) { return c.Load(cfgPath, ConfigFile::ReadPolicy::Fresh); },
								 [this]() { return clockUs.fetch_add(100) + 100u; })
						{
							sk.SetWorkerThreadsForTesting(false);
							std::ofstream out(cfgPath, std::ios::binary | std::ios::trunc);
							out << "[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n";
						}
						~ScopedApplyFaceHarness()
						{
							RendererExtension::LifecycleFacts f;
							f.host = &hostObj;
							f.kind = RendererExtension::Lifecycle::GpuReleased;
							sk.OnLifecycle(f);
							VpFrameAnalysis::SourceFrameTap::UnregisterAll(&hostObj);
							std::remove(cfgPath.c_str());
						}
						static std::string MakePath()
						{
							static std::atomic<uint32_t> n{ 0 };
							char dir[MAX_PATH] = {};
							GetTempPathA(MAX_PATH, dir);
							return std::string(dir) + "vp-face-t32-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++n) + ".cfg";
						}
						void ApplySettings()
						{
							RendererExtension::LifecycleFacts f;
							f.host = &hostObj;
							f.kind = RendererExtension::Lifecycle::SettingsApplied;
							f.code = 0;
							sk.OnLifecycle(f);
						}
						void GpuCreated(ID3D11Device* dev)
						{
							RendererExtension::LifecycleFacts f;
							f.host = &hostObj;
							f.kind = RendererExtension::Lifecycle::GpuCreated;
							f.device = dev;
							sk.OnLifecycle(f);
						}
					} h;
					h.sk.SetFaceDetectorFactoryForTesting([st]() {
						return std::unique_ptr<FaceMask::DetectorInterface>(new ProbeDetector(st));
					});
					const FaceFixture::Plane tapPlane = FaceFixture::UniformPlane(64, 64, 502u);
					h.ApplySettings();
					Assert::AreEqual(1, st->made.load(), L"(6) SettingsApplied created one producer via factory");
					Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::Deliver(&h.hostObj, tapPlane.View(1)), L"(6) frame 1 delivered");
					Assert::IsTrue(waitUntil([&]() { return st->openCalls.load() >= 1; }, std::chrono::milliseconds(5000)),
						L"(6) frame 1 attempted Open(0)");
					Assert::AreEqual(1, st->openCalls.load(), L"(6) frame 1 openCalls == 1");
					Assert::AreEqual(uint64_t(0), st->lastOpenedLuid.load(), L"(6) frame 1 opened with LUID 0");
					for (uint64_t s = 2; s <= 5; ++s)
					{
						Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::Deliver(&h.hostObj, tapPlane.View(s)), L"(6) frame delivered");
						std::this_thread::sleep_for(std::chrono::milliseconds(15));
					}
					Assert::AreEqual(1, st->openCalls.load(), L"(6) frames 2..5 without reconcile never retry Open");
					Assert::AreEqual(1, st->made.load(), L"(6) producer not recreated on frames 2..5");
					h.ApplySettings();
					Assert::AreEqual(1, st->made.load(), L"(6) unchanged LUID 0 reuses producer and asks NeedsReopen -> Reopen(0)");
					Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::Deliver(&h.hostObj, tapPlane.View(6)), L"(6) frame 6 delivered");
					Assert::IsTrue(waitUntil([&]() { return st->openCalls.load() >= 2; }, std::chrono::milliseconds(5000)),
						L"(6) frame 6 after SettingsApplied retried Open(0)");
					Assert::AreEqual(2, st->openCalls.load(), L"(6) frame 6 openCalls == 2");
					Microsoft::WRL::ComPtr<ID3D11Device> d3dWarp;
					Assert::IsTrue(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
						D3D11_SDK_VERSION, &d3dWarp, nullptr, nullptr)) && d3dWarp != nullptr, L"(6) WARP D3D11 device");
					Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
					Microsoft::WRL::ComPtr<IDXGIAdapter> dxgiAdapter;
					DXGI_ADAPTER_DESC d3dDesc = {};
					Assert::IsTrue(SUCCEEDED(d3dWarp.As(&dxgiDev)) && SUCCEEDED(dxgiDev->GetAdapter(&dxgiAdapter)) &&
						SUCCEEDED(dxgiAdapter->GetDesc(&d3dDesc)), L"(6) WARP D3D11 adapter LUID");
					const uint64_t d3dWarpLuid = (static_cast<uint64_t>(static_cast<uint32_t>(d3dDesc.AdapterLuid.HighPart)) << 32) |
						static_cast<uint64_t>(d3dDesc.AdapterLuid.LowPart);
					Assert::AreEqual(warpLuid, d3dWarpLuid, L"(6) D3D11 WARP LUID matches DXGI WARP LUID");
					h.GpuCreated(d3dWarp.Get());
					Assert::AreEqual(2, st->made.load(), L"(6) GpuCreated(warp) recreated the face producer");
					Assert::IsTrue(VpFrameAnalysis::SourceFrameTap::Deliver(&h.hostObj, tapPlane.View(7)), L"(6) frame 7 delivered");
					Assert::IsTrue(waitUntil([&]() { return st->openCalls.load() >= 3 && st->detectCalls.load() >= 1; }, std::chrono::milliseconds(5000)),
						L"(6) recreated producer opened on WARP LUID and ran frame 7");
					Assert::AreEqual(warpLuid, st->lastOpenedLuid.load(), L"(6) lastOpenedLuid == warpLuid");
				}
				Assert::IsTrue(waitUntil([&]() { return FaceMask::RetireStatus().pending == retireBefore.pending && st->alive.load() == 0; },
					std::chrono::milliseconds(5000)), L"(6) reaper drained all retired probe producers");
			}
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
