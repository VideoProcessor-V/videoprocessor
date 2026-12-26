// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-D job A red tests (p3-audit\cf-d-spec.md "Item 1", contract "Red A"; owner 11-29 OD:1126 "(a) extend P11 to RGB/cropped,
// delete the private prepass, ceiling 0"; rule 16 one computation per shared unit, no silent fallbacks). The debander runs its
// grain split ONLY on the shared products: (P10 or P10c or kBandMemo) AND P11; a plane without them is returned unchanged with a
// visible reason; the private low band (SplitLowBand) and the private contour tensor prepass are gone.
//   R-A1  pass census, lane OFF (owner fills registered): zero private split passes on a YCbCr luma + chroma frame; P11 / P12 owner
//         computes == 1 per (frame, key) with two readers (debander + detail pulse). Controls: the census sees the main passes;
//         another frame is one more compute (the counter is live).
//   R-A2  letterboxed + re-based plane (fieldScale 2): the P11 / P12 CROP variants are read at the NATIVE luma size with the rect
//         in native pixels (the memo key the debander asked is that one: a later reader reuses it); bars byte-exact. Control: the
//         plane-size key is another fill.
//   R-A3  measured picture: lane-ON uncropped frames bit-identical to a frozen copy of the 953515e85 main pass
//         (DebanderFrozen953515e85.h); lane-OFF uncropped and re-based letterboxed frames measured against the test-side oracle of
//         the pre-change private path (GrainModel::DebandSplit, GrainReferenceModel.h), max / mean logged, bound = the deband
//         threshold (prepair-e3b-api.md INTEGRATOR DECISIONS, Lead 2 rule: "bound = the deband threshold, no tighter claim").
//   R-A4  every decline (no memo, sequence 0, P10 + kBandMemo absent, P11 absent, RGB without its P10 / kBandMemo, re-based slot plane
//         without kRebasedPlanes: under CF-D D both are served when their products are) -> the output plane
//         equals the input bit for bit, Apply is not a failure (libplacebo's deband must not take the plane back either), the
//         reason is non-empty in LastGrainGuardFallback() / LastBandMemoFallback(), and the next served frame releases it and
//         changes pixels (negative control). The catalog row `deband.grain_products_missing` exists (its engagement through the
//         entrance segment: DebandExtraProductsTests).
//   R-A5  source census: no `split_low`, `split_tensor`, `SPLIT_TENSOR_BODY` or `SplitLowBand` left in the production files of
//         src/VP-V/modules/repair/deband (tests/ excluded: they name the tokens to look for and hold the frozen oracle).
// RED at 953515e85: the private passes run (R-A1/A2/A3 census), the crop variant is "not asked" with fieldScale != 1 (R-A2),
// declined planes are debanded privately (R-A4), the catalog row is absent (R-A4), the tokens are present (R-A5).
#include "pch.h"
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/tests/support/LightLevelKernelRig.h>
#include <VP-V/tests/support/DispatchPassCensus.h>
#include <VP-V/modules/repair/deband/tests/DebanderFrozen953515e85.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/vprenderer/GrainPreserve.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		namespace PC = VpvTestSupport;
		namespace Frozen = FrozenDebander953515e85;

		constexpr int kCW = kW / 2, kCH = kH / 2;                    // 4:2:0 chroma of the rig's luma
		constexpr double kFieldScale = 2.0;                          // native px per re-based plane px
		constexpr int kNW = 2 * kW, kNH = 2 * kH, kNBar = 2 * kBar;  // the native (P13) luma behind a re-based plane
		constexpr uint64_t kSeq1 = 6101u, kSeq2 = 6102u, kSeq3 = 6103u;
		const char* const kGrainRow = "deband.grain_products_missing";

		// ---- frames -------------------------------------------------------------------------------------------------------

		// A semi-planar CbCr plane: 4-code stairs every 8 px (Cb rising, Cr falling) plus white grain (sigma 2 codes).
		pl_tex UploadChroma(World& w, unsigned seed)
		{
			std::mt19937 rng(seed);
			std::normal_distribution<double> grain(0.0, 2.0);
			std::vector<uint16_t> raw(static_cast<size_t>(kCW) * kCH * 2u);
			for (int y = 0; y < kCH; ++y)
				for (int x = 0; x < kCW; ++x)
				{
					const size_t i = (static_cast<size_t>(y) * kCW + x) * 2u;
					const int cb = static_cast<int>(std::lround(480.0 + 4.0 * (x / 8) + grain(rng)));
					const int cr = static_cast<int>(std::lround(560.0 - 4.0 * (x / 8) + grain(rng)));
					raw[i] = static_cast<uint16_t>((std::max)(0, (std::min)(1023, cb)) << 6);
					raw[i + 1] = static_cast<uint16_t>((std::max)(0, (std::min)(1023, cr)) << 6);
				}
			pl_tex_params p{};
			p.w = kCW;
			p.h = kCH;
			p.format = pl_find_named_fmt(w.gpu, "rg16");
			p.sampleable = true;
			p.blit_src = true;
			p.initial_data = raw.data();
			pl_tex t = pl_tex_create(w.gpu, &p);
			Assert::IsNotNull(t, L"rg16 chroma upload");
			return t;
		}

		pl_frame YuvFrame(pl_tex luma, pl_tex chroma)
		{
			pl_frame f = LumaFrame(luma);
			f.num_planes = 2;
			f.planes[1].texture = chroma;
			f.planes[1].components = 2;
			f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			pl_frame_set_chroma_location(&f, PL_CHROMA_CENTER);
			return f;
		}

		// P13 for `seq` on a side: the luma (+ optional CbCr) and the half plane its kP1HalfLuma view serves. `crop` = the facts'
		// active rect (empty = the full plane).
		void OfferPlanes(Side& s, uint64_t seq, pl_tex luma, pl_tex half, pl_tex chroma, const pl_rect2df& crop = pl_rect2df{})
		{
			Vpv::Capture::SourcePlaneSet set;
			set.seq = seq;
			set.planes = chroma != nullptr ? 2 : 1;
			set.tex[0] = luma;
			set.components[0] = 1;
			if (chroma != nullptr)
			{
				set.tex[1] = chroma;
				set.components[1] = 2;
			}
			set.repr = LumaFrame(luma).repr;
			set.crop = crop;
			set.sourceBits = 10;
			set.origin = "cf-d red a";
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&s.hostTag, set), L"P13 offer");
			if (half != nullptr)
				s.halves.emplace_back(seq, half);
		}

		// The re-based picture: a native letterboxed luma (kNW x kNH, bars kNBar rows) and the plane the debander sees after the
		// re-base (its 2 x 2 box mean, kW x kH, bars kBar rows). The native 2 x 2 half IS that plane (the kP1HalfLuma input).
		struct Rebased
		{
			std::vector<int> native, plane;
			pl_tex nativeLuma = nullptr, nativeHalf = nullptr, planeLuma = nullptr;
		};

		Rebased MakeRebased(World& w)
		{
			Rebased r;
			std::mt19937 rng(4711u);
			std::normal_distribution<double> grain(0.0, 2.0);
			r.native.assign(static_cast<size_t>(kNW) * kNH, 40);
			for (int y = kNBar; y < kNH - kNBar; ++y)
				for (int x = 0; x < kNW; ++x)
				{
					const double texture = (x > kNW / 2 && ((x / 6 + y / 6) % 2)) ? 6.0 : (x > kNW / 2 ? -6.0 : 0.0);
					r.native[static_cast<size_t>(y) * kNW + x] = static_cast<int>(std::lround(300.0 + 4.0 * (x / 32) + texture + grain(rng)));
				}
			r.plane.assign(static_cast<size_t>(kW) * kH, 0);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
				{
					const size_t i = static_cast<size_t>(2 * y) * kNW + 2 * x;
					r.plane[static_cast<size_t>(y) * kW + x] = (r.native[i] + r.native[i + 1] + r.native[i + kNW] + r.native[i + kNW + 1] + 2) / 4;
				}
			r.nativeLuma = w.Upload(ToRaw(r.native), kNW, kNH);
			r.nativeHalf = w.Upload(ToRaw(r.plane), kW, kH);
			r.planeLuma = w.Upload(ToRaw(r.plane), kW, kH);
			return r;
		}

		void ReleaseRebased(World& w, Rebased& r)
		{
			for (pl_tex* t : { &r.nativeLuma, &r.nativeHalf, &r.planeLuma })
				if (*t)
					pl_tex_destroy(w.gpu, t);
		}

		pl_rect2df NativeLetterboxCrop() { return { 0.0f, static_cast<float>(kNBar), static_cast<float>(kNW), static_cast<float>(kNH - kNBar) }; }

		// The re-based plane's letterbox (plane px) mapped to native luma px by the field scale (both sides integral: exact).
		G::ActiveRect NativeRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = static_cast<int>(kBar * kFieldScale);
			r.x1 = static_cast<int>(kW * kFieldScale);
			r.y1 = static_cast<int>((kH - kBar) * kFieldScale);
			return r;
		}

		// ---- owners ------------------------------------------------------------------------------------------------------

		void ServeP11P12Owners(Side& s)
		{
			s.Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
			s.Register(VpSkeleton::kP12LightLevel, R::kP12CropUnit, R::MakeP12CropOwnerFill());
		}

		// A stand-in for the "stage after re-base" P10 (OQ1 option 1, not built yet): the grain split of the RE-BASED plane, through
		// the production Splitter on the fill's GPU context, for keys of exactly that plane's size (any rect / scale / depth the key
		// asks). Every other key declines (the native P10 is not this test's subject).
		struct RebasedP10
		{
			pl_tex plane = nullptr;
			pl_color_repr repr{};
			int computes = 0;
			struct Held
			{
				G::Frame frame;
				G::ContextHold hold;
			};
			VpSkeleton::OwnerFill Fill()
			{
				VpSkeleton::OwnerFill f;
				f.variantAxes = G::VariantOwner::ServedAxes();
				f.reserveFor = &G::VariantOwner::ReserveFor;
				f.frameScoped = true;
				f.fill = [this](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					const VK& v = req.variant;
					const int w = plane->params.w, h = plane->params.h;
					if (req.gpu == nullptr || v.plane != 0 || v.width != static_cast<uint32_t>(w) || v.height != static_cast<uint32_t>(h))
					{
						out.declineReason = "test stage-after-re-base P10: only the re-based plane is served";
						return false;
					}
					const double scale = G::ScaleOfAxis(v.scale);
					const int bits = v.codeUnit != 0 ? static_cast<int>(v.codeUnit) : GrainSplit::DefaultParams().sourceBits;
					GrainSplit::Params law = GrainSplit::DefaultParams();
					law.sourceBits = bits;
					const G::ActiveRect rect = G::RectOfKey(v, w, h);
					const std::shared_ptr<Held> held = std::make_shared<Held>();
					G::Splitter splitter;
					if (!splitter.Compute(*req.gpu, plane, 0, VpvGpu::CodeUnit(plane, repr.bits, bits), scale, G::BlockFor(scale), law, req.seq,
						held->hold, rect.x0, rect.y0, rect.x1, rect.y1, false))
					{
						out.declineReason = "test stage-after-re-base P10: " + splitter.LastError();
						return false;
					}
					held->frame = splitter.Out();
					out.gpu.resource = &held->frame;
					out.gpu.width = static_cast<uint32_t>(held->frame.w);
					out.gpu.height = static_cast<uint32_t>(held->frame.h);
					out.gpu.bytes = held->hold.bytes;
					out.gpu.keepAlive = held;
					++computes;
					return true;
				};
				return f;
			}
		};

		// The lane's slots for the lane-ON case: the memo's first G2 source answering the plain key of the watched products with
		// one texture each (as LaneStub, one texture per product). Declare it BEFORE the World.
		struct MapLane
		{
			std::map<VpSkeleton::ProductId, pl_tex> tex;
			std::map<VpSkeleton::ProductId, int> asks;
			void Bind(VpSkeleton::SkeletonMemo& memo)
			{
				VpSkeleton::LaneSlotSource src;
				src.token = this;
				src.read = [this](VpSkeleton::ProductId id, uint64_t, VpSkeleton::AcquireForm, VpSkeleton::LaneSlotSource::Read* out) {
					const auto it = tex.find(id);
					if (it == tex.end())
						return VpSkeleton::LaneSlotSource::State::NotLaneProduct;
					++asks[id];
					out->gpu.resource = const_cast<void*>(static_cast<const void*>(it->second));
					out->gpu.view = out->gpu.resource;
					out->gpu.width = static_cast<uint32_t>(it->second->params.w);
					out->gpu.height = static_cast<uint32_t>(it->second->params.h);
					return VpSkeleton::LaneSlotSource::State::Present;
				};
				memo.SetLaneSource(src);
			}
			int Asks(VpSkeleton::ProductId id) const
			{
				const auto it = asks.find(id);
				return it == asks.end() ? 0 : it->second;
			}
		};

		pl_tex UploadRgba32f(World& w, const std::vector<float>& v, int gw, int gh)
		{
			pl_tex_params p{};
			p.w = gw;
			p.h = gh;
			p.format = pl_find_named_fmt(w.gpu, "rgba32f");
			p.sampleable = true;
			p.initial_data = v.data();
			pl_tex t = pl_tex_create(w.gpu, &p);
			Assert::IsNotNull(t, L"rgba32f upload");
			return t;
		}

		// Lane-layout P11 re_s1 for the luma codes: per block (B = RegionEvidence::BlockSizeFor(h)) the structure tensor of central
		// differences (jxx, jyy, jxy) and the mean Laplacian^2 (lap_e), in 10-bit codes^2 (the channel layout BODY reads).
		std::vector<float> LaneP11(const std::vector<int>& c, int w, int h, int& gw, int& gh)
		{
			const int B = RegionEvidence::BlockSizeFor(h);
			gw = (w + B - 1) / B;
			gh = (h + B - 1) / B;
			auto at = [&](int x, int y) { return static_cast<double>(c[static_cast<size_t>((std::max)(0, (std::min)(h - 1, y))) * w
				+ (std::max)(0, (std::min)(w - 1, x))]); };
			std::vector<float> v(static_cast<size_t>(gw) * gh * 4u, 0.0f);
			for (int by = 0; by < gh; ++by)
				for (int bx = 0; bx < gw; ++bx)
				{
					double sxx = 0.0, syy = 0.0, sxy = 0.0, lap = 0.0;
					int n = 0;
					for (int y = by * B; y < (std::min)(h, by * B + B); ++y)
						for (int x = bx * B; x < (std::min)(w, bx * B + B); ++x)
						{
							const double gx = 0.5 * (at(x + 1, y) - at(x - 1, y)), gy = 0.5 * (at(x, y + 1) - at(x, y - 1));
							const double l = 4.0 * at(x, y) - at(x - 1, y) - at(x + 1, y) - at(x, y - 1) - at(x, y + 1);
							sxx += gx * gx;
							syy += gy * gy;
							sxy += gx * gy;
							lap += l * l;
							++n;
						}
					const size_t i = (static_cast<size_t>(by) * gw + bx) * 4u;
					v[i] = static_cast<float>(sxx / n);
					v[i + 1] = static_cast<float>(syy / n);
					v[i + 2] = static_cast<float>(sxy / n);
					v[i + 3] = static_cast<float>(lap / n);
				}
			return v;
		}

		// Lane-layout P12 (J_surround, J_local, V, conf) on the same grid: V varies 0.8 / 1.0 / 1.25 across blocks so the JND term
		// is exercised (a constant 1 would hide a dropped P12 binding), conf 1.
		std::vector<float> LaneP12(int gw, int gh)
		{
			const float vis[3] = { 0.8f, 1.0f, 1.25f };
			std::vector<float> v(static_cast<size_t>(gw) * gh * 4u, 0.0f);
			for (int by = 0; by < gh; ++by)
				for (int bx = 0; bx < gw; ++bx)
				{
					const size_t i = (static_cast<size_t>(by) * gw + bx) * 4u;
					v[i] = 100.0f;
					v[i + 1] = 100.0f;
					v[i + 2] = vis[(bx + by) % 3];
					v[i + 3] = 1.0f;
				}
			return v;
		}

		// ---- the debander ------------------------------------------------------------------------------------------------

		VpDebander::Params DebandParams(VpSkeleton::SkeletonMemo* memo, uint64_t seq, double fieldScale = 1.0)
		{
			VpDebander::Params p;
			p.thresholdCodes = DebandRun::Threshold();   // VpDebander::Strength(8, 10, 1, true): 1.5 x 2^(10 - 8) = 6 codes
			p.colorDepth = 10;
			p.radiusScale = 1.0;
			p.grainGuard = true;
			p.grainSplit = true;
			p.memo = memo;
			p.sequence = seq;
			p.fieldScale = fieldScale;
			return p;
		}

		pl_frame Deband(World& w, VpDebander::Module& mod, const pl_frame& in, const VpDebander::Params& p)
		{
			pl_frame out{};
			Assert::IsTrue(mod.Apply(w.gpu, w.dispatch, in, p, out), ExtendedRangeGpuProbe::ToWide("debander: " + mod.LastError()).c_str());
			return out;
		}

		// The plane is the input, bit for bit (the same texture, or a copy with the same texels).
		bool SamePlane(World& w, pl_tex out, pl_tex in)
		{
			if (out == in)
				return true;
			if (out == nullptr || in == nullptr || out->params.w != in->params.w || out->params.h != in->params.h
				|| out->params.format->texel_size != in->params.format->texel_size)
				return false;
			return RawBytes(w.gpu, out) == RawBytes(w.gpu, in);
		}

		std::string Reasons(const VpDebander::Module& m)
		{
			return "grain guard [" + m.LastGrainGuardFallback() + "] band memo [" + m.LastBandMemoFallback() + "]";
		}

		// The luma split scale of 953515e85 (VpDebander.cpp :1012-1018, unchanged by CF-D): the lane P10 scale BlockSizeFor(h) / 16
		// below 1080 picture lines, else the larger of it and GrainPreserve::GrainScale(lines).
		double LumaSplitScale(double radiusScale, int h)
		{
			const double planeLines = 1080.0 * radiusScale;
			const double laneScale = static_cast<double>(RegionEvidence::BlockSizeFor(h)) / 16.0;
			return planeLines < 1080.0 ? laneScale : (std::max)(GrainPreserve::GrainScale(planeLines), laneScale);
		}

		// The 953515e85 main pass on the lane-ON path (shared P10 + lane P11 + lane P12, uncropped luma, slot 0, no hold, no field,
		// no kEdgeMap): the frozen shader text with the descriptors, variables and header in the order VpDebander::ApplyImpl built
		// them (:1717-1824). `p10` is the P10 frame the debander read (the memo's spot for its key).
		pl_tex FrozenLaneOnPass(World& w, pl_tex in, const pl_color_repr& repr, const VpDebander::Params& p, const G::Frame& p10,
			pl_tex p11, pl_tex p12, pl_tex& weightOut)
		{
			const int wd = in->params.w, ht = in->params.h;
			pl_tex_params tp{};
			tp.w = wd;
			tp.h = ht;
			tp.format = VpvGpu::StorableLike(w.gpu, in->params.format);
			tp.sampleable = true;
			tp.storable = true;
			tp.blit_src = true;
			pl_tex out = pl_tex_create(w.gpu, &tp);
			pl_tex_params wp{};
			wp.w = wd;
			wp.h = ht;
			wp.format = VpvGpu::StorableLike(w.gpu, pl_find_named_fmt(w.gpu, "r32f"));
			wp.sampleable = true;
			wp.storable = true;
			weightOut = pl_tex_create(w.gpu, &wp);
			Assert::IsTrue(out != nullptr && weightOut != nullptr, L"oracle textures");

			const double codeUnit = VpvGpu::CodeUnit(in, repr.bits, p.colorDepth);
			const float thr = static_cast<float>(p.thresholdCodes * codeUnit);
			const float radius = static_cast<float>((std::max)(2.0, (std::min)(64.0, 16.0 * p.radiusScale * ht / ht)));
			const int writeW = 1;
			const float activeRect[4] = { 0.0f, 0.0f, static_cast<float>(wd), static_cast<float>(ht) };
			const float toField[2] = { static_cast<float>(p.fieldScale * wd / wd), static_cast<float>(p.fieldScale * ht / ht) };
			const int regionBlock = RegionEvidence::BlockSizeFor((std::max)(1, static_cast<int>(std::lround(p.fieldScale * ht))));
			const float p11Scale[2] = { static_cast<float>(toField[0] / (static_cast<double>(regionBlock) * p11->params.w)),
				static_cast<float>(toField[1] / (static_cast<double>(regionBlock) * p11->params.h)) };
			const float p12Scale[2] = { static_cast<float>(toField[0] / (static_cast<double>(regionBlock) * p12->params.w)),
				static_cast<float>(toField[1] / (static_cast<double>(regionBlock) * p12->params.h)) };
			float p12VRef = 1.0f;
			{
				LightLevel::Settings llSettings;
				LightLevel::Context llCtx;
				llCtx.fullRange = (repr.levels == PL_COLOR_LEVELS_FULL);
				llCtx.kind = LightLevel::Context::Sdr;
				llSettings.transfer = LightLevel::Transfer::Bt1886;
				const LightLevel::detail::Evaluator llEv(llSettings, llCtx);
				const double midNits = 0.18 * llSettings.displayWhiteNits;
				const double sigMid = llEv.display.Inverse(midNits);
				const double codeMid = llCtx.fullRange ? (sigMid * 1023.0) : (64.0 + 876.0 * sigMid);
				const double lo = (std::max)(0.0, codeMid - 0.5);
				const double hi = (std::min)(1023.0, codeMid + 0.5);
				const double span = (std::max)(1e-6, hi - lo);
				const double lMid = llEv.L(codeMid);
				const double dL = std::fabs(llEv.L(hi) - llEv.L(lo)) / span;
				const double lowestStep = LightLevel::pq::Eotf(1.0 / (LightLevel::kLutSize - 1));
				const double denom = llSettings.weber * (std::max)(lMid + llSettings.ambientNits, lowestStep);
				const double vMid = (denom > 0.0) ? (dL / denom) : 1.0;
				if (std::isfinite(vMid) && vMid > 1e-4)
					p12VRef = static_cast<float>(vMid);
			}
			const int safeDepth = p.colorDepth > 0 ? p.colorDepth : 10;
			const float qStepUnit = static_cast<float>(std::ldexp(1.0, (std::max)(0, safeDepth - 8)) * codeUnit);
			const float p10Cu = static_cast<float>(p10.codeUnit);
			const float codeScale = static_cast<float>(1.0 / codeUnit);
			const double splitScale = LumaSplitScale(p.radiusScale, ht);
			const float alongStep = static_cast<float>(GrainPreserve::kSplitAlongStep * splitScale);
			const float cohEps = static_cast<float>(GrainPreserve::kSplitTensorEps);
			const float rhoEps = static_cast<float>(1e-12 * codeUnit * codeUnit);
			const float cohLo = static_cast<float>(GrainPreserve::kSplitCoherenceLo), cohHi = static_cast<float>(GrainPreserve::kSplitCoherenceHi);
			const float rhoLo = static_cast<float>(GrainPreserve::kSplitConsistencyLo), rhoHi = static_cast<float>(GrainPreserve::kSplitConsistencyHi);
			const float alongInvNeff = static_cast<float>(GrainPreserve::SplitAlongInvNeff());
			const int footHalf = GrainSplit::V3HalfRadius(GrainSplit::DefaultParams().sigmaBase * splitScale);
			const float footR = static_cast<float>(2 * footHalf + 3);

			std::vector<pl_shader_desc> desc;
			desc.push_back(VpvGpu::Sampled("src", in, true));
			desc.push_back(VpvGpu::Storage("dst", out));
			desc.push_back(VpvGpu::Storage("w_out", weightOut));
			desc.push_back(VpvGpu::Sampled("p11_tensor", p11, (p11->params.format->caps & PL_FMT_CAP_LINEAR) != 0));
			desc.push_back(VpvGpu::Sampled("p12_light", p12, (p12->params.format->caps & PL_FMT_CAP_LINEAR) != 0));
			G::BindView(p10, desc);
			const pl_shader_var v[19] = { { pl_var_float("thr"), &thr, true }, { pl_var_float("radius"), &radius, true },
				{ pl_var_int("write_w"), &writeW, true }, { pl_var_vec4("active_rect"), activeRect, true },
				{ pl_var_vec2("p11_scale"), p11Scale, true }, { pl_var_vec2("p12_scale"), p12Scale, true },
				{ pl_var_float("p12_v_ref"), &p12VRef, true }, { pl_var_float("q_step_unit"), &qStepUnit, true },
				{ pl_var_float("p10_cu"), &p10Cu, true },
				{ pl_var_float("along_step"), &alongStep, true }, { pl_var_float("code_scale"), &codeScale, true },
				{ pl_var_float("coh_eps"), &cohEps, true },
				{ pl_var_float("rho_eps"), &rhoEps, true }, { pl_var_float("coh_lo"), &cohLo, true }, { pl_var_float("coh_hi"), &cohHi, true },
				{ pl_var_float("rho_lo"), &rhoLo, true }, { pl_var_float("rho_hi"), &rhoHi, true },
				{ pl_var_float("along_inv_neff"), &alongInvNeff, true }, { pl_var_float("foot_r"), &footR, true } };
			std::string header = "#define NCOMP 1\n";
			header += Frozen::MAX_COMP_HELPER_GLSL;
			header += "#define P11_TENSOR 1\n";
			header += "#define P12_JND 1\n";
			header += "#define SPLIT 1\n";
			header += Frozen::AlongWeightsGlsl();
			header += "#define P10_GRAIN 1\n";
			header += p10.storage == GrainSplit::Storage::Full ? G::ViewGlsl(GrainSplit::Storage::Full, 1.0) : G::ViewGlsl(p10.storage, p10.codeUnit);
			header += Frozen::P10_BASE_HELPER_GLSL;
			header += Frozen::SPLIT_FOOT_HELPER_GLSL;
			const VpvGpu::PassStatus st = VpvGpu::PassDetailed(w.dispatch, "VideoProcessor deband, grain split", header.c_str(), Frozen::BODY,
				desc.data(), static_cast<int>(desc.size()), v, 19, (wd + 15) / 16, (ht + 15) / 16);
			Assert::IsTrue(st == VpvGpu::PassStatus::Ok, L"the frozen 953515e85 main pass ran");
			return out;
		}

		// max / mean |served - oracle| in codes over rows [y0, y1); logged; bound = the deband threshold (Lead 2 rule, see header).
		void MeasureAgainstPrivatePath(const std::vector<double>& served, const GrainModel::Image& oracle, int w, int y0, int y1,
			double thr, const char* what)
		{
			double maxDiff = 0.0, sum = 0.0;
			for (int y = y0; y < y1; ++y)
				for (int x = 0; x < w; ++x)
				{
					const double d = std::fabs(served[static_cast<size_t>(y) * w + x] - oracle.at(x, y));
					maxDiff = (std::max)(maxDiff, d);
					sum += d;
				}
			const double mean = sum / (static_cast<double>(w) * (y1 - y0));
			const std::string line = std::string("CF-D R-A3 ") + what + ": shared path vs the private-path oracle max " + std::to_string(maxDiff)
				+ " mean " + std::to_string(mean) + " codes (bound = deband threshold " + std::to_string(thr) + ")";
			Logger::WriteMessage(line.c_str());
			Assert::IsTrue(maxDiff <= thr, ExtendedRangeGpuProbe::ToWide(line).c_str());
		}

		GrainModel::Image ImageOf(const std::vector<int>& codes, int w, int h)
		{
			GrainModel::Image img(w, h);
			for (size_t i = 0; i < img.v.size(); ++i)
				img.v[i] = codes[i];
			return img;
		}

		int Changes(const std::vector<double>& out, const std::vector<int>& src, int y0, int y1, int w)
		{
			int n = 0;
			for (int y = y0; y < y1; ++y)
				for (int x = 0; x < w; ++x)
					n += out[static_cast<size_t>(y) * w + x] != static_cast<double>(src[static_cast<size_t>(y) * w + x]) ? 1 : 0;
			return n;
		}

		// ---- the source census (R-A5) ------------------------------------------------------------------------------------

		std::string RepoRoot()
		{
			std::string path = __FILE__;
			std::replace(path.begin(), path.end(), '/', '\\');
			path.resize(path.rfind("\\src\\") + 1);
			return path;
		}

		bool IsSourceFile(const std::string& name)
		{
			for (const char* ext : { ".cpp", ".h", ".inl", ".hpp", ".glsl", ".hlsl" })
			{
				const std::string e = ext;
				if (name.size() > e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0)
					return true;
			}
			return false;
		}

		// Every source file under `dir` (recursive), the `tests` folders excluded.
		void ProductionSources(const std::string& dir, std::vector<std::string>& out)
		{
			WIN32_FIND_DATAA fd{};
			HANDLE h = FindFirstFileA((dir + "\\*").c_str(), &fd);
			if (h == INVALID_HANDLE_VALUE)
				return;
			do
			{
				const std::string name = fd.cFileName;
				if (name == "." || name == "..")
					continue;
				if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
				{
					if (name != "tests")
						ProductionSources(dir + "\\" + name, out);
				}
				else if (IsSourceFile(name))
					out.push_back(dir + "\\" + name);
			} while (FindNextFileA(h, &fd));
			FindClose(h);
		}

		int Occurrences(const std::string& text, const std::string& token)
		{
			int n = 0;
			for (size_t at = text.find(token); at != std::string::npos; at = text.find(token, at + token.size()))
				++n;
			return n;
		}

		const char* const kPrivateTokens[] = { "split_low", "split_tensor", "SPLIT_TENSOR_BODY", "SplitLowBand" };
	}

	TEST_CLASS(DebandSharedGrainOnlyTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(LaneOffYuvFrameRunsNoPrivateSplitAndTheOwnersComputeP11P12OncePerFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneOffYuvFrameRunsNoPrivateSplitAndTheOwnersComputeP11P12OncePerFrame)
		{
			// R-A1. Lane OFF (no lane source bound); owners: P13, P10 + P10c, kP1HalfLuma, kBandMemo, kEdgeMap, P11, P12.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& s = w.AddSide();
			s.ServeP10();
			Assert::IsTrue(s.p10.RegisterChroma(*s.memo, kCW, kCH) == Reg::Registered, L"P10c registered");
			s.ServeHalfLuma();
			s.ServeBandMemo();
			s.ServeEdgeMap();
			ServeP11P12Owners(s);
			const FrameTex& a = w.Frame(kSeq1, Bars::Flat);
			const FrameTex& b = w.Frame(kSeq2, Bars::Flat, 8);
			pl_tex chroma = UploadChroma(w, 31u);
			OfferPlanes(s, kSeq1, a.luma, a.half, chroma);
			OfferPlanes(s, kSeq2, b.luma, b.half, chroma);

			VpDebander::Module deb;
			{
				PC::PassCensus census(w.dispatch);
				Deband(w, deb, YuvFrame(a.luma, chroma), DebandParams(s.memo.get(), kSeq1));
				Assert::AreEqual(2, census.MainSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("control: the census sees the debander's luma and chroma passes: " + census.Joined()).c_str());
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("no private low band / contour tensor pass: " + census.Joined()).c_str());
			}
			Assert::IsTrue(deb.LastGrainGuardFallback().empty() && deb.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("both planes read the shared products: " + Reasons(deb)).c_str());
			Assert::AreEqual(uint64_t(1), s.memo->CountersOf(VpSkeleton::kP11RegionBlockStats).Computed(),
				L"P11 computed once by its owner for the frame (luma and chroma planes read the same key)");

			// The second reader of the frame: the detail pulse reuses the same P11 (no second compute).
			const VpSkeleton::AcquireCounters before = s.memo->CountersOf(VpSkeleton::kP11RegionBlockStats);
			PulseRun pulse(w.gpu);
			pulse.Apply(w, s, a.luma, kSeq1, false);
			const VpSkeleton::AcquireCounters after = s.memo->CountersOf(VpSkeleton::kP11RegionBlockStats);
			Assert::IsTrue(after.reusedMemo + after.reusedLane > before.reusedMemo + before.reusedLane,
				L"the pulse asked P11 for the frame and was served the debander's computation");
			// Computed() is the compute-once ledger (published fills). ownerFillCalls is not asserted: it also counts the owner's
			// decline of the DEFAULT key, which every reader asks first (the lane's key) before the sized full-plane key.
			Assert::AreEqual(uint64_t(1), after.Computed(), L"P11: one compute per (frame, key) with two readers");
			Assert::AreEqual(uint64_t(1), s.memo->CountersOf(VpSkeleton::kP12LightLevel).Computed(), L"P12: one compute per (frame, key)");

			// Control: another frame is one more compute (the counter is live, not stuck at 1).
			VpDebander::Module deb2;
			Deband(w, deb2, YuvFrame(b.luma, chroma), DebandParams(s.memo.get(), kSeq2));
			Assert::AreEqual(uint64_t(2), s.memo->CountersOf(VpSkeleton::kP11RegionBlockStats).Computed(), L"control: frame 2 is a second P11 compute");
			deb.Release(w.gpu);
			deb2.Release(w.gpu);
			pl_tex_destroy(w.gpu, &chroma);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedLetterboxReadsTheNativeP11P12CropVariantsAndKeepsTheBars)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedLetterboxReadsTheNativeP11P12CropVariantsAndKeepsTheBars)
		{
			// R-A2. P13 = the native letterboxed luma (kNW x kNH); the debander reads the re-based plane (kW x kH, fieldScale 2).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w, false, kNW, kNH);
			Side& s = w.AddSide();
			Rebased r = MakeRebased(w);
			RebasedP10 p10;
			p10.plane = r.planeLuma;
			p10.repr = LumaFrame(r.planeLuma).repr;
			s.Register(VpSkeleton::kP10GrainSplit, G::kOwnerUnit, p10.Fill());
			ServeP11P12Owners(s);
			OfferPlanes(s, kSeq1, r.nativeLuma, r.nativeHalf, nullptr, NativeLetterboxCrop());

			VpDebander::Module deb;
			pl_frame out{};
			{
				PC::PassCensus census(w.dispatch);
				out = Deband(w, deb, Letterboxed(r.planeLuma), DebandParams(s.memo.get(), kSeq1, kFieldScale));
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("no private contour tensor on the re-based plane: " + census.Joined()).c_str());
			}
			Assert::IsTrue(p10.computes >= 1, L"setup: the re-based plane's P10 (stand-in) was read");
			Assert::IsTrue(deb.LastGrainGuardFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("the P11 crop variant was asked and read: " + Reasons(deb)).c_str());
			Assert::AreEqual(1ull, deb.JndHits(), L"the P12 crop variant was read");

			// The key the debander asked is the NATIVE size with the rect in native px: a later reader of exactly that key reuses it.
			for (const VpSkeleton::ProductId id : { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel })
			{
				const uint64_t fills = s.Fills(id);
				const VK key = id == VpSkeleton::kP11RegionBlockStats ? R::P11VariantFor(kNW, kNH, NativeRect())
					: R::P12VariantFor(kNW, kNH, NativeRect());
				const VpSkeleton::AcquireResult again = s.Get(id, kSeq1, key);
				Assert::IsTrue(again.Ok(), L"the native crop variant is served");
				Assert::AreEqual(fills, s.Fills(id), L"the debander's read WAS the native crop key (reused, no new fill)");
			}
			const R::P11CropProduct* cp = R::P11CropOf(s.Get(VpSkeleton::kP11RegionBlockStats, kSeq1, R::P11VariantFor(kNW, kNH, NativeRect())));
			Assert::IsTrue(cp != nullptr && R::P11CropMatches(*cp, NativeRect()), L"the product is stamped with the native rect");
			// Control: the plane-size key is another spot (a fill attempt: the counter tells keys apart).
			G::ActiveRect planeRect = LetterboxRect();
			const uint64_t fills11 = s.Fills(VpSkeleton::kP11RegionBlockStats);
			s.Get(VpSkeleton::kP11RegionBlockStats, kSeq1, R::P11VariantFor(kW, kH, planeRect));
			Assert::AreEqual(fills11 + 1, s.Fills(VpSkeleton::kP11RegionBlockStats), L"control: the plane-size key was not the one read");

			const std::vector<double> codes = Codes(w.gpu, out.planes[0].texture);
			Assert::AreEqual(0, BarChanges(codes, r.plane), L"bars byte-exact");
			Assert::IsTrue(PictureChanges(codes, r.plane) > 0, L"control: the picture was debanded (the bar check is not of an untouched plane)");
			deb.Release(w.gpu);
			ReleaseRebased(w, r);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LaneOnIsBitIdenticalTo953515e85AndLaneOffIsMeasuredAgainstThePrivatePath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneOnIsBitIdenticalTo953515e85AndLaneOffIsMeasuredAgainstThePrivatePath)
		{
			// R-A3 (uncropped frames). Part 1 passes at 953515e85 by construction (it validates the frozen oracle against the code it
			// was copied from); part 2 is RED there (the private contour pass runs, so there is no shared path to measure).
			MapLane lane;
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			const FrameTex& a = w.Frame(kSeq1, Bars::Flat);
			const double thr = DebandRun::Threshold();

			// 1. Lane ON: lane P11 / P12 answer the plain key; the owners are registered as in production but must not run.
			Side& on = w.AddSide();
			on.ServeP10();
			ServeP11P12Owners(on);
			int gw = 0, gh = 0;
			pl_tex laneP11 = UploadRgba32f(w, LaneP11(a.codes, kW, kH, gw, gh), gw, gh);
			pl_tex laneP12 = UploadRgba32f(w, LaneP12(gw, gh), gw, gh);
			lane.tex[VpSkeleton::kP11RegionBlockStats] = laneP11;
			lane.tex[VpSkeleton::kP12LightLevel] = laneP12;
			lane.Bind(*on.memo);
			OfferPlanes(on, kSeq1, a.luma, a.half, nullptr);
			const VpDebander::Params pOn = DebandParams(on.memo.get(), kSeq1);
			VpDebander::Module debOn;
			pl_frame outOn{};
			{
				PC::PassCensus census(w.dispatch);
				outOn = Deband(w, debOn, LumaFrame(a.luma), pOn);
				Assert::AreEqual(0, census.PrivateSplitPasses(), L"lane ON: no private pass (at 953515e85 too)");
			}
			Assert::IsTrue(lane.Asks(VpSkeleton::kP11RegionBlockStats) >= 1 && lane.Asks(VpSkeleton::kP12LightLevel) >= 1,
				L"lane ON: the lane slot answered P11 and P12 (G1)");
			Assert::AreEqual(uint64_t(0), on.memo->CountersOf(VpSkeleton::kP11RegionBlockStats).Computed(), L"lane ON: no owner P11 compute");
			Assert::IsTrue(debOn.LastGrainGuardFallback().empty(), ExtendedRangeGpuProbe::ToWide("lane ON: " + Reasons(debOn)).c_str());
			Assert::AreEqual(1ull, debOn.JndHits(), L"lane ON: P12 read");
			const VpSkeleton::AcquireResult p10Spot = on.Get(VpSkeleton::kP10GrainSplit, kSeq1,
				G::VariantFor(kW, kH, LumaSplitScale(1.0, kH), 10));
			const G::Frame* p10 = G::FrameOf(p10Spot);
			Assert::IsNotNull(p10, L"the P10 spot the debander read");
			pl_tex weight = nullptr;
			pl_tex frozen = FrozenLaneOnPass(w, a.luma, LumaFrame(a.luma).repr, pOn, *p10, laneP11, laneP12, weight);
			Assert::IsTrue(RawBytes(w.gpu, outOn.planes[0].texture) == RawBytes(w.gpu, frozen),
				L"lane ON: the debanded plane is bit-identical to the 953515e85 main pass");
			const std::vector<double> onCodes = Codes(w.gpu, outOn.planes[0].texture);
			Assert::IsTrue(Changes(onCodes, a.codes, 0, kH, kW) > 0, L"control: the lane-ON picture was debanded (identity is not of the input)");
			pl_tex_destroy(w.gpu, &frozen);
			pl_tex_destroy(w.gpu, &weight);

			// 2. Lane OFF: the owners serve P11 / P12; the shared path is measured against the private-path oracle.
			Side& off = w.AddSide();
			off.ServeP10();
			off.ServeHalfLuma();
			off.ServeBandMemo();
			off.ServeEdgeMap();
			ServeP11P12Owners(off);
			OfferPlanes(off, kSeq1, a.luma, a.half, nullptr);
			VpDebander::Module debOff;
			pl_frame outOff{};
			{
				PC::PassCensus census(w.dispatch);
				outOff = Deband(w, debOff, LumaFrame(a.luma), DebandParams(off.memo.get(), kSeq1));
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("lane OFF: the shared path ran (no private pass): " + census.Joined()).c_str());
			}
			Assert::IsTrue(debOff.LastGrainGuardFallback().empty(), ExtendedRangeGpuProbe::ToWide("lane OFF: " + Reasons(debOff)).c_str());
			Assert::AreEqual(uint64_t(1), off.memo->CountersOf(VpSkeleton::kP11RegionBlockStats).Computed(), L"lane OFF: the owner made P11");
			const std::vector<double> served = Codes(w.gpu, outOff.planes[0].texture);
			// The oracle: GrainModel::DebandSplit = the private low band + private contour tensor of 953515e85 (validated against that
			// GPU path within a code on 99 % of pixels by VpDebanderGrainSplitDebandsNoisyBands); radius 16 = 16 x radiusScale x h / h.
			const GrainModel::Image oracle = GrainModel::DebandSplit(ImageOf(a.codes, kW, kH), thr, 16.0, LumaSplitScale(1.0, kH));
			Assert::IsTrue(Changes(served, a.codes, 0, kH, kW) > 0, L"control: the shared path changed the picture");
			MeasureAgainstPrivatePath(served, oracle, kW, kBar, kH - kBar, thr, "lane OFF uncropped luma");
			debOn.Release(w.gpu);
			debOff.Release(w.gpu);
			pl_tex_destroy(w.gpu, &laneP11);
			pl_tex_destroy(w.gpu, &laneP12);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedLetterboxIsMeasuredAgainstThePrivatePath)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedLetterboxIsMeasuredAgainstThePrivatePath)
		{
			// R-A3 (the R-A2 frame). The private path at 953515e85 clamped every tap to the rect; the oracle reads a plane whose bars
			// replicate the nearest picture row (what clamp-replicate at the rect edge reads), measured inside the rect only.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w, false, kNW, kNH);
			Side& s = w.AddSide();
			Rebased r = MakeRebased(w);
			RebasedP10 p10;
			p10.plane = r.planeLuma;
			p10.repr = LumaFrame(r.planeLuma).repr;
			s.Register(VpSkeleton::kP10GrainSplit, G::kOwnerUnit, p10.Fill());
			ServeP11P12Owners(s);
			OfferPlanes(s, kSeq1, r.nativeLuma, r.nativeHalf, nullptr, NativeLetterboxCrop());
			VpDebander::Module deb;
			pl_frame out{};
			{
				PC::PassCensus census(w.dispatch);
				out = Deband(w, deb, Letterboxed(r.planeLuma), DebandParams(s.memo.get(), kSeq1, kFieldScale));
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("the shared path ran (no private pass): " + census.Joined()).c_str());
			}
			Assert::IsTrue(deb.LastGrainGuardFallback().empty(), ExtendedRangeGpuProbe::ToWide(Reasons(deb)).c_str());
			const std::vector<double> served = Codes(w.gpu, out.planes[0].texture);
			GrainModel::Image img = ImageOf(r.plane, kW, kH);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW && IsBar(y, kBar, kH); ++x)
					img.at(x, y) = r.plane[static_cast<size_t>(y < kBar ? kBar : kH - kBar - 1) * kW + x];
			const double thr = DebandRun::Threshold();
			const GrainModel::Image oracle = GrainModel::DebandSplit(img, thr, 16.0, LumaSplitScale(1.0, kH));
			Assert::IsTrue(Changes(served, r.plane, kBar, kH - kBar, kW) > 0, L"control: the shared path changed the picture");
			MeasureAgainstPrivatePath(served, oracle, kW, kBar, kH - kBar, thr, "re-based letterbox (fieldScale 2)");
			deb.Release(w.gpu);
			ReleaseRebased(w, r);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(EveryDeclineReturnsThePlaneUnchangedSaysWhyAndTheNextServedFrameReleasesIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EveryDeclineReturnsThePlaneUnchangedSaysWhyAndTheNextServedFrameReleasesIt)
		{
			// R-A4 (module). Served side: P13, P10, kP1HalfLuma, kBandMemo, P11, P12 owners. Decline sides lack one product group.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			const FrameTex& a = w.Frame(kSeq1, Bars::Flat);
			Side& served = w.AddSide();
			served.ServeP10();
			served.ServeHalfLuma();
			served.ServeBandMemo();
			ServeP11P12Owners(served);
			Side& noP10 = w.AddSide();   // P10 and kBandMemo absent (P11 / P12 served)
			ServeP11P12Owners(noP10);
			Side& noP11 = w.AddSide();   // P11 absent (no owner, no lane); P10 + kBandMemo served
			noP11.ServeP10();
			noP11.ServeHalfLuma();
			noP11.ServeBandMemo();
			// A re-based slot plane. CF-D D (OQ1 option 1): the owners serve stage > 0 keys from kRebasedPlanes, which the re-base stage
			// publishes. This rig registers NO kRebasedPlanes owner and runs no re-base stage, so the product is absent: that, and only
			// that, makes this a decline under D (served and debanded: DebandRebasedSlotPlanesTests R-D1; absent -> row: R-D4).
			Side& rebasedSide = w.AddSide();
			Rebased r = MakeRebased(w);
			rebasedSide.ServeP10();
			rebasedSide.ServeHalfLuma();
			rebasedSide.ServeBandMemo();
			ServeP11P12Owners(rebasedSide);
			// An RGB frame without its grain products. CF-D D: an RGB frame is served per component (P10 plane 1..3, kBandMemo plane 0..2)
			// with P11 / P12 from Y'; this side has P11 / P12 owners but no P10 / P10c / kBandMemo owner, so it is a real decline (the
			// grain split is absent), not "RGB is not served". The RGB frame is offered on this side's P13 (below).
			Side& rgbNoGrain = w.AddSide();
			ServeP11P12Owners(rgbNoGrain);
			for (Side* s : { &served, &noP10, &noP11 })
				OfferPlanes(*s, kSeq1, a.luma, a.half, nullptr);
			OfferPlanes(rebasedSide, kSeq1, r.nativeLuma, r.nativeHalf, nullptr);

			// An RGB picture of the same codes (R = G = B), full-range rgba16.
			std::vector<uint16_t> rgba(static_cast<size_t>(kW) * kH * 4u, 65535u);
			for (size_t i = 0; i < a.codes.size(); ++i)
				for (int c = 0; c < 3; ++c)
					rgba[i * 4u + c] = static_cast<uint16_t>(a.codes[i] << 6);
			pl_tex_params rp{};
			rp.w = kW;
			rp.h = kH;
			rp.format = pl_find_named_fmt(w.gpu, "rgba16");
			rp.sampleable = true;
			rp.blit_src = true;
			rp.initial_data = rgba.data();
			pl_tex rgbTex = pl_tex_create(w.gpu, &rp);
			Assert::IsNotNull(rgbTex, L"rgba16 upload");
			pl_frame rgb = LumaFrame(rgbTex);
			rgb.planes[0].components = 3;
			rgb.planes[0].component_mapping[0] = PL_CHANNEL_R;
			rgb.planes[0].component_mapping[1] = PL_CHANNEL_G;
			rgb.planes[0].component_mapping[2] = PL_CHANNEL_B;
			rgb.repr.sys = PL_COLOR_SYSTEM_RGB;
			rgb.repr.levels = PL_COLOR_LEVELS_FULL;
			rgb.color = pl_color_space_srgb;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&rgbNoGrain.hostTag, kSeq1, 0, rgb), L"P13 offer of the RGB frame");

			struct Case
			{
				const char* what;
				pl_frame frame;
				VpDebander::Params params;
			};
			const Case cases[] = {
				{ "no memo", LumaFrame(a.luma), DebandParams(nullptr, kSeq1) },
				{ "sequence 0", LumaFrame(a.luma), DebandParams(served.memo.get(), 0u) },
				{ "P10 + kBandMemo absent", LumaFrame(a.luma), DebandParams(noP10.memo.get(), kSeq1) },
				{ "P11 absent", LumaFrame(a.luma), DebandParams(noP11.memo.get(), kSeq1) },
				{ "RGB, P10 / P10c / kBandMemo absent", rgb, DebandParams(rgbNoGrain.memo.get(), kSeq1) },
				{ "re-based slot plane (stage > 0), kRebasedPlanes absent", LumaFrame(r.planeLuma),
					DebandParams(rebasedSide.memo.get(), kSeq1, kFieldScale) },
			};
			for (const Case& c : cases)
			{
				const std::wstring tag = ExtendedRangeGpuProbe::ToWide(std::string("decline '") + c.what + "': ");
				VpDebander::Module deb;
				pl_frame out{};
				{
					PC::PassCensus census(w.dispatch);
					const bool ok = deb.Apply(w.gpu, w.dispatch, c.frame, c.params, out);
					Assert::IsTrue(ok && !deb.LastApplyFailed(),
						(tag + L"a yield is not a failure (libplacebo's deband must not take the plane back)").c_str());
					Assert::AreEqual(0, census.PrivateSplitPasses(), (tag + L"no private pass").c_str());
				}
				Assert::IsTrue(SamePlane(w, out.planes[0].texture, c.frame.planes[0].texture),
					(tag + L"the output plane is the input, bit for bit (never debanded without the shared grain split)").c_str());
				Assert::IsTrue(!deb.LastGrainGuardFallback().empty() || !deb.LastBandMemoFallback().empty(),
					(tag + L"the reason is shown (LastGrainGuardFallback / LastBandMemoFallback non-empty)").c_str());
				Assert::IsFalse(VpvTestSupport::PauseReason(deb).empty(), (tag + L"the pause reason the catalog row shows is set").c_str());
				Logger::WriteMessage((std::string("CF-D R-A4 ") + c.what + ": " + Reasons(deb)).c_str());

				// The next served frame on the same module: released, and it really debands (negative control of the bit-exact check).
				const pl_frame next = Deband(w, deb, LumaFrame(a.luma), DebandParams(served.memo.get(), kSeq1));
				Assert::IsTrue(deb.LastGrainGuardFallback().empty() && deb.LastBandMemoFallback().empty(),
					(tag + L"released on the next served frame: " + ExtendedRangeGpuProbe::ToWide(Reasons(deb))).c_str());
				Assert::IsTrue(VpvTestSupport::PauseReason(deb).empty(), (tag + L"the pause reason is released by the served frame").c_str());
				Assert::IsTrue(PictureChanges(Codes(w.gpu, next.planes[0].texture), a.codes) > 0,
					(tag + L"control: the served frame changes pixels").c_str());
				deb.Release(w.gpu);
			}
			pl_tex_destroy(w.gpu, &rgbTex);
			ReleaseRebased(w, r);
		}

		TEST_METHOD(TheCatalogHasTheGrainProductsMissingRow)
		{
			// R-A4 (catalog): the one row the paused planes engage (its engagement: DebandExtraProductsTests). Control: a row the catalog
			// has today is found by the same lookup.
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string("deband")) != ids.end(), L"control: the lookup finds 'deband'");
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string(kGrainRow)) != ids.end(),
				L"FallbackCatalog::AllIds() lists deband.grain_products_missing");
		}

		TEST_METHOD(NoPrivateSplitTokenIsLeftInTheDebanderSources)
		{
			// R-A5. Raw text (comments included: a stale comment naming the deleted path is a token left too).
			std::vector<std::string> files;
			ProductionSources(RepoRoot() + "src\\VP-V\\modules\\repair\\deband", files);
			bool sawDebander = false;
			for (const std::string& f : files)
				sawDebander = sawDebander || f.find("VpDebander.cpp") != std::string::npos;
			Assert::IsTrue(sawDebander, L"control: the census reads VpDebander.cpp");
			// Control: the scanner finds a token it is shown (the frozen oracle of this folder's tests holds all four).
			std::ifstream frozen(RepoRoot() + "src\\VP-V\\modules\\repair\\deband\\tests\\DebanderFrozen953515e85.h", std::ios::binary);
			const std::string frozenText((std::istreambuf_iterator<char>(frozen)), std::istreambuf_iterator<char>());
			Assert::IsTrue(Occurrences(frozenText, "split_low") > 0 && Occurrences(frozenText, "split_tensor") > 0,
				L"control: the scanner sees the tokens where they are");
			std::string found;
			for (const std::string& f : files)
			{
				std::ifstream in(f, std::ios::binary);
				const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
				for (const char* token : kPrivateTokens)
				{
					const int n = Occurrences(text, token);
					if (n > 0)
						found += f.substr(f.rfind('\\') + 1) + ": " + token + " x" + std::to_string(n) + "; ";
				}
			}
			Assert::IsTrue(found.empty(), ExtendedRangeGpuProbe::ToWide("private split tokens left: " + found).c_str());
		}
	};
}
