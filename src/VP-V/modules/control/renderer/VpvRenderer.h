// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Stage B1 (refs/112 P3): VP-V subclass of Bill's LibplaceboVideoRenderer and plugin factory
// entry point. LibplaceboVideoRenderer is primary non-virtual public base 0 (and IVideoRenderer
// is primary non-virtual public base 0 of LibplaceboVideoRenderer), so both static_cast and
// dynamic_cast in LibplaceboPluginExports.cpp stay pointer-offset-0 valid.

#include <vprenderer/LibplaceboVideoRenderer.h>
#include <VP-V/modules/control/renderer/VpvHostAccess.h>
#include <VP-V/modules/control/renderer/VpvRendererFactory.h>

#include <memory>

namespace Vpv
{
	class RendererAbiBridge;

	class Renderer final : public LibplaceboVideoRenderer
	{
	public:
		Renderer(
			IRendererCallback& callback,
			uint32_t rendererGeneration,
			HWND videoHwnd,
			ITimingClock* timingClock,
			bool useFrameQueue,
			size_t frameQueueMaxSize,
			VideoConversionOverride videoConversionOverride);
		~Renderer() noexcept override;

		// Class-specific allocation hooks clear DebugLog's cross-DLL external sink
		// AFTER ~LibplaceboVideoRenderer() and ~IVideoRenderer() have completed (zero
		// Bill edits, zero pointer-offset shift, all teardown log lines still captured).
		static void* operator new(size_t size);
		static void operator delete(void* ptr) noexcept;
		static void operator delete(void* ptr, size_t) noexcept;

		bool OnVideoState(VideoStateComPtr& videoState) override;
		void OnVideoFrame(VideoFrame& videoFrame) override;
		void Build() override;
		void Retire() noexcept override;
		bool FinalizeRetirementForShutdown() noexcept override;
		void Reset() override;
		void ResetLiveQueue() override;
		void OnDisplayChange() override;
		bool GetRenderStallStatus(CString& status) const override;
		void* QueryExtension(const char* iid) override;

	private:
		std::unique_ptr<RendererAbiBridge> m_abiBridge;
	};
}
