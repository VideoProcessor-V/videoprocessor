#include "pch.h"
#include <VP-V/modules/input/capture/virtual/VirtualCaptureDeviceDiscoverer.h>

#include <string>

#include <DebugLog.h>

namespace Vpv { namespace SoakV3 { namespace VirtualCapture {

VirtualCaptureDeviceDiscoverer* VirtualCaptureDeviceDiscoverer::CreateIfArmed(
    ICaptureDeviceDiscovererCallback& callback) {
    VirtualCaptureConfig cfg;
    std::string diagnostic;
    if (!LoadVirtualCaptureConfigFromEnv(cfg, &diagnostic)) {
        if (!diagnostic.empty()) {
            DebugLog::Log(
                "VirtualCaptureDeviceDiscoverer: VP_VIRTUAL_CAPTURE_CONFIG set but invalid/unusable (%s); "
                "virtual capture feeder NOT armed",
                diagnostic.c_str());
        }
        return nullptr;
    }
    return new VirtualCaptureDeviceDiscoverer(callback, cfg);
}

VirtualCaptureDeviceDiscoverer::VirtualCaptureDeviceDiscoverer(
    ICaptureDeviceDiscovererCallback& callback,
    const VirtualCaptureConfig& config)
    : ACaptureDeviceDiscoverer(callback)
    , m_config(config) {}

VirtualCaptureDeviceDiscoverer::~VirtualCaptureDeviceDiscoverer() {
    Stop();
}

HRESULT VirtualCaptureDeviceDiscoverer::QueryInterface(REFIID iid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    if (iid == __uuidof(IUnknown)) {
        *ppv = static_cast<IUnknown*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

ULONG VirtualCaptureDeviceDiscoverer::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_acq_rel) + 1;
}

ULONG VirtualCaptureDeviceDiscoverer::Release() {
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

void VirtualCaptureDeviceDiscoverer::Start() {
    ACaptureDeviceComPtr deviceToAnnounce;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_started || m_stopRequested) return;
        ACaptureDeviceComPtr created;
        VirtualCaptureDevice* rawDevice = nullptr;
        try {
            rawDevice = new VirtualCaptureDevice(m_config);
        } catch (const std::bad_alloc&) {
            DebugLog::Log(
                "VirtualCaptureDeviceDiscoverer::Start: out of memory creating VirtualCaptureDevice");
            return;
        } catch (const std::exception& ex) {
            DebugLog::Log(
                "VirtualCaptureDeviceDiscoverer::Start: exception creating VirtualCaptureDevice: %s",
                ex.what());
            return;
        }
        created.Attach(rawDevice);
        if (!rawDevice->CanCapture()) {
            DebugLog::Log(
                "VirtualCaptureDeviceDiscoverer::Start: created device cannot capture (error=%s); "
                "device NOT announced",
                rawDevice->LastFailureError().c_str());
            return;
        }
        m_device = created;
        m_started = true;
        m_announceInFlight = true;
        m_announceThreadId = std::this_thread::get_id();
        // CVideoProcessorDlg::OnCaptureDeviceFound calls Detach() on its argument, so pass a separate ref.
        deviceToAnnounce = m_device;
    }
    struct AnnounceGuard {
        VirtualCaptureDeviceDiscoverer* self;
        ~AnnounceGuard() noexcept {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            self->m_announceInFlight = false;
            self->m_announceThreadId = {};
            self->m_cv.notify_all();
        }
    } guard{ this };
    // Announced synchronously on caller's thread outside m_mutex to avoid lock-order inversions / re-entrant deadlocks.
    if (deviceToAnnounce) {
        m_callback.OnCaptureDeviceFound(deviceToAnnounce);
    }
}

void VirtualCaptureDeviceDiscoverer::Stop() {
    ACaptureDeviceComPtr deviceToRemove;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_stopRequested = true;
        const std::thread::id selfId = std::this_thread::get_id();
        m_cv.wait(lock, [this, selfId]() {
            return !m_announceInFlight || m_announceThreadId == selfId;
        });
        if (!m_started && !m_device) return;
        m_started = false;
        deviceToRemove = std::move(m_device);
    }
    if (deviceToRemove) {
        // Synchronously stop delivery thread & clear callback handler before announcing Lost,
        // outside m_mutex so callbacks and thread joins never hold the discoverer lock.
        deviceToRemove->StopCapture();
        deviceToRemove->SetCallbackHandler(nullptr);
        m_callback.OnCaptureDeviceLost(deviceToRemove);
    }
}

} } } // namespace Vpv::SoakV3::VirtualCapture
