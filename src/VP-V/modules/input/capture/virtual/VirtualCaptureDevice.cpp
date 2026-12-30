#include "pch.h"
#include <VP-V/modules/input/capture/virtual/VirtualCaptureDevice.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>

#include <DebugLog.h>

namespace Vpv { namespace SoakV3 { namespace VirtualCapture {

namespace {

// Exact overflow-free integer accumulator for rational frame periods using filesource::RationalRate:
// Advances scheduled QPC by (qpcFreq * fps.denominator) / fps.numerator carrying remainder in [0, fps.numerator).
// Uses exact 96-by-32 limb division so (qpcFreq * fpsDen) never overflows even for arbitrary uint32_t rates.
struct RationalQpcStepper {
    uint64_t fpsNum = 60u;
    uint64_t wholeTicksPerFrame = 1u;
    uint64_t remTicksPerFrame = 0u;
    uint64_t remainderAcc = 0u;

    void Reset(int64_t freq, const filesource::RationalRate& rate) noexcept {
        const uint64_t safeFreq = (freq > 0) ? static_cast<uint64_t>(freq) : 1u;
        const uint64_t num = (rate.numerator > 0u) ? static_cast<uint64_t>(rate.numerator) : 60u;
        const uint64_t den = (rate.denominator > 0u) ? static_cast<uint64_t>(rate.denominator) : 1u;
        fpsNum = num;

        // Compute exact 96-bit product safeFreq * den in base 2^32 limbs (d2, d1, d0).
        const uint64_t freqHi = safeFreq >> 32;
        const uint64_t freqLo = safeFreq & 0xFFFFFFFFull;
        const uint64_t pHi = freqHi * den;
        const uint64_t pLo = freqLo * den;
        const uint64_t d0 = pLo & 0xFFFFFFFFull;
        const uint64_t sum1 = (pLo >> 32) + (pHi & 0xFFFFFFFFull);
        const uint64_t d1 = sum1 & 0xFFFFFFFFull;
        const uint64_t d2 = (pHi >> 32) + (sum1 >> 32);

        // Divide 3-limb number (d2, d1, d0) by 32-bit num: each remainder r < num <= 2^32 - 1,
        // so (r << 32) | limb fits strictly inside uint64_t without overflow.
        const uint64_t q2 = d2 / num;
        const uint64_t r2 = d2 % num;
        const uint64_t u1 = (r2 << 32) | d1;
        const uint64_t q1 = u1 / num;
        const uint64_t r1 = u1 % num;
        const uint64_t u0 = (r1 << 32) | d0;
        const uint64_t q0 = u0 / num;
        const uint64_t r0 = u0 % num;

        const uint64_t maxInt64 = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
        if (q2 > 0u || q1 > (maxInt64 >> 32)) {
            wholeTicksPerFrame = maxInt64;
            remTicksPerFrame = 0u;
        } else {
            const uint64_t q = (q1 << 32) | q0;
            wholeTicksPerFrame = (q > maxInt64) ? maxInt64 : q;
            remTicksPerFrame = r0;
        }
        remainderAcc = 0u;
    }

    int64_t NextPeriodTicks() noexcept {
        uint64_t step = wholeTicksPerFrame;
        remainderAcc += remTicksPerFrame;
        if (remainderAcc >= fpsNum) {
            if (step < static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) {
                step += 1u;
            }
            remainderAcc -= fpsNum;
        }
        if (step == 0u) {
            step = 1u;
        }
        const uint64_t maxInt64 = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
        if (step > maxInt64) {
            step = maxInt64;
        }
        return static_cast<int64_t>(step);
    }
};

inline uint64_t SplitMix64(uint64_t& state) noexcept {
    uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

inline int64_t MsToQpcTicks(double ms, int64_t qpcFreq) noexcept {
    if (!std::isfinite(ms) || ms <= 0.0 || qpcFreq <= 0) return 0;
    const double ticks = (ms * static_cast<double>(qpcFreq)) / 1000.0;
    if (!std::isfinite(ticks) || ticks <= 0.0) return 0;
    const double maxSafe = static_cast<double>((std::numeric_limits<int64_t>::max)() / 2);
    if (ticks >= maxSafe) return (std::numeric_limits<int64_t>::max)() / 2;
    return static_cast<int64_t>(std::llround(ticks));
}

inline int64_t SignedMsToQpcTicks(double ms, int64_t qpcFreq) noexcept {
    if (!std::isfinite(ms) || ms == 0.0 || qpcFreq <= 0) return 0;
    const double ticks = (ms * static_cast<double>(qpcFreq)) / 1000.0;
    if (!std::isfinite(ticks)) return 0;
    const double maxSafe = static_cast<double>((std::numeric_limits<int64_t>::max)() / 2);
    const double clamped = (std::max)(-maxSafe, (std::min)(maxSafe, ticks));
    return static_cast<int64_t>(std::llround(clamped));
}

inline int64_t SaturatingAddInt64(int64_t a, int64_t b) noexcept {
    if (b > 0 && a > ((std::numeric_limits<int64_t>::max)() - b)) {
        return (std::numeric_limits<int64_t>::max)();
    }
    if (b < 0 && a < ((std::numeric_limits<int64_t>::min)() - b)) {
        return (std::numeric_limits<int64_t>::min)();
    }
    return a + b;
}

// Log every occurrence for the first 10 events, then every 60th (1 second at 60 Hz)
// so single/rare faults are always immediately visible without flooding logs on sustained stalls.
inline bool ShouldLogPeriodicEvent(uint64_t eventCount) noexcept {
    return (eventCount <= 10u) || ((eventCount % 60u) == 0u);
}

} // namespace

// ---------------------------------------------------------------------------
// QpcTimingClock
// ---------------------------------------------------------------------------

QpcTimingClock::QpcTimingClock() {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    m_ticksPerSecond = static_cast<timingclocktime_t>(freq.QuadPart > 0 ? freq.QuadPart : 1);
}

timingclocktime_t QpcTimingClock::TimingClockNow() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<timingclocktime_t>(now.QuadPart);
}

timingclocktime_t QpcTimingClock::TimingClockTicksPerSecond() const {
    return m_ticksPerSecond;
}

const TCHAR* QpcTimingClock::TimingClockDescription() {
    return TEXT("QPC Virtual Capture Timing Clock");
}

// ---------------------------------------------------------------------------
// VirtualCaptureDevice::SlotBuffer
// ---------------------------------------------------------------------------

void VirtualCaptureDevice::SlotBuffer::Allocate(size_t byteSize) {
    m_bytes.assign(byteSize, 0u);
}

HRESULT VirtualCaptureDevice::SlotBuffer::QueryInterface(REFIID iid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown)) {
        *ppv = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG VirtualCaptureDevice::SlotBuffer::AddRef() {
    uint64_t cur = m_state.load(std::memory_order_acquire);
    for (;;) {
        const ULONG refs = static_cast<ULONG>(cur & kConsumerRefMask);
        if (refs == ULONG_MAX) {
            return ULONG_MAX;
        }
        const uint64_t next = (cur & ~kConsumerRefMask) | static_cast<uint64_t>(refs + 1u);
        if (m_state.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (refs == 0u && m_tracker) {
                m_tracker->NoteAcquired();
            }
            return refs + 1u;
        }
    }
}

ULONG VirtualCaptureDevice::SlotBuffer::Release() {
    uint64_t cur = m_state.load(std::memory_order_acquire);
    for (;;) {
        const ULONG refs = static_cast<ULONG>(cur & kConsumerRefMask);
        if (refs == 0u) {
            return 0u;
        }
        const ULONG remaining = refs - 1u;
        // On the 1 -> 0 transition, atomically set kReleasingBit so IsIdle() stays false
        // until m_tracker->NoteReleased() finishes, eliminating transient over-counting.
        const uint64_t next = (remaining == 0u)
            ? ((cur & ~kConsumerRefMask) | kReleasingBit)
            : ((cur & ~kConsumerRefMask) | static_cast<uint64_t>(remaining));
        if (m_state.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (remaining == 0u) {
                if (m_tracker) {
                    m_tracker->NoteReleased();
                }
                const uint64_t beforeClear =
                    m_state.fetch_and(~kReleasingBit, std::memory_order_acq_rel);
                if ((beforeClear & ~kReleasingBit) == 0u) {
                    delete this;
                }
            }
            return remaining;
        }
    }
}

// ---------------------------------------------------------------------------
// VirtualCaptureDevice
// ---------------------------------------------------------------------------

VirtualCaptureDevice::VirtualCaptureDevice(const VirtualCaptureConfig& config)
    : m_config(config)
    , m_currentInputId(config.inputId) {
    // If constructed directly in C++ with manifestFile/sequenceFile, resolve manifest paths ONLY
    // (never opening sequenceFile here; LoadPreparedSequence performs a single open + map to avoid TOCTOU).
    if (!m_config.manifestFile.empty() || !m_config.sequenceFile.empty()) {
        std::string seqDiag;
        if (!ResolveManifestConfigOnly(
                m_config, std::wstring(), m_config.loopSequenceExplicit, &seqDiag)) {
            m_sequenceLoadFailed = true;
            {
                std::lock_guard<std::mutex> lock(m_statsMutex);
                m_lastFailureError = seqDiag;
            }
            DebugLog::Log("VirtualCaptureDevice: manifest resolution failed: %s",
                          seqDiag.c_str());
            return;
        }
    }

    size_t requiredMaxBytes = 0u;
    if (!m_config.sequenceFile.empty()) {
        std::string loadError;
        if (!LoadPreparedSequence(requiredMaxBytes, loadError)) {
            m_sequenceLoadFailed = true;
            {
                std::lock_guard<std::mutex> lock(m_statsMutex);
                m_lastFailureError = loadError;
            }
            DebugLog::Log("VirtualCaptureDevice: failed to load prepared sequence '%s': %s",
                          Detail::WideToUtf8(m_config.sequenceFile).c_str(),
                          loadError.c_str());
            return;
        }
        if (!IsValidVirtualCaptureConfig(m_config)) {
            m_sequenceLoadFailed = true;
            {
                std::lock_guard<std::mutex> lock(m_statsMutex);
                m_lastFailureError = "invalid VirtualCaptureConfig after loading prepared sequence";
            }
            DebugLog::Log("VirtualCaptureDevice: invalid VirtualCaptureConfig after sequence load");
            ClosePreparedSequence();
            return;
        }
    } else {
        if (!IsValidVirtualCaptureConfig(m_config)) {
            std::lock_guard<std::mutex> lock(m_statsMutex);
            m_lastFailureError = "invalid VirtualCaptureConfig";
            DebugLog::Log("VirtualCaptureDevice: invalid VirtualCaptureConfig (width=%u height=%u fps=%u/%u)",
                          m_config.width, m_config.height,
                          m_config.fps.numerator, m_config.fps.denominator);
            return;
        }
        const size_t primaryBytes = ComputeFrameByteSize(
            m_config.width, m_config.height, m_config.pixelFormat);
        const VirtualPixelFormat swFmt = m_config.hasSwitchPixelFormat
            ? m_config.switchPixelFormat
            : m_config.pixelFormat;
        const size_t switchBytes = (m_config.formatSwitchAfterFrames > 0u)
            ? ComputeFrameByteSize(m_config.switchWidth, m_config.switchHeight, swFmt)
            : 0u;
        if (primaryBytes == 0u || (m_config.formatSwitchAfterFrames > 0u && switchBytes == 0u)) {
            std::lock_guard<std::mutex> lock(m_statsMutex);
            m_lastFailureError = "failed to compute synthetic frame buffer size";
            return;
        }
        requiredMaxBytes = (std::max)(primaryBytes, switchBytes);
    }

    if (requiredMaxBytes == 0u) {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        m_lastFailureError = "computed frame buffer size is 0";
        ClosePreparedSequence();
        return;
    }

    uint32_t poolCount = m_config.ringBufferCount;
    if (poolCount < VirtualCaptureLimits::kMinRingBufferCount) {
        try {
            DebugLog::Log(
                "VirtualCaptureDevice: clamped ring_buffer_count=%u to minimum %u",
                poolCount,
                VirtualCaptureLimits::kMinRingBufferCount);
        } catch (...) {}
        poolCount = VirtualCaptureLimits::kMinRingBufferCount;
    }
    if (!IsRingPoolWithinMemoryBudget(poolCount, requiredMaxBytes)) {
        const uint64_t requestedBytes =
            (requiredMaxBytes <= ((std::numeric_limits<uint64_t>::max)() / poolCount))
                ? (static_cast<uint64_t>(poolCount) * static_cast<uint64_t>(requiredMaxBytes))
                : (std::numeric_limits<uint64_t>::max)();
        const std::string msg =
            "ring pool RAM budget exceeded (" +
            std::to_string(poolCount) + " x " + std::to_string(requiredMaxBytes) +
            " = " + std::to_string(requestedBytes) + " bytes > cap " +
            std::to_string(VirtualCaptureLimits::kMaxRingPoolBytes) + " bytes)";
        ClosePreparedSequence();
        {
            std::lock_guard<std::mutex> lock(m_statsMutex);
            m_lastFailureError = msg;
        }
        try {
            DebugLog::Log("VirtualCaptureDevice: %s", msg.c_str());
        } catch (...) {}
        return;
    }
    try {
        m_heldTracker = std::make_shared<HeldBufferTracker>();
        m_maxSlotBytes = requiredMaxBytes;
        m_ringPool.reserve(poolCount);
        for (uint32_t i = 0; i < poolCount; ++i) {
            PoolSlotPtr slot(new SlotBuffer(m_heldTracker));
            slot->Allocate(m_maxSlotBytes);
            m_ringPool.push_back(std::move(slot));
        }
    } catch (const std::bad_alloc&) {
        m_ringPool.clear();
        m_maxSlotBytes = 0u;
        ClosePreparedSequence();
        {
            std::lock_guard<std::mutex> lock(m_statsMutex);
            m_lastFailureError =
                "out of memory allocating virtual capture ring pool (" +
                std::to_string(poolCount) + " x " + std::to_string(requiredMaxBytes) + " bytes)";
        }
        try {
            DebugLog::Log("VirtualCaptureDevice: %s", LastFailureError().c_str());
        } catch (...) {}
        return;
    } catch (const std::exception& ex) {
        m_ringPool.clear();
        m_maxSlotBytes = 0u;
        ClosePreparedSequence();
        {
            std::lock_guard<std::mutex> lock(m_statsMutex);
            m_lastFailureError = std::string("ring pool allocation failed: ") + ex.what();
        }
        try {
            DebugLog::Log("VirtualCaptureDevice: %s", LastFailureError().c_str());
        } catch (...) {}
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        m_deliveryStats.expectedFps = m_config.fps.Hz();
    }
}

VirtualCaptureDevice::~VirtualCaptureDevice() {
    StopCapture();
    SetCallbackHandler(nullptr);
    m_ringPool.clear();
    ClosePreparedSequence();
}

bool VirtualCaptureDevice::LoadPreparedSequence(size_t& outMaxSlotBytes, std::string& outError) {
    outMaxSlotBytes = 0u;
    outError.clear();
    ClosePreparedSequence();

    auto fail = [&](const std::string& msg) -> bool {
        outError = msg;
        ClosePreparedSequence();
        return false;
    };

    if (m_config.sequenceFile.empty()) {
        return fail("sequence_file path is empty");
    }

    // Single open + single read-only mapping eliminates TOCTOU between validation and mapping.
    m_seqFileHandle = CreateFileW(
        m_config.sequenceFile.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (m_seqFileHandle == INVALID_HANDLE_VALUE) {
        return fail("CreateFileW failed (win32_error=" + std::to_string(GetLastError()) + ")");
    }

    LARGE_INTEGER sizeCheck{};
    if (!GetFileSizeEx(m_seqFileHandle, &sizeCheck) || sizeCheck.QuadPart <= 0) {
        return fail("sequence file empty or GetFileSizeEx failed");
    }
    const uint64_t fileSize = static_cast<uint64_t>(sizeCheck.QuadPart);
    if (fileSize < sizeof(VirtualSequenceFileHeader)) {
        return fail("sequence_file truncated (size < 72-byte VPVSEQ01 header)");
    }

    m_seqMappingHandle = CreateFileMappingW(
        m_seqFileHandle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m_seqMappingHandle) {
        return fail("CreateFileMappingW failed (win32_error=" + std::to_string(GetLastError()) + ")");
    }

    void* view = MapViewOfFile(m_seqMappingHandle, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        return fail("MapViewOfFile failed (win32_error=" + std::to_string(GetLastError()) + ")");
    }

    m_seqMappedBase = static_cast<const uint8_t*>(view);
    m_seqFileSize = fileSize;

    VirtualSequenceFileHeader hdr{};
    std::string headerErr;
    if (!ValidateVirtualSequenceHeaderMemory(m_seqMappedBase, m_seqFileSize, hdr, &headerErr)) {
        return fail(headerErr);
    }
    if (!CrossCheckSequenceHeaderAgainstManifest(m_config, hdr, &headerErr)) {
        return fail(headerErr);
    }

    if (hdr.frameCount > VirtualCaptureLimits::kMaxSequenceFrames) {
        return fail("sequence_file frameCount exceeds kMaxSequenceFrames=" +
                    std::to_string(VirtualCaptureLimits::kMaxSequenceFrames));
    }
    const size_t count = static_cast<size_t>(hdr.frameCount);
    m_sequenceFrames.resize(count);
    std::memcpy(m_sequenceFrames.data(),
                m_seqMappedBase + hdr.frameTableOffset,
                count * sizeof(VirtualSequenceFrameRecord));

    size_t maxFrameBytes = 0u;
    for (size_t i = 0; i < count; ++i) {
        const VirtualSequenceFrameRecord& rec = m_sequenceFrames[i];
        if (!IsValidVirtualPixelFormat(rec.pixelFormat)) {
            return fail("frame[" + std::to_string(i) + "] invalid pixelFormat=" +
                        std::to_string(rec.pixelFormat));
        }
        const VirtualPixelFormat recFmt = static_cast<VirtualPixelFormat>(rec.pixelFormat);
        if (!IsValidVirtualDimension(rec.width, rec.height, recFmt)) {
            return fail("frame[" + std::to_string(i) + "] invalid dimensions " +
                        std::to_string(rec.width) + "x" + std::to_string(rec.height));
        }
        if (!IsValidVirtualRate(filesource::RationalRate{ rec.fpsNum, rec.fpsDen })) {
            return fail("frame[" + std::to_string(i) + "] invalid fps " +
                        std::to_string(rec.fpsNum) + "/" + std::to_string(rec.fpsDen));
        }
        if (rec.eotf > VirtualSequenceConstants::kMaxEotfValue ||
            rec.colorSpace > VirtualSequenceConstants::kMaxColorSpaceValue) {
            return fail("frame[" + std::to_string(i) + "] invalid eotf/colorSpace");
        }
        const uint64_t expectedStored = ComputeVirtualStoredBytes(
            rec.width, rec.height, rec.strideBytes, recFmt);
        if (expectedStored == 0u || rec.payloadBytes != expectedStored) {
            return fail("frame[" + std::to_string(i) + "] payloadBytes=" +
                        std::to_string(rec.payloadBytes) + " expected=" +
                        std::to_string(expectedStored));
        }
        if ((recFmt == VirtualPixelFormat::R12B || recFmt == VirtualPixelFormat::R12L) &&
            rec.strideBytes != 0u) {
            const size_t tightRow = ComputeVirtualRowBytes(rec.width, recFmt);
            if (tightRow == 0u || static_cast<size_t>(rec.strideBytes) != tightRow) {
                return fail("frame[" + std::to_string(i) + "] R12B/R12L strideBytes=" +
                            std::to_string(rec.strideBytes) + " must equal tightRow=" +
                            std::to_string(tightRow));
            }
        }
        if (rec.payloadOffset < hdr.payloadOffset ||
            rec.payloadOffset > m_seqFileSize ||
            rec.payloadBytes > (m_seqFileSize - rec.payloadOffset)) {
            return fail("frame[" + std::to_string(i) + "] payload range out of file bounds");
        }
        const size_t tightBytes = ComputeFrameByteSize(rec.width, rec.height, recFmt);
        if (tightBytes == 0u) {
            return fail("frame[" + std::to_string(i) + "] tight frame byte calculation failed");
        }
        if (tightBytes > maxFrameBytes) {
            maxFrameBytes = tightBytes;
        }
    }

    outMaxSlotBytes = maxFrameBytes;
    return true;
}

void VirtualCaptureDevice::ClosePreparedSequence() noexcept {
    m_sequenceFrames.clear();
    if (m_seqMappedBase) {
        UnmapViewOfFile(m_seqMappedBase);
        m_seqMappedBase = nullptr;
    }
    if (m_seqMappingHandle) {
        CloseHandle(m_seqMappingHandle);
        m_seqMappingHandle = nullptr;
    }
    if (m_seqFileHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_seqFileHandle);
        m_seqFileHandle = INVALID_HANDLE_VALUE;
    }
    m_seqFileSize = 0u;
}

void VirtualCaptureDevice::CopySequenceFrameToSlot(const uint8_t* src,
                                                   uint8_t* dst,
                                                   const VirtualSequenceFrameRecord& rec) const noexcept {
    const VirtualPixelFormat fmt = static_cast<VirtualPixelFormat>(rec.pixelFormat);
    const size_t tightRow = ComputeVirtualRowBytes(rec.width, fmt);
    const size_t srcStride = (rec.strideBytes == 0u)
        ? tightRow
        : static_cast<size_t>(rec.strideBytes);
    if (srcStride == tightRow) {
        std::memcpy(dst, src, static_cast<size_t>(rec.payloadBytes));
        return;
    }
    size_t totalRows = static_cast<size_t>(rec.height);
    if (fmt == VirtualPixelFormat::P010) {
        totalRows += static_cast<size_t>(rec.height / 2u);
    } else if (fmt == VirtualPixelFormat::P210) {
        totalRows *= 2u;
    }
    for (size_t r = 0; r < totalRows; ++r) {
        std::memcpy(dst + r * tightRow, src + r * srcStride, tightRow);
    }
}

void VirtualCaptureDevice::ReportDeliveryFault(const std::string& reason) {
    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        m_lastFailureError = reason;
    }
    try {
        DebugLog::Log("VirtualCaptureDevice: delivery thread fault: %s", reason.c_str());
    } catch (...) {}

    try {
        std::lock_guard<std::mutex> cbLock(m_callbackMutex);
        if (!m_stopRequested.load(std::memory_order_acquire) && m_callbackHandler) {
            const std::wstring wideMsg = Detail::Utf8ToWide("VirtualCaptureDevice fault: " + reason);
            m_callbackHandler->OnCaptureDeviceError(CString(wideMsg.c_str()));
        }
    } catch (...) {}
}

HRESULT VirtualCaptureDevice::QueryInterface(REFIID iid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown)) {
        *ppv = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG VirtualCaptureDevice::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_acq_rel) + 1;
}

ULONG VirtualCaptureDevice::Release() {
    ULONG cur = m_refCount.load(std::memory_order_acquire);
    for (;;) {
        if (cur == 0u) return 0u;
        const ULONG remaining = cur - 1u;
        if (m_refCount.compare_exchange_weak(
                cur, remaining, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (remaining == 0u) {
                delete this;
            }
            return remaining;
        }
    }
}

void VirtualCaptureDevice::SetCallbackHandler(ICaptureDeviceCallback* handler) {
    // M1: Match BlackMagicDeckLinkCaptureDevice / MagewellCaptureDevice:
    // immediately report current state (CAPTURING or READY) on non-null subscription
    // so VideoProcessorDlg leaves UNKNOWN and can start capture or close cleanly.
    // Hold m_callbackMutex across m_callbackHandler update and state emission (consistent with
    // StartCapture, StopCapture, ReportDeliveryFault, and DeliveryThreadMain) so concurrent
    // SetCallbackHandler / StartCapture / DeliveryThread exit can never emit out-of-order states
    // and SetCallbackHandler(nullptr) guarantees zero callbacks remain in flight upon return.
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_callbackHandler = handler;
    if (m_callbackHandler) {
        const CaptureDeviceState currentState = m_running.load(std::memory_order_acquire)
            ? CAPTUREDEVICESTATE_CAPTURING
            : CAPTUREDEVICESTATE_READY;
        m_callbackHandler->OnCaptureDeviceState(currentState);
    }
}

CString VirtualCaptureDevice::GetName() {
    const std::wstring tagged = EnsureVirtualCaptureTag(m_config.deviceName);
    return CString(tagged.c_str());
}

bool VirtualCaptureDevice::CanCapture() {
    return !m_sequenceLoadFailed &&
           IsValidVirtualCaptureConfig(m_config) &&
           m_maxSlotBytes > 0u &&
           !m_ringPool.empty();
}

void VirtualCaptureDevice::StartCapture(CaptureRunToken captureRunToken) {
    std::lock_guard<std::mutex> joinLock(m_stopJoinMutex);
    // If a prior finite sequence or fault exited naturally without StopCapture(), join the
    // completed delivery thread cleanly before launching a new one (preventing std::terminate).
    std::thread prevThread;
    {
        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        if (m_running.load(std::memory_order_acquire)) return;
        if (m_deliveryThread.joinable()) {
            prevThread = std::move(m_deliveryThread);
        }
    }
    if (prevThread.joinable()) {
        prevThread.join();
    }

    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    if (m_running.load(std::memory_order_acquire)) return;

    if (!CanCapture()) {
        DebugLog::Log("VirtualCaptureDevice::StartCapture: cannot capture (error=%s)",
                      LastFailureError().c_str());
        std::lock_guard<std::mutex> cbLock(m_callbackMutex);
        if (m_callbackHandler) {
            m_callbackHandler->OnCaptureDeviceError(
                TEXT("VirtualCaptureDevice cannot start: invalid config or prepared sequence"));
            m_callbackHandler->OnCaptureDeviceState(CAPTUREDEVICESTATE_READY);
        }
        return;
    }

    m_stopRequested.store(false, std::memory_order_release);
    m_capturedCount.store(0, std::memory_order_release);
    m_missedCount.store(0, std::memory_order_release);
    m_droppedCount.store(0, std::memory_order_release);
    m_lateCount.store(0, std::memory_order_release);
    m_poolExhaustedCount.store(0, std::memory_order_release);
    m_behindCount.store(0, std::memory_order_release);
    if (m_heldTracker) {
        m_heldTracker->ResetPeakToCurrent();
    }
    {
        std::lock_guard<std::mutex> statsLock(m_statsMutex);
        m_deliveryStats = {};
        m_deliveryStats.expectedFps = m_config.fps.Hz();
    }

    // Hold m_callbackMutex across thread launch so:
    // 1) If std::thread throws, m_running stays false and CAPTURING is never emitted.
    // 2) Once launched, m_running=true and CAPTURING are always delivered before
    //    DeliveryThreadMain can emit VideoStateChange, frames, or its exit READY transition.
    std::lock_guard<std::mutex> cbLock(m_callbackMutex);
    try {
        m_deliveryThread = std::thread(&VirtualCaptureDevice::DeliveryThreadMain, this, captureRunToken);
    } catch (const std::exception& ex) {
        DebugLog::Log("VirtualCaptureDevice::StartCapture: thread launch failed: %s", ex.what());
        if (m_callbackHandler) {
            m_callbackHandler->OnCaptureDeviceError(
                TEXT("VirtualCaptureDevice failed to launch delivery thread"));
            m_callbackHandler->OnCaptureDeviceState(CAPTUREDEVICESTATE_READY);
        }
        return;
    } catch (...) {
        DebugLog::Log("VirtualCaptureDevice::StartCapture: thread launch unknown failure");
        if (m_callbackHandler) {
            m_callbackHandler->OnCaptureDeviceError(
                TEXT("VirtualCaptureDevice failed to launch delivery thread"));
            m_callbackHandler->OnCaptureDeviceState(CAPTUREDEVICESTATE_READY);
        }
        return;
    }

    m_running.store(true, std::memory_order_release);
    if (m_callbackHandler) {
        m_callbackHandler->OnCaptureDeviceState(CAPTUREDEVICESTATE_CAPTURING);
    }
}

void VirtualCaptureDevice::StopCapture() {
    std::lock_guard<std::mutex> joinLock(m_stopJoinMutex);
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(m_lifecycleMutex);
        m_stopRequested.store(true, std::memory_order_release);
        if (m_deliveryThread.joinable()) {
            toJoin = std::move(m_deliveryThread);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
    // Coordinate READY emission under m_callbackMutex via m_running.exchange(false) so
    // DeliveryThreadMain exit and StopCapture emit CAPTUREDEVICESTATE_READY exactly once.
    std::lock_guard<std::mutex> cbLock(m_callbackMutex);
    if (m_running.exchange(false, std::memory_order_acq_rel)) {
        if (m_callbackHandler) {
            m_callbackHandler->OnCaptureDeviceState(CAPTUREDEVICESTATE_READY);
        }
    }
}

CaptureInputId VirtualCaptureDevice::CurrentCaptureInputId() {
    return m_currentInputId.load(std::memory_order_acquire);
}

CaptureInputs VirtualCaptureDevice::SupportedCaptureInputs() {
    CaptureInputs inputs;
    CString name(m_config.inputName.c_str());
    inputs.emplace_back(m_config.inputId, CaptureInputType::HDMI, std::move(name));
    return inputs;
}

void VirtualCaptureDevice::SetCaptureInput(const CaptureInputId inputId) {
    m_currentInputId.store(inputId, std::memory_order_release);
}

ITimingClock* VirtualCaptureDevice::GetTimingClock() {
    return m_running.load(std::memory_order_acquire) ? &m_timingClock : nullptr;
}

void VirtualCaptureDevice::SetFrameOffsetMs(int offsetMs) {
    m_frameOffsetMs.store(offsetMs, std::memory_order_release);
}

double VirtualCaptureDevice::HardwareLatencyMs() const {
    return m_config.hwLatencyMs;
}

uint64_t VirtualCaptureDevice::VideoFrameCapturedCount() const {
    return m_capturedCount.load(std::memory_order_acquire);
}

uint64_t VirtualCaptureDevice::VideoFrameMissedCount() const {
    // S9: Include injected misses, injected drops, and pool-exhaustion drops so nothing is
    // hidden from standard ACaptureDevice counters; distinct getters & logs separate each cause.
    return m_missedCount.load(std::memory_order_acquire) +
           m_droppedCount.load(std::memory_order_acquire) +
           m_poolExhaustedCount.load(std::memory_order_acquire);
}

void VirtualCaptureDevice::SetRawRgbTunnelCapture(bool enabled) {
    m_rawRgbTunnel.store(enabled, std::memory_order_release);
}

void VirtualCaptureDevice::SetNativeP210Capture(bool enabled) {
    m_nativeP210.store(enabled, std::memory_order_release);
}

bool VirtualCaptureDevice::GetCaptureDeliveryStats(CaptureDeliveryStats& stats) const {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    stats = m_deliveryStats;
    if (stats.expectedFps <= 0.0) {
        stats.expectedFps = m_config.fps.Hz();
    }
    if (stats.windowSeconds <= 0.0) {
        stats.recentMissedFrames = VideoFrameMissedCount();
    }
    stats.losslessRgb24Capture = false;
    return true;
}

size_t VirtualCaptureDevice::ComputeFrameByteSize(uint32_t width,
                                                  uint32_t height,
                                                  VirtualPixelFormat format) noexcept {
    return ComputeVirtualFrameBytes(width, height, format);
}

VideoFrameEncoding VirtualCaptureDevice::ToVideoFrameEncoding(VirtualPixelFormat format) noexcept {
    switch (format) {
    case VirtualPixelFormat::BGRA8: return VideoFrameEncoding::BGRA_8BIT;
    case VirtualPixelFormat::P010:  return VideoFrameEncoding::P010;
    case VirtualPixelFormat::P210:  return VideoFrameEncoding::P210;
    case VirtualPixelFormat::R210:  return VideoFrameEncoding::R210;
    case VirtualPixelFormat::R12B:  return VideoFrameEncoding::R12B;
    case VirtualPixelFormat::R12L:  return VideoFrameEncoding::R12L;
    default:                        return VideoFrameEncoding::BGRA_8BIT;
    }
}

void VirtualCaptureDevice::FillPattern(uint8_t* dst,
                                       uint32_t width,
                                       uint32_t height,
                                       VirtualPixelFormat format,
                                       uint64_t frameIndex) const noexcept {
    const uint32_t shift = static_cast<uint32_t>(frameIndex * 4u);
    if (format == VirtualPixelFormat::BGRA8) {
        for (uint32_t y = 0; y < height; ++y) {
            uint8_t* row = dst + static_cast<size_t>(y) * width * 4u;
            for (uint32_t x = 0; x < width; ++x) {
                const uint32_t bar = ((x + shift) * 8u) / (std::max)(1u, width);
                const uint8_t v = static_cast<uint8_t>(40u + (bar & 7u) * 24u);
                row[x * 4u + 0u] = v;
                row[x * 4u + 1u] = static_cast<uint8_t>((bar & 1u) ? v : 180u);
                row[x * 4u + 2u] = static_cast<uint8_t>((bar & 2u) ? 200u : 40u);
                row[x * 4u + 3u] = 255u;
            }
        }
        return;
    }
    if (format == VirtualPixelFormat::P010 || format == VirtualPixelFormat::P210) {
        // 10-bit studio-range moving luma bars with neutral chroma (512 << 6).
        const size_t yBytes = static_cast<size_t>(width) * height * 2u;
        uint16_t* yPlane = reinterpret_cast<uint16_t*>(dst);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                const uint32_t bar = ((x + shift) * 8u) / (std::max)(1u, width);
                const uint16_t code10 = static_cast<uint16_t>(128u + (bar & 7u) * 96u);
                yPlane[static_cast<size_t>(y) * width + x] = static_cast<uint16_t>(code10 << 6);
            }
        }
        uint16_t* uvPlane = reinterpret_cast<uint16_t*>(dst + yBytes);
        const size_t uvRows = (format == VirtualPixelFormat::P010)
            ? static_cast<size_t>(height / 2u)
            : static_cast<size_t>(height);
        const size_t uvCount = static_cast<size_t>(width) * uvRows;
        const uint16_t neutralChroma = static_cast<uint16_t>(512u << 6);
        for (size_t i = 0; i < uvCount; ++i) {
            uvPlane[i] = neutralChroma;
        }
        return;
    }
    // Fallback zero-clear for non-BGRA/P010/P210 synthetic invocations (use prepared sequence for RGB10/12).
    const size_t frameBytes = ComputeFrameByteSize(width, height, format);
    if (frameBytes > 0u) {
        std::memset(dst, 0, frameBytes);
    }
}

void VirtualCaptureDevice::SleepUntilQpc(int64_t targetQpc, int64_t qpcFreq) const noexcept {
    const double safeFreq = static_cast<double>((std::max)(int64_t{ 1 }, qpcFreq));
    while (!m_stopRequested.load(std::memory_order_acquire)) {
        const int64_t now = static_cast<int64_t>(
            const_cast<QpcTimingClock&>(m_timingClock).TimingClockNow());
        if (now >= targetQpc) break;
        const uint64_t remaining = static_cast<uint64_t>(targetQpc) - static_cast<uint64_t>(now);
        const double remainMs = (static_cast<double>(remaining) * 1000.0) / safeFreq;
        if (remainMs >= 2.0) {
            const double sleepMs = (std::min)(remainMs - 1.0, 10.0);
            Sleep(static_cast<DWORD>((std::max)(1.0, sleepMs)));
        } else {
            YieldProcessor();
        }
    }
}

int64_t VirtualCaptureDevice::NextJitterTicks(int64_t qpcFreq, uint64_t& rngState) const noexcept {
    if (!std::isfinite(m_config.jitterMs) || m_config.jitterMs <= 0.0 || qpcFreq <= 0) return 0;
    const double u = static_cast<double>(SplitMix64(rngState) >> 11) * (1.0 / 9007199254740992.0);
    const double signedMs = (u * 2.0 - 1.0) * m_config.jitterMs;
    const double ticks = (signedMs * static_cast<double>(qpcFreq)) / 1000.0;
    if (!std::isfinite(ticks)) return 0;
    const double maxSafe = static_cast<double>((std::numeric_limits<int64_t>::max)() / 4);
    const double clamped = (std::max)(-maxSafe, (std::min)(maxSafe, ticks));
    return static_cast<int64_t>(std::llround(clamped));
}

void VirtualCaptureDevice::EmitVideoStateChange(ICaptureDeviceCallback* cb,
                                                CaptureRunToken runToken,
                                                uint32_t width,
                                                uint32_t height,
                                                const filesource::RationalRate& fps,
                                                VirtualPixelFormat format,
                                                uint32_t eotfRaw,
                                                uint32_t colorSpaceRaw) {
    if (!cb || m_stopRequested.load(std::memory_order_acquire)) return;
    VideoStateComPtr state = new VideoState();
    state->valid = true;
    state->displayMode = std::make_shared<DisplayMode>(
        width, height, false, fps.numerator, fps.denominator);
    state->videoFrameEncoding = ToVideoFrameEncoding(format);
    if (eotfRaw <= VirtualSequenceConstants::kMaxEotfValue) {
        state->eotf = static_cast<EOTF>(eotfRaw);
    }
    if (colorSpaceRaw <= VirtualSequenceConstants::kMaxColorSpaceValue) {
        state->colorspace = static_cast<ColorSpace>(colorSpaceRaw);
    }
    if (m_stopRequested.load(std::memory_order_acquire)) return;
    cb->OnCaptureDeviceVideoStateChange(this, runToken, state);
}

void VirtualCaptureDevice::DeliveryThreadMain(CaptureRunToken runToken) {
    // RAII exit guard: coordinates with StopCapture() under m_callbackMutex (never acquiring
    // m_lifecycleMutex or m_stopJoinMutex) so every exit path — normal stop, finite sequence
    // completion (max_frames / loop_sequence=false), or fault/exception — clears m_running and
    // emits CAPTUREDEVICESTATE_READY exactly once, always after CAPTURING and any Error callback.
    struct DeliveryExitStateGuard {
        VirtualCaptureDevice* self;
        ~DeliveryExitStateGuard() noexcept {
            try {
                std::lock_guard<std::mutex> cbLock(self->m_callbackMutex);
                if (self->m_running.exchange(false, std::memory_order_acq_rel)) {
                    if (self->m_callbackHandler) {
                        self->m_callbackHandler->OnCaptureDeviceState(CAPTUREDEVICESTATE_READY);
                    }
                }
            } catch (...) {
                self->m_running.store(false, std::memory_order_release);
            }
        }
    };
    DeliveryExitStateGuard exitStateGuard{ this };

    try {
        const int64_t qpcFreq = static_cast<int64_t>(m_timingClock.TimingClockTicksPerSecond());
        if (qpcFreq < 1000) {
            ReportDeliveryFault(
                "invalid QPC frequency (" + std::to_string(qpcFreq) + " Hz; expected >= 1000 Hz)");
            m_stopRequested.store(true, std::memory_order_release);
            return;
        }
        const double safeFreq = static_cast<double>(qpcFreq);
        const int64_t hwLatencyTicks = MsToQpcTicks(m_config.hwLatencyMs, qpcFreq);
        const int64_t lateDelayTicks = MsToQpcTicks(m_config.lateDelayMs, qpcFreq);
        const bool useSequence = !m_sequenceFrames.empty() && (m_seqMappedBase != nullptr);

        uint32_t activeW = useSequence ? m_sequenceFrames[0].width : m_config.width;
        uint32_t activeH = useSequence ? m_sequenceFrames[0].height : m_config.height;
        filesource::RationalRate activeFps = useSequence
            ? filesource::RationalRate{ m_sequenceFrames[0].fpsNum, m_sequenceFrames[0].fpsDen }
            : m_config.fps;
        VirtualPixelFormat activeFmt = useSequence
            ? static_cast<VirtualPixelFormat>(m_sequenceFrames[0].pixelFormat)
            : m_config.pixelFormat;
        uint32_t activeEotf = useSequence ? m_sequenceFrames[0].eotf : 0u;
        uint32_t activeColorSpace = useSequence ? m_sequenceFrames[0].colorSpace : 0u;
        bool syntheticSwitched = false;

        if (useSequence) {
            DebugLog::Log(
                "VirtualCaptureDevice: prepared sequence playback armed "
                "(file=%s frames=%llu loop=%d max_frames=%llu initial=%ux%u %.3ffps fmt=%s)",
                Detail::WideToUtf8(m_config.sequenceFile).c_str(),
                static_cast<unsigned long long>(m_sequenceFrames.size()),
                m_config.loopSequence ? 1 : 0,
                static_cast<unsigned long long>(m_config.maxFrames),
                activeW, activeH, activeFps.Hz(), VirtualPixelFormatName(activeFmt));
        } else {
            // VPV-FALLBACK test-only-virtual-capture-synthetic: VirtualCaptureDevice is env-gated test feeder (never active for normal users).
            DebugLog::Log(
                "VirtualCaptureDevice: no sequence_file configured; using synthetic fallback pattern "
                "(%ux%u %.3ffps fmt=%s)",
                activeW, activeH, activeFps.Hz(), VirtualPixelFormatName(activeFmt));
        }

        RationalQpcStepper stepper;
        stepper.Reset(qpcFreq, activeFps);

        {
            std::lock_guard<std::mutex> cbLock(m_callbackMutex);
            EmitVideoStateChange(
                m_callbackHandler, runToken, activeW, activeH, activeFps,
                activeFmt, activeEotf, activeColorSpace);
        }

        // M9: Scheduled frame time baseline. Every delivered frame carries its exact scheduled
        // hardware timestamp (startTimestamp + sum(frameDurations)); jitter & lateness act
        // ONLY on deliveryTargetQpc sleep timing.
        const int64_t startQpc = static_cast<int64_t>(m_timingClock.TimingClockNow());
        int64_t baseDeliveryQpc = startQpc;
        int64_t scheduledCaptureTs = (std::max)(int64_t{ 0 }, startQpc - hwLatencyTicks);

        // Derived from DeckLinkCaptureDelivery::Observe (5.0 s delivery statistics window).
        static constexpr double kStatsWindowSeconds = 5.0;
        const int64_t statsWindowTicks = MsToQpcTicks(kStatsWindowSeconds * 1000.0, qpcFreq);
        int64_t windowStartQpc = startQpc;
        uint64_t windowDelivered = 0u;
        uint64_t windowMissed = 0u;

        double driftTickRemainder = 0.0;
        const double driftScale = (m_config.clockDriftPpm != 0.0)
            ? (1.0 / (1.0 + m_config.clockDriftPpm * 1e-6))
            : 1.0;

        uint64_t rngState = m_config.seed;
        uint64_t frameIndex = 0u;
        size_t ringIdx = 0u;
        bool reachedNaturalEnd = false;
        bool havePrevDelivery = false;
        int64_t prevDeliveryQpc = 0;
        int64_t lastPeriodTicks = 1;

        while (!m_stopRequested.load(std::memory_order_acquire)) {
            if (m_config.maxFrames > 0u && frameIndex >= m_config.maxFrames) {
                reachedNaturalEnd = true;
                break;
            }
            if (useSequence && !m_config.loopSequence && frameIndex >= m_sequenceFrames.size()) {
                reachedNaturalEnd = true;
                break;
            }

            const VirtualSequenceFrameRecord* seqRec = nullptr;
            uint32_t nextW = activeW;
            uint32_t nextH = activeH;
            filesource::RationalRate nextFps = activeFps;
            VirtualPixelFormat nextFmt = activeFmt;
            uint32_t nextEotf = activeEotf;
            uint32_t nextColorSpace = activeColorSpace;
            bool formatChanged = false;
            uint32_t nextSegmentId = 0u;

            if (useSequence) {
                const size_t seqIdx = static_cast<size_t>(frameIndex % m_sequenceFrames.size());
                seqRec = &m_sequenceFrames[seqIdx];
                nextW = seqRec->width;
                nextH = seqRec->height;
                nextFps = filesource::RationalRate{ seqRec->fpsNum, seqRec->fpsDen };
                nextFmt = static_cast<VirtualPixelFormat>(seqRec->pixelFormat);
                nextEotf = seqRec->eotf;
                nextColorSpace = seqRec->colorSpace;
                nextSegmentId = seqRec->segmentId;
                formatChanged =
                    (nextW != activeW) ||
                    (nextH != activeH) ||
                    (nextFps.numerator != activeFps.numerator) ||
                    (nextFps.denominator != activeFps.denominator) ||
                    (nextFmt != activeFmt) ||
                    (nextEotf != activeEotf) ||
                    (nextColorSpace != activeColorSpace);
            } else if (!syntheticSwitched &&
                       m_config.formatSwitchAfterFrames > 0u &&
                       frameIndex == m_config.formatSwitchAfterFrames) {
                syntheticSwitched = true;
                nextW = m_config.switchWidth;
                nextH = m_config.switchHeight;
                nextFps = m_config.switchFps;
                nextFmt = m_config.hasSwitchPixelFormat
                    ? m_config.switchPixelFormat
                    : m_config.pixelFormat;
                nextSegmentId = 1u;
                formatChanged = true;
            }

            // Snapshot this frame's exact scheduled timestamps BEFORE any sleep/jitter/lateness.
            const int64_t frameCaptureTs = scheduledCaptureTs;
            const int64_t frameNominalDeliveryQpc = baseDeliveryQpc;

            const bool injectMiss =
                (m_config.missEveryN > 0u) && (((frameIndex + 1u) % m_config.missEveryN) == 0u);
            const bool injectDrop =
                !injectMiss &&
                (m_config.dropEveryN > 0u) && (((frameIndex + 1u) % m_config.dropEveryN) == 0u);
            const bool injectLate =
                !injectMiss && !injectDrop &&
                (m_config.lateEveryN > 0u) && (((frameIndex + 1u) % m_config.lateEveryN) == 0u);

            const int64_t jitterTicks = (injectMiss || injectDrop)
                ? int64_t{ 0 }
                : NextJitterTicks(qpcFreq, rngState);
            int64_t deliveryTargetQpc = SaturatingAddInt64(frameNominalDeliveryQpc, jitterTicks);
            if (injectLate && lateDelayTicks > 0) {
                deliveryTargetQpc = SaturatingAddInt64(deliveryTargetQpc, lateDelayTicks);
            } else if (!injectMiss && !injectDrop && havePrevDelivery) {
                // M1: Prevent zero-sleep catch-up bursts after an injected late frame WITHOUT
                // shifting baseDeliveryQpc permanently. Enforce an elementary 2x catch-up rate
                // ceiling (minimum inter-frame gap = periodTicks / 2), draining any injected
                // stall smoothly back onto the nominal +0 ms schedule.
                const int64_t minRecoveryGap = (std::max)(int64_t{ 1 }, lastPeriodTicks / 2);
                const int64_t earliestNext = SaturatingAddInt64(prevDeliveryQpc, minRecoveryGap);
                if (deliveryTargetQpc < earliestNext) {
                    deliveryTargetQpc = earliestNext;
                }
            }

            SleepUntilQpc(deliveryTargetQpc, qpcFreq);
            if (m_stopRequested.load(std::memory_order_acquire)) break;

            if (formatChanged) {
                activeW = nextW;
                activeH = nextH;
                activeFps = nextFps;
                activeFmt = nextFmt;
                activeEotf = nextEotf;
                activeColorSpace = nextColorSpace;
                stepper.Reset(qpcFreq, activeFps);
                DebugLog::Log(
                    "VirtualCaptureDevice: format switch at frame=%llu segment=%u -> %ux%u %.3ffps fmt=%s",
                    static_cast<unsigned long long>(frameIndex),
                    nextSegmentId,
                    activeW, activeH, activeFps.Hz(), VirtualPixelFormatName(activeFmt));
                std::lock_guard<std::mutex> cbLock(m_callbackMutex);
                EmitVideoStateChange(
                    m_callbackHandler, runToken, activeW, activeH, activeFps,
                    activeFmt, activeEotf, activeColorSpace);
            }

            const int64_t periodTicks = stepper.NextPeriodTicks();
            lastPeriodTicks = periodTicks;
            scheduledCaptureTs = SaturatingAddInt64(scheduledCaptureTs, periodTicks);
            if (m_config.clockDriftPpm == 0.0) {
                baseDeliveryQpc = SaturatingAddInt64(baseDeliveryQpc, periodTicks);
            } else {
                const double scaled = static_cast<double>(periodTicks) * driftScale + driftTickRemainder;
                const int64_t whole = static_cast<int64_t>(std::floor(scaled));
                driftTickRemainder = scaled - static_cast<double>(whole);
                baseDeliveryQpc = SaturatingAddInt64(baseDeliveryQpc, (whole > 0) ? whole : 1);
            }

            const int64_t wakeQpc = static_cast<int64_t>(m_timingClock.TimingClockNow());
            if (!injectMiss && !injectDrop) {
                havePrevDelivery = true;
                prevDeliveryQpc = (wakeQpc > deliveryTargetQpc) ? wakeQpc : deliveryTargetQpc;
            }
            if (!(injectLate && lateDelayTicks > 0) && !injectMiss && !injectDrop) {
                if (wakeQpc > SaturatingAddInt64(deliveryTargetQpc, periodTicks)) {
                    m_behindCount.fetch_add(1, std::memory_order_relaxed);
                }
            }

            if (injectMiss) {
                const uint64_t totalMissed = m_missedCount.fetch_add(1, std::memory_order_relaxed) + 1u;
                ++windowMissed;
                if (ShouldLogPeriodicEvent(totalMissed)) {
                    DebugLog::Log(
                        "VirtualCaptureDevice: injected miss at frame=%llu total_missed=%llu",
                        static_cast<unsigned long long>(frameIndex),
                        static_cast<unsigned long long>(totalMissed));
                }
                ++frameIndex;
                continue;
            }
            if (injectDrop) {
                const uint64_t totalDropped = m_droppedCount.fetch_add(1, std::memory_order_relaxed) + 1u;
                ++windowMissed;
                if (ShouldLogPeriodicEvent(totalDropped)) {
                    DebugLog::Log(
                        "VirtualCaptureDevice: injected drop at frame=%llu total_injected_drops=%llu",
                        static_cast<unsigned long long>(frameIndex),
                        static_cast<unsigned long long>(totalDropped));
                }
                ++frameIndex;
                continue;
            }

            SlotBuffer* slot = nullptr;
            for (size_t attempt = 0; attempt < m_ringPool.size(); ++attempt) {
                SlotBuffer* candidate = m_ringPool[(ringIdx + attempt) % m_ringPool.size()].get();
                if (candidate && candidate->IsIdle()) {
                    slot = candidate;
                    ringIdx = (ringIdx + attempt + 1u) % m_ringPool.size();
                    break;
                }
            }
            if (!slot) {
                const uint64_t totalPoolDrops =
                    m_poolExhaustedCount.fetch_add(1, std::memory_order_relaxed) + 1u;
                ++windowMissed;
                if (ShouldLogPeriodicEvent(totalPoolDrops)) {
                    DebugLog::Log(
                        "VirtualCaptureDevice: POOL EXHAUSTED drop at frame=%llu ring_size=%zu "
                        "total_pool_exhausted=%llu",
                        static_cast<unsigned long long>(frameIndex),
                        m_ringPool.size(),
                        static_cast<unsigned long long>(totalPoolDrops));
                }
                ++frameIndex;
                continue;
            }

            const size_t requiredBytes = ComputeFrameByteSize(activeW, activeH, activeFmt);
            if (requiredBytes == 0u || requiredBytes > slot->Size()) {
                ReportDeliveryFault("frame byte size exceeds pre-allocated ring slot");
                m_stopRequested.store(true, std::memory_order_release);
                break;
            }

            if (useSequence && seqRec != nullptr) {
                CopySequenceFrameToSlot(
                    m_seqMappedBase + seqRec->payloadOffset, slot->Data(), *seqRec);
            } else {
                FillPattern(slot->Data(), activeW, activeH, activeFmt, frameIndex);
            }

            // M9: Timestamp strictly from scheduled frame time (never post-sleep/post-draw nowQpc).
            // M8: Never call SetSourceDiscontinuity — real cards do not set it; product detects gaps from timestamps.
            const int64_t offsetTicks = SignedMsToQpcTicks(
                static_cast<double>(m_frameOffsetMs.load(std::memory_order_acquire)), qpcFreq);
            const timingclocktime_t captureTs = static_cast<timingclocktime_t>(frameCaptureTs);
            const timingclocktime_t frameTs = static_cast<timingclocktime_t>(
                (std::max)(int64_t{ 0 }, SaturatingAddInt64(frameCaptureTs, offsetTicks)));

            VideoFrame frame(slot->Data(), frameIndex, frameTs, slot, captureTs);

            bool delivered = false;
            {
                std::lock_guard<std::mutex> cbLock(m_callbackMutex);
                if (!m_stopRequested.load(std::memory_order_acquire) && m_callbackHandler) {
                    m_callbackHandler->OnCaptureDeviceVideoFrame(this, runToken, frame);
                    // ICaptureDeviceCallback::OnCaptureDeviceVideoFrame returns void, so
                    // m_capturedCount / delivered= counts callback handoffs to the host, not
                    // post-ingress-accepted frames. Host !ingressLease rejections are logged
                    // by CVideoProcessorDlg::OnCaptureDeviceVideoFrame (VideoProcessorDlg.cpp:8447,8470).
                    m_capturedCount.fetch_add(1, std::memory_order_relaxed);
                    delivered = true;
                }
            }

            if (delivered) {
                ++windowDelivered;
                if (injectLate && lateDelayTicks > 0) {
                    m_lateCount.fetch_add(1, std::memory_order_relaxed);
                }
            }

            const int64_t nowQpc = static_cast<int64_t>(m_timingClock.TimingClockNow());
            if (statsWindowTicks > 0 && (nowQpc - windowStartQpc) >= statsWindowTicks) {
                const double windowSec = static_cast<double>(nowQpc - windowStartQpc) / safeFreq;
                const double achievedFps = (windowSec > 0.0)
                    ? (static_cast<double>(windowDelivered) / windowSec)
                    : 0.0;
                {
                    std::lock_guard<std::mutex> statsLock(m_statsMutex);
                    m_deliveryStats.expectedFps = activeFps.Hz();
                    m_deliveryStats.deliveredFps = achievedFps;
                    m_deliveryStats.windowSeconds = windowSec;
                    m_deliveryStats.recentMissedFrames = windowMissed;
                    m_deliveryStats.losslessRgb24Capture = false;
                }
                // Note: delivered= is cumulative callback handoffs for this run;
                // achieved_fps= and window_s= are per-5s-window on phase=periodic.
                DebugLog::Log(
                    "VirtualCaptureDevice: delivery stats phase=periodic delivered=%llu "
                    "achieved_fps=%.3f expected_fps=%.3f window_s=%.3f missed=%llu "
                    "injected_drops=%llu pool_exhausted_drops=%llu late=%llu behind_frames=%llu "
                    "max_held_buffers=%llu ring_size=%zu mode=%s run=%llu",
                    static_cast<unsigned long long>(m_capturedCount.load(std::memory_order_relaxed)),
                    achievedFps,
                    activeFps.Hz(),
                    windowSec,
                    static_cast<unsigned long long>(m_missedCount.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(m_droppedCount.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(m_poolExhaustedCount.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(m_lateCount.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(m_behindCount.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(MaxHeldBufferCount()),
                    m_ringPool.size(),
                    useSequence ? "sequence" : "synthetic",
                    static_cast<unsigned long long>(runToken));
                windowStartQpc = nowQpc;
                windowDelivered = 0u;
                windowMissed = 0u;
            }

            ++frameIndex;
        }

        const int64_t endQpc = static_cast<int64_t>(m_timingClock.TimingClockNow());
        const double totalSec = (endQpc > startQpc)
            ? (static_cast<double>(endQpc - startQpc) / safeFreq)
            : 0.0;
        const uint64_t totalDelivered = m_capturedCount.load(std::memory_order_acquire);
        const double totalAchievedFps = (totalSec > 0.0)
            ? (static_cast<double>(totalDelivered) / totalSec)
            : 0.0;
        {
            std::lock_guard<std::mutex> statsLock(m_statsMutex);
            m_deliveryStats.expectedFps = activeFps.Hz();
            m_deliveryStats.deliveredFps = totalAchievedFps;
            m_deliveryStats.windowSeconds = totalSec;
            m_deliveryStats.recentMissedFrames = VideoFrameMissedCount();
            m_deliveryStats.losslessRgb24Capture = false;
        }
        // Note: delivered= is cumulative callback handoffs for this run;
        // achieved_fps= and window_s= are cumulative run averages on phase=complete/stop.
        DebugLog::Log(
            "VirtualCaptureDevice: delivery stats phase=%s delivered=%llu "
            "achieved_fps=%.3f expected_fps=%.3f window_s=%.3f missed=%llu "
            "injected_drops=%llu pool_exhausted_drops=%llu late=%llu behind_frames=%llu "
            "max_held_buffers=%llu ring_size=%zu mode=%s run=%llu",
            reachedNaturalEnd ? "complete" : "stop",
            static_cast<unsigned long long>(totalDelivered),
            totalAchievedFps,
            activeFps.Hz(),
            totalSec,
            static_cast<unsigned long long>(m_missedCount.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(m_droppedCount.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(m_poolExhaustedCount.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(m_lateCount.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(m_behindCount.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(MaxHeldBufferCount()),
            m_ringPool.size(),
            useSequence ? "sequence" : "synthetic",
            static_cast<unsigned long long>(runToken));
    } catch (const std::exception& ex) {
        ReportDeliveryFault(std::string("exception: ") + ex.what());
        m_stopRequested.store(true, std::memory_order_release);
    } catch (...) {
        ReportDeliveryFault("unknown exception");
        m_stopRequested.store(true, std::memory_order_release);
    }
}

} } } // namespace Vpv::SoakV3::VirtualCapture
