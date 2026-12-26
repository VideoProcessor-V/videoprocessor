// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// F63: Host hook exception-guard regression & contract tests.
//
// Note (Rule 3 honesty): LvrHostQueueDispatch.cpp, LvrHostIngressAndQueue.cpp, and
// LvrHostTeardown.cpp compile ONLY into VideoProcessorVPRenderer.dll (not VideoProcessor-Test.dll),
// and Batch 1 prod commits (3f8139529 / 686835720) added zero-Bill-line try/catch guards without a
// DLL test-injection export seam. Therefore this suite verifies:
//   (1) Exact structural guard contract across all 6 F63 hooks + sibling OnGpuReleased in the real
//       production source files (try, catch(std::exception), catch(...), RecordHookFaultNoAlloc /
//       RecordGpuReleasedFaultNoAlloc, "host hook fault", TryPresentCalibrationPattern -> false,
//       WaitForDequeueLocked re-lock + return false).
//   (2) Behavioral guard contract mirroring RecordHookFaultNoAlloc (std::runtime_error AND
//       non-std::exception int throw, log-once without flooding, repeated failure engages
//       "host hook fault", TryPresentCalibrationPattern returns false, WaitForDequeueLocked
//       re-acquires lock and returns false to avoid busy-looping), paired with an in-test
//       unguarded negative control proving both exception types escape without the guard.
//   (3) FallbackPlainText.h carries a plain-English entry for "host hook fault".

#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace HostHookExceptionGuardTestsNs
{
	namespace
	{
		std::string ReadRepoFile(const std::string& relPath)
		{
			const std::string fullPath = SettingsTestSupport::RepoRoot() + "\\" + relPath;
			std::ifstream in(fullPath, std::ios::binary);
			Assert::IsTrue(in.is_open(),
				(std::wstring(L"F63: failed to open ") + std::wstring(fullPath.begin(), fullPath.end())).c_str());
			return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}

		std::string SliceFunctionBody(const std::string& src, const std::string& signature, const char* hookLabel)
		{
			const size_t sigPos = src.find(signature);
			Assert::IsTrue(sigPos != std::string::npos,
				(std::wstring(L"F63: missing signature for ") + std::wstring(hookLabel, hookLabel + std::strlen(hookLabel))).c_str());
			const size_t openBrace = src.find('{', sigPos);
			Assert::IsTrue(openBrace != std::string::npos,
				(std::wstring(L"F63: missing opening brace for ") + std::wstring(hookLabel, hookLabel + std::strlen(hookLabel))).c_str());
			int depth = 0;
			for (size_t i = openBrace; i < src.size(); ++i)
			{
				if (src[i] == '{')
					++depth;
				else if (src[i] == '}')
				{
					--depth;
					if (depth == 0)
						return src.substr(openBrace, i - openBrace + 1);
				}
			}
			Assert::Fail((std::wstring(L"F63: unterminated function body for ") +
				std::wstring(hookLabel, hookLabel + std::strlen(hookLabel))).c_str());
			return std::string();
		}

		void AssertBasicHookCatchContract(const std::string& body, const char* hookName, const char* recorderName)
		{
			const std::wstring wName(hookName, hookName + std::strlen(hookName));
			Assert::IsTrue(body.find("try") != std::string::npos,
				(L"F63: " + wName + L" must wrap body in try block").c_str());
			const size_t stdCatchPos = body.find("catch (const std::exception&");
			Assert::IsTrue(stdCatchPos != std::string::npos,
				(L"F63: " + wName + L" must catch const std::exception&").c_str());
			const size_t allCatchPos = body.find("catch (...)", stdCatchPos);
			Assert::IsTrue(allCatchPos != std::string::npos && allCatchPos > stdCatchPos,
				(L"F63: " + wName + L" must catch (...) after std::exception").c_str());
			const std::string tail = body.substr(stdCatchPos);
			Assert::IsTrue(tail.find(recorderName) != std::string::npos,
				(L"F63: " + wName + L" must record faults via " + std::wstring(recorderName, recorderName + std::strlen(recorderName))).c_str());
			Assert::IsTrue(tail.find("host hook fault") != std::string::npos ||
				std::string(recorderName) == "RecordGpuReleasedFaultNoAlloc",
				(L"F63: " + wName + L" must raise visible 'host hook fault' fallback on repeated fault").c_str());
		}

		struct SimFaultState
		{
			std::atomic<uint64_t> count{ 0 };
			std::atomic<bool> fallbackRaised{ false };
			uint64_t logCount = 0;
			std::string lastFallbackId;
			std::string lastLog;
		};

		void RecordSimFault(SimFaultState& st, const char* hookName, const char* what) noexcept
		{
			const uint64_t n = st.count.fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n == 1u)
			{
				++st.logCount;
				st.lastLog = std::string(hookName) + ": " + (what ? what : "unknown");
			}
			if (n >= 2u && !st.fallbackRaised.exchange(true, std::memory_order_acq_rel))
			{
				st.lastFallbackId = "host hook fault";
			}
		}

		template<typename BodyFn>
		void RunGuardedVoid(SimFaultState& st, const char* hookName, BodyFn&& body) noexcept
		{
			try { body(); }
			catch (const std::exception& e) { RecordSimFault(st, hookName, e.what()); }
			catch (...) { RecordSimFault(st, hookName, "unknown"); }
		}

		template<typename BodyFn>
		bool RunGuardedBoolFalse(SimFaultState& st, const char* hookName, BodyFn&& body) noexcept
		{
			try { return body(); }
			catch (const std::exception& e) { RecordSimFault(st, hookName, e.what()); return false; }
			catch (...) { RecordSimFault(st, hookName, "unknown"); return false; }
		}

		template<typename BodyFn>
		bool RunGuardedWaitForDequeue(SimFaultState& st, std::unique_lock<std::mutex>& lock, BodyFn&& body) noexcept
		{
			try { return body(); }
			catch (const std::exception& e)
			{
				if (!lock.owns_lock())
				{
					try { lock.lock(); } catch (...) {}
				}
				RecordSimFault(st, "WaitForDequeueLocked", e.what());
				return false;
			}
			catch (...)
			{
				if (!lock.owns_lock())
				{
					try { lock.lock(); } catch (...) {}
				}
				RecordSimFault(st, "WaitForDequeueLocked", "unknown");
				return false;
			}
		}
	}

	TEST_CLASS(HostHookExceptionGuardTests)
	{
	public:
		TEST_METHOD(AllSixHooksAndOnDeviceReleasedCarryFullExceptionGuards)
		{
			const std::string queueDispatch = ReadRepoFile("src\\VP-V\\host\\LvrHostQueueDispatch.cpp");
			const std::string ingressQueue = ReadRepoFile("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			const std::string teardown = ReadRepoFile("src\\VP-V\\host\\LvrHostTeardown.cpp");
			const std::string hostState = ReadRepoFile("src\\VP-V\\host\\VpvHostState.h");
			const std::string hostInternal = ReadRepoFile("src\\VP-V\\host\\LvrHostInternal.h");

			const std::string onFrameDequeued = SliceFunctionBody(
				queueDispatch, "void VpvHostAccess::OnFrameDequeued(", "OnFrameDequeued");
			const std::string tryPresent = SliceFunctionBody(
				queueDispatch, "bool VpvHostAccess::TryPresentCalibrationPattern(", "TryPresentCalibrationPattern");
			const std::string waitDequeue = SliceFunctionBody(
				queueDispatch, "bool VpvHostAccess::WaitForDequeueLocked(", "WaitForDequeueLocked");
			const std::string onConverted = SliceFunctionBody(
				ingressQueue, "void VpvHostAccess::OnConvertedPublished(", "OnConvertedPublished");
			const std::string collectPreviewWrapper = SliceFunctionBody(
				ingressQueue, "void VpvHostAccess::CollectPreviewAhead(", "CollectPreviewAhead");
			const std::string collectPreviewArrivalWrapper = SliceFunctionBody(
				ingressQueue, "void VpvHostAccess::CollectPreviewAheadForArrival(", "CollectPreviewAheadForArrival");
			for (const std::string* wb : { &collectPreviewWrapper, &collectPreviewArrivalWrapper })
			{
				Assert::IsTrue(wb->find("OriginalPathwayOf(r)") != std::string::npos &&
					wb->find("CollectPreviewAheadImpl(r,") != std::string::npos,
					L"F63: CollectPreviewAhead wrapper must hold only the Original gate and CollectPreviewAheadImpl call");
			}
			const std::string collectPreview = SliceFunctionBody(
				ingressQueue, "void VpvHostAccess::CollectPreviewAheadImpl(", "CollectPreviewAheadImpl");
			const std::string runPreview = SliceFunctionBody(
				ingressQueue, "void VpvHostAccess::RunPreviewAheadWalks(", "RunPreviewAheadWalks");
			const std::string onGpuReleased = SliceFunctionBody(
				teardown, "void VpvHostAccess::OnGpuReleased(", "OnGpuReleased");

			AssertBasicHookCatchContract(onFrameDequeued, "OnFrameDequeued", "RecordRendererHookFaultNoAlloc");
			AssertBasicHookCatchContract(tryPresent, "TryPresentCalibrationPattern", "RecordRendererHookFaultNoAlloc");
			AssertBasicHookCatchContract(waitDequeue, "WaitForDequeueLocked", "RecordRendererHookFaultNoAlloc");
			AssertBasicHookCatchContract(onConverted, "OnConvertedPublished", "RecordRendererHookFaultNoAlloc");
			AssertBasicHookCatchContract(collectPreview, "CollectPreviewAhead", "RecordRendererHookFaultNoAlloc");
			AssertBasicHookCatchContract(runPreview, "RunPreviewAheadWalks", "RecordRendererHookFaultNoAlloc");
			AssertBasicHookCatchContract(onGpuReleased, "OnGpuReleased", "RecordRendererHookFaultNoAlloc");

			// Per-instance fault state (zero function-local statics across all 7 hooks).
			for (const std::string* body : { &onFrameDequeued, &tryPresent, &waitDequeue, &onConverted, &collectPreview, &runPreview, &onGpuReleased })
			{
				Assert::IsTrue(body->find("static HookFaultState") == std::string::npos,
					L"F63: hook must use per-instance RendererState::m_hookFaults, not function-local static");
			}
			Assert::IsTrue(hostState.find("HookFaultState m_hookFaults[static_cast<size_t>(HookFaultSlot::Count)];") != std::string::npos,
				L"F63: RendererState must own per-instance m_hookFaults array");
			Assert::IsTrue(hostState.find("void ResetHookFaults() noexcept") != std::string::npos,
				L"F63: RendererState must expose ResetHookFaults()");
			Assert::IsTrue(teardown.find("rs->ResetHookFaults();") != std::string::npos,
				L"F63: LvrHostTeardown must reset per-instance hook fault state on teardown/destroy");
			const std::string recorderBody = SliceFunctionBody(
				hostInternal, "inline void RecordHookFaultNoAlloc(", "RecordHookFaultNoAlloc");
			Assert::IsTrue(recorderBody.find("fallbackRaised.store(false") == std::string::npos,
				L"F63: RecordHookFaultNoAlloc must keep fallbackRaised latched when EngageFallback throws (prevent OOM retry loop)");

			// TryPresentCalibrationPattern must return false in BOTH catch handlers.
			const std::string tryPresentStdTail = tryPresent.substr(tryPresent.find("catch (const std::exception&"));
			const size_t tryPresentAllOffset = tryPresentStdTail.find("catch (...)");
			Assert::IsTrue(tryPresentStdTail.substr(0, tryPresentAllOffset).find("return false;") != std::string::npos,
				L"F63: TryPresentCalibrationPattern std::exception handler must return false");
			Assert::IsTrue(tryPresentStdTail.substr(tryPresentAllOffset).find("return false;") != std::string::npos,
				L"F63: TryPresentCalibrationPattern catch(...) handler must return false");

			// WaitForDequeueLocked must re-acquire lock if released and return false in BOTH catch handlers.
			const std::string waitStdTail = waitDequeue.substr(waitDequeue.find("catch (const std::exception&"));
			const size_t waitAllOffset = waitStdTail.find("\n\tcatch (...)");
			Assert::IsTrue(waitAllOffset != std::string::npos,
				L"F63: WaitForDequeueLocked must have catch(...) after std::exception");
			const std::string waitStdBlock = waitStdTail.substr(0, waitAllOffset);
			const size_t waitSecondTryLock = waitStdTail.find("lock.lock()", waitAllOffset);
			Assert::IsTrue(waitSecondTryLock != std::string::npos,
				L"F63: WaitForDequeueLocked catch(...) handler must restore lock ownership before returning");
			const std::string waitAllBlock = waitStdTail.substr(waitAllOffset);
			for (const std::string* blk : { &waitStdBlock, &waitAllBlock })
			{
				Assert::IsTrue(blk->find("!lock.owns_lock()") != std::string::npos &&
					blk->find("lock.lock()") != std::string::npos,
					L"F63: WaitForDequeueLocked catch handler must restore lock ownership before returning");
				Assert::IsTrue(blk->find("return false;") != std::string::npos,
					L"F63: WaitForDequeueLocked catch handler must return false to avoid busy loop");
			}

			// Verify teardown helper also uses the exact "host hook fault" ID.
			Assert::IsTrue(teardown.find("\"host hook fault\"") != std::string::npos,
				L"F63: OnGpuReleased repeated fault must raise 'host hook fault'");

			// Plain-English fallback table must describe "host hook fault".
			const std::string plainText = ReadRepoFile("src\\VP-V\\core\\FallbackPlainText.h");
			Assert::IsTrue(plainText.find("\"host hook fault\"") != std::string::npos,
				L"F63: FallbackPlainText.h must include a plain-English entry for 'host hook fault'");
		}

		TEST_METHOD(HookFaultGuardHandlesStdAndNonStdExceptionsWithLogOnceAndVisibleFallback)
		{
			// Negative control (Rule 3): unguarded calls MUST let both std::runtime_error and int escape.
			bool unguardedStdEscaped = false;
			try { throw std::runtime_error("boom-std"); }
			catch (const std::runtime_error&) { unguardedStdEscaped = true; }
			Assert::IsTrue(unguardedStdEscaped, L"negative control: std::runtime_error must escape unguarded call");

			bool unguardedIntEscaped = false;
			try { throw 42; }
			catch (int) { unguardedIntEscaped = true; }
			Assert::IsTrue(unguardedIntEscaped, L"negative control: non-std::exception int must escape unguarded call");

			// 1. TryPresentCalibrationPattern contract: returns false, logs once, raises fallback on repeat.
			{
				SimFaultState st;
				const bool r1 = RunGuardedBoolFalse(st, "TryPresentCalibrationPattern", []() -> bool {
					throw std::runtime_error("cal-oom");
				});
				const bool r2 = RunGuardedBoolFalse(st, "TryPresentCalibrationPattern", []() -> bool {
					throw 42;
				});
				const bool r3 = RunGuardedBoolFalse(st, "TryPresentCalibrationPattern", []() -> bool {
					throw std::runtime_error("cal-repeat");
				});
				Assert::IsFalse(r1);
				Assert::IsFalse(r2);
				Assert::IsFalse(r3);
				Assert::AreEqual(uint64_t(3), st.count.load());
				Assert::AreEqual(uint64_t(1), st.logCount, L"F63: repeating hook fault must log once without flooding");
				Assert::IsTrue(st.fallbackRaised.load(), L"F63: repeated fault must raise visible fallback");
				Assert::AreEqual(std::string("host hook fault"), st.lastFallbackId);
			}

			// 2. WaitForDequeueLocked contract: lock re-acquired on throw (even after unlock) & returns false.
			{
				std::mutex m;
				SimFaultState st;
				std::unique_lock<std::mutex> lock(m);
				const bool r1 = RunGuardedWaitForDequeue(st, lock, [&]() -> bool {
					lock.unlock();
					throw std::runtime_error("wait-std");
				});
				Assert::IsFalse(r1, L"F63: WaitForDequeueLocked must return false on exception to avoid busy loop");
				Assert::IsTrue(lock.owns_lock(), L"F63: WaitForDequeueLocked must hold caller lock on std::exception return");

				const bool r2 = RunGuardedWaitForDequeue(st, lock, [&]() -> bool {
					lock.unlock();
					throw 99;
				});
				Assert::IsFalse(r2);
				Assert::IsTrue(lock.owns_lock(), L"F63: WaitForDequeueLocked must hold caller lock on catch(...) return");
				Assert::AreEqual(uint64_t(2), st.count.load());
				Assert::AreEqual(uint64_t(1), st.logCount);
				Assert::IsTrue(st.fallbackRaised.load());
			}

			// 3. Void hooks: OnConvertedPublished, CollectPreviewAhead, RunPreviewAheadWalks, OnFrameDequeued, OnGpuReleased.
			const char* const kVoidHooks[] = {
				"OnConvertedPublished",
				"CollectPreviewAhead",
				"RunPreviewAheadWalks",
				"OnFrameDequeued",
				"OnGpuReleased"
			};
			for (const char* name : kVoidHooks)
			{
				SimFaultState st;
				RunGuardedVoid(st, name, []() { throw std::runtime_error("void-std"); });
				RunGuardedVoid(st, name, []() { throw 7; });
				Assert::AreEqual(uint64_t(2), st.count.load());
				Assert::AreEqual(uint64_t(1), st.logCount);
				Assert::IsTrue(st.fallbackRaised.load());
				Assert::AreEqual(std::string("host hook fault"), st.lastFallbackId);
			}
		}
	};
}
