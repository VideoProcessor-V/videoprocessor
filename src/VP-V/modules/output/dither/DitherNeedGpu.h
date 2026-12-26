// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// output.dither / dither need map on the GPU (libplacebo wrapper, header-only, namespace DitherNeed::Gpu).
//
//   BlockPass  one compute pass over the region block grid (DitherNeedGlsl.h: BlockPassHeaderGlsl / BlockPassBodyGlsl): reads
//              the grain split's block texture, the region precursors (+ aux) and the two light-level tables, applies the law
//              and the temporal state, and writes the per-block extra amplitude. It owns two tiny rgba32f block-grid textures
//              used as ping-pong (previous / new state): THE PRODUCT ITSELF is the newest of them (Current(), e in .x).
//              The flags come from DitherNeed::StateTracker::Decide (the same decision MapT takes; no CPU planes needed): reset
//              (no valid state, discontinuity, grid / LUT / colour depth / aBase change) and off (missing input, not needed,
//              setting off). BlockPass::Step does Decide + input validation + the pass; a skipped, missing or failed frame
//              Invalidate()s the product (Current() is null, the guard binds nothing, the sigma-delta sees no map).
//   HookGuard  binds the product to the sigma-delta hook(s) of a frame: dither_need = 1, the output-pixel -> block-grid mapping
//              (dn_scale_x/y, dn_off_x/y, dn_block) and the texture VPDN, through CustomHookChain::SetHookParameter and the
//              libplacebo fork's pl_mpv_user_shader_set_texture (patch 0004; PL_VP_MPV_USER_SHADER_SET_TEXTURE). Restored
//              (dither_need 0, VPDN unbound) by Release() / the destructor. Without the fork call Apply() sets nothing.
//
// VRAM cost (the whole product): state = 2 x blocks x 16 bytes (two rgba32f block-grid textures). 1080p at block 16:
// 120 x 68 = 8160 blocks = 261 KB; 4K at block 32 is smaller than that. Negligible beside the grain split (32 B per
// pixel). Cost of the pass: one thread per block, about 30 texel reads and two LUT fetch pairs, far below 0.05 ms (estimate).
// Threading: render thread only.
#pragma once

// CustomHookParameters.h, not CustomHookChain.h: HookGuard needs only SetHookParameter, and this keeps the header MFC-free
// (CustomHookChain.h -> MadVRShaderLoader.h -> VideoState.h -> afxstr.h), so the Beta test host can use the real HookGuard.
#include <VP-V/modules/output/dither/CustomHookParameters.h>
#include <VP-V/modules/output/dither/DitherNeed.h>
#include <VP-V/modules/output/dither/DitherNeedGlsl.h>
#include <VP-V/modules/repair/grain_split/GpuPassUtil.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <algorithm>
#include <string>
#include <vector>

namespace DitherNeed
{
	namespace Gpu
	{
		// Everything one block pass needs. The textures are the SHARED products (not owned here).
		struct Args
		{
			pl_tex gsBlocks = nullptr;                                         // grain split blocks (N in .x), grid size
			pl_tex precursors[RegionEvidence::kPrecursorTextures] = {};        // s0 .. s4 and aux, grid size
			pl_tex lut = nullptr;                                              // light_level_lut, 1024 x 1
			pl_tex lutOut = nullptr;                                           // light_level_out, 1024 x 1
			int srcW = 0, srcH = 0;                                             // optional source dims for nested P10 grid validation
			int gridW = 0, gridH = 0;                                          // the block grid
			int blockPx = 16;                                                  // block edge in source pixels (re_block)
			int grainBlockPx = 0;                                              // P10 grain block edge in source px (0 = same as blockPx)
			RegionEvidence::AccessorUniforms derive;                           // RegionEvidence::Uniforms(DeriveParams)
			Params params;
			double qOut = 4.0;                                                 // DitherNeed::QOut(colorBits)
			double alpha = 1.0;                                                // DitherNeed::AlphaFor(dt, tau)
			bool reset = true;                                                 // e = target for every block
			bool off = false;                                                  // skipped frame: Run() invalidates and returns
			// W4-6.5 (T2#2): optional P3 motion field and P7 projective homography for temporal state advection.
			pl_tex motionField = nullptr;                                      // P3 verified analysis field (vx, vy, trust, _)
			float fieldPitch[2] = { 16.0f, 16.0f };                            // source pixels per P3 field block
			float motionScale = 1.0f;                                          // scale from P3 .xy to source pixels
			float homography[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f }; // P7 row-major 3x3 (source px)
			bool hasMotion = false;
			bool hasHomography = false;
		};

		// Internal linkage, as SigmaDeltaVectors: the bodies depend on which libplacebo the translation unit sees.
		namespace
		{
			inline bool Supported()
			{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
				return true;
#else
				return false;
#endif
			}
		}

		class BlockPass
		{
		public:
			BlockPass() = default;
			~BlockPass() = default;   // textures belong to the gpu: Release
			BlockPass(const BlockPass&) = delete;
			BlockPass& operator=(const BlockPass&) = delete;

			// Tests read the state back.
			void SetHostReadable(bool on) { m_hostReadable = on; }

			// Input validation (precursors fit the block grid; grain blocks match the block grid or an integer-multiple nested P10 grid;
			// the LUT tables are 1024 wide): the DitherNeed::Missing bits.
			static unsigned Validate(const Args& a)
			{
				unsigned m = 0;
				auto size = [](pl_tex t, int w, int h) { return t && t->params.w == w && t->params.h == h; };
				if (!a.gsBlocks) m |= kNoGrain;
				else
				{
					const int effGrainB = a.grainBlockPx > 0 ? a.grainBlockPx : a.blockPx;
					bool gsFit = false;
					if (a.blockPx > 0 && effGrainB == a.blockPx)
					{
						gsFit = size(a.gsBlocks, a.gridW, a.gridH);
					}
					else if (a.blockPx > 0 && effGrainB > a.blockPx && (effGrainB % a.blockPx) == 0 && a.gridW > 0 && a.gridH > 0)
					{
						const int w = a.srcW > 0 ? a.srcW : a.gridW * a.blockPx;
						const int h = a.srcH > 0 ? a.srcH : a.gridH * a.blockPx;
						const RegionEvidence::Grid expG = RegionEvidence::MakeGrid(w, h, effGrainB);
						gsFit = size(a.gsBlocks, expG.gw, expG.gh);
					}
					if (!gsFit) m |= kGrainGridMismatch;
				}
				bool havePre = true, preFit = true;
				for (pl_tex t : a.precursors)
				{
					if (!t) havePre = false;
					else if (!size(t, a.gridW, a.gridH)) preFit = false;
				}
				if (!havePre) m |= kNoPrecursors;
				else if (!preFit) m |= kEvidenceGridMismatch;
				if (!a.lut || !a.lutOut) m |= kNoLut;
				else if (!size(a.lut, LightLevel::kLutSize, 1) || !size(a.lutOut, LightLevel::kLutSize, 1)) m |= kLutSizeMismatch;
				return m;
			}

			struct StepResult
			{
				Decision decision;       // from the shared StateTracker (status text included)
				bool ran = false;        // the block pass ran: Current() is the product
				unsigned missing = 0;    // decision.missing: the caller's bits + the validation + kPassFailed
			};

			// One frame: Decide (the caller's `fa.missing`, e.g. no LUT / unsupported domain / no set_texture, plus the GPU
			// input validation), then the pass when On. Every other outcome Invalidate()s the product. The block-grid geometry
			// of `fa` and `a` must agree (fa.grid.gw/gh/B = a.gridW/gridH/blockPx). a.reset / a.off are set from the decision.
			// The pass values (params, qOut, alpha) are taken from `fa`, the one copy of the frame's values; a block grid that
			// `fa` and `a` disagree on is a grain-grid mismatch. requireBind (default true): the product is useless without the
			// fork's set_texture, so the frame reports kNoSetTexture; pass false to exercise the block pass alone.
			StepResult Step(pl_gpu gpu, pl_dispatch dispatch, Args a, FrameArgs fa, bool requireBind = true)
			{
				StepResult r;
				if (fa.enabled)   // a missing product must read Unavailable, not NotNeeded, exactly as on the CPU
				{
					fa.missing |= Validate(a);
					if (fa.grid.gw != a.gridW || fa.grid.gh != a.gridH || fa.grid.B != a.blockPx) fa.missing |= kGrainGridMismatch;
					if (requireBind && !Supported()) fa.missing |= kNoSetTexture;
				}
				a.params = fa.params;
				a.qOut = QOut(fa.colorBits);
				a.alpha = AlphaFor(fa.dtSeconds, fa.params.tauSeconds);
				r.decision = m_tracker.Decide(fa);
				r.missing = r.decision.missing;
				if (r.decision.off) { Invalidate(); return r; }
				a.reset = r.decision.reset;
				a.off = false;
				if (!Run(gpu, dispatch, a))
				{
					m_tracker.Invalidate();
					Invalidate();
					fa.missing |= kPassFailed;
					r.decision.result = Result::Unavailable;
					r.decision.off = true;
					r.decision.reset = false;
					r.decision.missing = fa.missing;
					r.decision.status = StatusOf(true, fa.missing, true);
					r.missing = fa.missing;
					return r;
				}
				r.ran = true;
				return r;
			}

			// A skipped frame (setting off, not needed, an input missing, a failed pass): nothing is bound, the next pass resets.
			void Invalidate() { m_valid = false; m_tracker.Invalidate(); }

			// One pass. A (re)created state texture forces reset (its contents are undefined) and clears the valid flag; the
			// flag is set again only by a successful pass; a failed pass invalidates. a.off = Invalidate and return true.
			bool Run(pl_gpu gpu, pl_dispatch dispatch, const Args& a)
			{
				using namespace VpvGpu;
				m_error.clear();
				if (a.off) { Invalidate(); return true; }
				if (!gpu || !dispatch || !a.gsBlocks || !a.lut || !a.lutOut || a.gridW < 1 || a.gridH < 1 || a.blockPx < 1)
				{
					Invalidate();
					m_error = "dither need: invalid input";
					return false;
				}
				for (pl_tex t : a.precursors)
					if (!t) { Invalidate(); m_error = "dither need: missing precursor texture"; return false; }
				if (const unsigned bad = Validate(a))
				{
					Invalidate();
					m_error = "dither need: " + MissingText(bad);
					return false;
				}
				const pl_fmt f4 = FloatFormat(gpu, 4);
				if (m_ownerGpu && m_ownerGpu != gpu)
				{
					// SCO-S-3: handles belong to another pl_gpu that may already be destroyed; forget without dereferencing it.
					m_tex[0] = m_tex[1] = nullptr;
					m_valid = false;
					m_cur = 0;
					m_w = m_h = 0;
					m_tracker.Invalidate();
					m_ownerGpu = nullptr;
				}
				m_ownerGpu = gpu;
				bool fresh = !m_valid || m_w != a.gridW || m_h != a.gridH;
				for (int i = 0; i < 2; ++i)
				{
					pl_tex before = m_tex[i];
					const bool willRecreate = !before || before->params.w != a.gridW || before->params.h != a.gridH ||
						before->params.format != f4 || !before->params.sampleable || !before->params.storable ||
						before->params.host_readable != m_hostReadable;
					if (!EnsureState(gpu, m_tex[i], a.gridW, a.gridH, f4))
					{
						Invalidate();
						m_error = "dither need: no rgba32f storage texture";
						return false;
					}
					if (willRecreate || m_tex[i] != before) { fresh = true; m_valid = false; }
				}
				const int prev = m_cur, next = 1 - m_cur;
				const int reset = (a.reset || fresh) ? 1 : 0, off = 0;
				const int grid[2] = { a.gridW, a.gridH };
				const int block = a.blockPx;
				const int gsBlock = a.grainBlockPx > 0 ? a.grainBlockPx : a.blockPx;
				const float p0[4] = { static_cast<float>(a.params.aBase), static_cast<float>(a.params.aNeed),
					static_cast<float>(a.params.aMax), static_cast<float>(a.params.deadband) };
				const float p1[2] = { static_cast<float>(a.params.visLo), static_cast<float>(a.params.visHi) };
				const float qout = static_cast<float>(a.qOut), alpha = static_cast<float>(a.alpha);
				const bool useMotion = a.hasMotion && a.motionField != nullptr && a.motionField->params.sampleable &&
					a.motionField->params.w > 0 && a.motionField->params.h > 0 &&
					std::isfinite(a.fieldPitch[0]) && std::isfinite(a.fieldPitch[1]) &&
					a.fieldPitch[0] > 0.0f && a.fieldPitch[1] > 0.0f && std::isfinite(a.motionScale);
				double hInvD[9] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0 };
				bool useHomography = a.hasHomography && InvertHomography3x3(a.homography, hInvD);
				float h0[3] = { 1.0f, 0.0f, 0.0f };
				float h1[3] = { 0.0f, 1.0f, 0.0f };
				float h2[3] = { 0.0f, 0.0f, 1.0f };
				if (useHomography)
				{
					h0[0] = static_cast<float>(hInvD[0]); h0[1] = static_cast<float>(hInvD[1]); h0[2] = static_cast<float>(hInvD[2]);
					h1[0] = static_cast<float>(hInvD[3]); h1[1] = static_cast<float>(hInvD[4]); h1[2] = static_cast<float>(hInvD[5]);
					h2[0] = static_cast<float>(hInvD[6]); h2[1] = static_cast<float>(hInvD[7]); h2[2] = static_cast<float>(hInvD[8]);
					for (int i = 0; i < 3; ++i)
					{
						if (!std::isfinite(h0[i]) || !std::isfinite(h1[i]) || !std::isfinite(h2[i]))
						{
							useHomography = false;
							break;
						}
					}
				}
				pl_shader_var vars[17];
				int nvars = 0;
				vars[nvars++] = { pl_var_ivec2("re_grid"), grid, true };
				vars[nvars++] = { pl_var_int("re_block"), &block, true };
				vars[nvars++] = { pl_var_int("dn_gs_block"), &gsBlock, true };
				vars[nvars++] = { pl_var_vec4("re_d0"), a.derive.d0, true };
				vars[nvars++] = { pl_var_vec4("re_d1"), a.derive.d1, true };
				vars[nvars++] = { pl_var_vec4("re_d2"), a.derive.d2, true };
				vars[nvars++] = { pl_var_vec4("dn_p0"), p0, true };
				vars[nvars++] = { pl_var_vec2("dn_p1"), p1, true };
				vars[nvars++] = { pl_var_float("dn_qout"), &qout, true };
				vars[nvars++] = { pl_var_float("dn_alpha"), &alpha, true };
				vars[nvars++] = { pl_var_int("dn_reset"), &reset, true };
				vars[nvars++] = { pl_var_int("dn_off"), &off, true };
				if (useMotion)
				{
					vars[nvars++] = { pl_var_vec2("dn_field_pitch"), a.fieldPitch, true };
					vars[nvars++] = { pl_var_float("dn_motion_scale"), &a.motionScale, true };
				}
				if (useHomography)
				{
					vars[nvars++] = { pl_var_vec3("dn_h0"), h0, true };
					vars[nvars++] = { pl_var_vec3("dn_h1"), h1, true };
					vars[nvars++] = { pl_var_vec3("dn_h2"), h2, true };
				}
				pl_shader_desc desc[12];
				int ndesc = 0;
				desc[ndesc++] = Sampled("dn_gs", a.gsBlocks);
				desc[ndesc++] = Sampled("re_s0", a.precursors[0]);
				desc[ndesc++] = Sampled("re_s1", a.precursors[1]);
				desc[ndesc++] = Sampled("re_s2", a.precursors[2]);
				desc[ndesc++] = Sampled("re_s3", a.precursors[3]);
				desc[ndesc++] = Sampled("re_s4", a.precursors[4]);
				desc[ndesc++] = Sampled("re_aux", a.precursors[5]);
				desc[ndesc++] = Sampled("light_level_lut", a.lut);
				desc[ndesc++] = Sampled("light_level_out", a.lutOut);
				desc[ndesc++] = Sampled("dn_prev", m_tex[prev]);
				desc[ndesc++] = Storage("dn_state", m_tex[next]);
				if (useMotion)
					desc[ndesc++] = Sampled("dn_motion", a.motionField);
				std::string header;
				if (useMotion) header += "#define DN_HAS_MOTION 1\n";
				if (useHomography) header += "#define DN_HAS_HOMOGRAPHY 1\n";
				header += BlockPassHeaderGlsl();
				const int gx = (a.gridW + 15) / 16, gy = (a.gridH + 15) / 16;
				if (!Pass(dispatch, "VideoProcessor dither need: block pass", header, BlockPassBodyGlsl(), desc, ndesc, vars, nvars, gx, gy, 0))
				{
					Invalidate();
					m_error = "dither need: block pass failed";
					return false;
				}
				if (useMotion)
				{
					++m_motionAdvectedFrames;
					m_lastMotionMode = useHomography ? "p3+p7" : "p3";
				}
				else if (useHomography)
				{
					++m_homographyAdvectedFrames;
					m_lastMotionMode = "p7";
				}
				else
				{
					++m_staticFallbackFrames;
					m_lastMotionMode = "static (no P3/P7 motion bound)";
				}
				m_cur = next;
				m_valid = true;
				m_w = a.gridW; m_h = a.gridH;
				return true;
			}

			unsigned long long MotionAdvectedFrames() const { return m_motionAdvectedFrames; }
			unsigned long long HomographyAdvectedFrames() const { return m_homographyAdvectedFrames; }
			unsigned long long StaticFallbackFrames() const { return m_staticFallbackFrames; }
			const std::string& LastMotionMode() const { return m_lastMotionMode; }

			// The newest state (e in .x), valid after a successful Run until the next Run or Release; null before the first.
			pl_tex Current() const { return m_valid ? m_tex[m_cur] : nullptr; }
			int GridW() const { return m_w; }
			int GridH() const { return m_h; }
			// Actual allocated VRAM of both rgba32f ping-pong textures (16 bytes/texel), including while invalidated.
			size_t VramBytes() const
			{
				size_t bytes = 0;
				for (pl_tex t : m_tex)
					if (t) bytes += static_cast<size_t>(t->params.w) * static_cast<size_t>(t->params.h) * 16u;
				return bytes;
			}
			const std::string& LastError() const { return m_error; }
			const StateTracker& Tracker() const { return m_tracker; }

			void Release(pl_gpu gpu)
			{
				if (gpu && (!m_ownerGpu || m_ownerGpu == gpu))
					for (pl_tex& t : m_tex)
						if (t) pl_tex_destroy(gpu, &t);
				m_tex[0] = m_tex[1] = nullptr;
				m_ownerGpu = nullptr;
				m_valid = false;
				m_cur = 0;
				m_w = m_h = 0;
				m_tracker.Invalidate();
			}

		private:
			bool EnsureState(pl_gpu gpu, pl_tex& tex, int w, int h, pl_fmt fmt) const
			{
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt;
				tp.sampleable = true;
				tp.storable = true;
				tp.host_readable = m_hostReadable;
				return fmt && pl_tex_recreate(gpu, &tex, &tp);
			}

			pl_gpu m_ownerGpu = nullptr;
			pl_tex m_tex[2] = { nullptr, nullptr };
			int m_cur = 0, m_w = 0, m_h = 0;
			bool m_valid = false, m_hostReadable = false;
			std::string m_error, m_lastMotionMode;
			unsigned long long m_motionAdvectedFrames = 0, m_homographyAdvectedFrames = 0, m_staticFallbackFrames = 0;
			StateTracker m_tracker;
		};

		// Output pixel -> block grid mapping: src = (pos + 0.5) * scale + off (source pixels), block edge in source pixels
		// (DitherNeed::SampleExtra's arguments).
		struct Placement
		{
			float scaleX = 1.0f, scaleY = 1.0f, offX = 0.0f, offY = 0.0f;
			int blockPx = 16;
		};

		// Exact affine output-pixel -> source-pixel placement derived from source and target crops:
		//   src = (pos + 0.5) * scale + off,  scale = (src1 - src0) / (dst1 - dst0),  off = src0 - dst0 * scale.
		// Rejects degenerate source or target crops (srcW/srcH/dstW/dstH <= 0), non-positive blockPx, or non-finite values.
		inline bool PlacementFromCrops(float srcX0, float srcY0, float srcX1, float srcY1,
			float dstX0, float dstY0, float dstX1, float dstY1, int blockPx, Placement& out)
		{
			const float dstW = dstX1 - dstX0;
			const float dstH = dstY1 - dstY0;
			const float srcW = srcX1 - srcX0;
			const float srcH = srcY1 - srcY0;
			if (!(dstW > 0.0f) || !(dstH > 0.0f) || !(std::fabs(srcW) > 0.0f) || !(std::fabs(srcH) > 0.0f) || blockPx <= 0 ||
				!std::isfinite(dstW) || !std::isfinite(dstH) || !std::isfinite(srcW) || !std::isfinite(srcH) ||
				!std::isfinite(srcX0) || !std::isfinite(srcY0) || !std::isfinite(dstX0) || !std::isfinite(dstY0))
				return false;
			out.scaleX = srcW / dstW;
			out.scaleY = srcH / dstH;
			out.offX = srcX0 - dstX0 * out.scaleX;
			out.offY = srcY0 - dstY0 * out.scaleY;
			out.blockPx = blockPx;
			const float absSX = std::fabs(out.scaleX);
			const float absSY = std::fabs(out.scaleY);
			return std::isfinite(out.scaleX) && std::isfinite(out.scaleY) &&
				std::isfinite(out.offX) && std::isfinite(out.offY) &&
				absSX >= 1e-6f && absSX <= 1e6f && absSY >= 1e-6f && absSY <= 1e6f;
		}

		// D6 #5: libplacebo's OUTPUT-stage hook FBO is crop-sized (0..dstW, 0..dstH), matching
		// OcclusionMaskHook.cpp:143-148. Passing targetCrop.x0/y0 directly into PlacementFromCrops
		// double-subtracts the letterbox/pillarbox origin; pass crop-local (0, 0, dstW, dstH) instead.
		inline bool PlacementFromOutputCrops(const pl_rect2df& srcCrop, const pl_rect2df& targetCrop,
			int blockPx, Placement& out)
		{
			if (!std::isfinite(targetCrop.x0) || !std::isfinite(targetCrop.y0) ||
				!std::isfinite(targetCrop.x1) || !std::isfinite(targetCrop.y1))
				return false;
			const float dstW = std::fabs(targetCrop.x1 - targetCrop.x0);
			const float dstH = std::fabs(targetCrop.y1 - targetCrop.y0);
			return PlacementFromCrops(
				srcCrop.x0, srcCrop.y0, srcCrop.x1, srcCrop.y1,
				0.0f, 0.0f, dstW, dstH,
				blockPx, out);
		}

		// Internal linkage, as SigmaDeltaVectors: the bodies depend on which libplacebo the translation unit sees.
		namespace
		{
			inline bool SetState(const pl_hook* hook, pl_tex state)
			{
#ifdef PL_VP_MPV_USER_SHADER_SET_TEXTURE
				return hook && hook->priv && pl_mpv_user_shader_set_texture(hook, "VPDN", state);
#else
				(void)hook;
				(void)state;
				return false;
#endif
			}

			// Sets dither_need 1, the mapping and VPDN on every sigma-delta hook of the frame; a hook that does not take the
			// texture goes back to dither_need 0. Restored when released or destroyed (i.e. after this render).
			class HookGuard
			{
			public:
				HookGuard() = default;
				HookGuard(const HookGuard&) = delete;
				HookGuard& operator=(const HookGuard&) = delete;
				~HookGuard() { Release(); }

				// True when any hook took the product. Without the fork call (7.360) nothing is set and false is returned
				// (the caller reports DitherNeed::kNoSetTexture / kPassFailed from MissingAfterApply). A null state binds nothing.
				bool Apply(const pl_hook* const* hooks, int count, pl_tex state, const Placement& p)
				{
					Release();
					if (!Supported() || !state || !hooks) return false;
					for (int i = 0; i < count; ++i)
					{
						const pl_hook* hook = hooks[i];
						if (!hook || !CustomHookChain::SetHookParameter(hook, "dither_need", 1.0)) continue;
						CustomHookChain::SetHookParameter(hook, "dn_scale_x", p.scaleX);
						CustomHookChain::SetHookParameter(hook, "dn_scale_y", p.scaleY);
						CustomHookChain::SetHookParameter(hook, "dn_off_x", p.offX);
						CustomHookChain::SetHookParameter(hook, "dn_off_y", p.offY);
						CustomHookChain::SetHookParameter(hook, "dn_block", static_cast<double>(p.blockPx));
						if (SetState(hook, state))
							m_applied.push_back(hook);
						else
							CustomHookChain::SetHookParameter(hook, "dither_need", 0.0);
					}
					return !m_applied.empty();
				}

				// The Missing bit to report when Apply returned false for a non-null state.
				static unsigned MissingAfterApply() { return Supported() ? kPassFailed : kNoSetTexture; }

				void Release()
				{
					for (const pl_hook* hook : m_applied)
					{
						CustomHookChain::SetHookParameter(hook, "dither_need", 0.0);
						SetState(hook, nullptr);
					}
					m_applied.clear();
				}

			private:
				std::vector<const pl_hook*> m_applied;
			};
		}
	}
}
