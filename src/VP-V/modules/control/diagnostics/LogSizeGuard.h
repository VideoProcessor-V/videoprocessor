// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// In-session size cap for vp.log on the VP-V pathway (P-LOST A12). Bill's DebugLog keeps one
// file open for the whole session, so one long session was unbounded. This guard drives Bill's
// public Shutdown/Initialize pair from a VP-V periodic thread (the CrashState loop): when the
// active file passes the threshold it closes the log, rolls it to vp.log.r1.. (LogRollover.h)
// and reopens. Lines produced in the gap are captured through the chained log observer and
// written again after the switch, or counted as dropped. The Original pathway keeps Bill's log.
// C++14.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace Vpv
{
	namespace Diagnostics
	{
		struct LogSizeGuardOps
		{
			std::function<std::string()> activePath;
			std::function<bool()> loggingInitialised;
			std::function<void()> shutdown;
			std::function<void(size_t, const std::string&, bool)> initialize;
			std::function<bool()> enhanced;
			std::function<void(const std::string&)> log;
			std::function<bool(const std::string&)> writerActive;
		};

		struct LogSizeGuardResult
		{
			bool rolled = false;
			bool skipped = false;
			size_t keptDuringSwitch = 0;
			size_t droppedDuringSwitch = 0;
			std::vector<std::string> diagnostics;
		};

		class LogSizeGuard
		{
		public:
			void Configure(size_t retentionCount, const std::string& retentionDiagnostic);
			void SetOriginalPathway(bool original);
			void SetEnabled(bool enabled);
			LogSizeGuardResult Check(const LogSizeGuardOps& ops, unsigned long long thresholdBytes);
			// DebugLog operations and kLogRolloverBytes.
			LogSizeGuardResult Check();
			// Chained-observer entry: every log line, on any producer thread.
			void ObserveLine(const char* line);
			uint64_t Rollovers() const;

		private:
			void LoadRetentionFromConfig();

			static constexpr size_t kMaxBufferedLines = 256;
			static constexpr unsigned long long kBackoffMs = 60ULL * 1000ULL;

			std::atomic<bool> enabled_{ true };
			std::atomic<bool> original_{ false };
			std::atomic<bool> switching_{ false };
			std::atomic<bool> configured_{ false };
			std::atomic<uint64_t> rollovers_{ 0 };
			std::atomic<unsigned long long> backoffUntilMs_{ 0 };
			mutable std::mutex mutex_;
			size_t retentionCount_ = 10;
			std::string retentionDiagnostic_ = "VP log retention: using default 10 total files";
			std::vector<std::string> buffered_;
			size_t dropped_ = 0;
		};

		LogSizeGuard& GlobalLogSizeGuard();

		// Returns true when the given log file is currently held open for writing.
		bool IsLogFileOpenForWrite(const std::string& path);

		// Chains the guard in front of the observer already installed (the crash ring).
		void InstallLogSizeGuardObserver();
		void InstallLogSizeGuardObserverWithBase(void(__cdecl* baseObserver)(int, const char*));
	}
}
