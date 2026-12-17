// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Stage B1 (refs/112 P3): VP-V subclass of Bill's LibplaceboVideoRenderer and plugin factory
// entry point. LibplaceboVideoRenderer is primary non-virtual public base 0 (and IVideoRenderer
// is primary non-virtual public base 0 of LibplaceboVideoRenderer), so both static_cast and
// dynamic_cast in LibplaceboPluginExports.cpp stay pointer-offset-0 valid.

#include <vprenderer/LibplaceboVideoRenderer.h>
#include <VP-V/host/VpvLvrSeam.h>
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
			VideoConversionOverride videoConversionOverride,
			bool attached = true);
		~Renderer() noexcept override;

		// Class-specific allocation hooks clear DebugLog's cross-DLL external sink
		// AFTER ~LibplaceboVideoRenderer() and ~IVideoRenderer() have completed (zero
		// Bill edits, zero pointer-offset shift, all teardown log lines still captured).
		static void* operator new(size_t size);
		static void operator delete(void* ptr) noexcept;
		static void operator delete(void* ptr, size_t) noexcept;

		// Lifecycle and pipeline virtual overrides
		bool OnVideoState(VideoStateComPtr& videoState) override;
		void OnVideoFrame(VideoFrame& videoFrame) override;
		void Build() override;
		void Stop() override;
		void StopWithIngressDrain(
			const std::function<void()>& drainAfterGraphStop) override;
		void Retire() noexcept override;
		bool FinalizeRetirementForShutdown() noexcept override;
		void Reset() override;
		void ResetLiveQueue() override;
		void SetPostStallResetTelemetrySuppressedUntil(uint64_t untilMs) override;
		void OnDisplayChange() override;
		bool ApplyApplicationState(
			const UnifiedProfileRuntime::Snapshot& snapshot,
			CString& activeState,
			bool& rendererRestartRequired,
			bool& liveResetRequired) override;
		bool GetRenderStallStatus(CString& status) const override;
		std::vector<CString> ActiveShaders() const override;
		bool GetPresentationTimingStatus(CString& status) const override;
		double ExitLatencyMs() const override;
		void SetFrameQueueMaxSize(size_t size) override;
		void SetQueueFramePolicy(
			size_t startupPrerollFrames,
			size_t steadyReserveFrames,
			bool hasSteadyReserveFrames) override;
		void* QueryExtension(const char* iid);

		// 22 VP-V ABI bridge methods (forwarded to VpvHostAccess; zero Bill-class methods)
		bool GetModuleStatus(const char* module, CString& status) const;
		bool InvokeModuleCommand(const char* module, const char* command, CString& reply);
		bool GetDejudderStatus(CString& status) const;
		bool GetSourceResolutionStatus(CString& status) const;
		bool GetFallbacksStatus(CString& status) const;
		bool WriteDiagnosticHistory(
			VpDiagnosticHistorySink sink,
			void* context,
			int64_t referenceQpc) const;
		bool GetLedDriveStatus(CString& status) const;
		bool SuspendLedDriveForTest(CString& reason);
		void ResumeLedDriveAfterTest();
		bool StopLedDriveForShutdown();
		bool GetIntentStatus(IntentStatus& status) const;
		bool GetContentIntentStatus(ContentIntentStatus& status) const;
		void SetAmbientLux(double lux, bool valid, double nowSeconds);
		bool GetCalibrationOutput(Calibration::PatternOutputInfo& info) const;
		bool SetCalibrationPattern(
			const Calibration::PatternRequest& request,
			CString& reason);
		bool SupportsTimedFileFrames() const;
		void OnTimedVideoFrame(VideoFrame& videoFrame, const FileFrameTiming& timing);
		bool WaitForFileFrameSlot(uint32_t timeoutMs);
		void CancelFileFrameWait();
		void SetQueueDelayBudget(int totalMs);
		void SetActivePictureLookaheadAutomatic(bool automatic);
		bool ToggleDvCompareCapture(CString& status);

	private:
		bool m_attached = false;
		std::unique_ptr<RendererAbiBridge> m_abiBridge;
	};
}
