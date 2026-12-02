// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Stage B1/B2 (refs/112 P2): single friend struct granting VP-V host adapters read/write
// access to LibplaceboVideoRenderer and its Impl without adding per-feature declarations or
// virtuals to Bill's header. Shared VP-V header (compiled by VpvRenderer.cpp -> 0 TU).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <dxgi.h>
#include <vprenderer/RendererExtension.h>
#include <VP-V/modules/colour/display_mapping/DvSceneMinPolicy.h>

namespace VpvActivityToast { struct LiveActivitySnapshot; }

class LibplaceboVideoRenderer;
class VideoFrame;
class VideoState;
struct SceneDetectorResult;
struct pl_frame;
struct pl_hook;
struct pl_render_params;

namespace Vpv
{
	namespace Ingress
	{
		class CallbackGate;
	}

	namespace Dejudder
	{
		struct ExtrasFrame;
	}

	// Stage B Y#4 (P-05): RAII scope guard releasing Impl-owned nextVectorGuard and OutputFinish
	// draw callback on early exit / throw or explicit Release() before PresentDejudderExtras.
	template<class HostImpl>
	struct S3FrameGuard
	{
		HostImpl* host = nullptr;
		explicit S3FrameGuard(HostImpl* h = nullptr) noexcept : host(h) {}
		~S3FrameGuard() noexcept { Release(); }
		S3FrameGuard(const S3FrameGuard&) = delete;
		S3FrameGuard& operator=(const S3FrameGuard&) = delete;
		S3FrameGuard(S3FrameGuard&& o) noexcept : host(o.host) { o.host = nullptr; }
		S3FrameGuard& operator=(S3FrameGuard&&) = delete;
		void Release() noexcept
		{
			if (!host)
				return;
			HostImpl* h = host;
			host = nullptr;
			h->s3Frame.nextVectorGuard.Release();
			h->outputFinish.EndFrameDraws();
		}
	};

	struct HostAccess
	{
		struct ImplFn;
		// Defined in VpvRenderer.cpp (uses LibplaceboVideoRenderer's private IngressState base).
		static Ingress::CallbackGate& IngressGate(LibplaceboVideoRenderer& r);

		// Defined in src/VP-V/host/LvrHostAccess.inl (needs complete LibplaceboVideoRenderer::Impl).
		static void BeforeReset(LibplaceboVideoRenderer& r);
		static void BeforeResetLiveQueue(LibplaceboVideoRenderer& r);
		static void BeforeDisplayChange(LibplaceboVideoRenderer& r);
		static bool IsRebaseWarmupPending(const LibplaceboVideoRenderer& r);
		static bool SetActivityToastOverlay(LibplaceboVideoRenderer& r, const uint32_t* bgraPixels,
			int width, int height, int strideBytes, int corner);
		static bool GetActivityToastSnapshot(const LibplaceboVideoRenderer& r,
			VpvActivityToast::LiveActivitySnapshot& snapshot);

		template<class HostImpl>
		static bool PresentDejudderExtras(HostImpl& i, const Dejudder::ExtrasFrame& f);

		template<class HostImpl>
		static void PlanMotionProducer(HostImpl& i);

		template<class HostImpl>
		static double AfterPresentFor(HostImpl& i, uint64_t sourceSequence, uint64_t frameGeneration,
			bool rendered, bool submitted, bool cadenceRepeat, bool extrasSpentTime, int64_t swapEndQpc,
			bool targetTimingKnown, double hostTargetLeadMs, double renderMs, double captureRateHz);

		template<class HostImpl, class ConvertedPayloadPtr, class TrustedPicture, class RelocatedSub, class SubPadding, class HookTemplates>
		static S3FrameGuard<HostImpl> CollectFrameHooks(HostImpl& h,
			struct pl_frame& baseTarget, struct pl_frame& renderImage, struct pl_frame& target,
			int width, int height, bool cadenceRepeat, uint64_t frameGeneration, uint64_t sourceSequence,
			double captureRateHz, double nominalSourceRateHz, const VideoState& state, const VideoFrame& videoFrame,
			const ConvertedPayloadPtr& convertedPayload, TrustedPicture& hdrTrustedPicture,
			RelocatedSub& relocatedSubtitle, SubPadding& safeSubtitlePadding, bool subtitleCompositionSucceeded,
			const struct pl_hook* submittedNls, bool lowLatencyQueue, HookTemplates& hookTemplates,
			struct pl_render_params& frameParams);

		template<class HostImpl>
		static bool DrawFrame(HostImpl& h, const struct pl_frame& source, const struct pl_frame& destination,
			struct pl_render_params& parameters, const struct pl_frame& image, uint64_t sourceSequence,
			uint64_t nextSourceSequence, bool cadenceRepeat);

		// Stage B S1/S2 lock-safe dispatch consolidations (strictly P-01).
		static void NotifyBacklogDrop(LibplaceboVideoRenderer& r, uint64_t nextSeq, size_t droppedFrames, bool restartsTiming);

		template<class QueuedFrameT, class ExternalTimingT>
		static void OnFrameEnqueued(LibplaceboVideoRenderer& r, QueuedFrameT& queued,
			const ExternalTimingT* file, uint64_t resyncOverflowSeq);

		template<class VideoStatePtrT, class SharedVoidPtrT, class QueuedFrameT>
		static void OnConvertedPublished(LibplaceboVideoRenderer& r, bool ok, const VideoFrame& frame,
			const VideoStatePtrT& state, SharedVoidPtrT& publishedExtension,
			bool analyse, QueuedFrameT& analysed, uint64_t sequence);

		template<class QueuedFrameT, class VideoStatePtrT>
		static void OnFrameDequeued(LibplaceboVideoRenderer& r, const QueuedFrameT& dequeued,
			const VideoStatePtrT& state, uint64_t sourceSequence, VideoStatePtrT& motionLastState);

		template<class FrameVecT>
		static void CollectPreviewAhead(LibplaceboVideoRenderer& r, FrameVecT& motionAheadFrames, FrameVecT& sourceAheadFrames);

		template<class FrameVecT>
		static void RunPreviewAheadWalks(LibplaceboVideoRenderer& r, FrameVecT& motionAheadFrames, FrameVecT& sourceAheadFrames);

		// Stage B Y#2: env-gated test adapter / D3D11 debug guard (0 TU — compiled by VpvRenderer.cpp).
		struct DeviceParamsAdapterGuard
		{
			IDXGIAdapter1* adapter = nullptr;
			DeviceParamsAdapterGuard() = default;
			~DeviceParamsAdapterGuard() { if (adapter) adapter->Release(); }
			DeviceParamsAdapterGuard(const DeviceParamsAdapterGuard&) = delete;
			DeviceParamsAdapterGuard& operator=(const DeviceParamsAdapterGuard&) = delete;
			DeviceParamsAdapterGuard(DeviceParamsAdapterGuard&& o) noexcept : adapter(o.adapter) { o.adapter = nullptr; }
		};

		template<class DeviceParams>
		static DeviceParamsAdapterGuard ApplyDeviceParamsFromEnvironment(DeviceParams& deviceParams);

		// Stage B Y#2: one-line RendererExtension context-fill helpers (0 TU — shared VP-V header).
		static RendererExtension::PresentPlan PlanPresentFor(const void* host, bool originalPathway, RenderAhead::Presenter& presenter) noexcept
		{
			RendererExtension::PresentPlan plan;
			plan.presenter = &presenter;
			if (!originalPathway)
				RendererExtension::PlanPresent(host, plan);
			return plan;
		}

		static double DispatchAfterPresent(const void* host, bool originalPathway, uint64_t sourceSequence, uint64_t frameGeneration,
			RendererExtension::AfterPresentKind kind, RenderAhead::Presenter& presenter, bool rendered, bool submitted, bool cadenceRepeat,
			bool extrasSpentTime, int64_t swapEndQpc, bool targetTimingKnown, double hostTargetLeadMs, bool openLoop,
			double now, double renderMs, double captureRateHz, pl_swapchain swapchain = nullptr, IDXGISwapChain* native = nullptr) noexcept
		{
			if (originalPathway) return hostTargetLeadMs;
			RendererExtension::PresentContext pc;
			pc.kind = kind; pc.cadenceRepeat = cadenceRepeat; pc.presenter = &presenter;
			pc.swapchain = swapchain; pc.native = native;
			pc.rendered = rendered; pc.submitted = submitted; pc.extrasSpentTime = extrasSpentTime;
			pc.swapEndQpc = swapEndQpc; pc.targetTimingKnown = targetTimingKnown; pc.hostTargetLeadMs = hostTargetLeadMs;
			pc.openLoop = openLoop; pc.now = now; pc.renderMs = renderMs;
			const RendererExtension::PresentOutcome outcome = RendererExtension::AfterPresent(host, static_cast<int64_t>(sourceSequence),
				static_cast<int64_t>(frameGeneration), pc, captureRateHz);
			return outcome.raiseTargetLead ? outcome.targetLeadMs : hostTargetLeadMs;
		}

		static bool PlanOutputsFor(const void* host, uint64_t seq, uint64_t nextSeq, uint64_t generation,
			double ptsA, double ptsB, double filmHz, double captureHz, int64_t arrivalQpc,
			bool discontinuity, bool fileFrame, size_t queueDepthAfterDequeue, size_t desiredDepth,
			double holdFraction, bool queueTimingFixes, std::vector<double>& outputs, std::vector<double>& phases) noexcept
		{
			RendererExtension::OutputPlan plan;
			plan.seq = static_cast<int64_t>(seq); plan.nextSeq = static_cast<int64_t>(nextSeq);
			plan.generation = static_cast<int64_t>(generation);
			plan.ptsA = ptsA; plan.ptsB = ptsB; plan.filmHz = filmHz; plan.captureHz = captureHz;
			plan.arrivalQpc = arrivalQpc; plan.discontinuity = discontinuity; plan.fileFrame = fileFrame;
			plan.queueDepthAfterDequeue = queueDepthAfterDequeue; plan.desiredDepth = desiredDepth;
			plan.holdFraction = holdFraction; plan.queueTimingFixes = queueTimingFixes;
			plan.outputs = &outputs; plan.phases = &phases;
			return RendererExtension::PlanOutputs(host, plan);
		}

		static bool DecideIngressFor(const void* host, const void* frame, const void* state,
			bool gapBefore, const char* gapCause, uint32_t gapFrames, int64_t arrivalQpc, RendererExtension::IngressContext& out) noexcept
		{
			out.host = host; out.frame = frame; out.state = state;
			out.gapBefore = gapBefore; out.gapCause = gapCause; out.gapFrames = gapFrames; out.arrivalQpc = arrivalQpc;
			return RendererExtension::DecideIngress(out) && out.drop;
		}

		static void IngressFor(const void* host, uint64_t seq, uint64_t queueGeneration,
			uint64_t stateKey, uint64_t formatKey, uint64_t frameCounter, int64_t timestamp, int64_t ticksPerSecond,
			bool gapBefore, uint32_t gapFrames, const char* gapCause, bool discontinuity, bool fromFile,
			double measuredRateHz, uint64_t overflowSuccessor) noexcept
		{
			RendererExtension::IngressContext ic;
			ic.host = host; ic.seq = static_cast<int64_t>(seq); ic.queueGeneration = static_cast<int64_t>(queueGeneration);
			ic.stateKey = stateKey; ic.formatKey = formatKey; ic.frameCounter = static_cast<int64_t>(frameCounter);
			ic.timestamp = timestamp; ic.ticksPerSecond = ticksPerSecond;
			ic.gapBefore = gapBefore; ic.gapFrames = gapFrames; ic.gapCause = gapCause;
			ic.discontinuity = discontinuity; ic.fromFile = fromFile;
			ic.measuredRateHz = measuredRateHz; ic.overflowSuccessor = static_cast<int64_t>(overflowSuccessor);
			RendererExtension::Ingress(ic);
		}

		static bool OnConvertedFrameFor(const void* host, const VideoFrame* frame, const void* state,
			void* payload, void* hostObject, std::string* error)
		{
			RendererExtension::ConvertContext cc;
			cc.frame = frame; cc.state = state; cc.payload = payload; cc.hostObject = hostObject; cc.error = error;
			const bool handled = RendererExtension::OnConvertedFrame(host, cc);
			if (handled && error && !error->empty())
				throw std::runtime_error(*error);
			return handled;
		}

		static void AfterPublishFor(const void* host, bool ok, const VideoFrame* frame, const void* state,
			std::shared_ptr<void>& extension) noexcept
		{
			if (ok && extension)
			{
				RendererExtension::PublishView pv; pv.frame = frame; pv.state = state; pv.extension = std::move(extension);
				RendererExtension::AfterPublish(host, pv);
			}
			extension.reset();
		}

		// W5-2 (P-06): 1-line scene analysis seam (Original -> Bill's SceneDetector; VP-V -> SceneDetector12 hook).
		template<class HostImpl, class AnalysisSourceT>
		static SceneDetectorResult AnalyzeScene(HostImpl& i, bool cadenceRepeat, const AnalysisSourceT& analysisSource,
			const uint16_t* yPixels, size_t width, size_t height, size_t p010RowBytes,
			uint64_t sourceSequence, int64_t timingTimestamp, uint64_t sceneDetectorGeneration, const VideoState& state, bool enabled);
	};
}
