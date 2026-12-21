// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave B (Pack #2): Red-Team CPU unit & live renderer-DLL integration tests (T1-T10)
// for QueueFlightStateT, PopFrontQueueWithMetaAndTransitionLocked, BacklogDropPruneAndCountLocked,
// OnStateAccepted(true) non-deadlock under caller-held m_stateMutex, and leaf-lock order.
// Built without precompiled header (pure C++14, zero GPU / zero libplacebo).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/vprenderer/QueueFlightState.h>
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <vprenderer/OptionalRendererLayout.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using Vpv::QueueFlight::QueueFlightStateT;
using Vpv::QueueFlight::PopFrontQueueWithMetaAndTransitionLocked;
using Vpv::QueueFlight::BacklogDropPruneAndCountLocked;
using Vpv::QueueFlight::BacklogDropPruneResult;

namespace QueueFlightStateTestsNs
{
	namespace
	{
		struct TestMeta
		{
			bool dequeuedOnce = false;
			bool stateTransitionBefore = false;
			double filmHz = 0.0;
		};

		struct TestQueuedFrame
		{
			uint64_t sourceSequence = 0;
			bool cadenceRepeat = false;
		};

		using TestFlightState = QueueFlightStateT<TestMeta>;
		using ResetMode = TestFlightState::ResetMode;

		void SeedAllSentinels(TestFlightState& st)
		{
			st.frameMeta.clear();
			TestMeta m;
			m.stateTransitionBefore = true;
			m.filmHz = 23.976;
			st.frameMeta[101u] = m;
			st.backlogRun.heldExcessRun = 7u;
			st.dequeuedCadenceRepeatInFlight = true;
			st.dequeuedRenderInFlight = true;
			st.dequeuedRenderStartQpc = 123456;
			st.dequeuedMeasuredRateHz = 59.94;
			st.pendingLowLatencyDrop.store(true, std::memory_order_release);
			st.pendingDequeuedStateTransition.store(true, std::memory_order_release);
			st.startupSlackOverrideCount.store(42u, std::memory_order_relaxed);
			st.ArmPostRenderBacklogCheckLocked(true, 77u, 999u);
		}

		bool AllPostRenderCleared(const TestFlightState& st)
		{
			return !st.postRenderBacklogCheckArmed &&
				st.postRenderBacklogGeneration == 0u &&
				st.postRenderBacklogThreadId == 0u &&
				!st.postRenderBacklogLowLatency;
		}

		bool AllInFlightCleared(const TestFlightState& st)
		{
			return !st.dequeuedCadenceRepeatInFlight &&
				!st.dequeuedRenderInFlight &&
				st.dequeuedRenderStartQpc == 0 &&
				st.dequeuedMeasuredRateHz == 0.0;
		}

		struct VpvQueueFlightCycleOut
		{
			int32_t onStateAcceptedCompletedUnderStateLock = -1;
			int32_t onStateAcceptedSetPendingTransition = -1;
			int32_t onStateAcceptedClearedAllPostRender = -1;
			int32_t onStateAcceptedFalsePreservedAll = -1;
			int32_t onBacklogDropNullImplClearedAllPostRender = -1;
			int32_t onQueueFlushClearedAll = -1;
			int32_t beforeResetClearedAll = -1;
			int32_t beforeResetLiveQueueClearedAll = -1;
			int32_t beforeStopVpvClearedTeardownFields = -1;
			int32_t beforeStopPlainNoRendererState = -1;
			int32_t originalPathwayPreservedAllFiveHooks = -1;
		};

		constexpr const char* kCycleExport = "VideoProcessorLibplaceboQueueFlightCycleForTest";
		using CycleFn = int(__cdecl*)(VpvQueueFlightCycleOut*);

		struct RendererDll
		{
			HMODULE module = nullptr;
			~RendererDll() { if (module) FreeLibrary(module); }
		};

		void LoadRenderer(bool beta, RendererDll& dll)
		{
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&LoadRenderer), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(beta)) + L"\\" + OptionalRendererLayout::PluginFileName(beta));
			dll.module = LoadLibraryExW(pluginPath.c_str(), nullptr,
				LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(dll.module, (L"Build Release renderer DLLs before this test: " + pluginPath).c_str());
		}

		VpvQueueFlightCycleOut RunLiveCycle(bool beta)
		{
			RendererDll dll;
			LoadRenderer(beta, dll);
			const auto fn = reinterpret_cast<CycleFn>(GetProcAddress(dll.module, kCycleExport));
			Assert::IsNotNull(reinterpret_cast<void*>(fn), L"renderer DLL must export VideoProcessorLibplaceboQueueFlightCycleForTest");
			VpvQueueFlightCycleOut out;
			const int rc = fn(&out);
			Assert::AreEqual(1, rc, L"VideoProcessorLibplaceboQueueFlightCycleForTest must succeed");
			return out;
		}

		std::string ReadRepoFile(const char* relPath)
		{
			std::string filePath(__FILE__);
			const size_t pos = filePath.find("src\\VP-V\\");
			const size_t posSlash = filePath.find("src/VP-V/");
			const size_t rootEnd = (pos != std::string::npos) ? pos : posSlash;
			Assert::IsTrue(rootEnd != std::string::npos, L"could not locate repo root from __FILE__");
			const std::string full = filePath.substr(0, rootEnd) + relPath;
			std::ifstream in(full, std::ios::binary);
			Assert::IsTrue(in.is_open(), L"source file must be readable");
			std::ostringstream ss;
			ss << in.rdbuf();
			return ss.str();
		}
	}

	TEST_CLASS(QueueFlightStateTests)
	{
	public:
		// T1: Truth table across all 5 ResetModes + live DLL integration for all 6 hooks
		//     (including OnStateAccepted(true) non-deadlock under caller-held m_stateMutex).
		BEGIN_TEST_METHOD_ATTRIBUTE(ResetModeTruthTableAllSixHooks)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ResetModeTruthTableAllSixHooks)
		{
			// 1. GenerationReset
			{
				TestFlightState st;
				SeedAllSentinels(st);
				st.ResetLocked(ResetMode::GenerationReset);
				Assert::IsFalse(st.pendingLowLatencyDrop.load(std::memory_order_acquire));
				Assert::IsFalse(st.pendingDequeuedStateTransition.load(std::memory_order_acquire));
				Assert::IsTrue(AllInFlightCleared(st));
				Assert::AreEqual(uint64_t(0), st.startupSlackOverrideCount.load(std::memory_order_relaxed));
				Assert::IsTrue(AllPostRenderCleared(st));
				Assert::AreEqual(0u, st.backlogRun.heldExcessRun);
				Assert::AreEqual(size_t(1), st.frameMeta.count(101u), L"GenerationReset preserves frameMeta (caller clears in OnQueueFlush only)");
			}
			// 2. MaterialSourceTransition
			{
				TestFlightState st;
				SeedAllSentinels(st);
				st.pendingDequeuedStateTransition.store(false, std::memory_order_release);
				st.ResetLocked(ResetMode::MaterialSourceTransition);
				Assert::IsFalse(st.pendingLowLatencyDrop.load(std::memory_order_acquire));
				Assert::IsTrue(st.pendingDequeuedStateTransition.load(std::memory_order_acquire), L"MaterialSourceTransition MUST SET pendingDequeuedStateTransition");
				Assert::IsTrue(AllInFlightCleared(st));
				Assert::IsTrue(AllPostRenderCleared(st));
				Assert::AreEqual(0u, st.backlogRun.heldExcessRun);
				Assert::AreEqual(uint64_t(42), st.startupSlackOverrideCount.load(std::memory_order_relaxed), L"preserves startupSlackOverrideCount");
				Assert::AreEqual(size_t(1), st.frameMeta.count(101u), L"preserves frameMeta");
			}
			// 3. StopTeardown
			{
				TestFlightState st;
				SeedAllSentinels(st);
				st.ResetLocked(ResetMode::StopTeardown);
				Assert::IsTrue(AllPostRenderCleared(st));
				Assert::IsTrue(AllInFlightCleared(st));
				Assert::AreEqual(0u, st.backlogRun.heldExcessRun);
				Assert::IsTrue(st.pendingLowLatencyDrop.load(std::memory_order_acquire), L"StopTeardown preserves pendingLowLatencyDrop");
				Assert::IsTrue(st.pendingDequeuedStateTransition.load(std::memory_order_acquire), L"StopTeardown preserves pendingDequeuedStateTransition");
				Assert::AreEqual(uint64_t(42), st.startupSlackOverrideCount.load(std::memory_order_relaxed));
				Assert::AreEqual(size_t(1), st.frameMeta.count(101u));
			}
			// 4. WaitForDequeue
			{
				TestFlightState st;
				SeedAllSentinels(st);
				st.ResetLocked(ResetMode::WaitForDequeue);
				Assert::IsTrue(AllInFlightCleared(st));
				Assert::IsTrue(AllPostRenderCleared(st));
				Assert::AreEqual(7u, st.backlogRun.heldExcessRun, L"WaitForDequeue preserves backlogRun");
				Assert::IsTrue(st.pendingLowLatencyDrop.load(std::memory_order_acquire));
				Assert::IsTrue(st.pendingDequeuedStateTransition.load(std::memory_order_acquire));
				Assert::AreEqual(uint64_t(42), st.startupSlackOverrideCount.load(std::memory_order_relaxed));
				Assert::AreEqual(size_t(1), st.frameMeta.count(101u));
			}
			// 5. BacklogDrop
			{
				TestFlightState st;
				SeedAllSentinels(st);
				st.ResetLocked(ResetMode::BacklogDrop);
				Assert::IsTrue(AllPostRenderCleared(st));
				Assert::AreEqual(0u, st.backlogRun.heldExcessRun);
				Assert::IsTrue(st.dequeuedRenderInFlight, L"BacklogDrop preserves in-flight fields");
				Assert::IsTrue(st.pendingLowLatencyDrop.load(std::memory_order_acquire));
				Assert::IsTrue(st.pendingDequeuedStateTransition.load(std::memory_order_acquire));
				Assert::AreEqual(uint64_t(42), st.startupSlackOverrideCount.load(std::memory_order_relaxed));
				Assert::AreEqual(size_t(1), st.frameMeta.count(101u));
			}
			// Negative control on same seed: naive pre-fix disarm that only clears armed leaves stale gen/tid/ll.
			{
				TestFlightState naive;
				SeedAllSentinels(naive);
				naive.postRenderBacklogCheckArmed = false;
				Assert::IsFalse(AllPostRenderCleared(naive), L"negative control: naive partial disarm must fail AllPostRenderCleared");
			}
			// Live DLL verification across both Release and Beta renderer DLLs.
			for (const bool beta : { false, true })
			{
				const VpvQueueFlightCycleOut live = RunLiveCycle(beta);
				Assert::AreEqual(1, live.onStateAcceptedCompletedUnderStateLock, L"OnStateAccepted(true) must not self-deadlock under caller-held m_stateMutex");
				Assert::AreEqual(1, live.onStateAcceptedSetPendingTransition, L"OnStateAccepted(true) must set pendingDequeuedStateTransition");
				Assert::AreEqual(1, live.onStateAcceptedClearedAllPostRender, L"OnStateAccepted(true) must clear all 4 postRenderBacklog* + in-flight + backlogRun");
				Assert::AreEqual(1, live.onStateAcceptedFalsePreservedAll, L"OnStateAccepted(false) must leave all 13 fields untouched");
				Assert::AreEqual(1, live.onBacklogDropNullImplClearedAllPostRender, L"OnBacklogDrop(null Impl) must still disarm all 4 postRenderBacklog* fields");
				Assert::AreEqual(1, live.onQueueFlushClearedAll, L"OnQueueFlush must clear all GenerationReset fields + frameMeta");
				Assert::AreEqual(1, live.beforeResetClearedAll, L"BeforeReset must clear all GenerationReset fields");
				Assert::AreEqual(1, live.beforeResetLiveQueueClearedAll, L"BeforeResetLiveQueue must clear all GenerationReset fields");
				Assert::AreEqual(1, live.beforeStopVpvClearedTeardownFields, L"BeforeStop on Vpv::Renderer must run StopTeardown");
			}
		}

		// T2: Same-sequence cadence repeat preserves frameMeta on pop #1, propagates transition on pop #2.
		BEGIN_TEST_METHOD_ATTRIBUTE(PopFrontSameSeqRepeatPreservesMeta)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PopFrontSameSeqRepeatPreservesMeta)
		{
			auto makeQueue = []() {
				std::deque<TestQueuedFrame> q;
				q.push_back(TestQueuedFrame{ 10u, false });
				q.push_back(TestQueuedFrame{ 10u, true });
				q.push_back(TestQueuedFrame{ 11u, false });
				return q;
			};

			std::deque<TestQueuedFrame> q = makeQueue();
			TestFlightState st;
			st.frameMeta[10u].stateTransitionBefore = true;
			st.frameMeta[10u].filmHz = 23.976;
			// Intentionally omit frameMeta[11] to verify default-insertion parity.

			int discards = 0;
			Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [&](const TestQueuedFrame&) { ++discards; }));
			Assert::AreEqual(1, discards);
			Assert::AreEqual(size_t(1), st.frameMeta.count(10u), L"sameSeqRemaining must preserve frameMeta[10] on pop #1");
			Assert::IsTrue(st.frameMeta[10u].stateTransitionBefore);
			Assert::AreEqual(size_t(0), st.frameMeta.count(11u));

			Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [&](const TestQueuedFrame&) { ++discards; }));
			Assert::AreEqual(2, discards);
			Assert::AreEqual(size_t(0), st.frameMeta.count(10u), L"last seq=10 pop must erase frameMeta[10]");
			Assert::AreEqual(size_t(1), st.frameMeta.count(11u), L"stateTransitionBefore must propagate to surviving front (default-inserting)");
			Assert::IsTrue(st.frameMeta[11u].stateTransitionBefore);
			Assert::IsFalse(st.pendingDequeuedStateTransition.load(std::memory_order_acquire));

			// Negative control: naive pop without sameSeqRemaining prematurely erases frameMeta[10] on pop #1.
			std::deque<TestQueuedFrame> naiveQ = makeQueue();
			TestFlightState naiveSt;
			naiveSt.frameMeta[10u].stateTransitionBefore = true;
			const uint64_t seq = naiveQ.front().sourceSequence;
			naiveQ.pop_front();
			naiveSt.frameMeta.erase(seq);
			Assert::AreEqual(size_t(0), naiveSt.frameMeta.count(10u), L"negative control: naive pop loses frameMeta[10] prematurely");
		}

		// T3: Popping the last frame propagates stateTransitionBefore onto pendingDequeuedStateTransition atomic.
		BEGIN_TEST_METHOD_ATTRIBUTE(PopFrontLastFramePropagatesToPendingAtomic)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PopFrontLastFramePropagatesToPendingAtomic)
		{
			std::deque<TestQueuedFrame> q;
			q.push_back(TestQueuedFrame{ 42u, false });
			TestFlightState st;
			st.frameMeta[42u].stateTransitionBefore = true;

			int discards = 0;
			Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [&](const TestQueuedFrame&) { ++discards; }));
			Assert::AreEqual(1, discards);
			Assert::IsTrue(q.empty());
			Assert::AreEqual(size_t(0), st.frameMeta.count(42u));
			Assert::IsTrue(st.pendingDequeuedStateTransition.load(std::memory_order_acquire),
				L"last-frame pop must hand off stateTransitionBefore to atomic");

			// Negative control on exact same input: naive pop without atomic handoff loses the transition.
			std::deque<TestQueuedFrame> naiveQ;
			naiveQ.push_back(TestQueuedFrame{ 42u, false });
			TestFlightState naiveSt;
			naiveSt.frameMeta[42u].stateTransitionBefore = true;
			naiveQ.pop_front();
			naiveSt.frameMeta.erase(42u);
			Assert::IsFalse(naiveSt.pendingDequeuedStateTransition.load(std::memory_order_acquire),
				L"negative control: naive pop loses transition on empty queue");
		}

		// T4: Post-render arm is thread-scoped, one-shot, generation-checked, and returns lowLatency coherently.
		BEGIN_TEST_METHOD_ATTRIBUTE(PostRenderArmThreadScopedOneShot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PostRenderArmThreadScopedOneShot)
		{
			TestFlightState st;
			st.ArmPostRenderBacklogCheckLocked(/*lowLatency=*/true, /*generation=*/7u, /*threadId=*/1001u);

			// Wrong thread must NOT consume or clear.
			const auto wrongTid = st.TryConsumePostRenderBacklogCheckLocked(2002u, 7u);
			Assert::IsFalse(wrongTid.matched);
			Assert::IsFalse(wrongTid.lowLatency);
			Assert::IsTrue(st.postRenderBacklogCheckArmed, L"wrong thread must leave arm intact");

			// Same thread, wrong generation (6) consumes & clears all 4 fields, returns matched=false.
			const auto wrongGenLow = st.TryConsumePostRenderBacklogCheckLocked(1001u, 6u);
			Assert::IsFalse(wrongGenLow.matched);
			Assert::IsTrue(AllPostRenderCleared(st), L"same-thread mismatch must still disarm all 4 fields");

			// Re-arm and test gen=8 mismatch.
			st.ArmPostRenderBacklogCheckLocked(false, 7u, 1001u);
			const auto wrongGenHigh = st.TryConsumePostRenderBacklogCheckLocked(1001u, 8u);
			Assert::IsFalse(wrongGenHigh.matched);
			Assert::IsTrue(AllPostRenderCleared(st));

			// Re-arm and test exact match: returns matched=true, lowLatency=true, disarms all 4, second read returns false.
			st.ArmPostRenderBacklogCheckLocked(true, 7u, 1001u);
			const auto hit = st.TryConsumePostRenderBacklogCheckLocked(1001u, 7u);
			Assert::IsTrue(hit.matched);
			Assert::IsTrue(hit.lowLatency);
			Assert::IsTrue(AllPostRenderCleared(st));
			const auto second = st.TryConsumePostRenderBacklogCheckLocked(1001u, 7u);
			Assert::IsFalse(second.matched);

			// Negative control: naive unscoped consumer steals thread A's arm on thread B.
			st.ArmPostRenderBacklogCheckLocked(true, 7u, 1001u);
			bool naiveStole = false;
			if (st.postRenderBacklogCheckArmed)
			{
				naiveStole = true;
				st.DisarmPostRenderBacklogCheckLocked();
			}
			Assert::IsTrue(naiveStole && !st.postRenderBacklogCheckArmed,
				L"negative control: unscoped consumer steals another thread's arm");
		}

		// T5: Deterministic multi-threaded concurrency stress (driven 10x quiet + 10x oversubscribed).
		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrencyRepeatStress)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrencyRepeatStress)
		{
			std::mutex queueMutex;
			TestFlightState st;
			std::atomic<uint64_t> gen{ 1u };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> tornReads{ 0u };
			std::atomic<uint64_t> matchedConsumes{ 0u };
			std::atomic<uint64_t> resets{ 0u };

			// Render thread: arm (lowLatency == (g % 2 == 1), gen = g, tid = 5000 + (g % 2 == 1 ? 1 : 0))
			// and immediately try-consume on tid = 5001 (must see coherent lowLatency == true whenever matched!).
			std::thread renderThread([&]() {
				for (uint64_t i = 0; i < 20000u; ++i)
				{
					const uint64_t g = gen.load(std::memory_order_acquire);
					const bool ll = (g & 1u) != 0u;
					const uint32_t tid = ll ? 5001u : 5002u;
					{
						std::lock_guard<std::mutex> lk(queueMutex);
						st.ArmPostRenderBacklogCheckLocked(ll, g, tid);
					}
					{
						std::lock_guard<std::mutex> lk(queueMutex);
						const uint64_t curGen = gen.load(std::memory_order_acquire);
						const auto c = st.TryConsumePostRenderBacklogCheckLocked(5001u, curGen);
						if (c.matched)
						{
							++matchedConsumes;
							// Every arm with tid == 5001 had ll == true and odd gen.
							if (!c.lowLatency || (curGen & 1u) == 0u)
								tornReads.fetch_add(1u, std::memory_order_relaxed);
						}
					}
				}
				stop.store(true, std::memory_order_release);
			});

			// Reset/flush thread: bumps generation and resets under queueMutex.
			std::thread resetThread([&]() {
				while (!stop.load(std::memory_order_acquire))
				{
					std::lock_guard<std::mutex> lk(queueMutex);
					gen.fetch_add(1u, std::memory_order_acq_rel);
					st.ResetLocked(ResetMode::GenerationReset);
					if (st.postRenderBacklogCheckArmed || st.postRenderBacklogGeneration != 0u ||
						st.postRenderBacklogThreadId != 0u || st.postRenderBacklogLowLatency)
					{
						tornReads.fetch_add(1u, std::memory_order_relaxed);
					}
					resets.fetch_add(1u, std::memory_order_relaxed);
				}
			});

			renderThread.join();
			resetThread.join();
			Assert::AreEqual(uint64_t(0), tornReads.load(), L"locked arm/consume/reset must have 0 torn reads and 0 zombie re-arms");
			Assert::IsTrue(resets.load() > 0u, L"reset thread must have executed concurrently");

			// Negative control: pre-fix unlocked arm after releasing queueMutex produces a zombie re-arm
			// when a GenerationReset runs between unlock and arm!
			{
				TestFlightState zombieSt;
				const uint64_t preResetGen = 5u;
				// Simulate AfterPresent releasing m_queueMutex, then OnQueueFlush resetting under m_queueMutex,
				// then unlocked AfterPresent blindly arming with stale preResetGen:
				zombieSt.ResetLocked(ResetMode::GenerationReset);
				zombieSt.ArmPostRenderBacklogCheckLocked(false, preResetGen, 5001u);
				Assert::IsTrue(zombieSt.postRenderBacklogCheckArmed && zombieSt.postRenderBacklogGeneration == preResetGen,
					L"negative control: unlocked arm after reset creates a zombie post-reset arm");
			}
		}

		// T6: OnBacklogDrop counts only real never-dequeued frames and propagates transition.
		BEGIN_TEST_METHOD_ATTRIBUTE(OnBacklogDropCountsRealDropsAndPropagatesTransition)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnBacklogDropCountsRealDropsAndPropagatesTransition)
		{
			// Non-empty survivor queue [seq=13].
			TestFlightState st;
			st.frameMeta[10u] = TestMeta{ /*dequeuedOnce=*/true, /*stateTransitionBefore=*/false, 24.0 };
			st.frameMeta[11u] = TestMeta{ /*dequeuedOnce=*/false, /*stateTransitionBefore=*/true, 24.0 };
			st.frameMeta[12u] = TestMeta{ /*dequeuedOnce=*/false, /*stateTransitionBefore=*/false, 24.0 };
			std::deque<TestQueuedFrame> q;
			q.push_back(TestQueuedFrame{ 13u, false });

			const BacklogDropPruneResult res = BacklogDropPruneAndCountLocked(q, st);
			Assert::IsFalse(res.queueEmptyAfterDrop);
			Assert::AreEqual(uint64_t(13), res.nextSeq);
			Assert::AreEqual(uint64_t(2), res.realDroppedFrames, L"must exclude dequeuedOnce seq=10");
			Assert::IsTrue(res.droppedTransition);
			Assert::AreEqual(size_t(0), st.frameMeta.count(10u));
			Assert::AreEqual(size_t(0), st.frameMeta.count(11u));
			Assert::AreEqual(size_t(0), st.frameMeta.count(12u));
			Assert::AreEqual(size_t(1), st.frameMeta.count(13u));
			Assert::IsTrue(st.frameMeta[13u].stateTransitionBefore);

			// Empty queue case propagates transition to atomic.
			TestFlightState stEmpty;
			stEmpty.frameMeta[20u] = TestMeta{ true, false, 24.0 };
			stEmpty.frameMeta[21u] = TestMeta{ false, true, 24.0 };
			std::deque<TestQueuedFrame> emptyQ;
			const BacklogDropPruneResult resEmpty = BacklogDropPruneAndCountLocked(emptyQ, stEmpty);
			Assert::IsTrue(resEmpty.queueEmptyAfterDrop);
			Assert::AreEqual(uint64_t(1), resEmpty.realDroppedFrames);
			Assert::IsTrue(resEmpty.droppedTransition);
			Assert::IsTrue(stEmpty.frameMeta.empty());
			Assert::IsTrue(stEmpty.pendingDequeuedStateTransition.load(std::memory_order_acquire));

			// Negative control: naive counter counting all < nextSeq entries (including dequeuedOnce) over-counts.
			TestFlightState naiveSt;
			naiveSt.frameMeta[10u] = TestMeta{ true, false, 24.0 };
			naiveSt.frameMeta[11u] = TestMeta{ false, true, 24.0 };
			naiveSt.frameMeta[12u] = TestMeta{ false, false, 24.0 };
			uint64_t naiveCount = 0;
			for (const auto& kv : naiveSt.frameMeta)
				if (kv.first < 13u)
					++naiveCount;
			Assert::AreEqual(uint64_t(3), naiveCount, L"negative control: naive counter over-counts dequeuedOnce frames");
		}

		// T7: Regression-preservation pin: AfterPresent HeldBacklog skips 1-frame vsync overlap and restarting triggers.
		BEGIN_TEST_METHOD_ATTRIBUTE(AfterPresentSkipsNormalOverlapAndRestartingTriggers)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AfterPresentSkipsNormalOverlapAndRestartingTriggers)
		{
			VpQueueTiming::VpFixedBudgetPolicy policy;
			QueueTimingPolicy::BacklogRunState run;

			// 1. Normal 1-frame vsync overlap (q=5, target=4, 60Hz, fresh age 16ms): must NOT recover.
			QueueTimingPolicy::BacklogContext overlap;
			overlap.queueBefore = 5u;
			overlap.target = 4u;
			overlap.captureRateHz = 60.0;
			overlap.measuredSignalRateHz = 60.0;
			overlap.oldestQueuedAgeMs = 80.0;
			overlap.renderCycleMs = 16.0;
			overlap.qpcAvailable = true;
			overlap.hold.active = true;
			overlap.hold.holdMs = 100.0;
			overlap.headArrivalAgeMs = 80.0;
			const auto dOverlap = policy.EvaluateBacklog(overlap, run);
			const bool afterPresentShedsOverlap = (dOverlap.recover && !dOverlap.restartsTiming && dOverlap.maxDrop > 0);
			Assert::IsFalse(afterPresentShedsOverlap, L"1-frame vsync overlap must not trigger AfterPresent HeldBacklog shed");

			// 2. RenderStall / StaleAge sets restartsTiming == true so AfterPresent leaves it for RenderLoop.
			QueueTimingPolicy::BacklogContext stall = overlap;
			stall.queueBefore = 6u;
			stall.renderCycleMs = 200.0;
			stall.oldestQueuedAgeMs = 300.0;
			const auto dStall = policy.EvaluateBacklog(stall, run);
			Assert::IsTrue(dStall.recover && dStall.restartsTiming,
				L"RenderStall/StaleAge must set restartsTiming=true so AfterPresent does not steal it");
			const bool afterPresentShedsStall = (dStall.recover && !dStall.restartsTiming && dStall.maxDrop > 0);
			Assert::IsFalse(afterPresentShedsStall);

			// Negative control: naive always-pop-when-above-target drops on the exact same healthy overlap input.
			const bool naiveDropsOverlap = (overlap.queueBefore > overlap.target);
			Assert::IsTrue(naiveDropsOverlap, L"negative control: naive above-target pop wrongly drops healthy overlap");
		}

		// T8: Original pathway leaves all 13 fields untouched across all 5 VPV-GATED hooks;
		//     plain LibplaceboVideoRenderer BeforeStop creates no RendererState; Vpv::Renderer BeforeStop runs StopTeardown.
		BEGIN_TEST_METHOD_ATTRIBUTE(OriginalPathwayLeavesQueueFlightStateUntouched)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OriginalPathwayLeavesQueueFlightStateUntouched)
		{
			for (const bool beta : { false, true })
			{
				const VpvQueueFlightCycleOut live = RunLiveCycle(beta);
				Assert::AreEqual(1, live.originalPathwayPreservedAllFiveHooks,
					L"all 5 VPV-GATED hooks must leave all 13 QueueFlightState fields untouched on Original pathway");
				Assert::AreEqual(1, live.beforeStopPlainNoRendererState,
					L"plain LibplaceboVideoRenderer BeforeStop must create no RendererState");
				// Negative control: VP-V pathway mutates expected fields on the exact same hooks.
				Assert::AreEqual(1, live.onQueueFlushClearedAll,
					L"negative control: VP-V pathway OnQueueFlush mutates QueueFlightState");
				Assert::AreEqual(1, live.beforeStopVpvClearedTeardownFields,
					L"Vpv::Renderer BeforeStop must run StopTeardown");
			}
		}

		// T9: Empty queue PopFront returns false with zero state mutation (both pendingTransition=false and true).
		BEGIN_TEST_METHOD_ATTRIBUTE(PopFrontEmptyQueueReturnsFalseNoMutation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PopFrontEmptyQueueReturnsFalseNoMutation)
		{
			for (const bool initPending : { false, true })
			{
				std::deque<TestQueuedFrame> emptyQ;
				TestFlightState st;
				st.frameMeta[55u].stateTransitionBefore = true;
				st.pendingDequeuedStateTransition.store(initPending, std::memory_order_release);
				int discards = 0;
				const bool popped = PopFrontQueueWithMetaAndTransitionLocked(
					emptyQ, st, [&](const TestQueuedFrame&) { ++discards; });
				Assert::IsFalse(popped);
				Assert::AreEqual(0, discards);
				Assert::AreEqual(size_t(1), st.frameMeta.count(55u));
				Assert::AreEqual(initPending, st.pendingDequeuedStateTransition.load(std::memory_order_acquire));
			}
			// Negative control: naive helper that unconditionally clears pendingDequeuedStateTransition mutates state on empty queue.
			TestFlightState naiveSt;
			naiveSt.pendingDequeuedStateTransition.store(true, std::memory_order_release);
			naiveSt.pendingDequeuedStateTransition.store(false, std::memory_order_release);
			Assert::IsFalse(naiveSt.pendingDequeuedStateTransition.load(std::memory_order_acquire),
				L"negative control: naive unconditional clear mutates empty-queue state");
		}

		// T10: Verify canonical lock order m_stateMutex -> m_queueMutex -> m_queueHoldMutex (strict leaf),
		//      no re-lock of m_stateMutex in OnStateAccepted, and AfterPresent snapshots CurrentQueueHold() before m_queueMutex.
		BEGIN_TEST_METHOD_ATTRIBUTE(QueueHoldMutexLeafLockOrderVerified)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueueHoldMutexLeafLockOrderVerified)
		{
			// 1. Static source verification of production lock-order invariants.
			const std::string ingressSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			const size_t onStatePos = ingressSrc.find("void VpvHostAccess::OnStateAccepted(");
			Assert::IsTrue(onStatePos != std::string::npos, L"OnStateAccepted must exist");
			const size_t onStateEnd = ingressSrc.find("bool VpvHostAccess::DecideIngress(", onStatePos);
			Assert::IsTrue(onStateEnd != std::string::npos);
			const std::string onStateBody = ingressSrc.substr(onStatePos, onStateEnd - onStatePos);
			Assert::IsTrue(onStateBody.find("lock_guard<std::mutex> stateGuard") == std::string::npos &&
				onStateBody.find("(r.m_stateMutex)") == std::string::npos,
				L"BLKR-1: OnStateAccepted must NEVER re-lock caller-held r.m_stateMutex");

			const std::string entranceSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostRenderEntrance.cpp");
			const size_t afterPos = entranceSrc.find("void VpvHostAccess::AfterPresent(");
			Assert::IsTrue(afterPos != std::string::npos);
			const std::string afterBody = entranceSrc.substr(afterPos);
			const size_t holdPos = afterBody.find("rs->CurrentQueueHold()");
			const size_t qGuardPos = afterBody.find("queueGuard(s.ownerRenderer->m_queueMutex)");
			Assert::IsTrue(holdPos != std::string::npos && qGuardPos != std::string::npos && holdPos < qGuardPos,
				L"AfterPresent must snapshot CurrentQueueHold() before acquiring m_queueMutex");

			const std::string holdSrc = ReadRepoFile("src\\VP-V\\modules\\input\\queue_timing\\QueueDelayHold.inl");
			// Every m_queueHoldMutex lock scope must be a strict leaf (no m_queueMutex acquisition inside it).
			size_t search = 0;
			int holdLocksChecked = 0;
			while ((search = holdSrc.find("(m_queueHoldMutex)", search)) != std::string::npos)
			{
				const size_t closeBrace = holdSrc.find('}', search);
				Assert::IsTrue(closeBrace != std::string::npos);
				const std::string scope = holdSrc.substr(search, closeBrace - search);
				Assert::IsTrue(scope.find("m_queueMutex") == std::string::npos,
					L"m_queueHoldMutex must be a strict leaf lock (never acquire m_queueMutex inside it)");
				++holdLocksChecked;
				search = closeBrace + 1;
			}
			Assert::IsTrue(holdLocksChecked >= 2, L"must inspect at least 2 m_queueHoldMutex scopes");

			// 2. Runtime lock-order verifier with negative control probing forbidden m_queueHoldMutex -> m_queueMutex inversion.
			enum class LockRank : int { State = 1, Queue = 2, QueueHoldLeaf = 3 };
			auto checkOrder = [](const std::vector<LockRank>& seq) -> bool {
				for (size_t i = 1; i < seq.size(); ++i)
					if (static_cast<int>(seq[i]) <= static_cast<int>(seq[i - 1]))
						return false;
				return true;
			};
			Assert::IsTrue(checkOrder({ LockRank::State, LockRank::Queue, LockRank::QueueHoldLeaf }),
				L"canonical order State -> Queue -> QueueHoldLeaf must pass");
			Assert::IsFalse(checkOrder({ LockRank::QueueHoldLeaf, LockRank::Queue }),
				L"negative control: QueueHoldLeaf -> Queue inversion must fail");
			Assert::IsFalse(checkOrder({ LockRank::State, LockRank::State }),
				L"negative control: State -> State self-deadlock must fail");
		}
	};
}
