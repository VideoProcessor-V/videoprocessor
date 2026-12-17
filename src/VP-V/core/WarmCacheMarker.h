// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/abi/VpBuildIdentity.h>

#include <libplacebo/cache.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

// Persistent, verified warm-cache markers stored inside libplacebo's pl_cache.
//
// Why this exists:
//   VideoProcessorShaderCache.bin persists compiled shaders across renderer restarts,
//   but warm-up controllers (MotionWarmupJob, RebaseWarmupJob, ContrastRecoveryWarmupJob)
//   only tracked warmed keys in per-session memory (`adopted`). On every startup they
//   re-serialized the entire multi-MB pl_cache on the render thread, spun up a private
//   D3D11 device, ran full dummy passes, and re-serialized the cache back — delaying
//   de-judder / re-base / contrast-recovery for seconds even when every shader was
//   already present on disk.
//
// Safety contract:
//   1. Keyed by (domain, VpBuildIdentity::Id(), persistentContractKey), so any rebuild,
//      adapter/feature-level/noCompute environment change, or shader-contract change misses
//      automatically and runs normal background warm-up.
//   2. Payload records the exact sorted list of non-marker pl_cache shader object keys
//      present in the job's unseeded private cache when the warm-up job finished. IsSatisfied()
//      walks the live pl_cache read-only via pl_cache_iterate (zero mutations, zero
//      ShaderCompileCounter growth) and returns true ONLY if the marker matches AND every
//      recorded shader key is still present in the cache (any eviction forces re-warm).
//   3. SaveDeltaBlob() serializes ONLY newly compiled objects (not in seedKeys) plus
//      the marker back to the render thread, avoiding multi-MB round-trip copies on
//      Adopt() while always emitting the marker even when all shaders existed in seedKeys.
namespace VpWarmCacheMarker
{
	static constexpr uint64_t kMagic = 0x5650565741524D31ULL;   // "VPVWARM1"
	static constexpr uint32_t kVersion = 1;
	static constexpr size_t kHeaderBytes = 32;   // magic(8) + version(4) + keyCount(4) + contractHash(8) + buildHash(8)
	// Structurally derived from libplacebo's single-object cache cap (cp.max_object_size = 64 MB)
	// and total shared-cache cap (256 MB), replacing the former arbitrary 4096-key drop ceiling.
	static constexpr size_t kPlCacheObjectCapBytes = 64u * 1024u * 1024u;
	static constexpr size_t kPlCacheTotalCapBytes = 256u * 1024u * 1024u;
	static constexpr size_t kMaxPayloadKeys = (kPlCacheObjectCapBytes - kHeaderBytes) / sizeof(uint64_t);

	namespace detail
	{
		inline uint64_t Fnv1a(const void* data, size_t size, uint64_t seed = 14695981039346656037ULL)
		{
			const uint8_t* p = static_cast<const uint8_t*>(data);
			uint64_t h = seed;
			for (size_t i = 0; i < size; ++i)
			{
				h ^= p[i];
				h *= 1099511628211ULL;
			}
			return h;
		}

		inline uint64_t HashTag(const char* a, const char* b, const char* c = nullptr)
		{
			uint64_t h = 14695981039346656037ULL;
			auto mix = [&](const char* s)
			{
				if (s)
					h = Fnv1a(s, std::strlen(s), h);
				const uint8_t sep = 0xFF;
				h = Fnv1a(&sep, 1, h);
			};
			mix(a);
			mix(b);
			if (c)
				mix(c);
			return h;
		}

		inline bool IsMarkerPayload(const void* data, size_t size)
		{
			if (!data || size < kHeaderBytes)
				return false;
			uint64_t magic = 0;
			std::memcpy(&magic, data, sizeof(magic));
			return magic == kMagic;
		}

		inline void WriteU32(uint8_t* dst, uint32_t v) { std::memcpy(dst, &v, sizeof(v)); }
		inline void WriteU64(uint8_t* dst, uint64_t v) { std::memcpy(dst, &v, sizeof(v)); }
		inline uint32_t ReadU32(const uint8_t* src) { uint32_t v = 0; std::memcpy(&v, src, sizeof(v)); return v; }
		inline uint64_t ReadU64(const uint8_t* src) { uint64_t v = 0; std::memcpy(&v, src, sizeof(v)); return v; }
	}

	// True iff `data` of `size` bytes carries the VPVWARM1 metadata marker header.
	// Exposed so ShaderCompileCounter and callers can exclude warm-cache metadata entries
	// from compiled-shader counts.
	inline bool IsMarkerPayload(const void* data, size_t size)
	{
		return detail::IsMarkerPayload(data, size);
	}

	// Read-only count of non-marker shader objects currently stored in `cache`.
	inline int CountShaderObjects(pl_cache cache)
	{
		if (!cache)
			return 0;
		int count = 0;
		pl_cache_iterate(cache, [](void* priv, pl_cache_obj obj)
		{
			if (!detail::IsMarkerPayload(obj.data, obj.size))
				++(*static_cast<int*>(priv));
		}, &count);
		return count;
	}

	// Canonical adapter / D3D feature-level / compute-capability tag appended to persistent
	// warm-up contract keys so GPU switches or noCompute toggles never falsely match an old marker.
	inline std::string FormatAdapterEnvTag(int32_t luidHigh, uint32_t luidLow, int featureLevel, bool noCompute)
	{
		char buf[96];
		std::snprintf(buf, sizeof(buf), "|env:%08x:%08x:fl=%x:nc=%d",
			static_cast<uint32_t>(luidHigh), luidLow,
			static_cast<unsigned int>(featureLevel), noCompute ? 1 : 0);
		return std::string(buf);
	}

	inline uint64_t MarkerKey(
		const char* domain,
		const std::string& persistentContractKey,
		const char* buildId = VpBuildIdentity::Id())
	{
		if (!domain || !*domain || persistentContractKey.empty() || !buildId || !*buildId)
			return 0;
		const uint64_t key = detail::HashTag("vpv-warm-marker-v1", domain, buildId);
		return detail::Fnv1a(persistentContractKey.data(), persistentContractKey.size(), key);
	}

	// Read-only collection of all non-marker shader object keys currently stored in `cache`.
	inline std::vector<uint64_t> CollectShaderKeys(pl_cache cache)
	{
		std::vector<uint64_t> keys;
		if (!cache)
			return keys;
		pl_cache_iterate(cache, [](void* priv, pl_cache_obj obj)
		{
			if (detail::IsMarkerPayload(obj.data, obj.size))
				return;
			static_cast<std::vector<uint64_t>*>(priv)->push_back(obj.key);
		}, &keys);
		std::sort(keys.begin(), keys.end());
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
		return keys;
	}

	// Extracts the sorted list of non-marker shader object keys from a serialized `seedBlob`
	// using a temporary local pl_cache, so warm-up workers can compile into a clean unseeded
	// private cache (recording only the domain's own shader keys in WriteMarker) while still
	// omitting pre-existing shader binaries from SaveDeltaBlob.
	inline std::vector<uint64_t> CollectShaderKeysFromBlob(const std::vector<uint8_t>& seedBlob)
	{
		std::vector<uint64_t> keys;
		if (seedBlob.empty())
			return keys;
		pl_cache_params cp = pl_cache_default_params;
		cp.max_object_size = kPlCacheObjectCapBytes;
		cp.max_total_size = kPlCacheTotalCapBytes;
		pl_cache temp = pl_cache_create(&cp);
		if (!temp)
			return keys;
		if (pl_cache_load(temp, seedBlob.data(), seedBlob.size()) >= 0)
			keys = CollectShaderKeys(temp);
		pl_cache_destroy(&temp);
		return keys;
	}

	// Inserts a verified warm-cache marker into `privCache` listing every non-marker shader
	// object currently present in `privCache` plus any `extraShaderKeys` (such as pre-existing
	// seed-cache shader keys actually hit via SeedBackedPrivateCache::GetFromSeed). Returns the
	// marker key on success, or 0 if inputs are empty / 0 shaders / exceeds libplacebo's 64 MB
	// object bound / insertion failed.
	inline uint64_t WriteMarkerWithExtraKeys(
		pl_cache privCache,
		const char* domain,
		const std::string& persistentContractKey,
		const std::vector<uint64_t>& extraShaderKeys,
		const char* buildId = VpBuildIdentity::Id())
	{
		if (!privCache)
			return 0;
		const uint64_t markerKey = MarkerKey(domain, persistentContractKey, buildId);
		if (markerKey == 0)
			return 0;
		std::vector<uint64_t> shaderKeys = CollectShaderKeys(privCache);
		if (!extraShaderKeys.empty())
		{
			shaderKeys.insert(shaderKeys.end(), extraShaderKeys.begin(), extraShaderKeys.end());
			std::sort(shaderKeys.begin(), shaderKeys.end());
			shaderKeys.erase(std::unique(shaderKeys.begin(), shaderKeys.end()), shaderKeys.end());
		}
		if (shaderKeys.empty() || shaderKeys.size() > kMaxPayloadKeys)
			return 0;
		std::vector<uint8_t> payload(kHeaderBytes + shaderKeys.size() * sizeof(uint64_t));
		detail::WriteU64(payload.data() + 0, kMagic);
		detail::WriteU32(payload.data() + 8, kVersion);
		detail::WriteU32(payload.data() + 12, static_cast<uint32_t>(shaderKeys.size()));
		detail::WriteU64(payload.data() + 16, detail::HashTag(domain, persistentContractKey.c_str()));
		detail::WriteU64(payload.data() + 24, detail::HashTag("build", buildId));
		for (size_t i = 0; i < shaderKeys.size(); ++i)
			detail::WriteU64(payload.data() + kHeaderBytes + i * sizeof(uint64_t), shaderKeys[i]);
		pl_cache_obj obj{};
		obj.key = markerKey;
		obj.data = payload.data();
		obj.size = payload.size();
		obj.free = nullptr;   // libplacebo memdups the payload
		return pl_cache_try_set(privCache, &obj) ? markerKey : 0;
	}

	// Inserts a verified warm-cache marker into `privCache` listing every non-marker shader
	// object currently present in `privCache`. Returns the marker key on success, or 0 if
	// inputs are empty / cache has 0 shaders / exceeds libplacebo's 64 MB object bound / insertion failed.
	inline uint64_t WriteMarker(
		pl_cache privCache,
		const char* domain,
		const std::string& persistentContractKey,
		const char* buildId = VpBuildIdentity::Id())
	{
		const std::vector<uint64_t> empty;
		return WriteMarkerWithExtraKeys(privCache, domain, persistentContractKey, empty, buildId);
	}

	// Read-only seed-backed private pl_cache for background warm-up workers.
	//
	// Unpacks pre-existing non-marker shader objects from `seedBlob` into an immutable map and
	// serves them on demand via `pl_cache_params::get`. Workers get instant cache hits (zero
	// redundant D3DCompile) for shaders already in the shared cache while recording ONLY the
	// shader keys actually looked up or compiled by this job (`UsedSeedKeys()` +
	// `CollectShaderKeys(cache)`), preserving strict per-domain marker isolation and delta-only
	// adoption via `SaveDeltaBlob`.
	class SeedBackedPrivateCache
	{
	public:
		pl_cache cache = nullptr;

		explicit SeedBackedPrivateCache(const std::vector<uint8_t>& seedBlob)
		{
			if (!seedBlob.empty())
			{
				pl_cache_params cp = pl_cache_default_params;
				cp.max_object_size = kPlCacheObjectCapBytes;
				cp.max_total_size = kPlCacheTotalCapBytes;
				pl_cache temp = pl_cache_create(&cp);
				if (temp)
				{
					if (pl_cache_load(temp, seedBlob.data(), seedBlob.size()) >= 0)
					{
						pl_cache_iterate(temp, [](void* priv, pl_cache_obj obj)
						{
							if (!obj.data || obj.size == 0 || detail::IsMarkerPayload(obj.data, obj.size))
								return;
							SeedBackedPrivateCache* self = static_cast<SeedBackedPrivateCache*>(priv);
							const uint8_t* bytes = static_cast<const uint8_t*>(obj.data);
							self->seedObjects_[obj.key].assign(bytes, bytes + obj.size);
							self->seedKeys_.push_back(obj.key);
						}, this);
						std::sort(seedKeys_.begin(), seedKeys_.end());
						seedKeys_.erase(std::unique(seedKeys_.begin(), seedKeys_.end()), seedKeys_.end());
					}
					pl_cache_destroy(&temp);
				}
			}

			pl_cache_params p = pl_cache_default_params;
			p.max_object_size = kPlCacheObjectCapBytes;
			p.max_total_size = kPlCacheTotalCapBytes;
			if (!seedObjects_.empty())
			{
				p.get = &SeedBackedPrivateCache::GetFromSeed;
				p.priv = this;
			}
			cache = pl_cache_create(&p);
		}

		~SeedBackedPrivateCache()
		{
			// Destroy pl_cache BEFORE seedObjects_ so no callback can observe destroyed state.
			pl_cache_destroy(&cache);
		}

		SeedBackedPrivateCache(const SeedBackedPrivateCache&) = delete;
		SeedBackedPrivateCache& operator=(const SeedBackedPrivateCache&) = delete;

		const std::vector<uint64_t>& SeedKeys() const { return seedKeys_; }

		std::vector<uint64_t> UsedSeedKeys() const
		{
			std::lock_guard<std::mutex> lock(usedMutex_);
			std::vector<uint64_t> out = usedSeedKeys_;
			std::sort(out.begin(), out.end());
			out.erase(std::unique(out.begin(), out.end()), out.end());
			return out;
		}

		bool UsedAnyShader() const
		{
			if (CountShaderObjects(cache) > 0)
				return true;
			std::lock_guard<std::mutex> lock(usedMutex_);
			return !usedSeedKeys_.empty();
		}

	private:
		static void FreeSeedCopy(void* data)
		{
			delete[] static_cast<uint8_t*>(data);
		}

		static pl_cache_obj GetFromSeed(void* priv, uint64_t key)
		{
			pl_cache_obj obj{};
			if (!priv)
				return obj;
			SeedBackedPrivateCache* self = static_cast<SeedBackedPrivateCache*>(priv);
			const auto it = self->seedObjects_.find(key);
			if (it == self->seedObjects_.end() || it->second.empty())
				return obj;
			const size_t size = it->second.size();
			uint8_t* copy = new (std::nothrow) uint8_t[size];
			if (!copy)
				return obj;
			std::memcpy(copy, it->second.data(), size);
			{
				std::lock_guard<std::mutex> lock(self->usedMutex_);
				self->usedSeedKeys_.push_back(key);
			}
			obj.key = key;
			obj.data = copy;
			obj.size = size;
			obj.free = &SeedBackedPrivateCache::FreeSeedCopy;
			return obj;
		}

		std::unordered_map<uint64_t, std::vector<uint8_t>> seedObjects_;
		std::vector<uint64_t> seedKeys_;
		mutable std::mutex usedMutex_;
		std::vector<uint64_t> usedSeedKeys_;
	};

	// Read-only check: true iff `cache` holds a valid marker for (domain, buildId, persistentContractKey)
	// AND every shader key listed by that marker is still present in `cache`.
	inline bool IsSatisfied(
		pl_cache cache,
		const char* domain,
		const std::string& persistentContractKey,
		const char* buildId = VpBuildIdentity::Id())
	{
		if (!cache)
			return false;
		const uint64_t markerKey = MarkerKey(domain, persistentContractKey, buildId);
		if (markerKey == 0)
			return false;
		struct Scan
		{
			uint64_t targetKey = 0;
			std::vector<uint64_t> presentKeys;
			std::vector<uint8_t> markerPayload;
		} scan;
		scan.targetKey = markerKey;
		pl_cache_iterate(cache, [](void* priv, pl_cache_obj obj)
		{
			Scan* s = static_cast<Scan*>(priv);
			if (obj.key == s->targetKey && detail::IsMarkerPayload(obj.data, obj.size))
			{
				const uint8_t* bytes = static_cast<const uint8_t*>(obj.data);
				s->markerPayload.assign(bytes, bytes + obj.size);
				return;
			}
			if (!detail::IsMarkerPayload(obj.data, obj.size))
				s->presentKeys.push_back(obj.key);
		}, &scan);
		if (scan.markerPayload.size() < kHeaderBytes)
			return false;
		const uint64_t magic = detail::ReadU64(scan.markerPayload.data() + 0);
		const uint32_t version = detail::ReadU32(scan.markerPayload.data() + 8);
		const uint32_t keyCount = detail::ReadU32(scan.markerPayload.data() + 12);
		const uint64_t contractHash = detail::ReadU64(scan.markerPayload.data() + 16);
		const uint64_t buildHash = detail::ReadU64(scan.markerPayload.data() + 24);
		if (magic != kMagic || version != kVersion || keyCount == 0 || static_cast<size_t>(keyCount) > kMaxPayloadKeys)
			return false;
		if (scan.markerPayload.size() != kHeaderBytes + static_cast<size_t>(keyCount) * sizeof(uint64_t))
			return false;
		if (contractHash != detail::HashTag(domain, persistentContractKey.c_str()))
			return false;
		if (buildHash != detail::HashTag("build", buildId))
			return false;
		std::sort(scan.presentKeys.begin(), scan.presentKeys.end());
		for (uint32_t i = 0; i < keyCount; ++i)
		{
			const uint64_t req = detail::ReadU64(scan.markerPayload.data() + kHeaderBytes + i * sizeof(uint64_t));
			if (!std::binary_search(scan.presentKeys.begin(), scan.presentKeys.end(), req))
				return false;
		}
		return true;
	}

	// Serializes only objects in `privCache` that were NOT already present in `seedKeys`,
	// plus `markerKey` (if non-zero), into `outBlob`. When `seedKeys` is empty, saves
	// `privCache` directly without extra copies.
	inline void SaveDeltaBlob(
		pl_cache privCache,
		const std::vector<uint64_t>& seedKeys,
		uint64_t markerKey,
		std::vector<uint8_t>& outBlob)
	{
		outBlob.clear();
		if (!privCache)
			return;
		if (seedKeys.empty())
		{
			const size_t required = pl_cache_save(privCache, nullptr, 0);
			if (required > 0)
			{
				outBlob.resize(required);
				const size_t written = pl_cache_save(privCache, outBlob.data(), outBlob.size());
				if (written != required)
					outBlob.clear();
			}
			return;
		}
		std::vector<uint64_t> sortedSeedStorage;
		const std::vector<uint64_t>* sortedSeeds = &seedKeys;
		if (!std::is_sorted(seedKeys.begin(), seedKeys.end()))
		{
			sortedSeedStorage = seedKeys;
			std::sort(sortedSeedStorage.begin(), sortedSeedStorage.end());
			sortedSeeds = &sortedSeedStorage;
		}
		struct Entry
		{
			uint64_t key = 0;
			std::vector<uint8_t> bytes;
		};
		struct Collector
		{
			const std::vector<uint64_t>* seedKeys = nullptr;
			uint64_t markerKey = 0;
			std::vector<Entry> entries;
		} col{ sortedSeeds, markerKey, {} };
		pl_cache_iterate(privCache, [](void* priv, pl_cache_obj obj)
		{
			Collector* c = static_cast<Collector*>(priv);
			if (!obj.data || obj.size == 0)
				return;
			const bool isNewMarker = (c->markerKey != 0 && obj.key == c->markerKey);
			const bool isOtherMarker = !isNewMarker && detail::IsMarkerPayload(obj.data, obj.size);
			if (isOtherMarker)
				return;
			if (!isNewMarker && std::binary_search(c->seedKeys->begin(), c->seedKeys->end(), obj.key))
				return;
			const uint8_t* p = static_cast<const uint8_t*>(obj.data);
			c->entries.push_back(Entry{ obj.key, std::vector<uint8_t>(p, p + obj.size) });
		}, &col);
		if (col.entries.empty())
			return;
		pl_cache_params cp = pl_cache_default_params;
		cp.max_object_size = kPlCacheObjectCapBytes;
		cp.max_total_size = kPlCacheTotalCapBytes;
		pl_cache delta = pl_cache_create(&cp);
		if (!delta)
			return;
		for (Entry& e : col.entries)
		{
			pl_cache_obj obj{};
			obj.key = e.key;
			obj.data = e.bytes.data();
			obj.size = e.bytes.size();
			obj.free = nullptr;
			pl_cache_try_set(delta, &obj);
		}
		const size_t required = pl_cache_save(delta, nullptr, 0);
		if (required > 0)
		{
			outBlob.resize(required);
			const size_t written = pl_cache_save(delta, outBlob.data(), outBlob.size());
			if (written != required)
				outBlob.clear();
		}
		pl_cache_destroy(&delta);
	}
}
