// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face (brief C): CPU reference (ONNX Runtime CPU EP) vs DirectML EP on a D3D12 device created on the
// WARP software adapter (no hardware adapter touched):
//   - FaceMaskWarpTests (Category "GpuWarp", runs in every default WARP sweep without VP_FACE_MODEL): verifies DirectML-WARP
//     session creation, WARP adapter selection, raw head parity, box IoU/score parity, and packed payload parity against CPU EP
//     on a programmatic 9-head YuNet stub graph.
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
	}

	TEST_CLASS(FaceMaskWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SyntheticYuNetHeadsMatchBetweenCpuAndDirectMlOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SyntheticYuNetHeadsMatchBetweenCpuAndDirectMlOnWarp)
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
			AssertCpuWarpParity(cRun, wRun, L"synthetic two-face stub");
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
