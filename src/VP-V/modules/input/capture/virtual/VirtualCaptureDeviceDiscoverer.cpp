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
    // Hold m_mutex across the callback so Stop() cannot emit OnCaptureDeviceLost
    // before Start() finishes emitting OnCaptureDeviceFound.
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_started) return;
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
    // Announced synchronously on caller's thread (UI thread when started in VpvGuiHost::OnInitDialog).
    // CVideoProcessorDlg::OnCaptureDeviceFound calls Detach() on its argument, so pass a separate ref.
    ACaptureDeviceComPtr deviceToAnnounce = m_device;
    if (deviceToAnnounce) {
        m_callback.OnCaptureDeviceFound(deviceToAnnounce);
    }
}

void VirtualCaptureDeviceDiscoverer::Stop() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_started && !m_device) return;
    m_started = false;
    ACaptureDeviceComPtr deviceToRemove = std::move(m_device);
    if (deviceToRemove) {
        // Synchronously stop delivery thread & clear callback handler before announcing Lost,
        // guaranteeing zero frame or Found/Lost callbacks can fire after Stop() returns.
        deviceToRemove->StopCapture();
        deviceToRemove->SetCallbackHandler(nullptr);
        m_callback.OnCaptureDeviceLost(deviceToRemove);
    }
}

} } } // namespace Vpv::SoakV3::VirtualCapture
