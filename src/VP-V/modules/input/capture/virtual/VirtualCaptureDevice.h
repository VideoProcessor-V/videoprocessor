#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <ACaptureDevice.h>
#include <CaptureInput.h>
#include <ITimingClock.h>
#include <VideoFrame.h>
#include <VP-V/modules/input/capture/virtual/VirtualCaptureConfig.h>

namespace Vpv { namespace SoakV3 { namespace VirtualCapture {

class QpcTimingClock final : public ITimingClock {
public:
    QpcTimingClock();
    ~QpcTimingClock() = default;

    timingclocktime_t TimingClockNow() override;
    timingclocktime_t TimingClockTicksPerSecond() const override;
    const TCHAR* TimingClockDescription() override;

private:
    timingclocktime_t m_ticksPerSecond = 1;
};

class VirtualCaptureDevice final : public ACaptureDevice {
public:
    explicit VirtualCaptureDevice(const VirtualCaptureConfig& config);
    virtual ~VirtualCaptureDevice();

    VirtualCaptureDevice(const VirtualCaptureDevice&) = delete;
    VirtualCaptureDevice& operator=(const VirtualCaptureDevice&) = delete;

    // IUnknown
    HRESULT QueryInterface(REFIID iid, LPVOID* ppv) override;
    ULONG AddRef() override;
    ULONG Release() override;

    // ACaptureDevice — all 13 pure-virtual methods (verified verbatim against ACaptureDevice.h)
    void SetCallbackHandler(ICaptureDeviceCallback* handler) override;
    CString GetName() override;
    bool CanCapture() override;
    void StartCapture(CaptureRunToken captureRunToken) override;
    void StopCapture() override;
    CaptureInputId CurrentCaptureInputId() override;
    CaptureInputs SupportedCaptureInputs() override;
    void SetCaptureInput(const CaptureInputId inputId) override;
    ITimingClock* GetTimingClock() override;
    void SetFrameOffsetMs(int offsetMs) override;
    double HardwareLatencyMs() const override;
    uint64_t VideoFrameCapturedCount() const override;
    uint64_t VideoFrameMissedCount() const override;

    // ACaptureDevice — all 3 optional overrides
    void SetRawRgbTunnelCapture(bool enabled) override;
    void SetNativeP210Capture(bool enabled) override;
    bool GetCaptureDeliveryStats(CaptureDeliveryStats& stats) const override;

private:
    class SlotBuffer final : public IUnknown {
    public:
        SlotBuffer() = default;
        ~SlotBuffer() = default;

        void Allocate(size_t byteSize);
        uint8_t* Data() noexcept { return m_bytes.data(); }
        const uint8_t* Data() const noexcept { return m_bytes.data(); }
        size_t Size() const noexcept { return m_bytes.size(); }

        HRESULT QueryInterface(REFIID iid, LPVOID* ppv) override;
        ULONG AddRef() override;
        ULONG Release() override;

        bool IsIdle() const noexcept {
            return (m_state.load(std::memory_order_acquire) & kConsumerRefMask) == 0u;
        }

        static constexpr uint64_t kPoolOwnedBit = uint64_t{ 1 } << 63;
        static constexpr uint64_t kConsumerRefMask = 0xFFFFFFFFull;

        // Bit 63 tracks pool ownership; low 32 bits track COM consumer refs so Release()
        // returns 0 when the last consumer drops its ref (VideoFrame::SourceBufferRelease
        // contract) while keeping SlotBuffer alive past ~VirtualCaptureDevice until both
        // pool ownership and all consumer refs are released.
        std::atomic<uint64_t> m_state{ kPoolOwnedBit };

    private:
        std::vector<uint8_t> m_bytes;
    };

    struct PoolSlotDeleter {
        void operator()(SlotBuffer* slot) const noexcept {
            if (!slot) return;
            uint64_t cur = slot->m_state.load(std::memory_order_acquire);
            for (;;) {
                if ((cur & SlotBuffer::kPoolOwnedBit) == 0u) return;
                const uint64_t next = cur & ~SlotBuffer::kPoolOwnedBit;
                if (slot->m_state.compare_exchange_weak(
                        cur, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    if (next == 0u) delete slot;
                    return;
                }
            }
        }
    };
    using PoolSlotPtr = std::unique_ptr<SlotBuffer, PoolSlotDeleter>;

    void DeliveryThreadMain(CaptureRunToken runToken);
    void EmitVideoStateChange(ICaptureDeviceCallback* cb,
                              CaptureRunToken runToken,
                              uint32_t width,
                              uint32_t height,
                              const filesource::RationalRate& fps);
    void FillPattern(uint8_t* dst,
                     uint32_t width,
                     uint32_t height,
                     VirtualPixelFormat format,
                     uint64_t frameIndex) const noexcept;
    void SleepUntilQpc(int64_t targetQpc, int64_t qpcFreq) const noexcept;
    int64_t NextJitterTicks(int64_t qpcFreq, uint64_t& rngState) const noexcept;
    static size_t ComputeFrameByteSize(uint32_t width,
                                       uint32_t height,
                                       VirtualPixelFormat format) noexcept;

    const VirtualCaptureConfig m_config;
    std::atomic<ULONG> m_refCount{ 1 };
    QpcTimingClock m_timingClock;

    mutable std::mutex m_callbackMutex;
    ICaptureDeviceCallback* m_callbackHandler = nullptr;

    std::mutex m_stopJoinMutex;
    std::mutex m_lifecycleMutex;
    std::thread m_deliveryThread;
    std::atomic<bool> m_stopRequested{ false };
    std::atomic<bool> m_running{ false };

    std::atomic<CaptureInputId> m_currentInputId{ 1 };
    std::atomic<int> m_frameOffsetMs{ 0 };
    std::atomic<bool> m_rawRgbTunnel{ false };
    std::atomic<bool> m_nativeP210{ false };

    std::atomic<uint64_t> m_capturedCount{ 0 };
    std::atomic<uint64_t> m_missedCount{ 0 };
    std::atomic<uint64_t> m_droppedCount{ 0 };
    std::atomic<uint64_t> m_lateCount{ 0 };
    std::atomic<uint64_t> m_poolExhaustedCount{ 0 };

    std::vector<PoolSlotPtr> m_ringPool;
    size_t m_maxSlotBytes = 0;
};

} } } // namespace Vpv::SoakV3::VirtualCapture
