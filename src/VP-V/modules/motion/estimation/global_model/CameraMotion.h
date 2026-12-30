// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model (Plan 19): the per-source-frame-pair record. Pure data + two inline helpers.
// Header-only, C++14, no Windows headers. See README.md in this folder.
//
// Conventions (all modules and tests share them):
//  * Coordinates: SOURCE pixels, origin at the centre of the active picture, x right, y down.
//  * Params map a point in frame N-1 to frame N for the actual source-frame pair (3x3 row-major,
//    homogeneous). Identity = no motion.
//  * A block's forward vector at block centre p (frame N-1 coordinates) is q - p, where q is the
//    matching position in frame N. The model's prediction there is Apply(params, p) - p.
//    A backward vector at p (frame N coordinates) is the matching position in N-1 minus p; the
//    model prediction is Apply(inverse(params), p) - p.
//  * Block (bx, by) of a gridW x gridH grid of blockSize-pixel blocks anchored at the top-left of
//    the frame has its centre at ((bx + 0.5) * blockSize, (by + 0.5) * blockSize) in frame pixels;
//    BlockCentre() converts that to picture-centred coordinates.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace CameraModel
{
	// Finiteness by exponent bits (exact, inline; std::isfinite is an out-of-line call on MSVC).
	inline bool IsFiniteBits(float v) {
		uint32_t u;
		std::memcpy(&u, &v, sizeof(u));
		return (u & 0x7F800000u) != 0x7F800000u;
	}
	inline bool IsFiniteBits(double v) {
		uint64_t u;
		std::memcpy(&u, &v, sizeof(u));
		return (u & 0x7FF0000000000000ull) != 0x7FF0000000000000ull;
	}

	// CameraMotion::verdictFlags bits (why an Ambiguous verdict was given beyond the competing-motion signal).
	constexpr uint8_t kVerdictDynamicTexture = 1;
	constexpr uint8_t kVerdictStaticCamera = 2;   // Ambiguous because the static (identity) model explains the background as well as the fit (Config::staticCamera)
	constexpr uint8_t kVerdictPhotometricDisagreement = 4;   // Ambiguous because R3 pixel-domain verification disagreed with the vector fit (CE-WATER-C3)
	constexpr uint8_t kVerdictAnyDemotion = kVerdictDynamicTexture | kVerdictStaticCamera | kVerdictPhotometricDisagreement;

	enum class ModelType : uint8_t { None, Translation, Rotation3D, Similarity, Affine, Homography };

	enum class Label : uint8_t { Unknown = 0, Camera = 1, Object = 2, Overlay = 3 };

	enum class Reason : uint8_t
	{
		Ok, NoInput, TooFewSamples, Cut, Flash, PostCutSeeded, FlashBridged, LowConfidence,
		Degenerate, Ambiguous, InverseMismatch, DeadlineMissed, GenerationReset, Disabled
	};

	inline const char* ReasonText(Reason reason)
	{
		switch (reason)
		{
		case Reason::Ok: return "ok";
		case Reason::NoInput: return "no input";
		case Reason::TooFewSamples: return "too few samples";
		case Reason::Cut: return "scene cut";
		case Reason::Flash: return "flash frame";
		case Reason::PostCutSeeded: return "seeded from the first pair after a cut";
		case Reason::FlashBridged: return "flash bridged";
		case Reason::LowConfidence: return "low confidence";
		case Reason::Degenerate: return "degenerate model";
		case Reason::Ambiguous: return "ambiguous (no dominant camera motion)";
		case Reason::InverseMismatch: return "forward/backward mismatch";
		case Reason::DeadlineMissed: return "deadline missed";
		case Reason::GenerationReset: return "reset by a resync or re-base";
		case Reason::Disabled: return "disabled";
		}
		return "unknown";
	}

	// The reason text for a record: ReasonText plus the detector's cause where there is one (status text, trace).
	inline const char* ReasonTextOf(Reason reason, uint8_t verdictFlags)
	{
		if (reason == Reason::Ambiguous && (verdictFlags & kVerdictDynamicTexture) != 0)
			return "ambiguous (dynamic texture, water-like)";
		if (reason == Reason::Ambiguous && (verdictFlags & kVerdictStaticCamera) != 0)
			return "ambiguous (static background explains the motion better: foreground object)";
		if (reason == Reason::Ambiguous && (verdictFlags & kVerdictPhotometricDisagreement) != 0)
			return "ambiguous (photometric brightness-constancy disagreement)";
		return ReasonText(reason);
	}

	// D-K4 (verdict gate): the ONE set of reasons whose record may be used by a consumer (the accessor weight and the 
	// measurement guidance gate share it): a clean fit, or a fit seeded/bridged across a cut/flash. Every other reason
	// (Ambiguous, InverseMismatch, Degenerate, TooFewSamples, LowConfidence, Cut, Flash, ...) is never used.
	inline bool ReasonUsable(Reason reason)
	{
		return reason == Reason::Ok || reason == Reason::PostCutSeeded || reason == Reason::FlashBridged;
	}

	// Active picture rectangle in frame pixels (right/bottom exclusive).
	struct Rect
	{
		int left = 0, top = 0, right = 0, bottom = 0;
		int Width() const { return right - left; }
		int Height() const { return bottom - top; }
		bool Empty() const { return right <= left || bottom <= top; }
		double CentreX() const { return 0.5 * (left + right); }
		double CentreY() const { return 0.5 * (top + bottom); }
		bool operator==(const Rect& o) const { return left == o.left && top == o.top && right == o.right && bottom == o.bottom; }
	};

	struct Params
	{
		ModelType type = ModelType::None;
		double h[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };   // row-major 3x3, identity by default
	};

	// Similarity decomposition, time-normalised: per SECOND.
	struct SimilarityRates
	{
		double logScale = 0, angle = 0, tx = 0, ty = 0;
	};

	// Confidence inputs, each 0..1 (neutral 0.5 where unavailable). `logit` is the UNGATED value (before the
	// Ambiguous / InverseMismatch verdict gate of Config::verdictGatesConfidence): confidence = logistic(logit),
	// then halved and scaled when a verdict failed.
	struct Signals
	{
		double inlierShare = 0, precision = 0, coverage = 0, temporal = 0.5, conditioning = 0,
			engineAgreement = 0.5, inverse = 0.5, ambiguity = 1, logit = 0;
		// Dynamic-texture detector statistics (Config::dynTexture; 0 otherwise): share of trusted blocks that disagree with the
		// camera model, the temporal / spatial incoherence of that disagreement, whole-field discrete vector curvature share
		// (dynCurvature), and camera-advected lag-1 residual autocorrelation (dynRhoTemp in [-1, 1]).
		double dynShare = 0, dynTemporal = 0, dynSpatial = 0, dynField = 0;
		double dynCurvature = 0, dynRhoTemp = 0;
		// CE-WATER-C1 (Config::waterBlockExclude; 0 when off): share of evaluated blocks excluded as incoherent dynamic texture / water.
		double waterExcludedShare = 0;
		// C4 diagnostics (populated on every valid fit):
		//  * rawShare: unsaturated trusted inlier mass fraction in [0, 1] before the inlierShareLo/Hi ramp.
		//  * shearEnergy: RMS vector difference (source px) between a chosen Affine/Homography model and its best
		//    4-DOF Similarity approximation over the 4 picture corners + centre (0 for Translation/Similarity).
		//  * dipoleTB / dipoleLR: norm (source px) of top-vs-bottom (y < 0 vs y >= 0) and left-vs-right (x < 0 vs x >= 0)
		//    trust-weighted mean signed residuals (clamped at the 3 * threshold support radius).
		double rawShare = 0, shearEnergy = 0, dipoleTB = 0, dipoleLR = 0;
		// Static-camera hypothesis statistics (Config::staticCamera; 0 otherwise): share of the trusted border-ring blocks the
		// identity model explains, and the share the fitted model explains.
		double staticRing = 0, staticFit = 0;
		bool haveBackward = false, haveEngine = false;
		// Two-layer diagnostics (Config::twoLayer; neutral 0.5 otherwise): the camera layer's border ratio (clamped
		// to 0..1) and its continuity with the last usable camera layer.
		double border = 0.5, continuity = 0.5;
	};

	struct ObjectModel
	{
		uint8_t id = 0;
		ModelType type = ModelType::None;
		double h[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		uint32_t blocks = 0;
		double cx = 0, cy = 0;   // support centre, picture-centred source px
	};

	struct BlockData
	{
		int gridW = 0, gridH = 0;
		double blockSize = 0;
		std::vector<uint8_t> label;       // Label per block
		std::vector<float> resX, resY;    // measured minus model vector (0 where untrusted/unmeasured)
		std::vector<float> modelX, modelY;// model prediction at the block centre over the pair, source px
		std::vector<uint8_t> objectId;    // 0 = none
		std::vector<uint8_t> tinyMover;   // 1 = pixelResidual flagged a sub-block / tiny fast mover
		std::vector<uint8_t> excluded;    // 1 = bar or text-guard block (a static-logo Overlay is NOT excluded)
		// The fit's own agreement threshold: a vector agrees with the model when
		// |v - model| <= max(absThresholdPx, relThreshold * |model|) (source px).
		float absThresholdPx = 0, relThreshold = 0;
	};

	struct CameraMotion
	{
		uint64_t seq = 0, pairFrom = 0, pairTo = 0;
		double pairSeconds = 0;
		uint64_t resyncGeneration = 0, rebaseGeneration = 0;
		bool valid = false;
		Params params;
		SimilarityRates rates;
		double confidence = 0;
		Reason reason = Reason::NoInput;
// Qt defines `signals` as a macro (`Q_SIGNALS` -> `public`) when QT_NO_KEYWORDS is not set;
// guard this member name so Qt translation units including CameraMotion.h transitively parse cleanly.
#ifdef signals
#pragma push_macro("signals")
#undef signals
#define VPV_CAMERAMOTION_POP_SIGNALS 1
#endif
		Signals signals;
#ifdef VPV_CAMERAMOTION_POP_SIGNALS
#pragma pop_macro("signals")
#undef VPV_CAMERAMOTION_POP_SIGNALS
#endif
		bool seededFromNext = false, bridged = false, inFade = false, smoothed = false;
		// true = the per-block label/residual/model arrays of `blocks` are empty on purpose: the GPU label pass
		// (CameraModelGpu.h) computes them from the record's params and the thresholds in `blocks`.
		bool labelsOnGpu = false;
		Params smoothedParams;
		double fadeGain = 1, fadeOffset = 0;
		uint32_t samples = 0, hypotheses = 0;
		int64_t costMicros = 0;
		std::vector<ObjectModel> objects;
		std::shared_ptr<const BlockData> blocks;
		Rect picture;
		// Two-layer (Config::twoLayer), K10a. layerFlags: 1 TwoLayerRan, 2 CompetitorFound, 4 CameraIsRansacRunnerUp,
		// 8 ForegroundSuspect, 16 SwapPending (hysteresis held), 32 Swapped, 64 ContinuityUsed.
		uint8_t layerFlags = 0;
		uint8_t verdictFlags = 0;    // kVerdictDynamicTexture: Ambiguous because the block field is a whole-frame dynamic texture
		bool haveObjectLayer = false;
		ObjectModel objectLayer;     // params, blocks = support count, cx/cy = support centre, id = persistent layer id 1..255
		double layerRisk = 0;        // 1 at an accepted layer swap, decaying linearly to 0 over the swap window
		// FULL-RESOLUTION FINAL REFINE (owner, ahead fit): the cells the final IRLS refine of the chosen model weighted (> 0) over EVERY
		// cell of the field; 0 = not run (the seed / live path: the final refine stays on the sampled cells, unchanged).
		uint32_t finalRefineCells = 0;
		// Fit's absolute agreement threshold (3*sigma, source px; copied from BlockData::absThresholdPx and serialized in CRD2 P7 POD).
		double absThresholdPx = 0.0;
		// The block grid the fit's `blocks` has (the label texture is gridW x gridH). `blocks` is in the P7 slot only from CRD4, so
		// DecodeRecordPod (CRD3 / CRD4) restores the grid here (CRD4 also rebuilds `blocks` from the slot);
		// 0 = no blocks when encoded, or an older (CRD1 / CRD2) record.
		int32_t blockGridW = 0, blockGridH = 0;
		// CRD4 on-time block (CameraRecordPool.h), written by the P7 owner at the publish and decoded from the P7 slot: the verdict inputs a
		// consumer needs without reading the owner's pool. Bit 0 = published into the on-time target, bit 1 = the fit's field origin was Ahead
		// (CameraLink::kOnTimeFlag*). p2Epoch = the vectors-valid epoch (FlowOf) the fit used, meaningful for an Ahead field.
		// 0 / 0 on a record that was not read from a CRD4 slot (or whose owner had no such fact).
		uint8_t onTimeFlags = 0;
		uint64_t p2Epoch = 0;
	};

	// Map a point (picture-centred, source px) through Params.
	inline void Apply(const Params& p, double x, double y, double* ox, double* oy)
	{
		const double w = p.h[6] * x + p.h[7] * y + p.h[8];
		const double iw = (w != 0.0) ? 1.0 / w : 0.0;
		*ox = (p.h[0] * x + p.h[1] * y + p.h[2]) * iw;
		*oy = (p.h[3] * x + p.h[4] * y + p.h[5]) * iw;
	}

	// Displacement the model predicts at a point.
	inline void Displacement(const Params& p, double x, double y, double* dx, double* dy)
	{
		double ox = 0, oy = 0;
		Apply(p, x, y, &ox, &oy);
		*dx = ox - x;
		*dy = oy - y;
	}

	// Block centre in picture-centred source px.
	inline void BlockCentre(int bx, int by, double blockSize, const Rect& picture, double* x, double* y)
	{
		*x = (bx + 0.5) * blockSize - picture.CentreX();
		*y = (by + 0.5) * blockSize - picture.CentreY();
	}
}
