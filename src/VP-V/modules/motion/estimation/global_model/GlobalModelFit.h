// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model: the per-pair fitter (implementation plan section 1, steps 1-11).
// Pure C++14, deterministic, no threads, no unordered containers, no std distributions.
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "CameraMotion.h"
#include "DynamicTexture.h"
#include "GlobalModelGeometry.h"
#include "GlobalModelObjects.h"
#include "GlobalModelTemporal.h"
#include "PhotometricWiring.h"
#include "StaticHypothesis.h"

namespace CameraModel
{
	// Camera fix round 5 (Config::layerChoiceBySize): CameraMotion::verdictFlags bit of a record whose camera is the larger of two
	// similar-size coherent layers (the other is its objectLayer). Informative, NOT a demotion (not in kVerdictAnyDemotion). Defined
	// here, not in CameraMotion.h, so no Bill TU grows.
	constexpr uint8_t kVerdictLargerLayer = 8;

	// Microsecond clock injected by the caller (null = no deadline enforcement).
	using Clock = int64_t(*)();

	struct PairInput
	{
		int gridW = 0, gridH = 0;
		double blockSize = 0;                       // source px per block
		Rect picture;                               // active picture; blocks whose centre is outside are bars
		const float* fwdX = nullptr;                // forward vectors (source px), gridW*gridH
		const float* fwdY = nullptr;
		const float* fwdTrust = nullptr;            // 0..1, 0 = untrusted
		const float* bwdX = nullptr;                // optional backward field
		const float* bwdY = nullptr;
		const float* bwdTrust = nullptr;
		const uint8_t* textGuard = nullptr;         // optional, 1 = excluded (text / logo tile)
		const float* texture = nullptr;             // optional, 0 flat .. 1 textured
		const float* pixelResidual = nullptr;       // optional, per block share of pixels beyond noise after the camera warp
		bool haveEngineGlobal = false;
		double engineGx = 0, engineGy = 0;          // the engine's global translation over the pair (source px)
		bool cut = false, fade = false, flash = false;
		double fadeGain = 1, fadeOffset = 0;        // informational, copied to the record
		uint64_t seq = 0, pairFrom = 0, pairTo = 0;
		double pairSeconds = 0;                     // <= 0 -> NoInput
		uint64_t resyncGeneration = 0, rebaseGeneration = 0;
		double precisionPx = 0;                     // <= 0 -> NominalPrecisionPx (CameraPrecision.h, U28)
		// Camfix R2 (doc 103 s4 R2): one vector quantum of an NVOF field in source px (0.25 engine px x enginePxToSource); 0 = not an
		// NVOF field (unchanged). With it the pair's precision is max(the above, quantumPx / sqrt(12) (the rounding error's sigma, R2F),
		// 1.4826 x MAD of the winner's inlier residuals - kept only when the winner refined under it stays within its fit precision, R2F),
		// and a competitor counts only when its MaxCornerDifference from the winner exceeds max(3 sigma, 2 quanta).
		double quantumPx = 0;
		int64_t deadlineMicros = 0;                 // absolute, in Clock microseconds; 0 = none
		const PairInput* next = nullptr;            // queued next pair (or null)
		// FULL-RESOLUTION FINAL REFINE (owner: what informs the matcher uses full resolution). Hypothesis scoring and the model ladder keep
		// the sampled cells (targetCells); with this on, the CHOSEN model is then refined (IRLS, its own type, the same sigma-marginalised
		// inlier weights) over EVERY cell of the field inside the picture that is not excluded and has trust > 0. Set for the ahead fit's
		// native field (CameraLink::AssemblePair); off = byte-identical to before (the seed / live path).
		bool fullFinalRefine = false;
		// DIRECT PHOTOMETRIC REFINEMENT (R3, PhotometricWiring.h). Non-null = the chosen model is polished on this pair's luma pair after the
		// full-resolution refine, verified against the record (a refine that does not fall returns the vector fit's model), and the outcome is
		// written back into the pointed-to struct. null = byte-identical to before (the seed / look-ahead / test path). The struct and its planes
		// belong to the caller and must outlive the Fit() call; the fit writes only outcome and result.
		PhotometricInput* photometric = nullptr;
	};


	struct Config
	{
		ModelType maxModel = ModelType::Homography;
		int targetCells = 1296;                     // ~48x27 at 16:9, aspect-scaled to the picture
		int stage1Subset = 256;
		int stage2Best = 4;
		int maxHypotheses = 300;
		int preemptiveBudget = 0;                   // 0 = off; otherwise a hard cap (depth-0 bound)
		int irlsIterations = 3;
		double relThreshold = 0.05;                 // share of the predicted displacement
		double absThresholdSigmas = 3;
		double complexityPenaltyPerParam = 0.02;
		double quadrantMinShare = 0.05;
		// Confidence = logistic(b0 + b1*inlierShare + b2*precision + b3*coverage + b4*temporal +
		// b5*conditioning + b6*engineAgreement + b7*inverse + b8*ambiguity). Conservative: needs
		// most signals high to exceed 0.5 (all signals 1 -> about 0.95; typical pan with neutral
		// 0.5 optional signals -> about 0.8; weak coverage / ambiguity -> below 0.5).
		double b[9] = { -8.5, 4.0, 1.0, 1.5, 0.5, 0.5, 0.5, 1.0, 2.5 };
		bool objects = false;
		int maxObjects = 3;
		double objectMinShare = 0.01;
		int overlayZeroClusterMin = 2;              // zero-motion 4-neighbours that make an overlay
		double pixelResidualMinShare = 0.01;
		double flatTexture = 0.15;
		int smootherLag = 0;                        // 0 = depth 0, causal
		// true = the per-block labels, residuals and model vectors are computed on the CPU (today). false (with
		// objects == false) = the record carries only the grid, the excluded mask and the thresholds, with
		// labelsOnGpu = true; the GPU label pass (CameraModelGpu.h) produces the rest. Objects force CPU labels.
		bool cpuLabels = true;
		// Phase-1 audit fix (default on; false = the phase-1 early exit, which never relaxes the model type):
		// on the early-exit path the type may also step ONE down when the higher type does not earn its
		// parameters. The fitter has no runtime caller yet, so no released behaviour changes.
		bool stepDownOnEarlyExit = true;
		// Robustness fixes (2026-11-01; the fitter still has no runtime caller). inlierShareLo / Hi: the trusted
		// share of vectors the camera must explain for the inlier-share signal to start (0) and to be full (1).
		// Phase 1 used 0.4 / 0.9, which made any scene with many movers (a crowd under a pan, ~half the
		// vectors on the background) "no dominant motion" whatever the margin over the next motion; dominance
		// against a competing motion is the ambiguity signal's job.
		double inlierShareLo = 0.25, inlierShareHi = 0.55;
		// true: the temporal consistency signal and filter use a noise floor of one vector precision (the
		// similarity rates' translation, and scale / angle at a quarter of the picture diagonal). false = the
		// phase-1 relative-only noise model, under which near-zero components (scale, angle, a slow pan) made
		// the signal 0 on almost every real pair.
		bool temporalNoiseFloor = true;
		// true: an Ambiguous or InverseMismatch record's confidence is halved and scaled by how far its signal fell
		// below the gate, so a failed verdict is never usable (< 0.5). false = phase 1 (the reason was set, but
		// the logistic confidence could still exceed 0.5, e.g. a 60 % moving object over a 40 % background).
		bool verdictGatesConfidence = true;
		// Camera fix round 3 (owner 2026-11-28 ~15:00, C4): the dominance margin against a competing motion that
		// SHARES part of the winner's inlier band. The shipped competitor test counts a competitor only when less
		// than half of its support is also a winner inlier; two real layers about one inlier band apart (boat: a
		// static region beside a 1-2 px move) overlap by 51-65 % under vector noise and were never counted, so the
		// camera stayed confident on a two-motion pair. true: each competitor is also judged on EXCLUSIVE support
		// (the samples it explains better than the winner, against the winner's remaining inliers), when it is a
		// resolvable motion (over those samples it departs from the winner by more than the winner's own threshold
		// there); the ambiguity is the lower of the two tests (demote, never promote). No new constant: the
		// threshold, the ratio scale and the gate are the existing ones. false = the shipped test alone.
		bool exclusiveDominance = true;
		// Camera fix round 4 (owner 2026-11-28 ~20:00: round 3 rejected too many good boat pairs). Before a band-sharing
		// rival demotes the record, the two motions are separated (each sample either explains goes to the closer one, both
		// refitted on their own samples, three assignment passes). The record keeps a camera when the winner's separated
		// layer holds significantly more samples than the rival's (z = (nA - nB) / sqrt(nA + nB) >= layerSplitSigmas); the
		// camera is that layer refitted without the rival's samples. A tie or a larger rival stays Ambiguous.
		// false = round 3 (every counted rival demotes).
		bool exclusiveLayerSplit = true;
		double layerSplitSigmas = 2.0;
		// Camera fix round 5 (owner 2026-11-29 ~09:00, option (c)): when the split above leaves no significantly larger winner
		// (z < layerSplitSigmas: similar sizes, or a larger rival) and both separated layers are spatially coherent (the same-layer
		// share of their neighbouring sample cells beats a random assignment of the same counts by z >= layerSplitSigmas), the layer
		// with more separated support is the camera (refitted on its own samples) and the other is reported as the object layer
		// (CameraMotion::objectLayer, verdictFlags & kVerdictLargerLayer). An exact tie, a non-coherent layer or layers that do not
		// separate stay Ambiguous. false = round 4.
		bool layerChoiceBySize = true;
		// Two-layer foreground fix (K10a). false = records are byte-identical to the single-layer fitter (every
		// two-layer path sits behind this). true: the best competing motion is kept as a second layer; the camera
		// layer is the one with the best support x continuity x border evidence x area history; a foreground that
		// fills the middle of the picture without touching the border is never reported as a confident camera.
		bool twoLayer = false;
		// Border ring width per side = max(1 block, round(fraction * picture extent in blocks)).
		double borderRingFraction = 0.125;
		// Layer change hysteresis: M = max(1, lround(layerSwapSeconds / pairSeconds)) pairs (derived from the measured
		// pair duration, never a frame-rate literal).
		double layerSwapSeconds = 0.25;
		// A single layer whose border ratio (its ring share / the ring's share of all samples) is below this, that
		// explains less than 3/4 of the vectors and has no agreeing continuity reference, is reported Ambiguous.
		double borderVetoRatio = 0.35;
		// Lower bound of the continuity factor of a layer (a fully discontinuous layer keeps this much score).
		double continuityFloor = 0.2;
		// A competing layer exists when its support is at least this share of the camera layer's.
		double competitorMinRatio = 0.15;
		// Dynamic-texture (water-like) detector (R1-GATES). false = records are byte-identical to the fitter without it
		// (the detector state is never touched). true: a valid fit whose block field is a whole-frame dynamic texture
		// (the camera model leaves most blocks disagreeing, the residual field is incoherent in time and in space) is
		// reported Ambiguous with verdictFlags & kVerdictDynamicTexture and a confidence below 0.5, never usable.
		bool dynTexture = false;
		DynTextureConfig dynTextureCfg;
		// CE-WATER-C1 (default OFF): per-block model-free discrete vector Laplacian water exclusion from the fitter's
		// sample / refinement / photometric mask (kept strictly separate from BlockData::excluded so water is never
		// stamped Label::Overlay or BlockHint::Excluded), plus a remaining-rigid-support guard.
		// false = records are byte-identical to the fitter without it (m_waterPrev is never touched).
		bool waterBlockExclude = false;
		DynTextureExcludeConfig waterExcludeCfg;
		// Static-camera hypothesis (R1-STATIC). false = records are byte-identical to the fitter without it (nothing is
		// evaluated). true: a valid, usable-reason, non-identity fit whose border ring is explained by the identity model at
		// least as well as by the fit (and mostly) is reported Ambiguous with verdictFlags & kVerdictStaticCamera and a
		// confidence below 0.5. It only demotes: it never creates a usable verdict.
		bool staticCamera = false;
		StaticCameraConfig staticCfg;
		Clock clock = nullptr;
	};

	// A Fitter is NOT thread-safe: one Fitter per motion worker, Fit() called from one thread at a time. The
	// records it returns are immutable and may be shared across threads (BlockData via shared_ptr<const>).
	// Two-layer state (reset with the fitter; flash leaves it untouched). Defined here so Fitter can hold it.
	struct TwoLayerState
	{
		bool haveRef = false;                       // last usable camera layer (the continuity reference)
		Params ref;
		double refSeconds = 0;
		double refShare = 0;
		int age = 0;                                // pairs since the reference was refreshed
		int holdCount = 0;                          // consecutive pairs the reference layer was kept
		int swapAge = -1;                           // pairs since the last accepted swap (-1 = none)
		bool haveObj = false;                       // object layer of the previous pair
		Params obj;
		double objSeconds = 0;
		uint8_t objId = 0;
		uint8_t nextId = 1;
	};

	class Fitter
	{
	public:
		explicit Fitter(const Config& config = Config());
		// One pair -> one record. Never throws. See the plan for the cut / flash / fade rules.
		CameraMotion Fit(const PairInput& in);
		void Reset();
		const CameraMotion* Previous() const { return m_havePrevious ? &m_previous : nullptr; }
		const Config& GetConfig() const { return m_config; }
		// The refiner's own counters (refined / fell back / skipped), for the fit worker's status.
		const RefineCounters& PhotometricCounters() const { return m_photometric.Counters(); }

	private:
		struct Impl;
		Config m_config;
		CameraMotion m_previous;
		bool m_havePrevious = false;
		TemporalFilter m_temporal;
		ObjectTracker m_objects;
		uint64_t m_resyncGeneration = 0, m_rebaseGeneration = 0;
		bool m_haveGenerations = false;
		bool m_seedPending = false;                 // previous call published a post-cut seed
		TwoLayerState m_tl;
		PhotometricRefiner m_photometric;           // scratch + counters of the R3 refine (PairInput::photometric)
		std::vector<uint8_t> m_photoLabel;          // per-block camera label handed to the refine as its inlier mask (scratch)
		// R-M3 (camera fix 2026-11-28): when R3 moved a record's model, its temporal consistency was judged on the VECTOR fit's rates, so
		// the temporal history it feeds must be the vector rates too (like with like). Keyed by the record's seq (a seed peek has its own).
		SimilarityRates m_consistencyRates;
		uint64_t m_consistencySeq = 0;
		bool m_haveConsistencyRates = false;
		// The rates the temporal history takes for record `r`: the vector fit's when R3 moved r's model, else r's published rates.
		const SimilarityRates& HistoryRates(const CameraMotion& r) const
		{
			return (m_haveConsistencyRates && m_consistencySeq == r.seq) ? m_consistencyRates : r.rates;
		}
		DynTextureState m_dyn;                      // previous pair's residual field (Config::dynTexture)
		DynTextureState m_waterPrev;                // CE-WATER-C1: previous pair's raw vectors (Config::waterBlockExclude)
		std::vector<uint8_t> m_scratchWaterMask;    // CE-WATER-C1: reused per-block water mask scratch
		// Reused buffers (cost only; never part of the output). Fresh multi-100 KB allocations every pair
		// cost hundreds of first-touch page faults, so the per-block record and the per-pair scratch are
		// recycled. A pooled BlockData is rewritten only when no record still holds it (use_count == 1);
		// every element is overwritten on reuse, so the output does not depend on the pool.
		std::vector<std::shared_ptr<BlockData>> m_blockPool;
		std::vector<Sample> m_scratchSamples;
		std::vector<Sample> m_scratchFullAll, m_scratchRefineBuf;
		std::vector<int> m_scratchBlk;
		std::vector<double> m_scratchDomR2, m_scratchDomT2;   // round 3: winner residual / threshold per sample (exclusiveDominance)
		std::vector<Sample> m_scratchSplitA, m_scratchSplitB;   // round 4: the two separated layers' samples (exclusiveLayerSplit)
		std::vector<int8_t> m_scratchSplitLab, m_scratchCellLab;   // round 5: per-sample layer (0 / 1 / -1) and its cell grid (layerChoiceBySize)
		std::vector<uint8_t> m_scratchExcluded, m_scratchZero;
		friend struct Impl;
	};
}
