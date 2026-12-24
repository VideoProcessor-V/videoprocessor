// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Minimal host bridge called from Bill's VideoProcessorDlg.cpp (3 call sites:
// OnInitDialog, EnterCaptureFrame, and OnClose) so all VP-V GUI orchestration (window
// subclass + COR-05 WM_NCDESTROY cleanup, sidecar RPC server, 1-second timer,
// vpv.cfg live reload, Live Activity Corner Toast, State Report, Calibration
// & Projector Test RPCs, Ambient/Content Intent, HDR inference / DV tunnel
// handoff, capture delivery hooks, queue delay budget sync, thread keyboard
// shortcuts, and shutdown/retry guards) lives strictly inside src/VP-V/gui/.

#include <cstdint>

class CVideoProcessorDlg;
class IVideoRenderer;
class VideoFrame;
class VideoState;

struct VpvGuiHost
{
	struct Detail;

	struct CaptureFrameScope
	{
		CVideoProcessorDlg* dlg = nullptr;
		IVideoRenderer* renderer = nullptr;
		VideoFrame* videoFrame = nullptr;
		VideoState* captureState = nullptr;
		uint64_t tunnelGen = 0;
		uint64_t vetoGenOut = 0;
		bool allowRender = true;
		bool active = false;
		bool probeTunnel = false;
		bool probedOut = false;
		bool measureVeto = false;
		bool vetoBeforeOut = false;

		CaptureFrameScope() = default;
		CaptureFrameScope(const CaptureFrameScope&) = delete;
		CaptureFrameScope& operator=(const CaptureFrameScope&) = delete;
		CaptureFrameScope(CaptureFrameScope&& other) noexcept;
		CaptureFrameScope& operator=(CaptureFrameScope&& other) noexcept = delete;
		~CaptureFrameScope() noexcept;

		explicit operator bool() const noexcept { return allowRender; }
	};

	static void OnInitDialog(CVideoProcessorDlg& dlg);
	static void OnClose(CVideoProcessorDlg& dlg) noexcept;
	static CaptureFrameScope EnterCaptureFrame(CVideoProcessorDlg& dlg,
		IVideoRenderer* renderer,
		VideoFrame& videoFrame);
};
