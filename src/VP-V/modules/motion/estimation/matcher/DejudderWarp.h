// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/gpu.h>
#include <libplacebo/log.h>
#include <libplacebo/dispatch.h>

#include <cstdint>
#include <map>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/NvOpticalFlow.h>
#include <VP-V/core/lib/GeneralRate.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/motion/estimation/matcher/MatcherPyramidSource.h>

namespace MotionAhead { struct Flow; }
namespace CameraModel { struct GuidanceFrame; }
namespace VpSceneCamera
{
	class SceneCameraEngine;
	struct SceneCameraRecord;
	struct SilentReasonCounts;
	struct TimingTelemetry;
	enum class CorrectionMode : uint8_t;
	enum class TrustOption : int32_t;
	enum class PairPictureStatus : uint8_t;
}
namespace VpSkeleton
{
	class SkeletonMemo;
}
namespace VpMotion
{
	struct P2PairRecord;
}
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Stage 6 (6a): the de-judder's motion matcher and warp, as a standalone GPU
// component. The renderer runs it from Stage 6b (estimate in 6b-1, extra
// presents in 6b-2).
//
// Given two consecutive source frames A and B as planar YCbCr textures (the
// renderer's upload planes: a Y plane and an interleaved CbCr plane, 4:2:2
// or 4:2:0), it
//   1. estimates block motion A->B and B->A on half-resolution luma
//      (8x8 blocks at half resolution = 16x16 source pixels). A three-level
//      pyramid: a full search at 1/32 resolution; at 1/8, half-texel steps
//      within +-3 of zero and of the 1/32 result; at half resolution, whole
//      pixels within +-3 of both 1/8 results and +-2 of zero, then half a
//      pixel. Carrying both candidates down means a poor coarse guess (small
//      pictures, flat areas) is outvoted by the exact match, not followed.
//      Note: libplacebo reports a rejected pass (for example the same
//      texture bound twice) only in its log, not as a failed dispatch, so
//      every pass here binds each texture once,
//   2. marks each block trusted when its match error is within
//      `matchTolerance` and the two directions agree within
//      `consistencyPixels` (half-resolution pixels) - otherwise it is an
//      occlusion or a bad match,
//   3. counts the trusted blocks on the GPU (frame trust): below
//      `minTrustedShare` the whole frame is held (a cut between A and B),
//   4. warps A's planes by `shift` times the A->B motion (shift = s * delta:
//      strength times the refresh's position after A, in source frames).
//      Untrusted blocks are a hard hold of A's own pixels - never a blend -
//      and samples that fall outside the picture clamp to its edge.
// Everything downstream (scaling, colour, NLS, LED, shaders, dither) then
// renders the warped planes exactly as it would render A.
namespace Dejudder
{
	// GLSL: `bool field_vector(vec2 source_pos, out vec2 v)`, the warp's
	// vector rule (bilinear between trusted block centres; the position's own
	// block decides hold; the whole frame holds below min_trusted_share).
	// Needs the samplers `field` and `frame_trust` and the float
	// `min_trusted_share`. Shared with Stage 6d's rendered warp.
	const char* FieldVectorGlsl();
	// 11a E2: the same rule reading the sub-field (`sub_field` sampler) where
	// the split flag marks a block split; parent blocks as before.
	const char* FieldVectorGlslSplit();
	// M6: `vec2 field_vector_all(vec2 source_pos)` (sampler `field`): every
	// block's vector, or with PIXEL_TRUSTED_VECTORS defined only trusted
	// blocks' (a failed block follows its trusted neighbours).
	const char* FieldAllGlsl();
	// Ensures taper_sad strictly exceeds matchTolerance so smoothstep(taper_tol, taper_sad, sad) never divides by <= 0.
	inline float EffectiveTaperSad(float matchTolerance, float configuredTaperSad)
	{
		const float fallback = 2.0f * matchTolerance;
		const float raw = configuredTaperSad > 0.0f ? configuredTaperSad : fallback;
		return raw > matchTolerance + 1e-3f ? raw : matchTolerance + 1e-3f;
	}
	// Test-only (C6-2 U24 golden text): the median header of the second sweep and the D3 smoothing header,
	// both built from core/RobustStatsShaders.h kMedianUpper9Glsl.
	const char* SweepMedianGlslForTest();
	const char* SmoothHeaderGlslForTest();

	// Pure host gate decision for NoteLaneAheadHost / P3 post-present spare-slot callback:
	//   - P2-2: invalid motion_estimate_ahead_spare tokens resolve to Off (never Auto -> On);
	//   - P1-9: standalone matched-rate P3 ahead consumers (!dejudderExtrasAllowed) run no source-plane
	//           extra warps, so dejudderWarpRendered=false does not block registration or execution;
	//   - P0-2: when dejudderExtrasAllowed && dejudderWarpRendered, Stage 6d source-warp fallback
	//           (!dejudderGeometryValid) holds off luma-only ahead estimates to preserve chroma warp state;
	//   - P1-2: callback refuses while MotionEstimateHeld() holds unwarmed shader contracts.
	struct LaneAheadHostGateInput
	{
		const char* keyText = "auto";
		bool autoAccepted = VpMotion::LaneAhead::kAutoAccepted;
		bool dejudderWarpRendered = true;
		bool interpolating = false;
		bool dejudderExtrasAllowed = false;
		bool dejudderGeometryValid = false;
		bool dejudderActiveWithMatcher = false;
		bool originalPathway = false;
		bool motionEstimateHeld = false;
		bool vpTimelineActive = false;
		size_t vpPlannedDrawIndex = 0;
		size_t vpPlannedPhaseCount = 0;
		bool repeatNextQueued = false;
	};

	struct LaneAheadHostGateVerdict
	{
		bool keyValid = false;
		bool keyOn = false;
		bool stageAllowsRegistration = false;
		bool wanted = false;
		bool liveOutputsHeld = false;
		bool callbackMayEstimate = false;
		std::string effectiveKey = "off";
	};

	inline LaneAheadHostGateVerdict EvaluateLaneAheadHostGate(const LaneAheadHostGateInput& in)
	{
		LaneAheadHostGateVerdict v;
		VpMotion::LaneAhead::SpareKey parsedKey = VpMotion::LaneAhead::SpareKey::Off;
		v.keyValid = in.keyText != nullptr && VpMotion::LaneAhead::ParseKey(in.keyText, parsedKey);
		if (!v.keyValid)
			parsedKey = VpMotion::LaneAhead::SpareKey::Off;
		v.keyOn = v.keyValid && VpMotion::LaneAhead::KeyOn(parsedKey, in.autoAccepted);
		v.stageAllowsRegistration = !in.dejudderExtrasAllowed || (in.dejudderWarpRendered && !in.interpolating);
		v.wanted = v.keyOn && v.stageAllowsRegistration && !in.originalPathway && !in.motionEstimateHeld;
		v.effectiveKey = (v.keyValid && v.stageAllowsRegistration) ? std::string(in.keyText) : std::string("off");
		const bool timelineOrRepeatHeld = in.repeatNextQueued ||
			(in.vpTimelineActive && (in.vpPlannedPhaseCount == 0 || in.vpPlannedDrawIndex < in.vpPlannedPhaseCount));
		const bool stage6dSourceFallback = in.dejudderExtrasAllowed && in.dejudderWarpRendered &&
			in.dejudderActiveWithMatcher && !in.dejudderGeometryValid;
		v.liveOutputsHeld = timelineOrRepeatHeld || stage6dSourceFallback || in.motionEstimateHeld;
		const bool stageSafeAtCallback = !in.dejudderExtrasAllowed ||
			(in.dejudderWarpRendered && !in.interpolating && in.dejudderGeometryValid);
		v.callbackMayEstimate = !in.originalPathway && !in.motionEstimateHeld &&
			stageSafeAtCallback && !timelineOrRepeatHeld;
		return v;
	}


	struct Planes
	{
		pl_tex luma = nullptr;     // Y, one component
		pl_tex chroma = nullptr;   // CbCr interleaved, two components
		int chromaShiftX = 1;      // log2 horizontal subsampling (1 for 4:2:x)
		int chromaShiftY = 0;      // log2 vertical subsampling (0 for 4:2:2, 1 for 4:2:0)
		// The source's luma range (delta 5, D5-3): full-range luma is
		// measured in limited-range-equivalent codes (219 per unit, not
		// 255), so matchTolerance means the same for both.
		bool fullRange = false;
		// The source frame's number (0 = unknown): a pair whose A is the last
		// pair's B reuses B's uncorrected half-size luma and pyramid (exact).
		uint64_t sequence = 0;
	};

	struct Settings
	{
		// Mean absolute luma difference per sample (8-bit code units) up to
		// which a block's match is trusted.
		float matchTolerance = 3.0f;
		// Forward and backward vectors must agree within this many
		// half-resolution pixels.
		float consistencyPixels = 1.0f;
		// Search range at the top of the pyramid, in 1/32-resolution texels
		// (+-3 = +-96 source pixels per source frame, plus the refinements).
		int coarseRange = 3;
		// Frame trust (6b-2): below this share of trusted blocks the whole
		// frame is held (a cut between A and B). Measured and applied on the
		// GPU; no read-back.
		float minTrustedShare = 0.25f;
		// Refinements (docs/VP-build-plan-refinements.md). The defaults here
		// are off (the matcher as before); the renderer's keys default on.
		// D1: a whole-frame translation (1/32 then 1/8 resolution) becomes an
		// extra search start for every block when it is confident.
		bool globalPrior = false;
		// D3: a trusted block more than 1 source pixel from the median of the
		// trusted vectors around it takes the median; an untrusted block whose
		// 7+ trusted neighbours agree (within 0.5 px) takes their median when
		// its own match there is within matchTolerance.
		bool vectorSmooth = false;
		// D2: strength x ramp(mean trusted |v|, lo, hi) source px per source
		// frame (hi 0 = off). D4: x ramp(trusted share, minTrustedShare,
		// trustScaleFull) (0 = off). The product changes by at most
		// strengthRate per source frame; a cut (share below minTrustedShare)
		// still holds at once and restarts the ramp from 0. Applied on the GPU
		// (FrameTrust().g), by both warps.
		float motionScaleLo = 0.25f;
		float motionScaleHi = 0.0f;
		float trustScaleFull = 0.0f;
		float strengthRate = 0.25f;
		// D5 (experiment, source warp only): a held position whose block of B
		// is new content (uncovered) is taken from B along B's own motion
		// instead of held.
		bool occlusionFill = false;
		// Stage 11a, estimator-lite (docs/VP-stage11a-estimator-lite.md):
		// E1 a second fine sweep scoring the block's own result, its eight
		// neighbours' (from the first sweep), its previous-frame vector and
		// the global vector by SAD + estLambda x |v - median(neighbours)|
		// (codes per source pixel), then half-pel; the first sweep also tries
		// the previous-frame vector. E3 one quarter-pel step on trusted blocks.
		// E4 (with the global prior): when the global vector and the previous
		// frame's mean trusted |v| are both below motionScaleLo, both sweeps
		// keep the previous frame's vectors (decided on the GPU, no read-back).
		bool estCandidates = false;
		float estLambda = 0.5f;
		bool estQpel = false;
		// Identical blocks (A and B bit-identical) get exactly the zero vector, trusted
		// (dejudder_est_still_zero; bug hunt 2026-10-25). false: the searches' vectors as before.
		bool estStillZero = false;
		bool estGate = false;
		// E2: blocks whose best search SAD (per sample) exceeds estSplitSad
		// (0 = matchTolerance) split into four 8x8-source-pixel sub-blocks,
		// each searched (parent and neighbour starts, +-2 px, half-pel) with
		// its own consistency trust, into SubField(). The split flag there
		// (w = 1) is the single source of granularity: the warps, the
		// occlusion pass and the grain-error pass read the sub-field where it
		// is set. Off: nothing allocated or bound; every consumer as before.
		bool estSplit = false;
		float estSplitSad = 0.0f;
		// Delta 9 (docs/VP-delta-8-9-10.md), synthesis-lite; off here, the
		// renderer's keys set them. H1: where a warped block meets a held one,
		// the warp fades to the unwarped A over this many output pixels on the
		// warped side (0 = a hard edge). H2: a block changes between warp and
		// hold only after this many consecutive source frames say so; a cut
		// holds everything at once (1 = off). H3: blocks whose match lies
		// between matchTolerance and taperSad (0 = 2 x tolerance) warp at a
		// strength ramped down by their SAD instead of holding (experiment).
		float holdFeatherPx = 0.0f;
		int holdHysteresis = 1;
		bool blockTaper = false;
		float taperSad = 0.0f;
		// Delta 14 (docs/VP-delta-14-soe-rules.md), against the soap-opera
		// look; off = D2 exactly. R-A: the strength also falls above a fast
		// pan, from 1 at rollLo to rollFloor at rollHi (source px per source
		// frame of the frame's motion: D1's global vector when reliable, else
		// the trusted blocks' mean), with D2's rate limit and cut hold. R-B:
		// the warps apply v_global + objectStrength x (v - v_global), the camera
		// smoothed fully and motion within the frame by objectStrength
		// (1 = off; without a reliable global vector the whole vector is
		// scaled). The occlusion mask and the grain map read the true field.
		bool motionRolloff = false;
		float rollLo = 8.0f;
		float rollHi = 24.0f;
		float rollFloor = 0.25f;
		float objectStrength = 1.0f;
		// Allocate host-readable outputs (tests only).
		bool hostReadable = false;
		// Owner 2026-10-13 efficiency (dejudder_low_res: off | search | all, all
		// by default in the renderer): for sources wider than 1920 the costly searches (global
		// motion, the block search, the second sweep) run one level coarser,
		// on the half-resolution luma, and their vectors are scaled back to the
		// source's 16-pixel block grid; consistency, quarter-pel, smoothing,
		// split, trust, hysteresis, occlusion and grain run at full resolution
		// as before. Every consumer reads the same accessors.
		// lowResAll: every pass at the coarser level (the trust, the field and
		// the sub-field scaled back); the dither's occlusion and the grain
		// measure are still made per 16 source pixels from the scaled-back
		// searches.
		bool lowRes = false;
		bool lowResAll = false;
		// Motion fixes (owner 2026-10-13 night, after the failure map; planner
		// answers docs/VP-review-2026-10-13-night-answers.md); all off here.
		// M1 texture tolerance: a block's match is good up to matchTolerance +
		// textureTolerance x its texture (the mean absolute neighbour
		// difference of A's half-resolution luma over the block, codes): fine
		// texture, grain and water raise the error of a correct match (0 = off).
		float textureTolerance = 0.0f;
		// M2 two global candidates: D1's best and the best away from it (the
		// background and the subject) both start every block's search, used
		// whether or not D1 is confident (the block's own match decides).
		bool globalTwo = false;
		// M3 regional hold: below minTrustedShare a frame is held whole only
		// when it is a cut (its 1/32 luma histogram changed by more than
		// cutHistogram, L1 of the normalised histograms, 0..2, or under 5%
		// trusted); otherwise its trusted blocks warp and the rest hold, and
		// D4 ramps from 0. FrameTrust().r is then the share the holds use.
		bool regionalHold = false;
		float cutHistogram = 0.3f;
		// M4 fades (planner Q11): when the frame's brightness changes smoothly
		// and globally (the 1/32 mean moves at least 0.75 code in the same
		// direction as the last pair's, less than 24: not a jump or a flash),
		// B's pyramid is matched after a global gain and offset (A's mean and
		// spread), and the strength is at most fadeFloor (a fading scene is not
		// where judder is noticed). A one-frame flash fails the test and holds.
		bool fadeMatch = false;
		float fadeFloor = 0.25f;
		// M5 verification (owner 2026-10-13 night: "if we over trust, back
		// track"): each trusted block predicts B from A pixel by pixel with the
		// vectors the warp will use (bilinear between trusted block centres);
		// more than verifyShare of its pixels off by more than verifyFactor x
		// matchTolerance (codes) withdraws its trust. Catches a block whose
		// average passed but whose pixels do not move together (an edge, an
		// uncovering, a partial wrong match).
		bool verifyPixels = false;
		float verifyShare = 0.2f;
		float verifyFactor = 3.0f;
		// M6 pixel trust (owner 2026-10-13 night, after the RAFT ceiling: the
		// block-level yes/no is the gap): every block's vector is used
		// (bilinear between all block centres) and each half-resolution pixel
		// of A gets a weight from how well it predicts B with that vector (the
		// 3x3 mean absolute error: 1 up to pixelTrustLo x matchTolerance, 0
		// from pixelTrustHi x); the source warp blends the moved pixel with the
		// hold by that weight. A cut still holds the whole frame. Source warp
		// only (the rendered warp keeps the block decision).
		bool pixelTrust = false;
		float pixelTrustLo = 1.0f;
		float pixelTrustHi = 2.5f;
		// Two tiers: pixels of blocks that failed the block test use these
		// (stricter) instead; 0 = the same as the trusted blocks'.
		float pixelTrustLoUntrusted = 0.0f;
		float pixelTrustHiUntrusted = 0.0f;
		// The landing check (owner 2026-10-14; with pixelTrust, both warps):
		// a looked-up source pixel counts only if its own motion carries it
		// back to the output position within this many source pixels; 0 = off.
		// Real clips: damaged tiles to a third for about half a point of the
		// judder removed (docs/VP-stage11b-learned-candidates.md).
		float landingCheck = 0.0f;
		// dejudder_source_warp_filter (owner 2026-10-17: grain is never averaged away): the
		// source warp samples A (and the fill's B) with Catmull-Rom instead of the hardware's
		// bilinear filter, which keeps only 0.62x of white grain at a 0.25 px shift and 0.5x
		// at 0.5 px. false = bilinear (the established output). Integration 2026-10-17: the
		// faithful path is the object's default as well as the profile's. The rendered warp
		// is Catmull-Rom already.
		bool sourceWarpCatmull = true;
		// General scaling (owner 2026-10-14: nothing tied to a resolution or a
		// rate). referenceHeight > 0: the pixel-valued settings (the D2 motion
		// scale, the roll-off, the landing check, the source warp's feather)
		// are given for a picture of that many lines and scaled to the input's
		// height, and the coarse search range is given for a 1080-line working
		// picture and scaled to the height the search runs at. < 0: the search
		// range only (a low-resolution inner, whose pixel values the outer has
		// scaled). 0: everything as given (direct use, the tests).
		float referenceHeight = 0.0f;
		// sourceHz > 0: strengthRate, holdHysteresis and the fade window are
		// given per frame at referenceRateHz and converted to this rate.
		double sourceHz = 0.0;
		double referenceRateHz = 24000.0 / 1001.0;
		// Fixed-constant batch B4 (2026-10-18, general_rate_fixes): the matcher's remaining pixel
		// distances follow its working height - the forward/backward consistency (and the optical-flow
		// engine's FB tolerance) by GeneralScale::AboveReference (unchanged up to 2160 lines), the
		// camera refinement's window continuously (DejudderPolicy::CameraWindowPixels(height)) instead
		// of a step at the half-search threshold (about 1527 lines). false = the legacy values.
		bool generalRates = true;
		// Black bars (owner 2026-10-14): only blocks inside the picture count.
		// Blocks outside it (letterbox / pillarbox bars) are untrusted (they
		// stay still and the warp interpolates only between picture blocks),
		// and the frame trust share, the cut histogram and the fade test are
		// taken over the picture alone - otherwise flat bars, trusted with
		// zero motion, keep the share above the cut threshold. The picture is
		// the renderer's detected active picture when known (SetPictureArea),
		// else the near-black full rows and columns at the frame's edges.
		bool pictureArea = true;
		// Motion source (owner 2026-10-14, experimental, off): the NVIDIA
		// optical flow engine's vectors (both directions, 4x4 grid on the
		// half-size picture; the median of a block's four) instead of the
		// block searches, re-scored per block and judged by the same trust
		// checks. Falls back to the searches where the engine is missing.
		// SK-MV (doc 83, MV2): the matcher opens NO engine of its own any more - the look-ahead producer is the ONE NvOpticalFlow session
		// per device and the pair it published (P2) is the engine's input here (SetExternalFlow). With no pair for an estimate the block
		// searches run (the P2m path), and the host shows it.
		bool opticalFlow = false;
		int opticalFlowPreset = 1;   // 0 slow, 1 medium, 2 fast; unused since SK-MV (the producer's preset is fixed: slow); kept for the tests
		// docs/VP-nvof-ahead.md (2026-10-16 corpus): the engine's vector as one more
		// candidate in the matcher's refinement (each block keeps whichever predicts B
		// best, then the half-pixel step) - true; false = the engine instead of the
		// searches (coarser: 88-95% of the matcher's removal on the corpus).
		bool opticalFlowCandidate = true;
		// With the candidate mode: the engine's vectors seed the refinement in place of
		// the first sweep's searches (the coarse pyramid search skipped - the saving),
		// the refinement, the half-pixel step and the trust tests unchanged. The default
		// (corpus 2026-10-16: 99.8-100% of the matcher's removal, the cut held; live 4K
		// matcher 7.5 -> 5.5 ms on the laptop; the candidate mode 12.0 ms for +0.2%).
		bool opticalFlowSeed = true;
		// Planner Q1 (2026-10-16): with the seed and a pair computed ahead, the whole frame's
		// motion (D1) from the engine's field (worked out on the producer's worker) instead
		// of the global search; the search stays the fallback (no pair ahead, no engine).
		bool opticalFlowGlobal = true;
		// With opticalFlowGlobal: the global search runs instead when the engine's
		// whole-frame motion is not clear (too few confident cells agree: ambiguity >= 0.9,
		// OpticalFlowTrust::GlobalUsable); false = the engine's value even then (before
		// 2026-10-17).
		bool opticalFlowGlobalFallback = true;
		// The engine's extras as trust inputs (OpticalFlowTrust.h), for a pair computed
		// ahead: the cost per block (a high cost lowers the block's trust) and the engine's
		// own forward/backward consistency per cell (inconsistent cells lower it). Both
		// raise the block's match error in the consistency pass by (1 - weight) x twice the
		// pass limit, where the final vector is the engine's (within a half-size pixel);
		// missing extras (an older driver, the render-time engine, the searches) change
		// nothing.
		// corpus 2026-10-17: no measured benefit on real clips (cost trust identical; fb check trades removal for damage) - off by default, owner gate
		bool opticalFlowCostTrust = false;
		bool opticalFlowFbCheck = false;
		// Unused since SK-MV (no render-time engine to read back; a pair computed ahead carries its own whole-frame motion).
		bool opticalFlowGlobalReadback = false;
		// Hunt 2 fix group 5 (motion_history_fixes; the renderer's key defaults on, the
		// object's default is the matcher as before): a pair not chained to the last
		// estimated one (its A is not that pair's B) starts the temporal history over
		// (04 M1), and ForgetHistory also forgets the D2/D4 strength state (04 L2).
		bool historyFixes = false;
		// The vectors M6 uses: true = only trusted blocks' (bilinear between
		// trusted centres; a failed block can only follow its trusted
		// neighbours, never its own vector); false = every block's. The
		// latter drags content from far away where a failed match's vector is
		// junk and the picture is smooth (seen on fast motion).
		bool pixelTrustedVectors = true;
		// With trusted vectors: a failed block's own vector is also used when
		// the block is detailed (mean absolute neighbour difference of A's
		// half-resolution luma at least pixelOwnTexture codes: there the pixel
		// check can tell a wrong vector) and its match error is at most
		// pixelOwnError x matchTolerance (0 = off: trusted blocks only).
		float pixelOwnTexture = 0.0f;
		float pixelOwnError = 3.0f;
		// How a partial weight applies: true = the pixel moves that share of
		// its motion (no double image; the same in both warps); false = a
		// crossfade of the moved and the held pixel.
		bool pixelTrustMotion = true;
		// Planner D1 (2026-10-14): the damage left with R-A on sits in fast
		// motion, where a partial move to a slightly wrong place still shows.
		// Above pixelFastFrom source px per source frame the pixel weights'
		// thresholds shrink, to pixelFastFloor x at pixelFastFrom x 4 (0 = off):
		// fast content must predict B more exactly to move.
		float pixelFastFrom = 0.0f;
		float pixelFastFloor = 0.4f;
		// CAMERA-BUILD-SPEC-2: scene camera model inside the motion stage (default false here so
		// standalone matcher unit tests stay unchanged; MatcherSettingsFromProfile copies profile.sceneCameraModel).
		bool sceneCamera = false;
	};

	// The warp-side defines for the given settings (SPLIT, FEATHER, TAPER) in
	// front of the field-vector rule; the variables feather_px, taper_tol and
	// taper_sad are needed when FEATHER / TAPER are on.
	// camera: the warp binds `camera` (MotionWarp::Camera()) for R-B.
	std::string WarpHeader(const Settings& settings, bool split, bool camera = false);

	// SK-MV pass-through (TEMPORARY until P5c): where the renderer reads the matcher's field set through the SHARED view (the motion
	// segment's published pair) instead of through the matcher's members. Optional: unbound (the default, every test, the Original pathway)
	// the accessors return their own members, byte-identical. Render thread only; the pointers are valid until the next estimate (live set)
	// or until the next snapshot (snapshot set, held by a generation lease: see SnapshotLease below).
	class IFieldSource
	{
	public:
		// ONE pair's set: every accessor answers from the same Set, so the field, the trust, the sub-field and the grain map always come
		// from the same pair (from, to are that pair's source sequences).
		struct Set
		{
			pl_tex field = nullptr, frameTrust = nullptr, subField = nullptr, grainError = nullptr;
			pl_tex cameraAux = nullptr;   // CAMERA-BUILD-SPEC-2 s6: stated error (.r) + marks (.g, bits 1|2|4|8)
			int auxCellSizePx = 16;       // Order prep item c: cell size in source px (16 in V1; future joint pass may use 8)
			uint64_t from = 0, to = 0;
		};
		virtual ~IFieldSource() {}
		// The live set of the last estimated pair when it is published and still valid (epoch current, not retracted); false otherwise
		// (the accessor then returns its own member). A valid set carries the same textures the members hold.
		virtual bool LiveFieldSet(Set& set) const = 0;
		// The matcher copied the live set into its snapshot textures (SnapshotForWarp, which succeeded): `copies` holds the snapshot
		// textures (grainError unused) and `generation` is the matcher's snapshot lease generation for that copy (never 0). The source
		// records the live pair's id with it.
		virtual void CaptureSnapshot(const Set& copies, uint64_t generation) = 0;
		// The snapshot captured last, as the matcher asks for it with its CURRENT snapshot generation (0 when the snapshot is being
		// replaced or failed). None = nothing was ever captured (the accessor returns its member, as unbound). Valid = `set` is the
		// captured snapshot and the lease still holds. Lost = something was captured but the matcher's snapshot has since changed or been
		// invalidated: the accessor returns its member AND the source must make that visible (NoteSnapshotLeaseLost).
		enum class SnapshotState { None, Valid, Lost };
		virtual SnapshotState SnapshotFieldSet(uint64_t currentGeneration, Set& set) const = 0;
		virtual void NoteSnapshotLeaseLost() = 0;
		// A matcher was just bound for the first time: whatever the source captured from a predecessor is not this matcher's (no lease).
		virtual void ResetSnapshot() = 0;
	};

	class MotionWarp
	{
	public:
		MotionWarp(pl_log log, pl_gpu gpu, const Settings& settings = Settings());
		~MotionWarp();
		MotionWarp(const MotionWarp&) = delete;
		MotionWarp& operator=(const MotionWarp&) = delete;

		// Motion between A and B. Call once per source-frame pair. With
		// occlusionSlot 0 or 1 it also writes B's occlusion mask (6c) into
		// that slot; the caller alternates slots so the mask for the frame
		// now showing survives the next estimate. With grainError it also
		// writes the high-passed temporal error per block (Stage 8-3).
		bool Estimate(const Planes& a, const Planes& b, int occlusionSlot = -1, bool grainError = false);
		// The active picture in this matcher's input pixels (right and bottom
		// exclusive) for the next Estimate; an empty rectangle = not known
		// (the bars are then found from the picture itself).
		void SetPictureArea(int left, int top, int right, int bottom)
		{
			if (pictureGiven[0] != left || pictureGiven[1] != top || pictureGiven[2] != right || pictureGiven[3] != bottom)
				pictureDirty = true;
			pictureGiven[0] = left;
			pictureGiven[1] = top;
			pictureGiven[2] = right;
			pictureGiven[3] = bottom;
		}
		pl_tex PictureAreaTexture() const { return picture; }

		// A warped by shift x (A->B motion). Call once per extra present.
		// The returned planes belong to this object and stay valid until the
		// next Warp call. With trusted = false nothing is warped (a cut, or
		// no estimate): `out` is A's planes.
		bool Warp(const Planes& a, float shift, Planes& out, bool trusted = true);
		// B3 (2026-10-24): the same warp on A's PROCESSED planes (re-based / repaired / 4K-routed),
		// at their own size: the field stays in estimate px and the shaders map positions. The
		// occlusion fill is off here until B is processed too. Its own output planes.
		bool WarpProcessed(const Planes& a, float shift, Planes& out, bool trusted = true);

		// D3 on a raw field (one texel per block, as Field()) into Field(),
		// with the last Estimate's half-resolution planes for the promotion
		// check. Estimate runs it itself when vectorSmooth is on; public so the
		// rule can be tested on a constructed field.
		bool Smooth(pl_tex raw);

		// 11a E1's second sweep on a given first-sweep result (forward
		// direction, half-resolution vectors as Forward()) into Forward(), with
		// the last Estimate's planes, global vector and previous searches.
		// Estimate runs it itself when estCandidates is on; public so the
		// penalty can be tested on a constructed first sweep.
		bool SecondSweep(pl_tex firstSweep)
		{
			if (previousPendingSwap)
			{
				std::swap(forward, previousSearch[0]);
				std::swap(backward, previousSearch[1]);
				previousPendingSwap = false;
			}
			return Refine(halfA, halfB, firstSweep, previousSearch[0], globalVector[0], forward);
		}

		// The block field from the last Estimate: rgba = (vx, vy) in source
		// pixels, trust (1/0), match error. One texel per 16x16 source block.
		// TEMPORARY until P5c (SK-MV pass-through): with a field source bound this is the shared view's pointer for the same pair / epoch
		// (the same texture as the member), else the member.
		pl_tex Field() const {
			IFieldSource::Set set;
			return fieldSource && fieldSource->LiveFieldSet(set) ? set.field : field;
		}
		void SetFieldSource(IFieldSource* source)
		{
			if (source && !fieldSource)
				source->ResetSnapshot();   // a fresh binding: a snapshot captured from a previous matcher is not this one's
			fieldSource = source;
		}
		// SK-MV hiccup gap seed (VpMotion::GapSeed): the last valid shared pair's whole-frame motion, scaled by the gap, as D1's start for the next
		// Estimate (a prior only: the blocks' own matches decide). Consumed by that Estimate; never set = the search exactly as before.
		void SetSearchSeed(const float global[2][4])
		{
			for (int d = 0; d < 2; ++d)
				for (int k = 0; k < 4; ++k) searchSeed[d][k] = global[d][k];
			searchSeedValid = true;
		}
		void ClearSearchSeed() { // the host clears it after the estimate (an early return must not leak it into the next one)
			for (MotionWarp* w = this; w; w = w->inner.get())
				w->searchSeedValid = false;
		}
		// Idle warm-up (A -> A, EngineKeeper.inl:4, doc 52 s3.1e): runs real GlobalBoth/Global to pre-compile D1 shaders
		// and allocate textures while GpuAttribution::SuppressPrivateCopyScope("U10") suppresses only the U10 private-copy tally.
		void SetWarmUp(bool on) {
			for (MotionWarp* w = this; w; w = w->inner.get())
				w->warmUpEstimate = on;
		}
		bool SearchSeedUsed() const { return searchSeedUsed; }
		bool SearchSeedRejected() const { return searchSeedRejected; }   // the last Estimate dropped the gap seed (SAD vs zero: it did not beat "nothing moved")
		const IFieldSource* FieldSource() const { return fieldSource; }
		// SK-MV pass-through: the snapshot LEASE. SnapshotForWarp bumps this to a process-unique non-zero generation when the copies are
		// complete, and sets it to 0 while they are being replaced (or when the copy failed); a bound source holds the generation it was
		// told, so a read after the snapshot changed (or was invalidated) is a LOST lease: visible, answered by the member as before.
		uint64_t SnapshotGeneration() const { return snapGeneration; }
		void InvalidateSnapshot() { snapGeneration = 0; }
		// From the last Estimate (1x1): r = the share of trusted blocks,
		// g = the strength scale (D2/D4; 1 when both are off), b = the mean
		// trusted |v| in source pixels.
		// TEMPORARY until P5c: as Field().
		pl_tex FrameTrust() const {
			IFieldSource::Set set;
			return fieldSource && fieldSource->LiveFieldSet(set) ? set.frameTrust : frameTrust;
		}
		// D1: the global vector of the last forward search (1x1): xy in 1/8
		// resolution texels (source pixels / 8), z = best / second-best match
		// (the prior is used below 0.9), w = 1 once written.
		pl_tex GlobalVector() const { return globalVector[0]; }
		// 11a E2: two texels per block each way (8x8 source pixels): rgba =
		// (vx, vy) source pixels, trust (1/0), split flag (1 = the parent block
		// split; 0 = a copy of the parent). nullptr while estSplit is off.
		// Tests only: time each pass with the GPU drained (slow; never in VP).
		// drain = false: GPU timers only, the GPU kept busy (a laptop GPU drops
		// its clock in the drained gaps); FlushPassTimers collects the last.
		void SetPassTiming(bool on, bool drain = true) {
			passTiming = on;
			passDrain = drain;
			passMs.clear();
			passGpuMs.clear();
		}
		// Efficiency timers T3 (audit 2026-10-24): production sampling of the same per-pass
		// pl_timers WITHOUT the drain (results polled with pl_timer_query when the pass next runs,
		// never waited for). A test's drained timing (SetPassTiming(true, true)) is left alone.
		void SetPassSampling(bool on)
		{
			if (passTiming && passDrain)
				return;
			passTiming = on;
			passDrain = false;
		}
		// The GPU ms per pass description collected since the last call (completed timers only).
		std::map<std::string, double> TakePassGpuMs()
		{
			std::map<std::string, double> taken;
			taken.swap(passGpuMs);
			return taken;
		}
		void FlushPassTimers();
		void PollPassTimers();   // non-blocking: never pl_gpu_finish
		// Tests only: the serial block search the parallel one must reproduce.
		void SetSerialSearchForTest(bool on) { serialSearchForTest = on; }
		uint64_t ReusedPlanesForTest() const { return reusedPlanesForTest; }
		pl_tex FadeStateForTest() const { return FadeStateTexture(); }
		// Tests only: lowRes without re-scoring the scaled-back searches.
		void SetLowResRescoreForTest(bool on) { rescoreForTest = on; }
		// Tests only (2026-12-26 motion tolerance restore & ablation measurement):
		// Toggle F83 photometric smooth guard, 9b5ff04e7 reciprocal SAD check,
		// 3ec5e2451 source-lookup slower-vector refusal, and F101 per-block local-change gate.
		// All default ON (true) so normal behavior is unchanged; LowResSearch propagates them to inner.
		void SetF83SmoothGuardForTest(bool on) { f83SmoothGuardForTest = on; if (inner) inner->SetF83SmoothGuardForTest(on); }
		void SetReciprocalSadForTest(bool on) { reciprocalSadForTest = on; if (inner) inner->SetReciprocalSadForTest(on); }
		void SetSourceLookupGuardForTest(bool on) { sourceLookupGuardForTest = on; if (inner) inner->SetSourceLookupGuardForTest(on); }
		void SetF101LocalChangeForTest(bool on) { f101LocalChangeForTest = on; if (inner) inner->SetF101LocalChangeForTest(on); }
		const std::map<std::string, double>& PassMs() const { return passMs; }
		// Owner 2026-10-13 (estimate ahead): a copy of what the warps read (the
		// field, the frame trust, the sub-field) for the extras still to come,
		// taken before the next pair is estimated over them.
		bool SnapshotForWarp();
		// Pre-compiles SnapshotForWarp (both Copy and CopyPair variants) plus LookAheadTrust during background warm-up.
		bool WarmSnapshot();
		// TEMPORARY until P5c: with a field source bound these return the shared view captured when the snapshot was taken (the pair it
		// copied), under the snapshot lease; if the lease is lost they return the member AND the source shows it (never silent). Unbound:
		// the members, byte-identical.
		pl_tex SnapField() const { return SnapSetRead().field; }
		pl_tex SnapFrameTrust() const { return SnapSetRead().frameTrust; }
		pl_tex SnapSubField() const { return SnapSetRead().subField; }
		pl_tex SnapCamera() const { return snapCameraValid && settings.objectStrength < 1.0f && settings.globalPrior ? snapCamera : nullptr; }
		// CAMERA-BUILD-SPEC-2 s6: per-cell stated error + marks beside the finished field (null when off/silent-uninit).
		pl_tex SceneCameraAux() const;
		pl_tex SnapSceneCameraAux() const { return SnapSetRead().cameraAux; }
		int SceneCameraAuxCellSizePx() const { return 16; }
		void SetSceneCameraMeta(uint64_t streamEra, int outerW, int outerH, bool outerLowResAll, bool repeatFrame = false);
		void SetSceneCameraPictureArea(int left, int top, int right, int bottom)
		{
			sceneCameraPictureGiven[0] = left;
			sceneCameraPictureGiven[1] = top;
			sceneCameraPictureGiven[2] = right;
			sceneCameraPictureGiven[3] = bottom;
			sceneCameraPictureStatus = (right > left && bottom > top) ? 1u : 0u;
		}
		void SetSceneCameraPictureAreaStatus(int left, int top, int right, int bottom, VpSceneCamera::PairPictureStatus status)
		{
			sceneCameraPictureGiven[0] = left;
			sceneCameraPictureGiven[1] = top;
			sceneCameraPictureGiven[2] = right;
			sceneCameraPictureGiven[3] = bottom;
			sceneCameraPictureStatus = static_cast<uint8_t>(status);
		}
		void SetSceneCameraDeferInit(bool on) noexcept;
		bool SceneCameraRecordOf(uint64_t toSeq, uint64_t streamEra, VpSceneCamera::SceneCameraRecord& out) const;
		void WithdrawSceneCameraFromCut(uint64_t cutSeq, uint64_t streamEra);
		void SweepSceneCameraLateCuts(uint64_t streamEra, const std::function<bool(uint64_t)>& isConfirmedCut);
		std::string SceneCameraStatusText() const;
		bool SceneCameraSessionDisabled() const;
		std::string SceneCameraSessionDisabledReason() const;
		uint64_t SceneCameraReadbackDrops() const;
		uint64_t SceneCameraReadbackErrors() const;
		uint64_t SceneCameraExecuteFailures() const;
		VpSceneCamera::SilentReasonCounts SceneCameraSilentReasonCounts() const;
		uint64_t SceneCameraUnknownSceneVerdictCount() const;
		VpSceneCamera::TimingTelemetry SceneCameraTimingTelemetry() const;
		// Internal test-only switches (NOT exposed in Config; Spec Section 6 & Order item b).
		void SetSceneCameraCorrectionModeForTest(VpSceneCamera::CorrectionMode mode);
		void SetSceneCameraTrustOptionForTest(VpSceneCamera::TrustOption opt);
		void FlushSceneCameraReadbacksForTest();
		// M6: A's pixel weights (half resolution), nullptr unless pixelTrust.
		pl_tex PixelMask() const { return settings.pixelTrust && pixelMaskReady ? pixelMask : nullptr; }
		pl_tex SnapPixelMask() const { return settings.pixelTrust && snapMaskValid ? snapMask : nullptr; }
		// The blocks whose vectors M6 uses, when failed blocks may use their own
		// (nullptr: trusted blocks only, the field's trust).
		bool PixelOwnVectors() const { return settings.pixelTrust && settings.pixelTrustedVectors && settings.pixelOwnTexture > 0.0f && vectorOk; }
		pl_tex VectorOk() const { return PixelOwnVectors() ? vectorOk : nullptr; }
		pl_tex SnapVectorOk() const { return PixelOwnVectors() && snapMaskValid ? snapVectorOk : nullptr; }
		// Planner Q7 (with R-A): after the next pair is estimated ahead, the
		// snapshot's frame trust with its strength lowered to the next pair's
		// when that is lower (the roll-off starts on a fast pan's first frame;
		// the next pair's strength is already rate-limited against this one, so
		// no step; a cut in the next pair does not touch this one). Returns
		// SnapFrameTrust() when R-A is off or the copy fails.
		pl_tex LookAheadTrust();
		// Delta 14 R-B: the camera's motion (1x1: x, y source px, reliable 1/0,
		// 1): the mean of the trusted blocks within 6 px of D1's global vector
		// (D1 alone is in 4-px steps). nullptr unless objectStrength < 1 with D1.
		pl_tex Camera() const { return estimated && cameraValid && settings.objectStrength < 1.0f && settings.globalPrior ? camera : nullptr; }
		// The same passes by the GPU's timestamp queries (no drain overhead).
		const std::map<std::string, double>& PassGpuMs() const { return passGpuMs; }
		// TEMPORARY until P5c: as Field() (the published sub-field was read through this same gate when it was published).
		pl_tex SubField() const
		{
			IFieldSource::Set set;
			return fieldSource && fieldSource->LiveFieldSet(set) ? set.subField : (settings.estSplit && estimated ? subField : nullptr);
		}
		// B's occlusion mask (6c), one texel per 16x16 source block of B:
		// r = 1 where B's content was visible in A (consistent both ways and
		// a good match), 0 where it is new or uncovered.
		pl_tex Occlusion(int slot) const { return slot == 0 || slot == 1 ? occlusion[slot] : nullptr; }
		// Stage 8-3, the grain map's input (from an Estimate with grainError):
		// one texel per 16x16 source block of A; r = the mean absolute
		// motion-compensated difference A - B after removing the block's mean
		// difference (a fade or lighting change is not grain), g = the block's
		// mean luma, both in 8-bit codes of half-resolution luma. Only
		// meaningful where Field() trusts the block; null before.
		// SK-MV pass-through (TEMPORARY until P5c): with a field source bound this is the grain map of the SAME shared pair Field() returns
		// (published with it), else the member.
		pl_tex GrainError() const
		{
			IFieldSource::Set set;
			return fieldSource && fieldSource->LiveFieldSet(set) ? set.grainError : (grainErrorValid ? grainError : nullptr);
		}
		// The raw half-resolution searches (rgba = vector in half-resolution
		// pixels, match error); for diagnostics.
		pl_tex Forward() const { return forward; }
		pl_tex Backward() const { return backward; }
		// Pyramid levels (0 half, 1 = 1/8, 2 = 1/32) of A (b = false) or B.
		pl_tex Level(int level, bool b) const
		{
			return level == 0 ? (b ? halfB : halfA) : level == 1 ? (b ? l1B : l1A) : (b ? l2B : l2A);
		}
		int BlocksX() const { return blocksX; }
		int BlocksY() const { return blocksY; }
		int EstimateWidth() const { return width; }
		int EstimateHeight() const { return height; }
		const std::string& LastError() const { return error; }
		// The settings as given (the renderer compares these), and as in use
		// for the current input (scaled for its height and source rate).
		const Settings& GetSettings() const { return base; }
		const Settings& EffectiveSettings() const { return settings; }
		// Stream robustness (owner 2026-10-14): after a discontinuity (resync,
		// a frame gap, a queue flush) the temporal history belongs to other
		// content - the previous searches, the hold hysteresis and the fade
		// state start over at the next Estimate.
		void ForgetHistory()
		{
			ClearRetainedGrain();
			previousValid = false;
			previousPendingSwap = false;
			holdResetPending = true;
			keptSequence = 0;
			for (int i = 0; i < 2; ++i)
				if (fadeState[i])
					pl_tex_destroy(gpu, &fadeState[i]);
			fadeIndex = 0;
			// Hunt 2 04 L2: the D2/D4 strength scale is temporal state from the vectors
			// before the break; EnsureTextures recreates it zeroed (no history).
			if (base.historyFixes)
			{
				for (int i = 0; i < 2; ++i)
					if (strengthState[i])
						pl_tex_destroy(gpu, &strengthState[i]);
				strengthIndex = 0;
			}
			if (inner)
				inner->ForgetHistory();
			ForgetSceneCameraHistory();
		}
		// How many times the search input is halved (lowRes: once, an 8K input twice).
		int SearchHalvings() const
		{
			if (!HalvesForSearch())
				return 0;
			return 1 + (inner ? inner->SearchHalvings() : 0);
		}
		uint64_t HistoryRestartsForTest() const { return historyRestarts; }
		void SetSettings(const Settings& given)
		{
			base = given;
			ApplyScaled(Scaled(given, height));
		}
		// The settings in use for an input of `inputHeight` lines.
		static Settings Scaled(const Settings& given, int inputHeight);

	private:
		void ApplyScaled(const Settings& value)
		{
			// lowRes switched: the other path's temporal state is stale.
			if (value.lowRes != settings.lowRes || value.lowResAll != settings.lowResAll)
			{
				ClearRetainedGrain();
				inner.reset();
				previousValid = false;
				previousPendingSwap = false;
			}
			// H2's state belongs to the old settings (audit 2026-10-14).
			if (value.holdHysteresis != settings.holdHysteresis || value.estSplit != settings.estSplit)
				holdResetPending = true;
			if (!value.sceneCamera && (settings.sceneCamera || sceneCameraEngine || sceneCameraAuxUp || snapSceneCameraAux || inner))
				ReleaseSceneCamera();
			settings = value;
		}
		// Whether this matcher searches on a half-size copy (lowRes): for
		// inputs of about 1530 lines and taller (sqrt 2 x 1080), so the search
		// always runs on a picture of about 760 to 1530 lines; an 8K input is
		// halved twice (owner 2026-10-14: was "wider than 1920", once).
		bool HalvesForSearch() const
		{
			return settings.lowRes && static_cast<long long>(height) * height >= 2LL * 1080 * 1080;
		}
		// The forward/backward agreement (half-resolution px of this matcher's picture): as set up to
		// 2160 lines, by height above (fixed-constant batch B4 2026-10-18, general_rate_fixes).
		float ConsistencyPixels() const
		{
			return static_cast<float>(settings.consistencyPixels * GeneralScale::AboveReference(height, settings.generalRates));
		}
		pl_tex FadeStateTexture() const { return (HalvesForSearch() && inner) ? inner->FadeStateTexture() : fadeState[fadeIndex]; }
		bool EnsureTextures(const Planes& a);
		bool passTiming = false;
		bool serialSearchForTest = false;
		bool f83SmoothGuardForTest = true;
		bool reciprocalSadForTest = true;
		bool sourceLookupGuardForTest = true;
		bool f101LocalChangeForTest = true;
		uint64_t reusedPlanesForTest = 0;   // pairs whose A planes were the last pair's B
		bool DispatchPerBlock(const char* description, const char* header, const char* body,
			const pl_shader_desc* descriptors, int numDescriptors,
			const pl_shader_var* variables, int numVariables, int w, int h, int threadsX, int threadsY);
		std::map<std::string, double> passMs;
		std::map<std::string, double> passGpuMs;
		std::map<std::string, pl_timer> passTimers;
		void TimedDispatch(const char* description, pl_dispatch_compute_params& compute, bool& ok);
		void CollectTimer(const std::string& description, pl_timer timer);
		bool passDrain = true;
		MotionWarp* timingParent = nullptr;   // lowRes inner: its passes counted in the outer's maps
		bool StillZero(pl_tex& fieldTex, pl_tex& scratch, const Planes& a, const Planes& b, int w, int h, int blockPixels, bool subField);
		bool Dispatch(const char* description, const char* header, const char* body,
			const struct pl_shader_desc* descriptors, int numDescriptors,
			const struct pl_shader_var* variables, int numVariables,
			int width, int height, int group);
		// levels: 0 the half-resolution luma only, 1 also the 1/8 level, 2 also the 1/32 level.
		// plain (with fade): B's uncorrected half-size luma (sampled on FADE_PLAIN, or written as plain_dst on skipIfInactive).
		bool Downsample(pl_tex luma, pl_tex half, pl_tex l1, pl_tex l2, bool fullRange, pl_tex fade = nullptr, int levels = 2,
			pl_tex plain = nullptr, bool skipIfInactive = false);
		// The pyramid levels above `from` up to `levels` of an existing half-size luma (fadeGuard != nullptr: GPU early-out when fade_state.z <= 0.5).
		bool Pyramid(pl_tex half, pl_tex l1, pl_tex l2, int from, int levels, pl_tex fadeGuard = nullptr);
		// B's uncorrected planes kept for the next pair's A (2026-10-15): in the B
		// set, or in the K set when the fade correction rewrote the B set.
		void KeepPlainBInK();
		pl_tex halfK = nullptr, l1K = nullptr, l2K = nullptr;
		// L-B4 (BBP-B B3): the pyramid levels read from the shared product. Slots 0..2 = A's half / 1/8 / 1/32, 3..5 = B's. A bound
		// slot holds the product's texture (borrowed: never destroyed here) and parkedOwn[i] keeps the matcher's own scratch texture
		// of that slot until ReleaseBorrowed(); pins keep the product alive until the next Estimate.
		bool BindProductPyramid(const Planes& a, const Planes& b, int levelsA, int levelsB);
		void ReleaseBorrowed();
		void ReleaseBorrowedB();
		bool RebuildBWithFade(const Planes& b, pl_tex fadeTex, int levels);
		bool BuildOwnPyramid(pl_tex luma, pl_tex half, pl_tex l1, pl_tex l2, bool fullRange, int from, int levels);
		// LOW-3: makes A's own levels and the K set again after the product was bound (they are freed while it is; no-op otherwise).
		bool EnsureOwnPyramidScratch();
		VpMotion::MatcherPyramid::Source pyramidSource;
		std::string pyramidFallbackWhy;
		bool pyramidBound = false;        // this Estimate read the product
		bool keptOwned = false;           // the last pair's B planes are the matcher's own (reusable as the next A)
		bool ownPyramidLazy = false;      // A's own levels / the K set freed while the product is bound (LOW-3)
		pl_fmt pyramidFmt = nullptr;      // the own pyramid scratch format (EnsureTextures)
		bool borrowed[6] = {};            // slot i holds the product's texture (ReleaseBorrowed gives parkedOwn[i] back, null if freed)
		pl_tex parkedOwn[6] = {};
		std::shared_ptr<const void> pins[6];
		const void* productLuma[2] = { nullptr, nullptr };   // the lowRes inner: the outer's source luma (A, B) the product was made from
		uint64_t keptSequence = 0;
		uint64_t historyRestarts = 0;   // Hunt 2 04 M1: pairs not chained to the last estimate
		bool keptInK = false;
		bool keptInPlaceFade = false;
		bool keptInPlaceFadeFromInner = false;
		int keptLevels = 0;
		bool keptFullRange = false;
		bool Search(pl_tex fromHalf, pl_tex toHalf, pl_tex fromL1, pl_tex toL1,
			pl_tex fromL2, pl_tex toL2, pl_tex global, pl_tex previous, pl_tex out, pl_tex globalTwo = nullptr,
			pl_tex cameraKeep = nullptr, bool cameraStatic = false);
		// SK-MV gap seed validation: the seed must explain the half-size pair better than the zero vector does (GapSeed::Beats), else it is
		// dropped and the estimate runs the unseeded global search exactly as without a seed. One sampled-block SAD pass and one 1x1 readback,
		// only on a pair that carries a seed (a rare hiccup fill pair). False on any failure (no readable format): the seed is dropped.
		bool GapSeedHolds();
		pl_tex seedCheck = nullptr;
		// Two same-size copies in one dispatch (2026-10-15).
		bool CopyPair(pl_tex src0, pl_tex dst0, pl_tex src1, pl_tex dst1);
		bool Refine(pl_tex fromHalf, pl_tex toHalf, pl_tex sweep, pl_tex previous, pl_tex global, pl_tex out,
			pl_tex opticalFlowVectors = nullptr, pl_tex cameraKeep = nullptr, bool cameraStatic = false);
		bool Copy(pl_tex src, pl_tex dst);

		pl_log log = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		Settings settings;   // in use (scaled)
		Settings base;       // as given
		std::string error;

		int width = 0, height = 0;          // source luma size
		int halfW = 0, halfH = 0;
		int l1W = 0, l1H = 0;               // 1/8 source (pyramid level 1)
		int l2W = 0, l2H = 0;               // 1/32 source (pyramid level 2)
		int blocksX = 0, blocksY = 0;
		pl_tex halfA = nullptr, halfB = nullptr;
		pl_tex l1A = nullptr, l1B = nullptr, l2A = nullptr, l2B = nullptr;
		pl_tex forward = nullptr, backward = nullptr, field = nullptr, frameTrust = nullptr;
		pl_tex rawField = nullptr;                          // D3: before smoothing
		pl_tex globalVector[2] = { nullptr, nullptr };      // D1: forward, backward
		pl_tex strengthState[2] = { nullptr, nullptr };     // D2/D4: last scale (rgba32f ping-pong, FL 11.0 safe)
		int strengthIndex = 0;
		pl_tex fillOcclusion = nullptr;                     // D5: B's occlusion
		pl_tex activeFillOcclusion = nullptr;               // GEM-121: non-owning alias (occlusion[slot] when shared, else fillOcclusion)
		pl_tex sweep[2] = { nullptr, nullptr };             // 11a E1: the first sweep (fwd, bwd)
		pl_tex ofSearch[2] = { nullptr, nullptr };          // the engine's block vectors (candidate mode)
		pl_tex ofNone = nullptr;                            // bound in their place when there are none
		pl_tex previousSearch[2] = { nullptr, nullptr };    // 11a: last frame's searches
		bool previousValid = false;
		bool previousPendingSwap = false;                 // pass consolidation: swap forward/backward into previousSearch on next Estimate instead of CopyPair
		pl_tex qpelField = nullptr;                         // 11a E3: before D3
		pl_tex subField = nullptr;                          // 11a E2
		pl_tex subSearch[2] = { nullptr, nullptr };         // 11a E2: the split searches
		pl_tex holdState[2] = { nullptr, nullptr };         // delta 9 H2 (ping-pong)
		pl_tex subHoldState[2] = { nullptr, nullptr };
		pl_tex hystField = nullptr, hystSub = nullptr;
		int holdIndex = 0;
		Planes lastB;                                       // D5: B of the last Estimate
		bool fillReady = false;
		pl_tex occlusion[2] = { nullptr, nullptr };
		pl_tex grainError = nullptr;
		bool grainErrorValid = false;
		pl_tex warpedLuma = nullptr, warpedChroma = nullptr;
		int chromaW = 0, chromaH = 0;                       // GEM-141: Estimate's chroma size for lazy Warp guard
		pl_fmt lumaFormat = nullptr, chromaFormat = nullptr; // GEM-141: Estimate's plane formats for lazy Warp guard
		pl_tex processedLuma = nullptr, processedChroma = nullptr;   // B3: WarpProcessed's planes
		bool WarpImpl(const Planes& a, float shift, Planes& out, bool trusted, bool processedTarget);
		bool estimated = false;
		// lowRes: the inner matcher searching this one's half-resolution luma
		// (already in code units; searches only, no warp planes).
		std::unique_ptr<MotionWarp> inner;
		bool searchOnly = false;
		pl_tex snapField = nullptr, snapTrust = nullptr, snapSub = nullptr, snapCamera = nullptr;
		pl_tex aheadTrust = nullptr;
		pl_tex snapMask = nullptr;
		pl_tex snapVectorOk = nullptr;
		bool snapMaskValid = false;
		// CAMERA-BUILD-SPEC-2 Step 4: scene camera engine (lazy, allocated ONLY when settings.sceneCamera is on)
		// and enlarged/snapshot auxiliary error+marks textures (120x68 at 1080p, enlarged 240x135 at 4K lowRes=all).
		std::unique_ptr<VpSceneCamera::SceneCameraEngine> sceneCameraEngine;
		bool sceneCameraAuxEngineValid = false;
		pl_tex sceneCameraAuxUp = nullptr;
		bool sceneCameraAuxUpValid = false;
		pl_tex snapSceneCameraAux = nullptr;
		bool snapSceneCameraAuxValid = false;
		uint64_t sceneCameraEra = 0;
		int sceneCameraOuterW = 0, sceneCameraOuterH = 0;
		bool sceneCameraOuterLowResAll = false;
		bool sceneCameraRepeatFrame = false;
		int sceneCameraPictureGiven[4] = { 0, 0, 0, 0 };
		uint8_t sceneCameraPictureStatus = 0; // VpSceneCamera::PairPictureStatus::Unknown
		bool sceneCameraDeferInit = false;
		uint8_t sceneCameraCorrectionMode = 1; // VpSceneCamera::CorrectionMode::CameraRule
		int32_t sceneCameraTrustMode = 0;      // VpSceneCamera::TrustOption::A_KeepMatcher
		uint64_t sceneCameraExternalFailures = 0;
		bool RunSceneCameraStep(const Planes& a, const Planes& b, bool u7Known, bool u7Cut, bool u7Fade);
		void ReleaseSceneCamera();
		void ForgetSceneCameraHistory();
		pl_tex stillField = nullptr, stillSub = nullptr;   // the identical-block pass's scratch outputs (copied back)
		pl_tex verifyField = nullptr;   // M5's output, swapped with the field
		bool holdResetPending = false;  // H2's state cleared at the next Estimate
		pl_tex pixelMask = nullptr;     // M6: A's half-resolution weights
		pl_tex vectorOk = nullptr;      // M6: blocks whose vector M6 may use (r = 1)
		bool pixelMaskReady = false;
		pl_tex camera = nullptr;
		bool cameraValid = false;
		bool snapSubValid = false;
		bool snapCameraValid = false;
		bool innerOfLowRes = false;   // no warp planes
		// Tests only: re-score the scaled-back searches per 16-pixel block (on
		// the owner's clip the grain made good matches look worse: 83% of the
		// benefit with the searches at half size, so off).
		bool rescoreForTest = false;
		// D1 in parallel: per-candidate frame SADs (1/32, 1/8) and the pick.
		pl_tex globalSad2 = nullptr, globalSad1 = nullptr, globalPick = nullptr;
		pl_tex globalBothSad2 = nullptr, globalBothSad1 = nullptr, globalBothPick = nullptr;
		pl_tex globalSecond[2] = { nullptr, nullptr };   // M2: D1's second candidate (l1 texels, -, -, valid)
		pl_tex fadeState[2] = { nullptr, nullptr };   // M4: gain, offset, active, the last mean change (rgba32f ping-pong, persists)
		int fadeIndex = 0;
		bool FadeMatch(const Planes& b, bool u7FadeConfirmed = false);
		// Black bars: the picture rectangle (x0, y0, x1, y1 in input pixels,
		// rgba32f), written each Estimate.
		pl_tex picture = nullptr;
		int pictureGiven[4] = { 0, 0, 0, 0 };
		bool pictureDirty = false;
		bool pictureFullRange = false;
		bool PictureArea();
		bool lumaInCodes = false;
		bool LowResSearch(const Planes& a, const Planes& b);
		// The optical flow source: forward / backward in the searches' format.
		bool OpticalFlowSearch(pl_tex outForward, pl_tex outBackward, VpMotion::P2PairRecord* outPairRecord = nullptr);
		// The pair's trust weights (cost, the engine's own consistency) into ofWeight per
		// block (ofWeighted); none when switched off, missing or not uploadable.
		// The destination of one pair stream's conversion (P-NVOF-SPLIT): its flow textures, trust weights and state. The shared stream's
		// are ofFlow / ofFlowTex / ofWeight / ..., the camera stream's cam*; OpticalFlowBlocks is the one conversion both run.
		struct OfTargets
		{
			CComPtr<ID3D11Texture2D>* flow;
			pl_tex* flowTex;
			int *w, *h;
			pl_tex* weight;
			std::vector<float> *weights, *fbWeights;
			bool* weighted;
			bool shared;
		};
		bool UploadEngineWeights(const MotionAhead::Flow& flow, const OfTargets& t);
		bool OpticalFlowBlocks(const MotionAhead::Flow& ahead, pl_tex outForward, pl_tex outBackward, const OfTargets& t);
		bool FlowFitsPair(const MotionAhead::Flow* ahead) const;
		bool CameraSeedSearch();   // the camera stream's pair into camSearch (the bridge's camera seed)
		bool HasOwnCameraSeedState() const;
		bool HasCameraSeedState() const;
		void ShedOwnCameraSeedTextures();
		void ReleaseOwnCameraSeed();
		void ReleaseCameraSeed();  // free the camera seed's textures and withdraw their VRAM declaration (outer + inner)
		bool camSeedWanted = false;
		uint64_t camSeedDeclaredBytes = 0;
		bool opticalFlowFailed = false;   // logged once; the searches from then on
		// The pair computed ahead (P2) lands in these D3D11 textures (the flow, written by the CPU), shared with libplacebo.
		// SK-MV: no engine here and so no input / cost textures and no engine session (doc 83 MV2).
		CComPtr<ID3D11Texture2D> ofFlow[2];
		pl_tex ofFlowTex[2] = { nullptr, nullptr };
		int ofW = 0, ofH = 0;
		// P-NVOF-SPLIT: the camera stream's conversion targets and seed (made on first use; nothing while the camera is off).
		CComPtr<ID3D11Texture2D> camFlow[2];
		pl_tex camFlowTex[2] = { nullptr, nullptr };
		int camW = 0, camH = 0;
		pl_tex camWeight = nullptr;
		std::vector<float> camWeights, camFbWeights;
		bool camWeighted = false;
		pl_tex camSearch[2] = { nullptr, nullptr };   // the camera pair's block vectors (rgba = vx, vy, SAD, weight), as ofSearch
		bool camSeedFed = false;                       // the last Estimate made a camera seed
		std::string camSeedError;                      // why the camera seed could not be made (never the shared searches' error)
		std::shared_ptr<const MotionAhead::Flow> externalCameraFlow;
		// This estimate found no pair computed ahead (P2) and ran the block searches (the P2m path): not a failure, a state the host shows.
		bool noPairAhead = false;
		bool searchSeedUsed = false;     // the last Estimate started D1 from the gap seed
		bool searchSeedRejected = false;   // ... or dropped it (GapSeedHolds false)
		bool pairSizeMismatch = false;   // ... because a pair WAS handed over but not at this instance's search size
		// SK-MV hiccup gap seed: D1's start for the NEXT Estimate only (forward, backward; D1 format), then cleared. Unset = today's search.
		float searchSeed[2][4] = {};
		bool searchSeedValid = false;
		IFieldSource* fieldSource = nullptr;   // SK-MV pass-through (TEMPORARY until P5c); null = the members
		uint64_t snapGeneration = 0;   // the snapshot lease (see SnapshotGeneration)
		IFieldSource::Set SnapSetRead() const
		{
			IFieldSource::Set members;
			members.field = snapField;
			members.frameTrust = snapTrust;
			members.subField = snapSubValid ? snapSub : nullptr;
			members.cameraAux = snapSceneCameraAuxValid ? snapSceneCameraAux : nullptr;
			members.auxCellSizePx = 16;
			if (!fieldSource)
				return members;
			IFieldSource::Set captured;
			switch (fieldSource->SnapshotFieldSet(snapGeneration, captured))
			{
			case IFieldSource::SnapshotState::Valid: return captured;
			case IFieldSource::SnapshotState::Lost:
			fieldSource->NoteSnapshotLeaseLost();
			return members;
			default: return members;
			}
		}
	public:
		// The searching instance may be the half-size inner one (lowRes): report it.
		const std::string& OpticalFlowError() const
		{
			return opticalFlowError.empty() && inner ? inner->OpticalFlowError() : opticalFlowError;
		}
		bool OpticalFlowUsed() const { return opticalFlowUsed || (inner && HalvesForSearch() && inner->OpticalFlowUsed()); }
		bool HasSearchHistory() const { return previousValid || (HalvesForSearch() && inner && inner->HasSearchHistory()); }
		bool GivenPictureArea(int& l, int& t, int& r, int& b) const { l = pictureGiven[0]; t = pictureGiven[1]; r = pictureGiven[2]; b = pictureGiven[3]; return r > l && b > t; }
		// SK-MV: optical flow was wanted for the last Estimate but no pair computed ahead (P2) fitted, so the block searches ran (P2m).
		bool NoPairAhead() const { return noPairAhead || (inner && HalvesForSearch() && inner->NoPairAhead()); }
		// ... and a pair was computed but at another size than the matcher searches at (a stale target size), not simply missing.
		bool PairSizeMismatch() const { return pairSizeMismatch || (inner && HalvesForSearch() && inner->PairSizeMismatch()); }
		// The engine's input size where the searches run (this instance's half size,
		// or the inner's): the size a flow computed ahead must have. False before the
		// first estimate.
		bool EngineInputSize(int& w, int& h) const
		{
			if (HalvesForSearch() && inner) return inner->EngineInputSize(w, h);
			w = halfW;
			h = halfH;
			return halfW > 0 && halfH > 0;
		}
		// docs/VP-nvof-ahead.md: the next Estimate's pair as computed ahead by the
		// producer (null = none). Used when it matches the half size; then no engine
		// work happens at render time. Cleared by each Estimate.
		void SetExternalFlow(std::shared_ptr<const MotionAhead::Flow> flow) { externalFlow = std::move(flow); }
		// CAMERA-BUILD-SPEC-2 Step 2: read-only access to the shared hinted pair retained for the active
		// Estimate (valid only during Estimate; cleared on exit) and its uploaded R16G16_SINT D3D11 textures.
		const MotionAhead::Flow* ActiveExternalFlow() const { return activeExternalFlow.get(); }
		ID3D11Texture2D* SharedNvofFlowTexture(int dir) const
		{
			return (externalFlowUsed && (dir == 0 || dir == 1)) ? ofFlow[dir].p : nullptr;
		}
		// P-NVOF-SPLIT (owner decision 2026-12-05): the same pair's camera-stream flow (null = none / camera off). Estimate converts it
		// into the camera seed (LastCameraSeed) by the same law as the shared seed; for that Estimate only.
		void SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow> flow) { externalCameraFlow = std::move(flow); }
		// The camera fit consumes pairs (set each Estimate by the engine). Off: the next Estimate frees the camera seed's textures and
		// withdraws their VRAM declaration (not only the destructor); on: they are made on the first camera pair as before.
		void SetCameraSeedWanted(bool wanted) { camSeedWanted = wanted; }
		const std::string& CameraSeedError() const
		{
			return camSeedError.empty() && HalvesForSearch() && inner ? inner->CameraSeedError() : camSeedError;
		}
		// L-B4 (BBP-B B3): the shared luma pyramid read seam (null = the matcher builds its own, as before). The engine sets it;
		// Estimate reads the levels it needs from the product, and on a product that is not served builds its own pyramid through
		// the owner's law function (P1Gpu::BuildPyramidInto) and shows it: PyramidFallbackWhy() non-empty = engage the row
		// product.motion_warp (the catalog's matcher row 13 fallback), empty = released. MED-1: the lowRes inner's own decline in the
		// same estimate is included ("lowRes inner: <cause>"), so a fallen-back inner is never hidden behind a bound outer.
		void SetPyramidSource(VpMotion::MatcherPyramid::Source source) { pyramidSource = std::move(source); }
		std::string PyramidFallbackWhy() const
		{
			if (!pyramidFallbackWhy.empty() || !HalvesForSearch() || !inner)
				return pyramidFallbackWhy;
			const std::string innerWhy = inner->PyramidFallbackWhy();
			return innerWhy.empty() ? innerWhy : "lowRes inner: " + innerWhy;
		}
		bool PyramidFromProduct() const { return pyramidBound; }
		bool InnerPyramidFromProduct() const { return HalvesForSearch() && inner && inner->pyramidBound; }
		// Plan 19 phase 2 (global camera model, global_model/CameraGuidanceGpu.h): the measurement plan's
		// guidance for the NEXT Estimate (null or inactive = today's matcher exactly; nothing bound or
		// dispatched). Cleared by each Estimate. A low-resolution inner receives it scaled.
		void SetCameraGuidance(std::shared_ptr<const CameraModel::GuidanceFrame> guidance) { cameraGuidance = std::move(guidance); }
		// What the last Estimate did with it (visible diagnostics; the per-block accept/escalate counts are
		// the CPU plan's, the GPU result is not read back).
		struct CameraGuidanceUse
		{
			bool modelGlobal = false, staticFromModel = false, matcherSkipped = false, narrowPass = false, e1Pass = false,
				fadeNormalised = false;
			bool narrowDroppedEngine = false;   // narrow planned but the engine seeds / replaces the searches
			bool e1DroppedEngine = false;       // camfix R4: E1 skip planned but the engine's field seeds the refinement (E1 not run)
			const char* rejected = "";          // non-empty: the per-block guidance was not used (reason)
			const char* gpuNotApplied = "";     // plan parts the GPU matcher does not do yet (GuidanceFrame)
		};
		// The guided passes' accepted block counts of the last guided Estimate (1x1 rgba32f, host-readable
		// where the format allows): r/g = narrow accepted fwd/bwd, b/a = E1 skipped fwd/bwd (-1 = not run).
		// Read it late (a frame after), as FrameTrust; escalated = planned (plan counters) - accepted.
		pl_tex CameraGuidanceCounts() const { return HalvesForSearch() && inner ? inner->CameraGuidanceCounts() : cgCounts[cgCountsIndex]; }
		CameraGuidanceUse CameraGuidanceUsed() const
		{
			return HalvesForSearch() && inner ? inner->CameraGuidanceUsed() : cameraGuidanceUse;
		}
		bool ExternalFlowUsed() const { return externalFlowUsed || (inner && HalvesForSearch() && inner->ExternalFlowUsed()); }
		// The last Estimate's D1 came from the engine's field (planner Q1).
		bool GlobalFromEngine() const { return globalFromEngine || (inner && HalvesForSearch() && inner->GlobalFromEngine()); }
		// The engine's whole-frame motion was there but not clear, so the global search ran
		// (opticalFlowGlobalFallback), counted over this instance's life (and the inner's).
		unsigned long long GlobalFallbacks() const { return globalFallbacks + (inner ? inner->GlobalFallbacks() : 0ull); }
		// The last Estimate applied the engine's trust weights (cost / consistency).
		bool EngineWeightsUsed() const { return ofWeighted || (inner && HalvesForSearch() && inner->EngineWeightsUsed()); }
		uint64_t EngineWeightUploadDrops() const { return engineWeightUploadDrops + (inner ? inner->EngineWeightUploadDrops() : 0ull); }
		uint64_t LookAheadTrustDrops() const { return lookAheadTrustDrops; }
		// U10 C3 (Ruling 2): visible fallback decision for pair-global unavailability ("motion.pair_global_unavailable").
		const FallbackCatalog::Decision& LastPairGlobalFallback() const;
		// U10 C3: optional skeleton memo + sequence for kP2VectorPair / kP7CameraFit PairGlobal Acquire (null = standalone).
		void SetSkeletonMemo(VpSkeleton::SkeletonMemo* memo, uint64_t seq);
		// F85: optional shared grain level for grain-compensated sub-pixel scoring and SMOOTH_BODY noise margin.
		// SetGrainSigmaHalf: half-res per-sample grain std in 8-bit matcher code units (0 = unknown -> exact plain SAD).
		void SetGrainSigmaHalf(float sigmaHalfCodes)
		{
			grainSigmaHalf = (sigmaHalfCodes > 0.0f && sigmaHalfCodes < 1e6f) ? sigmaHalfCodes : 0.0f;
		}
		float GrainSigmaHalf() const { return grainSigmaHalf; }
		// F85: explicit per-block kP10gGrainLevel texture override for the next Estimate (cleared on Estimate return;
		// when unset, Estimate reads already-published kP10gGrainLevel via TryReadPublishedGpu or the retained pin
		// refreshed by RetainPublishedGrainLevel after readers ran — NEVER triggers an owner fill).
		void SetGrainLevel(pl_tex levelTex, float codeToEightBit = 255.0f / 1023.0f, int blockPx = 16, int originX = 0, int originY = 0)
		{
			givenGrainTex = levelTex;
			givenGrainCodeToEightBit = (codeToEightBit > 0.0f && codeToEightBit < 1e6f) ? codeToEightBit : (255.0f / 1023.0f);
			givenGrainBlockPx = blockPx > 0 ? blockPx : 16;
			givenGrainOrigin[0] = originX;
			givenGrainOrigin[1] = originY;
		}
		// B1/F85: read-only refresh of retained kP10gGrainLevel pin AFTER frame `seq`'s readers ran
		// (TryReadPublishedGpu only — never calls Acquire, never fills, never latches splitLaw).
		// Used on the next pair's Estimate so the matcher never pre-latches Single for frame t.
		void RetainPublishedGrainLevel(VpSkeleton::SkeletonMemo* memo, uint64_t seq);
		// F85: visible status of the grain level used on the last Estimate ("grain unknown ..." when missing).
		bool LastGrainKnown() const { return HalvesForSearch() && inner ? inner->LastGrainKnown() : lastGrainKnown; }
		const std::string& LastGrainStatus() const { return HalvesForSearch() && inner ? inner->LastGrainStatus() : lastGrainStatus; }
		// U7ACC: shared U7 scene verdict reader seam + diagnostics (propagated to lowRes inner).
		using SceneVerdictFn = bool (*)(uint64_t seq, bool& cutOut, bool& fadeOut, const char** whyOut);
		void SetSceneVerdictReader(SceneVerdictFn reader);
		uint64_t U7SceneHits() const;
		uint64_t U7SceneFallbacks() const;
		const std::string& LastU7SceneFallback() const;
		// F2: searching instance's optical-flow seed of last Estimate (8x8 blocks of searching half size, rgba = vx, vy, SAD, weight;
		// one texel covers 16*2^halvings source px; false when unseeded/skipped/before Estimate; valid until next Estimate).
		struct SeedState
		{
			pl_tex fwd = nullptr, bwd = nullptr;
			int gridW = 0, gridH = 0;        // seed texels
			int halvings = 0;                // how often the search input was halved (lowRes)
			// Live consistency SAD rule: good when SAD + (1 - weight) * weightPenalty <= tolerance.
			float tolerance = 0.0f;
			float weightPenalty = 0.0f;
			float consistencyPx = 0.0f;      // the searching instance's forward/backward agreement, in seed px
			bool skipped = false;            // false return: the pair was skipped (camera guidance: a cut / flash)
		};
		bool LastSeed(SeedState& out) const { return LastSeedOf(out, false); }
		// P-NVOF-SPLIT: the camera stream's seed of the last Estimate, same layout and trust rule (false: none made).
		bool LastCameraSeed(SeedState& out) const { return LastSeedOf(out, true); }
		bool LastSeedOf(SeedState& out, bool camera) const
		{
			out = SeedState();
			if (!LastSeedOfSearch(out, camera))
				return false;
			// The SAD limit of the instance that makes the field (the outer; a lowRes inner copies its settings).
			const float taperSad = settings.taperSad > 0.0f ? settings.taperSad : 2.0f * settings.matchTolerance;
			const float limit = settings.blockTaper ? taperSad : settings.matchTolerance;
			const bool ofTrust = settings.opticalFlow && (settings.opticalFlowCostTrust || settings.opticalFlowFbCheck);
			out.tolerance = limit;
			out.weightPenalty = ofTrust ? 2.0f * limit : 0.0f;
			return true;
		}
		// Tests only: a stale "seeded" record on this instance and its inners, so a test can show every Estimate clears it.
		void SetSeedFedForTest(bool on)
		{
			for (MotionWarp* w = this; w; w = w->inner.get())
				w->seedFed = on;
		}
	private:
		bool LastSeedOfSearch(SeedState& out, bool camera) const
		{
			if (HalvesForSearch())
			{
				if (!inner || !inner->LastSeedOfSearch(out, camera))
					return false;
				++out.halvings;
				return true;
			}
			pl_tex const* search = camera ? camSearch : ofSearch;
			if (!(camera ? camSeedFed : seedFed) || !search[0] || !search[1])
			{
				out.skipped = !camera && seedSkipped;
				return false;
			}
			out.fwd = search[0];
			out.bwd = search[1];
			out.gridW = search[0]->params.w;
			out.gridH = search[0]->params.h;
			out.consistencyPx = ConsistencyPixels();
			return true;
		}
		bool seedFed = false;             // F2: the last Estimate's first sweep was the engine's seed (ofSearch)
		bool seedSkipped = false;         // F2: the last Estimate skipped the searches (camera guidance: a cut / flash)
		bool globalFromEngine = false;
		unsigned long long globalFallbacks = 0;
		bool ofWeighted = false;          // this Estimate's engine block vectors carry trust weights (w)
		bool refineCarriesWeight = false; // Refine keeps the seed's weight with its own vector
		pl_tex ofWeight = nullptr;        // the weights per block (r32f / r16f), uploaded per pair
		std::vector<float> ofWeights, ofFbWeights;   // CPU scratch
		FallbackCatalog::Decision lastPairGlobalFallback{};
		VpSkeleton::SkeletonMemo* skeletonMemo = nullptr;
		uint64_t skeletonSeq = 0;
		SceneVerdictFn sceneVerdictReader = nullptr;
		uint64_t u7SceneHits = 0, u7SceneFallbacks = 0;
		std::string lastU7SceneFallback;
		std::string opticalFlowError;
		bool opticalFlowUsed = false;
		std::shared_ptr<const MotionAhead::Flow> externalFlow;
		std::shared_ptr<const MotionAhead::Flow> activeExternalFlow;   // CAMERA-BUILD-SPEC-2 Step 2: kept alive across active Estimate only
		std::shared_ptr<const CameraModel::GuidanceFrame> cameraGuidance;
		CameraGuidanceUse cameraGuidanceUse;
		float cgInputScale = 1.0f;   // this instance's input px per original source px (a lowRes inner: 0.5)
		pl_tex cgGuide = nullptr, cgCode = nullptr, cgKeep[2] = { nullptr, nullptr }, cgCounts[2] = { nullptr, nullptr };
		int cgCountsIndex = 0;
		bool CameraGuidanceCount(bool narrow, bool e1);
		bool CameraGuidanceUpload(const CameraModel::GuidanceFrame& g);
		bool CameraGuidedPass(const CameraModel::GuidanceFrame& g, int dir, bool e1, pl_tex fromHalf, pl_tex toHalf, pl_tex sweepIn);
		bool CameraSkipSearches();
		bool externalFlowUsed = false;
		uint64_t engineWeightUploadDrops = 0, lookAheadTrustDrops = 0;
		bool warmUpEstimate = false, fadeMatchApplied = false;
		// F85 / Audit D S8 + S9: shared grain level for sub-pixel scoring and SMOOTH_BODY noise margin.
		float grainSigmaHalf = 0.0f;
		pl_tex givenGrainTex = nullptr;
		float givenGrainCodeToEightBit = 255.0f / 1023.0f;
		int givenGrainBlockPx = 16;
		int givenGrainOrigin[2] = { 0, 0 };
		pl_tex activeGrainTex = nullptr;
		float activeGrainCodeToEightBit = 255.0f / 1023.0f;
		int activeGrainBlockPxInt = 16;
		int activeGrainOriginInt[2] = { 0, 0 };
		float activeGrainVarScale = 0.0f;
		float activeGrainBlockPx = 16.0f;
		float activeGrainOrigin[2] = { 0.0f, 0.0f };
		float activeGrainBlockToSrc = 16.0f;
		float activeGrainS2 = 0.0f;
		// F85/B1: last frame's kP10gGrainLevel retained via RetainPublishedGrainLevel after readers ran
		// (never filled by the matcher) so the next pair's Estimate never drops back to grain = 0 or latches Single.
		VpSkeleton::AcquireResult retainedGrainPin;
		pl_gpu retainedGrainGpu = nullptr;
		uint64_t retainedGrainSeq = 0;
		pl_tex retainedGrainTex = nullptr;
		float retainedGrainCodeToEightBit = 255.0f / 1023.0f;
		int retainedGrainBlockPx = 16;
		int retainedGrainOrigin[2] = { 0, 0 };
		bool lastGrainKnown = false;
		std::string lastGrainStatus = "grain unknown";
		void ClearRetainedGrain()
		{
			retainedGrainPin = VpSkeleton::AcquireResult{};
			retainedGrainGpu = nullptr;
			retainedGrainSeq = 0;
			retainedGrainTex = nullptr;
			retainedGrainCodeToEightBit = 255.0f / 1023.0f;
			retainedGrainBlockPx = 16;
			retainedGrainOrigin[0] = retainedGrainOrigin[1] = 0;
		}
		uint32_t ActiveGrainMode() const;
		const char* ActiveGrainDefine() const;
		void AppendGrainBindings(pl_shader_desc* descs, int& numDescs, pl_shader_var* vars, int& numVars) const;
	};

	// M-15: shared host fallback-sync helper for the scene camera model's session-disabled status.
	// Called by VectorEngineEstimateHost so tests and production exercise the exact same seam.
	inline void SyncSceneCameraHostFallback(
		bool originalPathway,
		bool sceneCameraModel,
		const MotionWarp* dejudder,
		const std::function<void(const FallbackCatalog::Decision&)>& syncFallback)
	{
		if (!syncFallback)
			return;
		if (!originalPathway && sceneCameraModel && dejudder != nullptr && dejudder->SceneCameraSessionDisabled())
			syncFallback(FallbackCatalog::Engaged("camera_model", dejudder->SceneCameraSessionDisabledReason()));
		else
			syncFallback(FallbackCatalog::Released("camera_model"));
	}
}
