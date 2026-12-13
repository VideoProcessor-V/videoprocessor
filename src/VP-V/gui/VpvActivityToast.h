// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Live Activity Corner Toast — Win32 GDI premultiplied BGRA vertical stack rasterizer,
// [vpv] configuration loader, and UI-thread controller with 50 ms fade timer active ONLY
// while toasts are visible (zero idle CPU cost) and lifetime-safe renderer binding.

#include <VP-V/core/ActivityToastModel.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#ifndef _WINDOWS_
#include <Windows.h>
#endif

class ConfigFile;
class IVideoRenderer;

namespace VpvGui
{
	// Reads [vpv] activity_toast, activity_toast_corner, activity_toast_seconds.
	// Defaults: off, bottom-left, 4. Returns false (with descriptive error) if any
	// present value is invalid while keeping valid defaults on `out`.
	bool ReadActivityToastConfig(const ConfigFile& config, VpvActivityToast::Config& out, std::string& error);

	// Rasterizes the visible vertical stack (up to 4 entries) into a premultiplied BGRA
	// buffer (0xAARRGGBB packed uint32_t). Returns false when `entries` is empty or
	// GDI surface creation fails.
	bool RasterizeActivityToastBgra(const std::vector<VpvActivityToast::ToastEntry>& entries,
		std::vector<uint32_t>& outBgra, int& outWidth, int& outHeight, int& outStrideBytes);

	// UI-thread controller owned by VpvGuiInternal::DialogState.
	class ActivityToastController
	{
	public:
		using RendererProvider = std::function<std::shared_ptr<IVideoRenderer>()>;

		ActivityToastController() = default;
		~ActivityToastController();

		ActivityToastController(const ActivityToastController&) = delete;
		ActivityToastController& operator=(const ActivityToastController&) = delete;

		// Binds a live renderer provider (e.g., atomic load of CVideoProcessorDlg::m_videoRenderer)
		// so the 50 ms WM_TIMER callback never dereferences a retiring or destroyed renderer.
		void SetRendererProvider(RendererProvider provider);

		// Explicitly detaches from any tracked renderer and stops the fade timer.
		void DetachRenderer();

		// Applies configured [vpv] settings and pathway state (live-safe, no renderer restart).
		void ApplyConfigured(const VpvActivityToast::Config& cfg, bool originalPathway,
			const std::shared_ptr<IVideoRenderer>& renderer, bool clearOverride);

		// Updates the Original-pathway gate immediately (e.g., on live pathway switch).
		void SetOriginalPathway(bool originalPathway, const std::shared_ptr<IVideoRenderer>& renderer);

		// Hotkey toggle (default Ctrl+Alt+T): cycles Off -> Brief -> Detailed -> Off.
		// Refuses with a clear status line on the Original pathway.
		void CycleHotkey(const std::shared_ptr<IVideoRenderer>& renderer, uint64_t nowMs,
			std::string& statusLine, bool& overrideActive, std::string& overrideValue);

		// Polled from PollDialogStatusAndRecordCrashState on the UI thread.
		void Poll(const std::shared_ptr<IVideoRenderer>& renderer, bool hdrInferred, bool dvTunnelHandedOff,
			const std::string& fallbackHeading, uint64_t nowMs);

		// Deterministic fade-timer step (called by WM_TIMER callback and unit tests).
		void OnFadeTimerAt(uint64_t nowMs);

		// Kills any active UI fade timer and detaches renderer references (called on OnDestroy).
		void Shutdown();

		VpvActivityToast::Config ConfiguredConfig() const { return configured_; }
		VpvActivityToast::Config EffectiveConfig() const;
		bool IsTimerActive() const { return fadeTimerId_ != 0; }
		bool HasVisibleEntries() const { return model_.HasVisibleEntries(); }

	private:
		static VOID CALLBACK FadeTimerProc(HWND hwnd, UINT msg, UINT_PTR timerId, DWORD timeMs);

		std::shared_ptr<IVideoRenderer> LockLiveRenderer() const;
		void TrackRenderer(const std::shared_ptr<IVideoRenderer>& renderer);
		void StartTimer();
		void StopTimer();
		void ClearOverlay(IVideoRenderer* renderer);
		void PushOverlayIfChanged(IVideoRenderer* renderer);
		std::string BuildRenderSignature() const;

		VpvActivityToast::Model model_;
		VpvActivityToast::Config configured_;
		VpvActivityToast::Config effective_;
		bool sessionOverride_ = false;
		bool originalPathway_ = false;
		UINT_PTR fadeTimerId_ = 0;
		bool overlayShown_ = false;
		std::string lastRenderSignature_;
		uint64_t trackedHostInstanceId_ = 0;
		RendererProvider rendererProvider_;
		std::weak_ptr<IVideoRenderer> trackedRenderer_;
		std::vector<uint32_t> bgraScratch_;
	};
}
