// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "CppUnitTest.h"

#include <VP-V/core/FallbackStatus.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/input/queue_timing/PulldownDetector.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvSeamAuditS2RedTests
{
	TEST_CLASS(SeamAuditS2ControlPlaneRedTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(S2_01_FallbackStatusRevisionMonotonic)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S2_01_FallbackStatusRevisionMonotonic)
		{
			FallbackStatus::Registry reg;
			const uint64_t r0 = reg.Revision();
			Assert::IsTrue(reg.Empty());

			// Clearing an already-empty registry must not bump Revision().
			reg.Clear();
			Assert::AreEqual(r0, reg.Revision());

			// Engaging a new entry bumps Revision().
			Assert::IsTrue(reg.Engage("s2-test-id", "first reason"));
			const uint64_t r1 = reg.Revision();
			Assert::IsTrue(r1 > r0);

			// Re-engaging the exact same id + reason is a no-op and must not bump Revision().
			Assert::IsFalse(reg.Engage("s2-test-id", "first reason"));
			Assert::AreEqual(r1, reg.Revision());

			// Updating reason bumps Revision().
			Assert::IsTrue(reg.Engage("s2-test-id", "second reason"));
			const uint64_t r2 = reg.Revision();
			Assert::IsTrue(r2 > r1);

			// Releasing an engaged entry bumps Revision().
			Assert::IsTrue(reg.Release("s2-test-id"));
			const uint64_t r3 = reg.Revision();
			Assert::IsTrue(r3 > r2);
			Assert::IsTrue(reg.Empty());

			// Releasing an absent entry does not bump Revision().
			Assert::IsFalse(reg.Release("s2-test-id"));
			Assert::AreEqual(r3, reg.Revision());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(S2_02_Pulldown32PatternLocksAt23976)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S2_02_Pulldown32PatternLocksAt23976)
		{
			Pulldown::Detector det;
			const double carrierHz = 60000.0 / 1001.0;
			// True 3:2 pulldown ('N','R','N','R','R'): 2 unique frames per 5 signal frames = 23.976 fps.
			const bool kPattern32[5] = { false, true, false, true, true };
			Pulldown::Decision lastDec{};
			for (int i = 0; i < 150; ++i)
				lastDec = det.Next(kPattern32[i % 5], false, carrierHz, -1);
			Assert::IsTrue(det.Locked() && lastDec.locked);
			Assert::AreEqual(24000.0 / 1001.0, lastDec.filmHz, 1e-3);

			// Contrast: 'N','R','N','N','R' has 3 unique frames per 5 signal frames = 35.964 fps.
			Pulldown::Detector det35;
			Pulldown::Decision dec35{};
			const bool kPattern35[5] = { false, true, false, false, true };
			for (int i = 0; i < 150; ++i)
				dec35 = det35.Next(kPattern35[i % 5], false, carrierHz, -1);
			Assert::IsTrue(det35.Locked() && dec35.locked);
			Assert::AreEqual(36000.0 / 1001.0, dec35.filmHz, 1e-3);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(S2_03_SidecarDecodeUtf8PathPreservesNonAscii)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S2_03_SidecarDecodeUtf8PathPreservesNonAscii)
		{
			// UTF-8 bytes for "C:\Users\café\vpv.cfg" (U+00E9 = 0xC3 0xA9).
			const std::string utf8Path = "C:\\Users\\caf\xC3\xA9\\vpv.cfg";
			const std::wstring wide = Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(utf8Path);
			Assert::IsFalse(wide.empty());
			Assert::IsTrue(wide.find(L"caf\u00E9") != std::wstring::npos);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(S2_04_PulldownNonFiniteAndMaxGuards)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S2_04_PulldownNonFiniteAndMaxGuards)
		{
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = (std::numeric_limits<double>::infinity)();
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(0.0));
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(nan));
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(-60.0));
			Assert::AreEqual(2, Pulldown::Detector::MaxCycle(inf));
		}
	};
}
