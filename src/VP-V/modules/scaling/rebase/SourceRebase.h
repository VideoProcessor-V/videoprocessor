// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <libplacebo/renderer.h>
#include <libplacebo/shaders.h>

#include <VP-V/modules/scaling/shared/ScalerPass.h>

#include <string>

// Stage 12 step A (docs/VP-stage12-build-plan.md; owner 2026-10-15):
// source_resolution: native | auto | any height in lines (1440, 1080, 720 ...). A stream upscaled
// upstream (Crave, upscaled SDR releases) arrives as 4K; re-based to the class
// height it reaches VP's own upscale path exactly as a native 1080p / 720p
// source would (FSRCNNX / ArtCNN, CfL, SSimSuperRes, the 8b blend), and
// Stage 8's downscale no longer runs on it (S8-3).
//
// The re-base downscales each plane of the frame handed to libplacebo, in the
// signal domain (owner: a genuine 4:2:0 frame for CfL and the chroma path, and
// the inverse of an upscaler that worked in the signal domain), with the
// faithful kernel: polar EWA Lanczos sharp with anti-ringing. Luma and an RGB
// plane go to the class size; chroma keeps its subsampling (half of it for
// 4:2:0). The crop scales by the same factor. Everything that decides geometry
// (the active picture, NLS, subtitles, the LED measurement) stays in native
// pixels; only the textures libplacebo samples change.
namespace SourceRebase
{
	// The setting's height in lines, any whole number from kMinimumHeight to
	// kMaximumHeight (general: not a fixed list of classes); 0 = native (no
	// re-base). auto (the default) is decided by the source-resolution monitor.
	constexpr int kMinimumHeight = 144;
	constexpr int kMaximumHeight = 8640;
	int ClassHeight(const std::string& setting);

	// The factor for a native frame `nativeHeight` lines tall: class / native,
	// or 1 when the class is not below the native height (or native).
	double Factor(const std::string& setting, int nativeHeight);
	// Per axis (owner 2026-10-16): the setting may give the source's width too,
	// "WIDTHxHEIGHT" (e.g. 3840x1080: a 4K frame upscaled vertically only, or an
	// anamorphic 1440x1080). The width factor: width / native width (1 when not
	// below); a height-only setting re-bases both axes alike (the height's factor).
	double FactorX(const std::string& setting, int nativeWidth, int nativeHeight);
	// The width in a "WIDTHxHEIGHT" setting (0 = none).
	int ClassWidth(const std::string& setting);

	// A plane's re-based size: its own size times the factor, rounded, at
	// least 1. Chroma follows from its own size, so 4:2:0 stays 4:2:0.
	int Scaled(int size, double factor);

	class Module
	{
	public:
		Module() = default;
		Module(const Module&) = delete;
		Module& operator=(const Module&) = delete;
		~Module();

		// `source` with every plane downscaled by `factor` (< 1) into this
		// module's textures and its crop scaled to match. False (and `out`
		// untouched) on any failure: the caller renders the native frame.
		// `slot` keeps separate textures for frames that must coexist (the
		// main frame and a de-judder extra; hunt 3: kSlotCrossfade, the
		// crossfade's path being left, beside both).
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, double factor, pl_frame& out, int slot = 0)
		{
			return Apply(gpu, dispatch, source, factor, factor, out, slot);
		}
		// Per axis (owner 2026-10-15/16: a source upscaled in one direction only -
		// "decompose an upscaler and then use it in the offending axis alone"): each
		// axis by its own factor (1 = untouched). Both below 1: the polar filter as
		// before; one axis only: a 1D (orthogonal) Lanczos along that axis alone.
		bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, double factorX, double factorY, pl_frame& out, int slot = 0);
		bool ApplyWithKernel(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, double factorX, double factorY, int kernelOverride, pl_frame& out, int slot = 0) {
			const int saved = kernel;
			kernel = kernelOverride;
			const bool ok = Apply(gpu, dispatch, source, factorX, factorY, out, slot);
			kernel = saved;
			return ok;
		}
		void Release(pl_gpu gpu);
		// Kernel-matched re-base (docs/VP-stage12-build-plan.md): the identified player
		// kernel (KernelInverse candidate index, -1 = none). With one, the luma plane of an
		// axis re-based exactly 2:1 is its least-squares inverse (two separable passes);
		// chroma and every other case keep the filters above.
		void SetKernel(int candidate) { kernel = candidate; }
		int Kernel() const { return kernel; }
		bool KernelUsed() const { return kernelUsed; }
		// F-09: Optional trusted active-picture bounds in source luma pixels (e.g. from dejudderPicture
		// when automatic_crop == off). Intersected with source.crop for 3-domain active-picture tap
		// clamping without smearing visible letterbox/pillarbox bars or bar subtitles.
		void SetActivePicture(const pl_rect2df& lumaPx)
		{
			activePicture = lumaPx;
			hasActivePicture = (lumaPx.x1 > lumaPx.x0 && lumaPx.y1 > lumaPx.y0)
				|| (lumaPx.x0 > lumaPx.x1 && lumaPx.y0 > lumaPx.y1);
		}
		void ClearActivePicture()
		{
			activePicture = {};
			hasActivePicture = false;
		}
		bool HasActivePicture() const { return hasActivePicture; }
		pl_rect2df ActivePicture() const { return activePicture; }
		// The gpu that created the current GPU objects (SCO-S-3); nullptr when none. An Apply on a different non-null gpu
		// forgets the stale handles first (never destroying through the old device).
		pl_gpu OwnerGpu() const { return ownerGpu; }
		const std::string& LastError() const { return error; }
		// C19: the last float fallback taken for a plane whose format is not renderable
		// (empty: none); the renderer logs it once per change.
		const std::string& FormatNote() const { return formatNote; }
		unsigned long long Failures() const { return failures; }
		float antiring = 0.5f;   // the faithful branch's value (Stage 8)
		// Both axes, chroma planes: a separable Lanczos (two 1D passes) - the polar filter's
		// footprint grows with the factor (5.1 ms for a 4K 2:1 frame on the laptop RTX 3050 Ti,
		// separable 2.1 ms). Luma stays polar: a 1D Lanczos rings into black bars (2.2 codes
		// below black next to the picture edge vs the polar's ~1), which show when cropping
		// is off. false = polar for chroma too.
		bool separable = true;
		static constexpr int kSlotCrossfade = 2;

	private:
		static constexpr int kSlots = 3;
		pl_gpu ownerGpu = nullptr;
		pl_tex textures[kSlots][1] = {};   // plane-0 output for the 2:1 kernel-matched inverse path
		pl_tex inverseTemp[kSlots] = {};   // the first (horizontal) inverse pass
		pl_tex clampedPlanes[kSlots][PL_MAX_PLANES] = {};   // F-09: 3-domain clamped compute outputs
		pl_tex clampedTemp[kSlots] = {};   // F-09: 2-pass separable chroma intermediate
		pl_tex polarClampSrc[kSlots][PL_MAX_PLANES] = {}; // F-09: active-clamped source copy per plane for polar EWA
		pl_tex slotPlanes[kSlots][PL_MAX_PLANES] = {};   // live output planes per slot for release stamp invalidation
		ScalerPass::Module scalerPasses[PL_MAX_PLANES];
		ScalerPass::Module chromaTempPasses[PL_MAX_PLANES];
		pl_rect2df activePicture{};
		bool hasActivePicture = false;
		int kernel = -1;
		bool kernelUsed = false;
		void InvalidateSlotStamp(int slot);
		void InvalidateSlotStamps();
		bool InversePlane(pl_gpu gpu, pl_dispatch dispatch, pl_tex in, int w, int h, bool acrossInverse, bool downInverse,
			pl_tex out, int slot, std::string& note,
			const int* inCropLo = nullptr, const int* inCropHi = nullptr,
			const int* outCropLo = nullptr, const int* outCropHi = nullptr);
		bool Lanczos1DClampedPass(pl_dispatch dispatch, pl_tex src, pl_tex dst, int horizontal, int ow, int oh,
			int inLo, int inHi, int outLo, int outHi) const;
		bool CropClampSourcePass(pl_dispatch dispatch, pl_tex src, pl_tex dst,
			int inLoX, int inLoY, int inHiX, int inHiY) const;
		bool CompositeActiveBarsPass(pl_dispatch dispatch, pl_tex src, pl_tex activeTex, pl_tex dst, int ow, int oh,
			int inLoX, int inLoY, int inHiX, int inHiY, int outLoX, int outLoY, int outHiX, int outHiY) const;
		std::string error;
		std::string formatNote;
		unsigned long long failures = 0;
	};
}
