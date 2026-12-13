// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VpvActivityToast.h"

#include <ConfigFile.h>
#include <DebugLog.h>
#include <IRenderer.h>
#include <VP-V/abi/VpvActivityToastInterface.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpuHooks.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/Ramp.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace VpvGui
{
	namespace
	{
		// Derived layout constants for the corner toast stack (1080p reference scale).
		constexpr int kCardFontHeightPx = 20;
		constexpr int kCardPadX = 14;
		constexpr int kCardPadY = 8;
		constexpr int kAccentWidthPx = 4;
		constexpr int kAccentGapPx = 10;
		constexpr int kAccentInsetY = 6;
		constexpr int kRowGapPx = 6;
		constexpr int kCornerRadiusPx = 6;
		constexpr int kMinCardWidthPx = 180;
		constexpr int kMaxCardWidthPx = 680;
		constexpr uint32_t kUntouchedAlphaSentinel = 0xFF000000u;

		uint64_t QueryHostInstanceId(IVideoRenderer* renderer)
		{
			if (!renderer)
				return 0;
			auto* iface = static_cast<Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId*>(
				Vpv::QueryExtension(renderer, Vpv::Diagnostics::ActivityToastGpu::kHostInstanceIdIid));
			return iface ? iface->GetHostInstanceId() : 0;
		}

		// UI-thread timer map keyed by Win32 timerId so multiple controller instances
		// never alias or drop each other's timers.
		std::map<UINT_PTR, ActivityToastController*>& ActiveFadeTimers()
		{
			static std::map<UINT_PTR, ActivityToastController*> timers;
			return timers;
		}

		std::wstring Utf8ToWide(const std::string& utf8)
		{
			if (utf8.empty())
				return std::wstring();
			int needed = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
				utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
			UINT codePage = CP_UTF8;
			DWORD flags = MB_ERR_INVALID_CHARS;
			if (needed <= 0)
			{
				codePage = CP_ACP;
				flags = 0;
				needed = ::MultiByteToWideChar(codePage, flags,
					utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
			}
			if (needed <= 0)
				return std::wstring();
			std::wstring wide(static_cast<size_t>(needed), L'\0');
			::MultiByteToWideChar(codePage, flags,
				utf8.data(), static_cast<int>(utf8.size()), &wide[0], needed);
			return wide;
		}

		COLORREF AccentColorFor(VpvActivityToast::Category category)
		{
			switch (category)
			{
			case VpvActivityToast::Category::LensAspect:     return RGB(96, 178, 255);
			case VpvActivityToast::Category::Subtitles:      return RGB(245, 196, 86);
			case VpvActivityToast::Category::CadenceRefresh: return RGB(92, 214, 158);
			case VpvActivityToast::Category::SourceRebase:   return RGB(178, 138, 255);
			case VpvActivityToast::Category::Resync:         return RGB(245, 136, 98);
			case VpvActivityToast::Category::DolbyVision:    return RGB(238, 192, 92);
			case VpvActivityToast::Category::Hdr:            return RGB(102, 212, 238);
			case VpvActivityToast::Category::LedDrive:       return RGB(154, 224, 108);
			case VpvActivityToast::Category::Fallback:       return RGB(248, 118, 88);
			case VpvActivityToast::Category::System:
			default:                                         return RGB(168, 184, 206);
			}
		}
	}

	bool ReadActivityToastConfig(const ConfigFile& config, VpvActivityToast::Config& out, std::string& error)
	{
		out = VpvActivityToast::Config();
		error.clear();
		bool ok = true;

		std::string raw;
		if (config.TryGetString("vpv", "activity_toast", raw))
		{
			VpvActivityToast::Mode parsed = VpvActivityToast::Mode::Off;
			if (VpvActivityToast::ParseMode(raw, parsed))
				out.mode = parsed;
			else
			{
				error = "unsupported value for vpv.activity_toast: " + raw + " (expected off, brief, or detailed)";
				ok = false;
			}
		}
		if (config.TryGetString("vpv", "activity_toast_corner", raw))
		{
			VpvActivityToast::Corner parsed = VpvActivityToast::Corner::BottomLeft;
			if (VpvActivityToast::ParseCorner(raw, parsed))
				out.corner = parsed;
			else
			{
				if (error.empty())
					error = "unsupported value for vpv.activity_toast_corner: " + raw + " (expected bottom-left or bottom-right)";
				ok = false;
			}
		}
		if (config.TryGetString("vpv", "activity_toast_seconds", raw))
		{
			int parsed = VpvActivityToast::kDefaultDisplaySeconds;
			if (VpvActivityToast::ParseSeconds(raw, parsed))
				out.displaySeconds = parsed;
			else
			{
				if (error.empty())
					error = "unsupported value for vpv.activity_toast_seconds: " + raw + " (expected integer 1..60)";
				ok = false;
			}
		}
		return ok;
	}

	bool RasterizeActivityToastBgra(const std::vector<VpvActivityToast::ToastEntry>& entries,
		std::vector<uint32_t>& outBgra, int& outWidth, int& outHeight, int& outStrideBytes)
	{
		outBgra.clear();
		outWidth = 0;
		outHeight = 0;
		outStrideBytes = 0;
		if (entries.empty())
			return false;

		const size_t rowCount = (std::min)(entries.size(), VpvActivityToast::kMaxVisibleEntries); // VPV-FALLBACK not-a-fallback: Owner-locked 4-row corner toast stack cap
		const size_t firstIndex = entries.size() - rowCount;

		HDC screenDc = ::GetDC(nullptr);
		HDC memDc = screenDc ? ::CreateCompatibleDC(screenDc) : nullptr;
		if (screenDc)
			::ReleaseDC(nullptr, screenDc);
		if (!memDc)
			return false;

		HFONT font = ::CreateFontW(-kCardFontHeightPx, 0, 0, 0, FW_SEMIBOLD,
			FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
		if (!font)
		{
			::DeleteDC(memDc);
			return false;
		}

		HGDIOBJ oldFont = ::SelectObject(memDc, font);
		TEXTMETRICW tm{};
		::GetTextMetricsW(memDc, &tm);
		const int textHeight = tm.tmHeight > 0 ? tm.tmHeight : kCardFontHeightPx;
		const int rowHeight = textHeight + 2 * kCardPadY;

		std::vector<std::wstring> wideLines;
		wideLines.reserve(rowCount);
		int maxTextWidth = 0;
		for (size_t i = 0; i < rowCount; ++i)
		{
			std::wstring line = Utf8ToWide(entries[firstIndex + i].text);
			SIZE extent{};
			if (!line.empty())
				::GetTextExtentPoint32W(memDc, line.c_str(), static_cast<int>(line.size()), &extent);
			if (extent.cx > maxTextWidth)
				maxTextWidth = extent.cx;
			wideLines.push_back(std::move(line));
		}

		const int desiredWidth = kCardPadX + kAccentWidthPx + kAccentGapPx + maxTextWidth + kCardPadX;
		const int cardWidth = (std::max)(kMinCardWidthPx, (std::min)(kMaxCardWidthPx, desiredWidth)); // VPV-FALLBACK not-a-fallback: UI corner card width layout bound (visible DT_END_ELLIPSIS truncation)
		const int totalHeight = static_cast<int>(rowCount) * rowHeight +
			(rowCount > 1 ? static_cast<int>(rowCount - 1) * kRowGapPx : 0);
		if (cardWidth <= 0 || totalHeight <= 0)
		{
			::SelectObject(memDc, oldFont);
			::DeleteObject(font);
			::DeleteDC(memDc);
			return false;
		}

		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = cardWidth;
		bmi.bmiHeader.biHeight = -totalHeight;   // top-down DIB
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 32;
		bmi.bmiHeader.biCompression = BI_RGB;

		void* dibBits = nullptr;
		HBITMAP bitmap = ::CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
		if (!bitmap || !dibBits)
		{
			if (bitmap)
				::DeleteObject(bitmap);
			::SelectObject(memDc, oldFont);
			::DeleteObject(font);
			::DeleteDC(memDc);
			return false;
		}

		uint32_t* dibWords = static_cast<uint32_t*>(dibBits);
		const size_t totalTexels = static_cast<size_t>(cardWidth) * static_cast<size_t>(totalHeight);
		std::fill(dibWords, dibWords + totalTexels, kUntouchedAlphaSentinel);

		HGDIOBJ oldBitmap = ::SelectObject(memDc, bitmap);
		HBRUSH bgBrush = ::CreateSolidBrush(RGB(18, 20, 26));
		HPEN borderPen = ::CreatePen(PS_SOLID, 1, RGB(74, 82, 98));
		HGDIOBJ oldBrush = bgBrush ? ::SelectObject(memDc, bgBrush) : nullptr;
		HGDIOBJ oldPen = borderPen ? ::SelectObject(memDc, borderPen) : nullptr;
		::SetBkMode(memDc, TRANSPARENT);
		::SetTextColor(memDc, RGB(242, 245, 250));

		for (size_t i = 0; i < rowCount; ++i)
		{
			const int rowTop = static_cast<int>(i) * (rowHeight + kRowGapPx);
			const int rowBottom = rowTop + rowHeight;
			::RoundRect(memDc, 0, rowTop, cardWidth, rowBottom, kCornerRadiusPx * 2, kCornerRadiusPx * 2);

			const VpvActivityToast::ToastEntry& entry = entries[firstIndex + i];
			HBRUSH accentBrush = ::CreateSolidBrush(AccentColorFor(entry.category));
			if (accentBrush)
			{
				RECT accentRect{
					kCardPadX - 4,
					rowTop + kAccentInsetY,
					kCardPadX - 4 + kAccentWidthPx,
					rowBottom - kAccentInsetY
				};
				::FillRect(memDc, &accentRect, accentBrush);
				::DeleteObject(accentBrush);
			}

			RECT textRect{
				kCardPadX - 4 + kAccentWidthPx + kAccentGapPx,
				rowTop,
				cardWidth - kCardPadX,
				rowBottom
			};
			const std::wstring& line = wideLines[i];
			::DrawTextW(memDc, line.c_str(), static_cast<int>(line.size()), &textRect,
				DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
		}

		::GdiFlush();

		outBgra.assign(totalTexels, 0u);
		for (size_t i = 0; i < rowCount; ++i)
		{
			const VpvActivityToast::ToastEntry& entry = entries[firstIndex + i];
			const double clampedAlpha = RampMath::Clamp01(static_cast<double>(entry.alpha));
			const uint32_t rowAlpha = static_cast<uint32_t>(
				std::lround(clampedAlpha * static_cast<double>(VpvActivityToast::kCardPeakAlpha)));
			if (rowAlpha == 0u)
				continue;

			const int rowTop = static_cast<int>(i) * (rowHeight + kRowGapPx);
			const int rowBottom = (std::min)(totalHeight, rowTop + rowHeight);
			for (int y = rowTop; y < rowBottom; ++y)
			{
				const size_t rowOffset = static_cast<size_t>(y) * static_cast<size_t>(cardWidth);
				for (int x = 0; x < cardWidth; ++x)
				{
					const uint32_t raw = dibWords[rowOffset + static_cast<size_t>(x)];
					if ((raw & kUntouchedAlphaSentinel) != 0u)
						continue;
					const uint32_t b = raw & 0xFFu;
					const uint32_t g = (raw >> 8) & 0xFFu;
					const uint32_t r = (raw >> 16) & 0xFFu;
					const uint32_t pb = (b * rowAlpha + 127u) / 255u;
					const uint32_t pg = (g * rowAlpha + 127u) / 255u;
					const uint32_t pr = (r * rowAlpha + 127u) / 255u;
					outBgra[rowOffset + static_cast<size_t>(x)] =
						(rowAlpha << 24) | (pr << 16) | (pg << 8) | pb;
				}
			}
		}

		if (oldPen)
			::SelectObject(memDc, oldPen);
		if (oldBrush)
			::SelectObject(memDc, oldBrush);
		if (borderPen)
			::DeleteObject(borderPen);
		if (bgBrush)
			::DeleteObject(bgBrush);
		::SelectObject(memDc, oldBitmap);
		::SelectObject(memDc, oldFont);
		::DeleteObject(bitmap);
		::DeleteObject(font);
		::DeleteDC(memDc);

		outWidth = cardWidth;
		outHeight = totalHeight;
		outStrideBytes = cardWidth * static_cast<int>(sizeof(uint32_t));
		return true;
	}

	ActivityToastController::~ActivityToastController()
	{
		Shutdown();
	}

	void ActivityToastController::SetRendererProvider(RendererProvider provider)
	{
		rendererProvider_ = std::move(provider);
	}

	void ActivityToastController::DetachRenderer()
	{
		StopTimer();
		trackedRenderer_.reset();
		trackedHostInstanceId_ = 0;
		overlayShown_ = false;
		lastRenderSignature_.clear();
		model_.Clear();
		model_.ResetBaseline();
	}

	VpvActivityToast::Config ActivityToastController::EffectiveConfig() const
	{
		VpvActivityToast::Config out = effective_;
		if (originalPathway_)
			out.mode = VpvActivityToast::Mode::Off;
		return out;
	}

	std::shared_ptr<IVideoRenderer> ActivityToastController::LockLiveRenderer() const
	{
		if (rendererProvider_)
			return rendererProvider_();
		return trackedRenderer_.lock();
	}

	void ActivityToastController::TrackRenderer(const std::shared_ptr<IVideoRenderer>& renderer)
	{
		trackedRenderer_ = renderer;
	}

	VOID CALLBACK ActivityToastController::FadeTimerProc(HWND, UINT, UINT_PTR timerId, DWORD)
	{
		auto& timers = ActiveFadeTimers();
		const auto it = timers.find(timerId);
		if (it != timers.end() && it->second)
			it->second->OnFadeTimerAt(::GetTickCount64());
	}

	void ActivityToastController::StartTimer()
	{
		if (fadeTimerId_ != 0)
			return;
		fadeTimerId_ = ::SetTimer(nullptr, 0, VpvActivityToast::kFadeTimerIntervalMs, &FadeTimerProc);
		if (fadeTimerId_ != 0)
			ActiveFadeTimers()[fadeTimerId_] = this;
	}

	void ActivityToastController::StopTimer()
	{
		if (fadeTimerId_ != 0)
		{
			ActiveFadeTimers().erase(fadeTimerId_);
			::KillTimer(nullptr, fadeTimerId_);
			fadeTimerId_ = 0;
		}
	}

	void ActivityToastController::Shutdown()
	{
		StopTimer();
		rendererProvider_ = nullptr;
		trackedRenderer_.reset();
		trackedHostInstanceId_ = 0;
		overlayShown_ = false;
		lastRenderSignature_.clear();
	}

	void ActivityToastController::ClearOverlay(IVideoRenderer* renderer)
	{
		if (overlayShown_ && renderer)
		{
			VpvCalls::SetActivityToastOverlay(renderer, nullptr, 0, 0, 0,
				static_cast<int>(effective_.corner));
		}
		overlayShown_ = false;
		lastRenderSignature_.clear();
	}

	std::string ActivityToastController::BuildRenderSignature() const
	{
		std::ostringstream oss;
		oss << static_cast<int>(effective_.corner) << '|';
		for (const VpvActivityToast::ToastEntry& e : model_.Entries())
		{
			const int alphaByte = static_cast<int>(std::lround(
				RampMath::Clamp01(static_cast<double>(e.alpha)) * 255.0));
			oss << e.id << ':' << static_cast<int>(e.category) << ':' << alphaByte << ':' << e.text << '\n';
		}
		return oss.str();
	}

	void ActivityToastController::PushOverlayIfChanged(IVideoRenderer* renderer)
	{
		if (!renderer)
			return;
		if (!model_.HasVisibleEntries() || originalPathway_ || effective_.mode == VpvActivityToast::Mode::Off)
		{
			ClearOverlay(renderer);
			return;
		}
		const std::string signature = BuildRenderSignature();
		if (overlayShown_ && signature == lastRenderSignature_)
			return;

		int width = 0;
		int height = 0;
		int strideBytes = 0;
		if (!RasterizeActivityToastBgra(model_.Entries(), bgraScratch_, width, height, strideBytes))
		{
			ClearOverlay(renderer);
			return;
		}
		if (VpvCalls::SetActivityToastOverlay(renderer, bgraScratch_.data(), width, height, strideBytes,
			static_cast<int>(effective_.corner)))
		{
			overlayShown_ = true;
			lastRenderSignature_ = signature;
		}
		else
		{
			overlayShown_ = false;
			lastRenderSignature_.clear();
		}
	}

	void ActivityToastController::OnFadeTimerAt(uint64_t nowMs)
	{
		const std::shared_ptr<IVideoRenderer> live = LockLiveRenderer();
		if (!live)
		{
			overlayShown_ = false;
			lastRenderSignature_.clear();
			model_.Clear();
			model_.ResetBaseline();
			StopTimer();
			return;
		}
		if (originalPathway_ || effective_.mode == VpvActivityToast::Mode::Off)
		{
			ClearOverlay(live.get());
			StopTimer();
			return;
		}
		if (model_.Tick(nowMs))
			PushOverlayIfChanged(live.get());
		if (!model_.HasVisibleEntries())
		{
			ClearOverlay(live.get());
			StopTimer();
		}
	}

	void ActivityToastController::ApplyConfigured(const VpvActivityToast::Config& cfg,
		bool originalPathway, const std::shared_ptr<IVideoRenderer>& renderer, bool clearOverride)
	{
		configured_ = cfg;
		configured_.displaySeconds = VpvActivityToast::ClampSeconds(configured_.displaySeconds);
		originalPathway_ = originalPathway;
		TrackRenderer(renderer);

		if (originalPathway_)
		{
			effective_ = configured_;
			sessionOverride_ = false;
		}
		else if (clearOverride || !sessionOverride_)
		{
			effective_ = configured_;
			sessionOverride_ = false;
		}
		else
		{
			effective_.corner = configured_.corner;
			effective_.displaySeconds = configured_.displaySeconds;
		}

		const VpvActivityToast::Config applied = EffectiveConfig();
		model_.SetConfig(applied);

		if (applied.mode == VpvActivityToast::Mode::Off)
		{
			ClearOverlay(renderer.get());
			StopTimer();
			return;
		}
		if (model_.HasVisibleEntries() && renderer)
		{
			PushOverlayIfChanged(renderer.get());
			StartTimer();
		}
		else
		{
			StopTimer();
		}
	}

	void ActivityToastController::SetOriginalPathway(bool originalPathway,
		const std::shared_ptr<IVideoRenderer>& renderer)
	{
		if (originalPathway == originalPathway_ && trackedRenderer_.lock() == renderer)
			return;
		ApplyConfigured(configured_, originalPathway, renderer, originalPathway);
	}

	void ActivityToastController::CycleHotkey(const std::shared_ptr<IVideoRenderer>& renderer, uint64_t nowMs,
		std::string& statusLine, bool& overrideActive, std::string& overrideValue)
	{
		TrackRenderer(renderer);
		if (originalPathway_)
		{
			ClearOverlay(renderer.get());
			StopTimer();
			statusLine = "Activity toast: off (Original pathway)";
			overrideActive = false;
			overrideValue.clear();
			DebugLog::Log("%s", statusLine.c_str());
			return;
		}

		const VpvActivityToast::Mode next = VpvActivityToast::CycleMode(effective_.mode);
		effective_.mode = next;
		sessionOverride_ = (effective_.mode != configured_.mode);
		overrideActive = sessionOverride_;
		overrideValue = VpvActivityToast::ModeName(next);
		model_.SetConfig(effective_);

		statusLine = std::string("Activity toast: ") + VpvActivityToast::ModeDisplayName(next);
		DebugLog::Log("Activity toast hotkey: mode=%s corner=%s seconds=%d override=%d",
			VpvActivityToast::ModeName(next), VpvActivityToast::CornerName(effective_.corner),
			effective_.displaySeconds, sessionOverride_ ? 1 : 0);

		if (next == VpvActivityToast::Mode::Off)
		{
			ClearOverlay(renderer.get());
			StopTimer();
			return;
		}
		model_.PushNotice(VpvActivityToast::Category::System, statusLine, nowMs);
		PushOverlayIfChanged(renderer.get());
		if (model_.HasVisibleEntries() && renderer)
			StartTimer();
	}

	void ActivityToastController::Poll(const std::shared_ptr<IVideoRenderer>& renderer, bool hdrInferred,
		bool dvTunnelHandedOff, const std::string& fallbackHeading, uint64_t nowMs)
	{
		const std::shared_ptr<IVideoRenderer> prev = trackedRenderer_.lock();
		const uint64_t hostInstanceId = QueryHostInstanceId(renderer.get());
		if (renderer.get() != prev.get())
		{
			TrackRenderer(renderer);
			trackedHostInstanceId_ = hostInstanceId;
			overlayShown_ = false;
			lastRenderSignature_.clear();
			model_.ResetBaseline();
			if (!renderer)
			{
				model_.Clear();
				StopTimer();
				return;
			}
		}
		else if (hostInstanceId != 0 && hostInstanceId != trackedHostInstanceId_)
		{
			// Same renderer pointer but new ImplState instance (e.g. rebuild or address reuse):
			// force overlay re-upload on the new GPU host without discarding visible toast entries.
			const bool hadPreviousHost = (trackedHostInstanceId_ != 0);
			trackedHostInstanceId_ = hostInstanceId;
			if (hadPreviousHost)
			{
				overlayShown_ = false;
				lastRenderSignature_.clear();
			}
		}

		if (originalPathway_ || effective_.mode == VpvActivityToast::Mode::Off || !renderer)
		{
			if (overlayShown_)
				ClearOverlay(renderer.get());
			StopTimer();
			return;
		}

		VpvActivityToast::LiveActivitySnapshot snap;
		const bool hasSnapshot = VpvCalls::GetActivityToastSnapshot(renderer.get(), snap);
		if (!hasSnapshot || !snap.active || snap.originalPathway)
		{
			if (snap.originalPathway)
			{
				model_.Clear();
				model_.ResetBaseline();
				ClearOverlay(renderer.get());
				StopTimer();
				return;
			}
			const bool ticked = model_.Tick(nowMs);
			if (model_.HasVisibleEntries())
			{
				if (ticked || !overlayShown_)
					PushOverlayIfChanged(renderer.get());
				StartTimer();
			}
			else
			{
				if (overlayShown_)
					ClearOverlay(renderer.get());
				StopTimer();
			}
			return;
		}

		snap.hdrInferred = hdrInferred;
		snap.dvTunnelHandedOff = dvTunnelHandedOff;
		if (!fallbackHeading.empty())
		{
			const std::string mergedHeading = VpvActivityToast::MergeFallbackHeadings(
				fallbackHeading, snap.fallbackHeading);
			VpvActivityToast::CopyFallbackHeading(snap, mergedHeading);
		}

		const bool observed = model_.Observe(snap, nowMs, &FallbackPlainText::FormatHeadingNotice);
		const bool ticked = model_.Tick(nowMs);
		if (model_.HasVisibleEntries())
		{
			if (observed || ticked || !overlayShown_)
				PushOverlayIfChanged(renderer.get());
			StartTimer();
		}
		else
		{
			if (overlayShown_)
				ClearOverlay(renderer.get());
			StopTimer();
		}
	}
}
