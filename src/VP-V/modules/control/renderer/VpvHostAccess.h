// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Stage B1/B2 (refs/112 P2): single friend struct granting VP-V host adapters read/write
// access to LibplaceboVideoRenderer and its Impl without adding per-feature declarations or
// virtuals to Bill's header. Shared VP-V header (compiled by VpvRenderer.cpp -> 0 TU).

#include <cstddef>
#include <cstdint>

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
		// Defined in VpvRenderer.cpp (uses LibplaceboVideoRenderer's private IngressState base).
		static Ingress::CallbackGate& IngressGate(LibplaceboVideoRenderer& r);

		// Defined in src/VP-V/host/LvrHostAccess.inl (needs complete LibplaceboVideoRenderer::Impl).
		static void BeforeReset(LibplaceboVideoRenderer& r);
		static void BeforeResetLiveQueue(LibplaceboVideoRenderer& r);
		static void BeforeDisplayChange(LibplaceboVideoRenderer& r);
		static bool IsRebaseWarmupPending(const LibplaceboVideoRenderer& r);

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

		// W5-2 (P-06): 1-line scene analysis seam (Original -> Bill's SceneDetector; VP-V -> SceneDetector12 hook).
		template<class HostImpl, class AnalysisSourceT>
		static SceneDetectorResult AnalyzeScene(HostImpl& i, bool cadenceRepeat, const AnalysisSourceT& analysisSource,
			const uint16_t* yPixels, size_t width, size_t height, size_t p010RowBytes,
			uint64_t sourceSequence, int64_t timingTimestamp, const VideoState& state, bool enabled);
	};
}
