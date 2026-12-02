// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10 (doc 59 section 5.1): the capture code of the renderer, moved VERBATIM out of LibplaceboVideoRenderer.cpp
// into out-of-line member definitions of its Impl. LibplaceboVideoRenderer.cpp includes this file ONCE, right after
// the Impl struct (beside VectorEngineEstimate.inl); no other translation unit may include it. The hub module
// (CaptureExtension) reaches these members through the adapter of CaptureHost.h, registered by the Impl's last
// member (captureBinding). Changes inside the moved bodies are listed per function.
#pragma once

#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/CaptureRouteFacts.h>
#include <VP-V/modules/input/capture/CaptureRoutes.h>
#include <VP-V/modules/input/signal/ResyncCallSites.h>

// Item f (P10-2): the live capture switches, from the applied settings. Was two copies of these stores in the
// renderer (Initialize after UpdatePipelineSlots, and the live apply after it); now raised by UpdatePipelineSlots'
// SettingsApplied, where `activeSettings` is already the set both sites applied (`activeSettings = settings` just
// before). Only change: `settings.` -> `activeSettings.`. Settings thread (Initialize / live apply), release stores
// read by the conversion and render threads, as before.
void LibplaceboVideoRenderer::Impl::CaptureApplySettings()
{
	const bool captureGpu = activeSettings.capturePath == "gpu";
	captureGpuWanted.store(captureGpu, std::memory_order_release);
	rgbGpuWanted.store(activeSettings.nativeRgbIngest, std::memory_order_release);
	dvGpuWanted.store(activeSettings.dvTunnelGpuUnpack, std::memory_order_release);
	earlyWanted.store(activeSettings.captureUpload == "early", std::memory_order_release);
	earlyAuto.store(activeSettings.captureUpload == "auto", std::memory_order_release);   // live too (audit 2026-10-16)
	earlyEfficiency.store(activeSettings.efficiencyFixes, std::memory_order_release);   // modularity 2026-10-25
	vpv.capture.sourceRangeOverride.store(Vpv::Capture::EncodeSourceRangeOverride(activeSettings.sourceRange), std::memory_order_release);
	if (!captureGpu) { captureGpuFailed.store(false, std::memory_order_release); captureGpuLogged = false; ReleaseFallback("capture GPU unpack"); }
	if (!activeSettings.nativeRgbIngest) { rgbGpuFailed.store(false, std::memory_order_release); rgbGpuLogged = false; ReleaseFallback("native RGB GPU unpack"); }
	if (!activeSettings.dvTunnelGpuUnpack) { dvGpuFailed.store(false, std::memory_order_release); ReleaseFallback("Dolby Vision GPU unpack"); }
	dvUnpack.Tunnel().ApplySettings(activeSettings.dvTunnelFixes, formatterMutex);   // OQ1(a): VP-V DV reader fixes switch
	const bool dvFidelityScope = !activeSettings.pipelineOriginalPathway && activeSettings.dvDisplayMapping != "original";
	dvUnpack.Tunnel().ApplyFidelity(dvFidelityScope && activeSettings.dvFidelity.Any());   // R2-FIX-DVFID L2 / review L-1
	dvUnpack.Tunnel().ApplyResyncRelatch(dvFidelityScope && activeSettings.dvFidelity.resyncRelatch &&
		VpResync::ModeFromSetting(activeSettings.resyncEvent, activeSettings.pipelineOriginalPathway) == VpResync::Shadow::Mode::On);
}

// Item d (P10-2): the capture unpackers, the RGB luma and the early-upload pool at the renderer's GPU release.
// Moved verbatim from the Retire path's `if (d3d11)` block; it now runs at the GpuReleased notification of the
// same path (after the other VP releases there, still before pl_d3d11_destroy). Render thread (renderMutex on the
// Retire path), as before.
void LibplaceboVideoRenderer::Impl::CaptureReleaseGpu()
{
	rebaseWarmup.Stop();   // FX-RB: stop warm-up worker before SaveShaderCache / pl_d3d11_destroy / pl_cache_destroy
	if (!d3d11)
		return;
				captureUnpack.reset();   // its textures and dispatch, before the device
				rgbUnpack.reset();       // the same for the RGB unpack, and its planes
				dvUnpack.Reset();        // and the Dolby Vision tunnel unpack
				dvUnpack.Tunnel().Reset(formatterMutex);
				captureGpuFailed.store(false, std::memory_order_release); captureGpuLogged = false; ReleaseFallback("capture GPU unpack");
				rgbGpuFailed.store(false, std::memory_order_release); rgbGpuLogged = false; ReleaseFallback("native RGB GPU unpack");
				dvGpuFailed.store(false, std::memory_order_release); ReleaseFallback("Dolby Vision GPU unpack");   // a new device may unpack again
				pl_tex_destroy(d3d11->gpu, &rgbIngestLuma);
				if (earlyUpload->IsOpen())
				{
					const EarlyUpload::Stats es = earlyUpload->GetStats();
					DebugLog::Log("Early upload: closed (%llu frames read early, %llu took the render upload (%llu before the early upload started), %llu waited for a running upload; %llu uploads, %llu with no free slot (held %llu, GPU release pending %llu), %llu failed)",
						static_cast<unsigned long long>(earlyUsed), static_cast<unsigned long long>(earlyFallback),
						static_cast<unsigned long long>(earlyLate), static_cast<unsigned long long>(earlyWaited),
						static_cast<unsigned long long>(es.uploads), static_cast<unsigned long long>(es.noFreeSlot),
						static_cast<unsigned long long>(es.noFreeHeld), static_cast<unsigned long long>(es.noFreeGpu),
						static_cast<unsigned long long>(es.failures));
				}
				earlyUpload->Close();    // the second device and the shared textures
}


// Items h (P10-3): the conversion thread's capture routes, moved verbatim out of ConversionLoop's try block. Changes:
// - the route is Vpv::Capture::ChooseRoute over the same terms (CaptureRoutes.h; CaptureRouteTableTests pins it
//   against a copy of the old rgbRaw / dvRaw / if-else chain over every combination);
// - `m_impl->` dropped (these are Impl members now); the renderer's own members through `host`
//   (m_videoConversionOverride, AcquireConversionPayload); the loop's locals through the context;
// - makeRaw keeps the raw frame, its layout, the early hand-off and the DV tunnel flags in the payload's R18 slot
//   (Vpv::Capture::PayloadExtension; r2/p10: the former payload members rawFrame, rawRowBytes, rawBytes, rawEncoding,
//   early, earlyHandoff, dvTunnelRaw, dvTunnelHighAligned) instead of the loop's four locals (earlyHandoff,
//   earlyFrame, earlyRowBytes, earlyHeight), for CaptureAfterPublish;
// - a throw inside a route is caught here and its text handed back through *cc.error (the hub contains throws, and
//   a contained throw would otherwise fall back to the host formatter): the loop rethrows it, so the frame fails with
//   the same text exactly as before.
// Returns false only for the host formatter's route: the loop then runs Bill's formatter block unchanged.
// Conversion thread, no queue lock (formatterMutex inside the Dolby Vision analyse, as before).
bool LibplaceboVideoRenderer::Impl::CaptureConvert(RendererExtension::ConvertContext& cc)
{
	if (!cc.frame || !cc.state || !cc.payload || !cc.hostObject || !cc.error)
		return false;
	LibplaceboVideoRenderer* const host = static_cast<LibplaceboVideoRenderer*>(cc.hostObject);
	VideoFrame& frame = *const_cast<VideoFrame*>(cc.frame);   // the loop's own copy (the AddRef / copy below)
	VideoStateComPtr& state = *static_cast<VideoStateComPtr*>(const_cast<void*>(cc.state));   // the loop's local
	std::shared_ptr<QueuedFrame::ConvertedPayload>& converted = *static_cast<std::shared_ptr<QueuedFrame::ConvertedPayload>*>(cc.payload);
	const VideoConversionOverride m_videoConversionOverride = host->m_videoConversionOverride;   // the old expressions' name
	// capture_path: gpu (owner 2026-10-13): V210 / UYVY / HDYC go on raw
	// (the render unpacks them on the GPU); anything else, an override,
	// or a failed unpack earlier this session: the CPU formatter.
	// native_rgb_ingest: R12B / R12L / r210 go on raw (native RGB in the
	// render); the contract is the CPU formatter's (the unpack's luma
	// equals its Y plane).
	// Never on the Dolby Vision tunnel: its r210 words carry packed
	// 12-bit IPT and the DM packet, not RGB (the render excludes it too,
	// so a raw RGB payload there had no metadata and showed black).
	// dv_tunnel_gpu_unpack: the DV formatter finds and checks the DM
	// packet (its pixels only); the picture goes on raw and the render
	// unpacks it on the GPU. Off, an override or a failed unpack this
	// session: the CPU unpack.
	// libplacebo's native upload (ARGB / BGRA with native_rgb_ingest off):
	// no conversion. The frame is marked prepared with an empty payload
	// (the queue waits for one now that these encodings have a
	// formatter; the native upload reads the frame itself).
	Vpv::Capture::RouteFlags flags;
	flags.rgbWanted = rgbGpuWanted.load(std::memory_order_acquire);
	flags.rgbFailed = rgbGpuFailed.load(std::memory_order_acquire);
	flags.captureWanted = captureGpuWanted.load(std::memory_order_acquire);
	flags.captureFailed = captureGpuFailed.load(std::memory_order_acquire);
	flags.dvWanted = dvGpuWanted.load(std::memory_order_acquire);
	flags.dvFailed = dvGpuFailed.load(std::memory_order_acquire);
	const Vpv::Capture::ConvertRoute route = Vpv::Capture::ChooseRoute(Vpv::Capture::FactsOf(*state, m_videoConversionOverride,
		IsNativeRgbUpload(state->videoFrameEncoding, m_videoConversionOverride, state->dolbyVisionTunnel), flags));
	// Original pathway runs Bill's a591ad3b5 CRGBDolbyVisionTunnelFormatter untouched.
	if (pipelineSlots.OriginalPathway() && state->dolbyVisionTunnel)
		return false;
	// W23-DV-H2: 12-bit RGB (R12B/R12L) can never carry an HDMI 8-bit RGB DV tunnel. Bypass VpvDvTunnelSession
	// so it never throws std::runtime_error into RENDERSTATE_FAILED; present black cleanly with !dolby.valid.
	if (state->dolbyVisionTunnel &&
		(state->videoFrameEncoding == VideoFrameEncoding::R12B || state->videoFrameEncoding == VideoFrameEncoding::R12L))
	{
		converted = host->AcquireConversionPayload();
		converted->pixels.clear();
		converted->contract = {};
		converted->dolby = {};
		converted->dolby.valid = false;
		converted->dolby.requiresBlackFrame = true;
		return true;
	}
	const bool vpDvCpu = route == Vpv::Capture::ConvertRoute::CpuFormatter &&
		state->dolbyVisionTunnel && !pipelineSlots.OriginalPathway();
	if (route == Vpv::Capture::ConvertRoute::CpuFormatter && !vpDvCpu)
		return false;
	try
	{
			const bool rgbRaw = route == Vpv::Capture::ConvertRoute::RawRgb;
			// The raw frame held for the render's GPU unpack (capture_path gpu,
			// native_rgb_ingest, dv_tunnel_gpu_unpack).
			// The capture data goes in the payload's R18 slot: the caller assigns `capture` to raw->extension before the payload is
			// published (and never after).
			auto makeRaw = [&](std::shared_ptr<Vpv::Capture::PayloadExtension>& capture)
			{
				auto raw = std::make_shared<QueuedFrame::ConvertedPayload>();
				capture = std::make_shared<Vpv::Capture::PayloadExtension>();
				frame.SourceBufferAddRef();   // released with the payload
				// Capture buffers held by raw payloads (owner 2026-10-15): the most
				// at once is logged when it rises, to check against the card's pool.
				const int held = ++*rawBuffersHeld;
				int peak = rawBuffersPeak.load(std::memory_order_relaxed);
				while (held > peak && !rawBuffersPeak.compare_exchange_weak(peak, held))
				{
				}
				if (held > peak)
					DebugLog::Log("Capture raw route: up to %d capture buffers held at once (queue, next / ahead frames)", held);
				std::shared_ptr<std::atomic<int>> heldCounter = rawBuffersHeld;
				capture->rawFrame = std::shared_ptr<VideoFrame>(new VideoFrame(frame), [heldCounter](VideoFrame* f)
				{
					f->SourceBufferRelease();
					delete f;
					--*heldCounter;
				});
				capture->rawRowBytes = static_cast<size_t>(state->BytesPerRow());
				capture->rawBytes = static_cast<size_t>(state->BytesPerFrame());
				capture->rawEncoding = state->videoFrameEncoding;
				// capture_upload: early - the upload runs after the payload is
				// published (EarlyUploadHandoff::RunUpload, CaptureAfterPublish); the frame is
				// held here so the upload can read it.
				if (EarlyActive() && earlyUpload->IsOpen() && state->displayMode)
				{
					capture->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
					capture->earlyHeight = static_cast<int>(state->displayMode->FrameHeight());
				}
				return raw;
			};
			if (route == Vpv::Capture::ConvertRoute::NativeRgbEmpty)
			{
				converted = std::make_shared<QueuedFrame::ConvertedPayload>();
				converted->contract.sampleRange = VideoFrameSampleRange::FULL;
				converted->contract.colorDepth = 8;
				converted->contract.bitShift = 0;
			}
			else if (route == Vpv::Capture::ConvertRoute::RawRgb || route == Vpv::Capture::ConvertRoute::RawCapture)
			{
				std::shared_ptr<Vpv::Capture::PayloadExtension> capture;
				auto raw = makeRaw(capture);
				if (rgbRaw)
				{
					raw->contract.sampleRange = GpuRgbUnpack::FullRange(state->videoFrameEncoding) ?
						VideoFrameSampleRange::FULL : VideoFrameSampleRange::LIMITED;
					raw->contract.colorDepth = 10;
					raw->contract.bitShift = 6;
				}
				else
					raw->contract = GpuCaptureUnpack::Contract(state->videoFrameEncoding);
				capture->rawFullRange = Vpv::Capture::ResolveRawFullRange(raw->contract.sampleRange == VideoFrameSampleRange::FULL,
					vpv.capture.sourceRangeOverride.load(std::memory_order_acquire));
				capture->rawBt2020 = state->colorspace == ColorSpace::BT_2020;
				raw->extension = std::move(capture);
				converted = raw;
			}
			else if (vpDvCpu)   // OQ1(a): VP-V DV reader CPU unpack (Original took Bill's formatter above)
			{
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
				converted = host->AcquireConversionPayload();
				bool hasFidelity = false;
				const VpvDvTunnelSession::FormatOutcome out =
					dvUnpack.Tunnel().FormatFrame(formatterMutex, state, frame, converted->pixels, &hasFidelity, frameGeneration);
				converted->contract = out.contract;
				converted->dolby = out.dolby;   // R2-FIX-DVFID L2: the DV-FID sidecar only while a switch is on (default: the base's slot)
				if (hasFidelity)
				{
					auto cap = std::make_shared<Vpv::Capture::PayloadExtension>();
					cap->hasDvFidelity = true;
					cap->dvFidelity = out.dolbyFidelity;
					converted->extension = std::move(cap);
				}
			}
			else   // ConvertRoute::DvAnalyse
			{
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
				bool hasFidelity = false;
				const VpvDvTunnelSession::AnalyzeOutcome out =
					dvUnpack.Tunnel().AnalyzeFrame(formatterMutex, state, frame, &hasFidelity, frameGeneration);
				if (out.result == VpvDolbyVisionTunnelFormatter::FrameResult::PICTURE)
				{
					std::shared_ptr<Vpv::Capture::PayloadExtension> capture;
					auto raw = makeRaw(capture);
					capture->dvTunnelRaw = true;
					capture->dvTunnelHighAligned = out.highAligned;
					capture->hasDvFidelity = hasFidelity;
					if (hasFidelity)
						capture->dvFidelity = out.dolbyFidelity;   // R2-FIX-DVFID L2
					capture->rawFullRange = out.contract.sampleRange == VideoFrameSampleRange::FULL;
					capture->rawBt2020 = true;
					raw->extension = std::move(capture);
					converted = raw;
				}
				else
				{
					// No lock / no valid DM: the CPU path's zero planes (the render
					// presents black or the SDR RGB passthrough; never these bytes).
					converted = host->AcquireConversionPayload();
					converted->pixels.assign(static_cast<size_t>(out.byteCount), 0);
				}
				converted->contract = out.contract;
				converted->dolby = out.dolby;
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
// the render takes the slot (or abandons it and uploads itself). Moved verbatim from ConversionLoop; the loop's
// four locals are the payload's R18 slot now. Conversion thread, no lock (the hand-off's own mutex), as before.
void LibplaceboVideoRenderer::Impl::CaptureAfterPublish(RendererExtension::PublishView& pv)
{
	const Vpv::Capture::PayloadExtension* published = Vpv::Capture::EarlyUploadDue(pv.extension);
	if (!published)
		return;
	const std::shared_ptr<EarlyUploadHandoff>& earlyHandoff = published->earlyHandoff;
	const std::shared_ptr<VideoFrame>& earlyFrame = published->rawFrame;   // the held raw frame is the early frame
	const size_t earlyRowBytes = published->rawRowBytes;
	const int earlyHeight = published->earlyHeight;
		earlyHandoff->RunUpload([&] { return EarlyActive() && earlyUpload->IsOpen() ?
			std::shared_ptr<void>(earlyUpload->Upload(earlyFrame->GetData(), earlyRowBytes, earlyHeight)) : std::shared_ptr<void>(); });
}

// Items a and b (P10-4a): the early upload (EarlyRequested, EarlyActive, SyncEarlyUpload, EarlyTexture,
// BookUploadTimers) and the unpack of raw payloads (UnpackRgbPayload, UnpackDolbyVisionOnCpu, UnpackDolbyVisionPayload,
// UnpackRawPayload), moved VERBATIM out of the Impl struct (one indentation level less; default arguments stay on the
// declarations in the Impl). The data members they use and the EarlyTake type stay in the Impl until the R18 / LVRH
// step. Callers are unchanged: the render upload branches (item g, still in the renderer) and P5a's de-judder
// next / ahead upload (UnpackRawPayload with sessionFallback false; VectorEngineEstimate.inl). Threads as before:
// render thread (renderMutex) for all; EarlyRequested / EarlyActive also on the conversion thread (atomics only).

bool LibplaceboVideoRenderer::Impl::EarlyRequested() const
{
	return EarlyUploadPolicy::Requested(earlyWanted.load(std::memory_order_acquire) ? EarlyUploadPolicy::Mode::Early :
		earlyAuto.load(std::memory_order_acquire) ? EarlyUploadPolicy::Mode::Auto : EarlyUploadPolicy::Mode::Render,
		earlyEfficiency.load(std::memory_order_acquire), lowLatencyQueueActive.load(std::memory_order_acquire));
}

bool LibplaceboVideoRenderer::Impl::EarlyActive() const
{
	return EarlyRequested() && !earlyGuardBlocked.load(std::memory_order_acquire);
}

void Vpv::HostAccess::ImplFn::SyncEarlyUpload(LibplaceboVideoRenderer::Impl& self, size_t frameBytes)
{
	const bool requested = self.EarlyRequested() && self.d3d11;
	if (!requested)
	{
		if (self.earlyUpload->IsOpen())
		{
			self.earlyUpload->Close();
			DebugLog::Log("Early upload: off (%llu frames read early, %llu took the render upload (%llu before the early upload started), %llu waited for a running upload)",
				static_cast<unsigned long long>(self.earlyUsed), static_cast<unsigned long long>(self.earlyFallback),
				static_cast<unsigned long long>(self.earlyLate), static_cast<unsigned long long>(self.earlyWaited));
		}
		self.earlyOpenFailed = false;
		self.earlyGuardChecked = false;
		self.earlyGuardBlocked.store(false, std::memory_order_release);
		self.SyncFallback(FallbackCatalog::EarlyUpload(false, false, std::string()));
		self.earlyRenderUploads = FallbackCatalog::EarlyUploadRenderUploads();
		self.SyncFallback(self.earlyRenderUploads.last);
		return;
	}
	self.SyncFallback(self.earlyRenderUploads.Current(GetTickCount64()));   // ages out with no eligible payloads
	if (self.earlyUpload->IsOpen())
		return;
	const SteadyClock::time_point now = SteadyClock::now();
	if (self.earlyGuardChecked && now - self.earlyGuardCheckedAt < std::chrono::seconds(5))
		return;
	self.earlyGuardChecked = true;
	self.earlyGuardCheckedAt = now;
	// Frames in flight (queue, de-judder next / ahead, the one being
	// filled, a cadence repeat) plus a margin of 3 (owner 2026-10-15);
	// capped at 1 GB and a quarter of the card's memory. The queue part
	// follows the queue target (hunt 2 13-timing L4).
	const int slots = AlphaQueuePolicy::EarlyUploadSlots(self.earlyUploadQueueTarget.load(std::memory_order_acquire));
	EarlyUploadPolicy::Input guard;
	guard.mode = self.earlyWanted.load(std::memory_order_acquire) ? EarlyUploadPolicy::Mode::Early : EarlyUploadPolicy::Mode::Auto;
	guard.device = self.d3d11 && self.d3d11->device;
	guard.slots = slots;
	guard.frameBytes = frameBytes;
	uint64_t usage = 0, budget = 0;
	if (VpvImpl::QueryMotionEngineBudget(self, usage, budget))
	{
		guard.usageBytes = usage;
		guard.budgetBytes = budget;
	}
	guard.openFailed = self.earlyOpenFailed;
	guard.guard = self.earlyEfficiency.load(std::memory_order_acquire);
	const EarlyUploadPolicy::Decision decision = EarlyUploadPolicy::Decide(guard);
	if (decision.reason == EarlyUploadPolicy::Reason::FrameSizeUnknown)
	{
		self.earlyGuardChecked = false;   // not known yet: decide on the next raw frame (no pool, no entry)
		return;
	}
	self.earlyGuardBlocked.store(!decision.early, std::memory_order_release);
	if (!decision.early)
	{
		const std::string why = decision.FallbackReason();
		if (!why.empty())
			self.SyncFallback(FallbackCatalog::EarlyUpload(true, false, why));
		return;
	}
	if (self.earlyUpload->Open(self.d3d11->device, self.d3d11->gpu, slots))
	{
		DebugLog::Log("Early upload: on (%d slots, up to %zu MB; frames uploaded as they arrive on a second device)", slots,
			self.earlyUpload->CapBytes() >> 20);
		self.SyncFallback(FallbackCatalog::EarlyUpload(true, true, std::string()));
	}
	else
	{
		self.earlyOpenFailed = true;
		self.earlyGuardBlocked.store(true, std::memory_order_release);
		DebugLog::Log("Early upload: not available (%s); the render upload", self.earlyUpload->LastError().c_str());
		self.SyncFallback(FallbackCatalog::EarlyUpload(true, false, self.earlyUpload->LastError()));
	}
}

pl_tex Vpv::HostAccess::ImplFn::EarlyTexture(LibplaceboVideoRenderer::Impl& self, const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& payload, EarlyUpload::Slot*& slot, LibplaceboVideoRenderer::Impl::EarlyTake* take)
{
	const Vpv::Capture::PayloadExtension* const capture = Vpv::Capture::CaptureOf(payload);
	std::shared_ptr<void> handle = capture ? capture->early : std::shared_ptr<void>();
	EarlyUploadHandoff::Outcome outcome = EarlyUploadHandoff::Outcome::NoSlot;
	bool first = false;
	const double takeStart = PassTimerHook::Hook::NowMs();
	if (!handle && capture && capture->earlyHandoff)
		handle = capture->earlyHandoff->Take(&outcome, &first);   // the slot stays alive through the handoff the payload holds
	const bool waited = outcome == EarlyUploadHandoff::Outcome::WaitedThenEarly || outcome == EarlyUploadHandoff::Outcome::WaitedThenNone;
	slot = handle ? static_cast<EarlyUpload::Slot*>(handle.get()) : nullptr;
	pl_tex tex = slot && self.earlyUpload->IsOpen() ? self.earlyUpload->Acquire(*slot) : nullptr;
	if (!tex)
		slot = nullptr;
	++(tex ? self.earlyUsed : self.earlyFallback);
	const bool late = outcome == EarlyUploadHandoff::Outcome::Late;   // once per payload (Pending -> Abandoned)
	self.earlyLate += late ? 1 : 0;
	self.earlyWaited += waited ? 1 : 0;
	if (first)   // once per early-eligible payload: the visible share of render uploads
		self.SyncFallback(self.earlyRenderUploads.Note(GetTickCount64(), late, !tex && !late, waited));
	if (take)
	{
		take->late = late || outcome == EarlyUploadHandoff::Outcome::AbandonedAgain;
		take->waitedMs = waited ? PassTimerHook::Hook::NowMs() - takeStart : 0.0;
	}
	return tex;
}

void Vpv::HostAccess::ImplFn::BookUploadTimers(LibplaceboVideoRenderer::Impl& self, pl_tex early, const LibplaceboVideoRenderer::Impl::EarlyTake& take, double startMs)
{
	if (take.waitedMs > 0.0)
		self.passTimerHook.AddCpu("upload: waited for the conversion-thread upload", PassTimers::Kind::CpuWait, take.waitedMs);
	self.passTimerHook.AddCpu(early ? "upload: unpack submit (early slot)" : take.late ?
		"upload: CPU copy + unpack submit (render thread, early upload not started)" : "upload: CPU copy + unpack submit (render thread)",
		PassTimers::Kind::CpuWork, PassTimerHook::Hook::NowMs() - startMs - take.waitedMs);
}

bool LibplaceboVideoRenderer::Impl::UnpackRgbPayload(const QueuedFrame::ConvertedPayload& payload, int width, int height, bool bt2020, pl_tex& rgb, pl_tex& luma)
{
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !d3d11)
		return false;
	if (!rgbUnpack)
		rgbUnpack = std::make_unique<GpuRgbUnpack>(log, d3d11->gpu);
	VpvImpl::SyncEarlyUpload(*this, raw->rawBytes);
	EarlyUpload::Slot* slot = nullptr;
	const double uploadCpuStart = PassTimerHook::Hook::NowMs();   // efficiency timers T4
	EarlyTake take;
	const pl_tex early = VpvImpl::EarlyTexture(*this, payload, slot, &take);
	bool unpacked = rgbUnpack->Unpack(raw->rawEncoding, bt2020, raw->rawFrame->GetData(), raw->rawRowBytes, width, height,
		rgb, luma, false, early);
	if (slot)
		earlyUpload->Used(*slot);
	VpvImpl::BookUploadTimers(*this, early, take, uploadCpuStart);
	if (!unpacked && early)
		unpacked = rgbUnpack->Unpack(raw->rawEncoding, bt2020, raw->rawFrame->GetData(), raw->rawRowBytes, width, height, rgb, luma);
	if (unpacked)
	{
		if (!rgbGpuLogged)
		{
			const VideoFrameEncoding e = raw->rawEncoding;
			DebugLog::Log("Native RGB ingest: %s unpacked on the GPU to RGB 4:4:4 (%dx%d, no CPU conversion)",
				e == VideoFrameEncoding::R210 ? "r210" : e == VideoFrameEncoding::R12B ? "R12B" :
				e == VideoFrameEncoding::R12L ? "R12L" : e == VideoFrameEncoding::R10b ? "R10b" :
				e == VideoFrameEncoding::R10l ? "R10l" : e == VideoFrameEncoding::ARGB_8BIT ? "ARGB" : "BGRA", width, height);
			rgbGpuLogged = true;
		}
		return true;
	}
	if (!rgbGpuFailed.exchange(true))
	{
		DebugLog::Log("Native RGB ingest: the GPU unpack failed (%s); the CPU conversion for the rest of the session",
			rgbUnpack->Error().c_str());
		EngageFallback("native RGB GPU unpack", "CPU conversion to 10-bit 4:2:0 for the session: " + rgbUnpack->Error());
	}
	return false;
}

bool LibplaceboVideoRenderer::Impl::UnpackDolbyVisionOnCpu(const QueuedFrame::ConvertedPayload& payload, int width, int height, std::vector<BYTE>& pixels)
{
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !raw->dvTunnelRaw || width <= 0 || height <= 0 ||
		raw->rawRowBytes < static_cast<size_t>(width) * 4 ||
		raw->rawBytes < raw->rawRowBytes * static_cast<size_t>(height))
		return false;
	return dvUnpack.Tunnel().UnpackPicture(formatterMutex, raw->rawFrame->GetData(), raw->rawEncoding,
		raw->rawRowBytes, width, height, raw->dvTunnelHighAligned, pixels);
}

bool Vpv::HostAccess::ImplFn::UnpackDolbyVisionPayload(LibplaceboVideoRenderer::Impl& self, const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& payload, int width, int height, pl_tex (&planes)[2],
	bool sessionFallback)
{
	// After a failure this session the payloads still in flight go straight
	// to the CPU fallback (no GPU retry per frame, no burst of late frames).
	if (self.dvGpuFailed.load(std::memory_order_acquire))
		return false;
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);   // the callers pass a raw DV payload
	if (!raw)
		return false;
	GpuDolbyVisionTunnelUnpack& unpack = self.dvUnpack.Unpacker(self.log, self.d3d11->gpu);
	VpvImpl::SyncEarlyUpload(self, raw->rawBytes);
	EarlyUpload::Slot* slot = nullptr;
	const double uploadCpuStart = PassTimerHook::Hook::NowMs();   // efficiency timers T4
	LibplaceboVideoRenderer::Impl::EarlyTake take;
	const pl_tex early = VpvImpl::EarlyTexture(self, payload, slot, &take);
	bool unpacked = unpack.Unpack(raw->rawEncoding, raw->rawFrame->GetData(), raw->rawRowBytes, width, height,
		raw->dvTunnelHighAligned, planes, early);
	if (slot)
		self.earlyUpload->Used(*slot);
	VpvImpl::BookUploadTimers(self, early, take, uploadCpuStart);
	if (!unpacked && early)   // the early texture refused: the frame itself
		unpacked = unpack.Unpack(raw->rawEncoding, raw->rawFrame->GetData(), raw->rawRowBytes, width, height,
			raw->dvTunnelHighAligned, planes);
	return self.dvUnpack.Finish(unpacked, width, height, raw->dvTunnelHighAligned, sessionFallback, self.dvGpuFailed,
		[&self](const char* id, const std::string& reason) { self.EngageFallback(id, reason); });
}

bool LibplaceboVideoRenderer::Impl::UnpackRawPayload(const QueuedFrame::ConvertedPayload& payload, int width, int height, pl_tex (&planes)[2],
	bool sessionFallback)
{
	const Vpv::Capture::PayloadExtension* const raw = Vpv::Capture::RawOf(payload);
	if (!raw || !d3d11)
		return false;
	if (raw->dvTunnelRaw)
		return VpvImpl::UnpackDolbyVisionPayload(*this, payload, width, height, planes, sessionFallback);
	if (!captureUnpack)
		captureUnpack = std::make_unique<GpuCaptureUnpack>(log, d3d11->gpu);
	VpvImpl::SyncEarlyUpload(*this, raw->rawBytes);
	EarlyUpload::Slot* slot = nullptr;
	const double uploadCpuStart = PassTimerHook::Hook::NowMs();   // efficiency timers T4
	EarlyTake take;
	const pl_tex early = VpvImpl::EarlyTexture(*this, payload, slot, &take);
	bool unpacked = captureUnpack->Unpack(raw->rawEncoding, raw->rawFrame->GetData(), raw->rawRowBytes, width, height,
		planes, early);
	if (slot)
		earlyUpload->Used(*slot);
	VpvImpl::BookUploadTimers(*this, early, take, uploadCpuStart);
	if (!unpacked && early)   // the early texture refused: the frame itself
		unpacked = captureUnpack->Unpack(raw->rawEncoding, raw->rawFrame->GetData(), raw->rawRowBytes, width, height, planes);
	if (unpacked)
	{
		if (!captureGpuLogged)
		{
			DebugLog::Log("Capture path gpu: %s unpacked on the GPU (%dx%d, no CPU conversion)",
				raw->rawEncoding == VideoFrameEncoding::V210 ? "V210" : "UYVY/HDYC", width, height);
			captureGpuLogged = true;
		}
		return true;
	}
	// The de-judder's next / ahead frame: that frame only (the de-judder
	// holds once); the picture's own frames decide the session.
	if (!sessionFallback)
	{
		DebugLog::Log("Capture path gpu: a de-judder frame's GPU unpack failed (%s); that frame skipped",
			captureUnpack->Error().c_str());
		return false;
	}
	if (!captureGpuFailed.exchange(true))
	{
		DebugLog::Log("Capture path gpu: the GPU unpack failed (%s); the CPU formatters for the rest of the session",
			captureUnpack->Error().c_str());
		// F-3 (m2-dv findings): the CPU formatters keep P210 4:2:2 for V210 / UYVY / HDYC unless the
		// P010 conversion is forced, so the entry no longer claims 4:2:0.
		EngageFallback("capture GPU unpack", "CPU formatters for the session: " + captureUnpack->Error());
	}
	return false;
}

