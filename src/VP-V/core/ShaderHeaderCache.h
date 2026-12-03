// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Thread-safe, pointer-stable GLSL shader header cache shared across motion modules.
// Backing storage is node-based (std::map) with append-only semantics (no erase/evict),
// guaranteeing that every returned const std::string& and const char* (c_str()) remains
// valid and unmoved across all subsequent inserts even after the cache mutex is released.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace Vpv
{
	template <typename Key = uint32_t, typename Compare = std::less<Key>>
	class BasicShaderHeaderCache
	{
	public:
		BasicShaderHeaderCache() = default;
		BasicShaderHeaderCache(const BasicShaderHeaderCache&) = delete;
		BasicShaderHeaderCache& operator=(const BasicShaderHeaderCache&) = delete;

		template <typename LookupKey, typename Builder>
		const std::string& GetString(const LookupKey& key, Builder&& build)
		{
			std::lock_guard<std::mutex> lock(mutex_);
			auto it = entries_.find(key);
			if (it == entries_.end())
			{
				std::string built = build();
				it = entries_.emplace(Key(key), std::move(built)).first;
			}
			return it->second;
		}

		template <typename LookupKey, typename Builder>
		const char* Get(const LookupKey& key, Builder&& build)
		{
			return GetString(key, std::forward<Builder>(build)).c_str();
		}

	private:
		std::mutex mutex_;
		std::map<Key, std::string, Compare> entries_;
	};

	using ShaderHeaderCache = BasicShaderHeaderCache<uint32_t>;
}
