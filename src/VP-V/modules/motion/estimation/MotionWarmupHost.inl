// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Fix soak-shader (spec 4a): the renderer's side of the motion engine shader warm-up (MotionWarmup.h / MotionWarmupJob.h).
// One out-of-line member of the renderer's Impl, called once per picture from the entrance planner (a VPV-HOOK call site, the
// same place as the re-base warm-up). It builds the live motion contract (plane formats and sizes, the luma path, the matcher's
// settings, the 6d hook set, the render frames' contract), hands it to the controller and syncs the "motion warm-up" fallback.
// The controller's answer (AllowsEstimate) gates the first estimate of the engine in RunDejudderPolicy (DejudderPolicyRunner.inl).
// Included ONCE, by EngineKeeper.inl; not a stand-alone header. Render thread (renderMutex held).
#pragma once

void VpvHostAccess::ImplState::PlanMotionWarmup(const pl_frame& renderImage, const pl_frame& target)
{
	// Native RGB without the matcher's luma (the policy holds it, no estimate ever runs): nothing to warm.
	const bool engineUsable = !dejudderExtras.vpPlanNativeRgb || dejudderRgbLuma;
	const bool wanted = engineUsable && VpMotionWarmup::Wanted(vpvSettings, vectorDemand.estimate);
	VpMotionWarmup::Contract contract;
	if (wanted)
	{
		const pl_tex luma = dejudderRgbLuma ? dejudderRgbLuma : textures[0];
		contract.revision = nlsPreparationRevision;
		contract.lumaPath = dejudderRgbLuma ? 1 : 0;
		contract.luma = VpMotionWarmup::Describe(luma);
		contract.chroma = dejudderRgbLuma ? VpMotionWarmup::PlaneDesc() : VpMotionWarmup::Describe(textures[1]);
		contract.chromaShiftX = 1;
		contract.chromaShiftY = lastLossless422Upload ? 0 : 1;
		contract.fullRange = renderImage.repr.levels == PL_COLOR_LEVELS_FULL;
		contract.matcher = MatcherSettingsFromProfile::MatcherSettings(vpvSettings, Dejudder::Settings());
		contract.matcher.sourceHz = dejudderSourceHz;   // not part of the key (it follows the clock); the job's matcher is built with it
		contract.matcher.generalRates = vpvSettings.generalRateFixes;
		contract.warpRendered = vpvSettings.dejudderWarpRendered;
		contract.interpolator = vpvSettings.interpolation != decltype(vpvSettings.interpolation)::Off || vpvSettings.interpolationFillGaps;
		contract.grain = static_cast<int>(vpvSettings.interpolationGrain);
		const bool extras = vpvSettings.dejudderStrength > 0.0 || vpvSettings.dejudderStrengthEven > 0.0 ||
			vpvSettings.interpolation != decltype(vpvSettings.interpolation)::Off;
		contract.hooks.cacheHook = vpvSettings.dejudderWarpRendered && extras;
		const std::vector<const pl_hook*> cacheOnly{ dejudderExtras.dejudderCache.Hook() };
		contract.hooks.encodingRepair = contract.hooks.cacheHook && OutputEncodingRepair::Needed(cacheOnly);
		contract.hooks.occlusionMask = vpvSettings.occlusionMask;
		VpMotionWarmup::DescribeRender(contract, renderImage, target);
	}
	const bool ready = d3d11 && d3d11->gpu && d3d11->device;
	const VpMotionWarmup::Context context{ renderImage, target, renderParams, ready ? d3d11->device : nullptr, cache, shaderCacheEnabled,
		nlsPreparationNoCompute, &shaderCompileWorker };
	const VpMotionWarmup::Controller::Outcome warm = motionWarmup.Frame(wanted && ready, contract, context);
	if (warm.fallbackChanged)
		SyncFallback(warm.fallback);
}

bool VpvHostAccess::ImplState::MotionEstimateHeld() const
{
	return VpMotionWarmup::Wanted(vpvSettings, vectorDemand.estimate) && !motionWarmup.AllowsEstimate();
}
