// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// scaling.chroma_upscale (slot 120) on the GPU: STEADY (ENLARGE-02 section 7) as 5 libplacebo compute passes.
//
// Passes (all compute, zero readback, zero atomics, max 6 descriptors per pass -> well under D3D11 14-CBV limit):
//   1  CYL     (pcw x pch, rgba16 UNORM*):       pack (Cb, Cr, y_low = shrink(Y, HERM), 0) in 16-bit integer texture
//   2  ND      (tw  x th,  rgba32f):             per 8x8 chroma tile (N_cb, D_cb, N_cr, D_cr) from one size lower
//   3  MA_LH   (pcw x pch, rg32f + rgba16*):     B5 blur of ND -> bilinear M * slope(y_low, C) and 5-tap cross (lo, hi)
//   4  HORIZ   (rw  x pch, rgba16* mapped):      separable horizontal 8-tap normalized K4 of (Cb, Cr, y_low)
//   5  UP      (W   x H,   rg16* output):        vertical K4 + bilinear (M*a, lo, hi) + active-rect clamp / bar-side K4
//   (*) For PL_FMT_FLOAT source planes, intermediates stay float32 to avoid narrowing HDR/BTB/WTW float inputs.
//       For all UNORM 8/10/12-bit sources, chroma + y_low, lo/hi, and horiz use 16-bit integer UNORM textures (NOT fp16!).
//
// Output frame contract (matches ChromaCflGpu::CflModule):
//   `out` is `source` with 2 planes (plane 0 luma unchanged, plane 1 full-size CbCr with shift_x = shift_y = 0, plus any
//   extra non-Cb/Cr planes preserved). Libplacebo therefore does NOT enlarge colour a second time.
//   The output texture belongs to Module until the next Apply or Release.
#pragma once

#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/scaling/chroma_upscale/SteadyChroma.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/renderer.h>

#include <cstdint>
#include <string>
#include <vector>

namespace SteadyChroma
{
	namespace Gpu
	{
		// Distinct scratch-arena scope (ChromaCflGpu uses 0x0501).
		constexpr uint16_t kArenaScope = 0x0502;
		constexpr const char* kArenaOwner = "chroma_steady";

		struct Params
		{
			// Signal bit depth of the source code units (8 -> *4, 10 -> *1, 12 -> /4).
			int colorDepth = 10;
			// Active picture in luma pixels (empty = whole plane). Bars never bleed into active picture or vice versa.
			ActiveRect active;
			// True when the stream/container explicitly stated chroma siting (read from source.planes[1..].shift_x/y).
			// False applies the ENLARGE-02/release fallback: left (-0.5, 0.0) for SDR, top-left (-0.5, -0.5) for BT.2020 PQ.
			bool hasExplicitSiting = true;
                        // True for interlaced / field-encoded inputs (rejected cleanly: STEADY is progressive-only).
                        bool isInterlaced = false;
			// Optional VramUsers governor ID registered by the host (0 = do not call VramUsers::Declare).
			uint16_t vramUserId = 0;
			// Optional shared scratch arena (render thread). Non-null: all 5 intermediate textures come from the arena.
			// Null: private module-owned textures (standalone/unit-test use).
			VpSkeleton::ScratchArena<VpSkeleton::PlTexBackend>* arena = nullptr;
			// Test / negative-control overrides (all default to the frozen spec values).
			DebugOverrides overrides;
		};

		struct Stats
		{
			int passCount = 0;                  // 5 on active 4:2:0 / 4:2:2 path; 0 on 4:4:4 passthrough
			uint64_t outputBytes = 0;           // kept output texture bytes (W * H * bpp)
			uint64_t tempBytes = 0;             // intermediate texture bytes across passes 1..4
			bool tempsInArena = false;          // true when intermediates came from Params::arena
			bool usedFloatIntermediates = false;// false for UNORM 8/10/12-bit sources (16-bit integer textures used)
			double effectiveShiftX = 0.0;       // actual shift applied (after fallback if !hasExplicitSiting)
			double effectiveShiftY = 0.0;
		};

		class Module
		{
		public:
			Module() = default;
			~Module();
			Module(const Module&) = delete;
			Module& operator=(const Module&) = delete;

			// Runs STEADY on `source` and writes the resulting 4:4:4-chroma frame into `out`.
			// On 4:4:4 input, `out` = `source` with 0 passes and returns true.
			// On any failure, returns false with LastError() populated and `out` untouched.
			bool Apply(pl_gpu gpu, pl_dispatch dispatch, const pl_frame& source, const Params& params, pl_frame& out);

			// Owner-GPU-safe teardown (safe to call with nullptr or a different pl_gpu after device loss/recreate).
			void Release(pl_gpu gpu);

			const std::string& LastError() const { return m_error; }
			const std::string& Status() const { return m_status; }
			unsigned long long Failures() const { return m_failures; }
			bool ScratchShort() const { return m_scratchShort; }
			const Stats& LastStats() const { return m_stats; }

			// Memory footprint helpers for VRAM budgeting and arena planning.
                        static uint64_t TextureBytes(int W, int H, int cw, int ch, bool tempsInArena = false, bool floatIntermediates = false, int rw = 0);
			static std::vector<VpSkeleton::ArenaRequest> ArenaRequests(pl_gpu gpu, int W, int H, int cw, int ch, bool floatIntermediates = false);
			static VpSkeleton::VramUser DeclaredUser(uint16_t userId, int W, int H, int cw, int ch,
                                bool tempsInArena = false, bool floatIntermediates = false, int rw = 0);

		private:
			struct Impl;
			Impl* m_impl = nullptr;
			std::string m_error;
			std::string m_status = "off";
			unsigned long long m_failures = 0;
			bool m_scratchShort = false;
			Stats m_stats;
		};
	}
}
