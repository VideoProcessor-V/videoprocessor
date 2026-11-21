#pragma once

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <VP-V/modules/scaling/output/NlsMaskMapping.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/repair/CameraConsumerInterface.h>

#include <array>
#include <string>
#include <vector>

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
	// Test-only: the VectorField body (base / camera variant, empty = the variant did not build) and the camera header.
	std::string FieldBodyTextForTest(bool camera);
	std::string CameraVectorsHeaderTextForTest();

	struct Geometry
	{
		pl_rect2df sourceCrop{};   // source pixels libplacebo maps onto...
		pl_rect2df targetCrop{};   // ...this destination rectangle (target pixels)
		NlsMaskMapping::Mapping nls{};   // valid = NLS active this frame
		pl_rect2df nlsDomain{};    // the source rectangle NLS's 0..1 spans
		// Owner 2026-10-13: source rectangles the extras hold still (a moved
		// subtitle: where it was, its fill, where it is shown). A pixel in one,
		// or sampling from one, keeps A's picture; the dither's vectors are
		// zero there. None = the shaders as before.
		std::array<pl_rect2df, 4> holds{};
		int numHolds = 0;
	};

	class Cache
	{
	public:
		Cache();
		Cache(const Cache&) = delete;
		Cache& operator=(const Cache&) = delete;
		~Cache();

		// Arm before A's render: the hook then copies A's PRE_OUTPUT picture.
		void Arm(uint64_t sequence) { armed = sequence; valid = 0; }
		void Disarm() { armed = 0; }
		// Hunt 2 10-layout M1: a picture copied from a draw that was then redrawn (the NLS
		// hook recovery) is not A's: no copy, and the extras find none.
		void Invalidate() { armed = 0; valid = 0; }
		// Frees the texture while its device still exists (audit stage10-6d
		// blocker 1: before the renderer destroys the device).
		void Release();
		const pl_hook* Hook() const { return &hook; }
		// The cached picture of this source frame, or nullptr.
		pl_tex Texture(uint64_t sequence) const { return sequence != 0 && valid == sequence ? tex : nullptr; }
		const pl_color_repr& Repr() const { return repr; }
		const pl_color_space& Color() const { return color; }
		unsigned long long Copies() const { return copies; }
		unsigned long long Failed() const { return failed; }

	private:
		static pl_hook_res Run(void* priv, const pl_hook_params* params);
		pl_hook_res Apply(const pl_hook_params* params);

		pl_hook hook{};
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		pl_color_repr repr{};
		pl_color_space color{};
		uint64_t armed = 0;
		uint64_t valid = 0;
		unsigned long long copies = 0;
		unsigned long long failed = 0;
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
		bool Run(pl_tex cached, pl_tex field, pl_tex frameTrust, float minTrustedShare,
			float shift, const Geometry& geometry, pl_tex& out, pl_tex subField = nullptr,
			const Dejudder::Settings* matcher = nullptr, pl_tex camera = nullptr, pl_tex pixelMask = nullptr,
			pl_tex vectorOk = nullptr, pl_tex* displacementOut = nullptr, float stepFraction = 1.0f);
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
			pl_tex camera = nullptr, bool toNext = false, const VpRepair::CameraConsumerInput* cameraLabels = nullptr);
		// CE K7-2 (camera_use_dither, default off): cameraLabels (toNext only; ignored for the extras' warp, whose picture moves by the
		// measured field) = the P8 labels of B. Where the label grid equals the field's grid, each block takes camera_field_vector (the
		// model vector where P8 labels it, else the measured vector as today), so the sigma-delta carry follows the model motion per
		// block. Null, a grid mismatch or a shader that does not build: the text, cache key and vectors are exactly today's (the
		// caller counts it as camera late). CameraApplied() is true when the last Run used the labels.
		bool CameraApplied() const { return cameraApplied; }
		const std::string& Error() const { return error; }
		static int Blocks(int pixels) { return (pixels + 15) / 16; }

	private:
		pl_gpu gpu = nullptr;
		pl_dispatch dispatch = nullptr;
		pl_tex vectors = nullptr;
		bool hostReadable = false;
		bool cameraApplied = false;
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
