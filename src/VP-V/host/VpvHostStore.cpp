// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// =========================================================================
// VpvHostStore.cpp — Authoritative Host Singleton, TLS & Bridge Storage TU
// =========================================================================
// Purpose:
//   Single authoritative storage translation unit for all process-wide and
//   thread-local VP-V renderer host tables:
//     - VpvHostBridgeStore::LvrHooks()        (Bill static hook table)
//     - VpvHostStore::ImplMap()               (Bill Impl* -> shared_ptr<ImplState>)
//     - VpvHostStore::RendererMap()           (Bill LVR*  -> unique_ptr<RendererState>)
//     - VpvHostStore::StoreMutex()            (leaf mutex guarding maps & config sets)
//     - VpvHostStore::ThreadSettings()        (thread_local settings staging)
//     - VpvHostStore::UnattachedBuildConfigSet() & LatestRuleLookupStorage()
//     - VpvHostInternal shared shader / cache / pathway utilities
//     - VpvHostAccess hook registration, test settings dumps & SceneTestHost seams
//
// Ownership & Lifetime:
//   - Moving these statics out of VpvHostState.h into ONE compiled .cpp TU
//     eliminates multi-TU singleton / TLS split-brain across all LvrHost*.cpp
//     slices (Phases 1-5).
//   - ImplMap() owns std::shared_ptr<ImplState> so cross-thread callers using
//     FindImplShared() keep ImplState alive across concurrent teardown.
//   - RendererMap() owns std::unique_ptr<RendererState>; destroyed strictly
//     outside StoreMutex() in DestroyRenderer().
//
// Thread-Affinity & Lock-Ordering Contract:
//   - StoreMutex() is strictly a LEAF lock:
//       * NEVER invoke ImplState / RendererState destructors while holding it.
//       * NEVER invoke blocking or callback-heavy code while holding it.
//       * EraseImplSlot() and DestroyRenderer() move the smart pointer out under
//         StoreMutex(), release the lock, and let the caller destroy outside.
//   - ThreadSettings() is thread_local: accessed only on the owning UI/Config,
//     VideoState, Render, or Test thread (zero cross-thread sharing).
//   - LvrHooks() is written once at renderer DLL load (RegisterLvrStaticHooks)
//     and read-only thereafter from any thread.
//
// TU Membership:
//   - Compiled STRICTLY into renderer DLLs (VPRenderer.dll / VPRendererBeta.dll)
//     via src/VP-V/build/VpvRendererCommon.items.props.
//   - NEVER compiled into VideoProcessor-Lib.lib (prevents EXE <-> DLL static
//     library split-brain).
// =========================================================================

#include <pch.h>

#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/host/VpvSceneTestHost.h>
#include <VP-V/modules/control/config/VpvSettingsDump.h>

#include <atomic>
#include <fstream>
#include <map>

// =========================================================================
// 1. VpvHostBridgeStore — One-Time Static Bill Hook Table
// =========================================================================

namespace VpvHostBridgeStore
{
	// Thread affinity: Written once at DLL load by LvrHostThunk.inl; read-only thereafter.
	Vpv::LvrStaticHooks& LvrHooks() noexcept
	{
		static Vpv::LvrStaticHooks hooks{};
		return hooks;
	}
}

// =========================================================================
// 2. VpvHostStore — Authoritative Maps, Leaf Mutex & Thread-Local Staging
// =========================================================================

namespace VpvHostStore
{
	// Thread affinity: Per-thread TLS (UI/Config, VideoState, Render, or Test thread).
	ThreadSettingsStaging& ThreadSettings()
	{
		static thread_local ThreadSettingsStaging s;
		return s;
	}

	// Thread affinity: Cross-thread leaf mutex (NEVER hold across destructors).
	std::mutex& StoreMutex()
	{
		static std::mutex m;
		return m;
	}

	// Thread affinity: Lock-free cross-thread monotonic ID generator for RendererState / ImplState.
	uint64_t NextHostInstanceId() noexcept
	{
		static std::atomic<uint64_t> next{ 1 };
		return next.fetch_add(1, std::memory_order_relaxed);
	}

	// Thread affinity: Cross-thread mutex-guarded (StoreMutex).
	DisplayRuleExpression::ValueLookup& LatestRuleLookupStorage()
	{
		static DisplayRuleExpression::ValueLookup lookup;
		return lookup;
	}

	void SetLatestRuleLookup(const DisplayRuleExpression::ValueLookup& lookup) noexcept
	{
		try
		{
			std::lock_guard<std::mutex> lock(StoreMutex());
			LatestRuleLookupStorage() = lookup;
		}
		catch (...)
		{
		}
	}

	DisplayRuleExpression::ValueLookup LatestRuleLookup() noexcept
	{
		try
		{
			std::lock_guard<std::mutex> lock(StoreMutex());
			return LatestRuleLookupStorage();
		}
		catch (...)
		{
			return DisplayRuleExpression::ValueLookup();
		}
	}

	// Thread affinity: Cross-thread mutex-guarded (StoreMutex).
	std::set<const ConfigFile*>& UnattachedBuildConfigSet()
	{
		static std::set<const ConfigFile*> configs;
		return configs;
	}

	void RegisterUnattachedBuildConfig(const ConfigFile* cfg)
	{
		if (!cfg)
			return;
		std::lock_guard<std::mutex> lock(StoreMutex());
		UnattachedBuildConfigSet().insert(cfg);
	}

	void UnregisterUnattachedBuildConfig(const ConfigFile* cfg) noexcept
	{
		if (!cfg)
			return;
		try
		{
			std::lock_guard<std::mutex> lock(StoreMutex());
			UnattachedBuildConfigSet().erase(cfg);
		}
		catch (...)
		{
		}
	}

	bool IsUnattachedBuildConfig(const ConfigFile* cfg) noexcept
	{
		if (!cfg)
			return false;
		try
		{
			std::lock_guard<std::mutex> lock(StoreMutex());
			return UnattachedBuildConfigSet().count(cfg) != 0;
		}
		catch (...)
		{
			return false;
		}
	}

	// Thread affinity: Cross-thread mutex-guarded (StoreMutex).
	std::unordered_map<const void*, std::shared_ptr<VpvHostAccess::ImplState>>& ImplMap()
	{
		static std::unordered_map<
			const void*,
			std::shared_ptr<VpvHostAccess::ImplState>> map;
		return map;
	}

	// Thread affinity: Cross-thread mutex-guarded (StoreMutex).
	std::unordered_map<const LibplaceboVideoRenderer*, std::unique_ptr<VpvHostAccess::RendererState>>& RendererMap()
	{
		static std::unordered_map<
			const LibplaceboVideoRenderer*,
			std::unique_ptr<VpvHostAccess::RendererState>> map;
		return map;
	}

	VpvHostAccess::ImplState& ImplOf(void* billImpl)
	{
		std::lock_guard<std::mutex> lock(StoreMutex());
		auto& slot = ImplMap()[static_cast<const void*>(billImpl)];
		if (!slot)
		{
			const auto& hooks = VpvHostBridgeStore::LvrHooks();
			if (!hooks.buildHostBridge)
				throw std::runtime_error("VpvHostBridge factory was not registered");
			slot.reset(new VpvHostAccess::ImplState(hooks.buildHostBridge(billImpl)));
		}
		return *slot;
	}

	VpvHostAccess::ImplState* FindImpl(const void* billImpl)
	{
		if (!billImpl)
			return nullptr;
		std::lock_guard<std::mutex> lock(StoreMutex());
		const auto it = ImplMap().find(billImpl);
		return it != ImplMap().end() ? it->second.get() : nullptr;
	}

	std::shared_ptr<VpvHostAccess::ImplState> FindImplShared(const void* billImpl)
	{
		if (!billImpl)
			return nullptr;
		std::lock_guard<std::mutex> lock(StoreMutex());
		const auto it = ImplMap().find(billImpl);
		return it != ImplMap().end() ? it->second : nullptr;
	}

	std::shared_ptr<VpvHostAccess::ImplState> EraseImplSlot(const void* billImpl) noexcept
	{
		std::shared_ptr<VpvHostAccess::ImplState> doomed;
		if (!billImpl)
			return doomed;
		try
		{
			std::lock_guard<std::mutex> lock(StoreMutex());
			const auto it = ImplMap().find(billImpl);
			if (it != ImplMap().end())
			{
				doomed = std::move(it->second);
				ImplMap().erase(it);
			}
		}
		catch (...)
		{
		}
		return doomed;
	}

	VpvHostAccess::RendererState& RendererOf(LibplaceboVideoRenderer& billRenderer)
	{
		std::lock_guard<std::mutex> lock(StoreMutex());
		auto& slot = RendererMap()[&billRenderer];
		if (!slot)
			slot.reset(new VpvHostAccess::RendererState(billRenderer));
		return *slot;
	}

	VpvHostAccess::RendererState* FindRenderer(const LibplaceboVideoRenderer* billRenderer)
	{
		if (!billRenderer)
			return nullptr;
		std::lock_guard<std::mutex> lock(StoreMutex());
		const auto it = RendererMap().find(billRenderer);
		return it != RendererMap().end() ? it->second.get() : nullptr;
	}

	bool HasRendererState(const LibplaceboVideoRenderer* billRenderer)
	{
		return FindRenderer(billRenderer) != nullptr;
	}

	void DestroyRenderer(const LibplaceboVideoRenderer* billRenderer) noexcept
	{
		if (!billRenderer)
			return;
		std::unique_ptr<VpvHostAccess::RendererState> doomed;
		DisplayRuleExpression::ValueLookup doomedLookup;
		try
		{
			std::lock_guard<std::mutex> lock(StoreMutex());
			const auto it = RendererMap().find(billRenderer);
			if (it != RendererMap().end())
			{
				doomed = std::move(it->second);
				RendererMap().erase(it);
			}
			if (RendererMap().empty())
				doomedLookup = std::move(LatestRuleLookupStorage());
		}
		catch (...)
		{
		}
		// Destroy outside StoreMutex so ~RendererState() / COM VideoState refs cannot deadlock on StoreMutex.
		doomedLookup = DisplayRuleExpression::ValueLookup();
		doomed.reset();
	}
}

// =========================================================================
// 3. VpvHostInternal — Shared Shader Loader, Test Cache & Pathway Helpers
// =========================================================================

namespace
{
	// Matches Bill's MAX_USER_SHADER_BYTES (src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp:251).
	constexpr size_t kMaxUserShaderBytes = 4u * 1024u * 1024u;

	// Matches Bill's MAX_SHADER_CACHE_FILE_SIZE (256 MiB, LibplaceboVideoRenderer.cpp:649).
	constexpr size_t kMaxTestShaderCacheBytes = 256u * 1024u * 1024u;

	std::wstring DecodeShaderPathToWide(const std::string& path)
	{
		if (path.empty())
			return std::wstring();
		int req = MultiByteToWideChar(
			CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), static_cast<int>(path.size()), nullptr, 0);
		UINT cp = CP_UTF8;
		DWORD flags = MB_ERR_INVALID_CHARS;
		if (req <= 0)
		{
			cp = CP_ACP;
			flags = 0;
			req = MultiByteToWideChar(CP_ACP, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
		}
		if (req <= 0)
			return std::wstring(path.begin(), path.end());
		std::wstring wide(static_cast<size_t>(req), L'\0');
		MultiByteToWideChar(cp, flags, path.data(), static_cast<int>(path.size()), &wide[0], req);
		return wide;
	}

	std::string EncodeWidePathToUtf8(const std::wstring& wide)
	{
		if (wide.empty())
			return std::string();
		const int req = WideCharToMultiByte(
			CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
		if (req <= 0)
			return std::string();
		std::string out(static_cast<size_t>(req), '\0');
		WideCharToMultiByte(
			CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), &out[0], req, nullptr, nullptr);
		return out;
	}

	bool ReadShaderBytesWide(const std::wstring& widePath, std::string& source, std::string& reason)
	{
		source.clear();
		const HANDLE hFile = CreateFileW(
			widePath.c_str(), GENERIC_READ,
			FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
		{
			reason = "cannot open shader file";
			return false;
		}
		LARGE_INTEGER fileSize{};
		if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 ||
			static_cast<uint64_t>(fileSize.QuadPart) > kMaxUserShaderBytes)
		{
			CloseHandle(hFile);
			reason = "shader file is empty or exceeds 4 MiB";
			return false;
		}
		source.resize(static_cast<size_t>(fileSize.QuadPart));
		size_t offset = 0;
		while (offset < source.size())
		{
			DWORD got = 0;
			const DWORD want = static_cast<DWORD>(source.size() - offset);
			if (!ReadFile(hFile, &source[offset], want, &got, nullptr) || got == 0)
			{
				CloseHandle(hFile);
				source.clear();
				reason = "cannot read shader file";
				return false;
			}
			offset += got;
		}
		CloseHandle(hFile);
		return true;
	}

	bool ReadShaderFromAnchorPath(
		const std::string& filename,
		const std::string& anchorPath,
		std::string& source,
		std::string& resolvedPath,
		std::string& reason)
	{
		source.clear();
		resolvedPath.clear();
		reason.clear();
		if (!MadVRShaderLoader::ResolveShaderFilename(
			filename, anchorPath, resolvedPath, reason))
			return false;
		return ReadShaderBytesWide(DecodeShaderPathToWide(resolvedPath), source, reason);
	}

	bool ResolveTestShaderCachePaths(std::wstring& rootDir, std::wstring& subDir, std::wstring& filePath)
	{
		if (!VpDiagnostics::TestFolderOverride(VpDiagnostics::TestFolder::ShaderCache, rootDir))
			return false;
		while (!rootDir.empty() && (rootDir.back() == L'\\' || rootDir.back() == L'/'))
			rootDir.pop_back();
		if (rootDir.empty())
			return false;
#if defined(VP_LIBPLACEBO_BETA)
		subDir = rootDir + L"\\vprenderer-beta";
#else
		subDir = rootDir + L"\\vprenderer";
#endif
		filePath = subDir + L"\\VideoProcessorShaderCache.bin";
		return true;
	}

	void EnsureDirectoryTreeW(const std::wstring& dir)
	{
		if (dir.empty())
			return;
		size_t pos = 0;
		if (dir.size() >= 2 && dir[1] == L':')
		{
			pos = 2;
			while (pos < dir.size() && (dir[pos] == L'\\' || dir[pos] == L'/'))
				++pos;
		}
		else if (dir.size() >= 2 && (dir[0] == L'\\' || dir[0] == L'/') && (dir[1] == L'\\' || dir[1] == L'/'))
		{
			// Skip UNC \\server\share prefix
			pos = 2;
			for (int part = 0; part < 2 && pos < dir.size(); ++part)
			{
				while (pos < dir.size() && dir[pos] != L'\\' && dir[pos] != L'/')
					++pos;
				while (pos < dir.size() && (dir[pos] == L'\\' || dir[pos] == L'/'))
					++pos;
			}
		}
		while (pos < dir.size())
		{
			const size_t sep = dir.find_first_of(L"\\/", pos);
			const std::wstring prefix = (sep == std::wstring::npos) ? dir : dir.substr(0, sep);
			if (!prefix.empty())
				CreateDirectoryW(prefix.c_str(), nullptr);
			if (sep == std::wstring::npos)
				break;
			pos = sep + 1;
			while (pos < dir.size() && (dir[pos] == L'\\' || dir[pos] == L'/'))
				++pos;
		}
	}

	// Private storage for scene test host harnesses (guarded by VpvHostStore::StoreMutex).
	std::map<const void*, std::shared_ptr<VpvSceneTestHost>>& SceneTestHosts()
	{
		static std::map<const void*, std::shared_ptr<VpvSceneTestHost>> hosts;
		return hosts;
	}

	struct VpvSavedS3RenderParamsSlot
	{
		VpvHostAccess::ImplState* host = nullptr;
		pl_render_params* target = nullptr;
		pl_render_params saved{};
		bool active = false;
	};

	std::mutex& VpvSavedS3RenderParamsMutex()
	{
		static std::mutex m;
		return m;
	}

	std::vector<VpvSavedS3RenderParamsSlot>& VpvSavedS3RenderParamsTable()
	{
		static std::vector<VpvSavedS3RenderParamsSlot> table;
		return table;
	}
}

namespace VpvHostInternal
{
	void SaveS3RenderParams(
		VpvHostAccess::ImplState* host,
		pl_render_params* target,
		const pl_render_params& original)
	{
		pl_render_params clean = original;
		clean.hooks = nullptr;
		clean.num_hooks = 0;
		clean.info_callback = nullptr;
		clean.info_priv = nullptr;
		std::lock_guard<std::mutex> lock(VpvSavedS3RenderParamsMutex());
		auto& table = VpvSavedS3RenderParamsTable();
		for (auto& slot : table)
		{
			if (slot.host == host)
			{
				slot.target = target;
				slot.saved = clean;
				slot.active = true;
				return;
			}
		}
		VpvSavedS3RenderParamsSlot entry;
		entry.host = host;
		entry.target = target;
		entry.saved = clean;
		entry.active = true;
		table.push_back(entry);
	}

	void RestoreS3RenderParams(VpvHostAccess::ImplState* host) noexcept
	{
		try
		{
			std::lock_guard<std::mutex> lock(VpvSavedS3RenderParamsMutex());
			auto& table = VpvSavedS3RenderParamsTable();
			for (auto& slot : table)
			{
				if (slot.host == host && slot.active)
				{
					if (slot.target)
						*slot.target = slot.saved;
					slot.target = nullptr;
					slot.active = false;
					return;
				}
			}
		}
		catch (...)
		{
		}
	}

	void EraseS3RenderParams(VpvHostAccess::ImplState* host) noexcept
	{
		if (!host)
			return;
		try
		{
			std::lock_guard<std::mutex> lock(VpvSavedS3RenderParamsMutex());
			auto& table = VpvSavedS3RenderParamsTable();
			for (auto it = table.begin(); it != table.end();)
			{
				if (it->host == host)
					it = table.erase(it);
				else
					++it;
			}
		}
		catch (...)
		{
		}
	}
	bool ReadUserShader(
		const std::string& filename,
		std::string& source,
		std::string& resolvedPath,
		std::string& reason)
	{
		std::string testShaderDir;
		if (VpDiagnostics::TestFolderOverride(VpDiagnostics::TestFolder::Shaders, testShaderDir))
			return ReadShaderFromAnchorPath(filename, testShaderDir + "\\vp_test.exe", source, resolvedPath, reason);
		const auto fn = VpvHostBridgeStore::LvrHooks().readUserShader;
		if (fn && fn(filename, source, resolvedPath, reason))
			return true;
		if (!fn)
		{
			source.clear();
			resolvedPath.clear();
			reason = "user shader reader not registered";
		}
		// RC7: when VP_TEST_SHADER_DIR is unset and the host exe-relative lookup misses (e.g. test host
		// running out of VS testhost directory), fall back to <dll_dir>\shaders\<filename> (and its parent).
		HMODULE selfMod = nullptr;
		if (GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&ReadUserShader),
				&selfMod) &&
			selfMod != nullptr)
		{
			std::vector<wchar_t> dllPathBuf(MAX_PATH, L'\0');
			DWORD len = 0;
			while (dllPathBuf.size() <= 32768u)
			{
				len = GetModuleFileNameW(selfMod, dllPathBuf.data(), static_cast<DWORD>(dllPathBuf.size()));
				if (len == 0 || len < dllPathBuf.size() - 1u)
					break;
				dllPathBuf.resize(dllPathBuf.size() * 2u, L'\0');
			}
			if (len > 0 && len < dllPathBuf.size() - 1u)
			{
				const std::wstring dllFileW(dllPathBuf.data(), len);
				wchar_t shortDll[MAX_PATH * 4] = {};
				const DWORD shortLen = GetShortPathNameW(dllFileW.c_str(), shortDll, ARRAYSIZE(shortDll));
				BOOL usedDefault = FALSE;
				const std::wstring& anchorSourceW = (shortLen > 0 && shortLen < ARRAYSIZE(shortDll))
					? std::wstring(shortDll, shortLen) : dllFileW;
				const int acpLen = WideCharToMultiByte(
					CP_ACP, WC_NO_BEST_FIT_CHARS, anchorSourceW.data(), static_cast<int>(anchorSourceW.size()),
					nullptr, 0, nullptr, &usedDefault);
				std::string dllFile;
				if (acpLen > 0 && !usedDefault)
				{
					dllFile.resize(static_cast<size_t>(acpLen), '\0');
					WideCharToMultiByte(
						CP_ACP, WC_NO_BEST_FIT_CHARS, anchorSourceW.data(), static_cast<int>(anchorSourceW.size()),
						&dllFile[0], acpLen, nullptr, &usedDefault);
				}
				else
				{
					dllFile = EncodeWidePathToUtf8(dllFileW);
				}
				std::string fallbackSource;
				std::string fallbackResolved;
				std::string fallbackReason;
				if (ReadShaderFromAnchorPath(filename, dllFile, fallbackSource, fallbackResolved, fallbackReason))
				{
					source = std::move(fallbackSource);
					resolvedPath = std::move(fallbackResolved);
					reason.clear();
					return true;
				}
				const size_t sep = dllFile.find_last_of("\\/");
				if (sep != std::string::npos && sep > 0 &&
					ReadShaderFromAnchorPath(filename, dllFile.substr(0, sep), fallbackSource, fallbackResolved, fallbackReason))
				{
					source = std::move(fallbackSource);
					resolvedPath = std::move(fallbackResolved);
					reason.clear();
					return true;
				}
			}
		}
		return false;
	}

	uint64_t AlphaSourceFormatKey(const VideoState& state)
	{
		const auto fn = VpvHostBridgeStore::LvrHooks().alphaSourceFormatKey;
		return fn ? fn(state) : 0;
	}

	// RC1: honour VP_TEST_SHADER_CACHE_DIR on VP-V pathway once Bill has created s.cache.
	// Resets Bill's exe-relative load first so test runs stay isolated to the override folder.
	void LoadTestShaderCacheOverrideOnce(VpvHostAccess::ImplState& s)
	{
		if (s.testShaderCacheLoaded || !s.shaderCacheEnabled || !s.cache)
			return;
		if (s.pipelineSlots.OriginalPathway() || s.unattachedOriginalLock.load(std::memory_order_acquire))
			return;
		if (s.shaderCompile.WindowOpen())
			return;
		std::wstring rootDir, subDir, cachePath;
		if (!ResolveTestShaderCachePaths(rootDir, subDir, cachePath))
			return;
		s.testShaderCacheLoaded = true;
		pl_cache_reset(s.cache);
		std::ifstream input(cachePath.c_str(), std::ios::binary | std::ios::ate);
		if (!input.is_open())
		{
			const DWORD openErr = GetLastError();
			if (GetFileAttributesW(cachePath.c_str()) != INVALID_FILE_ATTRIBUTES)
				DebugLog::Log("VP-V test shader cache ignored: cannot open existing file (%lu)", openErr);
			return;
		}
		const std::streamoff length = input.tellg();
		if (length <= 0 || static_cast<uint64_t>(length) > kMaxTestShaderCacheBytes)
		{
			input.close();
			DeleteFileW(cachePath.c_str());
			DebugLog::Log("VP-V test shader cache ignored and removed: invalid size %lld bytes", static_cast<long long>(length));
			return;
		}
		std::vector<uint8_t> data(static_cast<size_t>(length));
		input.seekg(0, std::ios::beg);
		if (!input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())))
		{
			input.close();
			DeleteFileW(cachePath.c_str());
			DebugLog::Log("VP-V test shader cache ignored and removed: read failed");
			return;
		}
		input.close();
		const int loaded = pl_cache_load(s.cache, data.data(), data.size());
		if (loaded < 0)
		{
			pl_cache_reset(s.cache);
			DeleteFileW(cachePath.c_str());
			DebugLog::Log("VP-V test shader cache ignored and removed: corrupt or incompatible file");
			return;
		}
		DebugLog::Log("VP-V test shader cache loaded: %d objects, %zu bytes", loaded, data.size());
	}

	void SaveTestShaderCacheOverride(VpvHostAccess::ImplState& s)
	{
		if (!s.shaderCacheEnabled || !s.cache)
			return;
		if (s.pipelineSlots.OriginalPathway() || s.unattachedOriginalLock.load(std::memory_order_acquire))
			return;
		std::wstring rootDir, subDir, cachePath;
		if (!ResolveTestShaderCachePaths(rootDir, subDir, cachePath))
			return;
		// Always clear s.cache before returning (even on error returns) so Bill's SaveShaderCache()
		// immediately afterward sees 0 objects and never overwrites the non-test exe-relative cache.
		struct CacheResetGuard
		{
			pl_cache cache;
			~CacheResetGuard() { if (cache) pl_cache_reset(cache); }
		} resetGuard{ s.cache };
		if (pl_cache_objects(s.cache) <= 0)
			return;
		const size_t required = pl_cache_save(s.cache, nullptr, 0);
		if (required == 0 || required > kMaxTestShaderCacheBytes)
		{
			DebugLog::Log("VP-V test shader cache not saved: invalid size %zu bytes", required);
			return;
		}
		std::vector<uint8_t> data(required);
		const size_t written = pl_cache_save(s.cache, data.data(), data.size());
		if (written != required)
		{
			DebugLog::Log("VP-V test shader cache not saved: serialization failed (%zu of %zu bytes)", written, required);
			return;
		}
		EnsureDirectoryTreeW(subDir);
		static std::atomic<uint64_t> tmpSeq{ 0 };
		const std::wstring tmpPath = cachePath + L".tmp." +
			std::to_wstring(GetCurrentProcessId()) + L"." +
			std::to_wstring(GetCurrentThreadId()) + L"." +
			std::to_wstring(tmpSeq.fetch_add(1, std::memory_order_relaxed) + 1);
		const int savedObjectCount = pl_cache_objects(s.cache);
		{
			const HANDLE hTmp = CreateFileW(
				tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (hTmp == INVALID_HANDLE_VALUE)
			{
				const DWORD openErr = GetLastError();
				DebugLog::Log("VP-V test shader cache not saved: temp file create failed (%lu)", openErr);
				return;
			}
			size_t off = 0;
			bool writeOk = true;
			DWORD writeErr = ERROR_SUCCESS;
			while (off < data.size())
			{
				const size_t rem = data.size() - off;
				const DWORD chunk = rem > 0x40000000u ? 0x40000000u : static_cast<DWORD>(rem);
				DWORD wrote = 0;
				if (!WriteFile(hTmp, data.data() + off, chunk, &wrote, nullptr) || wrote != chunk)
				{
					writeOk = false;
					writeErr = GetLastError();
					break;
				}
				off += wrote;
			}
			if (writeOk && !FlushFileBuffers(hTmp))
			{
				writeOk = false;
				writeErr = GetLastError();
			}
			CloseHandle(hTmp);
			if (!writeOk)
			{
				DeleteFileW(tmpPath.c_str());
				DebugLog::Log("VP-V test shader cache not saved: temp file write/flush failed (%lu)", writeErr);
				return;
			}
		}
		if (!MoveFileExW(tmpPath.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			const DWORD moveErr = GetLastError();
			DeleteFileW(tmpPath.c_str());
			DebugLog::Log("VP-V test shader cache not saved: atomic replace failed (%lu)", moveErr);
			return;
		}
		DebugLog::Log("VP-V test shader cache saved: %d objects, %zu bytes", savedObjectCount, data.size());
	}

	bool RendererOriginalPathwayOver(const LibplaceboVideoRenderer& r, const void* implKey) noexcept
	{
		const VpvHostAccess::RendererState* rs = VpvHostStore::FindRenderer(&r);
		// CORE-9: only Vpv::Renderer owns a RendererState (created eagerly in its constructor). A plain
		// LibplaceboVideoRenderer has none and runs Bill's Original pathway, so every gated hook returns
		// before it could create one by address.
		if (!rs)
			return true;
		if (rs->m_unattachedOriginalLock.load(std::memory_order_acquire))
			return true;
		const std::shared_ptr<VpvHostAccess::ImplState> s = VpvHostStore::FindImplShared(implKey);
		return !s || s->unattachedOriginalLock.load(std::memory_order_acquire) || s->pipelineSlots.OriginalPathway();
	}
}

// =========================================================================
// 4. VpvHostAccess — Static Hook Registration, Pathway & Test Dump Seams
// =========================================================================

// Thread affinity: Module init (DLL load).
void VpvHostAccess::RegisterLvrStaticHooks(const Vpv::LvrStaticHooks& hooks) noexcept
{
	VpvHostBridgeStore::LvrHooks() = hooks;
}

// Thread affinity: Any thread (cross-thread mutex-guarded via VpvHostStore).
bool VpvHostAccess::IsRendererOriginalPathway(const LibplaceboVideoRenderer& r) noexcept
{
	return VpvHostInternal::RendererOriginalPathwayOver(r, r.m_impl.get());
}

// Thread affinity: Test thread.
bool VpvHostAccess::IsRendererOriginalPathwayForTest(const LibplaceboVideoRenderer& r, const void* implKey) noexcept
{
	return VpvHostInternal::RendererOriginalPathwayOver(r, implKey);
}

// Thread affinity: Test thread (operates strictly on calling thread's TLS staging).
bool VpvHostAccess::BeginTestSettingsLoad() noexcept
{
	auto& staging = VpvHostStore::ThreadSettings();
	const bool previous = staging.allowSettingsLoadInTest;
	staging.allowSettingsLoadInTest = true;
	return previous;
}

void VpvHostAccess::EndTestSettingsLoad(bool previous) noexcept
{
	auto& staging = VpvHostStore::ThreadSettings();
	staging.allowSettingsLoadInTest = previous;
	staging.hasLastLoaded = false;
	staging.customShaderParams.reset();
	staging.hasPreOverrideBillSettings = false;
}

std::string VpvHostAccess::GetStagedVpvFingerprint(bool includeLive)
{
	const auto& staging = VpvHostStore::ThreadSettings();
	return RendererSettingsHooks::Fingerprint(staging.lastLoaded, includeLive);
}

void VpvHostAccess::AppendStagedVpvSettingsDump(std::ostream& o)
{
	VpvDumpExtensionSettings(VpvHostStore::ThreadSettings().lastLoaded, o);
}

std::string VpvHostAccess::DescribeStagedVpvSettings(
	const std::string& motionFingerprint,
	const std::string& rule)
{
	const RendererSettingsExtension& ext = VpvHostStore::ThreadSettings().lastLoaded;
	const Dejudder::Settings m =
		MatcherSettingsFromProfile::MatcherSettings(ext, Dejudder::Settings());
	return VpvRendererSettings::Describe(ext, motionFingerprint, m, rule);
}

// =========================================================================
// 5. VpvHostAccess — SceneTestHost Registration & Diagnostic Seams
// =========================================================================

// Thread affinity: Test thread (cross-thread mutex-guarded via StoreMutex).
bool VpvHostAccess::RegisterSceneTestHost(const void* h, double sourceRateHz) noexcept
{
	try
	{
		if (!h)
			return false;
		std::shared_ptr<VpvSceneTestHost> dummies(new VpvSceneTestHost());
		// Custom deleter keeps dummies alive strictly longer than ImplState even if a
		// concurrent FindImplShared() holder outlives UnregisterSceneTestHost.
		std::shared_ptr<VpvSceneTestHost> keepAlive = dummies;
		std::shared_ptr<ImplState> impl(new ImplState(dummies->Bridge()),
			[keepAlive](ImplState* p) mutable
			{
				delete p;
				keepAlive.reset();
			});
		impl->pulldownFilmHz = sourceRateHz;
		{
			std::lock_guard<std::mutex> lock(VpvHostStore::StoreMutex());
			if (VpvHostStore::ImplMap().find(h) != VpvHostStore::ImplMap().end() ||
				SceneTestHosts().find(h) != SceneTestHosts().end())
				return false;
			const auto inserted = SceneTestHosts().emplace(h, std::move(dummies));
			try
			{
				VpvHostStore::ImplMap()[h] = std::move(impl);
			}
			catch (...)
			{
				dummies = std::move(inserted.first->second);
				SceneTestHosts().erase(inserted.first);
				throw;
			}
		}
		return true;
	}
	catch (...)
	{
		return false;
	}
}

bool VpvHostAccess::ReadSceneTestHost(const void* h, uint64_t& billSceneAnalyses, bool& u7UnknownFallbackEngaged) noexcept
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return false;
	billSceneAnalyses = s->vpv.sourceAnalysis.sceneDetector12.AnalysisCount();
	u7UnknownFallbackEngaged = s->fallbacks.Engaged("input.scene_cut_u7_unknown");
	return true;
}

const void* VpvHostAccess::PrepareSceneLiveHost(const void* h) noexcept
{
	ImplState* s = VpvHostStore::FindImpl(h);
	if (!s)
		return nullptr;
	try
	{
		s->frameAnalysis.Owner(s).Configure(false);
	}
	catch (...)
	{
		return nullptr;
	}
	return s;
}

bool VpvHostAccess::HasRendererStateForTest(const LibplaceboVideoRenderer& r) noexcept
{
	return VpvHostStore::HasRendererState(&r);
}

void VpvHostAccess::UnregisterSceneTestHost(const void* h) noexcept
{
	try
	{
		if (std::shared_ptr<ImplState> s = VpvHostStore::FindImplShared(h))
		{
			VpvHostInternal::ClearSceneSeamDemand(s->vpv.sourceAnalysis, s.get());
			s->frameAnalysis.Configure(false);
			if (s->gpuCreatedNotified || Vpv::Hub::ExtensionHub::Instance().HasHost(s.get()))
			{
				RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::GpuReleased, s.get());
				s->gpuCreatedNotified = false;
			}
		}
	}
	catch (...)
	{
	}
	VpvHostStore::DestroyImpl(h);
	std::shared_ptr<VpvSceneTestHost> doomedHost;
	try
	{
		std::lock_guard<std::mutex> lock(VpvHostStore::StoreMutex());
		const auto it = SceneTestHosts().find(h);
		if (it != SceneTestHosts().end())
		{
			doomedHost = std::move(it->second);
			SceneTestHosts().erase(it);
		}
	}
	catch (...)
	{
	}
	doomedHost.reset();
}
