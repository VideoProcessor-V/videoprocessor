// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Fix soak-shader (spec 4a / 5b): the renderer's side of the motion engine shader warm-up (MotionWarmup.h / MotionWarmupJob.h).
// Out-of-line members of the renderer's Impl:
//  - NoteLiveHooks: records the frame's final hook chain by name, in the live order (OutputHookOrder.h), for the key;
//  - PlanMotionWarmup: once per picture from the entrance planner (a VPV-HOOK call site, next to the re-base warm-up): builds
//    the live motion contract and hands it to the controller, which submits it to the worker whenever the engine MAY be used
//    (silent; one log line per key);
//  - MotionEstimateHeld: asked wherever the engine is about to be USED (the estimate, the estimate ahead, the idle keeper):
//    true while the shaders are not compiled yet; the "motion warm-up" fallback and the status exist only while it holds.
// Included ONCE, by EngineKeeper.inl; not a stand-alone header. Render thread (renderMutex held).
#pragma once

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
		contract.revision = nlsPreparationRevision;
		contract.path = dejudderRgbLuma ? VpMotionWarmup::LumaPath::RgbLuma : VpMotionWarmup::LumaPath::Yuv;
		contract.planeFormats = { VpMotionWarmup::Describe(luma).format };
		if (!dejudderRgbLuma)
			contract.planeFormats.push_back(VpMotionWarmup::Describe(textures[1]).format);
		contract.chromaShiftX = 1.0;
		contract.chromaShiftY = lastLossless422Upload ? 0.0 : 1.0;
		contract.matchWidth = luma ? luma->params.w : 0;
		contract.matchHeight = luma ? luma->params.h : 0;
		contract.warp = vpvSettings.dejudderWarpRendered;
		contract.occlusionMask = vpvSettings.occlusionMask;
		contract.nlsMapping = KnownNlsMapping().valid;
		// The hooks de-judder WILL submit once engaged, not only the previous frame's chain (the key must not change at engagement).
		VpMotionWarmup::EngagedFacts facts;
		facts.extrasConfigured = vpvSettings.dejudderStrength > 0.0 || vpvSettings.dejudderStrengthEven > 0.0;
		facts.warpRendered = vpvSettings.dejudderWarpRendered;
		facts.interpolationOff = vpvSettings.interpolation == decltype(vpvSettings.interpolation)::Off;
		const bool nlsInChain = std::find(liveHooks.begin(), liveHooks.end(), VpMotionWarmup::Job::kNlsName) != liveHooks.end();
		facts.nlsMapped = !nlsInChain || contract.nlsMapping;   // DejudderCacheStage::Register: an unknown NLS shader keeps the source path
		facts.repairNeeded = facts.extrasConfigured && facts.warpRendered && facts.interpolationOff &&
			OutputEncodingRepair::Needed(std::vector<const pl_hook*>{ dejudderExtras.dejudderCache.Hook() }, nullptr,
				target.lut ? target.lut_type : PL_LUT_UNKNOWN);
		contract.hooks = VpMotionWarmup::EngagedHooks(liveHooks, facts);
		contract.matcherSignature = VpMotionWarmup::MatcherSignature(matcher);
		contract.interpolator = vpvSettings.interpolation != decltype(vpvSettings.interpolation)::Off || vpvSettings.interpolationFillGaps;
		contract.dejudderConfigured = facts.extrasConfigured;
		contract.grain = static_cast<int>(vpvSettings.interpolationGrain);
		VpMotionWarmup::DescribeRender(contract, renderImage, target);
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
