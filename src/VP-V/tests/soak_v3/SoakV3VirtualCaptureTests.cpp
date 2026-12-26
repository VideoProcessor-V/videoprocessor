#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <afxwin.h>
#include <atlbase.h>
#include <streams.h>

#include "CppUnitTest.h"
#include "SoakV3SceneGenerator.h"
#include "SoakV3Stamp.h"
#include <VP-V/modules/input/capture/virtual/VirtualCaptureDevice.h>
#include <VP-V/modules/input/capture/virtual/VirtualCaptureDeviceDiscoverer.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace Vpv::SoakV3;
using namespace Vpv::SoakV3::VirtualCapture;

namespace {

std::filesystem::path MakeTempDir(const wchar_t* tag) {
    const auto base = std::filesystem::temp_directory_path();
    const auto stamp = static_cast<unsigned long long>(GetTickCount64());
    const auto pid = static_cast<unsigned long>(GetCurrentProcessId());
    const auto dir = base / (std::wstring(L"vp_soak_vcd_") + tag + L"_" +
                             std::to_wstring(pid) + L"_" + std::to_wstring(stamp));
    std::filesystem::create_directories(dir);
    return dir;
}

struct TempDirGuard {
    std::filesystem::path dir;
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

struct CapturedRawFrame {
    uint64_t counter = 0;
    timingclocktime_t timestamp = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bytes;
};

class RecordingCaptureCallback final : public ICaptureDeviceCallback {
public:
    explicit RecordingCaptureCallback(size_t retainCount = 0u)
        : m_retainCount(retainCount) {}

    ~RecordingCaptureCallback() {
        ReleaseRetainedFrames();
    }

    void OnCaptureDeviceState(CaptureDeviceState state) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_states.push_back(state);
        if (state == CAPTUREDEVICESTATE_READY && m_sawCapturing) {
            m_done = true;
            m_cv.notify_all();
        }
        if (state == CAPTUREDEVICESTATE_CAPTURING) {
            m_sawCapturing = true;
        }
    }

    void OnCaptureDeviceCardStateChange(CaptureDeviceCardStateComPtr) override {}

    void OnCaptureDeviceVideoStateChange(
        ACaptureDevice*,
        CaptureRunToken,
        VideoStateComPtr state) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (state && state->displayMode) {
            m_lastW = state->displayMode->FrameWidth();
            m_lastH = state->displayMode->FrameHeight();
            m_lastBytesPerFrame = static_cast<size_t>(state->BytesPerFrame());
        }
        ++m_videoStateCount;
    }

    void OnCaptureDeviceVideoFrame(
        ACaptureDevice*,
        CaptureRunToken,
        VideoFrame& frame) override
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        CapturedRawFrame rec;
        rec.counter = frame.GetCounter();
        rec.timestamp = frame.GetTimingTimestamp();
        rec.width = m_lastW;
        rec.height = m_lastH;
        if (frame.GetData() && m_lastBytesPerFrame > 0u) {
            rec.bytes.resize(m_lastBytesPerFrame);
            std::memcpy(rec.bytes.data(), frame.GetData(), m_lastBytesPerFrame);
        }
        m_frames.push_back(std::move(rec));

        if (m_retainedFrames.size() < m_retainCount) {
            VideoFrame held = frame;
            held.SourceBufferAddRef();
            m_retainedFrames.push_back(held);
        }
        m_cv.notify_all();
    }

    void OnCaptureDeviceError(const CString& msg) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_errors.push_back(std::wstring(msg.GetString()));
        m_done = true;
        m_cv.notify_all();
    }

    bool WaitUntilDone(int timeoutMs) {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                             [this]() { return m_done; });
    }

    bool WaitForFrameCount(size_t target, int timeoutMs) {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                             [this, target]() { return m_frames.size() >= target || m_done; });
    }

    void ReleaseRetainedFrames() {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (VideoFrame& f : m_retainedFrames) {
            f.SourceBufferRelease();
        }
        m_retainedFrames.clear();
    }

    std::vector<CapturedRawFrame> SnapshotFrames() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_frames;
    }

    std::vector<std::wstring> SnapshotErrors() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_errors;
    }

    size_t VideoStateCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_videoStateCount;
    }

private:
    size_t m_retainCount = 0u;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    uint32_t m_lastW = 0u;
    uint32_t m_lastH = 0u;
    size_t m_lastBytesPerFrame = 0u;
    size_t m_videoStateCount = 0u;
    bool m_sawCapturing = false;
    bool m_done = false;
    std::vector<CaptureDeviceState> m_states;
    std::vector<CapturedRawFrame> m_frames;
    std::vector<VideoFrame> m_retainedFrames;
    std::vector<std::wstring> m_errors;
};

void ExtractBgraLuma(const std::vector<uint8_t>& bgra,
                     uint32_t w,
                     uint32_t h,
                     std::vector<uint16_t>& outLuma) {
    outLuma.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (uint32_t y = 0u; y < h; ++y) {
        const uint8_t* row = bgra.data() + static_cast<size_t>(y) * w * 4u;
        for (uint32_t x = 0u; x < w; ++x) {
            const double b = static_cast<double>(row[x * 4u + 0u]);
            const double g = static_cast<double>(row[x * 4u + 1u]);
            const double r = static_cast<double>(row[x * 4u + 2u]);
            const long l = std::lround(0.2126 * r + 0.7152 * g + 0.0722 * b);
            outLuma[static_cast<size_t>(y) * w + x] =
                static_cast<uint16_t>((std::max)(0L, (std::min)(255L, l)));
        }
    }
}

} // namespace

namespace SoakV3Tests {

TEST_CLASS(SoakV3VirtualCaptureTests) {
public:
    TEST_METHOD(PreparedSequencePlaybackDeliversValidStampedFrames) {
        TempDirGuard guard{ MakeTempDir(L"seq_play") };
        const std::filesystem::path seqPath = guard.dir / L"stamped_640x360.vpvseq";
        const std::filesystem::path manifestPath = guard.dir / L"stamped_640x360.json";

        SceneConfig sc{};
        sc.seed = 0x50A3000100000011ULL;
        sc.width = 640u;
        sc.height = 360u;
        sc.format = PixelFormat::BGRA8;
        sc.range = SignalRange::Full;
        sc.signalType = SignalType::SDR;
        sc.cadenceMode = CadenceMode::Fps60;
        sc.primitive = ScenePrimitive::PanConstant;
        sc.sequenceLength = 10u;
        sc.embedStamp = true;

        SoakV3SceneGenerator gen(sc);
        Assert::IsTrue(
            gen.WritePreparedSequence(seqPath.string(), manifestPath.string(), 10u, false),
            L"WritePreparedSequence must produce a valid VPVSEQ01 file and manifest");

        VirtualCaptureConfig cfg{};
        cfg.sequenceFile = seqPath.wstring();
        cfg.manifestFile = manifestPath.wstring();
        cfg.loopSequence = false;
        cfg.loopSequenceExplicit = true;
        cfg.ringBufferCount = 16u;
        cfg.width = 640u;
        cfg.height = 360u;
        cfg.fps = filesource::RationalRate{ 60u, 1u };
        cfg.pixelFormat = VirtualPixelFormat::BGRA8;

        struct DeviceGuard {
            VirtualCaptureDevice* p = nullptr;
            explicit DeviceGuard(VirtualCaptureDevice* ptr) : p(ptr) {}
            ~DeviceGuard() { if (p) p->Release(); }
            VirtualCaptureDevice* operator->() const { return p; }
        };
        DeviceGuard dev(new VirtualCaptureDevice(cfg));
        Assert::IsTrue(dev->CanCapture(), L"VirtualCaptureDevice must load prepared .vpvseq cleanly");
        Assert::IsTrue(dev->IsUsingPreparedSequence(), L"Feeder must report prepared sequence mode");
        Assert::AreEqual(size_t{ 10 }, dev->PreparedSequenceFrameCount(),
                         L"Prepared sequence frame count must match generated sequence");

        RecordingCaptureCallback cb;
        dev->SetCallbackHandler(&cb);
        dev->StartCapture(1u);
        Assert::IsTrue(cb.WaitUntilDone(5000), L"Finite 10-frame sequence at 60 fps must finish within 5 s");
        dev->StopCapture();
        dev->SetCallbackHandler(nullptr);

        Assert::AreEqual(size_t{ 0 }, cb.SnapshotErrors().size(), L"Zero capture errors expected");
        Assert::IsTrue(cb.VideoStateCount() >= 1u, L"VideoStateChange must fire before frames");
        Assert::AreEqual(uint64_t{ 0 }, dev->PoolExhaustedDropCount(), L"Zero pool exhaustion expected");
        Assert::AreEqual(uint64_t{ 0 }, dev->VideoFrameMissedCount(), L"Zero missed frames expected");
        Assert::IsTrue(dev->MaxHeldBufferCount() >= 1u, L"MaxHeldBufferCount must record live deliveries");
        Assert::AreEqual(uint64_t{ 0 }, dev->CurrentHeldBufferCount(),
                         L"All buffers must be released after delivery");

        const auto frames = cb.SnapshotFrames();
        Assert::AreEqual(size_t{ 10 }, frames.size(), L"All 10 stamped frames must be delivered");

        StampLayout layout{};
        Assert::IsTrue(MakeStampLayout(640u, 360u, layout));
        const StampLevels levels = ComputeModerateLevels(Vpv::SoakV3::BitDepth::B8, RangeMode::Full);
        CoordTransform direct{};
        direct.kind = CoordTransformKind::Direct;
        const std::vector<ManifestBox> noOcclusions;

        std::vector<uint16_t> luma;
        for (size_t i = 0; i < frames.size(); ++i) {
            Assert::AreEqual(uint32_t{ 640 }, frames[i].width);
            Assert::AreEqual(uint32_t{ 360 }, frames[i].height);
            if (i > 0u) {
                Assert::IsTrue(frames[i].timestamp > frames[i - 1u].timestamp,
                               L"Scheduled capture timestamps must be strictly increasing");
            }
            ExtractBgraLuma(frames[i].bytes, frames[i].width, frames[i].height, luma);
            const DecodeOutcome dec = DecodeDualStampLuma(
                luma.data(), frames[i].width, frames[i].width, frames[i].height,
                layout, direct, noOcclusions, levels.minContrastAbs);
            Assert::AreEqual(
                static_cast<int>(DecodeStatus::OkBothCopies),
                static_cast<int>(dec.status),
                L"Every delivered frame from VirtualCaptureDevice must decode both stamp copies");
            Assert::AreEqual(static_cast<uint32_t>(i), dec.resolved.frameIndex,
                             L"Decoded stamp frameIndex must match sequence order");
        }
    }

    TEST_METHOD(HeldBufferHighWaterMarkTrackedAndPoolExhaustionDetected) {
        VirtualCaptureConfig cfg{};
        cfg.width = 160u;
        cfg.height = 120u;
        cfg.fps = filesource::RationalRate{ 60u, 1u };
        cfg.pixelFormat = VirtualPixelFormat::BGRA8;
        cfg.ringBufferCount = 12u;
        cfg.maxFrames = 10u;

        // Positive case: retain 5 buffers simultaneously out of 12 -> max_held_buffers >= 5, 0 exhaustion.
        {
            struct DeviceGuard {
                VirtualCaptureDevice* p = nullptr;
                explicit DeviceGuard(VirtualCaptureDevice* ptr) : p(ptr) {}
                ~DeviceGuard() { if (p) p->Release(); }
                VirtualCaptureDevice* operator->() const { return p; }
            };
            DeviceGuard dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            Assert::AreEqual(size_t{ 12 }, dev->RingPoolSize());

            RecordingCaptureCallback cb(/*retainCount=*/5u);
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(1u);
            Assert::IsTrue(cb.WaitUntilDone(5000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            Assert::IsTrue(dev->MaxHeldBufferCount() >= 5u,
                           L"MaxHeldBufferCount must reflect 5 simultaneously retained slots");
            Assert::IsTrue(dev->MaxHeldBufferCount() <= 12u,
                           L"MaxHeldBufferCount cannot exceed ring pool capacity");
            Assert::AreEqual(uint64_t{ 5 }, dev->CurrentHeldBufferCount(),
                             L"5 slots must remain held until consumer releases them");
            Assert::AreEqual(uint64_t{ 0 }, dev->PoolExhaustedDropCount());

            cb.ReleaseRetainedFrames();
            Assert::AreEqual(uint64_t{ 0 }, dev->CurrentHeldBufferCount(),
                             L"CurrentHeldBufferCount must return to 0 after release");
        }

        // Negative control (Rule 3): retain all 4 slots in a 4-slot pool -> pool exhaustion MUST trigger.
        {
            VirtualCaptureConfig smallCfg = cfg;
            smallCfg.ringBufferCount = 4u;
            smallCfg.maxFrames = 10u;

            struct DeviceGuard {
                VirtualCaptureDevice* p = nullptr;
                explicit DeviceGuard(VirtualCaptureDevice* ptr) : p(ptr) {}
                ~DeviceGuard() { if (p) p->Release(); }
                VirtualCaptureDevice* operator->() const { return p; }
            };
            DeviceGuard dev(new VirtualCaptureDevice(smallCfg));
            Assert::IsTrue(dev->CanCapture());

            RecordingCaptureCallback cb(/*retainCount=*/4u);
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(2u);
            Assert::IsTrue(cb.WaitUntilDone(5000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            Assert::AreEqual(uint64_t{ 4 }, dev->MaxHeldBufferCount(),
                             L"Holding all 4 buffers must hit peak held count == 4");
            Assert::IsTrue(dev->PoolExhaustedDropCount() > 0u,
                           L"Holding every slot in the pool must trigger observable pool exhaustion drops");
            cb.ReleaseRetainedFrames();
            Assert::AreEqual(uint64_t{ 0 }, dev->CurrentHeldBufferCount());
        }
    }

    TEST_METHOD(CorruptSequenceAndInvalidPoolConfigFailClosed) {
        TempDirGuard guard{ MakeTempDir(L"corrupt") };
        const std::filesystem::path badSeq = guard.dir / L"truncated.vpvseq";
        {
            std::ofstream f(badSeq, std::ios::binary | std::ios::trunc);
            f.write("VPVSEQ01", 8);
        }

        VirtualCaptureConfig cfg{};
        cfg.sequenceFile = badSeq.wstring();
        cfg.ringBufferCount = 8u;
        struct DeviceGuard {
            VirtualCaptureDevice* p = nullptr;
            explicit DeviceGuard(VirtualCaptureDevice* ptr) : p(ptr) {}
            ~DeviceGuard() { if (p) p->Release(); }
            VirtualCaptureDevice* operator->() const { return p; }
        };
        DeviceGuard dev(new VirtualCaptureDevice(cfg));
        Assert::IsFalse(dev->CanCapture(), L"Truncated .vpvseq must fail closed");
        Assert::IsFalse(dev->LastFailureError().empty(),
                        L"Failure reason must be preserved (Rule 4)");

        VirtualCaptureConfig badPool{};
        badPool.ringBufferCount = VirtualCaptureLimits::kMaxRingBufferCount + 1u;
        Assert::IsFalse(IsValidVirtualCaptureConfig(badPool),
                        L"ringBufferCount above kMaxRingBufferCount must be rejected");
    }
};

} // namespace SoakV3Tests
