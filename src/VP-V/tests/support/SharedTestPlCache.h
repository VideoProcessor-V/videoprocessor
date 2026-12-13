#pragma once
// Test-only shared libplacebo compiled-shader cache (pl_cache) helper.
// Caches ONLY compiled shader binaries (SPIR-V / HLSL / DXBC managed by pl_cache),
// strictly keyed by PL_API_VER + software/WARP flag + DXGI adapter LUID +
// Vendor/Device/SubSys/Revision + D3D11 UMD driver version so WARP and hardware
// GPUs (e.g. RTX 3050 Ti) never collide. Never shares textures, pl_dispatch, or
// module state across tests, and detaches cleanly before pl_d3d11_destroy.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#endif

#include <libplacebo/config.h>
#include <libplacebo/cache.h>
#include <libplacebo/gpu.h>
#include <libplacebo/d3d11.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace vpv {
namespace tests {

struct AdapterCacheKey {
    uint32_t plApiVer;
    bool isSoftwareAdapter;
    uint32_t vendorId;
    uint32_t deviceId;
    uint32_t subSysId;
    uint32_t revision;
    int32_t luidHigh;
    uint32_t luidLow;
    uint64_t umdDriverVersion;

    AdapterCacheKey()
        : plApiVer(static_cast<uint32_t>(PL_API_VER)),
          isSoftwareAdapter(false),
          vendorId(0u),
          deviceId(0u),
          subSysId(0u),
          revision(0u),
          luidHigh(0),
          luidLow(0u),
          umdDriverVersion(0ull) {}

    bool operator==(const AdapterCacheKey& o) const noexcept {
        return plApiVer == o.plApiVer &&
               isSoftwareAdapter == o.isSoftwareAdapter &&
               vendorId == o.vendorId &&
               deviceId == o.deviceId &&
               subSysId == o.subSysId &&
               revision == o.revision &&
               luidHigh == o.luidHigh &&
               luidLow == o.luidLow &&
               umdDriverVersion == o.umdDriverVersion;
    }

    bool operator!=(const AdapterCacheKey& o) const noexcept {
        return !(*this == o);
    }

    bool operator<(const AdapterCacheKey& o) const noexcept {
        if (plApiVer != o.plApiVer) return plApiVer < o.plApiVer;
        if (isSoftwareAdapter != o.isSoftwareAdapter) return isSoftwareAdapter < o.isSoftwareAdapter;
        if (vendorId != o.vendorId) return vendorId < o.vendorId;
        if (deviceId != o.deviceId) return deviceId < o.deviceId;
        if (subSysId != o.subSysId) return subSysId < o.subSysId;
        if (revision != o.revision) return revision < o.revision;
        if (luidHigh != o.luidHigh) return luidHigh < o.luidHigh;
        if (luidLow != o.luidLow) return luidLow < o.luidLow;
        return umdDriverVersion < o.umdDriverVersion;
    }
};

inline std::string FormatAdapterCacheFilename(const AdapterCacheKey& key) {
    char buf[192];
    std::snprintf(
        buf,
        sizeof(buf),
        "vpv_pl_cache_api%u_%s_v%04x_d%04x_s%08x_r%02x_luid%08x_%08x_drv%016llx.bin",
        static_cast<unsigned>(key.plApiVer),
        key.isSoftwareAdapter ? "warp" : "hw",
        static_cast<unsigned>(key.vendorId),
        static_cast<unsigned>(key.deviceId),
        static_cast<unsigned>(key.subSysId),
        static_cast<unsigned>(key.revision),
        static_cast<unsigned>(static_cast<uint32_t>(key.luidHigh)),
        static_cast<unsigned>(key.luidLow),
        static_cast<unsigned long long>(key.umdDriverVersion));
    return std::string(buf);
}

#ifdef _WIN32
inline bool QueryAdapterCacheKey(ID3D11Device* device, bool plReportedSoftware, AdapterCacheKey* outKey) noexcept {
    if (!device || !outKey) {
        return false;
    }
    AdapterCacheKey key;
    key.plApiVer = static_cast<uint32_t>(PL_API_VER);

    IDXGIDevice* dxgiDevice = nullptr;
    HRESULT hr = device->QueryInterface(
        __uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice));
    if (FAILED(hr) || !dxgiDevice) {
        return false;
    }

    IDXGIAdapter* adapter = nullptr;
    hr = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(hr) || !adapter) {
        return false;
    }

    DXGI_ADAPTER_DESC desc;
    std::memset(&desc, 0, sizeof(desc));
    hr = adapter->GetDesc(&desc);
    if (FAILED(hr)) {
        adapter->Release();
        return false;
    }

    LARGE_INTEGER umdVer;
    umdVer.QuadPart = 0;
    HRESULT umdHr = adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umdVer);
    if (FAILED(umdHr)) {
        umdVer.QuadPart = 0;
    }

    UINT adapterFlags = 0u;
    IDXGIAdapter1* adapter1 = nullptr;
    if (SUCCEEDED(adapter->QueryInterface(
            __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter1))) &&
        adapter1) {
        DXGI_ADAPTER_DESC1 desc1;
        std::memset(&desc1, 0, sizeof(desc1));
        if (SUCCEEDED(adapter1->GetDesc1(&desc1))) {
            adapterFlags = desc1.Flags;
        }
        adapter1->Release();
    }
    adapter->Release();

    const bool isWarpIds = (desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu);
    const bool isSoftwareFlag = ((adapterFlags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u);

    key.isSoftwareAdapter = plReportedSoftware || isSoftwareFlag || isWarpIds;
    key.vendorId = static_cast<uint32_t>(desc.VendorId);
    key.deviceId = static_cast<uint32_t>(desc.DeviceId);
    key.subSysId = static_cast<uint32_t>(desc.SubSysId);
    key.revision = static_cast<uint32_t>(desc.Revision);
    key.luidHigh = static_cast<int32_t>(desc.AdapterLuid.HighPart);
    key.luidLow = static_cast<uint32_t>(desc.AdapterLuid.LowPart);
    key.umdDriverVersion = static_cast<uint64_t>(umdVer.QuadPart);
    *outKey = key;
    return true;
}
#endif

namespace detail {

inline int& ThreadOptOutDepth() noexcept {
    static thread_local int depth = 0;
    return depth;
}

inline bool IsDisabledByEnvironment() noexcept {
#ifdef _WIN32
    char* envVal = nullptr;
    size_t len = 0;
    if (_dupenv_s(&envVal, &len, "VPV_DISABLE_TEST_PL_CACHE") != 0 || !envVal) {
        return false;
    }
    const bool disabled = (envVal[0] != '\0' && envVal[0] != '0');
    std::free(envVal);
    return disabled;
#else
    const char* envVal = std::getenv("VPV_DISABLE_TEST_PL_CACHE");
    return envVal != nullptr && envVal[0] != '\0' && envVal[0] != '0';
#endif
}

inline std::string GetCacheBaseDirectory() {
#ifdef _WIN32
    char tempBuf[MAX_PATH + 1];
    std::memset(tempBuf, 0, sizeof(tempBuf));
    DWORD n = GetTempPathA(MAX_PATH, tempBuf);
    std::string dir = (n > 0 && n <= MAX_PATH) ? std::string(tempBuf, n) : std::string(".");
    if (!dir.empty() && dir[dir.size() - 1] != '\\' && dir[dir.size() - 1] != '/') {
        dir.push_back('\\');
    }
    dir += "vpv-test-pl-cache";
    CreateDirectoryA(dir.c_str(), nullptr);
    return dir;
#else
    return std::string("/tmp/vpv-test-pl-cache");
#endif
}

inline std::string JoinCachePath(const std::string& dir, const std::string& file) {
#ifdef _WIN32
    return dir + "\\" + file;
#else
    return dir + "/" + file;
#endif
}

}  // namespace detail

class ScopedSharedTestPlCacheOptOut {
public:
    ScopedSharedTestPlCacheOptOut() noexcept {
        ++detail::ThreadOptOutDepth();
    }
    ~ScopedSharedTestPlCacheOptOut() noexcept {
        --detail::ThreadOptOutDepth();
    }

private:
    ScopedSharedTestPlCacheOptOut(const ScopedSharedTestPlCacheOptOut&);
    ScopedSharedTestPlCacheOptOut& operator=(const ScopedSharedTestPlCacheOptOut&);
};

inline bool IsSharedTestPlCacheOptedOut() noexcept {
    return detail::ThreadOptOutDepth() > 0 || detail::IsDisabledByEnvironment();
}

inline pl_cache CreateIsolatedTestPlCache() noexcept {
    pl_cache_params params;
    std::memset(&params, 0, sizeof(params));
    // Intentionally leave params.log == nullptr so process-wide pl_cache never
    // retains a dangling pointer to a short-lived per-test pl_log instance.
    params.max_object_size = 32u * 1024u * 1024u;
    params.max_total_size = 256u * 1024u * 1024u;
    return pl_cache_create(&params);
}

inline bool SavePlCacheToDiskAtomic(const std::string& targetPath, pl_cache cache) noexcept {
    if (!cache || targetPath.empty()) {
        return false;
    }
    const size_t needed = pl_cache_save(cache, nullptr, 0);
    if (needed == 0) {
        return true;
    }
    std::vector<uint8_t> bytes(needed);
    const size_t written = pl_cache_save(cache, bytes.data(), bytes.size());
    if (written == 0 || written > bytes.size()) {
        return false;
    }

    static uint32_t sSeq = 0u;
    ++sSeq;
#ifdef _WIN32
    char suffix[64];
    std::snprintf(
        suffix,
        sizeof(suffix),
        ".tmp.%lu.%u",
        static_cast<unsigned long>(GetCurrentProcessId()),
        static_cast<unsigned>(sSeq));
    const std::string tmpPath = targetPath + std::string(suffix);
    HANDLE hFile = CreateFileA(
        tmpPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD dwWritten = 0;
    const BOOL writeOk = WriteFile(
        hFile,
        bytes.data(),
        static_cast<DWORD>(written),
        &dwWritten,
        nullptr);
    CloseHandle(hFile);
    if (!writeOk || static_cast<size_t>(dwWritten) != written) {
        DeleteFileA(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExA(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmpPath.c_str());
        return false;
    }
    return true;
#else
    const std::string tmpPath = targetPath + ".tmp";
    std::FILE* fp = std::fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        return false;
    }
    const size_t n = std::fwrite(bytes.data(), 1, written, fp);
    std::fclose(fp);
    if (n != written) {
        std::remove(tmpPath.c_str());
        return false;
    }
    return std::rename(tmpPath.c_str(), targetPath.c_str()) == 0;
#endif
}

inline int LoadPlCacheFromDisk(const std::string& sourcePath, pl_cache cache) noexcept {
    if (!cache || sourcePath.empty()) {
        return 0;
    }
#ifdef _WIN32
    HANDLE hFile = CreateFileA(
        sourcePath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return 0;
    }
    LARGE_INTEGER liSize;
    liSize.QuadPart = 0;
    if (!GetFileSizeEx(hFile, &liSize) || liSize.QuadPart <= 0 ||
        liSize.QuadPart > 256LL * 1024LL * 1024LL) {
        CloseHandle(hFile);
        return 0;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(liSize.QuadPart));
    DWORD dwRead = 0;
    const BOOL ok = ReadFile(
        hFile,
        bytes.data(),
        static_cast<DWORD>(bytes.size()),
        &dwRead,
        nullptr);
    CloseHandle(hFile);
    if (!ok || static_cast<size_t>(dwRead) != bytes.size()) {
        return 0;
    }
    return pl_cache_load(cache, bytes.data(), bytes.size());
#else
    std::FILE* fp = std::fopen(sourcePath.c_str(), "rb");
    if (!fp) {
        return 0;
    }
    if (std::fseek(fp, 0, SEEK_END) != 0) {
        std::fclose(fp);
        return 0;
    }
    const long fileLen = std::ftell(fp);
    if (fileLen <= 0 || fileLen > 256L * 1024L * 1024L) {
        std::fclose(fp);
        return 0;
    }
    if (std::fseek(fp, 0, SEEK_SET) != 0) {
        std::fclose(fp);
        return 0;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(fileLen));
    const size_t readBytes = std::fread(bytes.data(), 1, bytes.size(), fp);
    std::fclose(fp);
    if (readBytes != bytes.size()) {
        return 0;
    }
    return pl_cache_load(cache, bytes.data(), bytes.size());
#endif
}

namespace detail {

struct SharedCacheEntry {
    pl_cache cache;
    std::string diskPath;
    int lastSavedObjects;
    size_t lastSavedBytes;

    SharedCacheEntry()
        : cache(nullptr), diskPath(), lastSavedObjects(0), lastSavedBytes(0u) {}
};

class SharedPlCacheRegistry {
public:
    SharedPlCacheRegistry() = default;

    ~SharedPlCacheRegistry() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::map<AdapterCacheKey, SharedCacheEntry>::iterator it = entries_.begin();
             it != entries_.end();
             ++it) {
            SharedCacheEntry& e = it->second;
            if (e.cache) {
                FlushEntryLocked(&e);
                pl_cache_destroy(&e.cache);
            }
        }
        entries_.clear();
        attachedGpus_.clear();
    }

    pl_cache Attach(pl_gpu gpu, const AdapterCacheKey& key) {
        if (!gpu) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        SharedCacheEntry& entry = entries_[key];
        if (!entry.cache) {
            entry.cache = CreateIsolatedTestPlCache();
            if (!entry.cache) {
                entries_.erase(key);
                return nullptr;
            }
            entry.diskPath = JoinCachePath(
                GetCacheBaseDirectory(), FormatAdapterCacheFilename(key));
            LoadPlCacheFromDisk(entry.diskPath, entry.cache);
            entry.lastSavedObjects = pl_cache_objects(entry.cache);
            entry.lastSavedBytes = pl_cache_size(entry.cache);
        }
        pl_gpu_set_cache(gpu, entry.cache);
        attachedGpus_[gpu] = key;
        return entry.cache;
    }

    void Detach(pl_gpu gpu) {
        if (!gpu) {
            return;
        }
        // Detach before flushing or destroying so pl_d3d11_destroy never holds
        // a pointer to a process-wide pl_cache during testhost.exe teardown.
        pl_gpu_set_cache(gpu, nullptr);

        std::lock_guard<std::mutex> lock(mutex_);
        std::map<pl_gpu, AdapterCacheKey>::iterator git = attachedGpus_.find(gpu);
        if (git == attachedGpus_.end()) {
            return;
        }
        const AdapterCacheKey key = git->second;
        attachedGpus_.erase(git);

        std::map<AdapterCacheKey, SharedCacheEntry>::iterator eit = entries_.find(key);
        if (eit != entries_.end() && eit->second.cache) {
            FlushEntryLocked(&eit->second);
        }
    }

    pl_cache LookupAttached(pl_gpu gpu) const {
        if (!gpu) {
            return nullptr;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        std::map<pl_gpu, AdapterCacheKey>::const_iterator git = attachedGpus_.find(gpu);
        if (git == attachedGpus_.end()) {
            return nullptr;
        }
        std::map<AdapterCacheKey, SharedCacheEntry>::const_iterator eit = entries_.find(git->second);
        if (eit == entries_.end()) {
            return nullptr;
        }
        return eit->second.cache;
    }

private:
    static void FlushEntryLocked(SharedCacheEntry* entry) {
        if (!entry || !entry->cache || entry->diskPath.empty()) {
            return;
        }
        const int curObjects = pl_cache_objects(entry->cache);
        const size_t curBytes = pl_cache_size(entry->cache);
        if (curObjects == entry->lastSavedObjects && curBytes == entry->lastSavedBytes) {
            return;
        }
        // Non-destructively merge any objects saved by sibling test processes first.
        LoadPlCacheFromDisk(entry->diskPath, entry->cache);
        if (SavePlCacheToDiskAtomic(entry->diskPath, entry->cache)) {
            entry->lastSavedObjects = pl_cache_objects(entry->cache);
            entry->lastSavedBytes = pl_cache_size(entry->cache);
        }
    }

    mutable std::mutex mutex_;
    std::map<AdapterCacheKey, SharedCacheEntry> entries_;
    std::map<pl_gpu, AdapterCacheKey> attachedGpus_;
};

inline SharedPlCacheRegistry& GetRegistry() {
    static SharedPlCacheRegistry sRegistry;
    return sRegistry;
}

}  // namespace detail

inline pl_cache AttachSharedTestPlCache(
    pl_d3d11 d3d11,
    bool attachSharedCache = true) noexcept {
#ifdef _WIN32
    if (!attachSharedCache || IsSharedTestPlCacheOptedOut() || !d3d11 || !d3d11->gpu || !d3d11->device) {
        return nullptr;
    }
    AdapterCacheKey key;
    if (!QueryAdapterCacheKey(d3d11->device, d3d11->software, &key)) {
        return nullptr;
    }
    return detail::GetRegistry().Attach(d3d11->gpu, key);
#else
    (void)d3d11;
    (void)attachSharedCache;
    return nullptr;
#endif
}

inline pl_d3d11 AttachSharedTestPlCacheOnCreate(
    pl_d3d11 d3d11,
    bool attachSharedCache = true) noexcept {
    if (d3d11) {
        AttachSharedTestPlCache(d3d11, attachSharedCache);
    }
    return d3d11;
}

inline void DetachSharedTestPlCache(pl_d3d11 d3d11) noexcept {
    if (d3d11 && d3d11->gpu) {
        detail::GetRegistry().Detach(d3d11->gpu);
    }
}

inline void DetachCacheAndDestroyD3d11(pl_d3d11* pD3d11) noexcept {
    if (pD3d11 && *pD3d11) {
        DetachSharedTestPlCache(*pD3d11);
        pl_d3d11_destroy(pD3d11);
    }
}

inline pl_cache GetAttachedSharedTestPlCache(pl_d3d11 d3d11) noexcept {
    if (!d3d11 || !d3d11->gpu) {
        return nullptr;
    }
    return detail::GetRegistry().LookupAttached(d3d11->gpu);
}

inline int SharedTestPlCacheObjectCount(pl_d3d11 d3d11) noexcept {
    pl_cache cache = GetAttachedSharedTestPlCache(d3d11);
    return cache ? pl_cache_objects(cache) : 0;
}

}  // namespace tests
}  // namespace vpv
