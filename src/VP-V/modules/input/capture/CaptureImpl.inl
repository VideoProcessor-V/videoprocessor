// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10 (doc 59 section 5.1): the capture code of the renderer, defined on
// VpvHostAccess::ImplState and VpvHostAccess::ImplFn (included once by LvrHostAccess.inl).
// The hub module (CaptureExtension) reaches these members through CaptureHost.h, registered
// by ImplState's captureBinding.
#pragma once

#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/capture/CaptureRouteFacts.h>
#include <VP-V/modules/input/capture/CaptureRoutes.h>

void VpvDrainEarlyUploadWorker(const VpvHostAccess::ImplState* target) noexcept;
bool VpvEnqueueEarlyUploadOpen(
	VpvHostAccess::ImplState& self,
	ID3D11Device* device,
	pl_gpu gpu,
	int slots) noexcept;

// Item f (P10-2): the live capture switches, from the applied VP-V settings.
// Settings thread (Initialize / live apply); release stores read by conversion & render threads.
void VpvHostAccess::ImplState::CaptureApplySettings()
{
	const bool original =
		pipelineSlots.OriginalPathway() || vpvSettings.pipelineOriginalPathway;
	const bool captureGpu = !original && vpvSettings.capturePath == "gpu";
	const bool rgbGpu = !original && vpvSettings.nativeRgbIngest;
	const bool dvGpu = !original && vpvSettings.dvTunnelGpuUnpack;
	const bool early = !original && vpvSettings.captureUpload == "early";
	const bool earlyAutoMode = !original && vpvSettings.captureUpload == "auto";
	const bool efficiency = !original && vpvSettings.efficiencyFixes;

	captureGpuWanted.store(captureGpu, std::memory_order_release);
	rgbGpuWanted.store(rgbGpu, std::memory_order_release);
	dvGpuWanted.store(dvGpu, std::memory_order_release);
	earlyWanted.store(early, std::memory_order_release);
	earlyAuto.store(earlyAutoMode, std::memory_order_release);
	earlyEfficiency.store(efficiency, std::memory_order_release);
	vpv.capture.sourceRangeOverride.store(
		original ? 0 : Vpv::Capture::EncodeSourceRangeOverride(vpvSettings.sourceRange),
		std::memory_order_release);

	if (!original)
	{
		rebaseWarmup.Resume();
		motionWarmup.Resume();
		contrastRecoveryWarmup.Resume();
	}
	if (!captureGpu)
	{
		captureGpuFailed.store(false, std::memory_order_release);
		captureGpuLogged = false;
		ReleaseFallback("capture GPU unpack");
	}
	if (!rgbGpu)
	{
		rgbGpuFailed.store(false, std::memory_order_release);
		rgbGpuLogged = false;
		ReleaseFallback("native RGB GPU unpack");
		ReleaseRgbCpuConversionRow();
	}
	if (!dvGpu)
	{
		dvGpuFailed.store(false, std::memory_order_release);
		ReleaseFallback("Dolby Vision GPU unpack");
	}

	// The source range row follows the frames (FinishUploadedImageRepr); the Original pathway and auto never carry it.
	if (original || vpvSettings.sourceRange == "auto")
		ReleaseFallback("source range override");

	dvUnpack.Tunnel().ApplySettings(!original && vpvSettings.dvTunnelFixes, formatterMutex);
	const bool dvFidelityScope = !original && vpvSettings.dvDisplayMapping != "original";
	dvUnpack.Tunnel().ApplyFidelity(dvFidelityScope && vpvSettings.dvFidelity.Any());
	const bool resyncOn =
		VpResync::ModeFromSetting(vpvSettings.resyncEvent, original) ==
		VpResync::Shadow::Mode::On;
	dvUnpack.Tunnel().ApplyResyncRelatch(
		dvFidelityScope && vpvSettings.dvFidelity.resyncRelatch && resyncOn);
}

// Item d (P10-2): the capture unpackers, the RGB luma and the early-upload pool at the
// renderer's GPU release. Runs in both pathways (a VP-V -> Original switch can leave GPU state).
// Render thread (renderMutex on the Retire path).
void VpvHostAccess::ImplState::CaptureReleaseGpu()
{
	// FX-RB: stop warm-up worker before SaveShaderCache / pl_d3d11_destroy / pl_cache_destroy.
	rebaseWarmup.Stop();
	motionWarmup.Stop();   // fix soak-shader: cancel + non-blocking retire to bounded reaper (job uses private device + private cache)
	contrastRecoveryWarmup.Stop();   // L2 Stage B: cancel + non-blocking retire to bounded reaper
	// Drain any in-flight async EarlyUpload::Open / Upload jobs BEFORE closing earlyUpload
	// or destroying d3d11 so the worker never touches a released device or re-opens after Close.
	earlyOpenAllowed.store(false, std::memory_order_release);
	VpvDrainEarlyUploadWorker(this);
	earlyOpenPending.store(false, std::memory_order_release);
	earlyOpenFailedAsync.store(false, std::memory_order_release);
	earlyOpenSyncFallbackNeeded.store(false, std::memory_order_release);
	if (!d3d11)
	{
		if (earlyUpload)
			earlyUpload->Close();
		VpvCloseEarlyUploadVram(*this);
		return;
	}
	captureUnpack.reset();
	rgbUnpack.reset();
	dvUnpack.Reset();
	dvUnpack.Tunnel().Reset(formatterMutex);
	captureGpuFailed.store(false, std::memory_order_release);
	nativePlanarEarlyUnpackDisabled.store(false, std::memory_order_release);
	captureGpuLogged = false;
	ReleaseFallback("capture GPU unpack");
	rgbGpuFailed.store(false, std::memory_order_release);
	rgbGpuLogged = false;
	ReleaseFallback("native RGB GPU unpack");
	ReleaseRgbCpuConversionRow();
	dvGpuFailed.store(false, std::memory_order_release);
	ReleaseFallback("Dolby Vision GPU unpack");
	pl_tex_destroy(d3d11->gpu, &rgbIngestLuma);
	earlyUpload->LogClosedAndClose(earlyUsed, earlyFallback, earlyLate, earlyWaited);
	VpvCloseEarlyUploadVram(*this);
	earlyUpload->ResetEmergencyLatch();
	earlyOpenFailed = false;
	earlyGuardChecked = false;
	earlyGuardBlocked.store(false, std::memory_order_release);
}

// Item h (P10-3): the conversion thread's capture routes.
// Returns false for Original pathway or the host formatter's route so Bill's ConversionLoop
// runs unchanged. Throws inside a route are caught here and handed back through *cc.error.
// Conversion thread, no queue lock (formatterMutex inside Dolby Vision analyse/format).
bool VpvHostAccess::ImplState::CaptureConvert(RendererExtension::ConvertContext& cc)
{
	if (pipelineSlots.OriginalPathway())
		return false;
	if (!cc.frame || !cc.state || !cc.payload || !cc.hostObject || !cc.error)
		return false;
	LibplaceboVideoRenderer* const host = static_cast<LibplaceboVideoRenderer*>(cc.hostObject);
	VideoFrame& frame = *const_cast<VideoFrame*>(cc.frame);
	VideoStateComPtr& state = *static_cast<VideoStateComPtr*>(const_cast<void*>(cc.state));
	std::shared_ptr<ConvertedPayload>& converted =
		*static_cast<std::shared_ptr<ConvertedPayload>*>(cc.payload);
	const VideoConversionOverride conversionOverride = host->m_videoConversionOverride;

	// capture_path: gpu (owner 2026-10-13): V210 / UYVY / HDYC go on raw (GPU unpack);
	// native_rgb_ingest: R12B / R12L / r210 go on raw (native RGB in render; never DV tunnel);
	// dv_tunnel_gpu_unpack: DV formatter checks DM packet only, picture unpacked on GPU;
	// libplacebo native upload (ARGB / BGRA with native_rgb_ingest off): empty payload marker.
	Vpv::Capture::RouteFlags flags;
	flags.rgbWanted = rgbGpuWanted.load(std::memory_order_acquire);
	flags.rgbFailed = rgbGpuFailed.load(std::memory_order_acquire);
	flags.captureWanted = captureGpuWanted.load(std::memory_order_acquire);
	flags.captureFailed = captureGpuFailed.load(std::memory_order_acquire);
	flags.dvWanted = dvGpuWanted.load(std::memory_order_acquire);
	flags.dvFailed = dvGpuFailed.load(std::memory_order_acquire);
	flags.dvFixesEnabled = dvUnpack.Tunnel().FixesWanted();
	const bool nativeRgb = IsNativeRgbUpload(
		state->videoFrameEncoding, conversionOverride, state->dolbyVisionTunnel);
	const Vpv::Capture::ConvertRoute route = Vpv::Capture::ChooseRoute(
		Vpv::Capture::FactsOf(*state, conversionOverride, nativeRgb, flags));

	// W23-DV-H2: 12-bit RGB (R12B/R12L) can never carry an HDMI 8-bit RGB DV tunnel. Bypass
	// VpvDvTunnelSession so it never throws into RENDERSTATE_FAILED; present black cleanly.
	if (state->dolbyVisionTunnel &&
		(state->videoFrameEncoding == VideoFrameEncoding::R12B ||
		 state->videoFrameEncoding == VideoFrameEncoding::R12L))
	{
		converted = host->AcquireConversionPayload();
		converted->extension.reset();
		converted->pixels.clear();
		converted->contract = {};
		converted->dolby = {};
		converted->dolby.valid = false;
		converted->dolby.requiresBlackFrame = true;
		return true;
	}

	const bool vpDvCpu =
		route == Vpv::Capture::ConvertRoute::CpuFormatter && state->dolbyVisionTunnel;
	if (route == Vpv::Capture::ConvertRoute::CpuFormatter && !vpDvCpu)
		return false;
	if (route == Vpv::Capture::ConvertRoute::RawCapture)
	{
		const bool twoPlane420 = Vpv::FileEncoding::IsTwoPlane420(state->videoFrameEncoding);
		if (!state->displayMode ||
			(state->displayMode->FrameWidth() & 1u) != 0u ||
			(twoPlane420 && (state->displayMode->FrameHeight() & 1u) != 0u) ||
			(Vpv::FileEncoding::BytesPerRow(*state) % 4u) != 0u)
		{
			return false;
		}
	}

	try
	{
		const bool rgbRaw = route == Vpv::Capture::ConvertRoute::RawRgb;
		auto makeRaw = [&](std::shared_ptr<Vpv::Capture::PayloadExtension>& capture,
			bool usePool = false)
		{
			auto raw = usePool ? host->AcquireConversionPayload()
				: std::make_shared<ConvertedPayload>();
			raw->extension.reset();
			capture = std::make_shared<Vpv::Capture::PayloadExtension>();
			frame.SourceBufferAddRef();
			const int held = ++*rawBuffersHeld;
			int peak = rawBuffersPeak.load(std::memory_order_relaxed);
			while (held > peak && !rawBuffersPeak.compare_exchange_weak(peak, held))
			{
			}
			if (held > peak)
			{
				DebugLog::Log(
					"Capture raw route: up to %d capture buffers held at once (queue, next / ahead frames)",
					held);
			}
			std::shared_ptr<std::atomic<int>> heldCounter = rawBuffersHeld;
			capture->rawFrame = std::shared_ptr<VideoFrame>(
				new VideoFrame(frame),
				[heldCounter](VideoFrame* f)
				{
					f->SourceBufferRelease();
					delete f;
					--*heldCounter;
				});
			capture->rawRowBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerRow(*state));
			capture->rawBytes = static_cast<size_t>(Vpv::FileEncoding::BytesPerFrame(*state));
			capture->rawEncoding = state->videoFrameEncoding;
			capture->captureEncoding = state->videoFrameEncoding;
			if (EarlyActive() && earlyUpload->IsOpen() && state->displayMode)
			{
				const int frameH = static_cast<int>(state->displayMode->FrameHeight());
				capture->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
				capture->earlyHeight = frameH;
				int totalRows = frameH;
				if (frameH > 0 && capture->rawRowBytes > 0)
				{
					if (Vpv::FileEncoding::IsTwoPlane420(state->videoFrameEncoding))
					{
						const int twoPlaneRows = frameH + (frameH + 1) / 2;
						if (capture->rawBytes >= capture->rawRowBytes * static_cast<size_t>(twoPlaneRows))
							totalRows = twoPlaneRows;
					}
					else if (state->videoFrameEncoding == VideoFrameEncoding::P210)
					{
						const int twoPlaneRows = 2 * frameH;
						if (capture->rawBytes >= capture->rawRowBytes * static_cast<size_t>(twoPlaneRows))
							totalRows = twoPlaneRows;
					}
				}
				capture->earlyUploadRows = totalRows;
			}
			return raw;
		};

		if (route == Vpv::Capture::ConvertRoute::NativeRgbEmpty)
		{
			converted = std::make_shared<ConvertedPayload>();
			converted->contract.sampleRange = VideoFrameSampleRange::FULL;
			converted->contract.colorDepth = 8;
			converted->contract.bitShift = 0;
		}
		else if (route == Vpv::Capture::ConvertRoute::RawRgb ||
			route == Vpv::Capture::ConvertRoute::RawCapture)
		{
			std::shared_ptr<Vpv::Capture::PayloadExtension> capture;
			auto raw = makeRaw(capture);
			if (rgbRaw)
			{
				raw->contract = GpuRgbUnpack::Contract(state->videoFrameEncoding);
			}
			else
			{
				raw->contract = GpuCaptureUnpack::Contract(state->videoFrameEncoding);
			}
			uint8_t fileNominalRange = FileFrameTiming::kNominalRangeUnknown;
			if (VpvHostAccess::RendererState* const rs = VpvHostStore::FindRenderer(host))
			{
				std::lock_guard<std::mutex> queueGuard(host->m_queueMutex);
				for (const QueuedFrame& item : host->m_frameQueue)
				{
					if (item.conversionInProgress)
					{
						const auto it = rs->m_queueFlight.frameMeta.find(item.sourceSequence);
						if (it != rs->m_queueFlight.frameMeta.end())
							fileNominalRange = it->second.fileNominalRange;
						break;
					}
				}
			}
			const bool defaultFullRange =
				(fileNominalRange == FileFrameTiming::kNominalRangeFull) ? true :
				(fileNominalRange == FileFrameTiming::kNominalRangeLimited) ? false :
				(raw->contract.sampleRange == VideoFrameSampleRange::FULL);
			const int rangeOverride =
				vpv.capture.sourceRangeOverride.load(std::memory_order_acquire);
			capture->rawFullRange = Vpv::Capture::ResolveRawFullRange(
				defaultFullRange,
				rangeOverride);
			capture->rawBt2020 = state->colorspace == ColorSpace::BT_2020;
			capture->rawBt601 = (state->colorspace == ColorSpace::REC_601_525 ||
				state->colorspace == ColorSpace::REC_601_576 ||
				state->colorspace == ColorSpace::REC_601_625);
			raw->extension = std::move(capture);
			converted = raw;
		}
		else
		{
			// OQ1(a): VP-V DV reader CPU unpack or ConvertRoute::DvAnalyse.
			uint64_t frameGeneration = 0;
			{
				std::lock_guard<std::mutex> queueGuard(host->m_queueMutex);
				for (const QueuedFrame& item : host->m_frameQueue)
				{
					if (item.conversionInProgress)
					{
						frameGeneration = item.generation;
						break;
					}
				}
			}
			if (vpDvCpu)
			{
				converted = host->AcquireConversionPayload();
				converted->extension.reset();
				bool hasFidelity = false;
				const VpvDvTunnelSession::FormatOutcome out =
					dvUnpack.Tunnel().FormatFrame(
						formatterMutex, state, frame, converted->pixels,
						&hasFidelity, frameGeneration);
				converted->contract = out.contract;
				converted->dolby = out.dolby;
				auto cap = std::make_shared<Vpv::Capture::PayloadExtension>();
				cap->captureEncoding = state->videoFrameEncoding;
				cap->hasDvMetadata = true;
				cap->dvMetadata = out.dolby;
				if (hasFidelity)
				{
					cap->hasDvFidelity = true;
					cap->dvFidelity = out.dolbyFidelity;
				}
				converted->extension = std::move(cap);
			}
			else
			{
				bool hasFidelity = false;
				const VpvDvTunnelSession::AnalyzeOutcome out =
					dvUnpack.Tunnel().AnalyzeFrame(
						formatterMutex, state, frame, &hasFidelity, frameGeneration);
				if (out.result == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE)
				{
					std::shared_ptr<Vpv::Capture::PayloadExtension> capture;
					auto raw = makeRaw(capture, true);
					raw->pixels.clear();
					capture->dvTunnelRaw = true;
					capture->dvTunnelHighAligned = out.highAligned;
					capture->dvAcceptR10Containers = out.acceptR10Containers;
					capture->hasDvMetadata = true;
					capture->dvMetadata = out.dolby;
					capture->hasDvFidelity = hasFidelity;
					if (hasFidelity)
						capture->dvFidelity = out.dolbyFidelity;
					capture->rawFullRange =
						out.contract.sampleRange == VideoFrameSampleRange::FULL;
					capture->rawBt2020 = true;
					// Populate decoded 4:2:2 bytes for Bill's unmodified PrepareFrameAnalysis
					// (LibplaceboVideoRenderer.cpp:13682 drops DV frames without valid
					// DecodedDolbyVision422 analysis pixels), while keeping capture->dvTunnelRaw
					// true so GPU unpack still runs on the render path (0 Bill edits).
					if (state->displayMode &&
						state->displayMode->FrameWidth() > 0 &&
						state->displayMode->FrameHeight() > 0 &&
						capture->rawFrame)
					{
						const int w = static_cast<int>(state->displayMode->FrameWidth());
						const int h = static_cast<int>(state->displayMode->FrameHeight());
						if (capture->rawRowBytes >= static_cast<size_t>(w) * 4 &&
							capture->rawBytes >= capture->rawRowBytes * static_cast<size_t>(h))
						{
							if (!dvUnpack.Tunnel().UnpackPicture(
								formatterMutex,
								capture->rawFrame->GetData(),
								capture->rawEncoding,
								capture->rawRowBytes,
								w,
								h,
								capture->dvTunnelHighAligned,
								raw->pixels,
								capture->dvAcceptR10Containers))
							{
								raw->pixels.clear();
								DebugLog::Log("Dolby Vision RGB tunnel: analysis plane unpack returned false (%dx%d)", w, h);
							}
						}
					}
					raw->extension = std::move(capture);
					converted = raw;
				}
				else
				{
					// No lock, no valid DM, or header-less locked frame (requiresBlackFrame):
					// zero planes (render presents black or pre-lock/post-EOS SDR RGB).
					converted = host->AcquireConversionPayload();
					converted->extension.reset();
					converted->pixels.assign(static_cast<size_t>(out.byteCount), 0);
					auto cap = std::make_shared<Vpv::Capture::PayloadExtension>();
					cap->captureEncoding = state->videoFrameEncoding;
					cap->hasDvMetadata = true;
					cap->dvMetadata = out.dolby;
					cap->hasDvFidelity = hasFidelity;
					if (hasFidelity)
						cap->dvFidelity = out.dolbyFidelity;
					converted->extension = std::move(cap);
				}
				converted->contract = out.contract;
				converted->dolby = out.dolby;
			}
		}
	}
	catch (const std::exception& e)
	{
		*cc.error = e.what();
	}
	catch (...)
	{
		*cc.error = "unknown exception";
	}
	return true;
}

// Item i (P10-3): capture_upload: early - after the notify, so readiness waiters wake first;
// the render takes the slot (or abandons it and uploads itself). Conversion thread, no lock.
void VpvHostAccess::ImplState::CaptureAfterPublish(RendererExtension::PublishView& pv)
{
	if (pipelineSlots.OriginalPathway())
		return;
	const Vpv::Capture::PayloadExtension* published =
		Vpv::Capture::EarlyUploadDue(pv.extension);
	if (!published)
		return;
	const std::shared_ptr<EarlyUploadHandoff>& earlyHandoff = published->earlyHandoff;
	const std::shared_ptr<VideoFrame>& earlyFrame = published->rawFrame;
	const size_t earlyRowBytes = published->rawRowBytes;
	const int earlyRows = Vpv::Capture::EarlyUploadRowsOf(*published);
	earlyHandoff->RunUpload([&]
	{
		if (!EarlyActive() || !earlyUpload->IsOpen())
			return std::shared_ptr<void>();
		std::shared_ptr<void> uploaded(
			earlyUpload->Upload(earlyFrame->GetData(), earlyRowBytes, earlyRows));
		VpvSyncEarlyUploadVram(*this);
		return uploaded;
	});
}

// Items a and b (P10-4a): early upload and raw payload unpackers.
// Render thread (renderMutex) for all; EarlyRequested / EarlyActive also on conversion thread.
bool VpvHostAccess::ImplState::EarlyRequested() const
{
	if (pipelineSlots.OriginalPathway())
		return false;
	EarlyUploadPolicy::Mode mode = EarlyUploadPolicy::Mode::Render;
	if (earlyWanted.load(std::memory_order_acquire))
		mode = EarlyUploadPolicy::Mode::Early;
	else if (earlyAuto.load(std::memory_order_acquire))
		mode = EarlyUploadPolicy::Mode::Auto;
	return EarlyUploadPolicy::Requested(
		mode,
		earlyEfficiency.load(std::memory_order_acquire),
		lowLatencyQueueActive.load(std::memory_order_acquire));
}

bool VpvHostAccess::ImplState::EarlyActive() const
{
	return EarlyRequested() && !earlyGuardBlocked.load(std::memory_order_acquire);
}

void VpvHostAccess::ImplFn::SyncEarlyUpload(
	VpvHostAccess::ImplState& self,
	size_t frameBytes)
{
	// Existing IN-C3 throttle / idle-release window (derived from CaptureImpl.inl:546, Rule 1).
	static constexpr unsigned long long kEarlyPoolFullWindowMs = 10000ull;
	auto resetPoolFull = [&self]() {
		self.earlyPoolFullShown = 0;
		self.earlyPoolFullAtMs = 0;
		self.earlyPoolFullLastSeen = 0;
		self.earlyPoolFullLastIncMs = 0;
		self.SyncFallback(FallbackCatalog::EarlyUploadPoolFull(0));
	};

	const bool requested =
		!self.pipelineSlots.OriginalPathway() && self.EarlyRequested() && self.d3d11;
	if (!requested)
	{
		self.earlyOpenAllowed.store(false, std::memory_order_release);
		VpvDrainEarlyUploadWorker(&self);
		self.earlyOpenPending.store(false, std::memory_order_release);
		self.earlyOpenFailedAsync.store(false, std::memory_order_release);
		self.earlyOpenSyncFallbackNeeded.store(false, std::memory_order_release);
		if (self.earlyUpload->IsOpen())
		{
			self.earlyUpload->Close();
			DebugLog::Log(
				"Early upload: off (%llu frames read early, %llu took the render upload "
				"(%llu before the early upload started), %llu waited for a running upload)",
				static_cast<unsigned long long>(self.earlyUsed),
				static_cast<unsigned long long>(self.earlyFallback),
				static_cast<unsigned long long>(self.earlyLate),
				static_cast<unsigned long long>(self.earlyWaited));
		}
		else
		{
			self.earlyUpload->Close();
		}
		VpvCloseEarlyUploadVram(self);
		self.earlyUpload->ResetEmergencyLatch();
		self.earlyOpenFailed = false;
		self.earlyGuardChecked = false;
		self.earlyGuardBlocked.store(false, std::memory_order_release);
		self.SyncFallback(FallbackCatalog::EarlyUpload(false, false, std::string()));
		self.SyncFallback(FallbackCatalog::EarlyUploadReaderDetach(0));
		self.earlyRenderUploads = FallbackCatalog::EarlyUploadRenderUploads();
		self.SyncFallback(self.earlyRenderUploads.last);
		resetPoolFull();
		return;
	}

	if (self.earlyOpenSyncFallbackNeeded.exchange(false, std::memory_order_acq_rel))
	{
		if (self.earlyOpenFailedAsync.load(std::memory_order_acquire))
			self.earlyOpenFailed = true;
		if (self.earlyUpload->IsOpen())
		{
			resetPoolFull();
			self.SyncFallback(FallbackCatalog::EarlyUpload(true, true, std::string()));
		}
		else if (self.earlyOpenFailed)
			self.SyncFallback(FallbackCatalog::EarlyUpload(true, false, self.earlyUpload->LastError()));
	}
	else if (self.earlyOpenFailedAsync.load(std::memory_order_acquire))
	{
		self.earlyOpenFailed = true;
	}

	self.SyncFallback(self.earlyRenderUploads.Current(GetTickCount64()));
	if (self.earlyUpload->IsEmergencyLatched())
	{
		VpSkeleton::VramUsers::Instance().Release(&self, VpSkeleton::kUserEarlyUpload);
		self.earlyGuardBlocked.store(true, std::memory_order_release);
		resetPoolFull();
		self.SyncFallback(FallbackCatalog::EarlyUploadReaderDetach(0));
		self.SyncFallback(FallbackCatalog::EarlyUpload(true, false, self.earlyUpload->EmergencyLatchReason()));
		return;
	}
	// IN-C3: Stats::noFreeSlot is cumulative since the early upload opened (EarlyUpload::Open resets it).
	// Published at once on the first engage, throttled to kEarlyPoolFullWindowMs while incrementing, and
	// released after kEarlyPoolFullWindowMs of zero new increments (64-bit safe, restart-safe).
	const unsigned long long noSlot = self.earlyUpload->IsOpen() ? self.earlyUpload->GetStats().noFreeSlot : 0ull;
	const unsigned long long nowMs = GetTickCount64();
	const Vpv::Capture::EarlyPoolFullLatchResult poolLatch = Vpv::Capture::UpdateEarlyPoolFullLatch(
		noSlot, nowMs, kEarlyPoolFullWindowMs,
		self.earlyPoolFullLastSeen, self.earlyPoolFullLastIncMs,
		self.earlyPoolFullShown, self.earlyPoolFullAtMs);
	if (poolLatch.emit)
		self.SyncFallback(FallbackCatalog::EarlyUploadPoolFull(poolLatch.publishedCount));
	// IN-A-09: reader-detach timeouts of the open pool (the counter restarts with the pool, so a closed pool releases).
	self.SyncFallback(FallbackCatalog::EarlyUploadReaderDetach(
		self.earlyUpload->IsOpen() ? self.earlyUpload->GetStats().readerDetachTimeouts : 0));
	const SteadyClock::time_point now = SteadyClock::now();
	if (self.earlyUpload->IsOpen())
	{
		if (self.earlyEfficiency.load(std::memory_order_acquire) &&
			(!self.earlyGuardChecked || now - self.earlyGuardCheckedAt >= std::chrono::seconds(1)))
		{
			self.earlyGuardChecked = true;
			self.earlyGuardCheckedAt = now;
			uint64_t liveUsage = 0;
			uint64_t liveBudget = 0;
			if (VpvImpl::QueryMotionEngineBudget(self, liveUsage, liveBudget) &&
				EarlyUploadPolicy::ShouldTripEmergencyShutdown(liveUsage, liveBudget, self.earlyUpload->AllocatedBytes()))
			{
				const std::string why = "emergency VRAM valve latched off for session (" +
					std::to_string(liveUsage >> 20) + " MB used of " + std::to_string(liveBudget >> 20) + " MB budget)";
				self.earlyUpload->TripEmergencyShutdown(why);
				VpvCloseEarlyUploadVram(self);
				self.earlyGuardBlocked.store(true, std::memory_order_release);
				resetPoolFull();
				self.SyncFallback(FallbackCatalog::EarlyUploadReaderDetach(0));
				DebugLog::Log("Early upload: %s; switching to the render upload for the rest of this session", why.c_str());
				self.SyncFallback(FallbackCatalog::EarlyUpload(true, false, why));
				return;
			}
		}
		// Owner 2026-12-25 (F34 point 5): grow open EarlyUpload pool slots when a longer delay budget raises
		// earlyUploadQueueTarget (lock-safe resize bounded by EarlyUpload::CapBytes memory budget).
		const int wantSlots = VpQueueRules::EarlyUploadSlots(
			self.earlyUploadQueueTarget.load(std::memory_order_acquire),
			self.lowLatencyQueueActive.load(std::memory_order_acquire));
		if (wantSlots > self.earlyUpload->SlotCount())
			(void)self.earlyUpload->EnsureSlotCount(wantSlots, frameBytes);
		VpvSyncEarlyUploadVram(self);
		return;
	}
	if (self.earlyGuardChecked && now - self.earlyGuardCheckedAt < std::chrono::seconds(5))
		return;
	self.earlyGuardChecked = true;
	self.earlyGuardCheckedAt = now;

	// Frames in flight (queue, de-judder next/ahead, filling, cadence repeat) + margin of 3;
	// capped at 1 GB and a quarter of card memory; follows queue target.
	const int slots = VpQueueRules::EarlyUploadSlots(
		self.earlyUploadQueueTarget.load(std::memory_order_acquire),
		self.lowLatencyQueueActive.load(std::memory_order_acquire));
	EarlyUploadPolicy::Input guard;
	guard.mode = self.earlyWanted.load(std::memory_order_acquire)
		? EarlyUploadPolicy::Mode::Early
		: EarlyUploadPolicy::Mode::Auto;
	guard.device = self.d3d11 && self.d3d11->device;
	guard.slots = slots;
	guard.frameBytes = frameBytes;
	uint64_t usage = 0;
	uint64_t budget = 0;
	if (VpvImpl::QueryMotionEngineBudget(self, usage, budget))
	{
		guard.usageBytes = usage;
		guard.budgetBytes = budget;
	}
	guard.poolBytesHeld = self.earlyUpload->AllocatedBytes();
	guard.openFailed = self.earlyOpenFailed;
	guard.guard = self.earlyEfficiency.load(std::memory_order_acquire);
	guard.emergencyLatched = self.earlyUpload->IsEmergencyLatched();
	guard.emergencyReason = self.earlyUpload->EmergencyLatchReason();
	const EarlyUploadPolicy::Decision decision = EarlyUploadPolicy::Decide(guard);
	if (decision.reason == EarlyUploadPolicy::Reason::FrameSizeUnknown)
	{
		self.earlyGuardChecked = false;
		return;
	}
	self.earlyGuardBlocked.store(!decision.early, std::memory_order_release);
	if (!decision.early)
	{
		EarlyUploadPolicy::HandleEarlyUploadDisallowed(
			decision,
			self.earlyOpenAllowed,
			self.earlyOpenPending,
			self.earlyOpenFailedAsync,
			self.earlyOpenSyncFallbackNeeded,
			[&self]() { VpvDrainEarlyUploadWorker(&self); },
			[&self]() {
				self.earlyUpload->Close();
				VpvCloseEarlyUploadVram(self);
			},
			[&self](const std::string& why) {
				self.SyncFallback(FallbackCatalog::EarlyUpload(true, false, why));
			},
			[&self]() {
				self.earlyOpenFailed = true;
				DebugLog::Log("Early upload: second upload device failed to open during drain; disabling early upload");
			});
		return;
	}
	if (self.earlyOpenPending.load(std::memory_order_acquire))
		return;
	self.earlyOpenAllowed.store(true, std::memory_order_release);
	// Run D3D11CreateDevice (~70-100 ms) off the render thread on the persistent early-upload worker
	// so neither Frame 1 nor Frame 2 suffers a cold render-thread stall on any capture format.
	if (VpvEnqueueEarlyUploadOpen(self, self.d3d11->device, self.d3d11->gpu, slots))
		return;
	if (self.earlyUpload->Open(self.d3d11->device, self.d3d11->gpu, slots))
	{
		resetPoolFull();
		VpvSyncEarlyUploadVram(self);
		DebugLog::Log(
			"Early upload: on (%d slots, up to %zu MB; frames uploaded as they arrive on a second device)",
			slots,
			self.earlyUpload->CapBytes() >> 20);
		self.SyncFallback(FallbackCatalog::EarlyUpload(true, true, std::string()));
	}
	else
	{
		self.earlyOpenFailed = true;
		self.earlyGuardBlocked.store(true, std::memory_order_release);
		DebugLog::Log(
			"Early upload: not available (%s); the render upload",
			self.earlyUpload->LastError().c_str());
		self.SyncFallback(
			FallbackCatalog::EarlyUpload(true, false, self.earlyUpload->LastError()));
	}
}

pl_tex VpvHostAccess::ImplFn::EarlyTexture(
	VpvHostAccess::ImplState& self,
	const VpvHostAccess::ImplState::ConvertedPayload& payload,
	EarlyUpload::Slot*& slot,
	VpvHostAccess::ImplState::EarlyTake* take)
{
	if (self.pipelineSlots.OriginalPathway())
	{
		slot = nullptr;
		return nullptr;
	}
	const Vpv::Capture::PayloadExtension* const capture = Vpv::Capture::CaptureOf(payload);
	std::shared_ptr<void> handle = capture ? capture->early : std::shared_ptr<void>();
	EarlyUploadHandoff::Outcome outcome = EarlyUploadHandoff::Outcome::NoSlot;
	bool first = false;
	const double takeStart = PassTimerHook::Hook::NowMs();
	if (!handle && capture && capture->earlyHandoff)
		handle = capture->earlyHandoff->Take(&outcome, &first);
	const bool waited =
		outcome == EarlyUploadHandoff::Outcome::WaitedThenEarly ||
		outcome == EarlyUploadHandoff::Outcome::WaitedThenNone;
	slot = handle ? static_cast<EarlyUpload::Slot*>(handle.get()) : nullptr;
	pl_tex tex =
		slot && self.earlyUpload->IsOpen() ? self.earlyUpload->Acquire(*slot) : nullptr;
	if (!tex)
		slot = nullptr;
	++(tex ? self.earlyUsed : self.earlyFallback);
	const bool late = outcome == EarlyUploadHandoff::Outcome::Late;
	self.earlyLate += late ? 1 : 0;
	self.earlyWaited += waited ? 1 : 0;
	if (first)
	{
		self.SyncFallback(
			self.earlyRenderUploads.Note(GetTickCount64(), late, !tex && !late, waited));
	}
	if (take)
	{
		take->late = late || outcome == EarlyUploadHandoff::Outcome::AbandonedAgain;
		take->waitedMs = waited ? PassTimerHook::Hook::NowMs() - takeStart : 0.0;
	}
	return tex;
}

void VpvHostAccess::ImplFn::BookUploadTimers(
	VpvHostAccess::ImplState& self,
	pl_tex early,
	const VpvHostAccess::ImplState::EarlyTake& take,
	double startMs)
{
	if (take.waitedMs > 0.0)
	{
		self.passTimerHook.AddCpu(
			"upload: waited for the conversion-thread upload",
			PassTimers::Kind::CpuWait,
			take.waitedMs);
	}
	const char* const label = early
		? "upload: unpack submit (early slot)"
		: (take.late
			? "upload: CPU copy + unpack submit (render thread, early upload not started)"
			: "upload: CPU copy + unpack submit (render thread)");
	self.passTimerHook.AddCpu(
		label,
		PassTimers::Kind::CpuWork,
		PassTimerHook::Hook::NowMs() - startMs - take.waitedMs);
}

bool VpvHostAccess::ImplState::UnpackRgbPayload(
	const ConvertedPayload& payload,
	int width,
	int height,
	bool bt2020,
	pl_tex& rgb,
	pl_tex& luma)
{
	if (pipelineSlots.OriginalPathway())
		return false;
	// After a failure this session the payloads still in flight go straight to the CPU fallback.
	if (rgbGpuFailed.load(std::memory_order_acquire))
		return false;
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !d3d11)
		return false;
	if (!rgbUnpack)
		rgbUnpack = std::make_unique<GpuRgbUnpack>(log, d3d11->gpu);
	rgbUnpack->SetRangeAwareLuma(!pipelineSlots.OriginalPathway());
	VpvImpl::SyncEarlyUpload(*this, raw->rawBytes);
	EarlyUpload::Slot* slot = nullptr;
	const double uploadCpuStart = PassTimerHook::Hook::NowMs();
	EarlyTake take;
	const pl_tex early = VpvImpl::EarlyTexture(*this, payload, slot, &take);
	bool rangeRecognised = true;
	drawRgbRange = GpuRgbUnpack::ParseRangeOverride(vpvSettings.sourceRange, &rangeRecognised);
	if (!rangeRecognised && unknownSourceRangeLogged != vpvSettings.sourceRange)
	{
		unknownSourceRangeLogged = vpvSettings.sourceRange;
		DebugLog::Log("VP-V source_range '%s' is not full, limited or auto; treated as auto",
			vpvSettings.sourceRange.c_str());
	}
	const GpuRgbUnpack::RangeOverride effectiveRgbRange = EffectiveDrawRgbRange();
	const bool bt601 = !bt2020 && raw->rawBt601;
	dejudderRgbBt601 = bt601;
	bool unpacked = rgbUnpack->Unpack(
		raw->rawEncoding,
		bt2020,
		raw->rawFrame->GetData(),
		raw->rawRowBytes,
		width,
		height,
		rgb,
		luma,
		false,
		early,
		effectiveRgbRange,
		bt601);
	if (slot)
		earlyUpload->Used(*slot);
	VpvImpl::BookUploadTimers(*this, early, take, uploadCpuStart);
	if (!unpacked && early)
	{
		unpacked = rgbUnpack->Unpack(
			raw->rawEncoding,
			bt2020,
			raw->rawFrame->GetData(),
			raw->rawRowBytes,
			width,
			height,
			rgb,
			luma,
			false,
			nullptr,
			effectiveRgbRange,
			bt601);
	}
	return rgbUnpack->FinishSession(
		unpacked,
		raw->rawEncoding,
		width,
		height,
		rgbGpuLogged,
		rgbGpuFailed,
		[this](const char* id, const std::string& reason)
		{
			EngageFallback(id, reason);
		});
}

// Raw packed RGB (r210 / R10b / R10l / R12B / R12L) converted by Bill's formatter into rgbCpuPixels (P010), as the
// session's CPU route does. Render thread. The formatter is created lazily and told the state when it changes.
void VpvHostAccess::ImplState::EngageRgbCpuConversionRow()
{
	rgbCpuConvEngaged = true;
	EngageFallback("native RGB CPU conversion", "the CPU conversion of a native RGB frame failed: frame dropped");
}

// Released on the next successful conversion, on Original, at a capture-setting change and at the GPU release.
void VpvHostAccess::ImplState::ReleaseRgbCpuConversionRow()
{
	rgbCpuFalseLogged = false;
	if (!rgbCpuConvEngaged)
		return;
	rgbCpuConvEngaged = false;
	ReleaseFallback("native RGB CPU conversion");
}

bool VpvHostAccess::ImplState::UnpackRgbOnCpu(const ConvertedPayload& payload, const VideoState& state)
{
	if (pipelineSlots.OriginalPathway())
	{
		ReleaseRgbCpuConversionRow();
		return false;
	}
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !raw->rawFrame)
		return false;
	return UnpackRgbFrameOnCpu(*raw->rawFrame, raw->rawEncoding, state);
}

bool VpvHostAccess::ImplState::UnpackRgbFrameOnCpu(const VideoFrame& frame, VideoFrameEncoding encoding, const VideoState& state)
{
	if (pipelineSlots.OriginalPathway())
	{
		ReleaseRgbCpuConversionRow();
		return false;
	}
	if (GpuRgbUnpack::Is8Bit(encoding) || !GpuRgbUnpack::Supports(encoding))
		return false;
	try
	{
		const int frameWidth = state.displayMode ? static_cast<int>(state.displayMode->FrameWidth()) : 0;
		const int frameHeight = state.displayMode ? static_cast<int>(state.displayMode->FrameHeight()) : 0;
		const std::string signature = std::to_string(static_cast<int>(encoding)) + "|" + std::to_string(frameWidth) + "x" +
			std::to_string(frameHeight) + "|" + std::to_string(static_cast<int>(state.colorspace)) + "|" +
			std::to_string(state.BytesPerRow());
		if (!rgbCpuFormatter)
			rgbCpuFormatter = std::make_unique<CDeckLinkRGBToP010VideoFrameFormatter>();
		if (signature != rgbCpuFormatterSignature)
		{
			rgbCpuFormatterSignature.clear();
			VideoStateComPtr formatterState = new VideoState(state);
			formatterState->videoFrameEncoding = encoding;
			rgbCpuFormatter->OnVideoState(formatterState);
			rgbCpuFormatterSignature = signature;
		}
		rgbCpuPixels.resize(static_cast<size_t>(rgbCpuFormatter->GetOutFrameSize()));
		const bool testFail = rgbCpuTestFailMode != 0 && rgbCpuTestFailLeft > 0;
		if (testFail)
			--rgbCpuTestFailLeft;
		if (testFail && rgbCpuTestFailMode == 1)
			throw std::runtime_error("VP_TEST_RGB_CPU_FAIL throw");
		if (testFail || !rgbCpuFormatter->FormatVideoFrame(frame, rgbCpuPixels.data()))
		{
			// VPV-FALLBACK native-rgb-cpu-conversion: the row is engaged on the next line; the log is once per episode
			if (!rgbCpuFalseLogged)
				DebugLog::Log("VP-V native RGB CPU conversion failed (formatter returned false): frame dropped");
			rgbCpuFalseLogged = true;
			EngageRgbCpuConversionRow();
			return false;
		}
		drawRgbCpuContract = rgbCpuFormatter->GetOutputContract();
		ReleaseRgbCpuConversionRow();
		return true;
	}
	catch (const std::exception& e)
	{
		rgbCpuFormatterSignature.clear();
		// VPV-FALLBACK native-rgb-cpu-conversion: the row is engaged below with a constant reason (no per-frame text)
		DebugLog::Log("VP-V native RGB CPU fallback failed: %s", e.what());
		EngageRgbCpuConversionRow();
		return false;
	}
}

bool VpvHostAccess::ImplState::UnpackDolbyVisionOnCpu(
	const ConvertedPayload& payload,
	int width,
	int height,
	std::vector<BYTE>& pixels)
{
	if (pipelineSlots.OriginalPathway())
		return false;
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !raw->dvTunnelRaw || width <= 0 || height <= 0 ||
		raw->rawRowBytes < static_cast<size_t>(width) * 4 ||
		raw->rawBytes < raw->rawRowBytes * static_cast<size_t>(height))
	{
		return false;
	}
	return dvUnpack.Tunnel().UnpackPicture(
		formatterMutex,
		raw->rawFrame->GetData(),
		raw->rawEncoding,
		raw->rawRowBytes,
		width,
		height,
		raw->dvTunnelHighAligned,
		pixels,
		raw->dvAcceptR10Containers);
}

bool VpvHostAccess::ImplFn::UnpackDolbyVisionPayload(
	VpvHostAccess::ImplState& self,
	const VpvHostAccess::ImplState::ConvertedPayload& payload,
	int width,
	int height,
	pl_tex (&planes)[2],
	bool sessionFallback)
{
	if (self.pipelineSlots.OriginalPathway())
		return false;
	// After a failure this session the payloads still in flight go straight to CPU fallback.
	if (self.dvGpuFailed.load(std::memory_order_acquire))
		return false;
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !self.d3d11)
		return false;
	GpuDolbyVisionTunnelUnpack& unpack = self.dvUnpack.Unpacker(self.log, self.d3d11->gpu);
	VpvImpl::SyncEarlyUpload(self, raw->rawBytes);
	EarlyUpload::Slot* slot = nullptr;
	const double uploadCpuStart = PassTimerHook::Hook::NowMs();
	VpvHostAccess::ImplState::EarlyTake take;
	const pl_tex early = VpvImpl::EarlyTexture(self, payload, slot, &take);
	bool unpacked = unpack.Unpack(
		raw->rawEncoding,
		raw->rawFrame->GetData(),
		raw->rawRowBytes,
		width,
		height,
		raw->dvTunnelHighAligned,
		planes,
		early);
	if (slot)
		self.earlyUpload->Used(*slot);
	VpvImpl::BookUploadTimers(self, early, take, uploadCpuStart);
	if (!unpacked && early)
	{
		unpacked = unpack.Unpack(
			raw->rawEncoding,
			raw->rawFrame->GetData(),
			raw->rawRowBytes,
			width,
			height,
			raw->dvTunnelHighAligned,
			planes);
	}
	return self.dvUnpack.Finish(
		unpacked,
		width,
		height,
		raw->dvTunnelHighAligned,
		sessionFallback,
		self.dvGpuFailed,
		[&self](const char* id, const std::string& reason)
		{
			self.EngageFallback(id, reason);
		});
}

bool VpvHostAccess::ImplState::UnpackRawPayload(
	const ConvertedPayload& payload,
	int width,
	int height,
	pl_tex (&planes)[2],
	bool sessionFallback)
{
	if (pipelineSlots.OriginalPathway())
		return false;
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !d3d11)
		return false;
	if (raw->dvTunnelRaw)
	{
		const bool dvUnpacked = VpvImpl::UnpackDolbyVisionPayload(
			*this, payload, width, height, planes, sessionFallback);
		// CB-A-4: a de-judder pair's result (sessionFallback false) feeds the exported failure entry.
		if (!sessionFallback)
			NoteDejudderPairUnpack(!dvUnpacked, dvUnpacked ? std::string() : dvUnpack.Unpacker(log, d3d11->gpu).Error());
		return dvUnpacked;
	}
	if (!captureUnpack)
		captureUnpack = std::make_unique<GpuCaptureUnpack>(log, d3d11->gpu);
	VpvImpl::SyncEarlyUpload(*this, raw->rawBytes);
	EarlyUpload::Slot* slot = nullptr;
	const double uploadCpuStart = PassTimerHook::Hook::NowMs();
	EarlyTake take;
	const pl_tex early = VpvImpl::EarlyTexture(*this, payload, slot, &take);
	bool unpacked = captureUnpack->Unpack(
		raw->rawEncoding,
		raw->rawFrame->GetData(),
		raw->rawRowBytes,
		width,
		height,
		planes,
		early);
	if (slot)
		earlyUpload->Used(*slot);
	VpvImpl::BookUploadTimers(*this, early, take, uploadCpuStart);
	if (!unpacked && early)
	{
		unpacked = captureUnpack->Unpack(
			raw->rawEncoding,
			raw->rawFrame->GetData(),
			raw->rawRowBytes,
			width,
			height,
			planes);
	}
	const bool finished = captureUnpack->FinishSession(
		unpacked,
		raw->rawEncoding,
		width,
		height,
		sessionFallback,
		captureGpuLogged,
		captureGpuFailed,
		[this](const char* id, const std::string& reason)
		{
			EngageFallback(id, reason);
		});
	// CB-A-4: a de-judder pair's result (sessionFallback false) feeds the exported failure entry.
	if (!sessionFallback)
		NoteDejudderPairUnpack(!finished, finished ? std::string() : captureUnpack->Error());
	return finished;
}
