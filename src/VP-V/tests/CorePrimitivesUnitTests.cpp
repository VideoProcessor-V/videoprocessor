// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P8B-15 (07-M#19): Pure-CPU unit tests for untested core primitives:
//   1. AtomicFileFlush (src/VP-V/core/AtomicFileFlush.cpp)
//   2. RateBounds (src/VP-V/core/RateBounds.{h,cpp})
//   3. RendererRetryPolicy (src/VP-V/gui/RendererRetryPolicy.h + core/RendererRetryPolicy.cpp)
//   4. GpuAttributionPl (src/VP-V/core/GpuAttributionPl.h)
// Zero GPU device creation; zero "Gpu" token in test class/method names (zero Cpu exemptions).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/GpuAttributionPl.h>
#include <VP-V/core/RateBounds.h>
#include <VP-V/gui/RendererRetryPolicy.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

void FlushAtomicTempFile(const std::string& path);

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CorePrimitivesUnitTestsNs
{
	TEST_CLASS(CorePrimitivesUnitTests)
	{
	public:
		TEST_METHOD(UniqueTempPathProducesDistinctPathsPerCall)
		{
			const std::string p1 = VpvTestSupport::UniqueTempPath("vp-core-prim", ".tmp");
			const std::string p2 = VpvTestSupport::UniqueTempPath("vp-core-prim", ".tmp");
			Assert::AreNotEqual(p1, p2, L"consecutive UniqueTempPath calls must produce distinct paths");
			Assert::IsTrue(p1.find("vp-core-prim-") != std::string::npos);
		}

		TEST_METHOD(AtomicFileFlushPreservesPayloadAndHandlesMissingPathSafely)
		{
			const VpvTestSupport::ScopedTempFile temp(VpvTestSupport::UniqueTempPath("vp-atomic-flush", ".bin"));
			const std::string payload = "vp-atomic-flush-payload-0123456789";
			{
				std::ofstream out(temp.path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.good(), L"temp file must open for write");
				out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
			}
			FlushAtomicTempFile(temp.path);

			// Exact byte-for-byte payload verification after flush.
			std::ifstream in(temp.path, std::ios::binary);
			Assert::IsTrue(in.good());
			const std::string readBack((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			Assert::AreEqual(payload, readBack, L"FlushAtomicTempFile must preserve exact file bytes");

			// Mandatory negative control: missing path / nonexistent parent must not throw or create a file.
			const std::string missing = VpvTestSupport::UniqueTempPath("vp-atomic-missing-dir") + "\\does_not_exist.tmp";
			FlushAtomicTempFile(missing);
			Assert::AreEqual(DWORD(INVALID_FILE_ATTRIBUTES), GetFileAttributesA(missing.c_str()),
				L"negative control: FlushAtomicTempFile must not create a missing file");
		}

		TEST_METHOD(RateBoundsEnforcesExactDisplayAndCaptureLimitsAndRejectsInvalid)
		{
			// Exact NTSC rational frame rates and inclusive physical boundaries.
			const double ntsc24 = 24000.0 / 1001.0;
			const double ntsc60 = 60000.0 / 1001.0;
			Assert::IsTrue(DisplayRefreshBounds::Accepts(DisplayRefreshBounds::kMinimumHz));
			Assert::IsTrue(DisplayRefreshBounds::Accepts(ntsc24));
			Assert::IsTrue(DisplayRefreshBounds::Accepts(ntsc60));
			Assert::IsTrue(DisplayRefreshBounds::Accepts(144.0));
			Assert::IsTrue(DisplayRefreshBounds::Accepts(DisplayRefreshBounds::kMaximumHz));

			Assert::IsTrue(CaptureRateBounds::Accepts(CaptureRateBounds::kMinimumHz));
			Assert::IsTrue(CaptureRateBounds::Accepts(ntsc24));
			Assert::IsTrue(CaptureRateBounds::Accepts(ntsc60));
			Assert::IsTrue(CaptureRateBounds::Accepts(CaptureRateBounds::kMaximumHz));

			// Exact QPC period check (10 MHz clock).
			constexpr long long kQpcHz = 10000000LL;
			Assert::IsTrue(DisplayRefreshBounds::AcceptsPeriod(kQpcHz / 60LL, kQpcHz));
			Assert::IsTrue(DisplayRefreshBounds::AcceptsPeriod(kQpcHz / 500LL, kQpcHz));

			// Mandatory negative controls: out-of-range, zero, negative, NaN, Inf, and bad QPC denominators.
			const double nan = std::numeric_limits<double>::quiet_NaN();
			const double inf = std::numeric_limits<double>::infinity();
			Assert::IsFalse(DisplayRefreshBounds::Accepts(0.0));
			Assert::IsFalse(DisplayRefreshBounds::Accepts(-24.0));
			Assert::IsFalse(DisplayRefreshBounds::Accepts(DisplayRefreshBounds::kMinimumHz - 1e-6));
			Assert::IsFalse(DisplayRefreshBounds::Accepts(DisplayRefreshBounds::kMaximumHz + 1e-6));
			Assert::IsFalse(DisplayRefreshBounds::Accepts(nan));
			Assert::IsFalse(DisplayRefreshBounds::Accepts(inf));
			Assert::IsFalse(DisplayRefreshBounds::Accepts(-inf));

			Assert::IsFalse(CaptureRateBounds::Accepts(CaptureRateBounds::kMinimumHz - 1e-6));
			Assert::IsFalse(CaptureRateBounds::Accepts(CaptureRateBounds::kMaximumHz + 1e-6));
			Assert::IsFalse(CaptureRateBounds::Accepts(360.0), L"360 Hz display panel exceeds capture ceiling");
			Assert::IsTrue(DisplayRefreshBounds::Accepts(360.0), L"360 Hz display panel accepted by display bounds");
			Assert::IsFalse(CaptureRateBounds::Accepts(nan));

			Assert::IsFalse(DisplayRefreshBounds::AcceptsPeriod(0, kQpcHz));
			Assert::IsFalse(DisplayRefreshBounds::AcceptsPeriod(-100, kQpcHz));
			Assert::IsFalse(DisplayRefreshBounds::AcceptsPeriod(100, 0));
			Assert::IsFalse(DisplayRefreshBounds::AcceptsPeriod(kQpcHz / 1000LL, kQpcHz), L"1000 Hz exceeds 500 Hz display bound");
			Assert::IsFalse(DisplayRefreshBounds::AcceptsPeriod(kQpcHz, kQpcHz), L"1 Hz below 10 Hz display bound");
		}

		TEST_METHOD(RendererRetryPolicyBackoffCapAndClearRules)
		{
			// Exact backoff progression.
			Assert::AreEqual(2000u, RendererFailureRetryDelayMs(0));
			Assert::AreEqual(5000u, RendererFailureRetryDelayMs(1));
			Assert::AreEqual(10000u, RendererFailureRetryDelayMs(2));
			Assert::AreEqual(30000u, RendererFailureRetryDelayMs(3));
			Assert::AreEqual(30000u, RendererFailureRetryDelayMs(99));

			// Retry ceiling (negative control at max attempts).
			Assert::IsTrue(RendererFailureRetryAllowed(0));
			Assert::IsTrue(RendererFailureRetryAllowed(RendererFailureRetryMaxAttempts - 1u));
			Assert::IsFalse(RendererFailureRetryAllowed(RendererFailureRetryMaxAttempts),
				L"negative control: retry must stop at max attempts");
			Assert::IsFalse(RendererFailureRetryAllowed(RendererFailureRetryMaxAttempts + 5u));

			// Stable rendering clear threshold == 2 * max backoff (60,000 ms).
			const uint32_t stableMs = RendererFailureRetryStableRenderingMs();
			Assert::AreEqual(60000u, stableMs);
			Assert::IsTrue(RendererFailureRetryShouldClear(true, 1000ull, 1000ull + stableMs));
			// Negative controls for ShouldClear:
			Assert::IsFalse(RendererFailureRetryShouldClear(true, 1000ull, 1000ull + stableMs - 1ull),
				L"negative control: 1 ms short of stable threshold must not clear");
			Assert::IsFalse(RendererFailureRetryShouldClear(false, 1000ull, 1000ull + stableMs),
				L"negative control: non-rendering state must not clear");
			Assert::IsFalse(RendererFailureRetryShouldClear(true, 0ull, 100000ull),
				L"negative control: unset renderingSinceTick must not clear");
			Assert::IsFalse(RendererFailureRetryShouldClear(true, 5000ull, 4000ull),
				L"negative control: clock regression must not underflow and clear");

			// Schedule guard.
			Assert::IsTrue(RendererFailureRetryShouldSchedule(0ull));
			Assert::IsFalse(RendererFailureRetryShouldSchedule(1ull));
		}

		TEST_METHOD(AttributionLibplaceboBridgeRecordsWhenEnabledAndIsInertWhenOff)
		{
			struct RestoreComputeOnce
			{
				bool prev;
				RestoreComputeOnce() : prev(ComputeOnce::Enabled()) {}
				~RestoreComputeOnce()
				{
					GpuAttribution::Global().Reset();
					ComputeOnce::SetEnabled(prev);
				}
			} restore;

			const char* steps[] = { "VideoProcessor deband" };
			pl_shader_info_t shaderInfo{};
			shaderInfo.steps = steps;
			shaderInfo.num_steps = 1;
			shaderInfo.description = "VP deband test pass";

			pl_dispatch_info dispInfo{};
			dispInfo.shader = &shaderInfo;
			dispInfo.last = 42000ull;

			pl_render_info renderInfo{};
			renderInfo.pass = &dispInfo;

			// Negative control 1: when ComputeOnce is disabled, NoteDispatchInfo / NoteRenderPass / Watch(nullptr) are inert.
			ComputeOnce::SetEnabled(false);
			GpuAttribution::Global().Reset();
			GpuAttribution::Watch(nullptr, "rebase");
			GpuAttribution::NoteDispatchInfo(&dispInfo, "fallback_owner");
			GpuAttribution::NoteRenderPass(&renderInfo);
			Assert::AreEqual(uint64_t(0), GpuAttribution::Global().Passes(),
				L"negative control: disabled ComputeOnce must record zero passes");

			// Positive control: when enabled, NoteRenderPass attributes to "deband" and DispatchCallback uses defaultOwner on unknown step.
			ComputeOnce::SetEnabled(true);
			GpuAttribution::Global().Reset();
			GpuAttribution::NoteRenderPass(nullptr); // null guard
			GpuAttribution::NoteDispatchInfo(nullptr, "owner"); // null guard
			Assert::AreEqual(uint64_t(0), GpuAttribution::Global().Passes());

			GpuAttribution::NoteRenderPass(&renderInfo);
			Assert::AreEqual(uint64_t(1), GpuAttribution::Global().Passes());
			const auto owners1 = GpuAttribution::Global().Owners();
			bool foundDeband = false;
			for (const auto& o : owners1)
				if (o.owner == "deband" && o.passes == 1 && o.ns == 42000ull)
					foundDeband = true;
			Assert::IsTrue(foundDeband, L"NoteRenderPass must attribute known VP step to deband with exact ns");

			const char* customSteps[] = { "custom unknown rebase step" };
			pl_shader_info_t customShader{};
			customShader.steps = customSteps;
			customShader.num_steps = 1;
			customShader.description = "custom rebase";
			pl_dispatch_info customDisp{};
			customDisp.shader = &customShader;
			customDisp.last = 15000ull;
			GpuAttribution::DispatchCallback(const_cast<char*>("rebase"), &customDisp);
			Assert::AreEqual(uint64_t(2), GpuAttribution::Global().Passes());
			const auto owners2 = GpuAttribution::Global().Owners();
			bool foundRebase = false;
			for (const auto& o : owners2)
				if (o.owner == "rebase" && o.passes == 1 && o.ns == 15000ull)
					foundRebase = true;
			Assert::IsTrue(foundRebase, L"DispatchCallback must charge defaultOwner for unmatched step");
		}
	};
}
