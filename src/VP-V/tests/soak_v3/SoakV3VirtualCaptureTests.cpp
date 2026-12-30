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
#include <limits>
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
    int64_t arrivalQpc = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> bytes;
};

struct RecordedVideoState {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t timeScale = 0;
    uint32_t frameDuration = 0;
};

struct EnvVarGuard {
    std::wstring name;
    bool hadValue = false;
    std::wstring prevValue;

    explicit EnvVarGuard(const wchar_t* varName) : name(varName) {
        const DWORD need = GetEnvironmentVariableW(varName, nullptr, 0u);
        if (need > 0u) {
            std::wstring buf(static_cast<size_t>(need), L'\0');
            const DWORD got = GetEnvironmentVariableW(varName, &buf[0], need);
            if (got > 0u && got < need) {
                buf.resize(static_cast<size_t>(got));
                hadValue = true;
                prevValue = std::move(buf);
            }
        }
    }

    ~EnvVarGuard() {
        SetEnvironmentVariableW(name.c_str(), hadValue ? prevValue.c_str() : nullptr);
    }
};

class RecordingDiscovererCallback final : public ICaptureDeviceDiscovererCallback {
public:
    void OnCaptureDeviceFound(ACaptureDeviceComPtr& captureDevice) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_foundCount;
        if (captureDevice) {
            m_lastFoundName = std::wstring(captureDevice->GetName().GetString());
        }
    }

    void OnCaptureDeviceLost(ACaptureDeviceComPtr& captureDevice) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_lostCount;
        if (captureDevice) {
            m_lastLostName = std::wstring(captureDevice->GetName().GetString());
        }
    }

    size_t FoundCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_foundCount;
    }

    size_t LostCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_lostCount;
    }

    std::wstring LastFoundName() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_lastFoundName;
    }

private:
    mutable std::mutex m_mutex;
    size_t m_foundCount = 0u;
    size_t m_lostCount = 0u;
    std::wstring m_lastFoundName;
    std::wstring m_lastLostName;
};

struct ScopedVirtualDevice {
    VirtualCaptureDevice* p = nullptr;
    explicit ScopedVirtualDevice(VirtualCaptureDevice* ptr) : p(ptr) {}
    ~ScopedVirtualDevice() { if (p) p->Release(); }
    VirtualCaptureDevice* operator->() const { return p; }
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
            RecordedVideoState rec{};
            rec.width = m_lastW;
            rec.height = m_lastH;
            rec.timeScale = state->displayMode->TimeScale();
            rec.frameDuration = state->displayMode->FrameDuration();
            m_videoStates.push_back(rec);
        }
        ++m_videoStateCount;
    }

    void OnCaptureDeviceVideoFrame(
        ACaptureDevice*,
        CaptureRunToken,
        VideoFrame& frame) override
    {
        LARGE_INTEGER nowQpc{};
        QueryPerformanceCounter(&nowQpc);
        std::lock_guard<std::mutex> lock(m_mutex);
        CapturedRawFrame rec;
        rec.counter = frame.GetCounter();
        rec.timestamp = frame.GetTimingTimestamp();
        rec.arrivalQpc = nowQpc.QuadPart;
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

    std::vector<RecordedVideoState> SnapshotVideoStates() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_videoStates;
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
    std::vector<RecordedVideoState> m_videoStates;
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

    TEST_METHOD(DiscovererRespectsEnvArmingAndLifecycle) {
        EnvVarGuard envGuard(VirtualCaptureConfig::kEnvVarName);
        RecordingDiscovererCallback cb;

        // Disarmed: unset, empty, and whitespace-only must return nullptr.
        SetEnvironmentVariableW(VirtualCaptureConfig::kEnvVarName, nullptr);
        Assert::IsNull(VirtualCaptureDeviceDiscoverer::CreateIfArmed(cb),
                       L"Unset env var must keep discoverer disarmed");
        SetEnvironmentVariableW(VirtualCaptureConfig::kEnvVarName, L"");
        Assert::IsNull(VirtualCaptureDeviceDiscoverer::CreateIfArmed(cb),
                       L"Empty env var must keep discoverer disarmed");
        SetEnvironmentVariableW(VirtualCaptureConfig::kEnvVarName, L"   \t  ");
        Assert::IsNull(VirtualCaptureDeviceDiscoverer::CreateIfArmed(cb),
                       L"Whitespace-only env var must keep discoverer disarmed");

        // Armed with valid config file.
        TempDirGuard guard{ MakeTempDir(L"discoverer_armed") };
        const std::filesystem::path cfgPath = guard.dir / L"vc_cfg.json";
        {
            std::ofstream f(cfgPath, std::ios::binary | std::ios::trunc);
            f << "{\n"
              << "  \"width\": 160,\n"
              << "  \"height\": 120,\n"
              << "  \"fps_num\": 60,\n"
              << "  \"fps_den\": 1,\n"
              << "  \"pixel_format\": \"bgra8\",\n"
              << "  \"ring_buffer_count\": 8\n"
              << "}\n";
        }
        SetEnvironmentVariableW(VirtualCaptureConfig::kEnvVarName, cfgPath.wstring().c_str());

        VirtualCaptureDeviceDiscoverer* rawDisc =
            VirtualCaptureDeviceDiscoverer::CreateIfArmed(cb);
        Assert::IsNotNull(rawDisc, L"Valid armed config must create discoverer");

        struct DiscovererGuard {
            VirtualCaptureDeviceDiscoverer* p = nullptr;
            explicit DiscovererGuard(VirtualCaptureDeviceDiscoverer* ptr) : p(ptr) {}
            ~DiscovererGuard() { if (p) p->Release(); }
            VirtualCaptureDeviceDiscoverer* operator->() const { return p; }
        };
        DiscovererGuard disc(rawDisc);

        disc->Start();
        Assert::AreEqual(size_t{ 1 }, cb.FoundCount(), L"Start() must announce device exactly once");
        Assert::IsTrue(
            cb.LastFoundName().find(VirtualCaptureConfig::kMandatoryTag) != std::wstring::npos,
            L"Announced device name must carry mandatory [VIRTUAL CAPTURE] tag");

        // Double Start() is idempotent.
        disc->Start();
        Assert::AreEqual(size_t{ 1 }, cb.FoundCount(), L"Repeated Start() must be idempotent");

        disc->Stop();
        Assert::AreEqual(size_t{ 1 }, cb.LostCount(), L"Stop() must emit OnCaptureDeviceLost exactly once");

        // Double Stop() is idempotent.
        disc->Stop();
        Assert::AreEqual(size_t{ 1 }, cb.LostCount(), L"Repeated Stop() must be idempotent");
    }

    TEST_METHOD(FormatSwitchAfterFramesFiresVideoStateChangeWithSwitchedDimensions) {
        VirtualCaptureConfig cfg{};
        cfg.width = 160u;
        cfg.height = 120u;
        cfg.fps = filesource::RationalRate{ 60u, 1u };
        cfg.pixelFormat = VirtualPixelFormat::BGRA8;
        cfg.ringBufferCount = 16u;
        cfg.maxFrames = 10u;
        cfg.formatSwitchAfterFrames = 4u;
        cfg.switchWidth = 320u;
        cfg.switchHeight = 240u;
        cfg.switchFps = filesource::RationalRate{ 30u, 1u };
        cfg.hasSwitchPixelFormat = true;
        cfg.switchPixelFormat = VirtualPixelFormat::BGRA8;

        ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
        Assert::IsTrue(dev->CanCapture());

        RecordingCaptureCallback cb;
        dev->SetCallbackHandler(&cb);
        dev->StartCapture(1u);
        Assert::IsTrue(cb.WaitUntilDone(5000));
        dev->StopCapture();
        dev->SetCallbackHandler(nullptr);

        Assert::AreEqual(size_t{ 0 }, cb.SnapshotErrors().size());
        const auto states = cb.SnapshotVideoStates();
        Assert::AreEqual(size_t{ 2 }, states.size(), L"Expected initial + switched video state callbacks");
        Assert::AreEqual(uint32_t{ 160 }, states[0].width);
        Assert::AreEqual(uint32_t{ 120 }, states[0].height);
        Assert::AreEqual(uint32_t{ 60 }, states[0].timeScale);
        Assert::AreEqual(uint32_t{ 1 }, states[0].frameDuration);

        Assert::AreEqual(uint32_t{ 320 }, states[1].width);
        Assert::AreEqual(uint32_t{ 240 }, states[1].height);
        Assert::AreEqual(uint32_t{ 30 }, states[1].timeScale);
        Assert::AreEqual(uint32_t{ 1 }, states[1].frameDuration);

        const auto frames = cb.SnapshotFrames();
        Assert::AreEqual(size_t{ 10 }, frames.size());
        for (size_t i = 0; i < 4u; ++i) {
            Assert::AreEqual(uint32_t{ 160 }, frames[i].width);
            Assert::AreEqual(uint32_t{ 120 }, frames[i].height);
        }
        for (size_t i = 4u; i < 10u; ++i) {
            Assert::AreEqual(uint32_t{ 320 }, frames[i].width);
            Assert::AreEqual(uint32_t{ 240 }, frames[i].height);
        }
    }

    TEST_METHOD(FaultInjectionCountersExactAndLateHasZeroCatchUpBurst) {
        // 1. dropEveryN = 3 over 12 frames -> drops indices 2, 5, 8, 11 (4 drops, 8 delivered).
        {
            VirtualCaptureConfig cfg{};
            cfg.width = 160u;
            cfg.height = 120u;
            cfg.fps = filesource::RationalRate{ 60u, 1u };
            cfg.pixelFormat = VirtualPixelFormat::BGRA8;
            cfg.ringBufferCount = 16u;
            cfg.maxFrames = 12u;
            cfg.dropEveryN = 3u;

            ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            RecordingCaptureCallback cb;
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(1u);
            Assert::IsTrue(cb.WaitUntilDone(5000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            Assert::AreEqual(uint64_t{ 4 }, dev->InjectedDropCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->InjectedMissedCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->LateDeliveryCount());
            const auto dropFrames = cb.SnapshotFrames();
            const uint64_t expectedDropCounters[] = { 0u, 1u, 3u, 4u, 6u, 7u, 9u, 10u };
            Assert::AreEqual(size_t{ 8 }, dropFrames.size());
            for (size_t i = 0u; i < 8u; ++i) {
                Assert::AreEqual(expectedDropCounters[i], dropFrames[i].counter,
                                 L"M21 dropEveryN=3 must deliver exact frame counters");
            }
        }

        // 2. missEveryN = 4 over 12 frames -> misses indices 3, 7, 11 (3 misses, 9 delivered).
        {
            VirtualCaptureConfig cfg{};
            cfg.width = 160u;
            cfg.height = 120u;
            cfg.fps = filesource::RationalRate{ 60u, 1u };
            cfg.pixelFormat = VirtualPixelFormat::BGRA8;
            cfg.ringBufferCount = 16u;
            cfg.maxFrames = 12u;
            cfg.missEveryN = 4u;

            ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            RecordingCaptureCallback cb;
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(2u);
            Assert::IsTrue(cb.WaitUntilDone(5000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            Assert::AreEqual(uint64_t{ 3 }, dev->InjectedMissedCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->InjectedDropCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->LateDeliveryCount());
            const auto missFrames = cb.SnapshotFrames();
            const uint64_t expectedMissCounters[] = { 0u, 1u, 2u, 4u, 5u, 6u, 8u, 9u, 10u };
            Assert::AreEqual(size_t{ 9 }, missFrames.size());
            for (size_t i = 0u; i < 9u; ++i) {
                Assert::AreEqual(expectedMissCounters[i], missFrames[i].counter,
                                 L"M21 missEveryN=4 must deliver exact frame counters");
            }
        }

        // 3. lateEveryN = 4, lateDelayMs = 60.0 at 30 fps (period = 33.33 ms) over 10 frames:
        //    Frames 3 and 7 are injected late. Subsequent non-injected frames (4 and 8) MUST NOT
        //    fire in a near-zero catch-up burst (spacing >= 0.5 * periodMs), BehindScheduleCount()
        //    must remain 0, arrival delay on 3 and 7 must be >= lateDelayMs - 10 ms, and scheduled
        //    timestamps must match exact t0 + i * period within <= 1 QPC tick (no permanent drift).
        {
            VirtualCaptureConfig cfg{};
            cfg.width = 160u;
            cfg.height = 120u;
            cfg.fps = filesource::RationalRate{ 30u, 1u };
            cfg.pixelFormat = VirtualPixelFormat::BGRA8;
            cfg.ringBufferCount = 16u;
            cfg.maxFrames = 10u;
            cfg.lateEveryN = 4u;
            cfg.lateDelayMs = 60.0;

            ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            RecordingCaptureCallback cb;
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(3u);
            Assert::IsTrue(cb.WaitUntilDone(5000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            Assert::AreEqual(uint64_t{ 2 }, dev->LateDeliveryCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->InjectedDropCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->InjectedMissedCount());
            Assert::AreEqual(uint64_t{ 0 }, dev->BehindScheduleCount(),
                             L"Non-injected frames must not fall behind after injectLate");

            const auto frames = cb.SnapshotFrames();
            Assert::AreEqual(size_t{ 10 }, frames.size());
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            const double qpcFreq = static_cast<double>((std::max)(int64_t{ 1 }, freq.QuadPart));
            const double periodMs = 1000.0 / 30.0;
            const double minPostLateGapMs = 0.5 * periodMs; // 16.67 ms (burst is < 1 ms)
            const int64_t t0Arrival = frames[0].arrivalQpc;
            const int64_t t0Ts = static_cast<int64_t>(frames[0].timestamp);

            const size_t lateIndices[2] = { size_t{ 3 }, size_t{ 7 } };
            for (size_t idx = 0u; idx < 2u; ++idx) {
                const size_t lateIdx = lateIndices[idx];
                const double arrivalOffsetMs =
                    static_cast<double>(frames[lateIdx].arrivalQpc - t0Arrival) * 1000.0 / qpcFreq;
                const double nominalMs = static_cast<double>(lateIdx) * periodMs;
                Assert::IsTrue(
                    (arrivalOffsetMs - nominalMs) >= (cfg.lateDelayMs - 10.0),
                    L"M21 injected late frame must actually arrive >= lateDelayMs - 10 ms late");
            }
            const size_t postLateIndices[2] = { size_t{ 4 }, size_t{ 8 } };
            for (size_t idx = 0u; idx < 2u; ++idx) {
                const size_t postLateIdx = postLateIndices[idx];
                const double gapMs =
                    static_cast<double>(frames[postLateIdx].arrivalQpc - frames[postLateIdx - 1u].arrivalQpc) *
                    1000.0 / qpcFreq;
                Assert::IsTrue(
                    gapMs >= minPostLateGapMs,
                    L"Frame immediately following injectLate must not burst (< 0.5 * periodMs)");
            }
            for (size_t i = 0u; i < frames.size(); ++i) {
                if (i > 0u) {
                    Assert::IsTrue(frames[i].timestamp > frames[i - 1u].timestamp,
                                   L"Scheduled capture timestamps must remain strictly increasing");
                }
                const double exactDelta = (qpcFreq * static_cast<double>(i)) / 30.0;
                const int64_t actualDelta = static_cast<int64_t>(frames[i].timestamp) - t0Ts;
                Assert::IsTrue(
                    std::fabs(static_cast<double>(actualDelta) - exactDelta) <= 1.0,
                    L"M21 scheduled capture timestamps must match t0 + i * period within <= 1 QPC tick");
            }
            // M1/M21: Confirm arrival of frame 9 has NOT permanently drifted by 2 * lateDelayMs (120 ms).
            const double frame9DelayMs =
                (static_cast<double>(frames[9].arrivalQpc - t0Arrival) * 1000.0 / qpcFreq) - (9.0 * periodMs);
            Assert::IsTrue(
                frame9DelayMs < (cfg.lateDelayMs + 25.0),
                L"M1/M21 frame 9 must recover smoothly and NOT drift forward by 2 * lateDelayMs");
        }

        // 4. M25: lateDelayMs == 0.0 with lateEveryN = 2 MUST leave LateDeliveryCount() == 0.
        {
            VirtualCaptureConfig cfg{};
            cfg.width = 160u;
            cfg.height = 120u;
            cfg.fps = filesource::RationalRate{ 60u, 1u };
            cfg.pixelFormat = VirtualPixelFormat::BGRA8;
            cfg.ringBufferCount = 16u;
            cfg.maxFrames = 6u;
            cfg.lateEveryN = 2u;
            cfg.lateDelayMs = 0.0;

            ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            RecordingCaptureCallback cb;
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(4u);
            Assert::IsTrue(cb.WaitUntilDone(5000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            Assert::AreEqual(uint64_t{ 0 }, dev->LateDeliveryCount(),
                             L"M25 zero lateDelayMs must never increment LateDeliveryCount()");
            Assert::AreEqual(size_t{ 6 }, cb.SnapshotFrames().size());
        }
    }

    TEST_METHOD(ClockDriftPpmShiftsDeliveryTimingRelatively) {
        // M30: Use OLS linear-regression slope (ms/frame) across all 120 arrivals so a single OS
        // scheduling spike at frame 0 or frame 119 cannot invert the drift ordering.
        auto measureSlopeMsPerFrame = [](double driftPpm) -> double {
            VirtualCaptureConfig cfg{};
            cfg.width = 160u;
            cfg.height = 120u;
            cfg.fps = filesource::RationalRate{ 60u, 1u };
            cfg.pixelFormat = VirtualPixelFormat::BGRA8;
            cfg.ringBufferCount = 16u;
            cfg.maxFrames = 120u; // ~2.0 s nominal; +/-10000 ppm gives ~40.4 ms total spread
            cfg.clockDriftPpm = driftPpm;

            ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            RecordingCaptureCallback cb;
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(1u);
            Assert::IsTrue(cb.WaitUntilDone(10000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            const auto frames = cb.SnapshotFrames();
            Assert::AreEqual(size_t{ 120 }, frames.size());
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            const double qpcFreq = static_cast<double>((std::max)(int64_t{ 1 }, freq.QuadPart));
            const int64_t t0 = frames[0].arrivalQpc;
            const double n = static_cast<double>(frames.size());
            double sumX = 0.0;
            double sumY = 0.0;
            for (size_t i = 0u; i < frames.size(); ++i) {
                sumX += static_cast<double>(i);
                sumY += static_cast<double>(frames[i].arrivalQpc - t0) * 1000.0 / qpcFreq;
            }
            const double meanX = sumX / n;
            const double meanY = sumY / n;
            double num = 0.0;
            double den = 0.0;
            for (size_t i = 0u; i < frames.size(); ++i) {
                const double dx = static_cast<double>(i) - meanX;
                const double dy = (static_cast<double>(frames[i].arrivalQpc - t0) * 1000.0 / qpcFreq) - meanY;
                num += dx * dy;
                den += dx * dx;
            }
            return (den > 0.0) ? (num / den) : 0.0;
        };

        const double slopePos = measureSlopeMsPerFrame(10000.0);   // faster clock -> smaller ms/frame
        const double slopeZero = measureSlopeMsPerFrame(0.0);      // nominal baseline
        const double slopeNeg = measureSlopeMsPerFrame(-10000.0);  // slower clock -> larger ms/frame
        const double spanPosMs = slopePos * 119.0;
        const double spanZeroMs = slopeZero * 119.0;
        const double spanNegMs = slopeNeg * 119.0;

        Assert::IsTrue(spanNegMs > spanPosMs + 15.0,
                       L"-10000 ppm must deliver noticeably slower than +10000 ppm (>15 ms spread on 2 s run)");
        Assert::IsTrue(spanNegMs > spanZeroMs,
                       L"-10000 ppm fitted slope must exceed 0 ppm baseline");
        Assert::IsTrue(spanZeroMs > spanPosMs,
                       L"0 ppm fitted slope must exceed +10000 ppm slope");
    }

    TEST_METHOD(RationalTimestampProgressionBoundedAtNtscRates) {
        // Exercises the real production RationalQpcStepper inside VirtualCaptureDevice.
        // Note: RationalQpcStepper is currently anonymous-namespace inside VirtualCaptureDevice.cpp;
        // exposing it in a header will also allow a 100,000+ step pure-CPU test in < 1 ms.
        const filesource::RationalRate rates[] = {
            filesource::RationalRate{ 60000u, 1001u },
            filesource::RationalRate{ 24000u, 1001u },
        };
        const size_t counts[] = { 30u, 24u };

        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        const double qpcFreq = static_cast<double>((std::max)(int64_t{ 1 }, freq.QuadPart));

        for (size_t rIdx = 0u; rIdx < 2u; ++rIdx) {
            VirtualCaptureConfig cfg{};
            cfg.width = 160u;
            cfg.height = 120u;
            cfg.fps = rates[rIdx];
            cfg.pixelFormat = VirtualPixelFormat::BGRA8;
            cfg.ringBufferCount = 16u;
            cfg.maxFrames = counts[rIdx];

            ScopedVirtualDevice dev(new VirtualCaptureDevice(cfg));
            Assert::IsTrue(dev->CanCapture());
            RecordingCaptureCallback cb;
            dev->SetCallbackHandler(&cb);
            dev->StartCapture(static_cast<CaptureRunToken>(rIdx + 1u));
            Assert::IsTrue(cb.WaitUntilDone(10000));
            dev->StopCapture();
            dev->SetCallbackHandler(nullptr);

            const auto frames = cb.SnapshotFrames();
            Assert::AreEqual(counts[rIdx], frames.size());
            const int64_t t0 = static_cast<int64_t>(frames[0].timestamp);
            for (size_t i = 0u; i < frames.size(); ++i) {
                const double exactDelta =
                    (qpcFreq * static_cast<double>(i) * static_cast<double>(rates[rIdx].denominator)) /
                    static_cast<double>(rates[rIdx].numerator);
                const int64_t actualDelta = static_cast<int64_t>(frames[i].timestamp) - t0;
                const double errTicks = std::fabs(static_cast<double>(actualDelta) - exactDelta);
                Assert::IsTrue(errTicks <= 1.0,
                               L"Rational scheduled QPC timestamp error must stay bounded within <= 1 tick");
            }
        }
    }

    TEST_METHOD(RingPoolRamBudgetRejectsOversized8kPool) {
        // 1. Exact boundary check on IsRingPoolWithinMemoryBudget against kMaxRingPoolBytes.
        const size_t ref4kR12Bytes = static_cast<size_t>((3840ull * 2160ull * 36ull) / 8ull);
        Assert::IsTrue(
            IsRingPoolWithinMemoryBudget(64u, ref4kR12Bytes),
            L"64 frames of 4K R12B/R12L must sit exactly at kMaxRingPoolBytes and be admitted");
        Assert::IsFalse(
            IsRingPoolWithinMemoryBudget(64u, ref4kR12Bytes + 1u),
            L"kMaxRingPoolBytes + 64 bytes (1 byte/slot over) must be rejected");
        Assert::IsFalse(
            IsRingPoolWithinMemoryBudget(0u, ref4kR12Bytes),
            L"Zero poolCount must be rejected");
        Assert::IsFalse(
            IsRingPoolWithinMemoryBudget(8u, 0u),
            L"Zero maxSlotBytes must be rejected");

        // 2. Config validation only (no allocation for large valid configs in unit test).
        VirtualCaptureConfig ok4k48{};
        ok4k48.width = 3840u;
        ok4k48.height = 2160u;
        ok4k48.fps = filesource::RationalRate{ 60u, 1u };
        ok4k48.pixelFormat = VirtualPixelFormat::BGRA8;
        ok4k48.ringBufferCount = 48u;
        Assert::IsTrue(
            IsValidVirtualCaptureConfig(ok4k48),
            L"4K BGRA8 x 48 must be within kMaxRingPoolBytes");

        VirtualCaptureConfig ok8k8{};
        ok8k8.width = 7680u;
        ok8k8.height = 4320u;
        ok8k8.fps = filesource::RationalRate{ 60u, 1u };
        ok8k8.pixelFormat = VirtualPixelFormat::BGRA8;
        ok8k8.ringBufferCount = 8u;
        Assert::IsTrue(
            IsValidVirtualCaptureConfig(ok8k8),
            L"8K BGRA8 x 8 (~1.06 GB) must be within kMaxRingPoolBytes");

        VirtualCaptureConfig bad8k48 = ok8k8;
        bad8k48.ringBufferCount = 48u; // ~6.37 GB > kMaxRingPoolBytes
        Assert::IsFalse(
            IsValidVirtualCaptureConfig(bad8k48),
            L"8K BGRA8 x 48 (~6.37 GB) must be rejected by kMaxRingPoolBytes");

        // 3. Device fails closed without allocating the oversized 6.37 GB pool.
        ScopedVirtualDevice dev(new VirtualCaptureDevice(bad8k48));
        Assert::IsFalse(dev->CanCapture(), L"Oversized 8K BGRA8 x 48 device must fail closed");
        Assert::IsFalse(dev->LastFailureError().empty(),
                        L"Failure reason must be preserved (Rule 4)");
        Assert::AreEqual(size_t{ 0 }, dev->RingPoolSize(),
                         L"Rejected oversized pool must leave ring pool empty");

        // 4. M21: Oversized formatSwitchAfterFrames > 0 (160x120 -> 7680x4320 BGRA8 x 48 = 6.37 GB).
        VirtualCaptureConfig badSwitch{};
        badSwitch.width = 160u;
        badSwitch.height = 120u;
        badSwitch.fps = filesource::RationalRate{ 60u, 1u };
        badSwitch.pixelFormat = VirtualPixelFormat::BGRA8;
        badSwitch.ringBufferCount = 48u;
        badSwitch.formatSwitchAfterFrames = 2u;
        badSwitch.switchWidth = 7680u;
        badSwitch.switchHeight = 4320u;
        badSwitch.switchFps = filesource::RationalRate{ 60u, 1u };
        badSwitch.hasSwitchPixelFormat = true;
        badSwitch.switchPixelFormat = VirtualPixelFormat::BGRA8;
        Assert::IsFalse(
            IsValidVirtualCaptureConfig(badSwitch),
            L"M21 oversized switched 8K BGRA8 x 48 pool must be rejected by IsValidVirtualCaptureConfig");
        ScopedVirtualDevice switchDev(new VirtualCaptureDevice(badSwitch));
        Assert::IsFalse(switchDev->CanCapture(), L"M21 oversized switched pool device must fail closed");
        Assert::IsFalse(switchDev->LastFailureError().empty(),
                        L"M21 failure reason must be preserved (Rule 4)");
        Assert::AreEqual(size_t{ 0 }, switchDev->RingPoolSize(),
                         L"M21 rejected switched pool must leave ring pool empty");
    }

    TEST_METHOD(DelayJitterLatencyUpperBoundsEnforced) {
        // M12: IsValidVirtualCaptureConfig must accept exact upper bounds and reject anything above.
        VirtualCaptureConfig ok{};
        ok.width = 160u;
        ok.height = 120u;
        ok.fps = filesource::RationalRate{ 60u, 1u };
        ok.pixelFormat = VirtualPixelFormat::BGRA8;
        ok.ringBufferCount = 8u;
        ok.hwLatencyMs = VirtualCaptureLimits::kMaxHwLatencyMs;
        ok.jitterMs = VirtualCaptureLimits::kMaxJitterMs;
        ok.lateDelayMs = VirtualCaptureLimits::kMaxLateDelayMs;
        Assert::IsTrue(IsValidVirtualCaptureConfig(ok), L"M12 exact delay/jitter upper bounds must be valid");

        VirtualCaptureConfig badLate = ok;
        badLate.lateDelayMs = VirtualCaptureLimits::kMaxLateDelayMs + 1.0;
        Assert::IsFalse(IsValidVirtualCaptureConfig(badLate), L"M12 lateDelayMs > kMaxLateDelayMs must fail");

        VirtualCaptureConfig badJitter = ok;
        badJitter.jitterMs = VirtualCaptureLimits::kMaxJitterMs + 1.0;
        Assert::IsFalse(IsValidVirtualCaptureConfig(badJitter), L"M12 jitterMs > kMaxJitterMs must fail");

        VirtualCaptureConfig badHw = ok;
        badHw.hwLatencyMs = VirtualCaptureLimits::kMaxHwLatencyMs + 1.0;
        Assert::IsFalse(IsValidVirtualCaptureConfig(badHw), L"M12 hwLatencyMs > kMaxHwLatencyMs must fail");
    }

    TEST_METHOD(AnamorphicPhysicalTargetRejectsInvalidLensAndAspect) {
        // M29: Invalid lens (0.4, 2.1, NaN, +Inf) and invalid aspect (0.0, -1.0, NaN, +Inf)
        // must return 0.0 in BOTH configured=true and configured=false modes.
        const double qNaN = std::numeric_limits<double>::quiet_NaN();
        const double posInf = std::numeric_limits<double>::infinity();
        const double badLenses[] = { 0.4, 2.1, qNaN, posInf };
        const double badAspects[] = { 0.0, -1.0, qNaN, posInf };

        for (bool configured : { true, false }) {
            for (double lens : badLenses) {
                Assert::AreEqual(
                    0.0, AnamorphicPhysicalTarget(configured, 2.39, 16.0 / 9.0, lens),
                    L"M29 invalid lens must return 0.0");
            }
            for (double badAspect : badAspects) {
                const double screen = configured ? badAspect : 2.39;
                const double outAspect = configured ? (16.0 / 9.0) : badAspect;
                Assert::AreEqual(
                    0.0, AnamorphicPhysicalTarget(configured, screen, outAspect, 1.33),
                    L"M29 invalid aspect must return 0.0");
            }
        }

        // Valid inputs return screen (configured=true) / outputAspect * lens (configured=false).
        Assert::AreEqual(2.39, AnamorphicPhysicalTarget(true, 2.39, 16.0 / 9.0, 1.33), 1e-12);
        Assert::AreEqual((16.0 / 9.0) * 1.33, AnamorphicPhysicalTarget(false, 2.39, 16.0 / 9.0, 1.33), 1e-12);
    }
};

} // namespace SoakV3Tests
