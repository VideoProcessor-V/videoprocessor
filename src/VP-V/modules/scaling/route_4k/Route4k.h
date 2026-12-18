// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// scaling.route_4k (Q2-B2, refs/123 N1.2 / N4): pre-render 4K/processing-resolution upscaler built
// on the single ScalerPass unit and the single HybridBlend law (zero duplicate kernel or blend maths).
//
// Processing target geometry is ALWAYS derived from delivered raster + output target + SourceGeometrySet
// (never fixed x2 or hard-coded resolution literals):
//   targetW = max(deliveredW, outputW), targetH = max(deliveredH, outputH)
//   dstW    = max(inputW, targetW),     dstH    = max(inputH, targetH)   (never downscales an axis)
//
// Modes (upscale_route):
//   off          - bypassed: zero GPU passes, zero allocations, byte-identical output.
//   rebased_only - runs only when the frame was rebased and target exceeds input on at least one axis.
//   always_4k    - runs whenever target exceeds input on at least one axis.
//
// Threading and lifetime: render thread only (same as SourceRebase / ScalerPass). Call Release(gpu)
// before the pl_gpu is destroyed so all ScalerPass textures, LUT objects, and blend textures are freed.
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>
#include <VP-V/modules/scaling/shared/HybridBlend.h>
#include <VP-V/modules/scaling/shared/KernelTable.h>
#include <VP-V/modules/scaling/shared/ScalerPass.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>

#include <cstdint>
#include <string>
#include <vector>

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

	// Maps config kernel tokens ("lanczos3", "lanczos2", "lanczos4", "ewa_lanczossharp",
	// "catmull_rom", "bicubic", "hermite", "bilinear") to ScalerKernels::Spec drawn from
	// ScalerKernels::Table(). Returns false on unknown token without modifying `out`.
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

	inline ScalerKernels::Spec DefaultSafeFilter()
	{
		return ScalerKernels::DefaultAliasSafe();
	}

	// Optional live per-frame blend maps (edge, P10g, motion) for Route4k::Module::Apply.
	// Default-constructed Terms (all textures null) keeps the static-weight path unchanged.
	struct Terms
	{
		pl_tex edgeTex = nullptr;
		float edgeLo = 8.0f;
		float edgeHi = 40.0f;
		pl_tex p10gTex = nullptr;
		float grainLo = 2.0f;
		float grainHi = 8.0f;
		float grainFloor = 0.4f;
		float p10gCodeToEightBit = 255.0f / 1023.0f;
		int p10gBlockPx = 16;
		int p10gOriginPx[2] = { 0, 0 };   // B2: the grain level grid's origin in delivered-raster pixels (crop split = rect origin)
		pl_tex field = nullptr;
		pl_tex frameTrust = nullptr;
		pl_tex refined = nullptr;
		uint64_t sequence = 0;
		bool cut = false;
		int deliveredW = 0;
		int deliveredH = 0;
		float frameSeconds = 1.0f / 24.0f;   // GENERAL-REF: default frame period when caller omits measured cadence
		float minTrustedShare = 0.25f;
		float motionStrength = 0.0f;
		float motionSpeedLo = 0.1f;
		float motionSpeedHi = 0.4f;
		float motionFloor = 0.0f;
		float motionSmoothMs = 250.0f;
		int fieldBlockPx = 16;
		int refinedBlockPx = 8;
		float fieldScaleToSourcePx = 1.0f;
		// NEW-02: true when the caller is driving live per-frame maps (e.g. EntranceSegment::Route4k).
		// Missing live P10g resolves conservatively to grainFloor, missing/gated motion (!oneAxis && motionStrength > 0)
		// resolves conservatively to HybridBlend::MotionTerm(false, 1, motionFloor, motionStrength), and any
		// unavailable live map is surfaced visibly in Fallback() and Status().
		bool liveTermsRequested = false;
		bool edgeIsStageEightBit = false;   // true when edgeTex comes from 8-bit EdgeMapStageKey (RGB / post-rebase stage view)
		pl_tex rgbIngestLuma = nullptr;     // deprecated/unused (F-14: native RGB stage edge maps sample 3/4-comp lumaIn directly)
		pl_tex focusTex = nullptr;          // optional P17 kFocusMap texture (2-comp unorm: defocus, confidence)
		std::vector<uint16_t> focusRG16;    // optional P17 kFocusMap packed 2x u16 table uploaded inside UpdateMotion
		int focusW = 0;
		int focusH = 0;
		bool physicsMotion = true;          // Wave-2 normal-projected cos^2(pi*delta_perp) * sinc^2(u) blend law
		float shutterDuty = 0.5f;
		float codedRatioX = 1.0f;           // P14g kSourceGeometry coded-to-current raster ratio X (1.0 when rebased/native)
		float codedRatioY = 1.0f;           // P14g kSourceGeometry coded-to-current raster ratio Y (1.0 when rebased/native)
		float upstreamSharpenConf = 0.0f;   // P14g upstream ringing confidence [0, 1] when sharpen.present && overshoot > 0
		float quantStepCodes10 = 0.0f;      // P14 kSourceIdentity forensic quantStepCodes (10-bit scale; 0 = unset)
		float grainVarianceCodes10 = 0.0f;  // optional representative P10g N_b (10-bit codes^2) for anti-ringing slack
		std::string edgeMissingWhy;
		std::string p10gMissingWhy;
		std::string motionMissingWhy;
	};

	struct Config
	{
		Mode mode = Mode::Off;
		ScalerKernels::Spec sharpFilter = DefaultSharpFilter();
		ScalerKernels::Spec safeFilter = DefaultSafeFilter();
		float sharpAntiring = 0.5f;
		float safeAntiring = 0.5f;
		// POD2-M8: default 0.5 engages HybridBlend (1.0 bypassed the blend via sharpOnly);
		// edgeTerm/grainTerm/motionTerm feed hb_weight until Wave 4-6 live maps are wired.
		float wBase = 0.5f;
		float edgeTerm = 0.0f;
		float grainTerm = 1.0f;
		float motionTerm = 1.0f;
		bool preferFloat32 = true;
		// M1-05: use non-ringing safeFilter on subsampled chroma planes when CfL prediction runs downstream.
		bool cflDownstream = false;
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
		int targetW = 0;               // max(deliveredW, outputW)
		int targetH = 0;               // max(deliveredH, outputH)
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

	// Pure geometry and gating planner (zero GPU dependencies).
	PlanResult Plan(int inputW, int inputH, int deliveredW, int deliveredH, int outputW, int outputH,
		bool wasRebased, bool slotRuns, bool originalPathway, const Config& cfg);

	// Pure check: would AdaptiveDownscale::UpscaleAxesOf still detect an upscale downstream
	// after Route4k? False whenever Route4k runs to target >= output (proves no double upscale).
	bool WillDownstreamUpscale(const PlanResult& plan, int inputW, int inputH, int outputW, int outputH);

	// Pure CPU reference forwarding directly to HybridBlend::Weight + HybridBlend::BlendLuma
	// (single source of truth; no duplicate blend formula).
	inline float HybridBlendLumaReference(float sharpY, float safeY, float wBase, float edge, float grain, float motion)
	{
		HybridBlend::Terms t;
		t.wBase = wBase;
		t.edge = edge;
		t.grain = grain;
		t.motion = motion;
		return HybridBlend::BlendLuma(sharpY, safeY, HybridBlend::Weight(t));
	}

	class Module
	{
	public:
		Module() = default;
		Module(const Module&) = delete;
		Module& operator=(const Module&) = delete;
		~Module();

		// When !plan.shouldRun: copies `out = source` with ZERO GPU passes and ZERO allocations.
		// When plan.shouldRun: scales luma via ScalerPass (+ HybridBlend compute pass when both
		// sharp and safe branches contribute) and chroma planes via ScalerPass preserving subsampling,
		// siting shifts (ChromaSiting::ShiftAfterResample) and crop. Returns false (leaving `out`
		// untouched) on any failure and records the reason in LastError() / Fallback().
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const PlanResult& plan,
			const Config& cfg, pl_frame& out, int slot = 0, const Terms& terms = Terms());

		void Release(pl_gpu gpu);
		// The gpu that created the current GPU objects (SCO-S-3); nullptr when none. An Apply on a different non-null gpu
		// forgets the stale handles first (never destroying through the old device).
		pl_gpu OwnerGpu() const { return ownerGpu; }

		const std::string& LastError() const { return error; }
		const std::string& FormatNote() const { return formatNote; }
		const std::string& Status() const { return status; }
		unsigned long long Failures() const { return failures; }
		pl_tex ActiveMotionMap() const { return (activeMotionSlot >= 0 && activeMotionSlot < kMotionSlots) ? motionMap[activeMotionSlot] : nullptr; }
		bool LastMotionWasReset() const { return lastMotionReset; }
		unsigned long long MotionDispatches() const { return motionDispatches; }
		FallbackCatalog::Decision Fallback() const;

	private:
		bool UpdateMotion(pl_gpu gpu, pl_dispatch dispatch, const Terms& t, const pl_rect2df* activeCrop = nullptr);

		static constexpr int kSlots = 3;
		static constexpr int kMotionSlots = 3;
		pl_gpu ownerGpu = nullptr;
		ScalerPass::Module sharpPass;
		ScalerPass::Module safePass;
		ScalerPass::Module chromaPasses[PL_MAX_PLANES];
		pl_tex blendTex[kSlots] = {};
		pl_tex cropClampTex[kSlots][PL_MAX_PLANES] = {};
		pl_tex motionMap[kMotionSlots] = {};
		uint64_t motionSeq[kMotionSlots] = {};
		bool motionValid[kMotionSlots] = {};
		bool motionWasCut[kMotionSlots] = {};
		pl_tex motionField[kMotionSlots] = {};
		pl_rect2df motionCrop[kMotionSlots] = {};
		int activeMotionSlot = -1;
		pl_tex motionState = nullptr;
		pl_tex focusUploadTex = nullptr;
		bool lastMotionReset = false;
		unsigned long long motionDispatches = 0;
		std::string error;
		std::string formatNote;
		std::string status;
		std::string liveMapDegradedReason;
		bool staticWeightsActive = false;
		unsigned long long failures = 0;
	};
}
