// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face (brief C): the CPU reference (ONNX Runtime CPU EP) vs the DirectML EP on a D3D12 device made on the
// WARP adapter, on the procedural face and no-face fixtures: the raw YuNet heads agree to a small float tolerance and the published
// product (faces, cells, soft mask) agrees within one code step per cell. WARP only (no hardware adapter is touched).
#include "pch.h"
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <VP-V/modules/input/source_analysis/face/FaceDetector.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		FaceMask::DetectorConfig Config(FaceMask::Backend b)
		{
			FaceMask::DetectorConfig c;
			c.backend = b;
			c.runtimeDir = FaceFixture::RuntimeDir();
			c.modelPath = FaceFixture::ModelPath();
			return c;
		}
		std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		struct Run {
			FaceMask::RawHeads raw;
			std::vector<FaceMask::Box> faces;
			std::vector<uint8_t> bytes;
		};

		Run RunOn(FaceMask::Detector& d, const FaceFixture::Plane& plane)
		{
			Run r;
			FaceMask::ModelInput in;
			Assert::IsTrue(FaceMask::BuildModelInput(plane.codes->data(), plane.width, plane.height, plane.width, 6, 640, in));
			Assert::IsTrue(d.RunRaw(in, r.raw), W("run: " + d.LastError()).c_str());
			Assert::IsTrue(FaceMask::DecodeYuNet(r.raw.View(), r.raw.modelW, r.raw.modelH, FaceMask::DecodeParams(), r.faces));
			FaceMask::MapToSource(r.faces, in, plane.width, plane.height);
			FaceMask::Grid g; g.width = plane.width; g.height = plane.height;
			FaceMask::Pack(g, r.faces, FaceMask::kDetectorRan, r.bytes);
			return r;
		}

		void Compare(const Run& cpu, const Run& warp, const wchar_t* what)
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
						maxDiff = std::max(maxDiff, std::fabs((*a[k])[j] - (*b[k])[j]));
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
				worst = std::max(worst, std::abs(int(cpu.bytes[i]) - int(warp.bytes[i])));
			Assert::IsTrue(worst <= 1, (std::wstring(what) + L": cells and soft mask within one code").c_str());
		}
	}

	TEST_CLASS(FaceMaskWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FaceMaskCpuReferenceMatchesDirectMlOnWarp)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FaceMaskCpuReferenceMatchesDirectMlOnWarp)
		{
			FaceMask::Detector cpu, warp;
			Assert::IsTrue(cpu.Open(Config(FaceMask::Backend::Cpu)), W("CPU reference opens: " + cpu.LastError()).c_str());
			Assert::IsTrue(warp.Open(Config(FaceMask::Backend::DirectMlWarp)), W("DirectML on WARP opens: " + warp.LastError()).c_str());
			Assert::IsTrue(warp.DeviceName().find("WARP") != std::string::npos, L"the WARP adapter, never a hardware one");
			const FaceFixture::Plane face = FaceFixture::FacePlane1080();
			const Run c1 = RunOn(cpu, face), w1 = RunOn(warp, face);
			Assert::AreEqual(size_t(2), c1.faces.size(), L"the reference finds the two drawn faces");
			Compare(c1, w1, L"face fixture");
			const FaceFixture::Plane none = FaceFixture::NoFacePlane1080();
			const Run c0 = RunOn(cpu, none), w0 = RunOn(warp, none);
			Assert::AreEqual(size_t(0), c0.faces.size());
			Compare(c0, w0, L"no-face fixture");
		}
	};
}
