// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "LogSizeGuard.h"
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include "CrashLogObserver.h"
#include "LogRollover.h"

#include <ConfigFile.h>
#include <DebugLog.h>

#include <algorithm>
#include <chrono>
#include <utility>

namespace Vpv
{
	namespace Diagnostics
	{
		namespace
		{
			constexpr const char* kSwitchPrefix = "[during log switch] ";

			unsigned long long NowMs()
			{
				return static_cast<unsigned long long>(
					std::chrono::duration_cast<std::chrono::milliseconds>(
						std::chrono::steady_clock::now().time_since_epoch()).count());
			}

			std::string Basename(const std::string& path)
			{
				const size_t slash = path.find_last_of("\\/");
				return slash == std::string::npos ? path : path.substr(slash + 1);
			}

			bool FileSize(const std::string& path, unsigned long long& bytes)
			{
				WIN32_FILE_ATTRIBUTE_DATA data{};
				if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data))
					return false;
				bytes = (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
				return true;
			}

			// Bill's logger has no public "initialised" flag. Its transport counters reset in
			// Initialize and only grow while logging is enabled, so a producer count above zero
			// means logging was started and accepted a line this session.
			bool DebugLogStarted()
			{
				const DebugLog::Metrics metrics = DebugLog::GetMetrics();
				return metrics.enqueued > 0 || metrics.writeCount > 0;
			}

			LogSizeGuardOps DebugLogOps()
			{
				LogSizeGuardOps ops;
				ops.activePath = [] { return DebugLog::GetLogFilePath(); };
				ops.loggingInitialised = [] { return DebugLogStarted(); };
				ops.shutdown = [] { DebugLog::Shutdown(); };
				ops.initialize = [](size_t count, const std::string& diagnostic, bool enhanced)
				{
					DebugLog::Initialize(count, diagnostic, enhanced);
				};
				ops.enhanced = [] { return DebugLog::IsEnhancedLoggingEnabled(); };
				ops.log = [](const std::string& text) { DebugLog::Log("%s", text.c_str()); };
				ops.writerActive = [](const std::string& path) { return IsLogFileOpenForWrite(path); };
				return ops;
			}

			std::atomic<CrashLogObserver::Fn> g_previousObserver{ nullptr };
			std::atomic<CrashLogObserver::Fn> g_displacedObserver{ nullptr };
			std::mutex g_installMutex;

			void __cdecl GuardObserver(int level, const char* message)
			{
				static thread_local int s_guardDepth = 0;
				if (s_guardDepth > 0)
				{
					if (s_guardDepth == 1)
					{
						const CrashLogObserver::Fn displaced = g_displacedObserver.load(std::memory_order_acquire);
						if (displaced && displaced != &GuardObserver)
						{
							++s_guardDepth;
							displaced(level, message);
							--s_guardDepth;
						}
						else
						{
							const CrashLogObserver::Fn prev = g_previousObserver.load(std::memory_order_acquire);
							if (prev && prev != &GuardObserver)
							{
								++s_guardDepth;
								prev(level, message);
								--s_guardDepth;
							}
						}
					}
					return;
				}
				struct ReentrancyScope
				{
					ReentrancyScope() noexcept { ++s_guardDepth; }
					~ReentrancyScope() noexcept { --s_guardDepth; }
				} scope;
				const CrashLogObserver::Fn prev = g_previousObserver.load(std::memory_order_acquire);
				if (prev && prev != &GuardObserver)
					prev(level, message);
				GlobalLogSizeGuard().ObserveLine(message);
			}
		}

		void LogSizeGuard::Configure(size_t retentionCount, const std::string& retentionDiagnostic)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			retentionCount_ = retentionCount;
			retentionDiagnostic_ = retentionDiagnostic;
			configured_.store(true, std::memory_order_release);
		}

		// Same keys and rules as the host's startup loader (Bill's ResolveSetting does the parsing).
		void LogSizeGuard::LoadRetentionFromConfig()
		{
			const std::string configuredPath = ConfigFile::GetRendererConfigurationPath();
			const std::string billPath = configuredPath.empty()
				? std::string(ConfigFile::DEFAULT_FILENAME)
				: configuredPath;
			ConfigFile hostConfig;
			const bool hostLoaded = hostConfig.Load(billPath.c_str(), ConfigFile::ReadPolicy::Fresh);
			ConfigFile effectiveConfig;
			bool effectiveLoaded = false;
			bool unreadable = false;
			if (hostLoaded)
			{
				std::string sidecarErr;
				effectiveLoaded = Vpv::SidecarConfig::LoadEffective(
					hostConfig, effectiveConfig, nullptr, &sidecarErr);
				unreadable = !effectiveLoaded;
			}
			else if (Vpv::SidecarConfig::SidecarExistsFor(configuredPath))
			{
				const std::string sidecarPath = Vpv::SidecarConfig::ResolveVpvConfigPath(configuredPath);
				effectiveLoaded = Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(sidecarPath, effectiveConfig) &&
					effectiveConfig.GetWarnings().empty();
				unreadable = !effectiveLoaded;
			}
			else
			{
				unreadable = !hostConfig.GetWarnings().empty();
			}
			const ConfigFile& active = effectiveLoaded ? effectiveConfig : hostConfig;
			const bool duplicate = std::any_of(active.GetWarnings().begin(), active.GetWarnings().end(),
				[](const std::string& warning)
				{
					return warning.find("duplicate [logging] key 'debug_log_retention'") != std::string::npos ||
						warning.find("duplicate section [logging]") != std::string::npos;
				});
			std::string rawValue;
			const bool present = effectiveLoaded && active.TryGetString("logging", "debug_log_retention", rawValue);
			const DebugLogRetention::Setting setting =
				DebugLogRetention::ResolveSetting(present ? &rawValue : nullptr, duplicate, unreadable);
			std::lock_guard<std::mutex> lock(mutex_);
			retentionCount_ = setting.count;
			retentionDiagnostic_ = setting.diagnostic;
		}

		void LogSizeGuard::SetOriginalPathway(bool original)
		{
			original_.store(original, std::memory_order_release);
		}

		void LogSizeGuard::SetEnabled(bool enabled)
		{
			enabled_.store(enabled, std::memory_order_release);
		}

		uint64_t LogSizeGuard::Rollovers() const
		{
			return rollovers_.load(std::memory_order_acquire);
		}

		void LogSizeGuard::ObserveLine(const char* line)
		{
			if (!switching_.load(std::memory_order_acquire))
				return;
			std::lock_guard<std::mutex> lock(mutex_);
			if (!switching_.load(std::memory_order_relaxed))
				return;
			if (buffered_.size() >= kMaxBufferedLines)
			{
				++dropped_;
				return;
			}
			buffered_.push_back(line ? line : "");
		}

		LogSizeGuardResult LogSizeGuard::Check()
		{
			LogSizeGuardOps ops = DebugLogOps();
			// Without an explicit Configure the retention keys are read when a rollover is due,
			// not at startup, so the host's startup configuration read counters stay unchanged.
			ops.shutdown = [this]
			{
				if (!configured_.load(std::memory_order_acquire))
					LoadRetentionFromConfig();
				DebugLog::Shutdown();
			};
			return Check(ops, kLogRolloverBytes);
		}

		LogSizeGuardResult LogSizeGuard::Check(const LogSizeGuardOps& ops, unsigned long long thresholdBytes)
		{
			LogSizeGuardResult result;
			if (!enabled_.load(std::memory_order_acquire) || original_.load(std::memory_order_acquire) ||
				!ops.loggingInitialised())
			{
				result.skipped = true;
				return result;
			}
			if (NowMs() < backoffUntilMs_.load(std::memory_order_acquire))
			{
				result.skipped = true;
				return result;
			}
			const std::string path = ops.activePath();
			unsigned long long bytes = 0;
			if (path.empty() || !FileSize(path, bytes) || bytes < thresholdBytes)
				return result;
			if (ops.writerActive && !ops.writerActive(path))
			{
				result.skipped = true;
				return result;
			}

			struct SwitchingGuard {
				std::mutex& mu;
				std::atomic<bool>& flag;
				bool active = true;
				~SwitchingGuard() {
					if (active) {
						std::lock_guard<std::mutex> lock(mu);
						flag.store(false, std::memory_order_release);
					}
				}
			} switchingGuard{ mutex_, switching_, true };
			{
				std::lock_guard<std::mutex> lock(mutex_);
				buffered_.clear();
				dropped_ = 0;
				switching_.store(true, std::memory_order_release);
			}
			ops.shutdown();
			size_t retentionCount = 0;
			std::string retentionDiagnostic;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				retentionCount = retentionCount_;
				retentionDiagnostic = retentionDiagnostic_;
			}
			const bool renamed = RollOverLog(path, kLogRolloverKeep, result.diagnostics);
			ops.initialize(retentionCount, retentionDiagnostic, ops.enhanced());
			std::vector<std::string> kept;
			size_t dropped = 0;
			{
				std::lock_guard<std::mutex> lock(mutex_);
				switching_.store(false, std::memory_order_release);
				switchingGuard.active = false;
				kept.swap(buffered_);
				dropped = dropped_;
				dropped_ = 0;
			}
			result.keptDuringSwitch = kept.size();
			result.droppedDuringSwitch = dropped;
			result.rolled = renamed;
			if (renamed)
				rollovers_.fetch_add(1, std::memory_order_acq_rel);
			else
				backoffUntilMs_.store(NowMs() + kBackoffMs, std::memory_order_release);

			for (const std::string& diagnostic : result.diagnostics)
				ops.log(diagnostic);
			if (renamed)
			{
				ops.log("VP-V log rollover: part " + std::to_string(Rollovers()) + " saved as " +
					Basename(LogRolloverPartPath(path, 1)) + " at " + std::to_string(bytes) +
					" bytes; lines during the switch: " + std::to_string(kept.size()) + " kept, " + std::to_string(dropped) + " dropped");
			}
			else
			{
				ops.log("VP-V log rollover: failed at " + std::to_string(bytes) +
					" bytes (the log keeps growing); retry in " + std::to_string(kBackoffMs / 1000) +
					" s; lines during the switch: " + std::to_string(kept.size()) + " kept, " +
					std::to_string(dropped) + " dropped");
			}
			for (const std::string& line : kept)
				ops.log(kSwitchPrefix + line);
			return result;
		}

		// Checks whether the log file is still held open for writing by DebugLog's writer
		// thread. Invoked only once the file reaches the rollover threshold so we never
		// race with DebugLog::Initialize or rotation on the 1 s fast path.
		bool IsLogFileOpenForWrite(const std::string& path)
		{
			const HANDLE h = ::CreateFileA(
				path.c_str(),
				FILE_READ_DATA,
				FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr,
				OPEN_EXISTING,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (h != INVALID_HANDLE_VALUE)
			{
				::CloseHandle(h);
				return false;
			}
			return ::GetLastError() == ERROR_SHARING_VIOLATION;
		}

		LogSizeGuard& GlobalLogSizeGuard()
		{
			static LogSizeGuard* guard = new LogSizeGuard();
			return *guard;
		}

		void InstallLogSizeGuardObserver()
		{
			std::lock_guard<std::mutex> lock(g_installMutex);
			const CrashLogObserver::Fn current = CrashLogObserver::Load();
			if (current == &GuardObserver)
				return;
			const CrashLogObserver::Fn prev = g_previousObserver.load(std::memory_order_acquire);
			if (current == nullptr)
				g_displacedObserver.store(nullptr, std::memory_order_release);
			else if (prev != nullptr && prev != current && prev != &GuardObserver)
				g_displacedObserver.store(prev, std::memory_order_release);
			g_previousObserver.store(current, std::memory_order_release);
			CrashLogObserver::Set(&GuardObserver);
		}

		void InstallLogSizeGuardObserverWithBase(CrashLogObserver::Fn baseObserver)
		{
			std::lock_guard<std::mutex> lock(g_installMutex);
			const CrashLogObserver::Fn current = CrashLogObserver::Load();
			const CrashLogObserver::Fn prev = g_previousObserver.load(std::memory_order_acquire);
			const CrashLogObserver::Fn displaced = g_displacedObserver.load(std::memory_order_acquire);
			if (current == &GuardObserver &&
				(prev == baseObserver || (displaced == baseObserver && prev != nullptr)))
			{
				return;
			}
			if (current != nullptr &&
				current != &GuardObserver &&
				current != baseObserver &&
				(prev == baseObserver || displaced == baseObserver))
			{
				// An outer wrapper already sits above GuardObserver -> baseObserver: leave the chain intact.
				return;
			}
			g_displacedObserver.store(nullptr, std::memory_order_release);
			g_previousObserver.store(baseObserver != &GuardObserver ? baseObserver : nullptr, std::memory_order_release);
			CrashLogObserver::Set(&GuardObserver);
		}
	}
}
