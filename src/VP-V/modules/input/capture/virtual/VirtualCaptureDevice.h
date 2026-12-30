#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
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
    // Locking contract: m_callbackMutex serializes all ICaptureDeviceCallback invocations and
    // SetCallbackHandler, guaranteeing strict state ordering (READY/CAPTURING/VideoState/Frame/Error)
    // and zero callbacks after SetCallbackHandler(nullptr) returns. Callbacks must not synchronously
    // re-enter StartCapture/StopCapture/SetCallbackHandler (matching VideoProcessorDlg PostMessage handlers).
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
    // Counts callback invocations handed off to ICaptureDeviceCallback::OnCaptureDeviceVideoFrame
    // (which returns void). Host-side ingress rejections (when !ingressLease) are invisible here
    // and logged separately by CVideoProcessorDlg::OnCaptureDeviceVideoFrame
    // ("Capture frame ingress rejected" / "Capture frame ingress recovered").
    uint64_t VideoFrameCapturedCount() const override;
    uint64_t VideoFrameMissedCount() const override;

    // ACaptureDevice — all 3 optional overrides
    void SetRawRgbTunnelCapture(bool enabled) override;
    void SetNativeP210Capture(bool enabled) override;
    bool GetCaptureDeliveryStats(CaptureDeliveryStats& stats) const override;

    // Distinct diagnostic counters for soak harness & tests (S9 / S10).
    uint64_t InjectedMissedCount() const noexcept {
        return m_missedCount.load(std::memory_order_acquire);
    }
    uint64_t InjectedDropCount() const noexcept {
        return m_droppedCount.load(std::memory_order_acquire);
    }
    uint64_t PoolExhaustedDropCount() const noexcept {
        return m_poolExhaustedCount.load(std::memory_order_acquire);
    }
    uint64_t LateDeliveryCount() const noexcept {
        return m_lateCount.load(std::memory_order_acquire);
    }
    uint64_t BehindScheduleCount() const noexcept {
        return m_behindCount.load(std::memory_order_acquire);
    }
    uint64_t MaxHeldBufferCount() const noexcept {
        return m_heldTracker ? m_heldTracker->maxHeld.load(std::memory_order_acquire) : 0u;
    }
    uint64_t CurrentHeldBufferCount() const noexcept {
        return m_heldTracker ? m_heldTracker->currentHeld.load(std::memory_order_acquire) : 0u;
    }
    size_t RingPoolSize() const noexcept {
        return m_ringPool.size();
    }
    bool IsUsingPreparedSequence() const noexcept {
        return !m_sequenceFrames.empty() && m_seqMappedBase != nullptr;
    }
    size_t PreparedSequenceFrameCount() const noexcept {
        return m_sequenceFrames.size();
    }
    std::string LastFailureError() const {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        return m_lastFailureError;
    }

private:
    // Shared across VirtualCaptureDevice and every SlotBuffer so consumer Release()
    // callbacks can safely decrement held count even after ~VirtualCaptureDevice.
    struct HeldBufferTracker {
        std::atomic<uint64_t> currentHeld{ 0 };
        std::atomic<uint64_t> maxHeld{ 0 };

        void NoteAcquired() noexcept {
            const uint64_t cur = currentHeld.fetch_add(1u, std::memory_order_acq_rel) + 1u;
            uint64_t prev = maxHeld.load(std::memory_order_acquire);
            while (cur > prev &&
                   !maxHeld.compare_exchange_weak(
                       prev, cur, std::memory_order_acq_rel, std::memory_order_acquire)) {}
        }

        void NoteReleased() noexcept {
            uint64_t cur = currentHeld.load(std::memory_order_acquire);
            while (cur > 0u &&
                   !currentHeld.compare_exchange_weak(
                       cur, cur - 1u, std::memory_order_acq_rel, std::memory_order_acquire)) {}
        }

        void ResetPeakToCurrent() noexcept {
            const uint64_t cur = currentHeld.load(std::memory_order_acquire);
            maxHeld.store(cur, std::memory_order_release);
        }
    };

    class SlotBuffer final : public IUnknown {
    public:
        explicit SlotBuffer(std::shared_ptr<HeldBufferTracker> tracker = nullptr) noexcept
            : m_tracker(std::move(tracker)) {}
        ~SlotBuffer() = default;

        void Allocate(size_t byteSize);
        uint8_t* Data() noexcept { return m_bytes.data(); }
        const uint8_t* Data() const noexcept { return m_bytes.data(); }
        size_t Size() const noexcept { return m_bytes.size(); }

        HRESULT QueryInterface(REFIID iid, LPVOID* ppv) override;
        ULONG AddRef() override;
        ULONG Release() override;

        bool IsIdle() const noexcept {
            return (m_state.load(std::memory_order_acquire) & (kConsumerRefMask | kReleasingBit)) == 0u;
        }

        static constexpr uint64_t kPoolOwnedBit = uint64_t{ 1 } << 63;
        static constexpr uint64_t kReleasingBit = uint64_t{ 1 } << 62;
        static constexpr uint64_t kConsumerRefMask = 0xFFFFFFFFull;

        // Bit 63 tracks pool ownership; bit 62 pins the slot non-idle while Release()
        // executes m_tracker->NoteReleased() so the delivery thread can never re-acquire
        // the slot and over-count currentHeld/maxHeld above ring_size; low 32 bits track
        // COM consumer refs so Release() returns 0 when the last consumer drops its ref
        // while keeping SlotBuffer alive until pool ownership, releasing bit, and all
        // consumer refs reach 0.
        std::atomic<uint64_t> m_state{ kPoolOwnedBit };

    private:
        std::shared_ptr<HeldBufferTracker> m_tracker;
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

    bool LoadPreparedSequence(size_t& outMaxSlotBytes, std::string& outError);
    void ClosePreparedSequence() noexcept;
    void CopySequenceFrameToSlot(const uint8_t* src,
                                 uint8_t* dst,
                                 const VirtualSequenceFrameRecord& rec) const noexcept;
    void ReportDeliveryFault(const std::string& reason);

    void DeliveryThreadMain(CaptureRunToken runToken);
    void EmitVideoStateChange(ICaptureDeviceCallback* cb,
                              CaptureRunToken runToken,
                              uint32_t width,
                              uint32_t height,
                              const filesource::RationalRate& fps,
                              VirtualPixelFormat format,
                              uint32_t eotfRaw,
                              uint32_t colorSpaceRaw);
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
    static VideoFrameEncoding ToVideoFrameEncoding(VirtualPixelFormat format) noexcept;

    VirtualCaptureConfig m_config;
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
    std::atomic<uint64_t> m_behindCount{ 0 };

    mutable std::mutex m_statsMutex;
    CaptureDeliveryStats m_deliveryStats{};
    std::string m_lastFailureError;

    std::shared_ptr<HeldBufferTracker> m_heldTracker;
    std::vector<PoolSlotPtr> m_ringPool;
    size_t m_maxSlotBytes = 0;

    // Memory-mapped prepared sequence state (M5). Closed in ~VirtualCaptureDevice after join.
    bool m_sequenceLoadFailed = false;
    HANDLE m_seqFileHandle = INVALID_HANDLE_VALUE;
    HANDLE m_seqMappingHandle = nullptr;
    const uint8_t* m_seqMappedBase = nullptr;
    uint64_t m_seqFileSize = 0;
    std::vector<VirtualSequenceFrameRecord> m_sequenceFrames;
};

} } } // namespace Vpv::SoakV3::VirtualCapture
