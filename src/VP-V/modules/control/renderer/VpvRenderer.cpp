// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include "VpvRenderer.h"

#include <AnalysisLumaSource.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <VideoProcessor-VPRenderer/version.h>
#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/abi/VpBuildIdentity.h>
#include <VP-V/core/hub/HubQuery.h>
#include <VP-V/host/VpvAnalyzeScene.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/queue_timing/CallbackGate.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <new>
#include <type_traits>

static_assert(std::is_base_of<LibplaceboVideoRenderer, Vpv::Renderer>::value,
	"Vpv::Renderer must inherit publicly from LibplaceboVideoRenderer");
static_assert(std::is_nothrow_destructible<Vpv::Renderer>::value,
	"Vpv::Renderer must not throw from its destructor");

namespace
{
	void LogIngressDrainFault(const char* op, const char* what) noexcept
	{
		static std::atomic<uint64_t> s_drainFaults(0);
		const uint64_t n = s_drainFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
		try
		{
			DebugLog::Log("Vpv::Renderer::%s IngressGate::CloseAndDrain exception (count=%llu): %s",
				op ? op : "?",
				static_cast<unsigned long long>(n),
				what ? what : "unknown");
		}
		catch (...) {}
	}
}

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
		catch (const std::exception& e)
		{
			LogIngressDrainFault("~Renderer", e.what());
		}
		catch (...)
		{
			LogIngressDrainFault("~Renderer", "unknown");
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
		VpvHostAccess::BeginThreadRuleContext(*this, videoState.p);
		struct StageReset
		{
			~StageReset() noexcept { VpvHostAccess::ClearThreadStagedSettings(); }
		} stageReset;
		if (!LibplaceboVideoRenderer::OnVideoState(videoState))
		{
			VpvHostAccess::OnStateRefused(*this, videoState.p);
			return false;
		}
		return VpvHostAccess::OnVideoStateCheckRebuild(*this);
	}

	void Renderer::OnVideoFrame(VideoFrame& videoFrame)
	{
		const Ingress::CallbackGate::Use ingressUse(VpvHostAccess::IngressGate(*this));
		if (!ingressUse)
			return;
		const VpvS3FrameGuard ingressClassifyGuard = VpvHostAccess::BeforeVideoFrame(*this, videoFrame);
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
		catch (const std::exception& e)
		{
			LogIngressDrainFault("Retire", e.what());
		}
		catch (...)
		{
			LogIngressDrainFault("Retire", "unknown");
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
		catch (const std::exception& e)
		{
			LogIngressDrainFault("FinalizeRetirementForShutdown", e.what());
		}
		catch (...)
		{
			LogIngressDrainFault("FinalizeRetirementForShutdown", "unknown");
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
		VpvHostAccess::BeginThreadRuleContext(*this, snapshot);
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

	double Renderer::ExitLatencyMs() const
	{
		double vpvMs = 0.0;
		if (m_attached && VpvHostAccess::TryGetExitLatencyMs(*this, vpvMs))
			return vpvMs;
		return LibplaceboVideoRenderer::ExitLatencyMs();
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
		IRendererCallback& callback,
		uint32_t rendererGeneration,
		HWND videoHwnd,
		ITimingClock* timingClock,
		bool useFrameQueue,
		size_t frameQueueMaxSize,
		VideoConversionOverride videoConversionOverride)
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
			// Bill's "VP build identity" line, the configuration path and the null-callback check ran
			// first in LibplaceboPluginExports.cpp (Bill's own lines); this is VP-V's own identity line.
			DebugLog::Log(
				"VP-V renderer identity: vpv_commit=%s vpv_build_id=%s",
				VpBuildIdentity::Commit(),
				VpBuildIdentity::Id());
			return new Renderer(
				callback,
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

// Test-only exports for the Bill-lines-in-place tests (1 true or non-null, 0 false or null, -1 threw).
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboTryCreateAlphaFormatterForTest(VideoFrameEncoding encoding, bool dolbyVisionTunnel)
{
	try
	{
		return VpvHostAccess::TryCreateAlphaFormatter(encoding, dolbyVisionTunnel) ? 1 : 0;
	}
	catch (...)
	{
		return -1;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboFillNativeAnalysisBytesForTest(
	const VideoState* state, size_t* nativeBytes, size_t* nativeRowBytes)
{
	try
	{
		if (!state || !nativeBytes || !nativeRowBytes)
			return -1;
		return VpvHostAccess::FillNativeAnalysisBytes(*state, *nativeBytes, *nativeRowBytes) ? 1 : 0;
	}
	catch (...)
	{
		return -1;
	}
}

namespace
{
	// A host that was never registered in VpvHostStore (the Original pathway), counting detector calls.
	struct UnregisteredSceneHost
	{
		struct CountingDetector
		{
			uint32_t* analyzeCalls = nullptr;
			uint32_t* resetCalls = nullptr;
			SceneDetectorResult Analyze(const SceneDetectorInput&)
			{
				if (analyzeCalls)
					++*analyzeCalls;
				return SceneDetectorResult{};
			}
			void Reset(uint64_t = 0)
			{
				if (resetCalls)
					++*resetCalls;
			}
		} sceneDetector;
	};

	AnalysisLumaSource MakeValidTestAnalysisSource()
	{
		// PRECISION-OK 119#1: 2x2 P010 test frame (8 bytes luma + 4 bytes interleaved UV = 12 bytes)
		static const uint8_t kBuf[12] = {};
		AnalysisLumaSource src;
		src.data = kBuf;
		src.dataBytes = sizeof(kBuf);
		src.width = 2;
		src.height = 2;
		src.rowBytes = 4;
		src.chromaRowBytes = 4;
		src.format = AnalysisLumaFormat::P010;
		return src;
	}
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboAnalyzeSceneUnregisteredHostForTest(
	void* out, size_t outSize, uint32_t* analyzeCalls, uint32_t* resetCalls)
{
	try
	{
		if (!out || outSize != sizeof(SceneDetectorResult))
			return -1;
		if (analyzeCalls)
			*analyzeCalls = 0;
		if (resetCalls)
			*resetCalls = 0;
		UnregisteredSceneHost host;
		host.sceneDetector.analyzeCalls = analyzeCalls;
		host.sceneDetector.resetCalls = resetCalls;
		SceneDetectorResult result;
		std::memcpy(&result, out, sizeof(result));
		const AnalysisLumaSource source = MakeValidTestAnalysisSource();
		const VideoState state;
		const bool vpvHandled = VpvHostAccess::AnalyzeScene(
			host, result, false, source, nullptr, 0, 0, size_t{ 0 }, uint64_t{ 0 }, int64_t{ 0 }, uint64_t{ 0 }, state, true);
		std::memcpy(out, &result, sizeof(result));
		return vpvHandled ? 1 : 0;
	}
	catch (...)
	{
		return -1;
	}
}

namespace
{
	// P6-CUTLAW: answers SceneOf(owner, seq) from a fixed table for the one registered store owner; everything else defaults.
	class FixedSceneDemand final : public Vpv::Skeleton::IExternalDemand
	{
	public:
		FixedSceneDemand(const void* owner, const Vpv::Skeleton::SceneAnswer* answers, size_t count)
			: owner_(owner), answers_(answers), count_(count)
		{
		}
		void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
			const std::vector<VpSkeleton::ProductId>&) override
		{
		}
		void ClearExternalDemand(const void*, const void*) override {}
		Vpv::Skeleton::SceneAnswer SceneOf(const void* host, uint64_t seq) const override
		{
			if (host != owner_ || seq == 0 || seq > count_)
				return Vpv::Skeleton::SceneAnswer();
			return answers_[seq - 1];
		}

	private:
		const void* owner_;
		const Vpv::Skeleton::SceneAnswer* answers_;
		size_t count_;
	};

	std::atomic<Vpv::Skeleton::IExternalDemand*>& FixedDemandSlot()
	{
		static std::atomic<Vpv::Skeleton::IExternalDemand*> slot{ nullptr };
		return slot;
	}

	void* FixedDemandQuery(const char* iid)
	{
		const bool wanted = iid != nullptr && std::strcmp(iid, Vpv::Skeleton::kExternalDemandQueryId) == 0;
		return wanted ? static_cast<void*>(FixedDemandSlot().load()) : nullptr;
	}

	// Registers the host, the store owner and the hub query for one export call; undoes all of it on scope exit.
	struct SceneTestScope
	{
		const void* host = nullptr;
		const void* owner = nullptr;
		bool hostRegistered = false;
		bool ownerRegistered = false;
		Vpv::Hub::QueryFn previousQuery = nullptr;
		bool queryInstalled = false;
		~SceneTestScope()
		{
			if (queryInstalled)
				Vpv::Hub::QuerySlot().store(previousQuery, std::memory_order_release);
			FixedDemandSlot().store(nullptr);
			if (ownerRegistered)
				VpFrameAnalysis::SourceFrameTap::SetStore(owner, nullptr);
			if (hostRegistered)
				VpvHostAccess::UnregisterSceneTestHost(host);
		}
	};
}

extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboAnalyzeSceneVpvHostForTest(
	const void* answers, size_t answerSize, size_t frames, double sourceRateHz,
	void* results, size_t resultSize, uint64_t* billSceneAnalyses, int* u7UnknownFallbackEngaged)
{
	try
	{
		if (answerSize != sizeof(Vpv::Skeleton::SceneAnswer) || resultSize != sizeof(SceneDetectorResult))
			return -1;
		if ((frames > 0 && (!answers || !results)) || !billSceneAnalyses || !u7UnknownFallbackEngaged)
			return -1;
		if (!std::isfinite(sourceRateHz) || sourceRateHz <= 0.0)
			return -1;
		struct TestHost
		{
			SceneDetector sceneDetector;
		} host;
		static char storeTag;
		SceneTestScope scope;
		scope.host = &host;
		if (!VpvHostAccess::RegisterSceneTestHost(&host, sourceRateHz))
			return -1;
		scope.hostRegistered = true;
		const void* const implKey = VpvHostAccess::PrepareSceneLiveHost(&host);
		if (!implKey)
			return -1;
		scope.owner = implKey;
		VpFrameAnalysis::SourceFrameTap::SetStore(implKey, reinterpret_cast<FrameAnalysis::Store*>(&storeTag));
		scope.ownerRegistered = true;
		if (VpFrameAnalysis::SourceFrameTap::StoreOwners().size() != 1)
			return -1;
		FixedSceneDemand demand(implKey, static_cast<const Vpv::Skeleton::SceneAnswer*>(answers), frames);
		FixedDemandSlot().store(&demand);
		scope.previousQuery = Vpv::Hub::QuerySlot().exchange(&FixedDemandQuery, std::memory_order_acq_rel);
		scope.queryInstalled = true;
		SceneDetectorResult* out = static_cast<SceneDetectorResult*>(results);
		const AnalysisLumaSource source = MakeValidTestAnalysisSource();
		const VideoState state;
		bool allTrue = true;
		for (size_t i = 0; i < frames; ++i)
		{
			const bool handled = VpvHostAccess::AnalyzeScene(host, out[i], false, source, nullptr, 0, 0, size_t{ 0 },
				uint64_t{ i + 1 }, int64_t{ 0 }, uint64_t{ 0 }, state, true);
			allTrue = allTrue && handled;
		}
		bool engaged = false;
		if (!VpvHostAccess::ReadSceneTestHost(&host, *billSceneAnalyses, engaged))
			return -1;
		*u7UnknownFallbackEngaged = engaged ? 1 : 0;
		return allTrue ? 1 : 0;
	}
	catch (...)
	{
		return -1;
	}
}

namespace
{
	struct NoopRendererStateCallback final : IRendererCallback
	{
		void OnRendererState(RendererState, uint32_t) override {}
		void OnRendererDetailString(const CString&, uint32_t) override {}
	};
}

// CORE-9 test seam. Runs the whole renderer-state lifecycle inside the DLL (the test binary cannot construct a renderer).
// All out-params are 0/1 flags (1 = a VP-V RendererState exists for that renderer address, VpvHostAccess::HasRendererStateForTest):
//   plainAfterHooks      a plain LibplaceboVideoRenderer (not a Vpv::Renderer) after OnQueueFlush, OnStateAccepted, BeforeReset
//                        and BeforeResetLiveQueue were driven on it (expected 0)
//   plainAfterTeardown   the same address after the renderer was destroyed (expected 0)
//   plainSecondFresh     a second plain renderer constructed at the SAME address, after the same hooks (expected 0)
//   vpvAfterCtor         a Vpv::Renderer (unattached) after construction (expected 1: the negative control)
//   vpvAfterDestroy      the same address after the Vpv::Renderer was destroyed (expected 0)
//   plainOriginalOverVpvImpl  a plain renderer's pathway predicate (IsRendererOriginalPathway's logic) while a registered VP-V
//                        ImplState (a scene test host, not Original) stands in for its Impl: 1 = Original (expected 1; this is
//                        the `!rs` line: without it the VP-V Impl would make the plain renderer non-Original and create state)
//   vpvOriginalOverVpvImpl    the same predicate for a Vpv::Renderer whose unattached lock was cleared, over the same Impl
//                        (expected 0: the negative control, a renderer WITH state follows its Impl)
// Returns 1 when the cycle ran, -1 on a null out-param or an exception.
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboRendererStateCycleForTest(
	int32_t* plainAfterHooks, int32_t* plainAfterTeardown, int32_t* plainSecondFresh,
	int32_t* vpvAfterCtor, int32_t* vpvAfterDestroy, int32_t* plainOriginalOverVpvImpl, int32_t* vpvOriginalOverVpvImpl)
{
	try
	{
		if (!plainAfterHooks || !plainAfterTeardown || !plainSecondFresh || !vpvAfterCtor || !vpvAfterDestroy ||
			!plainOriginalOverVpvImpl || !vpvOriginalOverVpvImpl)
			return -1;
		NoopRendererStateCallback callback;
		struct ImplHost
		{
			int tag = 0;
		} implHost;
		alignas(LibplaceboVideoRenderer) static unsigned char storage[sizeof(LibplaceboVideoRenderer)];
		LibplaceboVideoRenderer* plain = reinterpret_cast<LibplaceboVideoRenderer*>(storage);
		auto driveHooks = [](LibplaceboVideoRenderer& r) {
			VpvHostAccess::OnQueueFlush(r, 1, "state cycle test");
			VpvHostAccess::OnStateAccepted(r, true);
			VpvHostAccess::BeforeReset(r);
			VpvHostAccess::BeforeResetLiveQueue(r);
		};
		new (storage) LibplaceboVideoRenderer(callback, 1, nullptr, nullptr, false, 0, VideoConversionOverride());
		driveHooks(*plain);
		*plainAfterHooks = VpvHostAccess::HasRendererStateForTest(*plain) ? 1 : 0;
		plain->~LibplaceboVideoRenderer();
		*plainAfterTeardown = VpvHostAccess::HasRendererStateForTest(*plain) ? 1 : 0;
		new (storage) LibplaceboVideoRenderer(callback, 2, nullptr, nullptr, false, 0, VideoConversionOverride());
		driveHooks(*plain);
		*plainSecondFresh = VpvHostAccess::HasRendererStateForTest(*plain) ? 1 : 0;
		plain->~LibplaceboVideoRenderer();

		Vpv::Renderer* vpv = new Vpv::Renderer(callback, 3, nullptr, nullptr, false, 0, VideoConversionOverride(), false);
		const LibplaceboVideoRenderer* key = vpv;
		*vpvAfterCtor = VpvHostAccess::HasRendererStateForTest(*vpv) ? 1 : 0;
		struct ScopedSceneHost
		{
			const void* h;
			~ScopedSceneHost() { VpvHostAccess::UnregisterSceneTestHost(h); }
		};
		if (!VpvHostAccess::RegisterSceneTestHost(&implHost, 24.0))
		{
			delete vpv;
			return -1;
		}
		ScopedSceneHost sceneHost{ &implHost };
		plain = new (storage) LibplaceboVideoRenderer(callback, 4, nullptr, nullptr, false, 0, VideoConversionOverride());
		*plainOriginalOverVpvImpl = VpvHostAccess::IsRendererOriginalPathwayForTest(*plain, &implHost) ? 1 : 0;
		plain->~LibplaceboVideoRenderer();
		VpvHostAccess::SetUnattachedOriginalLock(*vpv, false);
		*vpvOriginalOverVpvImpl = VpvHostAccess::IsRendererOriginalPathwayForTest(*vpv, &implHost) ? 1 : 0;
		delete vpv;
		*vpvAfterDestroy = VpvHostAccess::HasRendererStateForTest(*const_cast<LibplaceboVideoRenderer*>(key)) ? 1 : 0;
		return 1;
	}
	catch (...)
	{
		return -1;
	}
}

namespace
{
	// P6-CUTLAW (live rig): hub query that forwards to one real SkeletonModule (the SigmaDeltaHookTests pattern).
	struct LiveHubScope
	{
		static Vpv::Skeleton::SkeletonModule*& Target()
		{
			static Vpv::Skeleton::SkeletonModule* module = nullptr;
			return module;
		}
		static void* Dispatch(const char* iid) { return Target() ? Target()->Query(iid) : nullptr; }
		Vpv::Hub::QueryFn previous = nullptr;
		explicit LiveHubScope(Vpv::Skeleton::SkeletonModule* module)
		{
			Target() = module;
			previous = Vpv::Hub::QuerySlot().exchange(&Dispatch, std::memory_order_acq_rel);
		}
		~LiveHubScope()
		{
			Vpv::Hub::QuerySlot().store(previous, std::memory_order_release);
			Target() = nullptr;
		}
	};
}

// A real SkeletonModule from the default (empty) configuration, lane workers off, as the hub's demand; drives the VP-V or Original
// host the way the renderer does, frame by frame. Contract: tests/BillSceneU7HostTests.cpp (ADDENDUM 2).
// Appended trailing parameters (after u7UnknownFallbackEngaged): `void* keys, size_t keysSize` (keysSize == sizeof(LiveHostKeys), else -1;
// a null `keys` is accepted and skips the report). Layout, 8-byte aligned, 288 bytes:
//   struct LiveHostKeys {
//       uint64_t rendererKey;                       // the Bill-side host address (the TestHost); Original: the same object as implKey
//       uint64_t implKey;                           // the ImplState (the extension host key); Original: == rendererKey
//       uint64_t skeletonHostKey;                   // the key the module holds host state for (OverloadStateOf != null), 0 = none
//       char     raiseReasonOnRendererKey[256];     // module.RaiseReasonOf(rendererKey), NUL-terminated
//       uint32_t externalEntriesOnRendererKey;      // module.ExternalEntriesOf(rendererKey)
//       uint32_t reserved;                          // 0
//   };
extern "C" __declspec(dllexport) int __cdecl
VideoProcessorLibplaceboAnalyzeSceneLiveHostForTest(
	const uint16_t* luma, uint32_t width, uint32_t height, size_t frames, double sourceRateHz, int vpvPathway,
	void* results, size_t resultSize, void* answers, size_t answerSize, char* raiseReason, size_t raiseReasonSize,
	size_t* externalEntries, uint64_t* billSceneAnalyses, int* u7UnknownFallbackEngaged, void* keys, size_t keysSize)
{
	namespace RE = RendererExtension;
	struct LiveHostKeys
	{
		uint64_t rendererKey;
		uint64_t implKey;
		uint64_t skeletonHostKey;
		char raiseReasonOnRendererKey[256];
		uint32_t externalEntriesOnRendererKey;
		uint32_t reserved;
	};
	try
	{
		if (keys && keysSize != sizeof(LiveHostKeys))
			return -1;
		const bool vpv = vpvPathway != 0;
		if (resultSize != sizeof(SceneDetectorResult) || (vpv && answerSize != sizeof(Vpv::Skeleton::SceneAnswer)))
			return -1;
		if (!luma || width == 0 || height == 0 || frames == 0 || !results || !raiseReason || raiseReasonSize == 0 || !externalEntries)
			return -1;
		if (vpv && (!answers || !billSceneAnalyses || !u7UnknownFallbackEngaged))
			return -1;
		if (!std::isfinite(sourceRateHz) || sourceRateHz <= 0.0)
			return -1;
		struct TestHost
		{
			SceneDetector sceneDetector;
		} host;
		SceneTestScope scope;   // declared first: destroyed last, after the module and the hub query
		const void* key = &host;
		if (vpv)
		{
			scope.host = &host;
			if (!VpvHostAccess::RegisterSceneTestHost(&host, sourceRateHz))
				return -1;
			scope.hostRegistered = true;
			key = VpvHostAccess::PrepareSceneLiveHost(&host);
			if (!key)
				return -1;
		}
		std::atomic<uint64_t> clockUs{ 1000 };
		Vpv::Skeleton::SkeletonModule module([](ConfigFile&) { return false; }, [&clockUs]() { return clockUs.fetch_add(1); });
		module.SetWorkerThreadsForTesting(false);
		Vpv::Resync::ResyncExtension resync;
		LiveHubScope hub(&module);
		const auto life = [&](RE::Lifecycle kind)
		{
			RE::LifecycleFacts f;
			f.host = key;
			f.kind = kind;
			module.OnLifecycle(f);
		};
		if (vpv)
		{
			RE::LifecycleFacts rf;
			rf.host = key;
			rf.kind = RE::Lifecycle::SettingsApplied;
			rf.subject = "on";
			resync.OnLifecycle(rf);
		}
		life(RE::Lifecycle::GpuCreated);
		life(RE::Lifecycle::SettingsApplied);
		const size_t pixels = static_cast<size_t>(width) * height;
		const auto deliver = [&](size_t frameIndex)
		{
			VpSkeleton::SourceFrameView v;
			v.seq = frameIndex + 1;
			v.luma = luma + frameIndex * pixels;
			v.width = width;
			v.height = height;
			v.strideSamples = width;
			v.msbShift = 6;
			VpFrameAnalysis::SourceFrameTap::Deliver(key, v);
		};
		SceneDetectorResult* out = static_cast<SceneDetectorResult*>(results);
		Vpv::Skeleton::SceneAnswer* answerOut = static_cast<Vpv::Skeleton::SceneAnswer*>(answers);
		const AnalysisLumaSource source = MakeValidTestAnalysisSource();
		const VideoState state;
		bool allTrue = true;
		deliver(0);
		for (size_t i = 0; i < frames; ++i)
		{
			const int64_t seq = static_cast<int64_t>(i + 1);
			if (i + 1 < frames)
				deliver(i + 1);   // the frame ahead arrives at ingest, before this frame renders
			if (vpv)
			{
				RE::IngressContext c;
				c.host = key;
				c.seq = seq;
				c.queueGeneration = 1;
				c.stateKey = 0x1000;
				c.formatKey = 7;
				c.frameCounter = seq;
				c.timestamp = seq * 1000;
				c.ticksPerSecond = 24000;
				c.measuredRateHz = sourceRateHz;
				resync.OnIngress(c);
			}
			clockUs.fetch_add(40000);
			RE::FrameContext begin;
			begin.host = key;
			begin.phase = RE::FramePhase::Begin;
			begin.seq = seq;
			if (vpv)
				resync.OnFrame(begin);
			module.OnFrame(begin);
			if (VpSkeleton::AnalysisLane* lane = module.LaneOf(key))
			{
				int steps = 0;
				while (lane->StepWorker(VpSkeleton::Backend::Cpu, 0) && ++steps < 10000) {}
			}
			const bool handled = VpvHostAccess::AnalyzeScene(host, out[i], false, source, nullptr, 0, 0, size_t{ 0 },
				uint64_t{ i + 1 }, int64_t{ 0 }, uint64_t{ 0 }, state, true);
			allTrue = allTrue && handled;
			if (vpv)
			{
				Vpv::Skeleton::IExternalDemand* demand = Vpv::Skeleton::Demand();
				answerOut[i] = demand ? demand->SceneOf(key, i + 1) : Vpv::Skeleton::SceneAnswer();
			}
			RE::FrameContext after;
			after.host = key;
			after.phase = RE::FramePhase::AfterRender;
			after.seq = seq;
			module.OnFrame(after);
		}
		const std::string reason = module.RaiseReasonOf(key);
		const size_t n = (std::min)(reason.size(), raiseReasonSize - 1);
		std::memcpy(raiseReason, reason.data(), n);
		raiseReason[n] = '\0';
		*externalEntries = module.ExternalEntriesOf(key);
		if (keys)
		{
			LiveHostKeys report = {};
			const void* rendererKey = &host;
			report.rendererKey = reinterpret_cast<uint64_t>(rendererKey);
			report.implKey = reinterpret_cast<uint64_t>(key);
			// The host the module itself holds state for (it creates it from the lifecycle events it was sent), not copied from implKey.
			const void* seen[] = { key, rendererKey };
			for (const void* candidate : seen)
				if (module.OverloadStateOf(candidate) != nullptr)
				{
					report.skeletonHostKey = reinterpret_cast<uint64_t>(candidate);
					break;
				}
			const std::string rendererReason = module.RaiseReasonOf(rendererKey);
			const size_t m = (std::min)(rendererReason.size(), sizeof(report.raiseReasonOnRendererKey) - 1);
			std::memcpy(report.raiseReasonOnRendererKey, rendererReason.data(), m);
			report.externalEntriesOnRendererKey = static_cast<uint32_t>(module.ExternalEntriesOf(rendererKey));
			std::memcpy(keys, &report, sizeof(report));
		}
		if (vpv)
		{
			bool engaged = false;
			if (!VpvHostAccess::ReadSceneTestHost(&host, *billSceneAnalyses, engaged))
				return -1;
			*u7UnknownFallbackEngaged = engaged ? 1 : 0;
		}
		life(RE::Lifecycle::GpuReleased);
		return allTrue ? 1 : 0;
	}
	catch (...)
	{
		return -1;
	}
}
