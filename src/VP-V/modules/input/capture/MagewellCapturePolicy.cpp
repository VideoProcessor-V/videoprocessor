// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>

#include <DebugLog.h>
#include <magewell/MagewellBackend.h>
#include <VP-V/modules/input/signal/CaptureColorimetry.h>

namespace
{
	// P-07 / Owner Ruling #2 (2026-11-24): static-initialized to false so the
	// Original pathway never recovers internally before configuration applies.
	// Enabled only when VP-V pathway settings apply (VideoProcessorDlg.cpp).
	std::atomic<bool> g_magewellRecoverFaults{ false };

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
			DebugLog::Log("Magewell: recoverable capture faults %s (magewell_recover_faults)",
				on ? "restart the device internally" : "end capture (restart required)");
	}

	bool RecoverFaults()
	{
		return g_magewellRecoverFaults.load();
	}

#ifdef VP_NO_MAGEWELL
	CComPtr<ACaptureDeviceDiscoverer> CreateDiscoverer(ICaptureDeviceDiscovererCallback& callback)
	{
		return CComPtr<ACaptureDeviceDiscoverer>(new NoMagewellDiscoverer(callback));
	}

	CString UnavailableMessage(const CString& configuredDeviceName)
	{
		CString lower(configuredDeviceName);
		lower.MakeLower();
		if (lower.Find(TEXT("magewell")) < 0 && lower.Find(TEXT("pro capture")) < 0)
			return CString();
		return CString(TEXT("Magewell unavailable. This build was compiled without the Magewell backend."));
	}

	void AppendDeviceNames(std::vector<std::wstring>&) {}
	std::vector<std::wstring> ConnectionNames(const std::wstring&) { return {}; }
#endif
}

#ifndef VP_NO_MAGEWELL

#include <MWFOURCC.h>
#include <LibMWCapture/MWHDMIPackets.h>
#include <AviInfoFrameColorimetry.h>
#include <magewell/MagewellCaptureDevice.h>

namespace
{
	constexpr double kMagewellClockTicksPerSecond = 10000000.0;
}

uint64_t MagewellCaptureDevice::MissedFramesBetween(int64_t previousStart100ns,
	int64_t currentStart100ns, uint32_t framePeriod100ns, uint64_t maxGapFrames)
{
	if (framePeriod100ns == 0 || currentStart100ns <= previousStart100ns)
		return 0;
	const uint64_t delta = static_cast<uint64_t>(currentStart100ns - previousStart100ns);
	// Nearest whole number of frame periods; jitter below half a period is 0.
	const uint64_t periods = (delta + framePeriod100ns / 2) / framePeriod100ns;
	if (periods <= 1 || periods > maxGapFrames)
		return 0;
	return periods - 1;
}

void MagewellCaptureDevice::OrderPrimariesByChromaticity(const double x[3],
	const double y[3], int& redIndex, int& greenIndex, int& blueIndex)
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

void MagewellCaptureDevice::SetRecoverFaults(bool on)
{
	MagewellBackend::SetRecoverFaults(on);
}

bool MagewellCaptureDevice::RecoverFaults()
{
	return MagewellBackend::RecoverFaults();
}

bool MagewellCaptureDevice::RecoverableHoldOff(bool haveState, uint32_t consecutiveFaults,
	bool realSignalChange, std::chrono::steady_clock::time_point now,
	std::chrono::steady_clock::time_point retryAfter)
{
	return !haveState && consecutiveFaults > 0 && !realSignalChange && now < retryAfter;
}

uint32_t MagewellCaptureDevice::RecoverableFaultBackoffMs(uint32_t consecutiveFaults)
{
	const uint32_t shift = consecutiveFaults == 0 ? 0 :
		(std::min)(consecutiveFaults - 1, 7u);
	return (std::min)(250u << shift, 30000u);
}

void MagewellCaptureDevice::ClearInfoFrameLogCache() const
{
	std::lock_guard<std::mutex> lock(m_hdrInfoFrameLogMutex);
	m_lastHdrInfoFrameLog.clear();
	m_lastAviInfoFrameLog.clear();
}

void MagewellCaptureDevice::LogHdrInfoFrameIfChanged(int eotf,
	int redIndex, int greenIndex, int blueIndex, const HDRData& hdrData) const
{
	// Bug hunt 2026-10-17: read on every signal poll (4 per second) and on
	// every InfoFrame notification; log only when the payload changes.
	char description[512] = {};
	_snprintf_s(description, _TRUNCATE,
		"eotf=%d wire order R,G,B=%d,%d,%d primaries R(%.4f,%.4f) G(%.4f,%.4f) B(%.4f,%.4f) "
		"white=(%.4f,%.4f) maxLum=%.0f minLum=%.4f maxCLL=%.0f maxFALL=%.0f",
		eotf, redIndex, greenIndex, blueIndex,
		hdrData.displayPrimaryRedX, hdrData.displayPrimaryRedY,
		hdrData.displayPrimaryGreenX, hdrData.displayPrimaryGreenY,
		hdrData.displayPrimaryBlueX, hdrData.displayPrimaryBlueY,
		hdrData.whitePointX, hdrData.whitePointY,
		hdrData.masteringDisplayMaxLuminance,
		hdrData.masteringDisplayMinLuminance,
		hdrData.maxCll, hdrData.maxFall);
	bool changed = false;
	{
		std::lock_guard<std::mutex> lock(m_hdrInfoFrameLogMutex);
		if (m_lastHdrInfoFrameLog != description)
		{
			m_lastHdrInfoFrameLog = description;
			changed = true;
		}
	}
	if (changed)
		DebugLog::Log("Magewell HDR InfoFrame: %s", description);
}

bool MagewellCaptureDevice::ReadAviBt2020(
	HCHANNEL channel, const SignalDescription& signal) const
{
	DWORD validFlags = 0;
	if (m_sdkInstance->Api().MWGetHDMIInfoFrameValidFlag(channel, &validFlags) != MW_SUCCEEDED ||
		(validFlags & MWCAP_HDMI_INFOFRAME_MASK_AVI) == 0)
		return false;
	HDMI_INFOFRAME_PACKET packet = {};
	if (m_sdkInstance->Api().MWGetHDMIInfoFramePacket(
		channel, MWCAP_HDMI_INFOFRAME_ID_AVI, &packet) != MW_SUCCEEDED)
		return false;
	// The payload union starts at PB1 (the HDR read takes byEOTF, PB1,
	// from the same offset), so the AVI bytes PB1..PB3 are read from there.
	const uint8_t* payload =
		reinterpret_cast<const uint8_t*>(&packet.hdrInfoFramePayload);
	const AviInfoFrameBytes avi = DecodeAviInfoFrameBytes(payload, 3);
	// Cross-check the AVI pixel encoding with the SDK's RGB status; a mismatch
	// means the layout assumption does not hold, so the AVI read is ignored.
	const bool consistent = avi.valid && avi.pixelEncoding == 0 &&
		signal.colorFormat == MWCAP_VIDEO_COLOR_FORMAT_RGB;
	char description[160] = {};
	_snprintf_s(description, _TRUNCATE, "Y=%d C=%d EC=%d bt2020=%d consistent=%d",
		avi.pixelEncoding, avi.colorimetry, avi.extended, avi.bt2020 ? 1 : 0,
		consistent ? 1 : 0);
	bool changed = false;
	{
		std::lock_guard<std::mutex> lock(m_hdrInfoFrameLogMutex);
		if (m_lastAviInfoFrameLog != description)
		{
			m_lastAviInfoFrameLog = description;
			changed = true;
		}
	}
	if (changed)
		DebugLog::Log("Magewell AVI InfoFrame (RGB input): %s", description);
	return consistent && avi.bt2020;
}

ColorSpace MagewellCaptureDevice::ResolveYuv601ColorSpace(
	HCHANNEL channel, const SignalDescription& signal) const
{
	if (signal.height <= 576)
		return signal.height == 576 ? ColorSpace::REC_601_576 : ColorSpace::REC_601_525;
	// Hunt 2 (08 #4): above 576 lines, the AVI InfoFrame colorimetry decides:
	// a declared BT.601 keeps the BT.601 matrix; no AVI InfoFrame or C = 00
	// keeps CTA-861's HD default, BT.709.
	AviColorimetry declared = AviColorimetry::NoData;
	DWORD validFlags = 0;
	HDMI_INFOFRAME_PACKET avi = {};
	if (m_sdkInstance->Api().MWGetHDMIInfoFrameValidFlag(channel, &validFlags) == MW_SUCCEEDED &&
		(validFlags & MWCAP_HDMI_INFOFRAME_MASK_AVI) != 0 &&
		m_sdkInstance->Api().MWGetHDMIInfoFramePacket(channel, MWCAP_HDMI_INFOFRAME_ID_AVI, &avi) == MW_SUCCEEDED)
		declared = DecodeAviColorimetry(avi.aviInfoFramePayload.byColorimetry,
			avi.aviInfoFramePayload.byExtendedColorimetry);
	return declared == AviColorimetry::Bt601
		? Rec601ColorSpace(signal.height,
			signal.frameDuration100ns > 0
				? kMagewellClockTicksPerSecond / signal.frameDuration100ns : 0.0)
		: ColorSpace::REC_709;
}

bool MagewellCaptureDevice::TryChooseLimitedRgb8AsRgb10(
	const SignalDescription& signal, const std::vector<DWORD>& supportedFormats,
	DWORD& fourcc, VideoFrameEncoding& encoding)
{
	// audit 2026-10-16 (BTB/WTW rule, DIV-CAP-02): capture limited 8-bit RGB
	// as RGB10 -> R10l so BTB/WTW survive; never reroute the raw DV RGB8 tunnel.
	if (signal.rawRgbTunnel || signal.quantRange != MWCAP_VIDEO_QUANTIZATION_LIMITED)
		return false;
	const bool hasRgb10 = std::find(supportedFormats.begin(), supportedFormats.end(),
		static_cast<DWORD>(MWFOURCC_RGB10)) != supportedFormats.end();
	if (hasRgb10)
	{
		fourcc = MWFOURCC_RGB10;
		encoding = VideoFrameEncoding::R10l;
		return true;
	}
	const bool hasArgb = std::find(supportedFormats.begin(), supportedFormats.end(),
		static_cast<DWORD>(MWFOURCC_ARGB)) != supportedFormats.end();
	if (hasArgb)
		DebugLog::Log("Magewell: limited-range 8-bit RGB captured as full-range ARGB (card lacks RGB10); BTB/WTW are clipped by the card");
	return false;
}

bool MagewellCaptureDevice::RecoverableFaultTracker::ShouldHoldOff(
	bool haveState, bool realSignalChange) const
{
	return RecoverableHoldOff(haveState, recoverableFaults, realSignalChange,
		std::chrono::steady_clock::now(), recoverableRetryAfter);
}

void MagewellCaptureDevice::RecoverableFaultTracker::OnSignalLockRead(bool locked)
{
	// Post-merge audit 2026-10-17: unlocked -> locked is a new source; its
	// faults start again from the shortest back-off.
	if (locked && lastSignalLock == 0 && recoverableFaults > 0)
	{
		DebugLog::Log("Magewell: signal locked again; recoverable fault back-off reset (%u fault(s))",
			recoverableFaults);
		recoverableFaults = 0;
		recoverableRetryAfter = std::chrono::steady_clock::time_point();
	}
	lastSignalLock = locked ? 1 : 0;
}

void MagewellCaptureDevice::RecoverableFaultTracker::RecordFault(
	const char* reason, uint32_t backoffOverrideMs)
{
	validPending = true;
	budgetStarving = false;
	++recoverableFaults;
	const auto backoff = std::chrono::milliseconds(backoffOverrideMs != 0 ?
		backoffOverrideMs : RecoverableFaultBackoffMs(recoverableFaults));
	recoverableRetryAfter = std::chrono::steady_clock::now() + backoff;
	if (recoverableFaults == 1)
		DebugLog::Log(
			"Magewell recoverable capture fault: %s; video held invalid, "
			"device restarts internally (first in %lld ms, back-off to %u ms)",
			reason, static_cast<long long>(backoff.count()),
			RecoverableFaultBackoffMs(~0u));
}

bool MagewellCaptureDevice::RecoverableFaultTracker::ConsumeBudgetStarvation()
{
	if (!budgetStarving ||
		std::chrono::steady_clock::now() - budgetStarvingSince < std::chrono::seconds(1))
		return false;
	budgetStarving = false;
	return true;
}

MagewellCaptureDevice::RecoverableFaultTracker::BudgetGrowAction
MagewellCaptureDevice::RecoverableFaultTracker::OnBudgetGrowException(
	const char* what, size_t poolSize)
{
	if (!RecoverFaults())
		return BudgetGrowAction::Rethrow;
	++droppedForBudget;
	const auto now = std::chrono::steady_clock::now();
	if (!budgetStarving)
	{
		budgetStarving = true;
		budgetStarvingSince = now;
	}
	else if (now - budgetStarvingSince >= std::chrono::seconds(1))
	{
		budgetStarving = false;
		return BudgetGrowAction::TriggerFault;
	}
	if (!budgetDropLogged || now - lastBudgetDropLog >= std::chrono::seconds(10))
	{
		DebugLog::Log(
			"Magewell capture pool cannot grow beyond %u buffers (%s); "
			"%u frame(s) dropped since last report",
			static_cast<unsigned int>(poolSize), what, droppedForBudget);
		budgetDropLogged = true;
		lastBudgetDropLog = now;
		droppedForBudget = 0;
	}
	return BudgetGrowAction::DropFrame;
}

void MagewellCaptureDevice::RecoverableFaultTracker::MarkRecovered()
{
	validPending = false;
	DebugLog::Log("Magewell capture recovered after %u restart(s)", recoverableFaults);
}

#endif // !VP_NO_MAGEWELL
