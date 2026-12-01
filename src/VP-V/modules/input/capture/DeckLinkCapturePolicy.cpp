// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#pragma warning(disable : 26812)  // class enum over class in BM API

#include <cmath>
#include <stdexcept>

#include <VP-V/modules/input/capture/DeckLinkCapturePolicy.h>
#include <blackmagic_decklink/BlackMagicDeckLinkCaptureDevice.h>
#include <blackmagic_decklink/BlackMagicDeckLinkTranslate.h>
#include <CaptureDisplayFixes.h>
#include <DebugLog.h>
#include <StringUtils.h>
#include <VideoState.h>

namespace VpvCapturePolicy
{
	double DeckLinkDeliveryModeFps(BMDTimeValue frameDuration, BMDTimeScale timeScale, BMDDisplayMode mode)
	{
		// audit 2026-10-16 (DIV-CAP-01): card's GetFrameRate preferred; table fallback returns 0 on unknown mode.
		if (frameDuration > 0 && timeScale > 0)
			return (double)timeScale / (double)frameDuration;
		try { return FPS(mode); }
		catch (...) { return 0.0; }
	}
}

double BlackMagicDeckLinkCaptureDevice::DeliveryModeFps(
	BMDTimeValue frameDuration, BMDTimeScale timeScale, BMDDisplayMode mode)
{
	return VpvCapturePolicy::DeckLinkDeliveryModeFps(frameDuration, timeScale, mode);
}

void BlackMagicDeckLinkCaptureDevice::TearDownPreviousInput()
{
	// Bug hunt 2 (L1): after a forced profile stop the GUI sees READY and never calls StopCapture().
	if (!m_deckLinkInput)
		return;
	const bool forcedStop = m_streamsForcedToStop.exchange(false, std::memory_order_acq_rel);
	const HRESULT stopResult = m_deckLinkInput->StopStreams();
	const HRESULT callbackResult = m_deckLinkInput->SetCallback(nullptr);
	const HRESULT disableResult = m_deckLinkInput->DisableVideoInput();
	DebugLog::Log("BlackMagic: StartCapture tore down the previous run's input (forced_stop=%d StopStreams=0x%08lx SetCallback=0x%08lx DisableVideoInput=0x%08lx)",
		forcedStop ? 1 : 0, stopResult, callbackResult, disableResult);
	m_deckLinkInput.Release();
	m_deckLinkInput = nullptr;
}

void BlackMagicDeckLinkCaptureDevice::LogClockReadFailure()
{
	static std::atomic<int> clockFailureLogs{ 0 };
	if (clockFailureLogs.fetch_add(1) < 5)
		DebugLog::Log("BlackMagic: hardware clock read failed; returning the last good clock value");
}

bool BlackMagicDeckLinkCaptureDevice::ResolveModeFrameRate(
	IDeckLinkDisplayMode* newMode, CaptureRunToken captureRunToken,
	BMDTimeValue& modeFrameDuration, BMDTimeScale& modeTimeScale)
{
	modeFrameDuration = 0;
	modeTimeScale = 0;
	if (newMode->GetFrameRate(&modeFrameDuration, &modeTimeScale) != S_OK ||
		modeFrameDuration <= 0 || modeTimeScale <= 0)
	{
		modeFrameDuration = modeTimeScale = 0;
		DeckLinkModeTableFrameRate(newMode->GetDisplayMode(), modeFrameDuration, modeTimeScale);
	}
	if (modeFrameDuration <= 0 || modeTimeScale <= 0)
	{
		DebugLog::Log("BlackMagic: display mode 0x%08x %ldx%ld reports no usable frame rate; video state invalid until the next format change",
			(unsigned int)newMode->GetDisplayMode(), newMode->GetWidth(), newMode->GetHeight());
		ResetVideoState();
		m_previousTimingClockFrameTime = TIMING_CLOCK_TIME_INVALID;
		SendVideoStateCallback(captureRunToken);
		Error(TEXT("DeckLink reported a display mode with no usable frame rate; waiting for the next format change"));
		return false;
	}
#ifdef _DEBUG
	{
		BMDTimeValue tableDuration = 0;
		BMDTimeScale tableScale = 0;
		if (DeckLinkModeTableFrameRate(newMode->GetDisplayMode(), tableDuration, tableScale))
			assert(fabs((double)tableScale / tableDuration -
				(double)modeTimeScale / modeFrameDuration) < 0.01);
	}
#endif
	return true;
}

void BlackMagicDeckLinkCaptureDevice::RewriteYCbCr12Flags(
	IDeckLinkDisplayMode* newMode, BMDDetectedVideoInputFormatFlags& detectedSignalFlags)
{
	if (!DeckLinkIsYCbCr12(detectedSignalFlags) ||
		m_formatPreferences.ycbcr12 == DeckLinkCaptureFormatPreferences::YCbCr12Capture::Off)
		return;
	auto supported = [this, newMode](BMDPixelFormat candidate)
	{
		BOOL ok = FALSE;
		BMDDisplayMode actualMode = newMode->GetDisplayMode();
		const HRESULT result = m_deckLinkInput->DoesSupportVideoMode(
			m_captureInputId, newMode->GetDisplayMode(), candidate,
			bmdNoVideoInputConversion, bmdSupportedVideoModeDefault, &actualMode, &ok);
		return SUCCEEDED(result) && ok;
	};
	const bool rgb12 = m_formatPreferences.ycbcr12 == DeckLinkCaptureFormatPreferences::YCbCr12Capture::Rgb12 &&
		(supported(m_formatPreferences.rgb12) || supported(bmdFormat12BitRGB) || supported(bmdFormat12BitRGBLE));
	detectedSignalFlags = rgb12 ? DeckLinkYCbCr12AsRgb12(detectedSignalFlags) : DeckLinkYCbCr12AsV210(detectedSignalFlags);
	DebugLog::Log("BlackMagic: the signal is 12-bit YCbCr 4:2:2; capturing it as %s ([decklink] ycbcr_12bit_capture)",
		rgb12 ? "12-bit RGB (all 12 bits; the card converts the colour to full-range R12B, so BTB/WTW are clipped)" :
			"10-bit 4:2:2 (v210; BTB/WTW kept)");
}

void BlackMagicDeckLinkCaptureDevice::UpdateActiveModeMetrics(
	IDeckLinkDisplayMode* newMode, BMDPixelFormat bmdPixelFormat,
	BMDTimeValue modeFrameDuration, BMDTimeScale modeTimeScale)
{
	m_modeWidth = newMode->GetWidth();
	m_modeHeight = newMode->GetHeight();
	m_modeFrameDuration = modeFrameDuration;
	m_modeTimeScale = modeTimeScale;
	m_ticksPerFrame = (timingclocktime_t)round(
		(double)modeFrameDuration * (double)TimingClockTicksPerSecond() / (double)modeTimeScale);
	m_expectedRowBytes = 0;
	try
	{
		VideoState rowState;
		rowState.displayMode = TranslateDeckLinkDisplayMode(newMode);
		rowState.videoFrameEncoding = Translate(bmdPixelFormat, ColorSpace::UNKNOWN);
		m_expectedRowBytes = (long)rowState.BytesPerRow();
	}
	catch (const std::exception& e)
	{
		DebugLog::Log("BlackMagic: no row-size check for this mode/packing: %s", e.what());
	}
}

bool BlackMagicDeckLinkCaptureDevice::CheckFrameGeometry(IDeckLinkVideoInputFrame* videoFrame)
{
	if ((m_modeWidth > 0 && videoFrame->GetWidth() != m_modeWidth) ||
		(m_modeHeight > 0 && videoFrame->GetHeight() != m_modeHeight) ||
		videoFrame->GetPixelFormat() != m_bmdPixelFormat ||
		(m_expectedRowBytes > 0 && videoFrame->GetRowBytes() != m_expectedRowBytes))
	{
		++m_missedVideoFrameCount;
		if (++m_frameGeometryDrops == 1 || m_frameGeometryDrops % 300 == 0)
			DebugLog::Log("BlackMagic: dropped frame with unexpected geometry (%llu so far): %ldx%ld rowBytes=%ld format=0x%08x, expected %ldx%ld rowBytes=%ld format=0x%08x",
				(unsigned long long)m_frameGeometryDrops,
				videoFrame->GetWidth(), videoFrame->GetHeight(), videoFrame->GetRowBytes(),
				(unsigned int)videoFrame->GetPixelFormat(),
				m_modeWidth, m_modeHeight, m_expectedRowBytes, (unsigned int)m_bmdPixelFormat);
		return false;
	}
	return true;
}

bool BlackMagicDeckLinkCaptureDevice::ClearLatchedEotfIfNoHdr(IDeckLinkVideoInputFrame* videoFrame)
{
	if ((videoFrame->GetFlags() & bmdFrameContainsHDRMetadata) != 0 ||
		m_videoEotf == BMD_EOTF_INVALID || m_videoEotf == 0)
		return false;
	DebugLog::Log(
		"BlackMagic: EOTF unreadable on a frame without HDR metadata; clearing latched EOTF %lld to SDR",
		static_cast<long long>(m_videoEotf));
	m_videoEotf = 0;
	return true;
}

void BlackMagicDeckLinkCaptureDevice::LogFrameArrivedException(const char* error)
{
	const ULONGLONG now = GetTickCount64();
	++m_frameArrivedExceptionCount;
	if (m_frameArrivedExceptionLastLogTick != 0 &&
		now - m_frameArrivedExceptionLastLogTick < 10000)
		return;
	DebugLog::Log(
		"BlackMagic: VideoInputFrameArrived exception contained: %s "
		"(%llu occurrence(s) since last report)",
		error, static_cast<unsigned long long>(m_frameArrivedExceptionCount));
	m_frameArrivedExceptionLastLogTick = now;
	m_frameArrivedExceptionCount = 0;
}

void BlackMagicDeckLinkCaptureDevice::HandleProfileForcedStop()
{
	DebugLog::Log("BlackMagic: profile change forces the streams to stop; stopping capture");
	const CaptureRunToken captureRunToken =
		m_captureRunToken.load(std::memory_order_acquire);
	const bool wasCapturing =
		m_outputCaptureData.exchange(false, std::memory_order_acq_rel);
	m_captureRunToken.store(0, std::memory_order_release);
	if (wasCapturing)
	{
		m_streamsForcedToStop.store(true, std::memory_order_release);
		ResetVideoState();
		m_previousTimingClockFrameTime = TIMING_CLOCK_TIME_INVALID;
		if (m_callback && captureRunToken != 0)
			SendVideoStateCallback(captureRunToken);
		Error(TEXT("DeckLink profile change stopped capture; restart capture to resume"));
	}
}

void BlackMagicDeckLinkCaptureDevice::PopulateValidatedVideoState(VideoState& videoState)
{
	videoState.displayMode = TranslateDeckLinkDisplayMode(m_bmdDisplayMode,
		m_modeWidth, m_modeHeight, m_modeFrameDuration, m_modeTimeScale,
		m_bmdFieldDominance);
	bool reservedEotf = false;
	videoState.eotf = TranslateEOTF(m_videoEotf, &reservedEotf);
	if (reservedEotf)
		DebugLog::Log("BlackMagic: reserved HDR EOTF value %lld treated as SDR",
			static_cast<long long>(m_videoEotf));
	bool rec601OnOtherRaster = false;
	videoState.colorspace = Translate(
		(BMDColorspace)m_videoColorSpace,
		videoState.displayMode->FrameHeight(),
		CaptureDisplayFixes::Enabled(),
		videoState.displayMode->RefreshRateHz(),
		&rec601OnOtherRaster);
	if (rec601OnOtherRaster)
		DebugLog::Log("BlackMagic: source signals Rec.601 on a %ux%u raster at %.3f Hz; carried through as %s",
			videoState.displayMode->FrameWidth(), videoState.displayMode->FrameHeight(),
			videoState.displayMode->RefreshRateHz(),
			videoState.colorspace == ColorSpace::REC_601_625 ? "REC_601_625" : "REC_601_525");
}

void BlackMagicDeckLinkCaptureDevice::HandleRejectedVideoState(
	CaptureRunToken captureRunToken, const char* what)
{
	DebugLog::Log("BlackMagic: video state rejected: %s", what);
	m_videoStateRejected = true;
	try
	{
		VideoStateComPtr invalidState = new VideoState();
		invalidState->valid = false;
		m_callback->OnCaptureDeviceVideoStateChange(
			this, captureRunToken, invalidState);
	}
	catch (...)
	{
		DebugLog::Log("BlackMagic: invalid video state callback threw");
	}
	wchar_t* ew = ToString(what);
	Error(ew);
	delete[] ew;
}

void BlackMagicDeckLinkCaptureDevice::PopulateCardStateSignalDetails(CaptureDeviceCardState& cardState)
{
	LONGLONG intValue = 0;
	IF_S_OK(m_deckLinkStatus->GetInt(bmdDeckLinkStatusDetectedVideoInputMode, &intValue))
	{
		try
		{
			CComPtr<IDeckLinkDisplayMode> detectedMode;
			if (m_deckLinkInput &&
				m_deckLinkInput->GetDisplayMode((BMDDisplayMode)intValue, &detectedMode) == S_OK &&
				detectedMode)
				cardState.inputDisplayMode = TranslateDeckLinkDisplayMode(detectedMode);
			else
				cardState.inputDisplayMode = Translate((BMDDisplayMode)intValue);
		}
		catch (const std::exception& e)
		{
			DebugLog::Log("BlackMagic: card state mode 0x%08x not translated: %s",
				(unsigned int)intValue, e.what());
		}
	}
	IF_S_OK(m_deckLinkStatus->GetInt(bmdDeckLinkStatusDetectedVideoInputFormatFlags, &intValue))
	{
		try
		{
			cardState.inputEncoding = TranslateColorFormat((BMDDetectedVideoInputFormatFlags)intValue);
			cardState.inputBitDepth = TranslateBithDepth((BMDDetectedVideoInputFormatFlags)intValue);
		}
		catch (const std::exception& e)
		{
			DebugLog::Log("BlackMagic: card state format flags 0x%llx not translated: %s",
				(unsigned long long)intValue, e.what());
		}
	}
}

void BlackMagicDeckLinkCaptureDevice::SendCardStateCallbackNoThrow()
{
	try
	{
		SendCardStateCallback();
	}
	catch (const std::exception& e)
	{
		DebugLog::Log("BlackMagic: card state not sent: %s", e.what());
	}
	catch (...)
	{
		DebugLog::Log("BlackMagic: card state not sent: unknown exception");
	}
}
