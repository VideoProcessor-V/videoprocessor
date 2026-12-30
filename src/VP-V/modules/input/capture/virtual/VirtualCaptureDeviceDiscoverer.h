#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <ACaptureDeviceDiscoverer.h>
#include <VP-V/modules/input/capture/virtual/VirtualCaptureConfig.h>
#include <VP-V/modules/input/capture/virtual/VirtualCaptureDevice.h>

namespace Vpv { namespace SoakV3 { namespace VirtualCapture {

class VirtualCaptureDeviceDiscoverer final : public ACaptureDeviceDiscoverer {
public:
    // Strictly gated behind env var VP_VIRTUAL_CAPTURE_CONFIG.
    // Returns nullptr immediately when unset, empty, or whitespace-only.
    static VirtualCaptureDeviceDiscoverer* CreateIfArmed(
        ICaptureDeviceDiscovererCallback& callback);

    VirtualCaptureDeviceDiscoverer(ICaptureDeviceDiscovererCallback& callback,
                                   const VirtualCaptureConfig& config);
    virtual ~VirtualCaptureDeviceDiscoverer();

    VirtualCaptureDeviceDiscoverer(const VirtualCaptureDeviceDiscoverer&) = delete;
    VirtualCaptureDeviceDiscoverer& operator=(const VirtualCaptureDeviceDiscoverer&) = delete;

    // IUnknown
    HRESULT QueryInterface(REFIID iid, LPVOID* ppv) override;
    ULONG AddRef() override;
    ULONG Release() override;

    // ACaptureDeviceDiscoverer
    void Start() override;
    void Stop() override;

    const VirtualCaptureConfig& Config() const noexcept { return m_config; }

private:
    const VirtualCaptureConfig m_config;
    std::atomic<ULONG> m_refCount{ 1 };
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_started = false;
    bool m_stopRequested = false;
    bool m_announceInFlight = false;
    std::thread::id m_announceThreadId;
    ACaptureDeviceComPtr m_device;
};

} } } // namespace Vpv::SoakV3::VirtualCapture
