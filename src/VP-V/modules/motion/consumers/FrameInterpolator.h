// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/log.h>

#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/motion/consumers/InterpolationPolicy.h>

#include <cstdint>
#include <string>

namespace VpSkeleton { class SkeletonMemo; }

// VP's HDR-safe optical-flow frame interpolator (docs/VP-interpolator-50-60-plan.md step 3;
// docs/VP-nvof-ahead.md). Given two consecutive source frames A and B (Dejudder::Planes),
// the A->B block field (MotionWarp::Field()), and phase t in [0, 1], writes the picture at t:
// t <= 0 is A, t >= 1 is B; trusted positions warp bidirectionally (A alone on B occlusion);
// untrusted positions hold/blend (or B on disocclusion); cuts hold nearest frame. HDR-safe
// (keeps input plane formats/sizes, BTB/WTW untouched).
// Film grain (SetGrain, default Preserve): blends only the low band (sigma 3 at half-res,
// acquired via kBandMemo when available, visible fallback to BandMemo::GlslOf) and takes the
// energy-matched Catmull-Rom high band from the nearer frame. Blend = whole-signal blend.
namespace Interpolator
{
	struct Motion
	{
		pl_tex field = nullptr;        // A->B block field (nullptr = no valid vectors: fallback)
		pl_tex frameTrust = nullptr;   // 1x1, r = share of trusted blocks
		pl_tex subField = nullptr;     // optional: split sub-field
		pl_tex occlusionB = nullptr;   // optional: B's occlusion mask, r = 1 seen in A
		float minTrustedShare = 0.25f; // below it the frame is a cut
		Motion();
		// W4-6.2 (T1#2): optional P7/P9 row-major 3x3 source-pixel homography (A->B), P8 camera label grid,
		// and soft occlusion mode (bilinear occ_b + grain-invariant photometric confidence; enabled on live path).
		float homography[9];
		bool hasHomography = false;
		float cameraWeight = 1.0f;   // StrictPolicy / BlendState rate-limited camera blend weight in [0, 1]
		pl_tex cameraLabels = nullptr;
		bool softOcclusion = false;
		// Wave B: measured-valid fast-object regions for exact mid-frame object warp + disocclusion fill.
		// Populated strictly from FastObjects::IsMeasuredValid tracks (never Predicted / Uncertain / Coasting / Clutter).
		// fastObjectCount == 0 (default): shader, uniforms, and output are byte-identical to today.
		static constexpr int kMaxFastObjects = 4;
		struct FastObjectRegion
		{
			float posX = 0.0f, posY = 0.0f;               // Exact p(t) center in source-luma px
			float radiusPx = 0.0f;                        // Object minor radius in source-luma px
			float toPrevX = 0.0f, toPrevY = 0.0f;         // p(0) - p(t) in source-luma px
			float toNextX = 0.0f, toNextY = 0.0f;         // p(1) - p(t) in source-luma px
			float p0X = 0.0f, p0Y = 0.0f;                 // p(0) center in source-luma px
			float p1X = 0.0f, p1Y = 0.0f;                 // p(1) center in source-luma px
			float capRadiusPx = 0.0f;                     // Swept disocclusion capsule radius in source-luma px
			float halfAxisAlphaX = 0.0f, halfAxisAlphaY = 0.0f; // Phase-t oriented shutter half-chord (0 = disc)
			float halfAxisEndX = 0.0f, halfAxisEndY = 0.0f;     // Endpoint frame-A shutter half-chord (0 = disc)
			float halfAxisEnd1X = 0.0f, halfAxisEnd1Y = 0.0f;   // Optional endpoint frame-B post-bounce shutter half-chord
			float impulseX = 0.0f, impulseY = 0.0f;             // Two-leg bounce vertex in source-luma px
			bool hasImpulse = false;
			bool hasEnd1Axis = false;
		};
		FastObjectRegion fastObjects[kMaxFastObjects];
		int fastObjectCount = 0;
		bool hasActivePicture = false;
		float picX0 = 0.0f, picY0 = 0.0f, picX1 = 0.0f, picY1 = 0.0f;
	};

	constexpr bool WantEstimateOcclusionMask(bool occ, InterpolationPolicy::Mode m, bool gaps, bool gapOnly)
	{
		return occ || m != InterpolationPolicy::Mode::Off || gaps || gapOnly;
	}

	inline bool ApplyActivePictureRect(Motion& m, bool ok, int rW, int rH, int l, int t, int r, int b, int pW, int pH)
	{
		if (!ok || pW <= 0 || pH <= 0 || rW != pW || rH != pH) return false;
		const int x0 = l > 0 ? l : 0, y0 = t > 0 ? t : 0, x1 = r < pW ? r : pW, y1 = b < pH ? b : pH;
		if (x1 <= x0 || y1 <= y0) return false;
		m.hasActivePicture = true; m.picX0 = float(x0); m.picY0 = float(y0); m.picX1 = float(x1); m.picY1 = float(y1);
		return true;
	}

	class FrameInterpolator
	{
	public:
		// hostReadable: the output planes can be downloaded (tests only).
		FrameInterpolator(pl_log log, pl_gpu gpu, bool hostReadable = false);
		~FrameInterpolator();
		FrameInterpolator(const FrameInterpolator&) = delete;
		FrameInterpolator& operator=(const FrameInterpolator&) = delete;

		// Picture at phase t between A and B. `out` is A or B at t <= 0 / t >= 1, else internal planes.
		// estimateWidth/Height > 0 for processed planes at another size than the field's estimate frame.
		// memo / seqA / seqB (optional): acquire shared kBandMemo GPU low bands for luma before fallback.
		bool Run(const Dejudder::Planes& a, const Dejudder::Planes& b, const Motion& motion, float t,
			InterpolationPolicy::Fallback fallback, Dejudder::Planes& out, int estimateWidth = 0, int estimateHeight = 0,
			VpSkeleton::SkeletonMemo* memo = nullptr, uint64_t seqA = 0, uint64_t seqB = 0);

		void SetGrain(InterpolationPolicy::Grain value) { grain = value; }
		InterpolationPolicy::Grain GetGrain() const { return grain; }

		const std::string& LastError() const { return error; }
		unsigned long long Runs() const { return runs; }
		unsigned long long GrainPreservedRuns() const { return grainPreservedRuns; }
		unsigned long long Passthroughs() const { return passthroughs; }
		unsigned long long BandMemoHits() const;
		unsigned long long BandMemoFallbacks() const;
		const std::string& LastBandMemoFallback() const;
		unsigned long long HomographyHits() const;
		unsigned long long HomographyFallbacks() const;
		unsigned long long CameraLabelHits() const;
		unsigned long long CameraLabelFallbacks() const;
		void Release();

	private:
		struct GrainBands { pl_tex half = nullptr, tmp = nullptr, lowA = nullptr, lowB = nullptr; };
		bool Ensure(pl_tex& tex, pl_tex like);
		bool EnsureFloat(pl_tex& tex, int w, int h, int components);
		bool LowBand(const char* description, pl_tex src, pl_tex half, pl_tex tmp, pl_tex low,
			const int* pxLo = nullptr, const int* pxHi = nullptr);
		bool PrepareFallbackLow(int index, bool isB, pl_tex src, pl_tex& lowOut,
			const int* pxLo = nullptr, const int* pxHi = nullptr);
		bool Plane(const char* description, pl_tex srcA, pl_tex srcB, pl_tex dst, const Motion& motion, float t,
			const float planeScale[2], const std::string& header, pl_tex lowA, pl_tex lowB);
		InterpolationPolicy::Grain grain = InterpolationPolicy::Grain::Preserve;
		GrainBands grainBands[2];   // luma, chroma
		unsigned long long grainPreservedRuns = 0, bandMemoHits = 0, bandMemoFallbacks = 0;
		unsigned long long homographyHits = 0, homographyFallbacks = 0, cameraLabelHits = 0, cameraLabelFallbacks = 0;
		pl_log log = nullptr;
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		bool hostReadable = false;
		pl_tex outLuma = nullptr, outChroma = nullptr, noField = nullptr, noTrust = nullptr;
		uint64_t vramDeclared = ~uint64_t(0);
		bool EnsureNoVectors();
		std::string error, lastBandMemoFallback;
		unsigned long long runs = 0, passthroughs = 0;
	};
}
