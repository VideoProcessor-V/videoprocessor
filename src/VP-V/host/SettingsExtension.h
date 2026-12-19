// VPV-HOOK-FILE
/*
 * Copyright(C) 2021 Dennis Fleurbaaij <mail@dennisfleurbaaij.com>
 *
 * This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 3.
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 * You should have received a copy of the GNU General Public License along with this program. If not, see < https://www.gnu.org/licenses/>.
 */
// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// VP-V seam file; Bill's notice kept from the regraft template.

#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define VPV_SETTINGS_EXT_DEFINED_NOMINMAX 1
#define NOMINMAX
#endif
#include <DebugLog.h>
#ifdef VPV_SETTINGS_EXT_DEFINED_NOMINMAX
#undef NOMINMAX
#undef VPV_SETTINGS_EXT_DEFINED_NOMINMAX
#endif

// Settings extension point.
//
// An extension owns a set of configuration keys. New keys register through it instead of being
// added to the key lists and validators in RendererProfileConfig.h / ConfigSchema.h. The built-in
// validators are always consulted first; an extension is asked only about a key they do not
// recognise, so with nothing registered every result is exactly the built-in result.
//
// Registration contract: Register() is called only during start-up, before any worker thread
// runs, and the registry is read-only afterwards. There are no locks on the query path. The
// registration order is the query order; the first extension that does not answer NotMine wins.
// Extensions are not owned by the registry and must outlive it (use static storage).
namespace SettingsExtension
{
	enum class Verdict { NotMine, Valid, Invalid };

	class ISettingsExtension
	{
	public:
		virtual ~ISettingsExtension() = default;

		// Judge `value` for `key` in `group`. NotMine: the key is not this extension's. Invalid:
		// the key is this extension's but the value is unacceptable; set `error` to say why.
		virtual Verdict Validate(const std::string& group, const std::string& key,
			const std::string& value, std::string& error) const = 0;

		// True when `key` in `section` belongs to this extension.
		virtual bool IsKnownKey(const std::string& section, const std::string& key) const
		{
			(void)section;
			(void)key;
			return false;
		}

		// Fill `value` with the default of an owned key. False: not this extension's key.
		virtual bool DefaultValue(const std::string& group, const std::string& key,
			std::string& value) const
		{
			(void)group;
			(void)key;
			(void)value;
			return false;
		}
	};

	namespace Detail
	{
		inline std::vector<const ISettingsExtension*>& Registry()
		{
			static std::vector<const ISettingsExtension*> registry;
			return registry;
		}

		inline std::atomic<uint64_t>& FaultCount() noexcept
		{
			static std::atomic<uint64_t> count(0);
			return count;
		}

		inline void RecordFailure(const char* op, const char* what) noexcept
		{
			const uint64_t n = FaultCount().fetch_add(1u, std::memory_order_relaxed) + 1u;
			if (n <= 3u || (n & 255u) == 0u)
			{
				try
				{
					DebugLog::Log("SettingsExtension::%s exception (count=%llu): %s",
						op ? op : "?",
						static_cast<unsigned long long>(n),
						what ? what : "unknown");
				}
				catch (...) {}
			}
		}

		inline void SetValidationExceptionError(std::string& error,
			const std::string& group, const std::string& key, const char* what) noexcept
		{
			try
			{
				error = "[" + group + "] key '" + key + "' validation threw an exception: " +
					(what ? what : "unknown");
			}
			catch (...) {}
		}
	}

	inline uint64_t FailureCount() noexcept
	{
		return Detail::FaultCount().load(std::memory_order_relaxed);
	}

	// Start-up only. A null pointer is ignored.
	inline void Register(const ISettingsExtension* extension) noexcept
	{
		try { if (extension) Detail::Registry().push_back(extension); }
		catch (const std::exception& e) { Detail::RecordFailure("Register", e.what()); }
		catch (...) { Detail::RecordFailure("Register", "unknown"); }
	}

	// NotMine when nothing is registered or no extension claims the key. An extension that
	// throws fails closed as Verdict::Invalid with a non-empty `error`.
	inline Verdict Validate(const std::string& group, const std::string& key,
		const std::string& value, std::string& error) noexcept
	{
		try
		{
			for (const ISettingsExtension* extension : Detail::Registry())
			{
				try
				{
					std::string message;
					const Verdict verdict = extension->Validate(group, key, value, message);
					if (verdict == Verdict::NotMine) continue;
					if (verdict == Verdict::Invalid)
					{
						error = message.empty()
							? "[" + group + "] key '" + key + "' has an invalid value"
							: message;
					}
					return verdict;
				}
				catch (const std::exception& e)
				{
					Detail::RecordFailure("Validate", e.what());
					Detail::SetValidationExceptionError(error, group, key, e.what());
					return Verdict::Invalid;
				}
				catch (...)
				{
					Detail::RecordFailure("Validate", "unknown");
					Detail::SetValidationExceptionError(error, group, key, "unknown");
					return Verdict::Invalid;
				}
			}
		}
		catch (const std::exception& e)
		{
			Detail::RecordFailure("Validate", e.what());
			Detail::SetValidationExceptionError(error, group, key, e.what());
			return Verdict::Invalid;
		}
		catch (...)
		{
			Detail::RecordFailure("Validate", "unknown");
			Detail::SetValidationExceptionError(error, group, key, "unknown");
			return Verdict::Invalid;
		}
		return Verdict::NotMine;
	}

	inline bool IsKnownKey(const std::string& section, const std::string& key) noexcept
	{
		try
		{
			for (const ISettingsExtension* extension : Detail::Registry())
			{
				try { if (extension->IsKnownKey(section, key)) return true; }
				catch (const std::exception& e) { Detail::RecordFailure("IsKnownKey", e.what()); }
				catch (...) { Detail::RecordFailure("IsKnownKey", "unknown"); }
			}
		}
		catch (const std::exception& e) { Detail::RecordFailure("IsKnownKey", e.what()); }
		catch (...) { Detail::RecordFailure("IsKnownKey", "unknown"); }
		return false;
	}

	inline bool DefaultValue(const std::string& group, const std::string& key,
		std::string& value) noexcept
	{
		try
		{
			for (const ISettingsExtension* extension : Detail::Registry())
			{
				try { if (extension->DefaultValue(group, key, value)) return true; }
				catch (const std::exception& e) { Detail::RecordFailure("DefaultValue", e.what()); }
				catch (...) { Detail::RecordFailure("DefaultValue", "unknown"); }
			}
		}
		catch (const std::exception& e) { Detail::RecordFailure("DefaultValue", e.what()); }
		catch (...) { Detail::RecordFailure("DefaultValue", "unknown"); }
		return false;
	}

	// Internal startup-schema unknown-key funnel hook (avoids duplicating Bill's rule lists in MainConfigSchema.h).
	using StartupUnknownKeyHook = Verdict (*)(const std::string& section, const std::string& key,
		const std::string& value, std::string& error);

	inline StartupUnknownKeyHook& UnknownKeyHook() noexcept
	{
		thread_local StartupUnknownKeyHook hook = nullptr;
		return hook;
	}

	inline Verdict ValidateForSchema(const std::string& section, const std::string& key,
		const std::string& value, std::string& error) noexcept
	{
		const Verdict ext = Validate(section, key, value, error);
		if (ext != Verdict::NotMine) return ext;
		if (StartupUnknownKeyHook hook = UnknownKeyHook())
		{
			try { return hook(section, key, value, error); }
			catch (const std::exception& e)
			{
				Detail::RecordFailure("ValidateForSchema", e.what());
				Detail::SetValidationExceptionError(error, section, key, e.what());
				return Verdict::Invalid;
			}
			catch (...)
			{
				Detail::RecordFailure("ValidateForSchema", "unknown");
				Detail::SetValidationExceptionError(error, section, key, "unknown");
				return Verdict::Invalid;
			}
		}
		return Verdict::NotMine;
	}

	// Tests only.
	inline void ResetForTesting() noexcept
	{
		try {
			Detail::Registry().clear();
		}
		catch (const std::exception& e)
		{
			Detail::RecordFailure("ResetForTesting", e.what());
		}
		catch (...)
		{
			Detail::RecordFailure("ResetForTesting", "unknown");
		}
	}
}
