#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/control/diagnostics/CrashState.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <DebugLog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// Crash state (owner 2026-10-15): the rolling state file, kept as "crash
// state (N).txt" (newest 10) when a run does not exit cleanly.
namespace
{
	VpvTestSupport::ScopedTempDir TempFolder(const char* name)
	{
		const std::string prefix = std::string("vp-crash-state-") + name;
		return VpvTestSupport::ScopedTempDir(prefix.c_str());
	}

	bool Exists(const std::string& path)
	{
		return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
	}

	std::string Read(const std::string& path)
	{
		std::ifstream in(path, std::ios::binary);
		std::stringstream text;
		text << in.rdbuf();
		return text.str();
	}

	// Restores DebugLog's observer hook on scope exit so RingMutex()/Ring() are
	// never invoked from static destructors during DLL_PROCESS_DETACH.
	struct ScopedHandle
	{
		HANDLE h = INVALID_HANDLE_VALUE;
		explicit ScopedHandle(HANDLE handle) : h(handle) {}
		~ScopedHandle() { Close(); }
		void Close()
		{
			if (h != INVALID_HANDLE_VALUE && h != nullptr)
			{
				CloseHandle(h);
				h = INVALID_HANDLE_VALUE;
			}
		}
		ScopedHandle(const ScopedHandle&) = delete;
		ScopedHandle& operator=(const ScopedHandle&) = delete;
	};

	struct LogRingScope
	{
		LogRingScope() { CrashState::InstallLogRing(); }
		~LogRingScope() { Vpv::CrashLogObserver::Set(nullptr); }
		LogRingScope(const LogRingScope&) = delete;
		LogRingScope& operator=(const LogRingScope&) = delete;
	};

	std::atomic<unsigned long long> g_testTickMs{ 0 };

	unsigned long long TestTickSource() noexcept
	{
		return g_testTickMs.load(std::memory_order_acquire);
	}

	struct ScopedTickSource
	{
		explicit ScopedTickSource(unsigned long long initialTickMs)
		{
			g_testTickMs.store(initialTickMs, std::memory_order_release);
			CrashState::SetTickSourceForTesting(&TestTickSource);
		}
		~ScopedTickSource()
		{
			CrashState::SetTickSourceForTesting(nullptr);
		}
		ScopedTickSource(const ScopedTickSource&) = delete;
		ScopedTickSource& operator=(const ScopedTickSource&) = delete;
	};
}

namespace VideoProcessorTest
{
	TEST_CLASS(CrashStateTests)
	{
	public:
		TEST_METHOD(LeftoverIsKeptNumberedAndTheOldestPruned)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("keep");
			const std::string& folder = tempDir.path;
			Assert::IsTrue(CrashState::PreserveLeftover(folder).empty(), L"nothing left over: nothing kept");
			std::ofstream(folder + "\\crash-state.txt") << "first";
			std::ofstream(folder + "\\crash-state.dmp") << "dump";
			const auto kept = CrashState::PreserveLeftover(folder);
			Assert::AreEqual(size_t(2), kept.size());
			Assert::AreEqual(std::string("first"), Read(folder + "\\crash state (1).txt"));
			Assert::IsTrue(Exists(folder + "\\crash state (1).dmp"), L"the dump keeps the same number");
			Assert::IsFalse(Exists(folder + "\\crash-state.txt"));
			std::ofstream(folder + "\\crash-state.txt") << "second";
			CrashState::PreserveLeftover(folder);
			Assert::AreEqual(std::string("second"), Read(folder + "\\crash state (2).txt"));
			// Twelve kept: the next start keeps the newest ten.
			for (int n = 3; n <= 12; ++n)
				std::ofstream(folder + "\\crash state (" + std::to_string(n) + ").txt") << n;
			std::ofstream(folder + "\\crash-state.txt") << "thirteenth";
			CrashState::PreserveLeftover(folder, 10);
			const auto numbers = CrashState::KeptNumbers(folder);
			Assert::AreEqual(size_t(10), numbers.size());
			Assert::AreEqual(4, numbers.front(), L"the oldest are removed");
			Assert::AreEqual(13, numbers.back());
			Assert::AreEqual(std::string("thirteenth"), Read(folder + "\\crash state (13).txt"));
			Assert::IsFalse(Exists(folder + "\\crash state (1).dmp"), L"a pruned file's dump goes with it");
		}

		TEST_METHOD(CleanExitDeletesTheStateAnUncleanOneLeavesIt)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("rolling");
			const std::string& folder = tempDir.path;
			LogRingScope logRing;
			DebugLog::Log("crash state test marker %d", 42);
			{
				std::mutex tickMutex;
				std::condition_variable tickCv;
				int ticks = 0;
				CrashState::Recorder recorder;
				recorder.SetValue("build", "test build");
				Assert::IsTrue(recorder.Start(folder, [&tickMutex, &tickCv, &ticks]
				{
					{
						std::lock_guard<std::mutex> lock(tickMutex);
						++ticks;
					}
					tickCv.notify_all();
					return CrashState::RecentLines(5000, 300);
				}, 100));
				bool gotTwoTicks = false;
				{
					std::unique_lock<std::mutex> lock(tickMutex);
					gotTwoTicks = tickCv.wait_for(lock, std::chrono::milliseconds(3000), [&ticks] { return ticks >= 2; });
				}
				Assert::IsTrue(gotTwoTicks, L"at least two periodic writes completed");
				const std::string text = Read(recorder.LivePath());
				Assert::IsTrue(text.find("build: test build") != std::string::npos, L"the state values are written");
				Assert::IsTrue(text.find("crash state test marker 42") != std::string::npos,
					L"the recent log lines are written (kept even with file logging off)");
				Assert::IsTrue(text.find("uptime:") != std::string::npos);
				recorder.Stop(true);
				Assert::IsFalse(Exists(recorder.LivePath()), L"a clean exit deletes it");
				Assert::IsFalse(Exists(recorder.LivePath() + ".tmp"), L"no temporary file is left");
			}
			{
				CrashState::Recorder recorder;
				recorder.Start(folder, {}, 100);
				recorder.Stop(false);
				Assert::IsTrue(Exists(recorder.LivePath()), L"an unclean exit leaves it");
				// audit 2026-10-16: the final snapshot is written atomically too.
				Assert::IsFalse(Exists(recorder.LivePath() + ".tmp"), L"no temporary file is left");
			}
			const auto kept = CrashState::PreserveLeftover(folder);
			Assert::AreEqual(size_t(1), kept.size());
			Assert::AreEqual(std::string("crash state (1).txt"), kept.front());
		}

		// Module findings 2026-10-24 item 5: an instance whose lock cannot be taken must not
		// have its live state filed as a crash by another instance's start.
		TEST_METHOD(UnlockedInstanceIsNeverKeptAsAFalseCrash)
		{
			LogRingScope logRing;
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("unlocked");
			const std::string& folder = tempDir.path;
			const unsigned long id = 4242;
			// Something else holds the lock name exclusively: the recorder cannot take it.
			const std::string lockPath = folder + "\\" + CrashState::InstanceFileName(id, ".lock");
			ScopedHandle blocker(CreateFileA(lockPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
				FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
			Assert::IsTrue(blocker.h != INVALID_HANDLE_VALUE);
			CrashState::Recorder recorder;
			Assert::IsTrue(recorder.Start(folder, {}, 100, id));
			Assert::IsFalse(recorder.InstanceLocked(), L"the lock failure is reported");
			Assert::IsTrue(recorder.LivePath().find(".unlocked.txt") != std::string::npos);
			Assert::IsTrue(Exists(recorder.LivePath()), L"the state is still written");
			blocker.Close();   // the lock name is now free: the running instance looks gone
			Assert::IsTrue(CrashState::PreserveLeftover(folder).empty(),
				L"another start does not take the running, unlocked instance's state for a crash");
			Assert::IsTrue(CrashState::KeptNumbers(folder).empty());
			recorder.Stop(true);
			Assert::IsFalse(Exists(recorder.LivePath()), L"a clean exit deletes the unlocked state too");
		}

		// audit 2026-10-16: the crash handler's write never waits on a held
		// lock - it gives up after a bounded wait - and otherwise writes the
		// crash with the recent lines of the last periodic write.
		TEST_METHOD(HandlerWriteDoesNotBlockOnAHeldWriterLock)
		{
			LogRingScope logRing;
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("handler");
			const std::string& folder = tempDir.path;
			std::mutex syncMutex;
			std::condition_variable syncCv;
			bool block = false;
			bool entered = false;
			CrashState::Recorder recorder;
			struct UnblockGuard
			{
				std::mutex& m;
				std::condition_variable& cv;
				bool& b;
				~UnblockGuard()
				{
					{
						std::lock_guard<std::mutex> lock(m);
						b = false;
					}
					cv.notify_all();
				}
			} unblock{ syncMutex, syncCv, block };
			Assert::IsTrue(recorder.Start(folder, [&]
			{
				std::unique_lock<std::mutex> lock(syncMutex);
				if (block)
				{
					entered = true;
					syncCv.notify_all();
					syncCv.wait_for(lock, std::chrono::seconds(5), [&] { return !block; });
				}
				return std::vector<std::string>{ "handler test recent line" };
			}, 100));
			{
				std::lock_guard<std::mutex> lock(syncMutex);
				block = true;
			}
			syncCv.notify_all();
			bool didEnter = false;
			{
				std::unique_lock<std::mutex> lock(syncMutex);
				didEnter = syncCv.wait_for(lock, std::chrono::seconds(5), [&] { return entered; });
			}
			Assert::IsTrue(didEnter, L"the periodic write is inside the log source, holding the writer lock");
			const ULONGLONG start = GetTickCount64();
			const bool blockedWrite = recorder.WriteFromHandler("held lock");
			const ULONGLONG elapsed = GetTickCount64() - start;
			{
				std::lock_guard<std::mutex> lock(syncMutex);
				block = false;
			}
			syncCv.notify_all();
			Assert::IsFalse(blockedWrite, L"a held writer lock skips the handler's write");
			Assert::IsTrue(elapsed < 3000, L"the handler gives up after a bounded wait");
			// The released periodic write finishes on its own thread: poll until the lock is free
			// (bounded) instead of assuming a fixed delay is enough on a loaded machine.
			bool written = false;
			const ULONGLONG freeStart = GetTickCount64();
			while (!written && GetTickCount64() - freeStart < 10000)
			{
				written = recorder.WriteFromHandler("test crash");
				if (!written) Sleep(10);
			}
			Assert::IsTrue(written, L"a free writer lock is written");
			const std::string text = Read(recorder.LivePath());
			Assert::IsTrue(text.find("crash: test crash") != std::string::npos, L"the crash value is written");
			Assert::IsTrue(text.find("handler test recent line") != std::string::npos,
				L"the recent lines of the last periodic write are kept");
			Assert::IsFalse(Exists(recorder.LivePath() + ".tmp"), L"no temporary file is left");
			recorder.Stop(true);
		}

		// C15 (P14): the ONE recent-lines ring.
		TEST_METHOD(OneRingKeepsSixHundredLinesStampedAndTrimmed)
		{
			const unsigned long long t0 = GetTickCount64() + 1000ULL;
			ScopedTickSource clockGuard(t0);
			for (int i = 0; i < 700; ++i)
			{
				char line[64];
				snprintf(line, sizeof(line), "ringtest %d", i);
				CrashState::RememberLine(line);
			}
			const auto all = CrashState::RecentLines(~0ull, 100000);
			Assert::AreEqual(size_t(600), all.size(), L"the ring keeps the newest 600 lines");
			Assert::IsTrue(all.back().size() > 13 && all.back().compare(13, std::string::npos, "ringtest 699") == 0,
				L"newest last, text after the 13-character stamp");
			const std::string& first = all.front();
			Assert::IsTrue(first.size() > 13 && first[2] == ':' && first[5] == ':' && first[8] == '.' && first[12] == ' ',
				L"HH:MM:SS.mmm stamp prefix");
			for (const int i : { 0, 1, 3, 4, 6, 7, 9, 10, 11 })
				Assert::IsTrue(first[i] >= '0' && first[i] <= '9', L"stamp digits");
			const auto last5 = CrashState::RecentLines(~0ull, 5);
			Assert::AreEqual(size_t(5), last5.size(), L"maxLines keeps the newest");
			Assert::IsTrue(last5.back().find("ringtest 699") != std::string::npos);
			Assert::IsTrue(last5.front().find("ringtest 695") != std::string::npos);
			g_testTickMs.store(t0 + 4ULL, std::memory_order_release);
			Assert::AreEqual(size_t(600), CrashState::RecentLines(5, 1000).size(), L"t0+4 within maxAgeMs=5 keeps all 600 lines");
			g_testTickMs.store(t0 + 5ULL, std::memory_order_release);
			Assert::AreEqual(size_t(600), CrashState::RecentLines(5, 1000).size(), L"t0+5 at inclusive maxAgeMs=5 boundary keeps all 600 lines");
			g_testTickMs.store(t0 + 6ULL, std::memory_order_release);
			Assert::AreEqual(size_t(0), CrashState::RecentLines(5, 1000).size(), L"t0+6 past maxAgeMs=5 drops older lines");
			Assert::IsTrue(!CrashState::RecentLines(60000, 1000).empty());
		}

		TEST_METHOD(DebugLogFeedsTheRingThroughTheObserverEvenWithLoggingDisabled)
		{
			LogRingScope logRing;
			CrashState::InstallLogRing();   // idempotent
			DebugLog::Log("ringtest observer marker %d", 7);
			bool found = false;
			for (const std::string& line : CrashState::RecentLines(60000, 1000))
				found = found || line.find("ringtest observer marker 7") != std::string::npos;
			Assert::IsTrue(found, L"a log line reaches the ring through DebugLog's observer hook (file logging off)");
			CrashState::LogLineObserver(0, "ringtest direct 8");
			Assert::IsTrue(CrashState::RecentLines(60000, 1).back().find("ringtest direct 8") != std::string::npos);
		}

		TEST_METHOD(MinidumpIsWrittenBesideTheState)
		{
			LogRingScope logRing;
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("dump");
			const std::string& folder = tempDir.path;
			CrashState::Recorder recorder;
			recorder.Start(folder, {}, 1000);
			Assert::IsTrue(recorder.WriteMinidump(nullptr), L"MiniDumpWriteDump succeeded");
			WIN32_FILE_ATTRIBUTE_DATA data{};
			Assert::IsTrue(GetFileAttributesExA(recorder.LiveDumpPath().c_str(), GetFileExInfoStandard, &data) != 0);
			Assert::IsTrue(data.nFileSizeLow > 1000 || data.nFileSizeHigh > 0, L"the dump has content");
			recorder.Stop(true);
			Assert::IsFalse(Exists(recorder.LiveDumpPath()), L"a clean exit removes the dump too");
		}

		TEST_METHOD(DoubleInstallCrashHandlerDoesNotSelfChain)
		{
			using AbortSignalHandler = void(__cdecl*)(int);
			const LPTOP_LEVEL_EXCEPTION_FILTER origFilter = SetUnhandledExceptionFilter(nullptr);
			SetUnhandledExceptionFilter(origFilter);
			const std::terminate_handler origTerminate = std::get_terminate();
			const AbortSignalHandler origAbort = std::signal(SIGABRT, SIG_DFL);
			if (origAbort != SIG_ERR)
				std::signal(SIGABRT, origAbort);
			const unsigned int origAbortBehavior = _set_abort_behavior(0, 0);
			const _invalid_parameter_handler origInvalidParam = _get_invalid_parameter_handler();
			const _purecall_handler origPurecall = _get_purecall_handler();
			struct RestoreHandlers
			{
				LPTOP_LEVEL_EXCEPTION_FILTER filter;
				std::terminate_handler terminate;
				AbortSignalHandler abortHandler;
				unsigned int abortBehavior;
				_invalid_parameter_handler invalidParam;
				_purecall_handler purecall;
				~RestoreHandlers()
				{
					SetUnhandledExceptionFilter(filter);
					std::set_terminate(terminate);
					if (abortHandler != SIG_ERR)
						std::signal(SIGABRT, abortHandler);
					_set_abort_behavior(abortBehavior, _CALL_REPORTFAULT);
					_set_invalid_parameter_handler(invalidParam);
					_set_purecall_handler(purecall);
				}
			} restore{ origFilter, origTerminate, origAbort, origAbortBehavior, origInvalidParam, origPurecall };

			CrashState::Recorder recorder;
			recorder.InstallCrashHandler();
			const LPTOP_LEVEL_EXCEPTION_FILTER firstFilter = SetUnhandledExceptionFilter(nullptr);
			SetUnhandledExceptionFilter(firstFilter);
			const std::terminate_handler firstTerminate = std::get_terminate();

			recorder.InstallCrashHandler();
			const LPTOP_LEVEL_EXCEPTION_FILTER secondFilter = SetUnhandledExceptionFilter(nullptr);
			SetUnhandledExceptionFilter(secondFilter);
			const std::terminate_handler secondTerminate = std::get_terminate();

			Assert::IsTrue(firstFilter != nullptr && firstFilter == secondFilter);
			Assert::IsTrue(firstTerminate != nullptr && firstTerminate == secondTerminate);
		}
	};
}
