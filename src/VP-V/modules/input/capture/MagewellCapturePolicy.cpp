// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <DebugLog.h>
#include <VP-V/modules/input/capture/MagewellCapturePolicy.h>

namespace
{
	// P-07 / Owner Ruling #2 (2026-11-24): static-initialized to false so the
	// Original pathway never recovers internally before configuration applies.
	// Enabled only when VP-V pathway settings apply (VideoProcessorDlg.cpp).
	std::atomic<bool> g_magewellRecoverFaults{ false };
	// Pathway + explicit VP-V opt-out state: defaults to OriginalPathway() == true so
	// Bill's untouched v2.0.11-beta MagewellCaptureTests and Original pathway keep
	// Bill's native recoverStall behavior, while VP-V [general] magewell_recover_faults=false
	// cleanly disables stall recovery.
	std::atomic<bool> g_magewellOriginalPathway{ true };
	std::atomic<bool> g_magewellFaultRecoveryDisabled{ false };

#ifdef VP_NO_MAGEWELL
	// CI build without the proprietary MWCapture SDK headers (/p:VpCiNoMagewell=true,
	// MagewellSdk.props). The backend reports no devices; the default build is unchanged.
	class NoMagewellDiscoverer final : public ACaptureDeviceDiscoverer
	{
	public:
		explicit NoMagewellDiscoverer(ICaptureDeviceDiscovererCallback& callback)
			: ACaptureDeviceDiscoverer(callback) {}
		void Start() override {}
		void Stop() override {}
		HRESULT QueryInterface(REFIID iid, LPVOID* ppv) override
		{
			if (!ppv)
				return E_INVALIDARG;
			*ppv = nullptr;
			if (iid != IID_IUnknown)
				return E_NOINTERFACE;
			*ppv = this;
			AddRef();
			return S_OK;
		}
		ULONG AddRef() override { return ++m_refCount; }
		ULONG Release() override
		{
			const ULONG count = --m_refCount;
			if (count == 0)
				delete this;
			return count;
		}
	private:
		std::atomic<ULONG> m_refCount{ 0 };
	};
#endif
}

namespace MagewellBackend
{
	void SetRecoverFaults(bool on)
	{
		if (g_magewellRecoverFaults.exchange(on) != on)
		{
			DebugLog::Log(
				"Magewell: recoverable capture faults %s (magewell_recover_faults)",
				on ? "restart the device internally" : "end capture (restart required)");
		}
	}

	bool RecoverFaults()
	{
		return g_magewellRecoverFaults.load();
	}

	bool OriginalPathway()
	{
		return g_magewellOriginalPathway.load(std::memory_order_acquire);
	}

	void SetOriginalPathway(bool originalPathway)
	{
		g_magewellOriginalPathway.store(originalPathway, std::memory_order_release);
	}

	void SetFaultRecoveryDisabled(bool disabled)
	{
		g_magewellFaultRecoveryDisabled.store(disabled, std::memory_order_release);
	}

	// VPV-GATED
	bool IsFaultRecoveryDisabled()
	{
		if (OriginalPathway())
			return false;
		return g_magewellFaultRecoveryDisabled.load(std::memory_order_acquire);
	}

	uint64_t MissedFramesBetween(
		int64_t previousStart100ns,
		int64_t currentStart100ns,
		uint32_t framePeriod100ns,
		uint64_t maxGapFrames)
	{
		if (framePeriod100ns == 0 || currentStart100ns <= previousStart100ns)
			return 0;
		const uint64_t delta = static_cast<uint64_t>(currentStart100ns) - static_cast<uint64_t>(previousStart100ns);
		// Nearest whole number of frame periods; jitter below half a period is 0.
		const uint64_t periods = delta / framePeriod100ns +
			((delta % framePeriod100ns) + framePeriod100ns / 2u) / framePeriod100ns;
		if (periods <= 1 || periods > maxGapFrames)
			return 0;
		return periods - 1;
	}

	void OrderPrimariesByChromaticity(
		const double x[3],
		const double y[3],
		int& redIndex,
		int& greenIndex,
		int& blueIndex)
	{
		redIndex = 0;
		for (int i = 1; i < 3; ++i)
			if (x[i] > x[redIndex])
				redIndex = i;
		greenIndex = -1;
		for (int i = 0; i < 3; ++i)
		{
			if (i == redIndex)
				continue;
			if (greenIndex < 0 || y[i] > y[greenIndex])
				greenIndex = i;
		}
		blueIndex = 3 - redIndex - greenIndex;
	}

	bool RecoverableHoldOff(
		bool haveState,
		uint32_t consecutiveFaults,
		bool realSignalChange,
		std::chrono::steady_clock::time_point now,
		std::chrono::steady_clock::time_point retryAfter)
	{
		return !haveState && consecutiveFaults > 0 && !realSignalChange && now < retryAfter;
	}

	uint32_t RecoverableFaultBackoffMs(uint32_t consecutiveFaults)
	{
		const uint32_t shift = consecutiveFaults == 0 ? 0 :
			(std::min)(consecutiveFaults - 1, 7u);
		return (std::min)(250u << shift, 30000u);
	}

#ifdef VP_NO_MAGEWELL
	CComPtr<ACaptureDeviceDiscoverer> CreateDiscoverer(
		ICaptureDeviceDiscovererCallback& callback)
	{
		return CComPtr<ACaptureDeviceDiscoverer>(new NoMagewellDiscoverer(callback));
	}

	CString UnavailableMessage(const CString& configuredDeviceName)
	{
		CString lower(configuredDeviceName);
		lower.MakeLower();
		if (lower.Find(TEXT("magewell")) < 0 && lower.Find(TEXT("pro capture")) < 0)
			return CString();
		return CString(
			TEXT("Magewell unavailable. This build was compiled without the Magewell backend."));
	}

	void AppendDeviceNames(std::vector<std::wstring>&) {}
	std::vector<std::wstring> ConnectionNames(const std::wstring&) { return {}; }
#endif
}
