// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Vector Engine Reorganization Phase 2: compiled renderer host TU for idle motion engine keeper
// (WarmIdleMotionEngine, PollMotionEngineBudget, QueryMotionEngineBudget) and motion shader warm-up
// (NoteLiveHooks, PlanMotionWarmup, MotionEstimateHeld). Moved out of EngineKeeper.inl and MotionWarmupHost.inl
// (formerly textually included by LvrHostSubsystemBridges.cpp) with BOTH reorganization phases applied (NOT verbatim):
// Phase 1 routed the DXGI budget poll / pressure decision through MotionEngineLifecycle.h's MatcherLifecycle::PollBudget
// (PollMotionEngineBudget); Phase 2 extracted the result into this standalone compiled TU.
// Compiled strictly into renderer DLLs via VpvRendererCommon.items.props.
#include <pch.h>

#include <VP-V/host/LvrHostInternal.h>
#include <VP-V/core/VramUsers.h>

//
// Fix soak-shader (spec 4a / 5b): the renderer's side of the motion engine shader warm-up (MotionWarmup.h / MotionWarmupJob.h).
// Out-of-line members of the renderer's Impl:
//  - NoteLiveHooks: records the frame's final hook chain by name, in the live order (OutputHookOrder.h), for the key;
//  - PlanMotionWarmup: once per picture from the entrance planner (a VPV-HOOK call site, next to the re-base warm-up): builds
//    the live motion contract and hands it to the controller, which submits it to the worker whenever the engine MAY be used
//    (silent; one log line per key);
//  - MotionEstimateHeld: asked wherever the engine is about to be USED (the estimate, the estimate ahead, the idle keeper):
//    true while the shaders are not compiled yet; the "motion warm-up" fallback and the status exist only while it holds.
// Render thread (renderMutex held).

void VpvHostAccess::ImplState::NoteLiveHooks(const std::vector<const pl_hook*>& hooks, const pl_hook* nls)
{
	liveHooks.clear();
	for (const pl_hook* hook : hooks)
	{
		if (!hook)
			continue;
		if (hook == outputEncodingRepair.Get())
			liveHooks.push_back(VpMotionWarmup::Job::kRepairName);
		else if (hook == dejudderExtras.dejudderCache.Hook())
			liveHooks.push_back(VpMotionWarmup::Job::kCacheName);
		else if (hook == occlusionMaskHook.Get())
			liveHooks.push_back(VpMotionWarmup::Job::kOcclusionName);
		else if (hook == nls)
			liveHooks.push_back(VpMotionWarmup::Job::kNlsName);
		else
		{
			char text[48];
			std::snprintf(text, sizeof(text), "pl:%x:%llx", static_cast<unsigned>(hook->stages), static_cast<unsigned long long>(hook->signature));
			liveHooks.push_back(text);
		}
	}
}

void VpvHostAccess::ImplState::PlanMotionWarmup(const pl_frame& renderImage, const pl_frame& target)
{
	// Native RGB without the matcher's luma (the policy holds it, no estimate ever runs): nothing to warm.
	const bool engineUsable = !dejudderExtras.vpPlanNativeRgb || dejudderRgbLuma;
	const bool ready = d3d11 && d3d11->gpu && d3d11->device;
	const bool wanted = engineUsable && ready && VpMotionWarmup::Wanted(vpvSettings, vectorDemand.estimate);
	VpMotionWarmup::Contract contract;
	Dejudder::Settings matcher;
	if (wanted)
	{
		const pl_tex luma = dejudderRgbLuma ? dejudderRgbLuma : textures[0];
		matcher = MatcherSettingsFromProfile::MatcherSettings(vpvSettings, Dejudder::Settings());
		matcher.sourceHz = dejudderSourceHz;   // not part of the key (rate-derived values are uniforms); the job's matcher gets it
		matcher.generalRates = vpvSettings.generalRateFixes;
		contract.path = dejudderRgbLuma ? VpMotionWarmup::LumaPath::RgbLuma : VpMotionWarmup::LumaPath::Yuv;
		contract.planeFormats = { VpMotionWarmup::Describe(luma).format };
		if (!dejudderRgbLuma)
			contract.planeFormats.push_back(VpMotionWarmup::Describe(textures[1]).format);
		contract.chromaShiftX = 1.0;
		contract.chromaShiftY = lastLossless422Upload ? 0.0 : 1.0;
		contract.matchWidth = luma ? luma->params.w : 0;
		contract.matchHeight = luma ? luma->params.h : 0;
		contract.occlusionMask = vpvSettings.occlusionMask;
		// Only bind rendered-warp render-variant state (liveHooks, target/render signature, NLS
		// mapping, nlsPreparationRevision) when rendered-picture de-judder warp is actually
		// configured. Otherwise RepeatReuseGlue's transient "dejudder_cache" hook (absent on
		// frame 1 and cadenceRepeat frames) and unrelated calibration/NLS revisions would flip the
		// contract key mid-stream, cancel in-flight warm-ups, miss persistent warm-cache markers,
		// and compile an unused 4K WarmRender + WarmRenderedWarp pipeline.
		const bool knownNls = KnownNlsMapping().valid;
		VpMotionWarmup::EngagedFacts facts;
		facts.extrasConfigured = vpvSettings.dejudderStrength > 0.0 || vpvSettings.dejudderStrengthEven > 0.0;
		facts.warpRendered = vpvSettings.dejudderWarpRendered;
		facts.interpolationOff = vpvSettings.interpolation == decltype(vpvSettings.interpolation)::Off;
		const bool nlsInChain = std::find(liveHooks.begin(), liveHooks.end(), VpMotionWarmup::Job::kNlsName) != liveHooks.end();
		facts.nlsMapped = !nlsInChain || knownNls;   // DejudderCacheStage::Register: an unknown NLS shader keeps the source path
		const bool renderedWarpConfigured =
			facts.extrasConfigured && facts.warpRendered && facts.interpolationOff && facts.nlsMapped;
		contract.warp = renderedWarpConfigured;
		contract.revision = renderedWarpConfigured ? nlsPreparationRevision : 0ULL;
		contract.nlsMapping = renderedWarpConfigured && knownNls;
		if (renderedWarpConfigured)
		{
			facts.repairNeeded = OutputEncodingRepair::Needed(
				std::vector<const pl_hook*>{ dejudderExtras.dejudderCache.Hook() }, nullptr,
				target.lut ? target.lut_type : PL_LUT_UNKNOWN);
			contract.hooks = VpMotionWarmup::EngagedHooks(liveHooks, facts);
			VpMotionWarmup::DescribeRender(contract, renderImage, target);
		}
		contract.matcherSignature = VpMotionWarmup::MatcherSignature(matcher);
		contract.interpolator = vpvSettings.interpolation != decltype(vpvSettings.interpolation)::Off || vpvSettings.interpolationFillGaps;
		contract.dejudderConfigured = facts.extrasConfigured;
		contract.grain = static_cast<int>(vpvSettings.interpolationGrain);
		contract.sceneCamera = matcher.sceneCamera && !pipelineSlots.OriginalPathway();
	}
	const VpMotionWarmup::Context context{ renderImage, target, renderParams, ready ? d3d11->device : nullptr, cache, shaderCacheEnabled,
		nlsPreparationNoCompute };
	const VpMotionWarmup::Controller::Outcome warm = motionWarmup.Prepare(wanted, contract, context, [&]()
	{
		VpMotionWarmup::Plan plan;
		plan.luma = VpMotionWarmup::Describe(dejudderRgbLuma ? dejudderRgbLuma : textures[0]);
		plan.chroma = dejudderRgbLuma ? VpMotionWarmup::PlaneDesc() : VpMotionWarmup::Describe(textures[1]);
		plan.fullRange = renderImage.repr.levels == PL_COLOR_LEVELS_FULL;
		plan.matcher = matcher;
		plan.nls = KnownNlsMapping();
		plan.nlsDomain = renderImage.crop;
		plan.nlsShader = contract.nlsMapping ? nlsShaderSource : std::string();
		return plan;
	});
	if (warm.fallbackChanged)
		SyncFallback(warm.fallback);
}

// The engine is about to be used: false = go on. True = the shaders are not compiled yet (visible while it lasts, within the
// hold budget); the caller stays on the current path for this use.
bool VpvHostAccess::ImplState::MotionEstimateHeld()
{
	if (!VpMotionWarmup::Wanted(vpvSettings, vectorDemand.estimate))
		return false;
	const VpMotionWarmup::Controller::Outcome out = motionWarmup.Engage();
	if (out.fallbackChanged)
		SyncFallback(out.fallback);
	return out.hold;
}

//
// M2 P5a-5 (doc 52 section 3.1 item e): the idle motion engine keeper - the warm-up estimate at a source's start and
// the DXGI video-memory budget reading behind MotionEngineIdle::Keeper (coordinated via MatcherLifecycle).
// Compiled as a standalone renderer host TU via VpvRendererCommon.items.props. Render thread (renderMutex held).
// The engine state they use (dejudder, motionEngineIdle, motionEngineBudgetAdapter, motionEngineWarm*) lives in
// VpMotion::EstimateState (EstimateState.h) and is reached through the Impl aliases (HOOKS.md section 4).



// H3 F4 follow-up: create the matcher, its optical-flow engine and textures, and the
// interpolator's planes and passes once, on A's own planes (A -> A); nothing they produce
// is used (no live field, no picture), and the history is forgotten.
void VpvHostAccess::ImplFn::WarmIdleMotionEngine(
	VpvHostAccess::ImplState& self,
	const VideoFrameFormatterOutputContract& contract,
	bool lossless422,
	bool nativeRgb)
{
	// W2-C1 (H3Idle): a permanent bail (the source's format never takes the matcher) ends the warm-up for this source; a transient
	// one (textures or the render device not there yet) keeps it pending for the next frame. Every bail is logged (a transient
	// reason once per change).
	if (nativeRgb || self.dejudderRgbLuma)
	{
		self.motionEngineWarmPending = false;
		DebugLog::Log("Motion engine: idle warm-up skipped (%s)", nativeRgb ? "native RGB" : "RGB luma");
		return;
	}
	const char* transient = !self.d3d11 || !self.d3d11->gpu ? "no render device yet" : (!self.textures[0] || !self.textures[1]) ? "no source textures yet" :
		self.MotionEstimateHeld() ? "motion shader warm-up not ready" : nullptr;   // fix soak-shader: the worker compiles, this finds a cache hit
	if (transient)
	{
		if (self.vectorEngine.motionWarmSkipLogged != transient)
		{
			self.vectorEngine.motionWarmSkipLogged = transient;
			DebugLog::Log("Motion engine: idle warm-up skipped (%s; retried next frame)", transient);
		}
		return;
	}
	self.motionEngineWarmPending = false;
	self.vectorEngine.motionWarmSkipLogged = nullptr;
	++self.vectorEngine.WorkCounters().warmUps;
	::Dejudder::Planes a;
	a.luma = self.textures[0];
	a.chroma = self.textures[1];
	a.chromaShiftX = 1;
	a.chromaShiftY = lossless422 ? 0 : 1;
	a.fullRange = contract.sampleRange == VideoFrameSampleRange::FULL;
	const auto started = std::chrono::steady_clock::now();
	self.vectorEstimate.motionEngineWarming = true;
	const bool estimated = self.RunDejudderEstimate(a, a, 0, 0);
	self.vectorEstimate.motionEngineWarming = false;
	self.dejudderLiveFieldFrom = 0;
	self.motionSegment.Retract(VpMotion::Direction::Forward);
	self.vpPhasePlanesValid = false;
	if (self.dejudder)
		self.dejudder->ForgetHistory();
	// W23-C2-S4-M2: ReleaseIdleConsumers sheds kUserInterpolator (~160 MB at 4K) while idle, so warm only the matcher here.
	DebugLog::Log("Motion engine: loaded idle for hiccup repair at the source's start (%.1f ms; estimate %s)",
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
		estimated ? "ok" : "failed");
}

// Bug hunt 3 F4: one DXGI video memory reading a second for the idle motion engine's
// low-memory fallback (engineHeld: its bytes are already in the usage).
void VpvHostAccess::ImplFn::PollMotionEngineBudget(
	VpvHostAccess::ImplState& self,
	int width,
	int height,
	bool engineHeld)
{
	const double now = static_cast<double>(GetTickCount64()) / 1000.0;
	const VpMotion::MatcherLifecycle::BudgetPollResult poll = self.vectorEstimate.motionLifecycle.PollBudget(
		width, height, engineHeld, now,
		[&self](uint64_t& usage, uint64_t& budget) { return VpvImpl::QueryMotionEngineBudget(self, usage, budget); });
	if (!poll.polled)
		return;
	self.SyncFallback(FallbackCatalog::MotionEnginePressure(poll.pressured));   // SK-MV: dropping the standing demand is visible
	// W2-C1 (B9): the release is a hard engine state (VramRelease), and the one reading is shared with the skeleton's tier plan
	// (QueryCard reads it while fresh instead of querying DXGI again).
	self.vectorEngine.NoteVramRelease(poll.vramRelease);   // a held matcher is not released
	DXGI_ADAPTER_DESC desc{};
	if (poll.reported && self.motionEngineBudgetAdapter && SUCCEEDED(self.motionEngineBudgetAdapter->GetDesc(&desc)))
		VpSkeleton::VramUsers::Instance().NoteBudget((static_cast<uint64_t>(static_cast<uint32_t>(desc.AdapterLuid.HighPart)) << 32) |
			static_cast<uint64_t>(desc.AdapterLuid.LowPart), poll.usage, poll.budget, now);
}

bool VpvHostAccess::ImplFn::QueryMotionEngineBudget(
	VpvHostAccess::ImplState& self,
	uint64_t& usage,
	uint64_t& budget)
{
	if (!self.d3d11 || !self.d3d11->gpu)
		return false;
	if (!self.motionEngineBudgetAdapter)
	{
		pl_d3d11 d3d = pl_d3d11_get(self.d3d11->gpu);
		CComPtr<IDXGIDevice> dxgiDevice;
		CComPtr<IDXGIAdapter> adapter;
		if (!d3d || !d3d->device || FAILED(d3d->device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
			FAILED(dxgiDevice->GetAdapter(&adapter)) || FAILED(adapter->QueryInterface(IID_PPV_ARGS(&self.motionEngineBudgetAdapter))))
			return false;
	}
	// Local: a discrete card's own memory; on an integrated GPU Windows reports its shared budget here.
	DXGI_QUERY_VIDEO_MEMORY_INFO info{};
	if (FAILED(self.motionEngineBudgetAdapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) || info.Budget == 0)
		return false;
	usage = info.CurrentUsage;
	budget = info.Budget;
	return true;
}
