// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <VP-V/modules/scaling/output/NlsMaskMapping.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace FastObjects { struct FastObjectTrackSet; }

// Stage 6d (docs/VP-stage6d-cached-warp.md): de-judder extras warp A's
// rendered picture instead of re-rendering a warped source.
//
// - Cache: a native PRE_OUTPUT hook, last in the frame's list, copies A's
//   picture at PRE_OUTPUT (after tone map, scaling, SSIM, LED compensation
//   and the Stage 10 restore; target colour space, not yet encoded) into a
//   persistent rgba16f texture. libplacebo's stage order is scale -> colour
//   conversion -> PRE_OUTPUT -> encoding -> OUTPUT -> target overlays, so
//   subtitles and the stats overlay are not in the cache.
// - Warp: each output pixel maps back to the source position it shows (the
//   source crop onto the destination rectangle and, with NLS, the NLS
//   shader's per-axis map, as the occlusion mask does), takes the
//   de-judder's vector there exactly as the source warp does (bilinear
//   between trusted block centres; the pixel's own block decides hold), and
//   converts the displacement into output pixels with the map's local slope.
//   The cached picture is sampled with a 4-tap Catmull-Rom kernel (the warp
//   lands on the final picture), edge-clamped and never value-clamped (the
//   Stage 10 extended range is present).
// - The extra is rendered from the warped picture 1:1 with only the
//   OUTPUT-stage hooks (encoding repair, sigma-delta) and nothing that was
//   already applied to A (deband, colour adjustment, peak detection, LUT).
//
// `dejudder_warp_stage: source` keeps the earlier path (full re-render of a
// warped source) for A/B and as the fallback.
namespace DejudderRendered
{
	// The shader's field grid pitch in source pixels (field_vector's FIELD_PITCH default).
	constexpr float kFieldPitchPx = 16.0f;

	// POD1-M6 / LS-MO-CONS item 1: the exact cell pitch of a grid texture, from the extent it covers and its size.
	// A power-of-two block whose cell count matches the grid wins; otherwise the plain ratio. Shared by
	// FrameInterpolator (estimate pixels) and the rendered warp (source pixels, label grid).
	inline void DeriveGridPitch(int extentW, int extentH, int gridW, int gridH, float pitchOut[2])
	{
		if (gridW <= 0 || gridH <= 0 || extentW <= 0 || extentH <= 0)
		{
			pitchOut[0] = pitchOut[1] = 1.0f;
			return;
		}
		for (int b = 1; b <= 256; b <<= 1)
		{
			if ((extentW + b - 1) / b == gridW && (extentH + b - 1) / b == gridH)
			{
				pitchOut[0] = pitchOut[1] = static_cast<float>(b);
				return;
			}
		}
		pitchOut[0] = static_cast<float>(extentW) / static_cast<float>(gridW);
		pitchOut[1] = static_cast<float>(extentH) / static_cast<float>(gridH);
	}

	struct Geometry
	{
		enum : int { kMaxHolds = 8 };

		pl_rect2df sourceCrop{};   // source pixels libplacebo maps onto...
		pl_rect2df targetCrop{};   // ...this destination rectangle (target pixels)
		NlsMaskMapping::Mapping nls{};   // valid = NLS active this frame
		pl_rect2df nlsDomain{};    // the source rectangle NLS's 0..1 spans
		// Owner 2026-10-13: source rectangles the extras hold still (a moved
		// subtitle: where it was, its fill, where it is shown). A pixel in one,
		// or sampling from one, keeps A's picture; the dither's vectors are
		// zero there. None = the shaders as before.
		std::array<pl_rect2df, kMaxHolds> holds{};
		int numHolds = 0;
		pl_rect2df activeSourceRect{};
		bool hasActiveSourceRect = false;
		// Wave-2 Step 5B: phase-advected fast-object shutter capsules (replaces static holds freeze!).
		// numFastObjects == 0 (default): shader, uniforms, and output are byte-identical.
		static constexpr int kMaxFastObjects = 8;
		struct FastObjectWarpCapsule
		{
			float p0X = 0.0f, p0Y = 0.0f;           // Frame-A center in source px
			float pShiftX = 0.0f, pShiftY = 0.0f;   // Phase-shifted center p(shift) in source px
			float radiusPx = 0.0f;                  // Ball minor radius in source px
			float h0X = 0.0f, h0Y = 0.0f;           // Frame-A shutter half-chord in source px
			float hShiftX = 0.0f, hShiftY = 0.0f;   // Phase-shifted shutter half-chord in source px
		};
		std::array<FastObjectWarpCapsule, kMaxFastObjects> fastObjects{};
		int numFastObjects = 0;
	};

	void PopulateFastObjects(const FastObjects::FastObjectTrackSet* tracks, uint64_t expectedFrameIndex, float shift, Geometry& geo);

	class Cache
	{
	public:
		Cache();
		Cache(const Cache&) = delete;
		Cache& operator=(const Cache&) = delete;
		~Cache();

		// Arm before A's render: the hook then copies A's PRE_OUTPUT picture.
		void Arm(uint64_t sequence, uint64_t epoch = 0) {
			armed = sequence;
			armedEpoch = epoch;
			valid = 0;
			validEpoch = 0;
		}
		void Disarm() {
			armed = 0;
			armedEpoch = 0;
		}
		// Hunt 2 10-layout M1: a picture copied from a draw that was then redrawn (the NLS
		// hook recovery) is not A's: no copy, and the extras find none.
		void Invalidate() {
			armed = 0;
			armedEpoch = 0;
			valid = 0;
			validEpoch = 0;
		}
		// Frees the texture while its device still exists (audit stage10-6d
		// blocker 1: before the renderer destroys the device).
		void Release();
		const pl_hook* Hook() const { return &hook; }
		// The cached picture of this source frame, or nullptr.
		pl_tex Texture(uint64_t sequence) const { return sequence != 0 && valid == sequence ? tex : nullptr; }
		// Epoch-checked lookup for de-judder extras so live settings/custom-shader epoch bumps
		// reject stale cached pictures without wiping RepeatRenderReuse's cacheValid/cachedKey.
		pl_tex TextureForEpoch(uint64_t sequence, uint64_t expectedEpoch) const {
			return sequence != 0 && valid == sequence && validEpoch == expectedEpoch ? tex : nullptr;
		}
		const pl_color_repr& Repr() const { return repr; }
		const pl_color_space& Color() const { return color; }
		unsigned long long Copies() const { return copies; }
		unsigned long long Failed() const { return failed; }
		uint64_t Blits() const;

	private:
		static pl_hook_res Run(void* priv, const pl_hook_params* params);
		pl_hook_res Apply(const pl_hook_params* params);

		pl_hook hook{};
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		pl_color_repr repr{};
		pl_color_space color{};
		uint64_t armed = 0;
		uint64_t armedEpoch = 0;
		uint64_t valid = 0;
		uint64_t validEpoch = 0;
		unsigned long long copies = 0;
		unsigned long long failed = 0;
		uint64_t blits = 0;
	};

	// Optional rgba32f -> rgba16f compute copy for repeat-reuse when output_fbo_float32 is off on Beta 388
	// (avoids touching the shared pl_renderer state and keeps Cache::Apply strictly rgba32f per GEM-217).
	class Fp16Copy
	{
	public:
		Fp16Copy() = default;
		Fp16Copy(const Fp16Copy&) = delete;
		Fp16Copy& operator=(const Fp16Copy&) = delete;
		~Fp16Copy() { Release(); }

		pl_tex Copy(pl_gpu gpuIn, pl_tex src);
		void Release();
		// A-L4 (#1258): Copy() calls that met a pl_gpu change without a prior Release() (each one logged).
		unsigned long long DeviceChangeDrops() const { return deviceChangeDrops; }

	private:
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_tex tex = nullptr;
		unsigned long long deviceChangeDrops = 0;
	};

	class Warp
	{
	public:
		// hostReadable: the warped picture can be downloaded (tests only).
		Warp(pl_log log, pl_gpu gpu, bool hostReadable = false);
		Warp(const Warp&) = delete;
		Warp& operator=(const Warp&) = delete;
		~Warp();

		// The cached picture warped by shift x the de-judder's A->B field.
		// field / frameTrust: DejudderWarp::Field() / FrameTrust().
		// subField: DejudderWarp::SubField() (11a E2), or nullptr. matcher:
		// the matcher's settings, for delta 9's feather (output pixels here)
		// and taper; nullptr = neither.
		// camera: D1's global vector (MotionWarp::GlobalVector()) for delta
		// 14 R-B when the matcher's objectStrength < 1 (nullptr: no camera).
		// pixelMask: MotionWarp::PixelMask() for M6 (matcher->pixelTrust),
		// or nullptr (the block decision).
		// homography: optional 3x3 row-major direct source-pixel P7/P9 camera
		// homography (9 floats); cameraLabels: optional P8 camera-label texture
		// (when given, projective camera flow applies to P8 == Camera pixels
		// and exact v_cam feeds object_scale).
		bool Run(pl_tex cached, pl_tex field, pl_tex frameTrust, float minTrustedShare,
			float shift, const Geometry& geometry, pl_tex& out, pl_tex subField = nullptr,
			const Dejudder::Settings* matcher = nullptr, pl_tex camera = nullptr, pl_tex pixelMask = nullptr,
			pl_tex vectorOk = nullptr, pl_tex* displacementOut = nullptr, float stepFraction = 1.0f,
			const float* homography = nullptr, pl_tex cameraLabels = nullptr, float cameraWeight = 1.0f);
		// displacementOut (planner D2): when given, also the displacement each
		// output pixel's content was moved by, times stepFraction (the share of
		// this extra's shift since the previous present): rgba16f at the
		// cache's size, rg output pixels, b = 1 where moved, 0 held. The
		// sigma-delta reads it per pixel (VPPIX).
		const std::string& Error() const { return error; }

	private:
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_tex warped = nullptr;
		pl_tex displacement = nullptr;
		bool hostReadable = false;
		std::string error;
	};

	// Delta 8 R1: the sigma-delta's vectors for a de-judder extra. Per 16x16
	// block of the OUTPUT-stage picture (w x h, the size of the cache; the
	// rounded destination rectangle on the source path): the displacement in
	// output pixels since the previous present, shiftStep x the de-judder's
	// A->B field mapped as the warps map it (rg, full pixels), and trust (b):
	// 1 where the vector is exact for the warp - a moved block, a held block
	// (no motion) or outside the picture - 0 where the field is unusable.
	// The texture is the sigma-delta's VPVEC (rgba16f, block resolution).
	class VectorField
	{
	public:
		// hostReadable: the field can be downloaded (tests only).
		VectorField(pl_log log, pl_gpu gpu, bool hostReadable = false);
		VectorField(const VectorField&) = delete;
		VectorField& operator=(const VectorField&) = delete;
		~VectorField();

		// toNext (efficiency, owner 2026-10-14): the motion from the last
		// picture shown of A (at shiftStep) to B's own first present - B is
		// at the full vector - for the sigma-delta on B's refresh.
		bool Run(pl_tex field, pl_tex frameTrust, float minTrustedShare, float shiftStep, const Geometry& geometry,
			int w, int h, pl_tex& out, pl_tex subField = nullptr, const Dejudder::Settings* matcher = nullptr,
			pl_tex camera = nullptr, bool toNext = false, const float* homography = nullptr, pl_tex cameraLabels = nullptr,
			float cameraWeight = 1.0f);
		const std::string& Error() const { return error; }
		static int Blocks(int pixels) { return (pixels + 15) / 16; }

	private:
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_tex vectors = nullptr;
		bool hostReadable = false;
		std::string error;
	};

	// Delta 8 R1: whether an extra's sigma-delta takes VP's vectors.
	// own: dither_vectors own. patch: libplacebo has
	// pl_mpv_user_shader_set_texture (377 with fork patch 0004). field: the
	// de-judder's field exists this frame. sameFrame: the previous present
	// showed the same source frame (A or an earlier extra), so the motion
	// since then is the shift step exactly.
	inline bool UseExternalVectors(bool own, bool patch, bool field, bool sameFrame)
	{
		return !own && patch && field && sameFrame;
	}

	// libplacebo renders onto the destination rectangle rounded to whole
	// pixels (clipped to the framebuffer) and moves the source rectangle with
	// it (renderer.c, the dst_rect rounding). The cache is that rounded
	// rectangle, so the warp's map and the extra's target crop use the same
	// rounding: the extra is then exactly 1:1 (audit stage10-6d item 2).
	struct Rects
	{
		pl_rect2df source{};
		pl_rect2df target{};
	};
	Rects Rounded(const pl_rect2df& source, const pl_rect2df& target, float framebufferW, float framebufferH);

	// A frame showing `tex` (the warped picture) 1:1 on the rounded target
	// crop, in the colour space the cache recorded (the target's: no
	// conversion).
	pl_frame Frame(pl_tex tex, const pl_color_repr& repr, const pl_color_space& color);

	// A's parameters for an extra: only hooks that act at PL_HOOK_OUTPUT,
	// and nothing applied to A already (deband, colour adjustment, peak
	// detection, custom LUT, distortion, cone distortion).
	pl_render_params OutputOnly(const pl_render_params& a, const std::vector<const pl_hook*>& hooks,
		std::vector<const pl_hook*>& kept);
}
