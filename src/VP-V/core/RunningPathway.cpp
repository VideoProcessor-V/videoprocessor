// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// See RunningPathway.h / RunningPathwayLatch.h.
#include <pch.h>
#include <VP-V/core/RunningPathway.h>
#include <VP-V/core/RunningPathwayLatch.h>

#include <ConfigFile.h>
#include <DebugLog.h>
#include <VP-V/core/lib/ShortcutDefaults.h>   // OriginalPathwayForConfig: the pathway read as the renderer reads it
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <mutex>

namespace Vpv
{
	namespace RunningPathway
	{
		namespace
		{
			std::mutex& StartupMutex()
			{
				static std::mutex mutex;
				return mutex;
			}

			std::atomic<bool>& StartupTried()
			{
				static std::atomic<bool> tried{ false };
				return tried;
			}
		}

		std::atomic<int>& Value()
		{
			static std::atomic<int> value{ kUnknown };
			return value;
		}

		namespace
		{
			bool Latched() { return Value().load(std::memory_order_acquire) == kOriginal; }
			bool LatchFromConfigurationFileImpl(const std::string& path, bool latchVpvOnSidecarError);
		}

		// SHOULD-W4-1 (no silent fallback): nothing latched yet (before the profile runtime's first snapshot, or when it
		// failed to start) -> latch once from the start-up configuration file, the one VideoProcessorApp and the dialog
		// load (ConfigFile::Load's default, --config honoured), so an Original process is Bill's from its first read.
		bool Original()
		{
			const int current = Value().load(std::memory_order_acquire);
			if (current != kUnknown)
				return current == kOriginal;
			if (StartupTried().load(std::memory_order_acquire))
				return Latched();

			std::lock_guard<std::mutex> lock(StartupMutex());
			if (Value().load(std::memory_order_acquire) == kUnknown &&
				!StartupTried().load(std::memory_order_acquire))
			{
				LatchFromConfigurationFileImpl(ConfigFile::DEFAULT_FILENAME, true);
				StartupTried().store(true, std::memory_order_release);
			}
			return Latched();
		}

		bool Latch(bool original)
		{
			int unknown = kUnknown;
			Value().compare_exchange_strong(
				unknown,
				original ? kOriginal : kVpv,
				std::memory_order_acq_rel,
				std::memory_order_acquire);
			return Latched();
		}

		bool Store(bool original)
		{
			std::lock_guard<std::mutex> lock(StartupMutex());
			StartupTried().store(true, std::memory_order_release);
			Value().store(original ? kOriginal : kVpv, std::memory_order_release);
			return original;
		}

		namespace
		{
			std::atomic<HostPathwaySink>& PathwaySink()
			{
				static std::atomic<HostPathwaySink> sink{ nullptr };
				return sink;
			}
		}

		void SetHostPathwaySink(HostPathwaySink sink)
		{
			PathwaySink().store(sink, std::memory_order_release);
		}

		void NotifyHostPathway(const void* host, bool original)
		{
			if (!host)
				return;
			if (HostPathwaySink sink = PathwaySink().load(std::memory_order_acquire))
				sink(host, original);
		}

		namespace
		{
			bool LatchFromConfigurationFileImpl(const std::string& path, bool latchVpvOnSidecarError)
			{
				if (Value().load(std::memory_order_acquire) != kUnknown)
					return Latched();
				ConfigFile hostConfig;
				ConfigFile effectiveConfig;
				if (hostConfig.Load(path))
				{
					std::string sidecarErr;
					if (!Vpv::SidecarConfig::LoadEffective(hostConfig, effectiveConfig, nullptr, &sidecarErr))
					{
						// M1/F6 (Owner 2026-12-24): existing vpv.cfg load/parse error stays on VP-V pathway with defaults (no VideoProcessor.cfg fallback)
						DebugLog::Log("VP-V running pathway sidecar config rejected; staying on VP-V pathway with defaults: %s",
							sidecarErr.empty() ? "failed to load vpv.cfg" : sidecarErr.c_str());
						if (latchVpvOnSidecarError && Value().load(std::memory_order_acquire) == kUnknown)
							return Latch(false);
						return Latched();
					}
				}
				else
				{
					const std::string hostHint = !hostConfig.GetLoadedPath().empty()
						? hostConfig.GetLoadedPath()
						: path;
					if (!Vpv::SidecarConfig::SidecarExistsFor(hostHint))
						return Latched();
					const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(hostHint);
				if (!Vpv::SidecarConfig::LoadConfigFileUtf8OrAcp(vpvPath, effectiveConfig) ||
						!effectiveConfig.GetWarnings().empty())
					{
						const std::string detail = !effectiveConfig.GetWarnings().empty()
							? effectiveConfig.GetWarnings().front()
							: std::string("failed to read file");
						// M1/F6 (Owner 2026-12-24): standalone vpv.cfg load/parse error stays on VP-V pathway with defaults
						DebugLog::Log("VP-V running pathway standalone vpv.cfg rejected (%s); staying on VP-V pathway with defaults: %s",
							vpvPath.c_str(), detail.c_str());
						if (latchVpvOnSidecarError && Value().load(std::memory_order_acquire) == kUnknown)
							return Latch(false);
						return Latched();
					}
				}
				return Latch(OriginalPathwayForConfig(
					[&effectiveConfig](const char* section, const char* key, std::string& out)
					{
						return effectiveConfig.TryGetString(section, key, out);
					}));
			}
		}

		bool LatchFromConfigurationFile(const std::string& path)
		{
			return LatchFromConfigurationFileImpl(path, false);
		}

		void SetForTesting(int state)
		{
			std::lock_guard<std::mutex> lock(StartupMutex());
			StartupTried().store(false, std::memory_order_release);
			Value().store(state, std::memory_order_release);
		}
	}
}
