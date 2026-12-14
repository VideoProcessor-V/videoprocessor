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
#include <VP-V/core/VramUsers.h>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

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

		BEGIN_TEST_METHOD_ATTRIBUTE(SuppressThreadScopeIsolatesNestedWorkerMutationsFromRenderThreadAndSurvivesUnwind)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SuppressThreadScopeIsolatesNestedWorkerMutationsFromRenderThreadAndSurvivesUnwind)
		{
			struct VramUsersResetGuard
			{
				VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
				~VramUsersResetGuard() { VpSkeleton::VramUsers::Instance().ResetForTesting(); }
			} vramGuard;

			struct ScopedThreadJoin
			{
				std::thread t;
				~ScopedThreadJoin() { if (t.joinable()) t.join(); }
			};

			auto& vr = VpSkeleton::VramUsers::Instance();
			GpuAttribution::Registry reg;

			const int renderOwner = 1;
			const int workerOwner = 2;
			const char* debandSteps[] = { "VideoProcessor deband" };

			// Unsuppressed baseline (negative control): both registries record mutations.
			const uint64_t ver0 = vr.Version();
			vr.DeclareFixed(&renderOwner, VpSkeleton::kUserLibplacebo, 64ull * 1024ull);
			Assert::IsTrue(vr.Version() > ver0, L"unsuppressed DeclareFixed must bump VramUsers version");
			Assert::AreEqual<size_t>(1, vr.Take().users.size());
			reg.Note(debandSteps, 1, "baseline deband", 5000ull, "deband");
			reg.NoteExternalTime("baseline ext", "deband", 2000ull);
			Assert::AreEqual(uint64_t(1), reg.Passes());
			Assert::IsFalse(reg.Owners().empty());
			Assert::AreEqual(uint64_t(7000), reg.Owners()[0].ns);

			// Nested scopes + exception unwind from inner scope: suppression stays active in outer scope
			// and blocks all 8 VramUsers mutators (including WithdrawAll on renderOwner) plus GpuAttribution.
			{
				VpSkeleton::VramUsers::SuppressThreadScope outerVram;
				GpuAttribution::SuppressThreadScope outerAttr;
				Assert::IsTrue(VpSkeleton::VramUsers::IsThreadSuppressed());
				Assert::IsTrue(GpuAttribution::IsThreadSuppressed());

				bool caught = false;
				try
				{
					VpSkeleton::VramUsers::SuppressThreadScope innerVram;
					GpuAttribution::SuppressThreadScope innerAttr;
					throw std::runtime_error("sentinel unwind");
				}
				catch (const std::runtime_error&)
				{
					caught = true;
				}
				Assert::IsTrue(caught, L"sentinel exception must be caught");
				Assert::IsTrue(VpSkeleton::VramUsers::IsThreadSuppressed(), L"outer VramUsers suppression must survive inner throw");
				Assert::IsTrue(GpuAttribution::IsThreadSuppressed(), L"outer GpuAttribution suppression must survive inner throw");

				const uint64_t verBeforeSuppressed = vr.Version();
				VpSkeleton::VramUser customUser;
				customUser.id = VpSkeleton::kUserEnhancers;
				customUser.name = "suppressed_enhancers";
				customUser.tier = VpSkeleton::Tier::T1;
				customUser.levels = { 32ull * 1024ull, 0ull };
				customUser.levelText = { nullptr, "off" };
				vr.Declare(&workerOwner, customUser, 32ull * 1024ull);
				vr.DeclareFixed(&workerOwner, VpSkeleton::kUserCapturePlanes, 16ull * 1024ull);
				vr.DeclareStepped(&workerOwner, VpSkeleton::kUserCameraModel, 16ull * 1024ull, VpSkeleton::Tier::T1, "off");
				vr.DeclareSteppedHeld(&workerOwner, VpSkeleton::kUserTemporalDetail, 16ull * 1024ull, VpSkeleton::Tier::T1, "off", 8ull * 1024ull);
				vr.MarkActive(&workerOwner, VpSkeleton::kUserInterpolator, true);
				vr.Release(&renderOwner, VpSkeleton::kUserLibplacebo);
				vr.Withdraw(&renderOwner, VpSkeleton::kUserLibplacebo);
				vr.WithdrawAll(&renderOwner);

				reg.Note(debandSteps, 1, "suppressed pass", 99999ull, "deband");
				reg.NoteExternalTime("suppressed ext", "deband", 88888ull);

				Assert::AreEqual(verBeforeSuppressed, vr.Version(), L"all 8 suppressed VramUsers mutators must be no-ops");
				const auto snap = vr.Take();
				Assert::AreEqual<size_t>(1, snap.users.size(), L"suppressed WithdrawAll must not erase renderOwner");
				Assert::AreEqual(uint16_t(VpSkeleton::kUserLibplacebo), snap.users[0].id);
				Assert::AreEqual(uint64_t(1), reg.Passes(), L"suppressed GpuAttribution::Note must be a no-op");
				Assert::AreEqual(uint64_t(7000), reg.Owners()[0].ns, L"suppressed NoteExternalTime must be a no-op");
			}

			Assert::IsFalse(VpSkeleton::VramUsers::IsThreadSuppressed(), L"outer scope exit must restore VramUsers depth to 0");
			Assert::IsFalse(GpuAttribution::IsThreadSuppressed(), L"outer scope exit must restore GpuAttribution depth to 0");

			// Barrier-synchronized 2-thread isolation: worker 100% suppressed while main thread records 100%.
			std::mutex mu;
			std::condition_variable cv;
			bool workerReady = false;
			bool mainDone = false;
			bool workerSawSuppressed = false;
			{
				ScopedThreadJoin worker;
				worker.t = std::thread([&] {
					VpSkeleton::VramUsers::SuppressThreadScope wv;
					GpuAttribution::SuppressThreadScope wa;
					workerSawSuppressed = VpSkeleton::VramUsers::IsThreadSuppressed() && GpuAttribution::IsThreadSuppressed();
					{
						std::lock_guard<std::mutex> lk(mu);
						workerReady = true;
					}
					cv.notify_all();
					for (int i = 0; i < 20; ++i)
					{
						vr.DeclareFixed(&workerOwner, VpSkeleton::kUserCapturePlanes, 4096ull);
						vr.WithdrawAll(&renderOwner);
						reg.Note(debandSteps, 1, "worker suppressed", 12345ull, "deband");
						reg.NoteExternalTime("worker ext", "deband", 12345ull);
					}
					std::unique_lock<std::mutex> lk(mu);
					cv.wait(lk, [&] { return mainDone; });
				});

				{
					std::unique_lock<std::mutex> lk(mu);
					Assert::IsTrue(cv.wait_for(lk, std::chrono::seconds(5), [&] { return workerReady; }));
				}

				Assert::IsFalse(VpSkeleton::VramUsers::IsThreadSuppressed(), L"worker suppression must not leak to main thread");
				Assert::IsFalse(GpuAttribution::IsThreadSuppressed(), L"worker attribution suppression must not leak to main thread");
				vr.DeclareFixed(&renderOwner, VpSkeleton::kUserRenderAhead, 128ull * 1024ull);
				reg.Note(debandSteps, 1, "main unsuppressed", 3000ull, "deband");
				reg.NoteExternalTime("main ext", "deband", 1000ull);
				{
					std::lock_guard<std::mutex> lk(mu);
					mainDone = true;
				}
				cv.notify_all();
			}

			Assert::IsTrue(workerSawSuppressed);
			const auto finalSnap = vr.Take();
			Assert::AreEqual<size_t>(2, finalSnap.users.size(), L"main thread declarations must both survive concurrent suppressed worker");
			Assert::AreEqual(uint64_t(2), reg.Passes());
			Assert::AreEqual(uint64_t(11000), reg.Owners()[0].ns);
		}
	};
}
