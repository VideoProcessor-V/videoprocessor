// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// scaling.route_4k (Q2-B2, refs/123 N1.2 / N1.5 / N4 B2): the ENTRANCE placement of the hybrid upscaler, built on the single
// ScalerPass unit and the single HybridBlend law (zero duplicate kernel or blend maths), on the coded grid after the re-base,
// the coded-grid repairs and the coded-grid chroma slot (PipelineSlots order: chroma_upscale 95 < route_4k 100; audit
// 2026-11-28 H2).
//
// Processing target (audit H3; doc 91 F "rest at 4K", doc 115 A7 / A9, refs/123 N1.5, plan-CF B2): the PROCESSING RASTER of
// upscale_route_target (a tier-table value, default "3840x2160"), fitted to the delivered raster's own shape:
//   k       = max(1, min(rasterW / deliveredW, rasterH / deliveredH))          (derived per frame, never a fixed x2)
//   target  = (round(deliveredW x k), round(deliveredH x k))
//   dst     = max(input, target) per axis                                       (never downscales an axis)
// so a re-based HD picture in a 4K signal goes back to the delivered 4K raster, and always_4k takes a native 1080p / 720p /
// SD picture up to the raster whatever the display (the output downscale follows as today). "display_fit" is the cheaper
// selectable variant: target = max(delivered, display-fit output) (the pre-fix behaviour), shown with its cost.
//
// Modes (upscale_route):
//   off          - bypassed: zero GPU passes, zero allocations, byte-identical output.
//   rebased_only - runs only when the frame was rebased and the target exceeds the input on at least one axis.
//   always_4k    - runs whenever the target exceeds the input on at least one axis.
//
// The blend (audit H7: the SAME terms as the end placement, per pixel): w = HybridBlend::Weight(w_base, e, g, m, b) with
//   e  kEdgeMap (the default variant: Sobel |G| of the source luma, 10-bit codes) through the edge ramp edge_lo .. edge_hi;
//   g  kP10gGrainLevel through the grain ramp (grain_lo .. grain_hi -> grain_floor .. 1);
//   m  the motion-adapted factor map of the shared P3 field (+ P3r confidence), built with AdaptiveDownscale::DispatchMotionMap
//      (the one motion law), scaled by the owner's strength continuum (adaptive_motion; 0 = the standard blend);
//   b  the bitrate term (AdaptiveDownscale::BitrateScale of the shared quality reading).
// PQ / HLG planes: the edge and grain codes are converted to the thresholds' 2.2 reference domain per pixel
// (HybridBlend::GrainDomainSlope, audit H1). Missing terms are visible (N1.4): no edge map -> the sharp branch alone; no grain
// level -> grain_floor; no / invalid vectors with motion on -> motion_floor.
// Chroma (audit H2): Catmull-Rom (the N6 standard chroma) on the subsampled grid, never the sharp branch. One axis (audit M6,
// doc 115 C32): the faithful 1-D sharp kernel with its anti-ringing on the scaled axis (the end placement's one-axis form).
// Bars (audit L2): the active crop is clamped for SAMPLING only; the bar area of every output plane is the input's bar picture
// (nearest-neighbour), never edge-replicated picture.
//
// Threading and lifetime: render thread only (same as SourceRebase / ScalerPass). Call Release(gpu) before the pl_gpu is
// destroyed so all ScalerPass textures, LUT objects, motion maps and blend textures are freed.
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <cstdint>
#include <memory>
#include <string>

namespace Route4k
{
	enum class Mode
	{
		Off,
		RebasedOnly,
		Always4k
	};

	// Case-insensitive parser for upscale_route ("off" | "rebased_only" | "always_4k").
	// Unknown values map to Mode::Off with *ok = false (when ok != nullptr).
	Mode ParseMode(const std::string& value, bool* ok = nullptr);
	const char* ModeName(Mode mode);

	// The hybrid's Config tokens -> a table spec: forwards to ScalerKernels::ParseToken (the one parser, KernelTable.h).
	// Returns false on an unknown token without modifying `out`.
	bool ParseKernel(const std::string& token, ScalerKernels::Spec& out);

	// True when two kernel specs select the same resampling kernel and parameters.
	bool SameKernel(const ScalerKernels::Spec& a, const ScalerKernels::Spec& b);

	inline ScalerKernels::Spec DefaultSharpFilter()
	{
		ScalerKernels::Spec s;
		s.kind = ScalerKernels::Kind::Lanczos;
		s.radius = 3;
		s.B = 0.0;
		s.C = 0.0;
		return s;
	}

	inline ScalerKernels::Spec DefaultSafeFilter() { return ScalerKernels::DefaultAliasSafe(); }   // the one soft default (M-2)

	// The N6 standard chroma kernel (Catmull-Rom) for the route's subsampled planes (audit H2).
	inline ScalerKernels::Spec ChromaFilter()
	{
		ScalerKernels::Spec s;
		s.kind = ScalerKernels::Kind::CatmullRom;
		s.radius = 2;
		s.B = 0.0;
		s.C = 0.5;
		return s;
	}

	// upscale_route_target (audit H3): "WxH" = the processing raster (tier-table value; default "3840x2160"), or "display_fit".
	enum class Target { Processing, DisplayFit };
	// Parses the value into `target`, `w`, `h` (w = h = 0 for display_fit). False (outputs untouched) on anything else.
	bool ParseTarget(const std::string& value, Target& target, int& w, int& h);

	// Opus review 2026-11-29 H-1 (W6 entrance-ahead paths): the route's terms belong to the PICTURE it processes.
	// TermsPictureSequence: the picture's source frame - the stateless B run keeps A's run.sequence for the detail stages
	// (a repeat of A's decision), so the segment names B's own frame in `pictureOverride` (0 = none: run.sequence).
	uint64_t TermsPictureSequence(uint64_t runSequence, uint64_t pictureOverride);
	// A two-entry cache of per-picture terms (a draw's A and its ahead B). Returns the entry for `pictureSequence`; `gather`
	// true = that entry must be (re)gathered (a miss replaces the empty or the older entry). Sequence 0 always gathers.
	struct TermsCache
	{
		uint64_t sequence[2] = { 0, 0 };
		bool have[2] = { false, false };
		void Clear() { sequence[0] = sequence[1] = 0; have[0] = have[1] = false; }
	};
	int TermsEntryFor(TermsCache& cache, uint64_t pictureSequence, bool& gather);
	// The vector-validity verdict for the picture's motion term, with the end placement's law
	// (AdaptiveDownscaleStage::MotionDiscontinuity). The drawn frame (ahead == false) advances the history; an ahead picture
	// (the draw's B, read from its own memo) is judged by the drawn frame's chain and must be the drawn frame's next frame;
	// it never advances the history. nullptr = valid; otherwise the visible cause.
	const char* TermsMotionVerdict(bool vectorsRun, bool live, bool ahead, uint64_t drawnSequence, uint64_t pictureSequence,
		bool& haveLast, uint64_t& lastSequence);

	struct Config
	{
		Mode mode = Mode::Off;
		ScalerKernels::Spec sharpFilter = DefaultSharpFilter();
		ScalerKernels::Spec safeFilter = DefaultSafeFilter();
		float sharpAntiring = 0.5f;
		float safeAntiring = 0.5f;
		float wBase = 1.0f;            // adaptive_upscale_w_base (the same key as the end placement)
		bool preferFloat32 = true;
		Target target = Target::Processing;
		int rasterW = 0, rasterH = 0;  // the processing raster (Target::Processing); 0 = not given: display-fit
	};

	// Per-frame live inputs of the blend terms (audit H7). Every pointer may be null: that term's visible fallback (N1.4).
	struct Terms
	{
		// e: kEdgeMap default variant (R32F, Sobel |G| at the delivered luma raster, 10-bit codes).
		pl_tex edgeMap = nullptr;
		std::shared_ptr<const void> edgePin;
		std::string edgeCause;         // why there is no edge map (empty when edgeMap is set)
		float edgeLo = 8.0f, edgeHi = 40.0f;   // 8-bit reference codes (AdaptiveDownscale::Settings)
		// g: kP10gGrainLevel (RGBA32F per blockPx source-luma block: x = N_b in source codes).
		pl_tex grainLevel = nullptr;
		std::shared_ptr<const void> grainPin;
		std::string grainCause;
		int grainBlockPx = 16;
		float grainCodeToEightBit = 255.0f / 1023.0f;
		float grainLo = 2.0f, grainHi = 8.0f, grainFloor = 0.4f;
		// m: the shared P3 field (+ frame trust, + optional P3r) and the owner's strength continuum.
		pl_tex field = nullptr;
		pl_tex frameTrust = nullptr;
		std::shared_ptr<const void> fieldPin;
		pl_tex refined = nullptr;
		std::shared_ptr<const void> refinedPin;
		int fieldBlockPx = 16;
		float fieldScaleToSourcePx = 1.0f;
		float minTrustedShare = 0.25f;
		bool vectorsValid = false;     // the stage's validity verdict (no resync / drop / repeat / NLS)
		std::string motionCause;       // why the vectors are not valid
		bool cut = false;              // a confirmed cut on this source frame: the map starts over
		uint64_t sequence = 0;         // the source frame (the map advances once per new sequence)
		float frameSeconds = 0.0f;     // the source frame period (0 = unknown: motion_floor, visibly)
		float motionStrength = 0.0f, motionSpeedLo = 0.1f, motionSpeedHi = 0.4f, motionFloor = 0.0f, motionSmoothMs = 250.0f;
		// b: the bitrate term.
		float bitrate = 1.0f;
		// The delivered raster the products' coordinates are in (luma pixels of the whole frame).
		int deliveredW = 0, deliveredH = 0;
	};

	// Derived ratio summary consulting Scaling::GeometrySet::RatioForms / ConventionalPair
	// against the active input and target raster geometry.
	struct DerivedGeometry
	{
		bool conventional = false;     // matches a listed GeometrySet entry on the target raster
		bool parked = false;           // matched a detect-only (parked) GeometrySet entry
		const char* name = nullptr;    // GeometrySet entry name when conventional, else nullptr
		double ratioX = 1.0;           // dstW / inputW (>= 1.0)
		double ratioY = 1.0;           // dstH / inputH (>= 1.0)
		double sourceRatioX = 1.0;     // inputW / dstW (GeometrySet ratio form)
		double sourceRatioY = 1.0;     // inputH / dstH (GeometrySet ratio form)
	};

	DerivedGeometry DerivedGeometryRatios(int inputW, int inputH, int targetW, int targetH);

	struct TargetGeometry
	{
		int targetW = 0;               // the processing target (see the header comment)
		int targetH = 0;
		int dstW = 0;                  // max(inputW, targetW) - never downscales X
		int dstH = 0;                  // max(inputH, targetH) - never downscales Y
		double factorX = 1.0;          // dstW / inputW (>= 1.0)
		double factorY = 1.0;          // dstH / inputH (>= 1.0)
		DerivedGeometry derived{};
	};

	struct PlanResult
	{
		bool shouldRun = false;
		bool oneAxis = false;          // true when exactly one axis upscales
		TargetGeometry geometry{};
		std::string reason;
	};

	// The processing target for a delivered raster (pure; H3): see the header comment. display_fit or no raster given:
	// max(delivered, output) per axis.
	void ProcessingTarget(const Config& cfg, int deliveredW, int deliveredH, int outputW, int outputH, int& targetW, int& targetH);

	// Pure geometry and gating planner (zero GPU dependencies).
	PlanResult Plan(int inputW, int inputH, int deliveredW, int deliveredH, int outputW, int outputH,
		bool wasRebased, bool slotRuns, bool originalPathway, const Config& cfg);

	// Pure check: would AdaptiveDownscale::UpscaleAxesOf still detect an upscale downstream
	// after Route4k? False whenever Route4k runs to target >= output (proves no double upscale).
	bool WillDownstreamUpscale(const PlanResult& plan, int inputW, int inputH, int outputW, int outputH);

	// Pure CPU reference forwarding directly to HybridBlend::Weight + HybridBlend::BlendLuma
	// (single source of truth; no duplicate blend formula).
	inline float HybridBlendLumaReference(float sharpY, float safeY, float wBase, float edge, float grain, float motion,
		float bitrate = 1.0f)
	{
		HybridBlend::Terms t;
		t.wBase = wBase;
		t.edge = edge;
		t.grain = grain;
		t.motion = motion;
		t.bitrate = bitrate;
		return HybridBlend::BlendLuma(sharpY, safeY, HybridBlend::Weight(t));
	}

	// Which terms the last blended frame read (status, tests).
	struct TermUse
	{
		bool edge = false, grain = false, motion = false, motionFloor = false, refined = false, domainConverted = false;
	};

	class Module
	{
	public:
		Module() = default;
		Module(const Module&) = delete;
		Module& operator=(const Module&) = delete;
		~Module();

		// When !plan.shouldRun: copies `out = source` with ZERO GPU passes and ZERO allocations.
		// When plan.shouldRun: scales luma via ScalerPass (+ the HybridBlend compute pass with the live terms) and chroma planes
		// via the Catmull-Rom ScalerPass preserving subsampling, siting shifts (ChromaSiting::ShiftAfterResample) and crop.
		// Returns false (leaving `out` untouched) on any failure and records the reason in LastError() / Fallback().
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const PlanResult& plan,
			const Config& cfg, pl_frame& out, int slot = 0, const Terms& terms = Terms());

		void Release(pl_gpu gpu);

		const std::string& LastError() const { return error; }
		const std::string& FormatNote() const { return formatNote; }
		const std::string& Status() const { return status; }
		unsigned long long Failures() const { return failures; }
		const TermUse& LastTerms() const { return termUse; }
		// The term fallbacks of the last blended frame ("no edge map: sharp branch alone (...)", ...); empty: none.
		const std::string& TermNote() const { return termNote; }
		FallbackCatalog::Decision Fallback() const;
		pl_tex MotionMap() const { return motionReady ? motionMap[motionIndex] : nullptr; }

	private:
		bool UpdateMotion(pl_gpu gpu, pl_dispatch dispatch, const Terms& terms);
		bool RestoreBars(pl_gpu gpu, pl_dispatch dispatch, pl_tex scaled, pl_tex original, int planeIdx, int slot,
			const int activeLo[2], const int activeHi[2], const float srcPerDst[2], pl_tex& out);

		static constexpr int kSlots = 3;
		ScalerPass::Module sharpPass;
		ScalerPass::Module safePass;
		ScalerPass::Module chromaPasses[PL_MAX_PLANES];
		pl_tex blendTex[kSlots] = {};
		pl_tex cropClampTex[kSlots][PL_MAX_PLANES] = {};
		pl_tex barTex[kSlots][PL_MAX_PLANES] = {};
		pl_tex motionMap[2] = {};
		pl_tex motionState = nullptr;
		int motionIndex = 0;
		bool motionReady = false;
		uint64_t motionSequence = 0;
		std::string error;
		std::string formatNote;
		std::string status;
		std::string termNote;
		TermUse termUse{};
		unsigned long long failures = 0;
	};
}
