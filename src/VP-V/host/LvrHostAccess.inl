// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC slice 12 step 12.2 / series A (refs/112 P2: ONE host include in place of the per-module .inl lines): the out-of-line
// bodies and forwarding-only Vpv::HostAccess adapters of LibplaceboVideoRenderer::Impl, right after the Impl struct.
// Included exactly once, by one `// VPV-HOOK` line; no other translation unit may include it.
struct Vpv::HostAccess::ImplFn
{
	static void SyncEarlyUpload(LibplaceboVideoRenderer::Impl& self, size_t frameBytes);
	static pl_tex EarlyTexture(LibplaceboVideoRenderer::Impl& self, const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& payload, EarlyUpload::Slot*& slot, LibplaceboVideoRenderer::Impl::EarlyTake* take = nullptr);
	static void BookUploadTimers(LibplaceboVideoRenderer::Impl& self, pl_tex early, const LibplaceboVideoRenderer::Impl::EarlyTake& take, double startMs);
	static bool UnpackDolbyVisionPayload(LibplaceboVideoRenderer::Impl& self, const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload& payload, int width, int height, pl_tex (&planes)[2], bool sessionFallback);
	static void DrainEntranceBeforeRender(LibplaceboVideoRenderer::Impl& self);
	static bool EntranceOncePhasePicture(LibplaceboVideoRenderer::Impl& self, const pl_frame& source, uint64_t sequence, uint64_t nextSequence, const pl_frame* image, pl_frame& frame, const EntranceSegment::OwnedEntrance** heldA = nullptr);
	static bool EntranceOnceExtra(LibplaceboVideoRenderer::Impl& self, const pl_frame& image, uint64_t sequence, uint64_t nextSequence, bool interpolating, const ::Dejudder::Planes& a, ::Dejudder::Planes& processedA, ::Dejudder::Planes& processedB, const pl_frame*& processedFrame);
	static bool RenderCrossfadeMix(LibplaceboVideoRenderer::Impl& self, const pl_frame& from, const pl_frame& to, const pl_frame& destination, const pl_render_params& parameters, const pl_color_space* historyColor, double weight);
	static bool RunVpPhaseInterpolation(LibplaceboVideoRenderer::Impl& self);
	static bool VpTimelineWanted(const LibplaceboVideoRenderer::Impl& self);
	static bool VpPhaseDrawn(const LibplaceboVideoRenderer::Impl& self, const pl_frame& image);
	static void LogVpTimeline(LibplaceboVideoRenderer::Impl& self, const char* what);
	static void WarmIdleMotionEngine(LibplaceboVideoRenderer::Impl& self, const VideoFrameFormatterOutputContract& contract, bool lossless422, bool nativeRgb);
	static void PollMotionEngineBudget(LibplaceboVideoRenderer::Impl& self, int width, int height, bool engineHeld);
	static bool QueryMotionEngineBudget(LibplaceboVideoRenderer::Impl& self, uint64_t& usage, uint64_t& budget);
	static void LogInterpolationDecision(LibplaceboVideoRenderer::Impl& self, const InterpolationPolicy::Input& in);
	static void LogDejudderAhead(LibplaceboVideoRenderer::Impl& self);
	static bool UploadDejudderPlanes(LibplaceboVideoRenderer::Impl& self, const std::shared_ptr<const LibplaceboVideoRenderer::QueuedFrame::ConvertedPayload>& payloadPtr, pl_tex (&dst)[2], LibplaceboVideoRenderer::Impl::DejudderPlaneUpload* upload = nullptr, uint64_t sequence = 0);
	static bool EstimateAhead(LibplaceboVideoRenderer::Impl& self, uint64_t sourceSequence, uint64_t nextSourceSequence, bool renderedPath, Vpv::Dejudder::FrameGpuTimingScope* timing = nullptr, bool forEntranceOnce = false);
};
using VpvImpl = Vpv::HostAccess::ImplFn;
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>   // Package C 5: compiled in MotionHostHelpers.cpp
#include <VP-V/modules/motion/estimation/VectorEngineEstimate.inl>   // P5a-5: the estimate and the engine keeper (Impl members)
#include <VP-V/modules/motion/consumers/DejudderPolicyRunner.inl>   // M2 P5b-3: the de-judder policy (Impl members)
#include <VP-V/modules/motion/consumers/PhaseTimeline.inl>   // M2 P5b-4: phase picture, timeline helpers, status, release (Impl members)
#include <VP-V/modules/input/capture/CaptureImpl.inl>   // P10: the capture code (Impl members)
#include <VP-V/modules/drive/led_compensation/LedSdrLiftMethods.h>   // P11a-d: compiled in LedSdrLiftMethods.cpp (before CoreSegments.inl)
#include <VP-V/segments/CoreSegments.inl>   // P4-2: UpdatePipelineSlots, OrderFrameSlotHooks (Impl members)
#include <VP-V/segments/EntranceHostMembers.inl>   // P4-5: the entrance host B3 helpers, RenderCrossfadeMix, DrainEntranceBeforeRender (Impl members)
#include <VP-V/segments/EntrancePlanner.inl>   // P4 e: the entrance planner (Impl member)
#include <VP-V/modules/motion/consumers/IntentMotionMethods.h>   // P11a-f: compiled in IntentMotionMethods.cpp
#include <VP-V/modules/drive/led_compensation/LedIntentMethods.h>   // P11a-f: compiled in LedIntentMethods.cpp
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>   // Package C 4: compiled in PresentationHostHelpers.cpp
#include <VP-V/modules/control/skeleton/RendererHostHelpers.h>   // Package C 6: compiled in RendererHostHelpers.cpp

void LibplaceboVideoRenderer::Impl::ConfigureIntentInterpreter() { if (pipelineSlots.OriginalPathway()) return; ConfigureIntentMotion(); ConfigureIntentAmbient(); }
void LibplaceboVideoRenderer::Impl::ConfigureIntentAmbient() { Vpv::LedIntent::ConfigureAmbient(vpv.led.intent, activeSettings, dvStage.AppearanceDecision().active); }
double LibplaceboVideoRenderer::Impl::IntentTargetBlackNits(uint64_t sourceSequence) { return Vpv::LedIntent::TargetBlackNits(vpv.led.intent, vpv.motion.intent, sdrBlackNits, sourceSequence); }
void LibplaceboVideoRenderer::Impl::EvaluateIntentBlackDisplay(const SceneDescriptor& scene, const DisplayProfile& display) { Vpv::LedIntent::EvaluateBlackDisplay(vpv.led.intent, vpv.motion.intent, activeSettings, sdrBlackNits, dynamicDrive, scene, display); }

double LibplaceboVideoRenderer::Impl::RenderAheadNow() { return Vpv::PresentationHost::RenderAheadNow(); }
void LibplaceboVideoRenderer::Impl::RenderAheadBreak() { Vpv::PresentationHost::RenderAheadBreak(renderAheadPresenter); }
void LibplaceboVideoRenderer::Impl::ResetRenderAheadGate(const char* why) { Vpv::PresentationHost::ResetRenderAheadGate(renderAheadPresenter, why); }
double LibplaceboVideoRenderer::Impl::OpenLoopGridVsync(double displayHz, double now, double qpcFrequency) { return Vpv::PresentationHost::OpenLoopGridVsync(displayHz, now, qpcFrequency, &DwmCompositionTiming); }
void LibplaceboVideoRenderer::Impl::ResolveRenderAheadTimers() { Vpv::PresentationHost::ResolveRenderAheadTimers(renderAheadPresenter, renderAheadTimersReady, renderTimingContext.p, renderAheadExtraTimer, renderAheadEstimateTimer, dejudderExtras.dejudderExtraStats.ditherLastExternal); }
int LibplaceboVideoRenderer::Impl::UpdateRenderAheadGate(double now, double sourcePeriod, double displayPeriod, bool late, int maxExtras) { return Vpv::PresentationHost::UpdateRenderAheadGate(renderAheadPresenter, now, sourcePeriod, displayPeriod, late, maxExtras, activeSettings.renderAheadUtilisation, vpOwnedSwapchain != nullptr, activeSettings.ditherVectorsOwn && DitherVectorsSupported(), dejudderExtras.dejudderExtraStats.ditherMsOwn, dejudderExtras.dejudderExtraStats.ditherMsExternal); }
UINT LibplaceboVideoRenderer::Impl::DejudderExtrasBetween(UINT from, UINT to) const { return Vpv::PresentationHost::DejudderExtrasBetween(dejudderExtras, from, to); }
void LibplaceboVideoRenderer::Impl::AdjustSampleForDejudderExtras(AlphaDxgiPresentationSample& sample, IDXGISwapChain* native) const { Vpv::PresentationHost::AdjustSampleForDejudderExtras(dejudderExtras, sample, native); }
double LibplaceboVideoRenderer::Impl::RenderAheadChainRatio() const { return Vpv::PresentationHost::RenderAheadChainRatio(dejudderSourceHz, renderLoadDisplayRefreshHz.load(std::memory_order_acquire)); }
uint64_t LibplaceboVideoRenderer::Impl::DisplayLutSignature() const { return Vpv::PresentationHost::DisplayLutSignature(calibrationHost.Reload().ObservedBytes(), calibrationHost.Reload().ObservedWriteTime(), displayLutParsed, displayLut != nullptr); }

OpenLoopDisplayRate::Choice LibplaceboVideoRenderer::Impl::SelectDejudderDisplayRate()
{
	Vpv::PresentationHost::DisplayRateHost h{ RenderAheadActive(), activeSettings.queueTimingFixes, dejudderExtras.dejudderHeldNoDisplayRate,
		videoHwnd, swapchain, presentationTelemetry, renderLoadDisplayRefreshHz, openLoopCandidatesTick, openLoopCadenceTick,
		openLoopDisplayConfigHz, openLoopModeIntegerHz, openLoopCadence, openLoopGridRate, openLoopGridRateLogged, dejudderDisplayRateLogged,
		&MonitorDisplayConfigHz, &MonitorRefreshHz, &DwmCompositionTiming, [this](const FallbackCatalog::Decision& d) { SyncFallback(d); } };
	return Vpv::PresentationHost::SelectDejudderDisplayRate(h);
}

void LibplaceboVideoRenderer::Impl::UpdateRenderAheadBudget(double captureRateHz)
{
	Vpv::PresentationHost::BudgetHost h{ activeSettings.renderAhead, activeSettings.renderAheadQueueCredit, renderAheadBudgetVeto, renderAheadBudgetCredit,
		renderLoadDisplayRefreshHz, earlyUploadQueueTarget, presentationTelemetry, renderAheadPresenter,
		[this](const char* id, const std::string& reason) { EngageFallback(id, reason); }, [this](const char* id) { ReleaseFallback(id); } };
	Vpv::PresentationHost::UpdateRenderAheadBudget(h, captureRateHz);
}

void LibplaceboVideoRenderer::Impl::CheckRenderAheadChainDepthLocked()
{
	Vpv::PresentationHost::ChainDepthHost h{ activeSettings.renderAhead, RenderAheadActive(), vpOwnedSwapchain != nullptr, swapchainBlit, swapchain != nullptr,
		lowLatencyQueueActive.load(std::memory_order_acquire), RenderAheadChainRatio(), renderAheadChainWantedSince, renderAheadPresenter,
		[this]() { return RecreateSwapchain(swapchainBlit, suppressLimitedNegotiation, "render-ahead chain depth"); },
		[this]() { EnsureAutoLimitedFallback("render-ahead chain depth"); } };
	Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(h);
}

VpRepeatReuse::VpContext LibplaceboVideoRenderer::Impl::RepeatReuseContext(const pl_frame& image, const pl_frame& target)
{
	Vpv::PresentationHost::RepeatReuseHost h{ interpolating || VpvImpl::VpPhaseDrawn(*this, image), dejudderReason == DejudderPolicy::Reason::Active && dejudderExtrasAllowed,
		rebaseFade < 1.0, startupHoldBlack, temporalRenderer.Active(), smoothMotionEngine || temporalRenderer.Mixing(),
		frameHooks, dynamicDrive.MeasurementHookPointer(), &dejudderExtras.dejudderCache, d3d11 ? d3d11->gpu : nullptr,
		outputEncodingRepair.Get(), calibrationHost.Stage().Get(), extendedRangeHooks, adaptiveDownscale,
		rebaseFactor, rebaseFactorX, sourceRebase.Kernel(), DisplayLutSignature(), fallbacks.Heading(), pipelineSlots };
	return Vpv::PresentationHost::BuildRepeatReuseContext(h, image, target);
}

bool LibplaceboVideoRenderer::Impl::MotionVectorsRun() const { return Vpv::MotionHost::MotionVectorsRun(pipelineSlots); }
bool LibplaceboVideoRenderer::Impl::DitherVectorsSupported() const { return Vpv::MotionHost::DitherVectorsSupported(pipelineSlots); }
bool LibplaceboVideoRenderer::Impl::SameGeometry(const DejudderRendered::Geometry& a, const DejudderRendered::Geometry& b) { return Vpv::MotionHost::SameGeometry(a, b); }
float LibplaceboVideoRenderer::Impl::AdaptiveFallbackFramePeriod() const { return Vpv::MotionHost::AdaptiveFallbackFramePeriod(customHookRefreshHz); }
Dejudder::Settings LibplaceboVideoRenderer::Impl::RenderedWarpSettings(int outputHeight) const { return Vpv::MotionHost::RenderedWarpSettings(*dejudder, outputHeight); }
double LibplaceboVideoRenderer::Impl::SourceRateHz(const VideoState& state) const { return Vpv::MotionHost::SourceRateHz(pulldownFilmHz, state.displayMode ? state.displayMode->RefreshRateHz() : 0.0); }
void LibplaceboVideoRenderer::Impl::RequestMotionInvalidate(MotionValidity::Cause cause) { Vpv::MotionHost::RequestMotionInvalidate(motionValidity, frameAnalysis, cause); }
void LibplaceboVideoRenderer::Impl::ApplyResyncLibplaceboFlush(uint64_t sourceSequence) { Vpv::MotionHost::ApplyResyncLibplaceboFlush(resync, resyncDrive, renderer, activeSettings.pipelineOriginalPathway, resyncLibplaceboFlushes, sourceSequence, [this]() { temporalRenderer.Clear(); }); }

VectorDemand::Input LibplaceboVideoRenderer::Impl::VectorDemandInput(bool interlaced) const
{
	Vpv::MotionHost::VectorDemandHost h{ activeSettings, pipelineSlots, lowLatencyQueueActive.load(std::memory_order_acquire),
		queueAheadCapacity.load(std::memory_order_acquire), smoothMotionEngine, temporalRenderer.Active(), temporalRenderer.Mixing(),
		sigmaDeltaRanLast, DitherVectorsSupported(), adaptiveGrainMapWanted, EntranceOnce(),
		vpv.motion.intent.intentInterpreter && vpv.motion.intent.intentInterpreter->Active() };
	return Vpv::MotionHost::BuildVectorDemandInput(h, interlaced);
}

void LibplaceboVideoRenderer::Impl::ApplyMotionInvalidate()
{
	Vpv::MotionHost::MotionInvalidateHost h{ pipelineSlots.OriginalPathway(), resync, vectorEngine, dejudder, dejudderAhead,
		dejudderExtras, dejudderEstimatedSequence, dejudderEstimatedEpoch, dejudderLiveFieldFrom, motionEngineWarmPending,
		adaptiveDownscale, debander, detailPulse, textureRestore,
		[this]() { vectorEstimate.EndSnapshotLease(pipelineSlots.OriginalPathway()); },
		[this]() { ReleaseDejudder(); },
		[this]() { dejudderAheadPayload.reset(); dejudderAheadPayloadSequence = 0; } };
	Vpv::MotionHost::ApplyMotionInvalidate(h);
}

void LibplaceboVideoRenderer::Impl::UpdateDejudderEstimate(
	const std::shared_ptr<const QueuedFrame::ConvertedPayload>& next,
	const std::shared_ptr<const QueuedFrame::ConvertedPayload>& current,
	const VideoFrameFormatterOutputContract& contract,
	int width, int height, size_t rowBytes, int chromaHeight, bool lossless422,
	bool flipped, uint64_t sourceSequence, bool cadenceRepeat, bool nativeRgb, bool interlaced,
	double sourceHz, uint64_t nextSourceSequence)
{
	RunDejudderPolicy(DejudderEstimateCall{ next, current, contract, width, height, rowBytes, chromaHeight, lossless422,
		flipped, sourceSequence, cadenceRepeat, nativeRgb, interlaced, sourceHz, nextSourceSequence });
}

void LibplaceboVideoRenderer::Impl::BuildSigmaDeltaVectorsWithoutExtras(uint64_t sourceSequence, uint64_t nextSourceSequence)
{
	Vpv::MotionHost::DitherVectorsHost h{ this, log, d3d11, activeSettings, pipelineSlots, customHooks, vectorDemand, vectorEngine,
		motionValidity, dejudderExtras, dejudder, dejudderEstimatedEpoch, interpolating, vpTimelineActive,
		[this](uint64_t seq) { return DejudderLiveFieldFor(seq); },
		[this](const FallbackCatalog::Decision& d) { SyncFallback(d); } };
	Vpv::MotionHost::BuildSigmaDeltaVectorsWithoutExtras(h, sourceSequence, nextSourceSequence);
}

void LibplaceboVideoRenderer::Impl::EnsureRebaseDispatch() { Vpv::RendererHost::EnsureRebaseDispatch(rebaseDispatch, log, d3d11); }
void LibplaceboVideoRenderer::Impl::TagSlotHooks(size_t start, PipelineSlots::Id slot) { Vpv::RendererHost::TagSlotHooks(frameHooks, frameSlotHooks, start, slot); }
void LibplaceboVideoRenderer::Impl::EngageFallback(const char* id, const std::string& reason) { Vpv::RendererHost::EngageFallback(fallbacks, id, reason); }
void LibplaceboVideoRenderer::Impl::ReleaseFallback(const char* id) { Vpv::RendererHost::ReleaseFallback(fallbacks, id); }
void LibplaceboVideoRenderer::Impl::SyncFallback(const FallbackCatalog::Decision& decision) { Vpv::RendererHost::SyncFallback(fallbacks, decision); }
CustomHookChain::Loader LibplaceboVideoRenderer::Impl::GlslHookLoader() { return Vpv::RendererHost::BuildGlslHookLoader(d3d11, &ReadUserShader); }
void LibplaceboVideoRenderer::Impl::MaybeReloadDisplayLut() { Vpv::RendererHost::MaybeReloadDisplayLut(calibrationHost, displayLutPath, activeSettings.calibrationLutEnabled, [this]() { displayLutCache.Clear(); LoadDisplayLut(activeSettings, true); }); }
bool LibplaceboVideoRenderer::Impl::PresentCalibrationPattern() { return Vpv::RendererHost::PresentCalibrationPattern(calibrationHost, d3d11, vpOwnedSwapchain, swapchain, negotiatedSwapchainFormat, outputResourcesRetired, [this](ID3D11Texture2D* b, std::vector<uint32_t>& px, D3D11_TEXTURE2D_DESC& d, std::string& err) { return ReadR10Texture(b, px, d, err); }, fallbacks); }
bool LibplaceboVideoRenderer::Impl::IsSigmaDeltaRule(const ConfiguredShaderRule& rule) { return Vpv::RendererHost::IsSigmaDeltaRule(rule); }
std::vector<ConfiguredShaderRule> LibplaceboVideoRenderer::Impl::TemporalDitherSelection(const std::vector<ConfiguredShaderRule>& requested, const std::string& mode) { return Vpv::RendererHost::TemporalDitherSelection(requested, mode); }
NlsMaskMapping::Mapping LibplaceboVideoRenderer::Impl::KnownNlsMapping() const { return Vpv::RendererHost::KnownNlsMapping(nlsRule, FixedNlsParameters(nlsRule), nlsDecision.stretchRatio, nlsDecision.verticalWarp); }
void LibplaceboVideoRenderer::Impl::SetNlsSampling(const struct pl_hook* hook, bool catmull) { Vpv::RendererHost::SetNlsSampling(hook, catmull); }

void LibplaceboVideoRenderer::Impl::PublishCustomShaderStatus()
{
	Vpv::RendererHost::CustomShaderStatusHost h{ customHooks, lowLatencyQueueActive.load(std::memory_order_acquire),
		activeSettings, adaptiveDownscale, adaptiveNoSsimLogged, bitrateWeightScale, adaptiveStage,
		vpv.sourceAnalysis.sourceMonitor, debandLogged, debander, detailPulseRuns, detailPulseLogged,
		textureRestoreRuns, textureRestoreLogged, textureRestore.LastP11EnergyFallback(), shaderStatusMutex, activeCustomShaders };
	Vpv::RendererHost::PublishCustomShaderStatus(h);
}

EntranceSegment::Bindings LibplaceboVideoRenderer::Impl::EntranceBindings()
{
	return EntranceSegment::Bindings{ &sourceRebase, &debander, &detailPulse, &textureRestore,
		&pipelineSlots, &activeSettings.pipelineEntranceOnce, &rebaseFactor, &rebaseFactorX, &rebaseFromFactor,
		&rebaseFromFactorX, &debandThreshold, &vpDebandParams, &detailPulseParams, &textureRestoreParams,
		&detailPulseRuns, &textureRestoreRuns, &detailPulseInactive, &textureRestoreInactive, &detailPulseAheadSequence };
}

void LibplaceboVideoRenderer::Impl::ConfigureIntentMotion()
{
	Vpv::IntentMotion::Configure(vpv.motion.intent, activeSettings, contentIntent.get(), dvStage.AppearanceDecision().active);
}

double LibplaceboVideoRenderer::Impl::EaseBlackShare(double measured, bool haveMeasurement) { return Vpv::IntentMotion::EaseBlackShare(vpv.motion.intent, activeSettings.intentEaseSeconds, measured, haveMeasurement); }
double LibplaceboVideoRenderer::Impl::IntentFrameBlackNits(uint64_t sourceSequence, bool inputIsSdr, const pl_frame& image) { const double renderBlackNits = IntentTargetBlackNits(sourceSequence); UpdateAmbientSdrLift(renderBlackNits, inputIsSdr, image); return renderBlackNits; }
void LibplaceboVideoRenderer::Impl::UpdateAmbientSdrLift(double renderBlackNits, bool inputIsSdr, const pl_frame& image) { Vpv::LedSdrLift::UpdateAmbientSdrLift(vpv.led.sdrLift, sdrBlackNits, sdrTargetNits, renderBlackNits, inputIsSdr, image.color.transfer); }
double LibplaceboVideoRenderer::Impl::LedDisplayGamma(enum pl_color_transfer transfer) { return Vpv::LedSdrLift::DisplayGamma(transfer); }

void Vpv::HostAccess::BeforeReset(LibplaceboVideoRenderer& r) { if (r.m_impl) { RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Reset, r.m_impl.get()); r.m_impl->motionLastStateReset.store(true, std::memory_order_release); r.m_impl->vpv.sourceAnalysis.sourceMonitor.Discontinuity("resync or source change"); } r.m_pulldownResetRequested.store(true, std::memory_order_release); }
void Vpv::HostAccess::BeforeResetLiveQueue(LibplaceboVideoRenderer& r) { if (r.m_impl) { RendererExtension::NotifyQueue(RendererExtension::QueueEvent::LiveQueueReset, r.m_impl.get()); r.m_impl->vpv.sourceAnalysis.sourceMonitor.Discontinuity("live queue reset (seek or skip)"); } r.m_pulldownResetRequested.store(true, std::memory_order_release); }
void Vpv::HostAccess::BeforeDisplayChange(LibplaceboVideoRenderer& r) { if (r.m_impl) RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::DisplayChange, r.m_impl.get()); }
bool Vpv::HostAccess::IsRebaseWarmupPending(const LibplaceboVideoRenderer& r) { return r.m_impl && r.m_impl->rebaseWarmup.Pending(); }
bool Vpv::HostAccess::SetActivityToastOverlay(LibplaceboVideoRenderer& r, const uint32_t* bgraPixels, int width, int height, int strideBytes, int corner) { return r.m_impl && Vpv::Diagnostics::ActivityToastGpu::SetOverlay(r.m_impl.get(), bgraPixels, width, height, strideBytes, corner); }
bool Vpv::HostAccess::GetActivityToastSnapshot(const LibplaceboVideoRenderer& r, VpvActivityToast::LiveActivitySnapshot& snapshot) { return r.m_impl && Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(r.m_impl.get(), snapshot); }
template<class HostImpl> void Vpv::HostAccess::PlanMotionProducer(HostImpl& i) { VpMotion::VectorEngine::ProducerInputs pin; pin.lowLatency = &i.lowLatencyQueueActive; pin.queuedFutureFrames = &i.queuedFutureFrames; pin.opticalFlow = i.activeSettings.opticalFlow; pin.motionAheadFrames = i.activeSettings.motionAheadFrames; pin.generalRateFixes = i.activeSettings.generalRateFixes; pin.sourceHz = i.dejudderSourceHz; pin.gpu = i.d3d11 ? i.d3d11->gpu : nullptr; pin.dejudderPresent = i.dejudder != nullptr; pin.dejudderEstimating = i.dejudder && (i.dejudderReason == DejudderPolicy::Reason::Active || i.dejudderReason == DejudderPolicy::Reason::NoNextFrame || i.dejudderReason == DejudderPolicy::Reason::NextFrameDiffers); pin.dejudderCanEngage = i.dejudder && DejudderPolicy::CanEngageOrAcquiring(i.dejudderReason, i.pulldownAcquiring); i.vectorEngine.PlanProducer(pin); }
template<class HostImpl> double Vpv::HostAccess::AfterPresentFor(HostImpl& i, uint64_t sourceSequence, uint64_t frameGeneration, bool rendered, bool submitted, bool cadenceRepeat, bool extrasSpentTime, int64_t swapEndQpc, bool targetTimingKnown, double hostTargetLeadMs, double renderMs, double captureRateHz) { const auto kind = !(rendered && submitted) ? RendererExtension::AfterPresentKind::Plain : (i.dejudderReason == DejudderPolicy::Reason::Active && i.dejudderExtrasAllowed) ? RendererExtension::AfterPresentKind::AfterLastExtra : RendererExtension::AfterPresentKind::NoExtras; if (!i.pipelineSlots.OriginalPathway() && kind == RendererExtension::AfterPresentKind::NoExtras && i.activeSettings.renderAhead) i.UpdateRenderAheadBudget(captureRateHz); return Vpv::PresentationHost::DispatchAfterPresentWithSwapchain(&i, i.pipelineSlots.OriginalPathway(), sourceSequence, frameGeneration, kind, i.renderAheadPresenter, i.swapchain, i.activeSettings.renderAhead, captureRateHz > 0.0 ? captureRateHz : i.dejudderSourceHz, i.renderLoadDisplayRefreshHz.load(std::memory_order_acquire), i.presentationTelemetry.Snapshot().measuredDisplayHz, rendered, submitted, cadenceRepeat, extrasSpentTime, swapEndQpc, targetTimingKnown, hostTargetLeadMs, renderMs, captureRateHz); }
void Vpv::HostAccess::NotifyBacklogDrop(LibplaceboVideoRenderer& r, uint64_t nextSeq, size_t droppedFrames, bool restartsTiming) { RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Drop, r.m_impl.get(), static_cast<int64_t>(nextSeq), 0, static_cast<uint32_t>(droppedFrames), 1); if (r.m_impl && restartsTiming) { RendererExtension::NotifyQueue(RendererExtension::QueueEvent::BacklogFlush, r.m_impl.get()); if (r.m_impl->RenderAheadActive()) r.m_impl->dejudderExtras.renderAheadFlushReanchor.store(true, std::memory_order_release); } }
template<class QueuedFrameT, class ExternalTimingT> void Vpv::HostAccess::OnFrameEnqueued(LibplaceboVideoRenderer& r, QueuedFrameT& queued, const ExternalTimingT* file, uint64_t resyncOverflowSeq) { if (!file) queued.cadenceFacts = Vpv::Ingress::Take(r.m_pulldownFrameFacts); Vpv::HostAccess::IngressFor(r.m_impl.get(), queued.sourceSequence, queued.generation, reinterpret_cast<uintptr_t>(queued.state.p), queued.activePictureIdentity.sourceFormatGeneration, queued.frame.GetCounter(), static_cast<int64_t>(queued.frame.GetTimingTimestamp()), r.m_timingClock ? static_cast<int64_t>(r.m_timingClock->TimingClockTicksPerSecond()) : 0, queued.gapBefore, queued.gapFrames, queued.gapCause, queued.frame.IsSourceDiscontinuity() || (file && file->discontinuity), file != nullptr, file ? 0.0 : r.m_measuredFrameRate.load(std::memory_order_relaxed), resyncOverflowSeq); }
template<class VideoStatePtrT, class SharedVoidPtrT, class QueuedFrameT> void Vpv::HostAccess::OnConvertedPublished(LibplaceboVideoRenderer& r, bool ok, const VideoFrame& frame, const VideoStatePtrT& state, SharedVoidPtrT& publishedExtension, bool analyse, QueuedFrameT& analysed, uint64_t sequence) { Vpv::HostAccess::AfterPublishFor(r.m_impl.get(), ok, &frame, &state, publishedExtension); if (!analyse) return; std::string prepareErr; try { const VideoState& analysedState = *analysed.state; if (analysedState.displayMode) { const auto prepared = LibplaceboVideoRenderer::Impl::PrepareFrameAnalysis(analysed.frame, analysedState, analysed.converted, analysed.analysis, AnalysisSourceProfile::QueuedCapture, analysed.activePictureIdentity.sourceFormatGeneration, false, analysedState.dolbyVisionTunnel); if (!r.m_impl->pipelineSlots.OriginalPathway()) { const FrameAnalysis::Cadence cadenceRecord = Vpv::Ingress::ToRecord(analysed.cadenceFacts); r.m_impl->frameAnalysis.OnArrival(analysed.sourceSequence, prepared.source, FrameAnalysis::Rect{}, analysed.arrivalQpc, analysed.cadenceRepeat, analysed.cadenceFacts.valid ? &cadenceRecord : nullptr); } } } catch (const std::exception& e) { prepareErr = std::string("frame skipped: ") + e.what(); DebugLog::Log("Frame analysis: frame %llu skipped: %s", static_cast<unsigned long long>(sequence), e.what()); } analysed.frame.SourceBufferRelease(); std::string behind; if (!prepareErr.empty()) r.m_impl->EngageFallback(FrameAnalysis::kFallbackId, prepareErr); else if (r.m_impl->frameAnalysis.FallbackReason(behind)) r.m_impl->EngageFallback(FrameAnalysis::kFallbackId, behind); else r.m_impl->ReleaseFallback(FrameAnalysis::kFallbackId); }   // VPV-FALLBACK frame_analysis: surfaced via EngageFallback(FrameAnalysis::kFallbackId)
template<class QueuedFrameT, class VideoStatePtrT> void Vpv::HostAccess::OnFrameDequeued(LibplaceboVideoRenderer& r, const QueuedFrameT& dequeued, const VideoStatePtrT& state, uint64_t sourceSequence, VideoStatePtrT& motionLastState) { RendererExtension::NotifyFrame(RendererExtension::FramePhase::Begin, r.m_impl.get(), static_cast<int64_t>(sourceSequence)); if (dequeued.gapBefore && r.m_impl) RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, r.m_impl.get(), -1, 0, 0, 0, dequeued.gapCause); if (dequeued.fileDiscontinuity && r.m_impl) { RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Discontinuity, r.m_impl.get()); r.m_impl->vpv.sourceAnalysis.sourceMonitor.Discontinuity("file discontinuity (seek, step or rate change)"); } if (r.m_impl && r.m_impl->motionLastStateReset.exchange(false, std::memory_order_acq_rel)) motionLastState = nullptr; if (r.m_impl && motionLastState && state && motionLastState->valid && state->valid && !SameDejudderVideoState(motionLastState, state)) RendererExtension::NotifyQueue(RendererExtension::QueueEvent::FormatChange, r.m_impl.get()); if (state) motionLastState = state; }
template<class FrameVecT> void Vpv::HostAccess::CollectPreviewAhead(LibplaceboVideoRenderer& r, FrameVecT& motionAheadFrames, FrameVecT& sourceAheadFrames) { if (!r.m_impl) return; if (!r.m_impl->pipelineSlots.OriginalPathway()) MotionAhead::CollectQueueAhead(r.m_impl.get(), r.m_frameQueue, motionAheadFrames); if (r.m_impl->sourceAutoActive.load(std::memory_order_acquire)) for (size_t index = 1; index < r.m_frameQueue.size() && sourceAheadFrames.size() < 4; ++index) { if (r.m_frameQueue[index].cadenceRepeat || !r.m_frameQueue[index].state) continue; sourceAheadFrames.push_back(r.m_frameQueue[index]); sourceAheadFrames.back().frame.SourceBufferAddRef(); } }
template<class FrameVecT> void Vpv::HostAccess::RunPreviewAheadWalks(LibplaceboVideoRenderer& r, FrameVecT& motionAheadFrames, FrameVecT& sourceAheadFrames) { if (!motionAheadFrames.empty()) { const auto handoffStarted = SteadyClock::now(); MotionAhead::AheadView<LibplaceboVideoRenderer::Impl, LibplaceboVideoRenderer::QueuedFrame, ITimingClock> aheadView{ *r.m_impl, motionAheadFrames, r.m_timingClock, r.m_measuredFrameRate }; MotionAhead::RunQueueWalk(aheadView); for (auto& ahead : motionAheadFrames) ahead.frame.SourceBufferRelease(); motionAheadFrames.clear(); const double handoffMs = std::chrono::duration<double, std::milli>(SteadyClock::now() - handoffStarted).count(); r.m_impl->motionHandoffMaxMs = (std::max)(r.m_impl->motionHandoffMaxMs.load(std::memory_order_relaxed), handoffMs); r.m_impl->motionHandoffTotalMs = r.m_impl->motionHandoffTotalMs.load(std::memory_order_relaxed) + handoffMs; r.m_impl->motionHandoffCount.fetch_add(1, std::memory_order_relaxed); } if (!sourceAheadFrames.empty()) { SourceResolution::SourceAheadView<LibplaceboVideoRenderer::Impl, LibplaceboVideoRenderer::QueuedFrame> sourceView{ *r.m_impl, sourceAheadFrames }; SourceResolution::RunAheadWalk(sourceView); if (!r.m_impl->sourceAheadLogged) { r.m_impl->sourceAheadLogged = true; DebugLog::Log("Source resolution look-ahead: watching %zu queued frame(s) ahead", sourceAheadFrames.size()); } for (auto& ahead : sourceAheadFrames) ahead.frame.SourceBufferRelease(); sourceAheadFrames.clear(); } }
template<class HostImpl, class AnalysisSourceT> SceneDetectorResult Vpv::HostAccess::AnalyzeScene(HostImpl& i, bool cadenceRepeat, const AnalysisSourceT& analysisSource, const uint16_t* yPixels, size_t width, size_t height, size_t p010RowBytes, uint64_t sourceSequence, int64_t timingTimestamp, uint64_t sceneDetectorGeneration, const VideoState& state, bool enabled) { auto& sa = i.vpv.sourceAnalysis; if (i.pipelineSlots.OriginalPathway()) { if (sa.sceneDetectorSentinelArmed) { sa.sceneDetectorSentinelArmed = false; i.sceneDetector.Reset(sceneDetectorGeneration); } return (!cadenceRepeat && analysisSource.IsValid()) ? i.sceneDetector.Analyze({ yPixels, width, height, p010RowBytes, sourceSequence, timingTimestamp, sceneDetectorGeneration, state.displayMode->FrameDuration(), enabled, &analysisSource }) : SceneDetectorResult{}; } static const uint16_t kSentinel = 0x8000u; const SceneDetectorResult probe = i.sceneDetector.Analyze({ &kSentinel, 1, 1, sizeof(uint16_t), 0, 0, sceneDetectorGeneration, 1, true, nullptr }); const bool billReset = !sa.sceneDetectorSentinelArmed || probe.status == SceneDetectorStatus::Warming; sa.sceneDetectorSentinelArmed = true; if (billReset) sa.sceneDetector12.Reset(sceneDetectorGeneration); sa.sceneDetector12.ApplyResyncMask(VpResync::TakeIfDriving(i.resync, i.resyncDrive, VpResync::Reader::SceneDetector), sceneDetectorGeneration); if (cadenceRepeat || !analysisSource.IsValid()) return {}; const uint64_t frameDuration100ns = i.SourceRateHz(state) > 0.0 ? static_cast<uint64_t>(std::llround(1.0e7 / i.SourceRateHz(state))) : (state.displayMode->TimeScale() > 0 ? static_cast<uint64_t>(std::llround(1.0e7 * state.displayMode->FrameDuration() / state.displayMode->TimeScale())) : static_cast<uint64_t>(state.displayMode->FrameDuration())); return sa.sceneDetector12.Analyze({ yPixels, width, height, p010RowBytes, sourceSequence, timingTimestamp, sceneDetectorGeneration, frameDuration100ns, enabled, &analysisSource }, &i); }
template<class DeviceParams> Vpv::HostAccess::DeviceParamsAdapterGuard Vpv::HostAccess::ApplyDeviceParamsFromEnvironment(DeviceParams& deviceParams) { DeviceParamsAdapterGuard guard; VpDiagnostics::TestAdapterFromEnvironment(&guard.adapter); if (guard.adapter) deviceParams.adapter = guard.adapter; if (VpDiagnostics::D3D11DebugFromEnvironment()) deviceParams.debug = true; return guard; }

template<class HostImpl>
bool Vpv::HostAccess::PresentDejudderExtras(HostImpl& i, const Vpv::Dejudder::ExtrasFrame& f)
{
	struct Calls final : Vpv::Dejudder::ExtrasHostCalls
	{
		HostImpl& i;
		explicit Calls(HostImpl& impl) : i(impl) {}
		void DejudderHold(const char* why) override { i.DejudderHold(why); }
		void UpdateRenderAheadBudget(double captureRateHz) override { i.UpdateRenderAheadBudget(captureRateHz); }
		bool RenderAheadActive() const override { return i.RenderAheadActive(); }
		::Dejudder::Settings RenderedWarpSettings(int outputHeight) const override { return i.RenderedWarpSettings(outputHeight); }
		OpenLoopDisplayRate::Choice SelectDejudderDisplayRate() override { return i.SelectDejudderDisplayRate(); }
		void ResolveRenderAheadTimers() override { i.ResolveRenderAheadTimers(); }
		void ResetRenderAheadGate(const char* why) override { i.ResetRenderAheadGate(why); }
		double OpenLoopGridVsync(double displayHz, double now, double qpcFrequency) const override { return HostImpl::OpenLoopGridVsync(displayHz, now, qpcFrequency); }
		int UpdateRenderAheadGate(double now, double sourcePeriod, double displayPeriod, bool late, int maxExtras) override { return i.UpdateRenderAheadGate(now, sourcePeriod, displayPeriod, late, maxExtras); }
		bool EntranceOnce() const override { return i.EntranceOnce(); }
		bool EntranceOnceExtra(const pl_frame& image, uint64_t sourceSequence, uint64_t nextSourceSequence,
			bool interpolating, const ::Dejudder::Planes& a, ::Dejudder::Planes& processedA,
			::Dejudder::Planes& processedB, const pl_frame*& processedFrame) override
		{
			return VpvImpl::EntranceOnceExtra(i, image, sourceSequence, nextSourceSequence, interpolating, a, processedA, processedB, processedFrame);
		}
		void DrainEntranceBeforeRender() override { VpvImpl::DrainEntranceBeforeRender(i); }
		bool DitherVectorsSupported() const override { return i.DitherVectorsSupported(); }
		bool RenderCrossfadeMix(const pl_frame& from, const pl_frame& to, pl_frame& target,
			const pl_render_params& params, const pl_color_space* historyColor, double factor) override
		{
			return VpvImpl::RenderCrossfadeMix(i, from, to, target, params, historyColor, factor);
		}
		bool EstimateAhead(uint64_t sourceSequence, uint64_t nextSourceSequence, bool renderedPath,
			Vpv::Dejudder::FrameGpuTimingScope* timing) override
		{
			return VpvImpl::EstimateAhead(i, sourceSequence, nextSourceSequence, renderedPath, timing);
		}
		void SyncFallback(const FallbackCatalog::Decision& entry) override { i.SyncFallback(entry); }
		VpMotion::P3FieldSet LiveFieldSet() const override { return i.vectorEstimate.Live(); }
		void RefreshSnapshotFields(pl_tex& warpField, pl_tex& warpTrust, pl_tex& warpSub,
			pl_tex& warpCamera, pl_tex& warpMask, pl_tex& warpVectorOk) const override
		{
			const auto snapSet = i.vectorEstimate.Snapshot();
			warpField = snapSet.Field();
			warpTrust = i.vectorEstimate.LookAheadTrust();
			warpSub = snapSet.SubField();
			if (warpCamera) warpCamera = snapSet.Camera();
			if (warpMask) warpMask = snapSet.PixelMask();
			if (warpVectorOk) warpVectorOk = snapSet.VectorOk();
		}
		pl_tex Occlusion(int slot) const override { return i.vectorEstimate.Occlusion(slot); }
	} calls(i);

	Vpv::Dejudder::ExtrasHost host{
		&i, i.log, i.d3d11, i.renderer, i.swapchain, i.vpOwnedSwapchain.p,
		i.activeSettings, i.actualOutput.presentationModel == LibplaceboOutput::PresentationModel::FLIP,
		i.textures, i.presentationTelemetry, i.gpuFrameTimer, i.passTimerHook,
		i.renderTimingContext.p, i.outputEncodingRepair, i.occlusionMaskHook,
		i.grainToleranceParamSet, i.dejudderMaskParamSet, i.temporalRenderer.Active(),
		i.outputMerger.get(), i.entrance, i.entranceOnceAheadNow, i.startupHoldBlack,
		i.rebaseFade, i.resync, i.resyncDrive, i.frameInterpolator,
		i.renderAheadExtraTimer, i.renderAheadEstimateTimer, i.renderAheadTimersReady,
		i.dejudderPolicy, i.renderAheadPresenter, i.motionValidity, i.dejudder,
		i.dejudderEstimatedSequence, i.dejudderEstimatedEpoch,
		i.dejudderLayout.valid, i.dejudderLayout.rgb, i.dejudderNextTextures,
		i.dejudderAhead, i.renderAheadBudgetCredit, &calls
	};
	return Vpv::Dejudder::PresentExtras(host, i.dejudderExtras, f);
}

#include <VP-V/modules/input/queue_timing/IngressPolicy.inl>
#include <VP-V/modules/input/queue_timing/TimedFileFrames.inl>
#include <VP-V/modules/input/queue_timing/QueueDelayHold.inl>
#include <VP-V/modules/input/queue_timing/QueueTarget.inl>
#include <VP-V/modules/control/diagnostics/StatusMethods.inl>
