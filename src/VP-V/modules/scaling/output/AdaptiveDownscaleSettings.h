// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <VP-V/modules/scaling/shared/KernelTable.h>

#include <string>

// Pure-CPU settings struct shared by AdaptiveDownscale.h and VpvRendererFields.h
// without pulling in libplacebo or GPU pass headers. Pure C++14.
namespace AdaptiveDownscale
{
	struct Settings
	{
		float wBase = 1.0f;
		float edgeLo = 8.0f, edgeHi = 40.0f;       // 8-bit codes (gradient)
		float grainLo = 2.0f, grainHi = 8.0f;      // 8-bit codes (Laplacian energy)
		float grainFloor = 0.4f;
		float grainSmoothMs = 1000.0f;
		float shadowBias = 0.5f;
		bool chromaSsim = false;                   // true: blend R, G, B fully
		float antiring = 0.5f;                     // the faithful branch's anti-ringing
		bool grainMap = true;                      // 8-3: per-block map from the vectors where available
		float grainMapSmoothMs = 500.0f;
		// Owner 2026-10-13 efficiency: the faithful branch as two separable
		// Lanczos passes instead of the polar ewa_lanczossharp.
		bool faithfulOrtho = false;
		// adaptive_faithful auto (owner 2026-10-16): polar where both axes shrink alike, the
		// separable (1D) filter when they differ by more than 10 % - a circular polar footprint
		// would soften the axis that should stay sharp (one-axis or anamorphic scaling).
		bool faithfulAuto = true;   // the default since 2026-10-16 (owner: Auto or 1D)
		// Stage 12 §2c / delta 15 S8-1 (owner 2026-10-15): the CNN's (upscale)
		// and SSIM's (downscale) added detail held along the de-judder's
		// trusted vectors (a one-pole over ~3 frames), so it does not shimmer;
		// the faithful part untouched; untrusted blocks, no vectors or NLS:
		// this frame's residual (today's output).
		bool cnnResidualStabilise = true;
		bool ssimResidualStabilise = true;
		// residual_stabilise_grain_guard (owner 2026-10-17: grain is never averaged away;
		// grain audit): the hold limited to the coding-artefact band - blocks the grain term
		// marks as grain pass this frame's residual through, the held change is clamped to
		// the expected coding-noise RMS (residualCodingNoiseCodes, when there is a bitrate
		// reading) and the previous residual is fetched by texel, not bilinear. off = the
		// 2026-10-15 one-pole, byte for byte.
		bool residualGrainGuard = true;
		// Set per frame by the renderer from the bitrate-quality reading
		// (GrainPreserve::CodingNoiseCodes; 8-bit codes); 0 = no reading, no clamp.
		float residualCodingNoiseCodes = 0.0f;
		// Audit 2026-10-16: the faithful branch's textures (they become the
		// picture) in 32-bit float. Set by the renderer from its rgba32f FBOs'
		// effective state (fbo_float32); falls back to 16-bit float when the
		// GPU has no suitable rgba32f format. Precision only, no switch.
		bool float32Picture = true;
		// Motion-adapted blend (owner 2026-10-31; continuum strength [0, 1], 0 = standard unadapted blend):
		// the sharper branch's weight (SSIM on a downscale, the CNN on an upscale) kept where
		// the content is steady and confidently tracked and lowered towards the faithful branch
		// on motion-boundary shear, fast rigid pans, or low confidence. Per 16x16 block once per source
		// frame: target = floor + (1 - floor) x conf x (1 - max(smoothstep(speed_lo, speed_hi, shear_speed),
		// smoothstep(2*speed_hi, 4*speed_hi, speed))); bilinear temporal advection along the vector with
		// asymmetric fast-attack (tau/4) / smooth-release (tau) one-pole; bilinear between block centres
		// in the blend; mf = 1 - motionStrength x (1 - mapFactor).
		float motionStrength = 0.0f;     // 0 = off (standard blend), 1 = full motion-adapted blend
		float motionSpeedLo = 0.1f;      // picture heights per second: full sharper-branch weight below
		float motionSpeedHi = 0.4f;      // picture heights per second: the floor above
		float motionFloor = 0.0f;        // the factor on fast / untrusted motion (0 = faithful only)
		float motionSmoothMs = 250.0f;
		// SC-06 / refs/123 N1.2: shared hybrid branch settings (mirrored by VpvRendererSettings).
		std::string upscaleSharp = "lanczos3";
		std::string upscaleSafe = ScalerKernels::kDefaultAliasSafeToken;
		double upscaleSharpAntiring = 0.5;
	};

	inline bool operator==(const Settings& a, const Settings& b)
	{
		return a.wBase == b.wBase && a.edgeLo == b.edgeLo && a.edgeHi == b.edgeHi && a.grainLo == b.grainLo &&
			a.grainHi == b.grainHi && a.grainFloor == b.grainFloor && a.grainSmoothMs == b.grainSmoothMs &&
			a.shadowBias == b.shadowBias && a.chromaSsim == b.chromaSsim && a.antiring == b.antiring &&
			a.grainMap == b.grainMap && a.grainMapSmoothMs == b.grainMapSmoothMs && a.faithfulOrtho == b.faithfulOrtho && a.faithfulAuto == b.faithfulAuto &&
			a.cnnResidualStabilise == b.cnnResidualStabilise && a.ssimResidualStabilise == b.ssimResidualStabilise &&
			a.residualGrainGuard == b.residualGrainGuard &&
			a.residualCodingNoiseCodes == b.residualCodingNoiseCodes &&
			a.float32Picture == b.float32Picture &&
			a.motionStrength == b.motionStrength && a.motionSpeedLo == b.motionSpeedLo && a.motionSpeedHi == b.motionSpeedHi &&
			a.motionFloor == b.motionFloor && a.motionSmoothMs == b.motionSmoothMs &&
			a.upscaleSharp == b.upscaleSharp &&
			a.upscaleSafe == b.upscaleSafe &&
			a.upscaleSharpAntiring == b.upscaleSharpAntiring;
	}
}
