// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Shared NVOF hardware failure classification for hardware optical-flow tests (LS-MO-VEC 7 / R4 / T03-20):
// skips ONLY when nvofapi64.dll or the optical-flow engine is missing (and fails closed under
// VP_TEST_REQUIRE_HARDWARE=1 / VP_TEST_REQUIRE_GPU=1 / VP_TEST_REQUIRE_ALL=1); any producer error
// while the driver library is present and the engine opens on the device is a producer regression and FAILS.
#pragma once

#include "CppUnitTest.h"
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <atlbase.h>
#include <d3d11.h>
#include <windows.h>

#include <string>

namespace VideoProcessorTest
{
	namespace NvofProducerFailure
	{
		enum class Verdict { SkipNoDriverLibrary, SkipNoEngine, Fail };
		enum class Outcome { Skipped, FailedHardwareRequired, FailedProducerRegression };

		// The rule, from the two hardware facts (the producer's own error text plays no part: it is what is being judged).
		inline Verdict Classify(bool driverLibraryPresent, bool engineOpens)
		{
			if (!driverLibraryPresent)
				return Verdict::SkipNoDriverLibrary;
			if (!engineOpens)
				return Verdict::SkipNoEngine;
			return Verdict::Fail;
		}

		// The exit for a verdict on a machine that does (or need not) have the hardware: a regression always fails; missing hardware
		// fails when the hardware is required, and is a skip otherwise.
		inline Outcome ExitFor(Verdict verdict, bool hardwareRequired)
		{
			if (verdict == Verdict::Fail)
				return Outcome::FailedProducerRegression;
			return hardwareRequired ? Outcome::FailedHardwareRequired : Outcome::Skipped;
		}

		// VP_TEST_REQUIRE_HARDWARE=1 / VP_TEST_REQUIRE_ALL=1 (RequireHardware) or VP_TEST_REQUIRE_GPU=1 (Required(Kind::Gpu)).
		inline bool HardwareRequired()
		{
			return HardwarePrerequisites::RequireHardware() || HardwarePrerequisites::Required(HardwarePrerequisites::Kind::Gpu);
		}

		// The old rule of these tests (a skip for every producer error), kept as the negative control of the CPU pin.
		inline bool OldRuleSkips(bool, bool) { return true; }
		// The old missing-hardware exit (RequireOrSkip(Kind::Gpu)): it failed only under VP_TEST_REQUIRE_GPU / _ALL, never under
		// VP_TEST_REQUIRE_HARDWARE alone (HardwarePrerequisites::Required).
		inline bool OldExitFailsUnder(bool requireHardwareOnly, bool requireGpu) { return !requireHardwareOnly && requireGpu; }

		// The library, loaded as NvOpticalFlow.cpp loads it (System32 only).
		inline bool DriverLibraryPresent()
		{
			HMODULE module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			if (!module)
				return false;
			FreeLibrary(module);
			return true;
		}

		// An engine opened (and closed again) on `device`. Call it only after the test's producer stopped: a second open engine on the
		// GPU would be counted by NvOpticalFlow::Sessions and could be refused as busy.
		inline bool EngineOpens(ID3D11Device* device, std::string& why)
		{
			if (!device)
			{
				why = "no device";
				return false;
			}
			CComPtr<ID3D11DeviceContext> context;
			device->GetImmediateContext(&context);
			NvOpticalFlow::Engine probe;
			if (probe.Open(device, context, 640, 360, NvOpticalFlow::Preset::Fast))
				return true;
			why = probe.LastError();
			return false;
		}

		inline Verdict Probe(ID3D11Device* device, std::string& why)
		{
			if (!DriverLibraryPresent())
			{
				why = "nvofapi64.dll not found";
				return Classify(false, false);
			}
			return Classify(true, EngineOpens(device, why));
		}

		// Where the exit's words go: `fail` must not return normally in a real test (Assert::Fail); `skip` writes the searchable
		// SKIP-NO-HARDWARE marker. A test of the exit itself passes recorders.
		struct Reporter
		{
			void (*fail)(const std::string& text);
			void (*skip)(const char* test, const std::string& reason);
		};
		inline void AssertFail(const std::string& text)
		{
			Microsoft::VisualStudio::CppUnitTestFramework::Assert::Fail(std::wstring(text.begin(), text.end()).c_str());
		}
		inline void LogSkip(const char* test, const std::string& reason)
		{
			Microsoft::VisualStudio::CppUnitTestFramework::Logger::WriteMessage(
				(std::string(HardwarePrerequisites::KindMarker(HardwarePrerequisites::Kind::Gpu)) + " " + test + ": " +
				reason + "\n").c_str());
		}
		inline Reporter TestReporter() { return Reporter{ &AssertFail, &LogSkip }; }

		// The one exit of a hardware test whose hardware or producer failed. Missing hardware: a skip with the searchable marker, or a
		// FAILURE when the hardware is required (HardwareRequired). The library present and the engine opening: always a failure with
		// the producer's error (a producer regression, not missing hardware). Returns what it did.
		inline Outcome SkipOrFail(const char* test, Verdict verdict, const std::string& why, const std::string& producerError,
			const Reporter& report)
		{
			const Outcome outcome = ExitFor(verdict, HardwareRequired());
			if (outcome == Outcome::FailedProducerRegression)
				report.fail(std::string(test) + ": producer error with nvofapi64.dll present and the optical flow engine opening on this "
					"device (a producer regression, not missing hardware): " + producerError);
			else if (outcome == Outcome::FailedHardwareRequired)
				report.fail(std::string(test) + ": the optical flow hardware is missing (" + why + ") on a machine that must have it "
					"(VP_TEST_REQUIRE_HARDWARE / VP_TEST_REQUIRE_GPU / VP_TEST_REQUIRE_ALL = 1): " + producerError);
			else
				report.skip(test, "the optical flow engine is not available (" + why + "): " + producerError);
			return outcome;
		}
		inline Outcome SkipOrFail(const char* test, ID3D11Device* device, const std::string& producerError)
		{
			std::string why;
			const Verdict verdict = Probe(device, why);
			return SkipOrFail(test, verdict, why, producerError, TestReporter());
		}
		// No NVIDIA adapter at all: the same fail-closed rule (the library and the engine cannot be there without it).
		inline bool RequireNvidiaOrSkip(const char* test, bool found)
		{
			if (found)
				return true;
			SkipOrFail(test, Verdict::SkipNoDriverLibrary, "no NVIDIA adapter", "no NVIDIA adapter", TestReporter());
			return false;
		}
	}
}
