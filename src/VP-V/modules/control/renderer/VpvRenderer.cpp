// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include "VpvRenderer.h"

#include <ConfigFile.h>
#include <DebugLog.h>
#include <VideoProcessor-VPRenderer/version.h>
#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/abi/VpBuildIdentity.h>
#include <VP-V/modules/input/queue_timing/CallbackGate.h>

#include <exception>
#include <mutex>
#include <new>
#include <type_traits>

static_assert(std::is_base_of<LibplaceboVideoRenderer, Vpv::Renderer>::value,
	"Vpv::Renderer must inherit publicly from LibplaceboVideoRenderer");
static_assert(std::is_nothrow_destructible<Vpv::Renderer>::value,
	"Vpv::Renderer must not throw from its destructor");

namespace Vpv
{
	void RegisterLiveBridge(const IVideoRenderer* renderer, RendererAbiBridge* bridge);
	void UnregisterLiveBridge(const IVideoRenderer* renderer) noexcept;

	namespace
	{
		// Protects g_liveRenderers and g_creatingRenderers so DebugLog's cross-DLL
		// external sink stays installed while any renderer is being constructed or is
		// live, and is cleared once the last renderer finishes tearing down or a
		// failing CreateRenderer call finishes logging its failure reason (preventing
		// jumps into an unloaded host/test DLL during LdrShutdownProcess).
		std::mutex g_sinkMutex;
		size_t g_liveRenderers = 0;
		size_t g_creatingRenderers = 0;

		void ClearExternalSinkLocked() noexcept
		{
			if (g_liveRenderers == 0 && g_creatingRenderers == 0)
				DebugLog::SetExternalSink(nullptr);
		}
	}

	void* Renderer::operator new(size_t size)
	{
		void* ptr = ::operator new(size);
		{
			std::lock_guard<std::mutex> lock(g_sinkMutex);
			++g_liveRenderers;
		}
		return ptr;
	}

	void Renderer::operator delete(void* ptr) noexcept
	{
		if (!ptr)
			return;
		::operator delete(ptr);
		std::lock_guard<std::mutex> lock(g_sinkMutex);
		if (g_liveRenderers > 0)
			--g_liveRenderers;
		ClearExternalSinkLocked();
	}

	void Renderer::operator delete(void* ptr, size_t) noexcept
	{
		operator delete(ptr);
	}

	Renderer::Renderer(
		IRendererCallback& callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride,
		bool attached)
		: LibplaceboVideoRenderer(
			callback,
			rendererGeneration,
			videoHwnd,
			timingClock,
			useFrameQueue,
			frameQueueMaxSize,
			videoConversionOverride)
		, m_attached(attached)
		, m_abiBridge(attached ? MakeRendererAbiBridge(*this) : nullptr)
	{
		// Materialize VP-V RendererState eagerly so pre-Build queries and noexcept
		// teardown paths never allocate lazily inside VpvHostStore.
		(void)VpvHostAccess::IngressGate(*this);
		VpvHostAccess::SetUnattachedOriginalLock(*this, !m_attached);
		if (m_abiBridge)
			Vpv::RegisterLiveBridge(this, m_abiBridge.get());
	}

	Renderer::~Renderer() noexcept
	{
		// L-01: drain all in-flight ingress callbacks (including TimedImpl file frames)
		// BEFORE tearing down VP-V host state and m_abiBridge.
		Vpv::UnregisterLiveBridge(this);
		try
		{
			VpvHostAccess::IngressGate(*this).CloseAndDrain();
		}
		catch (...)
		{
		}
		VpvHostAccess::BeforeRendererDestroying(*this);
		m_abiBridge.reset();
	}

	bool Renderer::OnVideoState(VideoStateComPtr& videoState)
	{
		const Ingress::CallbackGate::Use ingressUse(VpvHostAccess::IngressGate(*this));
		if (!ingressUse)
			return false;
		VpvHostAccess::BeginThreadUnattachedLock(*this);
		struct StageReset
		{
			~StageReset() noexcept { VpvHostAccess::ClearThreadStagedSettings(); }
		} stageReset;
		if (!LibplaceboVideoRenderer::OnVideoState(videoState))
			return false;
		return VpvHostAccess::OnVideoStateCheckRebuild(*this);
	}

	void Renderer::OnVideoFrame(VideoFrame& videoFrame)
	{
		const Ingress::CallbackGate::Use ingressUse(VpvHostAccess::IngressGate(*this));
		if (!ingressUse)
			return;
		LibplaceboVideoRenderer::OnVideoFrame(videoFrame);
	}

	void Renderer::Build()
	{
		Ingress::CallbackGate& gate = VpvHostAccess::IngressGate(*this);
		gate.CloseAndDrain();
		struct GateReopen
		{
			Ingress::CallbackGate& gate;
			~GateReopen()
			{
				VpvHostAccess::ClearThreadStagedSettings();
				gate.Open();
			}
		} reopen{ gate };
		VpvHostAccess::BeforeBuild(*this);
		LibplaceboVideoRenderer::Build();
		VpvHostAccess::AfterBuild(*this);
	}

	void Renderer::Stop()
	{
		VpvHostAccess::BeforeStop(*this);
		LibplaceboVideoRenderer::Stop();
	}

	void Renderer::StopWithIngressDrain(
		const std::function<void()>& drainAfterGraphStop)
	{
		VpvHostAccess::BeforeStop(*this);
		LibplaceboVideoRenderer::StopWithIngressDrain(drainAfterGraphStop);
	}

	void Renderer::Retire() noexcept
	{
		try
		{
			VpvHostAccess::IngressGate(*this).CloseAndDrain();
		}
		catch (...)
		{
		}
		VpvHostAccess::BeforeStop(*this);
		LibplaceboVideoRenderer::Retire();
		VpvHostAccess::AfterRetire(*this);
	}

	bool Renderer::FinalizeRetirementForShutdown() noexcept
	{
		try
		{
			VpvHostAccess::IngressGate(*this).CloseAndDrain();
		}
		catch (...)
		{
		}
		const bool finalized = LibplaceboVideoRenderer::FinalizeRetirementForShutdown();
		VpvHostAccess::AfterRetire(*this);
		return finalized;
	}

	void Renderer::Reset()
	{
		VpvHostAccess::BeforeReset(*this);
		LibplaceboVideoRenderer::Reset();
	}

	void Renderer::ResetLiveQueue()
	{
		VpvHostAccess::BeforeResetLiveQueue(*this);
		LibplaceboVideoRenderer::ResetLiveQueue();
	}

	void Renderer::SetPostStallResetTelemetrySuppressedUntil(uint64_t untilMs)
	{
		// M-2: Upstream Bill v2.0.11-beta LibplaceboPluginVideoRenderer inherited IRenderer.h:181's
		// no-op. Keep Original pathway (and unattached direct-DLL lock) an identical no-op.
		if (!m_attached || VpvHostAccess::IsRendererOriginalPathway(*this))
			return;
		LibplaceboVideoRenderer::SetPostStallResetTelemetrySuppressedUntil(untilMs);
	}

	void Renderer::OnDisplayChange()
	{
		VpvHostAccess::BeforeDisplayChange(*this);
		LibplaceboVideoRenderer::OnDisplayChange();
	}

	bool Renderer::ApplyApplicationState(
		const UnifiedProfileRuntime::Snapshot& snapshot,
		CString& activeState,
		bool& rendererRestartRequired,
		bool& liveResetRequired)
	{
		VpvHostAccess::BeginThreadUnattachedLock(*this);
		struct StageReset
		{
			~StageReset() noexcept { VpvHostAccess::ClearThreadStagedSettings(); }
		} stageReset;
		const bool accepted = LibplaceboVideoRenderer::ApplyApplicationState(
			snapshot, activeState, rendererRestartRequired, liveResetRequired);
		VpvHostAccess::OnApplyApplicationState(
			*this, snapshot, accepted, rendererRestartRequired, liveResetRequired);
		return accepted;
	}

	bool Renderer::GetRenderStallStatus(CString& status) const
	{
		if (!VpvHostAccess::IsRendererOriginalPathway(*this) &&
			VpvHostAccess::IsRebaseWarmupPending(*this))
		{
			status = TEXT("Preparing shaders...");
			return true;
		}
		return LibplaceboVideoRenderer::GetRenderStallStatus(status);
	}

	std::vector<CString> Renderer::ActiveShaders() const
	{
		std::vector<CString> result = LibplaceboVideoRenderer::ActiveShaders();
		VpvHostAccess::AppendActiveCustomShaders(*this, result);
		return result;
	}

	bool Renderer::GetPresentationTimingStatus(CString& status) const
	{
		if (!LibplaceboVideoRenderer::GetPresentationTimingStatus(status))
			return false;
		VpvHostAccess::AppendPresentationTimingStatus(*this, status);
		return true;
	}

	void Renderer::SetFrameQueueMaxSize(size_t size)
	{
		LibplaceboVideoRenderer::SetFrameQueueMaxSize(size);
		VpvHostAccess::OnFrameQueueMaxSizeUpdated(*this);
	}

	void Renderer::SetQueueFramePolicy(
		size_t startupPrerollFrames,
		size_t steadyReserveFrames,
		bool hasSteadyReserveFrames)
	{
		LibplaceboVideoRenderer::SetQueueFramePolicy(
			startupPrerollFrames, steadyReserveFrames, hasSteadyReserveFrames);
		VpvHostAccess::OnQueueFramePolicyUpdated(*this);
	}

	bool Renderer::GetModuleStatus(const char* module, CString& status) const
	{
		return VpvHostAccess::GetModuleStatus(*this, module, status);
	}

	bool Renderer::InvokeModuleCommand(
		const char* module, const char* command, CString& reply)
	{
		return VpvHostAccess::InvokeModuleCommand(*this, module, command, reply);
	}

	bool Renderer::GetDejudderStatus(CString& status) const
	{
		return VpvHostAccess::GetDejudderStatus(*this, status);
	}

	bool Renderer::GetSourceResolutionStatus(CString& status) const
	{
		return VpvHostAccess::GetSourceResolutionStatus(*this, status);
	}

	bool Renderer::GetFallbacksStatus(CString& status) const
	{
		return VpvHostAccess::GetFallbacksStatus(*this, status);
	}

	bool Renderer::WriteDiagnosticHistory(
		VpDiagnosticHistorySink sink, void* context, int64_t referenceQpc) const
	{
		return VpvHostAccess::WriteDiagnosticHistory(*this, sink, context, referenceQpc);
	}

	bool Renderer::GetLedDriveStatus(CString& status) const
	{
		return VpvHostAccess::GetLedDriveStatus(*this, status);
	}

	bool Renderer::SuspendLedDriveForTest(CString& reason)
	{
		return VpvHostAccess::SuspendLedDriveForTest(*this, reason);
	}

	void Renderer::ResumeLedDriveAfterTest()
	{
		VpvHostAccess::ResumeLedDriveAfterTest(*this);
	}

	bool Renderer::StopLedDriveForShutdown()
	{
		return VpvHostAccess::StopLedDriveForShutdown(*this);
	}

	bool Renderer::GetIntentStatus(IntentStatus& status) const
	{
		return VpvHostAccess::GetIntentStatus(*this, status);
	}

	bool Renderer::GetContentIntentStatus(ContentIntentStatus& status) const
	{
		return VpvHostAccess::GetContentIntentStatus(*this, status);
	}

	void Renderer::SetAmbientLux(double lux, bool valid, double nowSeconds)
	{
		VpvHostAccess::SetAmbientLux(*this, lux, valid, nowSeconds);
	}

	bool Renderer::GetCalibrationOutput(Calibration::PatternOutputInfo& info) const
	{
		return VpvHostAccess::GetCalibrationOutput(*this, info);
	}

	bool Renderer::SetCalibrationPattern(
		const Calibration::PatternRequest& request, CString& reason)
	{
		return VpvHostAccess::SetCalibrationPattern(*this, request, reason);
	}

	bool Renderer::SupportsTimedFileFrames() const
	{
		return VpvHostAccess::SupportsTimedFileFrames(*this);
	}

	void Renderer::OnTimedVideoFrame(
		VideoFrame& videoFrame, const FileFrameTiming& timing)
	{
		VpvHostAccess::OnTimedVideoFrame(*this, videoFrame, timing);
	}

	bool Renderer::WaitForFileFrameSlot(uint32_t timeoutMs)
	{
		return VpvHostAccess::WaitForFileFrameSlot(*this, timeoutMs);
	}

	void Renderer::CancelFileFrameWait()
	{
		VpvHostAccess::CancelFileFrameWait(*this);
	}

	void Renderer::SetQueueDelayBudget(int totalMs)
	{
		VpvHostAccess::SetQueueDelayBudget(*this, totalMs);
	}

	void Renderer::SetActivePictureLookaheadAutomatic(bool automatic)
	{
		VpvHostAccess::SetActivePictureLookaheadAutomatic(*this, automatic);
	}

	bool Renderer::ToggleDvCompareCapture(CString& status)
	{
		return VpvHostAccess::ToggleDvCompareCapture(*this, status);
	}

	void* Renderer::QueryExtension(const char* iid)
	{
		return (m_attached && m_abiBridge) ? m_abiBridge->Query(iid) : nullptr;
	}

	IVideoRenderer* CreateRenderer(
		IRendererCallback* callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride,
		const char* rendererConfigPath)
	{
		struct CreateSinkGuard
		{
			CreateSinkGuard()
			{
				std::lock_guard<std::mutex> lock(g_sinkMutex);
				++g_creatingRenderers;
			}
			~CreateSinkGuard() noexcept
			{
				std::lock_guard<std::mutex> lock(g_sinkMutex);
				if (g_creatingRenderers > 0)
					--g_creatingRenderers;
				ClearExternalSinkLocked();
			}
		} sinkGuard;

		try
		{
			// Owner ruling (#791): unattached direct-DLL callers (including Bill's untouched
			// integration tests) still get a renderer, strictly locked to Bill's Original
			// pathway with VP-V extensions blocked (QueryExtension returns nullptr).
			const bool attached = AttachedForCreate();
			DebugLog::Log(
				"VP build identity: module=renderer commit=%ls branch=%ls dirty=%d build=%ls vpv_commit=%s vpv_build_id=%s",
				VERSION_URL,
				VERSION_BRANCH,
				VERSION_DIRTY ? 1 : 0,
				VERSION_DESCRIBE,
				VpBuildIdentity::Commit(),
				VpBuildIdentity::Id());
			ConfigFile::SetRendererConfigurationPath(
				rendererConfigPath ? rendererConfigPath : "");
			if (!callback)
			{
				DebugLog::Log("libplacebo plugin factory failed: rejected a null renderer callback");
				return nullptr;
			}
			return new Renderer(
				*callback,
				rendererGeneration,
				videoHwnd,
				timingClock,
				useFrameQueue,
				frameQueueMaxSize,
				videoConversionOverride,
				attached);
		}
		catch (const std::exception& e)
		{
			DebugLog::Log("libplacebo plugin factory failed: %s", e.what());
		}
		catch (...)
		{
			DebugLog::Log("libplacebo plugin factory failed: unknown exception");
		}
		return nullptr;
	}
}

extern "C" __declspec(dllexport) uint64_t __cdecl
VideoProcessorLibplaceboGetPostStallTelemetrySuppressedUntilForTest(const IVideoRenderer* renderer)
{
	try
	{
		const auto* lvr = dynamic_cast<const LibplaceboVideoRenderer*>(renderer);
		return lvr ? VpvHostAccess::GetPostStallResetTelemetrySuppressedUntilForTest(*lvr) : 0ull;
	}
	catch (...)
	{
		return 0ull;
	}
}
