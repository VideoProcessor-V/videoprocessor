// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// P3-0 identity kit: a name=value dump of EVERY field of the renderer's settings struct (Bill fields
// first, then VP-V fields, each group in declaration order), used by RendererSettingsIdentityTests to
// prove that moving the VP-V settings out of LibplaceboVideoRenderer.cpp changes nothing. It names
// each field through `s.<name>`, so it compiles unchanged before and after the move (RendererSettings
// inherits the VP-V fields from RendererSettingsExtension). Included by LibplaceboVideoRenderer.cpp
// right after the RendererSettings definition (it needs that type); not a general header.

#include <ostream>
#include <string>
#include <type_traits>

namespace VpvSettingsDump
{
	// C++14: tag dispatch instead of if constexpr (the renderer projects set no LanguageStandard).
	inline void PutPlain(std::ostream& o, bool v) { o << (v ? 1 : 0); }
	template <class T> inline void PutPlain(std::ostream& o, const T& v) { o << v; }
	template <class T> inline void PutValue(std::ostream& o, const T& v, std::true_type) { o << static_cast<long long>(v); }
	template <class T> inline void PutValue(std::ostream& o, const T& v, std::false_type) { PutPlain(o, v); }

	template <class T> inline void Put(std::ostream& o, const char* name, const T& v)
	{
		o << name << '=';
		PutValue(o, v, std::is_enum<T>());
		o << '\n';
	}
}

inline void VpvDumpExtensionSettings(const RendererSettingsExtension& e, std::ostream& o);

template <class BillSettingsT>
inline void VpvDumpRendererSettings(const BillSettingsT& s, const RendererSettingsExtension& e, std::ostream& o)
{
	using VpvSettingsDump::Put;
	// Bill fields (declaration order)
	Put(o, "sdrTargetNits", s.sdrTargetNits);
	Put(o, "sdrBlackNits", s.sdrBlackNits);
	Put(o, "profileUpdateMode", s.profileUpdateMode);
	Put(o, "switchRefreshRate", s.switchRefreshRate);
	Put(o, "presentEveryVsync", s.presentEveryVsync);
	Put(o, "presentationQueueDepth", s.presentationQueueDepth);
	Put(o, "refreshRateSwitchMode", s.refreshRateSwitchMode);
	Put(o, "outputDisplayAdvanced", s.outputDisplayAdvanced);
	Put(o, "restorePreviousDisplayMode", s.restorePreviousDisplayMode);
	o << "allowedDisplayModes=";
	for (const auto& m : s.allowedDisplayModes) o << m.width << 'x' << m.height << 'p' << m.refreshRate.numerator << '/' << m.refreshRate.denominator << ',';
	o << "\n";
	Put(o, "outputDisplayProfile", s.outputDisplayProfile);
	Put(o, "outputDisplayMonitor", s.outputDisplayMonitor);
	Put(o, "scaleOsd", s.scaleOsd);
	Put(o, "statsOsdSizePercent", s.statsOsdSizePercent);
	Put(o, "quality", s.quality);
	Put(o, "toneMapping", s.toneMapping);
	Put(o, "gamutMapping", s.gamutMapping);
	Put(o, "peakDetection", s.peakDetection);
	o << "toneTuning=" << ToneMappingTuning::Fingerprint(s.toneTuning) << "\n";
	Put(o, "dynamicTarget", s.dynamicTarget);
	Put(o, "customToneMapping", s.customToneMapping);
	Put(o, "hasContrastRecovery", s.hasContrastRecovery);
	Put(o, "contrastRecovery", s.contrastRecovery);
	Put(o, "upscaler", s.upscaler);
	Put(o, "chromaUpscaler", s.chromaUpscaler);
	Put(o, "downscaler", s.downscaler);
	o << "motion=" << s.motion.Fingerprint() << "\n";
	Put(o, "debandStrength", s.debandStrength);
	Put(o, "deband", s.deband);
	Put(o, "sigmoid", s.sigmoid);
	Put(o, "dithering", s.dithering);
	Put(o, "displayBitDepth", s.displayBitDepth);
	Put(o, "outputPresentation", s.outputPresentation);
	Put(o, "outputRange", s.outputRange);
	Put(o, "outputTransportGamma", s.outputTransportGamma);
	Put(o, "outputGamma", s.outputGamma);
	Put(o, "calibrationLutInputGamma", s.calibrationLutInputGamma);
	Put(o, "calibrationLutInputTransfer", s.calibrationLutInputTransfer);
	Put(o, "hdrToneMapTargetGamma", s.hdrToneMapTargetGamma);
	Put(o, "sdrLutInputGamma", s.sdrLutInputGamma);
	Put(o, "configurationIdentity", s.configurationIdentity);
	Put(o, "placementConfigurationContract", s.placementConfigurationContract);
	Put(o, "configurationPath", s.configurationPath);
	Put(o, "sdrTargetPrimaries", s.sdrTargetPrimaries);
	Put(o, "reportBt2020ToDisplay", s.reportBt2020ToDisplay);
	Put(o, "assumeP3Mastering", s.assumeP3Mastering);
	Put(o, "sdrInputTransfer", s.sdrInputTransfer);
	Put(o, "sdrAdjustGamma", s.sdrAdjustGamma);
	Put(o, "outputDiagnostics", s.outputDiagnostics);
	Put(o, "diagnosticDisableShaderCache", s.diagnosticDisableShaderCache);
	Put(o, "subtitleBoxTest", s.subtitleBoxTest);
	Put(o, "subtitleCutPasteTest", s.subtitleCutPasteTest);
	o << "subtitleBoxPadding=" << s.subtitleBoxPadding.sides << ',' << s.subtitleBoxPadding.top << ',' << s.subtitleBoxPadding.bottom << "\n";
	o << "subtitlePaddingPolicy=" << s.subtitlePaddingPolicy.glyphRelative << ',' << s.subtitlePaddingPolicy.sidesPercent << ',' << s.subtitlePaddingPolicy.topPercent <<
		',' << s.subtitlePaddingPolicy.bottomPercent << ',' << s.subtitlePaddingPolicy.minimumHeadroomPixels << "\n";
	Put(o, "subtitleMoveInset", s.subtitleMoveInset);
	Put(o, "subtitleTextReductionPercent", s.subtitleTextReductionPercent);
	Put(o, "subtitleRoundedCorners", s.subtitleRoundedCorners);
	Put(o, "subtitleFloatBackground", s.subtitleFloatBackground);
	o << "subtitleBackgroundGuard=" << s.subtitleBackgroundGuard.enabled << "\n";
	Put(o, "subtitleTemporalFill", s.subtitleTemporalFill);
	Put(o, "subtitleSpatialFill", s.subtitleSpatialFill);
	Put(o, "subtitleMode", s.subtitleMode);
	o << "subtitleProfileSettings=";
	for (const auto& kv : s.subtitleProfileSettings) o << kv.first << '=' << kv.second << ';';
	o << "\n";
	Put(o, "subtitleProfileSelected", s.subtitleProfileSelected);
	Put(o, "subtitleHoldMs", s.subtitleHoldMs);
	Put(o, "subtitleNearBarDistance", s.subtitleNearBarDistance);
	Put(o, "subtitleDetectionOptimization", s.subtitleDetectionOptimization);
	Put(o, "subtitleScriptHint", s.subtitleScriptHint);
	Put(o, "subtitleCutPasteBackground", s.subtitleCutPasteBackground);
	{
		const auto& g = s.subtitleGeneratedGray;
		o << "subtitleGeneratedGray=" << g.color[0] << ',' << g.color[1] << ',' << g.color[2] << '|' << g.textColor[0] << ',' << g.textColor[1] << ',' << g.textColor[2] <<
			'|' << g.opacity << ',' << g.blurPixels << ',' << g.maxLuminance << '|' << g.borderColor[0] << ',' << g.borderColor[1] << ',' << g.borderColor[2] << '|' <<
			g.borderOpacity << ',' << g.borderWidth << "\n";
	}
	Put(o, "diagnosticDisableCompute", s.diagnosticDisableCompute);
	Put(o, "diagnosticForce8BitSdrSwapchain", s.diagnosticForce8BitSdrSwapchain);
	Put(o, "diagnosticAllowLimitedG22", s.diagnosticAllowLimitedG22);
	Put(o, "diagnosticAllowFullG22", s.diagnosticAllowFullG22);
	Put(o, "diagnosticVpOwnedDxgiPresenter", s.diagnosticVpOwnedDxgiPresenter);
	Put(o, "configuredScreenAspect", s.configuredScreenAspect);
	Put(o, "configuredScreenTarget", s.configuredScreenTarget);
	Put(o, "verticalAlignment", s.verticalAlignment);
	Put(o, "screenEdgePadding", s.screenEdgePadding);
	Put(o, "autoPictureAlignment", s.autoPictureAlignment);
	Put(o, "anamorphicScale", s.anamorphicScale);
	Put(o, "automaticSourceCrop", s.automaticSourceCrop);
	Put(o, "automaticSourceCropRequested", s.automaticSourceCropRequested);
	Put(o, "arOscillationProtectionMs", s.arOscillationProtectionMs);
	Put(o, "cropNarrowerContentToFillScreen", s.cropNarrowerContentToFillScreen);
	Put(o, "cropNarrowerContentAspectLimitConfigured", s.cropNarrowerContentAspectLimitConfigured);
	Put(o, "cropNarrowerContentAspectLimit", s.cropNarrowerContentAspectLimit);
	Put(o, "cropWiderContentToFillScreen", s.cropWiderContentToFillScreen);
	Put(o, "cropWiderContentAspectLimitConfigured", s.cropWiderContentAspectLimitConfigured);
	Put(o, "cropWiderContentAspectLimit", s.cropWiderContentAspectLimit);
	Put(o, "fixedCropAspectConfigured", s.fixedCropAspectConfigured);
	Put(o, "fixedCropAspect", s.fixedCropAspect);
	Put(o, "scopeSubtitleFit", s.scopeSubtitleFit);
	Put(o, "subtitleInPictureAspectMax", s.subtitleInPictureAspectMax);
	Put(o, "hdrPeakAnalysisPictureOnly", s.hdrPeakAnalysisPictureOnly);
	Put(o, "hdrPeakAnalysisMotionCompensation", s.hdrPeakAnalysisMotionCompensation);
	Put(o, "hdrPeakAnalysisHeightPercent", s.hdrPeakAnalysisHeightPercent);
	Put(o, "hdrPeakAnalysisPosition", s.hdrPeakAnalysisPosition);
	Put(o, "scopeSubtitleHoldMs", s.scopeSubtitleHoldMs);
	Put(o, "scopeSubtitleEngageDriftMs", s.scopeSubtitleEngageDriftMs);
	Put(o, "scopeSubtitleReleaseDriftMs", s.scopeSubtitleReleaseDriftMs);
	Put(o, "scopeSubtitlePaddingPixels", s.scopeSubtitlePaddingPixels);
	Put(o, "scopeSubtitleTargetBufferPixels", s.scopeSubtitleTargetBufferPixels);
	Put(o, "refreshRateCommandDelayMs", s.refreshRateCommandDelayMs);
	o << "refreshRateCommandRules=";
	for (const auto& r : s.refreshRateCommandRules) o << r.minimumRate << '-' << r.maximumRate << '=' << r.commandLine << ';';
	o << "\n";
	Put(o, "calibrationLutEnabled", s.calibrationLutEnabled);
	Put(o, "calibrationLutBt709Path", s.calibrationLutBt709Path);
	Put(o, "calibrationLutP3D65Path", s.calibrationLutP3D65Path);
	Put(o, "calibrationLutBt2020Path", s.calibrationLutBt2020Path);
	Put(o, "calibrationLutBt709PathRejected", s.calibrationLutBt709PathRejected);
	Put(o, "calibrationLutP3D65PathRejected", s.calibrationLutP3D65PathRejected);
	Put(o, "calibrationLutBt2020PathRejected", s.calibrationLutBt2020PathRejected);
	Put(o, "calibrationLutConstrainedBaseDirectory", s.calibrationLutConstrainedBaseDirectory);
	VpvDumpExtensionSettings(e, o);
}

inline void VpvDumpExtensionSettings(const RendererSettingsExtension& e, std::ostream& o)
{
	using VpvSettingsDump::Put;
	// VP-V fields (declaration order)
	Put(o, "presentEveryVsyncWithheld", e.presentEveryVsyncWithheld);
	Put(o, "motionEngine", e.motionEngine);
	Put(o, "saturation", e.saturation);
	Put(o, "dejudderStrength", e.dejudderStrength);
	Put(o, "dejudderStrengthEven", e.dejudderStrengthEven);
	Put(o, "dejudderEvenIncludes1001", e.dejudderEvenIncludes1001);
	Put(o, "dejudderMatchTolerance", e.dejudderMatchTolerance);
	Put(o, "dejudderFrameTrust", e.dejudderFrameTrust);
	Put(o, "occlusionMask", e.occlusionMask);
	Put(o, "repeatRenderReuse", e.repeatRenderReuse);
	Put(o, "dejudderGlobalPrior", e.dejudderGlobalPrior);
	Put(o, "dejudderMotionScaleLo", e.dejudderMotionScaleLo);
	Put(o, "dejudderMotionScaleHi", e.dejudderMotionScaleHi);
	Put(o, "dejudderVectorSmooth", e.dejudderVectorSmooth);
	Put(o, "dejudderTrustScale", e.dejudderTrustScale);
	Put(o, "dejudderOcclusionFill", e.dejudderOcclusionFill);
	Put(o, "dejudderEstCandidates", e.dejudderEstCandidates);
	Put(o, "dejudderEstLambda", e.dejudderEstLambda);
	Put(o, "dejudderEstQpel", e.dejudderEstQpel);
	Put(o, "dejudderEstStillZero", e.dejudderEstStillZero);
	Put(o, "dejudderEstGate", e.dejudderEstGate);
	Put(o, "dejudderEstSplit", e.dejudderEstSplit);
	Put(o, "dejudderEstSplitSad", e.dejudderEstSplitSad);
	Put(o, "dejudderMotionRolloff", e.dejudderMotionRolloff);
	Put(o, "dejudderRollLo", e.dejudderRollLo);
	Put(o, "dejudderRollHi", e.dejudderRollHi);
	Put(o, "dejudderRollFloor", e.dejudderRollFloor);
	Put(o, "dejudderObjectStrength", e.dejudderObjectStrength);
	Put(o, "dejudderTextureTolerance", e.dejudderTextureTolerance);
	Put(o, "dejudderGlobalTwo", e.dejudderGlobalTwo);
	Put(o, "dejudderRegionalHold", e.dejudderRegionalHold);
	Put(o, "dejudderCutHistogram", e.dejudderCutHistogram);
	Put(o, "dejudderSearchRange", e.dejudderSearchRange);
	Put(o, "dejudderConsistencyPx", e.dejudderConsistencyPx);
	Put(o, "dejudderFadeMatch", e.dejudderFadeMatch);
	Put(o, "dejudderFadeFloor", e.dejudderFadeFloor);
	Put(o, "dejudderVerify", e.dejudderVerify);
	Put(o, "dejudderVerifyShare", e.dejudderVerifyShare);
	Put(o, "dejudderPixelTrust", e.dejudderPixelTrust);
	Put(o, "dejudderLandingCheck", e.dejudderLandingCheck);
	Put(o, "nativeRgbIngest", e.nativeRgbIngest);
	Put(o, "dvTunnelGpuUnpack", e.dvTunnelGpuUnpack);
	Put(o, "dvTrims", e.dvTrims);
	Put(o, "dvToneMapping", e.dvToneMapping);
	Put(o, "dvCompareCaptureFolder", e.dvCompareCaptureFolder);
	Put(o, "dvTunnelFixes", e.dvTunnelFixes);
	// Declared at file scope in VpvRendererSettings.h (this header is included inside an anonymous namespace
	// in LibplaceboVideoRenderer.cpp, so out-of-line helpers must not be declared here).
	::VpvRendererSettings::PutDvFidelity(o, e.dvFidelity);
	Put(o, "dejudderPulldown", e.dejudderPulldown);
	Put(o, "dejudderPixelTrustLo", e.dejudderPixelTrustLo);
	Put(o, "dejudderPixelTrustHi", e.dejudderPixelTrustHi);
	Put(o, "dejudderLowRes", e.dejudderLowRes);
	Put(o, "dejudderEstimateAhead", e.dejudderEstimateAhead);
	Put(o, "capturePath", e.capturePath);
	Put(o, "captureUpload", e.captureUpload);
	Put(o, "profileValues", e.profileValues);
	Put(o, "sourceRange", e.sourceRange);
	Put(o, "sourceResolution", e.sourceResolution);
	Put(o, "sourceResolutionAutoMinConfidence", e.sourceResolutionAutoMinConfidence);
	Put(o, "sourceResolutionEvidenceShots", e.sourceResolutionEvidenceShots);
	Put(o, "sourceResolutionEvidenceSeconds", e.sourceResolutionEvidenceSeconds);
	Put(o, "fastObjects", e.fastObjects);
	Put(o, "fastObjectStormCeiling", e.fastObjectStormCeiling);
	Put(o, "debandVp", e.debandVp);
	Put(o, "lowBitrateHandling", e.lowBitrateHandling);
	Put(o, "ssimBitrateAware", e.ssimBitrateAware);
	Put(o, "ssimBitrateFloor", e.ssimBitrateFloor);
	Put(o, "motionAheadFrames", e.motionAheadFrames);
	Put(o, "opticalFlow", e.opticalFlow);
	Put(o, "opticalFlowGlobal", e.opticalFlowGlobal);
	Put(o, "opticalFlowGlobalFallback", e.opticalFlowGlobalFallback);
	Put(o, "opticalFlowCostTrust", e.opticalFlowCostTrust);
	Put(o, "opticalFlowFbCheck", e.opticalFlowFbCheck);
	Put(o, "opticalFlowOnDemand", e.opticalFlowOnDemand);
	Put(o, "motionEstimateAheadSpare", e.motionEstimateAheadSpare);
	Put(o, "interpolation", e.interpolation);
	Put(o, "interpolationFallback", e.interpolationFallback);
	Put(o, "interpolationFillGaps", e.interpolationFillGaps);
	Put(o, "sourceClass", e.sourceClass);
	Put(o, "intentContent", e.intentContent);
	Put(o, "intentContentHoldSeconds", e.intentContentHoldSeconds);
	Put(o, "intentMotion", e.intentMotion);
	Put(o, "intentMotionPolicy", e.intentMotionPolicy);
	Put(o, "intentMotionMin", e.intentMotionMin);
	Put(o, "intentMotionMinShotSeconds", e.intentMotionMinShotSeconds);
	Put(o, "intentEaseSeconds", e.intentEaseSeconds);
	Put(o, "ambientScreenReflect", e.ambientScreenReflect);
	Put(o, "ambientMaxBlackNits", e.ambientMaxBlackNits);
	Put(o, "ambientLuxDark", e.ambientLuxDark);
	Put(o, "ambientLuxLit", e.ambientLuxLit);
	Put(o, "ambientTauUpSeconds", e.ambientTauUpSeconds);
	Put(o, "ambientTauDownSeconds", e.ambientTauDownSeconds);
	Put(o, "appearance", e.appearance);
	Put(o, "appearanceStrength", e.appearanceStrength);
	Put(o, "appearanceRoom", e.appearanceRoom);
	Put(o, "appearanceScreenWhiteNits", e.appearanceScreenWhiteNits);
	Put(o, "appearanceScreenWhiteMeasured", e.appearanceScreenWhiteMeasured);
	Put(o, "appearanceHonourL11", e.appearanceHonourL11);
	Put(o, "saturationReplaced", e.saturationReplaced);
	Put(o, "saturationConfigured", e.saturationConfigured);
	Put(o, "intentBlack", e.intentBlack);
	Put(o, "intentDisplay", e.intentDisplay);
	Put(o, "interpolationGrain", e.interpolationGrain);
	Put(o, "debandVpGrainGuard", e.debandVpGrainGuard);
	Put(o, "debandVpGrainSplit", e.debandVpGrainSplit);
	Put(o, "debandVpExclusive", e.debandVpExclusive);
	Put(o, "detailPulseStabilise", e.detailPulseStabilise);
	Put(o, "detailPulseCap", e.detailPulseCap);
	Put(o, "detailPulseFast", e.detailPulseFast);
	Put(o, "textureRestore", e.textureRestore);
	Put(o, "textureRestoreCap", e.textureRestoreCap);
	Put(o, "cutSoftReset", e.cutSoftReset);
	Put(o, "dejudderSourceWarpCatmull", e.dejudderSourceWarpCatmull);
	Put(o, "nlsSamplingCatmull", e.nlsSamplingCatmull);
	Put(o, "temporalDither", e.temporalDither);
	Put(o, "pipelineOriginalPathway", e.pipelineOriginalPathway);
	Put(o, "pipelineOrder", e.pipelineOrder);
	Put(o, "pipelineSlotsOff", e.pipelineSlotsOff);
	Put(o, "calibrationLutStage", e.calibrationLutStage);
	Put(o, "calibrationLutStageConfigured", e.calibrationLutStageConfigured);
	Put(o, "hdrInference", e.hdrInference);
	Put(o, "pipelineEntranceOnce", e.pipelineEntranceOnce);
	Put(o, "frameAnalysisStore", e.frameAnalysisStore);
	Put(o, "resyncEvent", e.resyncEvent);
	Put(o, "entranceGpuDrain", e.entranceGpuDrain);
	Put(o, "ditherNeed", e.ditherNeed);
	Put(o, "pipelineSettingsProblems", e.pipelineSettingsProblems);
	Put(o, "billChoicesReplaced", e.billChoicesReplaced);
	Put(o, "rebaseKernelMatch", e.rebaseKernelMatch);
	Put(o, "sourceResolutionTextGuard", e.sourceResolutionTextGuard);
	Put(o, "sourceResolutionMixedGuard", e.sourceResolutionMixedGuard);
	Put(o, "sourceCodingFixes", e.sourceCodingFixes);
	Put(o, "sourceResolutionLatchFixes", e.sourceResolutionLatchFixes);
	Put(o, "sourceResolutionCutFixes", e.sourceResolutionCutFixes);
	Put(o, "sourceGeometryDetect", e.sourceGeometryDetect);
	Put(o, "sourceResolutionFrameBound", e.sourceResolutionFrameBound);
	Put(o, "activePictureStartupHold", e.activePictureStartupHold);
	Put(o, "sourceResolutionEngageMaxWait", e.sourceResolutionEngageMaxWait);
	Put(o, "sourceResolutionCrossfade", e.sourceResolutionCrossfade);
	Put(o, "sourceResolutionReleaseFade", e.sourceResolutionReleaseFade);
	Put(o, "pulldownFixes", e.pulldownFixes);
	Put(o, "timingContinuityFixes", e.timingContinuityFixes);
	Put(o, "cadenceClassFixes", e.cadenceClassFixes);
	Put(o, "motionHistoryFixes", e.motionHistoryFixes);
	Put(o, "vectorDemand", e.vectorDemand);
	Put(o, "engineOffForced", e.engineOffForced);
	Put(o, "queueTimingFixes", e.queueTimingFixes);
	Put(o, "generalRateFixes", e.generalRateFixes);
	Put(o, "efficiencyFixes", e.efficiencyFixes);
	Put(o, "renderAhead", e.renderAhead);
	Put(o, "dejudderGate", e.dejudderGate);
	Put(o, "renderAheadUtilisation", e.renderAheadUtilisation);
	Put(o, "renderAheadQueueCredit", e.renderAheadQueueCredit);
	Put(o, "dejudderHoldFeatherPx", e.dejudderHoldFeatherPx);
	Put(o, "dejudderHoldHysteresis", e.dejudderHoldHysteresis);
	Put(o, "dejudderBlockTaper", e.dejudderBlockTaper);
	Put(o, "dejudderTaperSad", e.dejudderTaperSad);
	Put(o, "ditherGrainToleranceScale", e.ditherGrainToleranceScale);
	Put(o, "fboFloat32", e.fboFloat32);
	Put(o, "preserveExtendedRange", e.preserveExtendedRange);
	Put(o, "extendedRangeMoreCases", e.extendedRangeMoreCases);
	o << "sdrTone=" << e.sdrTone.knee << ',' << e.sdrTone.headroom << ',' << e.sdrTone.kneeStart << ',' << e.sdrTone.kneeStrength << ',' << e.sdrTone.recovery << "\n";
	Put(o, "dejudderWarpRendered", e.dejudderWarpRendered);
	Put(o, "outputSegmentsMerged", e.outputSegmentsMerged);
	Put(o, "downscaleLight", e.downscaleLight);
	Put(o, "adaptiveDownscale", e.adaptiveDownscale);
	Put(o, "adaptiveUpscale", e.adaptiveUpscale);
	Put(o, "adaptiveUpscaleWBase", e.adaptiveUpscaleWBase);
	Put(o, "adaptiveUpscaleSuperresScale", e.adaptiveUpscaleSuperresScale);
	Put(o, "upscaleLight", e.upscaleLight);
	o << "adaptive=" << e.adaptive.wBase << ',' << e.adaptive.edgeLo << ',' << e.adaptive.edgeHi << ',' << e.adaptive.grainLo << ',' << e.adaptive.grainHi << ',' <<
		e.adaptive.grainFloor << ',' << e.adaptive.grainSmoothMs << ',' << e.adaptive.shadowBias << ',' << e.adaptive.chromaSsim << ',' << e.adaptive.antiring << ',' <<
		e.adaptive.grainMap << ',' << e.adaptive.grainMapSmoothMs << ',' << e.adaptive.faithfulOrtho << ',' << e.adaptive.faithfulAuto << ',' <<
		e.adaptive.cnnResidualStabilise << ',' << e.adaptive.ssimResidualStabilise << ',' << e.adaptive.residualGrainGuard << ',' << e.adaptive.residualCodingNoiseCodes <<
		',' << e.adaptive.float32Picture << ',' << e.adaptive.motionStrength << ',' << e.adaptive.motionSpeedLo << ',' << e.adaptive.motionSpeedHi << ',' <<
		e.adaptive.motionFloor << ',' << e.adaptive.motionSmoothMs << "\n";
	Put(o, "debandGrain", e.debandGrain);
	o << "edgeBlanking=" << e.edgeBlanking.left << ',' << e.edgeBlanking.top << ',' << e.edgeBlanking.right << ',' << e.edgeBlanking.bottom << "\n";
	Put(o, "dvDisplayMapping", e.dvDisplayMapping);
	Put(o, "dvPostDecodeDeband", e.dvPostDecodeDeband);
	Put(o, "hdr10Plus", e.hdr10Plus);
	Put(o, "latencyMode", e.latencyMode);
	Put(o, "tdGamesMode", e.tdGamesMode);
	Put(o, "temporalDetail", e.temporalDetail);
	Put(o, "tdLookaheadFrames", e.tdLookaheadFrames);
	Put(o, "tdLimitKappa", e.tdLimitKappa);
	Put(o, "tdMode", e.tdMode);
	Put(o, "tdOverlay", e.tdOverlay);
	Put(o, "tdSolver", e.tdSolver);
	Put(o, "tdQualitySignal", e.tdQualitySignal);
	Put(o, "tdStatsPooling", e.tdStatsPooling);
	Put(o, "tdAnchoredCarry", e.tdAnchoredCarry);
	Put(o, "tdSmoothWarp", e.tdSmoothWarp);
	Put(o, "tdHardFbGate", e.tdHardFbGate);
	Put(o, "tdChromaWeights", e.tdChromaWeights);
	Put(o, "tdSmoothGrainGuard", e.tdSmoothGrainGuard);
	Put(o, "tdSubpixelDebias", e.tdSubpixelDebias);
	Put(o, "tdEdgeUpsample", e.tdEdgeUpsample);
	Put(o, "tdNeighborhoodClamp", e.tdNeighborhoodClamp);
	Put(o, "tdRegionTailoring", e.tdRegionTailoring);
	Put(o, "tdBokehMatchDelta", e.tdBokehMatchDelta);
	Put(o, "tdRegionDeband", e.tdRegionDeband);
	Put(o, "tdHBandTopSigma", e.tdHBandTopSigma);
	Put(o, "grainSeparation", e.grainSeparation);
	Put(o, "grainSeparationStepdownShare", e.grainSeparationStepdownShare);
	Put(o, "grainSepRepeatGate", e.grainSepRepeatGate);
	Put(o, "grainSepNeighbours", e.grainSepNeighbours);
	Put(o, "grainSepDctShifts", e.grainSepDctShifts);
	Put(o, "grainSepKappa", e.grainSepKappa);
	Put(o, "sourceIdSaveSuspiciousClips", e.sourceIdSaveSuspiciousClips);
	Put(o, "outputDepth", e.outputDepth);
	Put(o, "upscaleRoute", e.upscaleRoute);
	Put(o, "upscaleSharp", e.upscaleSharp);
	Put(o, "upscaleSafe", e.upscaleSafe);
	Put(o, "upscaleSharpAntiring", e.upscaleSharpAntiring);
	Put(o, "vpvCameraSnapshot", e.vpvCameraSnapshot);
	Put(o, "vpvSkeletonSnapshot", e.vpvSkeletonSnapshot);
}
