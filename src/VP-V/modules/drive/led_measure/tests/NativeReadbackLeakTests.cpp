// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-DRIVE SCO-D-5: LedDrive::NativeTexReadback's destructor only releases the native D3D11 objects; the pl_tex
// wrappers (pl_d3d11_wrap) are destroyed by Release(gpu) alone, so a readback destroyed without Release(gpu) leaks
// them silently. The pinned contract (sw-drive-spec): the destructor, when `owner` is still set, logs
// "native readback destroyed without Release(gpu): D3D11 wrappers leaked", asserts in debug builds, and increments
// a process-wide counter, static unsigned long long LeakedOnDestroyCount(). The spec leaves the class spelling to
// blue ("NativeReadback::LeakedOnDestroyCount()"); this file uses the destructor's own class,
// LedDrive::NativeTexReadback::LeakedOnDestroyCount() - the integrator aligns the one spelling below with blue's.
// RED at the base: LeakedOnDestroyCount does not exist (the file does not compile; the red phase excludes it).
// The debug assert would end the test host, so the destroy-without-Release half runs on the release-build path only
// (the train builds and runs x64 Release); a debug build fails the test visibly instead of skipping it.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <memory>

namespace VideoProcessorTest
{
	namespace
	{
		unsigned long long Leaked()
		{
			return LedDrive::NativeTexReadback::LeakedOnDestroyCount();
		}
	}

	TEST_CLASS(NativeReadbackLeakTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(DestroyWithoutReleaseIsCountedAndReleaseFirstIsNot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DestroyWithoutReleaseIsCountedAndReleaseFirstIsNot)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			pl_gpu gpu = fixture.Gpu();
			const unsigned long long start = Leaked();

			// Negative controls (rule 14): the counter is not simply bumped by every destruction.
			{
				LedDrive::NativeTexReadback released;
				Assert::IsTrue(released.Create(gpu, 2, 4, 4, DXGI_FORMAT_R32_FLOAT), L"Create");
				released.Release(gpu);
			}
			Assert::AreEqual(start, Leaked(), L"Release(gpu) before destruction: nothing leaked, nothing counted");
			{
				LedDrive::NativeTexReadback never;
			}
			Assert::AreEqual(start, Leaked(), L"a readback never created owns no wrappers: nothing counted");

#ifdef NDEBUG
			// The leak: wrappers created, the readback destroyed without Release(gpu). The wrapper handles are kept so
			// the test can destroy them itself afterwards (each wrapper holds its own reference to its texture).
			pl_tex wrappers[2] = { nullptr, nullptr };
			{
				auto leaking = std::make_unique<LedDrive::NativeTexReadback>();
				Assert::IsTrue(leaking->Create(gpu, 2, 4, 4, DXGI_FORMAT_R32_FLOAT), L"Create");
				wrappers[0] = leaking->Target(0);
				wrappers[1] = leaking->Target(1);
				Assert::IsTrue(wrappers[0] != nullptr && wrappers[1] != nullptr, L"setup: both slots have wrappers");
				leaking.reset();
			}
			const unsigned long long afterLeak = Leaked();
			for (pl_tex& wrapper : wrappers)
				pl_tex_destroy(gpu, &wrapper);
			Assert::AreEqual(start + 1, afterLeak, L"destroyed without Release(gpu): counted once (with the visible log line)");
#else
			Assert::Fail(L"SCO-D-5: the destroy-without-Release half runs on the release-build path only (debug asserts)");
#endif
		}
	};
}
