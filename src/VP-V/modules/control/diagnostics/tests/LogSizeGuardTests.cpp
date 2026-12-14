// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/control/diagnostics/LogRollover.h>
#include <VP-V/modules/control/diagnostics/LogSizeGuard.h>
#include <DebugLogRetention.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <VP-V/modules/control/diagnostics/CrashLogObserver.h>
#include <VP-V/modules/control/diagnostics/CrashState.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// P-LOST A12: the in-session vp.log size guard (VP-V pathway only). The guard is driven through
// LogSizeGuardOps fakes that stand in for Bill's DebugLog lifecycle: Bill's Initialize always
// writes to the executable's logs folder, so the fake re-implements its visible steps (Bill's real
// DebugLogRetention::Rotate, then a session header) in a temporary folder. The fake sink holds its
// lock across the observer call and the file write, so a line is either written before the
// admission closes or seen by the guard while the switch is in progress.
namespace LogSizeGuardTestsNs
{
	using Vpv::Diagnostics::LogSizeGuard;
	using Vpv::Diagnostics::LogSizeGuardOps;
	using Vpv::Diagnostics::LogSizeGuardResult;

	const char* const kSessionHeader = "=== VP LOG SESSION START ===";
	const char* const kRetentionDiagnostic = "VP log retention: test folder keeps 5 total files";
	const char* const kSwitchPrefix = "[during log switch] ";
	const char* const kRolloverPrefix = "VP-V log rollover:";
	const size_t kRetentionCount = 5;

	std::string MakeTemporaryFolder(const char* tag)
	{
		char root[MAX_PATH] = {};
		GetTempPathA(ARRAYSIZE(root), root);
		const std::string path = std::string(root) + "VideoProcessor-log-size-guard-" + tag + "-" +
			std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
		CreateDirectoryA(path.c_str(), nullptr);
		return path;
	}

	bool Exists(const std::string& path)
	{
		return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
	}

	unsigned long long FileBytes(const std::string& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA data = {};
		if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data))
			return 0;
		ULARGE_INTEGER size = {};
		size.LowPart = data.nFileSizeLow;
		size.HighPart = data.nFileSizeHigh;
		return size.QuadPart;
	}

	std::string ReadAll(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);
		return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	}

	std::vector<std::string> ReadLines(const std::string& path)
	{
		std::vector<std::string> lines;
		std::ifstream file(path);
		std::string line;
		while (std::getline(file, line))
		{
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			lines.push_back(line);
		}
		return lines;
	}

	bool StartsWith(const std::string& text, const std::string& prefix)
	{
		return text.compare(0, prefix.size(), prefix) == 0;
	}

	void RemoveFolder(const std::string& folder)
	{
		WIN32_FIND_DATAA found = {};
		HANDLE search = FindFirstFileA((folder + "\\*").c_str(), &found);
		if (search != INVALID_HANDLE_VALUE)
		{
			do
			{
				const std::string name = found.cFileName;
				if (name != "." && name != "..")
					DeleteFileA((folder + "\\" + name).c_str());
			} while (FindNextFileA(search, &found));
			FindClose(search);
		}
		RemoveDirectoryA(folder.c_str());
	}

	struct TempFolderGuard
	{
		std::string path;
		explicit TempFolderGuard(const char* tag) : path(MakeTemporaryFolder(tag)) {}
		~TempFolderGuard() { RemoveFolder(path); }
		TempFolderGuard(const TempFolderGuard&) = delete;
		TempFolderGuard& operator=(const TempFolderGuard&) = delete;
	};

	struct HandleGuard
	{
		HANDLE handle = INVALID_HANDLE_VALUE;
		explicit HandleGuard(HANDLE h) : handle(h) {}
		~HandleGuard()
		{
			if (handle != INVALID_HANDLE_VALUE && handle != nullptr)
				CloseHandle(handle);
		}
		HandleGuard(const HandleGuard&) = delete;
		HandleGuard& operator=(const HandleGuard&) = delete;
	};

	// Stand-in for Bill's DebugLog: producers, Shutdown (admission closed), Initialize (Rotate + header).
	struct FakeLog
	{
		std::string path;
		LogSizeGuard guard;
		bool initialised = true;
		bool enhanced = true;
		int shutdownPauseMs = 0;

		std::mutex sinkLock;
		bool open = false;
		std::ofstream file;

		std::mutex recordLock;
		int shutdowns = 0;
		int initializations = 0;
		size_t initCount = 0;
		std::string initDiagnostic;
		bool initEnhanced = false;
		std::vector<std::string> guardLines;

		void OpenExisting()
		{
			std::lock_guard<std::mutex> hold(sinkLock);
			file.open(path, std::ios::out | std::ios::app);
			open = file.is_open();
		}

		void Produce(const std::string& line)
		{
			std::lock_guard<std::mutex> hold(sinkLock);
			guard.ObserveLine(line.c_str());
			if (open)
				file << line << "\n";
		}

		void Flush()
		{
			std::lock_guard<std::mutex> hold(sinkLock);
			if (open)
				file.flush();
		}

		void Close()
		{
			std::lock_guard<std::mutex> hold(sinkLock);
			open = false;
			if (file.is_open())
				file.close();
		}

		void Shutdown()
		{
			Close();
			{
				std::lock_guard<std::mutex> hold(recordLock);
				++shutdowns;
			}
			if (shutdownPauseMs > 0)
				std::this_thread::sleep_for(std::chrono::milliseconds(shutdownPauseMs));
		}

		void Initialize(size_t count, const std::string& diagnostic, bool enhancedLogging)
		{
			{
				std::lock_guard<std::mutex> hold(recordLock);
				++initializations;
				initCount = count;
				initDiagnostic = diagnostic;
				initEnhanced = enhancedLogging;
			}
			const DebugLogRetention::RotationResult rotation = DebugLogRetention::Rotate(path, count);
			std::lock_guard<std::mutex> hold(sinkLock);
			file.open(path, std::ios::out | std::ios::app);
			file << kSessionHeader << "\n" << diagnostic << "\n";
			for (const std::string& line : rotation.diagnostics)
				file << line << "\n";
			open = file.is_open();
		}

		void Log(const std::string& line)
		{
			{
				std::lock_guard<std::mutex> hold(recordLock);
				guardLines.push_back(line);
			}
			Produce(line);
		}

		int Shutdowns()
		{
			std::lock_guard<std::mutex> hold(recordLock);
			return shutdowns;
		}

		int Initializations()
		{
			std::lock_guard<std::mutex> hold(recordLock);
			return initializations;
		}

		std::vector<std::string> GuardLines()
		{
			std::lock_guard<std::mutex> hold(recordLock);
			return guardLines;
		}
	};

	LogSizeGuardOps MakeOps(const std::shared_ptr<FakeLog>& log)
	{
		LogSizeGuardOps ops;
		ops.activePath = [log]() { return log->path; };
		ops.loggingInitialised = [log]() { return log->initialised; };
		ops.shutdown = [log]() { log->Shutdown(); };
		ops.initialize = [log](size_t count, const std::string& diagnostic, bool enhancedLogging)
		{
			log->Initialize(count, diagnostic, enhancedLogging);
		};
		ops.enhanced = [log]() { return log->enhanced; };
		ops.log = [log](const std::string& line) { log->Log(line); };
		return ops;
	}

	std::shared_ptr<FakeLog> MakeLog(const std::string& folder)
	{
		std::shared_ptr<FakeLog> log = std::make_shared<FakeLog>();
		log->path = folder + "\\vp.log";
		log->guard.Configure(kRetentionCount, kRetentionDiagnostic);
		log->guard.SetEnabled(true);
		log->guard.SetOriginalPathway(false);
		return log;
	}

	// Writes numbered seed lines through the fake sink until the file holds at least minimumBytes.
	void FillPast(const std::shared_ptr<FakeLog>& log, const std::string& tag, unsigned long long minimumBytes)
	{
		int index = 0;
		while (FileBytes(log->path) < minimumBytes)
		{
			for (int burst = 0; burst < 32; ++burst)
			{
				log->Produce(tag + " " + std::to_string(index));
				++index;
			}
			log->Flush();
		}
	}

	size_t CountWithPrefix(const std::vector<std::string>& lines, const std::string& prefix)
	{
		size_t count = 0;
		for (const std::string& line : lines)
		{
			if (StartsWith(line, prefix))
				++count;
		}
		return count;
	}

	// TD-09: RAII guards ensuring FakeLog handles and producer/checker threads are always
	// cleanly closed and joined before ~TempFolderGuard() runs, even on Assert::* throws.
	struct ScopedFakeLogClose
	{
		std::shared_ptr<FakeLog> log;
		~ScopedFakeLogClose()
		{
			if (log)
				log->Close();
		}
	};

	struct ScopedProducerPool
	{
		std::shared_ptr<std::atomic<bool>> stop;
		std::vector<std::thread> threads;
		explicit ScopedProducerPool(std::shared_ptr<std::atomic<bool>> s) : stop(std::move(s)) {}
		ScopedProducerPool(const ScopedProducerPool&) = delete;
		ScopedProducerPool& operator=(const ScopedProducerPool&) = delete;
		void StopAndJoin()
		{
			if (stop)
				stop->store(true);
			for (std::thread& t : threads)
			{
				if (t.joinable())
					t.join();
			}
		}
		~ScopedProducerPool() { StopAndJoin(); }
	};

	struct ScopedCheckerThread
	{
		std::thread thread;
		ScopedCheckerThread() = default;
		explicit ScopedCheckerThread(std::thread t) : thread(std::move(t)) {}
		ScopedCheckerThread(const ScopedCheckerThread&) = delete;
		ScopedCheckerThread& operator=(const ScopedCheckerThread&) = delete;
		void Join()
		{
			if (thread.joinable())
				thread.join();
		}
		~ScopedCheckerThread() { Join(); }
	};

	TEST_CLASS(LogSizeGuardTests)
	{
	public:
		// (a) Below the threshold nothing happens: no Shutdown, no Initialize, the file is untouched.
		TEST_METHOD(BelowThresholdLeavesTheLogAlone)
		{
			TempFolderGuard folderGuard("below");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			ScopedFakeLogClose logClose{ log };
			log->OpenExisting();
			FillPast(log, "seed", 512);
			const std::string before = ReadAll(log->path);
			const unsigned long long threshold = FileBytes(log->path) * 4;

			const LogSizeGuardResult result = log->guard.Check(MakeOps(log), threshold);
			log->Flush();

			Assert::IsFalse(result.rolled);
			Assert::AreEqual(0, log->Shutdowns());
			Assert::AreEqual(0, log->Initializations());
			Assert::AreEqual(before, ReadAll(log->path));
			Assert::IsFalse(Exists(Vpv::Diagnostics::LogRolloverPartPath(log->path, 1)));
			Assert::AreEqual<uint64_t>(0, log->guard.Rollovers());
			log->Close();
			RemoveFolder(folder);
		}

		// (b) Above the threshold: vp.log.r1 holds the old content byte for byte, the new vp.log starts
		// with the session header and carries one VP-V rollover line; Bill's indexed archive is untouched.
		TEST_METHOD(AboveThresholdRollsToR1AndRestartsTheSession)
		{
			TempFolderGuard folderGuard("above");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			ScopedFakeLogClose logClose{ log };
			const std::string archive = log->path + ".0";
			{
				std::ofstream previous(archive, std::ios::binary);
				previous << "previous session\n";
			}
			log->OpenExisting();
			FillPast(log, "seed", 4096);
			log->Close();
			const std::string oldContent = ReadAll(log->path);
			const unsigned long long oldBytes = FileBytes(log->path);
			log->OpenExisting();

			const LogSizeGuardResult result = log->guard.Check(MakeOps(log), 1024);
			log->Close();

			Assert::IsTrue(result.rolled);
			Assert::IsFalse(result.skipped);
			Assert::AreEqual(1, log->Shutdowns());
			Assert::AreEqual(1, log->Initializations());
			Assert::AreEqual<uint64_t>(1, log->guard.Rollovers());
			// Initialize gets the configured retention and the live enhanced-logging state.
			Assert::AreEqual(kRetentionCount, log->initCount);
			Assert::AreEqual(std::string(kRetentionDiagnostic), log->initDiagnostic);
			Assert::IsTrue(log->initEnhanced);

			const std::string firstPart = Vpv::Diagnostics::LogRolloverPartPath(log->path, 1);
			Assert::AreEqual(oldContent, ReadAll(firstPart));
			Assert::AreEqual(std::string("previous session\n"), ReadAll(archive));
			Assert::IsFalse(Exists(log->path + ".1"));
			Assert::IsFalse(Exists(Vpv::Diagnostics::LogRolloverPartPath(log->path, 2)));

			const std::vector<std::string> lines = ReadLines(log->path);
			Assert::IsTrue(lines.size() >= 3);
			Assert::AreEqual(std::string(kSessionHeader), lines[0]);
			Assert::AreEqual(std::string(kRetentionDiagnostic), lines[1]);
			Assert::AreEqual<size_t>(1, CountWithPrefix(lines, kRolloverPrefix));
			for (const std::string& line : lines)
			{
				Assert::IsFalse(StartsWith(line, "seed "), L"old lines must not be copied into the new session");
				if (StartsWith(line, kRolloverPrefix))
				{
					Assert::IsTrue(line.find("vp.log.r1") != std::string::npos);
					Assert::IsTrue(line.find(std::to_string(oldBytes)) != std::string::npos);
				}
			}
			log->Close();
			RemoveFolder(folder);
		}

		// (c) Eight producers keep logging through the switch: every line is in vp.log.r1, in the new
		// vp.log (directly or re-logged with the switch prefix), or counted as dropped. No deadlock.
		TEST_METHOD(ProducersDuringTheSwitchAreKeptOrCounted)
		{
			// Strict LIFO RAII order: folderGuard (4th) <- logClose (3rd) <- producers (2nd) <- checker (1st).
			TempFolderGuard folderGuard("producers");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			ScopedFakeLogClose logClose{ log };
			log->shutdownPauseMs = 30;
			log->OpenExisting();
			FillPast(log, "seed", 8192);

			const int producerCount = 8;
			const size_t lineCap = 400000;
			std::shared_ptr<std::atomic<bool>> stop = std::make_shared<std::atomic<bool>>(false);
			std::shared_ptr<std::vector<size_t>> produced = std::make_shared<std::vector<size_t>>(producerCount, 0);
			LogSizeGuardResult result{};
			{
				ScopedProducerPool producers(stop);
				for (int index = 0; index < producerCount; ++index)
				{
					producers.threads.emplace_back([log, stop, produced, index, lineCap]()
					{
						size_t line = 0;
						while (!stop->load() && line < lineCap)
						{
							log->Produce("p" + std::to_string(index) + "-" + std::to_string(line));
							++line;
						}
						(*produced)[index] = line;
					});
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));

				std::shared_ptr<std::promise<LogSizeGuardResult>> done = std::make_shared<std::promise<LogSizeGuardResult>>();
				std::future<LogSizeGuardResult> pending = done->get_future();
				ScopedCheckerThread checker(std::thread([log, done]()
				{
					try
					{
						done->set_value(log->guard.Check(MakeOps(log), 4096));
					}
					catch (...)
					{
						done->set_exception(std::current_exception());
					}
				}));
				const bool ready = pending.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
				stop->store(true);
				checker.Join();
				producers.StopAndJoin();
				Assert::IsTrue(ready, L"LogSizeGuard::Check did not return within 20 s with producers running (deadlock)");
				result = pending.get();
			}
			log->Close();

			Assert::IsTrue(result.rolled);
			Assert::IsTrue(result.keptDuringSwitch + result.droppedDuringSwitch > 0,
				L"producers ran during the 30 ms switch, so the guard must have seen lines in it");

			std::unordered_set<std::string> seen;
			for (const std::string& line : ReadLines(Vpv::Diagnostics::LogRolloverPartPath(log->path, 1)))
				seen.insert(line);
			const std::vector<std::string> fresh = ReadLines(log->path);
			const std::string switchPrefix = kSwitchPrefix;
			for (const std::string& line : fresh)
			{
				if (StartsWith(line, switchPrefix))
					seen.insert(line.substr(switchPrefix.size()));
				else
					seen.insert(line);
			}
			size_t total = 0;
			size_t missing = 0;
			for (int index = 0; index < producerCount; ++index)
			{
				for (size_t line = 0; line < (*produced)[index]; ++line)
				{
					++total;
					if (seen.count("p" + std::to_string(index) + "-" + std::to_string(line)) == 0)
						++missing;
				}
			}
			Assert::IsTrue(total > 0);
			Assert::IsTrue(missing <= result.droppedDuringSwitch,
				(L"lines lost without being counted: " + std::to_wstring(missing) + L" missing, " +
					std::to_wstring(result.droppedDuringSwitch) + L" dropped").c_str());
			Assert::AreEqual(result.keptDuringSwitch, CountWithPrefix(fresh, switchPrefix));
			Assert::AreEqual<size_t>(1, CountWithPrefix(fresh, kRolloverPrefix));
			for (const std::string& line : fresh)
			{
				if (StartsWith(line, kRolloverPrefix))
				{
					Assert::IsTrue(line.find(std::to_string(result.keptDuringSwitch) + " kept") != std::string::npos);
					Assert::IsTrue(line.find(std::to_string(result.droppedDuringSwitch) + " dropped") != std::string::npos);
				}
			}
			Assert::AreEqual(std::string(kSessionHeader), fresh.front());

			// TD-09 negative control: zero concurrent producers -> keptDuringSwitch + droppedDuringSwitch == 0.
			{
				TempFolderGuard quietFolder("producers-quiet");
				std::shared_ptr<FakeLog> quietLog = MakeLog(quietFolder.path);
				ScopedFakeLogClose quietClose{ quietLog };
				quietLog->OpenExisting();
				FillPast(quietLog, "quiet", 8192);
				const LogSizeGuardResult quietRes = quietLog->guard.Check(MakeOps(quietLog), 4096);
				Assert::IsTrue(quietRes.rolled);
				Assert::AreEqual<size_t>(0, quietRes.keptDuringSwitch + quietRes.droppedDuringSwitch,
					L"negative control: with zero concurrent writes, switch kept/dropped counts must be 0");
			}
		}

		// (d) Negative control: with the guard disabled the log keeps growing past the threshold.
		TEST_METHOD(DisabledGuardLetsTheLogGrow)
		{
			TempFolderGuard folderGuard("disabled");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			ScopedFakeLogClose logClose{ log };
			log->guard.SetEnabled(false);
			log->OpenExisting();
			FillPast(log, "seed", 4096);

			const LogSizeGuardResult first = log->guard.Check(MakeOps(log), 1024);
			const unsigned long long afterFirst = FileBytes(log->path);
			FillPast(log, "more", afterFirst + 4096);
			const LogSizeGuardResult second = log->guard.Check(MakeOps(log), 1024);
			log->Close();

			Assert::IsTrue(first.skipped);
			Assert::IsTrue(second.skipped);
			Assert::IsFalse(first.rolled || second.rolled);
			Assert::AreEqual(0, log->Shutdowns());
			Assert::IsTrue(FileBytes(log->path) > afterFirst);
			Assert::IsFalse(Exists(Vpv::Diagnostics::LogRolloverPartPath(log->path, 1)));
			Assert::AreEqual<uint64_t>(0, log->guard.Rollovers());
			RemoveFolder(folder);
		}

		// (d) Negative control: on the Original pathway the guard leaves Bill's unbounded session log alone;
		// contrast: the same log rolls as soon as the VP-V pathway is back.
		TEST_METHOD(OriginalPathwayLetsTheLogGrowVpvPathwayRolls)
		{
			TempFolderGuard folderGuard("original");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			ScopedFakeLogClose logClose{ log };
			log->guard.SetOriginalPathway(true);
			log->OpenExisting();
			FillPast(log, "seed", 4096);

			const LogSizeGuardResult original = log->guard.Check(MakeOps(log), 1024);
			const unsigned long long afterOriginal = FileBytes(log->path);
			FillPast(log, "more", afterOriginal + 4096);
			const LogSizeGuardResult stillOriginal = log->guard.Check(MakeOps(log), 1024);

			Assert::IsTrue(original.skipped);
			Assert::IsTrue(stillOriginal.skipped);
			Assert::AreEqual(0, log->Shutdowns());
			Assert::IsTrue(FileBytes(log->path) > afterOriginal);
			Assert::IsFalse(Exists(Vpv::Diagnostics::LogRolloverPartPath(log->path, 1)));

			log->guard.SetOriginalPathway(false);
			const LogSizeGuardResult vpv = log->guard.Check(MakeOps(log), 1024);
			log->Close();
			Assert::IsTrue(vpv.rolled);
			Assert::AreEqual(1, log->Shutdowns());
			Assert::IsTrue(Exists(Vpv::Diagnostics::LogRolloverPartPath(log->path, 1)));
			RemoveFolder(folder);
		}

		// (e) Logging never initialised (Bill left it off): the guard does nothing and creates no file.
		TEST_METHOD(LoggingNeverInitialisedDoesNothing)
		{
			TempFolderGuard folderGuard("uninitialised");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			log->initialised = false;

			const LogSizeGuardResult result = log->guard.Check(MakeOps(log), 0);

			Assert::IsTrue(result.skipped);
			Assert::IsFalse(result.rolled);
			Assert::AreEqual(0, log->Shutdowns());
			Assert::AreEqual(0, log->Initializations());
			Assert::IsTrue(log->GuardLines().empty());
			Assert::IsFalse(Exists(log->path));
			Assert::IsFalse(Exists(Vpv::Diagnostics::LogRolloverPartPath(log->path, 1)));
			RemoveFolder(folder);
		}

		// (f) An r-part held open without share-delete: the rollover fails, the guard reports it, logging
		// continues in a re-initialised session, and an immediate second check is held off (back-off).
		TEST_METHOD(LockedPartReportsOnceLogsOnAndBacksOff)
		{
			TempFolderGuard folderGuard("locked");
			const std::string& folder = folderGuard.path;
			std::shared_ptr<FakeLog> log = MakeLog(folder);
			ScopedFakeLogClose logClose{ log };
			const std::string firstPart = Vpv::Diagnostics::LogRolloverPartPath(log->path, 1);
			{
				std::ofstream older(firstPart, std::ios::binary);
				older << "older part\n";
			}
			HandleGuard heldGuard(CreateFileA(firstPart.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
				OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
			Assert::IsTrue(heldGuard.handle != INVALID_HANDLE_VALUE);
			log->OpenExisting();
			FillPast(log, "seed", 4096);

			const LogSizeGuardResult failed = log->guard.Check(MakeOps(log), 1024);
			const std::vector<std::string> failureLines = log->GuardLines();
			log->Produce("after the failed rollover");
			log->Flush();

			Assert::IsFalse(failed.rolled);
			Assert::AreEqual<uint64_t>(0, log->guard.Rollovers());
			Assert::AreEqual(1, log->Shutdowns());
			Assert::AreEqual(1, log->Initializations(), L"logging is re-initialised even when the rollover fails");
			size_t reported = 0;
			for (const std::string& line : failureLines)
			{
				if (line.find("could not") != std::string::npos)
					++reported;
			}
			Assert::IsTrue(reported >= 1, L"the failed rollover must be reported in the log");
			bool continued = false;
			for (const std::string& line : ReadLines(log->path))
			{
				if (line == "after the failed rollover")
					continued = true;
			}
			Assert::IsTrue(continued, L"logging continues after the failed rollover");
			const std::string kept = ReadAll(log->path) + ReadAll(log->path + ".0");
			Assert::IsTrue(kept.find("seed 0") != std::string::npos, L"the old content is kept (vp.log or vp.log.0)");
			Assert::AreEqual(std::string("older part\n"), ReadAll(firstPart));

			// Back-off: the log is over the threshold again, but an immediate re-check does not retry.
			FillPast(log, "again", FileBytes(log->path) + 4096);
			const LogSizeGuardResult retried = log->guard.Check(MakeOps(log), 1024);
			Assert::IsFalse(retried.rolled);
			Assert::AreEqual(1, log->Shutdowns());
			Assert::AreEqual(failureLines.size(), log->GuardLines().size(), L"no new failure lines while backing off");

			log->Close();
		}

		TEST_METHOD(SkipsRolloverWhenWriterIsAlreadyInactive)
		{
			// TD-32: exercise the real Win32 Vpv::Diagnostics::IsLogFileOpenForWrite probe (no mock lambda).
			// (a) Same-input active-writer negative control: open write handle -> IsLogFileOpenForWrite == true & rolls over.
			{
				TempFolderGuard activeFolder("active-writer");
				std::shared_ptr<FakeLog> activeLog = MakeLog(activeFolder.path);
				ScopedFakeLogClose activeClose{ activeLog };
				activeLog->OpenExisting();
				FillPast(activeLog, "active", 4096);
				activeLog->Close();

				// Direct Win32 GENERIC_WRITE handle probe.
				{
					HandleGuard writerHandle(CreateFileA(activeLog->path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
						nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
					Assert::IsTrue(writerHandle.handle != INVALID_HANDLE_VALUE,
						L"TD-32: must open GENERIC_WRITE handle on test log file");
					Assert::IsTrue(Vpv::Diagnostics::IsLogFileOpenForWrite(activeLog->path),
						L"TD-32: IsLogFileOpenForWrite must return true while GENERIC_WRITE handle is open");
				}
				Assert::IsFalse(Vpv::Diagnostics::IsLogFileOpenForWrite(activeLog->path),
					L"TD-32: IsLogFileOpenForWrite must return false once write handle is closed");

				// Re-open through FakeLog so Check() observes active writer and rolls cleanly after Shutdown().
				activeLog->OpenExisting();
				Assert::IsTrue(Vpv::Diagnostics::IsLogFileOpenForWrite(activeLog->path),
					L"TD-32: active FakeLog stream must report IsLogFileOpenForWrite == true");
				LogSizeGuardOps activeOps = MakeOps(activeLog);
				activeOps.writerActive = &Vpv::Diagnostics::IsLogFileOpenForWrite;
				const LogSizeGuardResult activeRes = activeLog->guard.Check(activeOps, 1024);
				Assert::IsTrue(activeRes.rolled, L"TD-32 negative control: active writer must roll over");
				Assert::IsFalse(activeRes.skipped, L"TD-32 negative control: active writer must not skip");
			}

			// (b) Inactive writer on >1024-byte file: all write handles closed -> IsLogFileOpenForWrite == false & skips.
			TempFolderGuard folderGuard("inactive");
			std::shared_ptr<FakeLog> log = MakeLog(folderGuard.path);
			ScopedFakeLogClose logClose{ log };
			log->OpenExisting();
			FillPast(log, "shutdown", 4096);
			log->Close();
			Assert::IsFalse(Vpv::Diagnostics::IsLogFileOpenForWrite(log->path),
				L"TD-32: closed log file must report IsLogFileOpenForWrite == false");

			LogSizeGuardOps ops = MakeOps(log);
			ops.writerActive = &Vpv::Diagnostics::IsLogFileOpenForWrite;

			const LogSizeGuardResult result = log->guard.Check(ops, 1024);
			Assert::IsTrue(result.skipped, L"must skip rollover when writer is no longer active");
			Assert::IsFalse(result.rolled);
			Assert::AreEqual(0, log->Shutdowns(), L"must not call Shutdown after logger closed");
			Assert::AreEqual(0, log->Initializations(), L"must not resurrect DebugLog writer thread");
		}
	};

	TEST_CLASS(LogSizeGuardObserverChainSafetyTests)
	{
	public:
		static std::atomic<int>& WrapperHits()
		{
			static std::atomic<int> s_hits{ 0 };
			return s_hits;
		}
		static Vpv::CrashLogObserver::Fn& WrappedTarget()
		{
			static Vpv::CrashLogObserver::Fn s_fn = nullptr;
			return s_fn;
		}
		static void __cdecl TestOuterWrapper(int level, const char* msg)
		{
			WrapperHits().fetch_add(1, std::memory_order_relaxed);
			if (Vpv::CrashLogObserver::Fn next = WrappedTarget())
				next(level, msg);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RepeatedInstallLogRingAndOuterWrapperNeverDropGuardOrRecurse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RepeatedInstallLogRingAndOuterWrapperNeverDropGuardOrRecurse)
		{
			struct CleanObserver
			{
				const Vpv::CrashLogObserver::Fn prior = Vpv::CrashLogObserver::Load();
				~CleanObserver()
				{
					WrappedTarget() = nullptr;
					if (prior == nullptr)
					{
						Vpv::Diagnostics::InstallLogSizeGuardObserverWithBase(nullptr);
						Vpv::CrashLogObserver::Set(nullptr);
					}
					else
					{
						Vpv::CrashLogObserver::Set(nullptr);
						CrashState::InstallLogRing();
					}
				}
			} cleanup;

			Vpv::CrashLogObserver::Set(nullptr);
			CrashState::InstallLogRing();
			const Vpv::CrashLogObserver::Fn guardFn = Vpv::CrashLogObserver::Load();
			Assert::IsTrue(guardFn != nullptr);

			CrashState::InstallLogRing();
			Assert::IsTrue(Vpv::CrashLogObserver::Load() == guardFn,
				L"InstallLogRing must not overwrite GuardObserver with bare LogLineObserver");

			WrapperHits().store(0, std::memory_order_release);
			WrappedTarget() = guardFn;
			Vpv::CrashLogObserver::Set(&TestOuterWrapper);

			CrashState::InstallLogRing();
			Assert::IsTrue(Vpv::CrashLogObserver::Load() == &TestOuterWrapper,
				L"InstallLogRing with outer wrapper above GuardObserver must keep outer wrapper installed");

			Vpv::Diagnostics::InstallLogSizeGuardObserver();
			Vpv::CrashLogObserver::Notify(Vpv::CrashLogObserver::Load(), "observer-chain-cycle-check-before-reinstall");
			Assert::AreEqual(1, WrapperHits().load(std::memory_order_acquire),
				L"outer wrapper must execute once after InstallLogSizeGuardObserver");

			CrashState::InstallLogRing();
			Vpv::CrashLogObserver::Notify(Vpv::CrashLogObserver::Load(), "observer-chain-cycle-check-after-reinstall");
			Assert::AreEqual(2, WrapperHits().load(std::memory_order_acquire),
				L"subsequent InstallLogRing() must never drop TestOuterWrapper from the observer chain");
		}
	};
}
