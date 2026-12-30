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

#include <algorithm>
#include <atomic>
#include <cctype>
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
using Vpv::QueueFlight::BuildPendingDropChunks;
using Vpv::QueueFlight::PendingDropChunk;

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
			int32_t onBacklogDropClearedAllPostRender = -1;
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

		std::string RepoRootPath()
		{
			std::string filePath(__FILE__);
			const size_t pos = filePath.find("src\\VP-V\\");
			const size_t posSlash = filePath.find("src/VP-V/");
			const size_t rootEnd = (pos != std::string::npos) ? pos : posSlash;
			Assert::IsTrue(rootEnd != std::string::npos, L"could not locate repo root from __FILE__");
			return filePath.substr(0, rootEnd);
		}

		std::string ReadRepoFile(const char* relPath)
		{
			const std::string full = RepoRootPath() + relPath;
			std::ifstream in(full, std::ios::binary);
			Assert::IsTrue(in.is_open(), L"source file must be readable");
			std::ostringstream ss;
			ss << in.rdbuf();
			return ss.str();
		}

		// Strip // and /* */ comments and string/char literal bodies so static lock-order scans
		// inspect executable tokens and balanced braces rather than comments or log strings.
		std::string StripCommentsAndStrings(const std::string& src)
		{
			std::string out;
			out.reserve(src.size());
			const size_t n = src.size();
			for (size_t i = 0; i < n; )
			{
				if (i + 1 < n && src[i] == '/' && src[i + 1] == '/')
				{
					i += 2;
					while (i < n && src[i] != '\n')
						++i;
					continue;
				}
				if (i + 1 < n && src[i] == '/' && src[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/'))
					{
						if (src[i] == '\n')
							out.push_back('\n');
						++i;
					}
					if (i + 1 < n)
						i += 2;
					continue;
				}
				if (src[i] == '"' || src[i] == '\'')
				{
					const char quote = src[i++];
					out.push_back(quote);
					while (i < n && src[i] != quote)
					{
						if (src[i] == '\\' && i + 1 < n)
							i += 2;
						else
							++i;
					}
					if (i < n)
						out.push_back(src[i++]);
					continue;
				}
				out.push_back(src[i++]);
			}
			return out;
		}

		// Returns index of the matching '}' closing the block that encloses `pos`, respecting nested `{ ... }`.
		size_t FindEnclosingBlockEnd(const std::string& code, size_t pos)
		{
			int depth = 0;
			for (size_t i = pos; i < code.size(); ++i)
			{
				if (code[i] == '{')
				{
					++depth;
				}
				else if (code[i] == '}')
				{
					if (depth == 0)
						return i;
					--depth;
				}
			}
			return std::string::npos;
		}

		bool IsIdentChar(char c)
		{
			return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
				(c >= '0' && c <= '9') || c == '_';
		}

		size_t FindIdentifier(const std::string& code, const std::string& ident, size_t startPos)
		{
			size_t p = startPos;
			while ((p = code.find(ident, p)) != std::string::npos)
			{
				const bool leftOk = (p == 0) || !IsIdentChar(code[p - 1]);
				const bool rightOk = (p + ident.size() >= code.size()) || !IsIdentChar(code[p + ident.size()]);
				if (leftOk && rightOk)
					return p;
				p += ident.size();
			}
			return std::string::npos;
		}

		// Returns true iff `pos` is a lock acquisition of the named mutex (not a member declaration).
		bool IsMutexAcquisitionAt(const std::string& code, size_t pos, size_t identLen)
		{
			// Check for `.lock()` right after identifier.
			size_t after = pos + identLen;
			while (after < code.size() && (code[after] == ' ' || code[after] == '\t'))
				++after;
			if (code.compare(after, 5, ".lock") == 0)
				return true;
			// Otherwise inspect backward on the same statement for lock_guard/unique_lock/scoped_lock
			// (supports both `(mutex)` and `{ mutex }` and `std::adopt_lock`/extra args).
			const size_t stmtStart = code.find_last_of(";\n", pos);
			const size_t from = (stmtStart == std::string::npos) ? 0 : stmtStart + 1;
			const std::string prefix = code.substr(from, pos - from);
			return prefix.find("lock_guard") != std::string::npos ||
				prefix.find("unique_lock") != std::string::npos ||
				prefix.find("scoped_lock") != std::string::npos;
		}

		// Verifies every m_queueHoldMutex lock acquisition is a strict leaf (no m_queueMutex or m_stateMutex
		// appears anywhere before the enclosing scope's balanced closing '}').
		bool VerifyQueueHoldLeafScopes(const std::string& rawSrc, int& outLocksChecked)
		{
			const std::string code = StripCommentsAndStrings(rawSrc);
			const std::string needle = "m_queueHoldMutex";
			size_t pos = 0;
			outLocksChecked = 0;
			while ((pos = FindIdentifier(code, needle, pos)) != std::string::npos)
			{
				if (!IsMutexAcquisitionAt(code, pos, needle.size()))
				{
					pos += needle.size();
					continue;
				}
				// Advance past the lock statement's `;` so brace-init `{ m_queueHoldMutex }` doesn't confuse depth.
				const size_t semi = code.find(';', pos + needle.size());
				if (semi == std::string::npos)
					return false;
				const size_t endBlock = FindEnclosingBlockEnd(code, semi + 1);
				if (endBlock == std::string::npos)
					return false;
				const std::string scope = code.substr(semi + 1, endBlock - (semi + 1));
				if (FindIdentifier(scope, "m_queueMutex", 0) != std::string::npos ||
					FindIdentifier(scope, "m_stateMutex", 0) != std::string::npos)
				{
					return false;
				}
				++outLocksChecked;
				pos = semi + 1;
			}
			return true;
		}

		// Verifies OnStateAccepted never locks m_stateMutex in any form (r., rs., lock_guard, unique_lock, .lock()).
		bool VerifyOnStateAcceptedNoStateRelock(const std::string& rawSrc)
		{
			const std::string code = StripCommentsAndStrings(rawSrc);
			const size_t fnPos = code.find("VpvHostAccess::OnStateAccepted(");
			if (fnPos == std::string::npos)
				return false;
			const size_t openBrace = code.find('{', fnPos);
			if (openBrace == std::string::npos)
				return false;
			const size_t closeBrace = FindEnclosingBlockEnd(code, openBrace + 1);
			if (closeBrace == std::string::npos)
				return false;
			const std::string body = code.substr(openBrace + 1, closeBrace - (openBrace + 1));
			return FindIdentifier(body, "m_stateMutex", 0) == std::string::npos;
		}

		// Verifies every CurrentQueueHold call in AfterPresent executes outside any m_queueMutex lock scope.
		bool VerifyAfterPresentHoldOutsideQueueMutex(const std::string& rawSrc, int& outHoldCallsFound)
		{
			const std::string code = StripCommentsAndStrings(rawSrc);
			const size_t fnPos = code.find("VpvHostAccess::AfterPresent(");
			if (fnPos == std::string::npos)
				return false;
			const size_t openBrace = code.find('{', fnPos);
			if (openBrace == std::string::npos)
				return false;
			const size_t closeBrace = FindEnclosingBlockEnd(code, openBrace + 1);
			if (closeBrace == std::string::npos)
				return false;
			const std::string body = code.substr(openBrace + 1, closeBrace - (openBrace + 1));

			// Collect all [lockSemi, enclosingBlockEnd] intervals where m_queueMutex is held.
			std::vector<std::pair<size_t, size_t>> heldRanges;
			const std::string qNeedle = "m_queueMutex";
			size_t qPos = 0;
			while ((qPos = FindIdentifier(body, qNeedle, qPos)) != std::string::npos)
			{
				if (IsMutexAcquisitionAt(body, qPos, qNeedle.size()))
				{
					const size_t semi = body.find(';', qPos + qNeedle.size());
					if (semi == std::string::npos)
						return false;
					const size_t endBlock = FindEnclosingBlockEnd(body, semi + 1);
					if (endBlock == std::string::npos)
						return false;
					heldRanges.push_back(std::make_pair(qPos, endBlock));
					qPos = semi + 1;
				}
				else
				{
					qPos += qNeedle.size();
				}
			}
			if (heldRanges.empty())
				return false;

			outHoldCallsFound = 0;
			size_t hPos = 0;
			const std::string hNeedle = "CurrentQueueHold";
			while ((hPos = body.find(hNeedle, hPos)) != std::string::npos)
			{
				++outHoldCallsFound;
				for (const auto& rng : heldRanges)
				{
					if (hPos >= rng.first && hPos <= rng.second)
						return false;
				}
				hPos += hNeedle.size();
			}
			return outHoldCallsFound > 0;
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
				Assert::AreEqual(1, live.onBacklogDropClearedAllPostRender, L"OnBacklogDrop on VP-V must clear all 4 postRenderBacklog* + backlogRun while preserving in-flight fields");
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
			Assert::AreEqual(23.976, st.frameMeta.at(10u).filmHz, 1e-9, L"pop #1 must preserve frameMeta[10].filmHz intact");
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

			// Re-arm and test exact match (both lowLatency=true and lowLatency=false): disarms all 4, second read returns false.
			st.ArmPostRenderBacklogCheckLocked(true, 7u, 1001u);
			const auto hit = st.TryConsumePostRenderBacklogCheckLocked(1001u, 7u);
			Assert::IsTrue(hit.matched);
			Assert::IsTrue(hit.lowLatency);
			Assert::IsTrue(AllPostRenderCleared(st));
			const auto second = st.TryConsumePostRenderBacklogCheckLocked(1001u, 7u);
			Assert::IsFalse(second.matched);

			st.ArmPostRenderBacklogCheckLocked(false, 9u, 1001u);
			const auto hitNonLl = st.TryConsumePostRenderBacklogCheckLocked(1001u, 9u);
			Assert::IsTrue(hitNonLl.matched);
			Assert::IsFalse(hitNonLl.lowLatency);
			Assert::IsTrue(AllPostRenderCleared(st));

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

		// T5: Deterministic multi-threaded concurrency stress across Arm/TryConsume/Disarm/all 5 ResetModes
		//     (also executed 10x quiet + 10x CPU-oversubscribed in separate processes at the verification gate).
		BEGIN_TEST_METHOD_ATTRIBUTE(ConcurrencyRepeatStress)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConcurrencyRepeatStress)
		{
			std::mutex queueMutex;
			TestFlightState st;
			std::atomic<uint64_t> gen{ 1u };
			std::atomic<int> ready{ 0 };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> tornReads{ 0u };
			std::atomic<uint64_t> matchedConsumes{ 0u };
			std::atomic<uint64_t> resets{ 0u };

			// Render thread: arms under queueMutex with (lowLatency == odd(g), gen = g, tid = odd ? 5001 : 5002)
			// and consumes on tid = 5001 (must see coherent lowLatency == true and odd gen whenever matched!).
			std::thread renderThread([&]() {
				ready.fetch_add(1, std::memory_order_acq_rel);
				while (ready.load(std::memory_order_acquire) < 2)
					std::this_thread::yield();
				for (uint64_t i = 0; i < 20000u || resets.load(std::memory_order_relaxed) < 20u; ++i)
				{
					{
						std::lock_guard<std::mutex> lk(queueMutex);
						const uint64_t g = gen.load(std::memory_order_acquire);
						const bool ll = (g & 1u) != 0u;
						const uint32_t tid = ll ? 5001u : 5002u;
						st.ArmPostRenderBacklogCheckLocked(ll, g, tid);
					}
					{
						std::lock_guard<std::mutex> lk(queueMutex);
						const uint64_t curGen = gen.load(std::memory_order_acquire);
						const auto c = st.TryConsumePostRenderBacklogCheckLocked(5001u, curGen);
						if (c.matched)
						{
							matchedConsumes.fetch_add(1u, std::memory_order_relaxed);
							if (!c.lowLatency || (curGen & 1u) == 0u)
								tornReads.fetch_add(1u, std::memory_order_relaxed);
						}
					}
					if ((i & 63u) == 0u)
						std::this_thread::yield();
				}
				stop.store(true, std::memory_order_release);
			});

			// Reset/flush thread: cycles through Disarm and all 5 ResetModes while bumping generation under queueMutex.
			std::thread resetThread([&]() {
				const ResetMode modes[5] = {
					ResetMode::GenerationReset,
					ResetMode::MaterialSourceTransition,
					ResetMode::StopTeardown,
					ResetMode::WaitForDequeue,
					ResetMode::BacklogDrop
				};
				ready.fetch_add(1, std::memory_order_acq_rel);
				while (ready.load(std::memory_order_acquire) < 2)
					std::this_thread::yield();
				uint64_t step = 0;
				while (!stop.load(std::memory_order_acquire))
				{
					{
						std::lock_guard<std::mutex> lk(queueMutex);
						gen.fetch_add(1u, std::memory_order_acq_rel);
						if ((step % 6u) == 0u)
							st.DisarmPostRenderBacklogCheckLocked();
						else
							st.ResetLocked(modes[(step - 1u) % 5u]);
						if (st.postRenderBacklogCheckArmed || st.postRenderBacklogGeneration != 0u ||
							st.postRenderBacklogThreadId != 0u || st.postRenderBacklogLowLatency)
						{
							tornReads.fetch_add(1u, std::memory_order_relaxed);
						}
						resets.fetch_add(1u, std::memory_order_relaxed);
						++step;
					}
					if ((step & 63u) == 0u)
						std::this_thread::yield();
				}
			});

			renderThread.join();
			resetThread.join();
			Assert::AreEqual(uint64_t(0), tornReads.load(), L"locked arm/consume/disarm/reset must have 0 torn reads and 0 stale post-reset metadata");
			Assert::IsTrue(resets.load() >= 20u, L"reset thread must have executed concurrently");
			Assert::IsTrue(matchedConsumes.load() > 0u, L"render thread must have recorded non-zero coherent TryConsume matches");

			// Negative control on the exact same 2-thread concurrent workload: pre-fix partial disarm
			// (clearing only postRenderBacklogCheckArmed = false) leaves dirty gen/tid/ll observed by the checker.
			{
				std::mutex naiveMutex;
				TestFlightState naiveSt;
				std::atomic<uint64_t> naiveGen{ 1u };
				std::atomic<int> naiveReady{ 0 };
				std::atomic<bool> naiveStop{ false };
				std::atomic<uint64_t> naiveResetsAfterArm{ 0u };
				std::atomic<bool> naiveArmedOnce{ false };
				std::atomic<uint64_t> naiveStaleResidue{ 0u };

				std::thread naiveRender([&]() {
					naiveReady.fetch_add(1, std::memory_order_acq_rel);
					while (naiveReady.load(std::memory_order_acquire) < 2)
						std::this_thread::yield();
					for (uint64_t i = 0; i < 4000u || naiveResetsAfterArm.load(std::memory_order_relaxed) < 10u; ++i)
					{
						{
							std::lock_guard<std::mutex> lk(naiveMutex);
							const uint64_t g = naiveGen.load(std::memory_order_acquire);
							naiveSt.ArmPostRenderBacklogCheckLocked(true, g, 5001u);
							naiveArmedOnce.store(true, std::memory_order_release);
						}
						if ((i & 63u) == 0u)
							std::this_thread::yield();
					}
					naiveStop.store(true, std::memory_order_release);
				});
				std::thread naiveReset([&]() {
					naiveReady.fetch_add(1, std::memory_order_acq_rel);
					while (naiveReady.load(std::memory_order_acquire) < 2)
						std::this_thread::yield();
					uint64_t step = 0;
					while (!naiveStop.load(std::memory_order_acquire))
					{
						{
							std::lock_guard<std::mutex> lk(naiveMutex);
							naiveGen.fetch_add(1u, std::memory_order_acq_rel);
							// Pre-fix bug: clears armed flag only, leaving generation/tid/lowLatency dirty.
							naiveSt.postRenderBacklogCheckArmed = false;
							if (!naiveSt.postRenderBacklogCheckArmed &&
								(naiveSt.postRenderBacklogGeneration != 0u ||
									naiveSt.postRenderBacklogThreadId != 0u ||
									naiveSt.postRenderBacklogLowLatency))
							{
								naiveStaleResidue.fetch_add(1u, std::memory_order_relaxed);
							}
							if (naiveArmedOnce.load(std::memory_order_acquire))
								naiveResetsAfterArm.fetch_add(1u, std::memory_order_relaxed);
							++step;
						}
						if ((step & 63u) == 0u)
							std::this_thread::yield();
					}
				});
				naiveRender.join();
				naiveReset.join();
				Assert::IsTrue(naiveStaleResidue.load() > 0u,
					L"negative control: pre-fix partial disarm on the same concurrent workload must leak dirty gen/tid/ll");
			}
		}

		// T6: OnBacklogDrop counts only real never-dequeued frames and propagates transition.
		BEGIN_TEST_METHOD_ATTRIBUTE(OnBacklogDropCountsRealDropsAndPropagatesTransition)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnBacklogDropCountsRealDropsAndPropagatesTransition)
		{
			// Non-empty survivor queue [seq=13] with pre-existing survivor metadata at seq=13 and seq=14.
			TestFlightState st;
			st.frameMeta[10u] = TestMeta{ /*dequeuedOnce=*/true, /*stateTransitionBefore=*/false, 24.0 };
			st.frameMeta[11u] = TestMeta{ /*dequeuedOnce=*/false, /*stateTransitionBefore=*/true, 24.0 };
			st.frameMeta[12u] = TestMeta{ /*dequeuedOnce=*/false, /*stateTransitionBefore=*/false, 24.0 };
			st.frameMeta[13u] = TestMeta{ /*dequeuedOnce=*/false, /*stateTransitionBefore=*/false, 25.0 };
			st.frameMeta[14u] = TestMeta{ /*dequeuedOnce=*/false, /*stateTransitionBefore=*/false, 30.0 };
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
			Assert::AreEqual(size_t(1), st.frameMeta.count(14u), L"must preserve metadata for seq >= nextSeq");
			Assert::IsTrue(st.frameMeta[13u].stateTransitionBefore);
			Assert::AreEqual(25.0, st.frameMeta[13u].filmHz, 1e-9, L"must preserve existing survivor fields on seq=13");
			Assert::AreEqual(30.0, st.frameMeta[14u].filmHz, 1e-9);

			// Only dequeuedOnce entries < nextSeq -> realDroppedFrames == 0.
			{
				TestFlightState stOnlyDeq;
				stOnlyDeq.frameMeta[5u] = TestMeta{ /*dequeuedOnce=*/true, /*stateTransitionBefore=*/false, 24.0 };
				std::deque<TestQueuedFrame> q2;
				q2.push_back(TestQueuedFrame{ 6u, false });
				const BacklogDropPruneResult resOnlyDeq = BacklogDropPruneAndCountLocked(q2, stOnlyDeq);
				Assert::AreEqual(uint64_t(0), resOnlyDeq.realDroppedFrames, L"already-dequeued entries must not count as real drops");
				Assert::IsFalse(resOnlyDeq.droppedTransition);
				Assert::AreEqual(size_t(0), stOnlyDeq.frameMeta.count(5u));
			}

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
				// Negative control: all 5 VP-V pathway hooks mutate expected fields on the exact same hooks.
				Assert::AreEqual(1, live.onQueueFlushClearedAll,
					L"negative control: VP-V pathway OnQueueFlush mutates QueueFlightState");
				Assert::AreEqual(1, live.onBacklogDropClearedAllPostRender,
					L"negative control: VP-V pathway OnBacklogDrop mutates QueueFlightState");
				Assert::AreEqual(1, live.onStateAcceptedClearedAllPostRender,
					L"negative control: VP-V pathway OnStateAccepted(true) mutates QueueFlightState");
				Assert::AreEqual(1, live.beforeResetClearedAll,
					L"negative control: VP-V pathway BeforeReset mutates QueueFlightState");
				Assert::AreEqual(1, live.beforeResetLiveQueueClearedAll,
					L"negative control: VP-V pathway BeforeResetLiveQueue mutates QueueFlightState");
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
			// Negative control on the exact same empty queue input: a naive helper that resets
			// pendingDequeuedStateTransition before checking queue.empty() corrupts state on an empty queue.
			auto naivePopFrontForgetsEmptyGuard = [](std::deque<TestQueuedFrame>& q, TestFlightState& st) -> bool {
				st.pendingDequeuedStateTransition.store(false, std::memory_order_release);
				if (q.empty())
					return false;
				q.pop_front();
				return true;
			};
			std::deque<TestQueuedFrame> emptyQ;
			TestFlightState naiveSt;
			naiveSt.frameMeta[55u].stateTransitionBefore = true;
			naiveSt.pendingDequeuedStateTransition.store(true, std::memory_order_release);
			Assert::IsFalse(naivePopFrontForgetsEmptyGuard(emptyQ, naiveSt));
			Assert::IsFalse(naiveSt.pendingDequeuedStateTransition.load(std::memory_order_acquire),
				L"negative control: naive helper without early empty guard mutates pendingDequeuedStateTransition");
		}

		// T10: Verify canonical lock order m_stateMutex -> m_queueMutex -> m_queueHoldMutex (strict leaf),
		//      no re-lock of m_stateMutex in OnStateAccepted, and AfterPresent snapshots CurrentQueueHold()
		//      strictly outside every m_queueMutex scope (with balanced-brace negative-control proofs).
		BEGIN_TEST_METHOD_ATTRIBUTE(QueueHoldMutexLeafLockOrderVerified)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueueHoldMutexLeafLockOrderVerified)
		{
			// 1. Production source verification across all files that acquire m_queueHoldMutex / OnStateAccepted / AfterPresent.
			const std::string ingressSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			Assert::IsTrue(VerifyOnStateAcceptedNoStateRelock(ingressSrc),
				L"BLKR-1: OnStateAccepted must NEVER lock m_stateMutex in any form (caller holds it)");

			const std::string entranceSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostRenderEntrance.cpp");
			int afterPresentHoldCalls = 0;
			Assert::IsTrue(VerifyAfterPresentHoldOutsideQueueMutex(entranceSrc, afterPresentHoldCalls),
				L"AfterPresent must call CurrentQueueHold() strictly outside every m_queueMutex scope");
			Assert::IsTrue(afterPresentHoldCalls >= 1, L"AfterPresent must inspect at least 1 CurrentQueueHold call");

			int holdLocksDelay = 0;
			const std::string holdSrc = ReadRepoFile("src\\VP-V\\modules\\input\\queue_timing\\QueueDelayHold.inl");
			Assert::IsTrue(VerifyQueueHoldLeafScopes(holdSrc, holdLocksDelay),
				L"QueueDelayHold.inl: every m_queueHoldMutex scope must be a strict leaf lock");
			Assert::IsTrue(holdLocksDelay >= 2, L"QueueDelayHold.inl must contain at least 2 m_queueHoldMutex scopes");

			int holdLocksTimeline = 0;
			const std::string timelineSrc = ReadRepoFile("src\\VP-V\\modules\\motion\\consumers\\PhaseTimeline.inl");
			Assert::IsTrue(VerifyQueueHoldLeafScopes(timelineSrc, holdLocksTimeline),
				L"PhaseTimeline.inl: every m_queueHoldMutex scope must be a strict leaf lock");
			Assert::IsTrue(holdLocksTimeline >= 1, L"PhaseTimeline.inl must contain at least 1 m_queueHoldMutex scope");

			// 2. Real negative controls fed directly into the exact same static verifiers above,
			//    proving each catches real inversions (including past nested inner `{ ... }` blocks and aliases).
			{
				const std::string badLeafNestedBlock =
					"void Bad() {\n"
					"  std::unique_lock<std::mutex> h{ m_queueHoldMutex };\n"
					"  { int inner = 1; (void)inner; }\n"
					"  std::lock_guard<std::mutex> q(m_queueMutex);\n"
					"}\n";
				int checked = 0;
				Assert::IsFalse(VerifyQueueHoldLeafScopes(badLeafNestedBlock, checked),
					L"negative control: leaf verifier must catch m_queueMutex after a nested inner block inside m_queueHoldMutex");
			}
			{
				const std::string badLeafStateLock =
					"void Bad2() {\n"
					"  std::lock_guard<std::mutex> h(m_queueHoldMutex);\n"
					"  r.m_stateMutex.lock();\n"
					"}\n";
				int checked = 0;
				Assert::IsFalse(VerifyQueueHoldLeafScopes(badLeafStateLock, checked),
					L"negative control: leaf verifier must catch m_stateMutex.lock() inside m_queueHoldMutex");
			}
			{
				const std::string badOnStateRelock =
					"void VpvHostAccess::OnStateAccepted(LibplaceboVideoRenderer& r, bool m) {\n"
					"  std::unique_lock<std::mutex> sg(rs.m_stateMutex);\n"
					"}\n";
				Assert::IsFalse(VerifyOnStateAcceptedNoStateRelock(badOnStateRelock),
					L"negative control: OnStateAccepted verifier must catch rs.m_stateMutex re-lock");
			}
			{
				const std::string badAfterPresentHoldInsideQueue =
					"void VpvHostAccess::AfterPresent(ImplState& s) {\n"
					"  std::unique_lock<std::mutex> anyName(s.ownerRenderer->m_queueMutex);\n"
					"  { int inner = 0; (void)inner; }\n"
					"  auto h = rs->CurrentQueueHold();\n"
					"}\n";
				int calls = 0;
				Assert::IsFalse(VerifyAfterPresentHoldOutsideQueueMutex(badAfterPresentHoldInsideQueue, calls),
					L"negative control: AfterPresent verifier must catch CurrentQueueHold inside a renamed m_queueMutex scope");
			}
		}

		// Exact host drop seq tracking across PopFrontQueueWithMetaAndTransitionLocked,
		// BacklogDropPruneAndCountLocked(empty vs non-empty), RecordPendingDropLocked cap,
		// TakePendingDropsBeforeLocked split, and ResetMode::GenerationReset clear.
		BEGIN_TEST_METHOD_ATTRIBUTE(PendingDropSeqsTrackExactUndequeuedDropsAcrossAllPaths)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PendingDropSeqsTrackExactUndequeuedDropsAcrossAllPaths)
		{
			// 1. PopFrontQueueWithMetaAndTransitionLocked records !dequeuedOnce only when no repeat remains.
			{
				TestFlightState st;
				st.frameMeta[10u] = TestMeta{ /*dequeuedOnce=*/false, false, 60.0 };
				st.frameMeta[11u] = TestMeta{ /*dequeuedOnce=*/true, false, 60.0 };
				st.frameMeta[12u] = TestMeta{ /*dequeuedOnce=*/false, false, 60.0 };
				std::deque<TestQueuedFrame> q;
				q.push_back(TestQueuedFrame{ 10u, false });
				q.push_back(TestQueuedFrame{ 10u, true }); // cadence repeat of 10 still queued
				q.push_back(TestQueuedFrame{ 11u, false });
				q.push_back(TestQueuedFrame{ 12u, false });

				Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [](const TestQueuedFrame&) {}));
				Assert::AreEqual(size_t(0), st.pendingDropSeqs.size(), L"repeat of seq 10 still queued must not record drop yet");
				Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [](const TestQueuedFrame&) {}));
				Assert::AreEqual(size_t(1), st.pendingDropSeqs.size(), L"last copy of undequeued seq 10 must record drop");
				Assert::AreEqual(uint64_t(10), st.pendingDropSeqs[0]);
				Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [](const TestQueuedFrame&) {}));
				Assert::AreEqual(size_t(1), st.pendingDropSeqs.size(), L"already-dequeued seq 11 must not record drop");
				Assert::IsTrue(PopFrontQueueWithMetaAndTransitionLocked(q, st, [](const TestQueuedFrame&) {}));
				Assert::AreEqual(size_t(2), st.pendingDropSeqs.size(), L"undequeued seq 12 must record drop");
				Assert::AreEqual(uint64_t(12), st.pendingDropSeqs[1]);

				// TakePendingDropsBeforeLocked(0) returns empty without draining.
				const std::vector<uint64_t> before0 = st.TakePendingDropsBeforeLocked(0u);
				Assert::AreEqual(size_t(0), before0.size(), L"TakePendingDropsBeforeLocked(0) must return empty without draining");
				Assert::AreEqual(size_t(2), st.pendingDropSeqs.size());

				// TakePendingDropsBeforeLocked(12) drains < 12 and retains >= 12.
				const std::vector<uint64_t> before12 = st.TakePendingDropsBeforeLocked(12u);
				Assert::AreEqual(size_t(1), before12.size());
				Assert::AreEqual(uint64_t(10), before12[0]);
				Assert::AreEqual(size_t(1), st.pendingDropSeqs.size());
				Assert::AreEqual(uint64_t(12), st.pendingDropSeqs[0]);
			}

			// 2. BacklogDropPruneAndCountLocked records undequeued seqs ONLY when queue empties (non-empty notifies directly),
			//    and sorts ascending before capping so > kMaxPendingDropSeqs drops retain newest sequences deterministically.
			{
				TestFlightState stNonEmpty;
				stNonEmpty.frameMeta[20u] = TestMeta{ false, false, 60.0 };
				stNonEmpty.frameMeta[21u] = TestMeta{ false, false, 60.0 };
				std::deque<TestQueuedFrame> q;
				q.push_back(TestQueuedFrame{ 21u, false });
				(void)BacklogDropPruneAndCountLocked(q, stNonEmpty);
				Assert::AreEqual(size_t(0), stNonEmpty.pendingDropSeqs.size(),
					L"non-empty backlog prune notifies Drop directly in OnBacklogDrop and must not double-record");

				TestFlightState stEmpty;
				stEmpty.frameMeta[30u] = TestMeta{ true, false, 60.0 };
				stEmpty.frameMeta[31u] = TestMeta{ false, false, 60.0 };
				std::deque<TestQueuedFrame> emptyQ;
				(void)BacklogDropPruneAndCountLocked(emptyQ, stEmpty);
				Assert::AreEqual(size_t(1), stEmpty.pendingDropSeqs.size(),
					L"empty-queue backlog prune must record undequeued seq 31 for next dequeue");
				Assert::AreEqual(uint64_t(31), stEmpty.pendingDropSeqs[0]);

				TestFlightState stEmptyOverflow;
				const uint64_t totalUndequeued = TestFlightState::kMaxPendingDropSeqs + 7u;
				for (uint64_t s = 1u; s <= totalUndequeued; ++s)
					stEmptyOverflow.frameMeta[s] = TestMeta{ false, false, 60.0 };
				std::deque<TestQueuedFrame> emptyQ2;
				(void)BacklogDropPruneAndCountLocked(emptyQ2, stEmptyOverflow);
				Assert::AreEqual(TestFlightState::kMaxPendingDropSeqs, stEmptyOverflow.pendingDropSeqs.size());
				Assert::AreEqual(uint64_t(7u), stEmptyOverflow.pendingDropSeqsOverflowCount,
					L"empty-queue backlog overflow must count exact evicted older drops");
				Assert::AreEqual(uint64_t(8u), stEmptyOverflow.pendingDropSeqs.front(),
					L"empty-queue backlog overflow must retain newest ascending sequences deterministically");
				Assert::AreEqual(totalUndequeued, stEmptyOverflow.pendingDropSeqs.back());
			}

			// 3. Deduplication, cap + overflow counter, non-GenerationReset preservation, and GenerationReset clear.
			{
				TestFlightState st;
				st.RecordPendingDropLocked(0u);
				Assert::AreEqual(size_t(0), st.pendingDropSeqs.size(), L"seq 0 must be ignored");
				st.RecordPendingDropLocked(42u);
				st.RecordPendingDropLocked(42u);
				Assert::AreEqual(size_t(1), st.pendingDropSeqs.size(), L"duplicate pending drop seq must not consume cap slots");

				// Non-GenerationReset modes must preserve pendingDropSeqs.
				const TestFlightState::ResetMode preserveModes[] = {
					TestFlightState::ResetMode::MaterialSourceTransition,
					TestFlightState::ResetMode::StopTeardown,
					TestFlightState::ResetMode::WaitForDequeue,
					TestFlightState::ResetMode::BacklogDrop
				};
				for (TestFlightState::ResetMode m : preserveModes)
				{
					st.ResetLocked(m);
					Assert::AreEqual(size_t(1), st.pendingDropSeqs.size(), L"non-GenerationReset must preserve pendingDropSeqs");
				}

				st.ResetLocked(TestFlightState::ResetMode::GenerationReset);
				Assert::AreEqual(size_t(0), st.pendingDropSeqs.size());

				for (uint64_t s = 1u; s <= TestFlightState::kMaxPendingDropSeqs + 5u; ++s)
					st.RecordPendingDropLocked(s);
				Assert::AreEqual(TestFlightState::kMaxPendingDropSeqs, st.pendingDropSeqs.size());
				Assert::AreEqual(uint64_t(5u), st.pendingDropSeqsOverflowCount,
					L"cap overflow must visibly count discarded older drop seqs");
				Assert::AreEqual(uint64_t(6u), st.pendingDropSeqs.front(), L"overflow cap must retain newest entries");
				Assert::AreEqual(uint64_t(TestFlightState::kMaxPendingDropSeqs + 5u), st.pendingDropSeqs.back());
				// Duplicate push while AT cap must not evict oldest or bump overflow counter (dedup before cap).
				st.RecordPendingDropLocked(TestFlightState::kMaxPendingDropSeqs + 5u);
				Assert::AreEqual(TestFlightState::kMaxPendingDropSeqs, st.pendingDropSeqs.size());
				Assert::AreEqual(uint64_t(5u), st.pendingDropSeqsOverflowCount,
					L"duplicate push while at cap must not evict or increment overflow counter");
				Assert::AreEqual(uint64_t(6u), st.pendingDropSeqs.front());
				// Non-GenerationReset modes must also preserve pendingDropSeqsOverflowCount.
				for (TestFlightState::ResetMode m : preserveModes)
				{
					st.ResetLocked(m);
					Assert::AreEqual(uint64_t(5u), st.pendingDropSeqsOverflowCount,
						L"non-GenerationReset must preserve pendingDropSeqsOverflowCount");
				}
				st.ResetLocked(TestFlightState::ResetMode::GenerationReset);
				Assert::AreEqual(size_t(0), st.pendingDropSeqs.size(), L"GenerationReset must clear pendingDropSeqs");
				Assert::AreEqual(uint64_t(0u), st.pendingDropSeqsOverflowCount, L"GenerationReset must clear overflow counter");
			}
		}

		// Verifies BuildPendingDropChunks drift-suffix exclusion, driftDropDelta >= sourceSequence underflow guard,
		// contiguous chunking <= 16 (kMaxDropsPerEvent), dedup/sorting, and host call-site wiring (including pendingLowLatencyDrop).
		BEGIN_TEST_METHOD_ATTRIBUTE(BuildPendingDropChunksAndHostDropWiringInvariants)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BuildPendingDropChunksAndHostDropWiringInvariants)
		{
			// 1. Drift-drop suffix exclusion [sourceSequence - driftDropDelta, sourceSequence) + dedup + sort + non-contiguous split.
			{
				const std::vector<uint64_t> raw = { 0u, 24u, 23u, 20u, 21u, 21u, 15u, 25u };
				// sourceSequence = 25, driftDropDelta = 2 -> driftStart = 23 -> excludes 0, 23, 24, 25 -> keeps {15}, {20, 21}.
				const std::vector<PendingDropChunk> chunks = BuildPendingDropChunks(raw, 25u, 2u, 16u);
				Assert::AreEqual(size_t(2), chunks.size());
				Assert::AreEqual(uint64_t(16u), chunks[0].survivorSeq);
				Assert::AreEqual(uint32_t(1u), chunks[0].count);
				Assert::AreEqual(uint64_t(22u), chunks[1].survivorSeq);
				Assert::AreEqual(uint32_t(2u), chunks[1].count);
			}

			// 2. Underflow guard: driftDropDelta >= sourceSequence sets driftStart = 0 and returns empty (zero wrap).
			{
				const std::vector<uint64_t> raw = { 1u, 5u, 10u };
				Assert::AreEqual(size_t(0), BuildPendingDropChunks(raw, 10u, 10u, 16u).size());
				Assert::AreEqual(size_t(0), BuildPendingDropChunks(raw, 10u, 25u, 16u).size());
				Assert::AreEqual(size_t(0), BuildPendingDropChunks(raw, 0u, 0u, 16u).size());
				Assert::AreEqual(size_t(0), BuildPendingDropChunks(raw, 20u, 0u, 0u).size());
			}

			// 3. Contiguous run > 16 splits cleanly at 16 (matching SkeletonModule::kMaxDropsPerEvent) with exact coverage.
			{
				std::vector<uint64_t> raw;
				for (uint64_t s = 10u; s <= 29u; ++s) // 20 contiguous drops
					raw.push_back(s);
				const std::vector<PendingDropChunk> chunks = BuildPendingDropChunks(raw, 30u, 0u, 16u);
				Assert::AreEqual(size_t(2), chunks.size());
				Assert::AreEqual(uint64_t(26u), chunks[0].survivorSeq);
				Assert::AreEqual(uint32_t(16u), chunks[0].count);
				Assert::AreEqual(uint64_t(30u), chunks[1].survivorSeq);
				Assert::AreEqual(uint32_t(4u), chunks[1].count);
			}

			// 4. Host drop-site wiring contract: pendingLowLatencyDrop + OnFrameEnqueued + TimedFileFrames + Original-gated OnFrameDequeued.
			{
				const std::string ingressSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
				const size_t llPos = ingressSrc.find("pendingLowLatencyDrop.exchange");
				Assert::IsTrue(llPos != std::string::npos);
				const size_t llReturnPos = ingressSrc.find("return;", llPos);
				Assert::IsTrue(llReturnPos != std::string::npos);
				const size_t llRecPos = ingressSrc.find("RecordPendingDropLocked(dropped.sourceSequence)", llPos);
				Assert::IsTrue(llRecPos != std::string::npos && llRecPos < llReturnPos,
					L"pendingLowLatencyDrop early return must record dropped.sourceSequence via RecordPendingDropLocked");

				const size_t evictPos = ingressSrc.find("evicted.emplace_back(seq, it->second)");
				Assert::IsTrue(evictPos != std::string::npos);
				const size_t evictRecPos = ingressSrc.find("RecordPendingDropLocked(seq)", evictPos);
				Assert::IsTrue(evictRecPos != std::string::npos && evictRecPos < evictPos + 200u,
					L"OnFrameEnqueued overflow eviction must record evicted seq via RecordPendingDropLocked");

				const std::string fileSrc = ReadRepoFile("src\\VP-V\\modules\\input\\queue_timing\\TimedFileFrames.inl");
				Assert::IsTrue(fileSrc.find("RecordPendingDropLocked(droppedSeq)") != std::string::npos,
					L"TimedFileFrames overflow eviction must record droppedSeq");

				// Brace-balanced enclosing-scope check: BuildPendingDropChunks must live strictly inside an
				// `if (!originalOnDequeue) { ... }` block (not merely anywhere after an earlier block).
				auto callInsideOriginalGate = [](const std::string& src, const std::string& callToken) -> bool {
					const size_t callPos = src.find(callToken);
					if (callPos == std::string::npos)
						return false;
					size_t searchPos = 0u;
					while (true)
					{
						const size_t gatePos = src.find("if (!originalOnDequeue)", searchPos);
						if (gatePos == std::string::npos || gatePos > callPos)
							return false;
						const size_t openBrace = src.find('{', gatePos);
						if (openBrace == std::string::npos || openBrace > callPos)
							return false;
						int depth = 1;
						size_t closeBrace = openBrace + 1u;
						for (; closeBrace < src.size() && depth > 0; ++closeBrace)
						{
							if (src[closeBrace] == '{') ++depth;
							else if (src[closeBrace] == '}') --depth;
						}
						if (depth == 0 && callPos > openBrace && callPos < closeBrace)
							return true;
						searchPos = gatePos + 1u;
					}
				};
				const std::string dispatchSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostQueueDispatch.cpp");
				const std::string flightSrc = ReadRepoFile("src\\VP-V\\core\\vprenderer\\QueueFlightState.h");
				Assert::IsTrue(callInsideOriginalGate(dispatchSrc, "BuildDequeueDropActions"),
					L"OnFrameDequeued must emit BuildDequeueDropActions strictly inside a brace-balanced if (!originalOnDequeue) block");
				Assert::IsTrue(flightSrc.find("BuildPendingDropChunks") != std::string::npos,
					L"BuildDequeueDropActions in QueueFlightState.h must delegate drop chunking to BuildPendingDropChunks");
				// Negative control: call placed after the closing brace of if (!originalOnDequeue) MUST be rejected.
				const std::string badDispatch =
					"if (!originalOnDequeue) {\n  int a = 1;\n}\nBuildDequeueDropActions(x, 1, 0);\n";
				Assert::IsFalse(callInsideOriginalGate(badDispatch, "BuildDequeueDropActions"),
					L"negative control: call outside if (!originalOnDequeue) closing brace must be rejected");
			}
		}

		// Fix 6: LvrHostQueueDispatch::OnFrameDequeued must emit RendererExtension::QueueEvent::Gap
		// when pendingDropOverflowCount > 0u strictly inside if (!originalOnDequeue) and before
		// FramePhase::Begin, while preventing duplicate Gap emission via emittedOverflowGap when
		// dequeuedMeta.gapBefore is also true.
		BEGIN_TEST_METHOD_ATTRIBUTE(DropOverflowEmitsSingleGapBeforeBeginInsideOriginalGate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DropOverflowEmitsSingleGapBeforeBeginInsideOriginalGate)
		{
			// Brace-balanced Original-gate verifier matching callInsideOriginalGate over comment/string-stripped code.
			auto callInsideOriginalGate = [](const std::string& rawSrc, const std::string& callToken) -> bool {
				const std::string code = StripCommentsAndStrings(rawSrc);
				const size_t callPos = code.find(callToken);
				if (callPos == std::string::npos)
					return false;
				size_t searchPos = 0u;
				while (true)
				{
					const size_t gatePos = code.find("if (!originalOnDequeue)", searchPos);
					if (gatePos == std::string::npos || gatePos > callPos)
						return false;
					const size_t openBrace = code.find('{', gatePos);
					if (openBrace == std::string::npos || openBrace > callPos)
						return false;
					const size_t closeBrace = FindEnclosingBlockEnd(code, openBrace + 1u);
					if (closeBrace == std::string::npos)
						return false;
					if (callPos > openBrace && callPos < closeBrace)
						return true;
					searchPos = gatePos + 1u;
				}
			};

			auto verifyOverflowGapContract = [&](const std::string& rawSrc) -> bool {
				const std::string code = StripCommentsAndStrings(rawSrc);
				const size_t ovfTokenPos = code.find("if (pendingDropOverflowCount > 0u)");
				if (ovfTokenPos == std::string::npos)
					return false;
				if (!callInsideOriginalGate(rawSrc, "if (pendingDropOverflowCount > 0u)"))
					return false;

				// Extract the enclosing brace-balanced if (!originalOnDequeue) { ... } body.
				size_t gateOpen = std::string::npos;
				size_t gateClose = std::string::npos;
				size_t searchPos = 0u;
				while (true)
				{
					const size_t gatePos = code.find("if (!originalOnDequeue)", searchPos);
					if (gatePos == std::string::npos || gatePos > ovfTokenPos)
						return false;
					const size_t openBrace = code.find('{', gatePos);
					if (openBrace == std::string::npos || openBrace > ovfTokenPos)
						return false;
					const size_t closeBrace = FindEnclosingBlockEnd(code, openBrace + 1u);
					if (closeBrace == std::string::npos)
						return false;
					if (ovfTokenPos > openBrace && ovfTokenPos < closeBrace)
					{
						gateOpen = openBrace;
						gateClose = closeBrace;
						break;
					}
					searchPos = gatePos + 1u;
				}
				const std::string gateBody = code.substr(gateOpen + 1u, gateClose - (gateOpen + 1u));

				const size_t ovfIf = gateBody.find("if (pendingDropOverflowCount > 0u)");
				const size_t flagDecl = gateBody.find("bool emittedOverflowGap = false;");
				if (ovfIf == std::string::npos || flagDecl == std::string::npos)
					return false;
				// Production dispatches OverflowGap through BuildDequeueDropActions inside if (!originalOnDequeue):
				// verify either direct Gap inside if (pendingDropOverflowCount > 0u) OR OverflowGap branch in dropActions.
				size_t ovfEmitEnd = std::string::npos;
				const size_t ovfOpen = gateBody.find('{', ovfIf);
				if (ovfOpen == std::string::npos)
					return false;
				const size_t ovfClose = FindEnclosingBlockEnd(gateBody, ovfOpen + 1u);
				if (ovfClose == std::string::npos)
					return false;
				const std::string ovfBody = gateBody.substr(ovfOpen + 1u, ovfClose - (ovfOpen + 1u));
				const bool directGapInOvf =
					flagDecl < ovfIf &&
					ovfBody.find("RendererExtension::NotifyQueue") != std::string::npos &&
					ovfBody.find("RendererExtension::QueueEvent::Gap") != std::string::npos &&
					ovfBody.find("emittedOverflowGap = true;") != std::string::npos;
				if (directGapInOvf)
				{
					ovfEmitEnd = ovfClose;
				}
				else
				{
					const size_t actionsCall = gateBody.find("BuildDequeueDropActions");
					const size_t ovfKindIf = gateBody.find("Kind::OverflowGap");
					if (actionsCall == std::string::npos || ovfKindIf == std::string::npos || actionsCall > ovfKindIf || flagDecl > ovfKindIf)
						return false;
					const size_t argsOpen = gateBody.find('(', actionsCall);
					if (argsOpen == std::string::npos)
						return false;
					int parenDepth = 0;
					size_t argsClose = std::string::npos;
					size_t firstComma = std::string::npos;
					size_t secondComma = std::string::npos;
					for (size_t i = argsOpen + 1u; i < gateBody.size(); ++i)
					{
						const char ch = gateBody[i];
						if (ch == '(')
							++parenDepth;
						else if (ch == ')')
						{
							if (parenDepth == 0) { argsClose = i; break; }
							--parenDepth;
						}
						else if (ch == ',' && parenDepth == 0)
						{
							if (firstComma == std::string::npos)
								firstComma = i;
							else if (secondComma == std::string::npos)
							{
								secondComma = i;
								break;
							}
						}
					}
					if (firstComma == std::string::npos || (secondComma == std::string::npos && argsClose == std::string::npos))
						return false;
					const size_t argEnd = secondComma != std::string::npos ? secondComma : argsClose;
					std::string secondArg = gateBody.substr(firstComma + 1u, argEnd - (firstComma + 1u));
					const auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
					secondArg.erase(secondArg.begin(), std::find_if(secondArg.begin(), secondArg.end(), notSpace));
					secondArg.erase(std::find_if(secondArg.rbegin(), secondArg.rend(), notSpace).base(), secondArg.end());
					if (secondArg != "pendingDropOverflowCount")
						return false;
					const size_t kindOpen = gateBody.find('{', ovfKindIf);
					if (kindOpen == std::string::npos)
						return false;
					const size_t kindClose = FindEnclosingBlockEnd(gateBody, kindOpen + 1u);
					if (kindClose == std::string::npos)
						return false;
					const std::string kindBody = gateBody.substr(kindOpen + 1u, kindClose - (kindOpen + 1u));
					if (kindBody.find("RendererExtension::NotifyQueue") == std::string::npos ||
						kindBody.find("RendererExtension::QueueEvent::Gap") == std::string::npos ||
						kindBody.find("act.dropListOverflow") == std::string::npos ||
						kindBody.find("emittedOverflowGap = true;") == std::string::npos)
					{
						return false;
					}
					ovfEmitEnd = kindClose;
				}

				// dequeuedMeta.gapBefore must be guarded by && !emittedOverflowGap (no unguarded duplicate Gap).
				if (gateBody.find("if (dequeuedMeta.gapBefore)") != std::string::npos)
					return false;
				const size_t gapGuardIf = gateBody.find("if (dequeuedMeta.gapBefore && !emittedOverflowGap)");
				if (gapGuardIf == std::string::npos || gapGuardIf < ovfEmitEnd)
					return false;
				const size_t gapOpen = gateBody.find('{', gapGuardIf);
				if (gapOpen == std::string::npos)
					return false;
				const size_t gapClose = FindEnclosingBlockEnd(gateBody, gapOpen + 1u);
				if (gapClose == std::string::npos)
					return false;
				const std::string gapBody = gateBody.substr(gapOpen + 1u, gapClose - (gapOpen + 1u));
				if (gapBody.find("RendererExtension::NotifyQueue") == std::string::npos ||
					gapBody.find("RendererExtension::QueueEvent::Gap") == std::string::npos)
				{
					return false;
				}

				// Both Gap emissions must execute strictly before FramePhase::Begin.
				const size_t beginPos = gateBody.find("RendererExtension::FramePhase::Begin");
				return beginPos != std::string::npos && ovfEmitEnd < beginPos && gapClose < beginPos;
			};

			// 1. Verify production LvrHostQueueDispatch.cpp satisfies the full contract.
			const std::string dispatchSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostQueueDispatch.cpp");
			Assert::IsTrue(callInsideOriginalGate(dispatchSrc, "if (pendingDropOverflowCount > 0u)"),
				L"LvrHostQueueDispatch.cpp must check pendingDropOverflowCount strictly inside if (!originalOnDequeue)");
			Assert::IsTrue(verifyOverflowGapContract(dispatchSrc),
				L"LvrHostQueueDispatch.cpp must emit QueueEvent::Gap on drop overflow before Begin and suppress duplicate Gap via emittedOverflowGap");

			// 2. Mandatory in-test negative controls fed into the exact same verifiers:
			// (a) Pre-fix code: logs on pendingDropOverflowCount > 0u without emitting QueueEvent::Gap.
			const std::string badNoGapOnOverflow =
				"if (!originalOnDequeue) {\n"
				"  bool emittedOverflowGap = false;\n"
				"  if (pendingDropOverflowCount > 0u) { DebugLog::Log(\"ovf\"); }\n"
				"  if (dequeuedMeta.gapBefore && !emittedOverflowGap) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"  }\n"
				"  RendererExtension::NotifyFrame(RendererExtension::FramePhase::Begin, s);\n"
				"}\n";
			Assert::IsFalse(verifyOverflowGapContract(badNoGapOnOverflow),
				L"Negative control: overflow branch without QueueEvent::Gap emission must be rejected");

			// (b) Original-pathway leak: overflow Gap placed outside if (!originalOnDequeue).
			const std::string badOutsideOriginalGate =
				"if (!originalOnDequeue) { int ok = 1; (void)ok; }\n"
				"bool emittedOverflowGap = false;\n"
				"if (pendingDropOverflowCount > 0u) {\n"
				"  RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"  emittedOverflowGap = true;\n"
				"}\n"
				"if (dequeuedMeta.gapBefore && !emittedOverflowGap) {\n"
				"  RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"}\n"
				"RendererExtension::NotifyFrame(RendererExtension::FramePhase::Begin, s);\n";
			Assert::IsFalse(callInsideOriginalGate(badOutsideOriginalGate, "if (pendingDropOverflowCount > 0u)"),
				L"Negative control: overflow check outside if (!originalOnDequeue) must be rejected by callInsideOriginalGate");
			Assert::IsFalse(verifyOverflowGapContract(badOutsideOriginalGate),
				L"Negative control: overflow Gap outside if (!originalOnDequeue) must be rejected");

			// (c) Duplicate Gap bug: unguarded if (dequeuedMeta.gapBefore) without && !emittedOverflowGap.
			const std::string badDuplicateGap =
				"if (!originalOnDequeue) {\n"
				"  bool emittedOverflowGap = false;\n"
				"  if (pendingDropOverflowCount > 0u) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"    emittedOverflowGap = true;\n"
				"  }\n"
				"  if (dequeuedMeta.gapBefore) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"  }\n"
				"  RendererExtension::NotifyFrame(RendererExtension::FramePhase::Begin, s);\n"
				"}\n";
			Assert::IsFalse(verifyOverflowGapContract(badDuplicateGap),
				L"Negative control: unguarded dequeuedMeta.gapBefore duplicate Gap emission must be rejected");

			// (d) Missing emittedOverflowGap = true assignment inside the overflow branch.
			const std::string badMissingFlagSet =
				"if (!originalOnDequeue) {\n"
				"  bool emittedOverflowGap = false;\n"
				"  if (pendingDropOverflowCount > 0u) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"  }\n"
				"  if (dequeuedMeta.gapBefore && !emittedOverflowGap) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"  }\n"
				"  RendererExtension::NotifyFrame(RendererExtension::FramePhase::Begin, s);\n"
				"}\n";
			Assert::IsFalse(verifyOverflowGapContract(badMissingFlagSet),
				L"Negative control: omitting emittedOverflowGap = true in overflow branch must be rejected");

			// (e) Wrong ordering: overflow Gap emitted AFTER FramePhase::Begin.
			const std::string badGapAfterBegin =
				"if (!originalOnDequeue) {\n"
				"  bool emittedOverflowGap = false;\n"
				"  RendererExtension::NotifyFrame(RendererExtension::FramePhase::Begin, s);\n"
				"  if (pendingDropOverflowCount > 0u) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"    emittedOverflowGap = true;\n"
				"  }\n"
				"  if (dequeuedMeta.gapBefore && !emittedOverflowGap) {\n"
				"    RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, s);\n"
				"  }\n"
				"}\n";
			Assert::IsFalse(verifyOverflowGapContract(badGapAfterBegin),
				L"Negative control: QueueEvent::Gap emitted after FramePhase::Begin must be rejected");
		}
	};
}
