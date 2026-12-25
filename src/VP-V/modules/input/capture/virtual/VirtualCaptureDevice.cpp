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
// Advances targetQpc by (qpcFreq * fps.denominator) / fps.numerator carrying remainder in [0, fps.numerator).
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
        const uint64_t next = (cur & ~kConsumerRefMask) | static_cast<uint64_t>(remaining);
        if (m_state.compare_exchange_weak(
                cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (next == 0u) {
                delete this;
            }
            return remaining;
        }
    }
}

// SlotBuffer::ReleasePoolRef is defined inline in VirtualCaptureDevice.h.

// ---------------------------------------------------------------------------
// VirtualCaptureDevice
// ---------------------------------------------------------------------------

VirtualCaptureDevice::VirtualCaptureDevice(const VirtualCaptureConfig& config)
    : m_config(config)
    , m_currentInputId(config.inputId) {
    if (!IsValidVirtualCaptureConfig(m_config)) {
        return;
    }
    const uint32_t poolCount = (m_config.ringBufferCount < 2u) ? 2u : m_config.ringBufferCount;
    const size_t primaryBytes = ComputeFrameByteSize(
        m_config.width, m_config.height, m_config.pixelFormat);
    const size_t switchBytes = (m_config.formatSwitchAfterFrames > 0u)
        ? ComputeFrameByteSize(m_config.switchWidth, m_config.switchHeight, m_config.pixelFormat)
        : 0u;
    if (primaryBytes == 0u || (m_config.formatSwitchAfterFrames > 0u && switchBytes == 0u)) {
        return;
    }
    m_maxSlotBytes = (std::max)(primaryBytes, switchBytes);
    m_ringPool.reserve(poolCount);
    for (uint32_t i = 0; i < poolCount; ++i) {
        PoolSlotPtr slot(new SlotBuffer());
        slot->Allocate(m_maxSlotBytes);
        m_ringPool.push_back(std::move(slot));
    }
}

VirtualCaptureDevice::~VirtualCaptureDevice() {
    StopCapture();
    SetCallbackHandler(nullptr);
    m_ringPool.clear();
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
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_callbackHandler = handler;
}

CString VirtualCaptureDevice::GetName() {
    const std::wstring tagged = EnsureVirtualCaptureTag(m_config.deviceName);
    return CString(tagged.c_str());
}

bool VirtualCaptureDevice::CanCapture() {
    return IsValidVirtualCaptureConfig(m_config) &&
           m_maxSlotBytes > 0u &&
           !m_ringPool.empty();
}

void VirtualCaptureDevice::StartCapture(CaptureRunToken captureRunToken) {
    std::lock_guard<std::mutex> joinLock(m_stopJoinMutex);
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    if (m_running.load(std::memory_order_acquire)) return;
    if (!CanCapture()) return;

    m_stopRequested.store(false, std::memory_order_release);
    m_capturedCount.store(0, std::memory_order_release);
    m_missedCount.store(0, std::memory_order_release);
    m_droppedCount.store(0, std::memory_order_release);
    m_lateCount.store(0, std::memory_order_release);
    m_poolExhaustedCount.store(0, std::memory_order_release);

    // Hold m_callbackMutex across thread launch so:
    // 1) If std::thread throws, m_running stays false and CAPTURING is never emitted.
    // 2) Once launched, m_running=true and CAPTURING are always delivered before
    //    DeliveryThreadMain can emit VideoStateChange or frames.
    std::lock_guard<std::mutex> cbLock(m_callbackMutex);
    m_deliveryThread = std::thread(&VirtualCaptureDevice::DeliveryThreadMain, this, captureRunToken);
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
    const bool wasRunning = m_running.exchange(false, std::memory_order_acq_rel);
    if (wasRunning) {
        std::lock_guard<std::mutex> cbLock(m_callbackMutex);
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
    return m_missedCount.load(std::memory_order_acquire);
}

void VirtualCaptureDevice::SetRawRgbTunnelCapture(bool enabled) {
    m_rawRgbTunnel.store(enabled, std::memory_order_release);
}

void VirtualCaptureDevice::SetNativeP210Capture(bool enabled) {
    m_nativeP210.store(enabled, std::memory_order_release);
}

bool VirtualCaptureDevice::GetCaptureDeliveryStats(CaptureDeliveryStats& stats) const {
    stats.expectedFps = m_config.fps.Hz();
    stats.deliveredFps = 0.0;
    stats.windowSeconds = 0.0;
    stats.recentMissedFrames = m_missedCount.load(std::memory_order_acquire) +
                               m_droppedCount.load(std::memory_order_acquire);
    stats.losslessRgb24Capture = false;
    return true;
}

size_t VirtualCaptureDevice::ComputeFrameByteSize(uint32_t width,
                                                  uint32_t height,
                                                  VirtualPixelFormat format) noexcept {
    if (width == 0u || height == 0u) return 0u;
    if (format == VirtualPixelFormat::P010 && ((width & 1u) != 0u || (height & 1u) != 0u)) {
        return 0u;
    }
    const uint64_t w = static_cast<uint64_t>(width);
    const uint64_t h = static_cast<uint64_t>(height);
    const uint64_t pixels = w * h;
    uint64_t totalBytes = 0u;
    if (format == VirtualPixelFormat::P010) {
        // Y plane (2 bytes/pixel) + 4:2:0 interleaved 16-bit UV plane (1 byte/pixel average) = 3 * w * h.
        if (pixels > ((std::numeric_limits<uint64_t>::max)() / 3u)) return 0u;
        totalBytes = pixels * 3u;
    } else {
        if (pixels > ((std::numeric_limits<uint64_t>::max)() / 4u)) return 0u;
        totalBytes = pixels * 4u;
    }
    if (totalBytes > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) {
        return 0u;
    }
    return static_cast<size_t>(totalBytes);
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
    // P010: 10-bit studio-range moving luma bars with neutral chroma (512 << 6)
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
    const size_t uvCount = static_cast<size_t>(width) * (height / 2u);
    const uint16_t neutralChroma = static_cast<uint16_t>(512u << 6);
    for (size_t i = 0; i < uvCount; ++i) {
        uvPlane[i] = neutralChroma;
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
                                                const filesource::RationalRate& fps) {
    if (!cb || m_stopRequested.load(std::memory_order_acquire)) return;
    VideoStateComPtr state = new VideoState();
    state->valid = true;
    state->displayMode = std::make_shared<DisplayMode>(
        width, height, false, fps.numerator, fps.denominator);
    state->videoFrameEncoding = (m_config.pixelFormat == VirtualPixelFormat::P010)
        ? VideoFrameEncoding::P010
        : VideoFrameEncoding::BGRA_8BIT;
    if (m_stopRequested.load(std::memory_order_acquire)) return;
    cb->OnCaptureDeviceVideoStateChange(this, runToken, state);
}

void VirtualCaptureDevice::DeliveryThreadMain(CaptureRunToken runToken) {
    try {
        const int64_t qpcFreq = static_cast<int64_t>(m_timingClock.TimingClockTicksPerSecond());
        const int64_t hwLatencyTicks = MsToQpcTicks(m_config.hwLatencyMs, qpcFreq);
        const int64_t lateDelayTicks = MsToQpcTicks(m_config.lateDelayMs, qpcFreq);

        uint32_t activeW = m_config.width;
        uint32_t activeH = m_config.height;
        filesource::RationalRate activeFps = m_config.fps;
        bool switchedFormat = false;

        RationalQpcStepper stepper;
        stepper.Reset(qpcFreq, activeFps);

        {
            std::lock_guard<std::mutex> cbLock(m_callbackMutex);
            EmitVideoStateChange(m_callbackHandler, runToken, activeW, activeH, activeFps);
        }

        int64_t nextFrameQpc = static_cast<int64_t>(m_timingClock.TimingClockNow());
        uint64_t rngState = m_config.seed;
        uint64_t frameIndex = 0;
        size_t ringIdx = 0;
        bool pendingDiscontinuity = false;

        while (!m_stopRequested.load(std::memory_order_acquire)) {
            if (!switchedFormat &&
                m_config.formatSwitchAfterFrames > 0u &&
                frameIndex == m_config.formatSwitchAfterFrames) {
                switchedFormat = true;
                activeW = m_config.switchWidth;
                activeH = m_config.switchHeight;
                activeFps = m_config.switchFps;
                stepper.Reset(qpcFreq, activeFps);
                pendingDiscontinuity = true;
                std::lock_guard<std::mutex> cbLock(m_callbackMutex);
                EmitVideoStateChange(m_callbackHandler, runToken, activeW, activeH, activeFps);
            }

            const int64_t jitterTicks = NextJitterTicks(qpcFreq, rngState);
            int64_t targetQpc = nextFrameQpc + jitterTicks;
            if (m_config.lateEveryN > 0u && ((frameIndex + 1u) % m_config.lateEveryN) == 0u) {
                targetQpc += lateDelayTicks;
                m_lateCount.fetch_add(1, std::memory_order_relaxed);
            }

            SleepUntilQpc(targetQpc, qpcFreq);
            if (m_stopRequested.load(std::memory_order_acquire)) break;

            nextFrameQpc += stepper.NextPeriodTicks();

            if (m_config.missEveryN > 0u && ((frameIndex + 1u) % m_config.missEveryN) == 0u) {
                m_missedCount.fetch_add(1, std::memory_order_relaxed);
                pendingDiscontinuity = true;
                ++frameIndex;
                continue;
            }
            if (m_config.dropEveryN > 0u && ((frameIndex + 1u) % m_config.dropEveryN) == 0u) {
                m_droppedCount.fetch_add(1, std::memory_order_relaxed);
                pendingDiscontinuity = true;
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
                m_poolExhaustedCount.fetch_add(1, std::memory_order_relaxed);
                pendingDiscontinuity = true;
                ++frameIndex;
                continue;
            }

            const size_t requiredBytes = ComputeFrameByteSize(activeW, activeH, m_config.pixelFormat);
            if (requiredBytes == 0u || requiredBytes > slot->Size()) {
                m_stopRequested.store(true, std::memory_order_release);
                break;
            }

            FillPattern(slot->Data(), activeW, activeH, m_config.pixelFormat, frameIndex);

            const int64_t nowQpc = static_cast<int64_t>(m_timingClock.TimingClockNow());
            const int64_t offsetTicks = MsToQpcTicks(
                static_cast<double>(m_frameOffsetMs.load(std::memory_order_acquire)), qpcFreq);
            const timingclocktime_t captureTs = static_cast<timingclocktime_t>(
                (std::max)(int64_t{ 0 }, nowQpc - hwLatencyTicks));
            const timingclocktime_t frameTs = static_cast<timingclocktime_t>(
                (std::max)(int64_t{ 0 }, nowQpc - hwLatencyTicks + offsetTicks));

            VideoFrame frame(slot->Data(), frameIndex, frameTs, slot, captureTs);
            if (pendingDiscontinuity) {
                frame.SetSourceDiscontinuity(true);
                pendingDiscontinuity = false;
            }

            {
                std::lock_guard<std::mutex> cbLock(m_callbackMutex);
                if (!m_stopRequested.load(std::memory_order_acquire) && m_callbackHandler) {
                    m_callbackHandler->OnCaptureDeviceVideoFrame(this, runToken, frame);
                    m_capturedCount.fetch_add(1, std::memory_order_relaxed);
                }
            }

            ++frameIndex;
        }
    } catch (const std::exception& ex) {
        m_stopRequested.store(true, std::memory_order_release);
        try {
            DebugLog::Log("VirtualCaptureDevice: delivery thread exception contained: %s", ex.what());
        } catch (...) {}
    } catch (...) {
        m_stopRequested.store(true, std::memory_order_release);
        try {
            DebugLog::Log("VirtualCaptureDevice: delivery thread unknown exception contained");
        } catch (...) {}
    }
}

} } } // namespace Vpv::SoakV3::VirtualCapture
