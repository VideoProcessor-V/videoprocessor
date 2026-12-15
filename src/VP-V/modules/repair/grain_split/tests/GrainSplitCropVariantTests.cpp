// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3a red tests (prepair-spec.md E3, API CONTRACT E3a): the P10 crop axis and the VariantKey aliasing (RE-G1, DB-5,
// TR-3). At c9a7edae8 the variant owner clamped its split to P13's active rect under a key with no crop, while the lane's P10
// under the same key is uncropped: one key, two contents.
//   R-E3-a  aliasing: on a letterboxed P13 frame the owner's UNCROPPED key gives the uncropped split bit for bit (no clamp from
//           P13 facts); the CROP key is a different spot whose Frame rect equals the key rect and whose content is the cropped
//           split. Control: the cropped and uncropped splits differ on this frame (the clamp is observable).
//   R-E3-b  CheckFit: a Frame with rect R fits only a reader expecting R; full vs cropped is WrongSize in both directions.
//   R-E3-c  key normalisation: a full-plane rect (zeros or (0, 0, w, h)) adds no crop axis (the plain key's spot); the crop axis is
//           served (ServedAxes / ChromaServedAxes include kAxisCrop) and set from the rect (x0, y0, x1 - x0, y1 - y0).
//   R-E3-d  VpDebander on a letterboxed frame takes the P10 crop variant (the owner computed it; no private low-band pass), the
//           bars stay byte-exact and their BTB is kept. (GrainGuardHits needs P11 on cropped frames: E3b.)
//   R-E3-e  TextureRestore on a cropped plane takes the P10 crop variant (LocalSplitRuns() == 0). Control: with a P10 producer that
//           serves nothing, the same frame runs the local split (the counter is live).
//   R-E3-f  compute-once: two readers of the same crop key -> one owner compute; a different crop rect -> a second.
// RED at c9a7edae8 by construction (ActiveRect, Frame::active, CheckFit's rect, VariantFor's rect, LocalSplitRuns).
// P-REPAIR B2 (prepair-b2-spec.md s4): a crop Frame's block grid is ceil(rw/B) x ceil(rh/B) (was ceil(w/B) x ceil(h/B)).
#include "pch.h"
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/PRepairTextureFixtures.h>
#include <VP-V/tests/support/DispatchPassCensus.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VariantKey.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/texture_restore/TextureRestore.h>
#include <libplacebo/dispatch.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		namespace G = GrainSplit::Gpu;
		using Reg = VpSkeleton::SkeletonMemo::Registration;

		constexpr int kCw = 256;
		constexpr int kCh = 128;
		constexpr int kBar = 16;   // letterbox: rows [0, 16) and [112, 128) are bars

		// A letterboxed P010-style luma: BTB bars (code 40, below limited-range black 64) around a picture with fine texture,
		// a banded ramp and grain (10-bit codes).
		std::vector<uint16_t> LetterboxedLuma(uint32_t seed)
		{
			std::mt19937 rng(seed);
			std::normal_distribution<double> grain(0.0, 2.0);
			std::vector<uint16_t> raw(static_cast<size_t>(kCw) * kCh);
			for (int y = 0; y < kCh; ++y)
				for (int x = 0; x < kCw; ++x)
				{
					int code = 40;
					if (y >= kBar && y < kCh - kBar)
					{
						const double ramp = 300.0 + 4.0 * (x / 16);
						const double texture = ((x / 3 + y / 3) % 2) ? 6.0 : -6.0;
						code = static_cast<int>(std::lround(ramp + (x > kCw / 2 ? texture : 0.0) + grain(rng)));
					}
					raw[static_cast<size_t>(y) * kCw + x] = static_cast<uint16_t>(code << 6);
				}
			return raw;
		}

		struct TexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~TexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			TexGuard(const TexGuard&) = delete;
			TexGuard& operator=(const TexGuard&) = delete;
		};

		template <typename T>
		struct ScopedRelease
		{
			pl_gpu& gpu;
			T obj;
			explicit ScopedRelease(pl_gpu& g) : gpu(g) {}
			~ScopedRelease() { if (gpu) obj.Release(gpu); }
			ScopedRelease(const ScopedRelease&) = delete;
			ScopedRelease& operator=(const ScopedRelease&) = delete;
		};

		// The raw bytes of a texture (blit when blit_src is set, else exact compute texelFetch->imageStore copy into a host-readable copy of the same format).
		std::vector<uint8_t> RawBytes(pl_gpu gpu, pl_dispatch dispatch, pl_tex tex)
		{
			Assert::IsNotNull(tex, L"source texture");
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = tex->params.format;
			rp.host_readable = true;
			if (tex->params.blit_src)
				rp.blit_dst = true;
			else
				rp.storable = true;
			TexGuard readableGuard(gpu, pl_tex_create(gpu, &rp));
			pl_tex readable = readableGuard.tex;
			Assert::IsNotNull(readable, L"readable copy");
			if (tex->params.blit_src)
			{
				pl_tex_blit_params bp{};
				bp.src = tex;
				bp.dst = readable;
				pl_tex_blit(gpu, &bp);
			}
			else
			{
				const pl_shader_desc d[2] = { VpvGpu::Sampled("src", tex), VpvGpu::Storage("dst", readable) };
				Assert::IsTrue(VpvGpu::Pass(dispatch, "crop variant readback", std::string(), R"GLSL(
ivec2 p = ivec2(gl_GlobalInvocationID.xy);
if (p.x < textureSize(src, 0).x && p.y < textureSize(src, 0).y)
    imageStore(dst, p, texelFetch(src, p, 0));
)GLSL", d, 2, nullptr, 0, (rp.w + 15) / 16, (rp.h + 15) / 16, 0), L"compute readback copy");
			}
			std::vector<uint8_t> bytes(static_cast<size_t>(rp.w) * rp.h * tex->params.format->texel_size);
			pl_tex_transfer_params d{};
			d.tex = readable;
			d.ptr = bytes.data();
			Assert::IsTrue(pl_tex_download(gpu, &d), L"download");
			return bytes;
		}

		bool SameProduct(pl_gpu gpu, pl_dispatch dispatch, const G::Frame& a, const G::Frame& b)
		{
			if (a.w != b.w || a.h != b.h || a.storage != b.storage)
				return false;
			if (RawBytes(gpu, dispatch, a.split) != RawBytes(gpu, dispatch, b.split) ||
				RawBytes(gpu, dispatch, a.blocks) != RawBytes(gpu, dispatch, b.blocks))
				return false;
			return !G::Compact(&a) || RawBytes(gpu, dispatch, a.splitB) == RawBytes(gpu, dispatch, b.splitB);
		}

		bool SameRect(const G::ActiveRect& a, const G::ActiveRect& b)
		{
			return a.x0 == b.x0 && a.y0 == b.y0 && a.x1 == b.x1 && a.y1 == b.y1;
		}

		G::ActiveRect LetterboxRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = kBar;
			r.x1 = kCw;
			r.y1 = kCh - kBar;
			return r;
		}

		// A memo with P13 (the letterboxed frame offered with its crop) and, optionally, the P10 variant owner.
		struct CropRig
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_tex luma = nullptr;
			std::vector<uint16_t> raw;
			std::unique_ptr<Vpv::Skeleton::OwnerGpuDevice> ownerDev;
			std::unique_ptr<VpSkeleton::SkeletonMemo> memo;
			G::VariantOwner owner;
			int hostTag = 0;
			static constexpr uint64_t kSeq = 3101u;

			bool Create(bool registerOwner)
			{
				if (!fixture.Create())
					return false;
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				raw = LetterboxedLuma(77u);
				pl_tex_params p{};
				p.w = kCw;
				p.h = kCh;
				p.format = pl_find_named_fmt(gpu, "r16");
				p.sampleable = true;
				p.blit_src = true;
				p.initial_data = raw.data();
				luma = pl_tex_create(gpu, &p);
				if (!dispatch || !luma)
					return false;
				ownerDev = std::make_unique<Vpv::Skeleton::OwnerGpuDevice>(gpu);
				memo = std::make_unique<VpSkeleton::SkeletonMemo>();
				memo->SetHost(&hostTag);
				memo->SetRenderThread(std::this_thread::get_id());
				memo->SetGpuDispatcherPresent(true);
				memo->SetGpuBudget(true, uint64_t(1) << 29);
				memo->SetGpuDevice(ownerDev.get());
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == Reg::Registered, L"P13 registered");
				if (registerOwner)
					Assert::IsTrue(owner.Register(*memo, kCw, kCh) == Reg::Registered, L"P10 variant owner registered");
				Vpv::Capture::SourcePlaneSet set;
				set.seq = kSeq;
				set.planes = 1;
				set.tex[0] = luma;
				set.components[0] = 1;
				set.repr = Frame().repr;
				set.crop = { 0.0f, static_cast<float>(kBar), static_cast<float>(kCw), static_cast<float>(kCh - kBar) };
				set.sourceBits = 10;
				set.origin = "p-repair e3a crop test";
				return Vpv::Capture::SourcePlanes::Offer(&hostTag, set);
			}
			~CropRig()
			{
				if (memo)
					memo->ReleaseGpuSpots();
				Vpv::Capture::SourcePlanes::Forget(&hostTag);
				if (ownerDev)
					ownerDev->Release();
				if (luma)
					pl_tex_destroy(gpu, &luma);
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
			}
			pl_frame Frame() const
			{
				pl_frame f{};
				f.num_planes = 1;
				f.planes[0].texture = luma;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.sample_depth = 16;
				f.repr.bits.color_depth = 10;
				f.repr.bits.bit_shift = 6;
				f.color = pl_color_space_bt709;
				return f;
			}
			double CodeUnit() const { return VpvGpu::CodeUnit(luma, Frame().repr.bits, 10); }
			const G::Frame* Acquire(const VpSkeleton::VariantKey& key)
			{
				const VpSkeleton::AcquireResult r = memo->Acquire(VpSkeleton::kP10GrainSplit, kSeq, VpSkeleton::AcquireForm::Gpu, key);
				return r.Ok() ? G::FrameOf(r) : nullptr;
			}
			// A private Splitter on the same plane (the lane-style producer when `rect` is full).
			bool Private(G::Splitter& s, const G::ActiveRect& rect)
			{
				G::Options o;
				o.storage = GrainSplit::Storage::Full;
				o.seq = kSeq;
				o.activeX0 = rect.x0;
				o.activeY0 = rect.y0;
				o.activeX1 = rect.x1;
				o.activeY1 = rect.y1;
				return s.Compute(gpu, dispatch, luma, 0, CodeUnit(), 1.0, G::BlockFor(1.0), GrainSplit::DefaultParams(), o);
			}
		};
	}

	TEST_CLASS(GrainSplitCropVariantTests)
	{
	public:
		TEST_METHOD(CheckFitAcceptsOnlyTheRectTheFrameWasComputedUnder)
		{
			// R-E3-b (no device: CheckFit reads only the Frame's fields).
			int storage[4] = {};
			const pl_tex fakeTex = reinterpret_cast<pl_tex>(&storage[0]);
			G::Frame full;
			full.split = fakeTex;
			full.blocks = fakeTex;
			full.w = kCw;
			full.h = kCh;
			full.B = G::BlockFor(1.0);
			full.bw = (kCw + full.B - 1) / full.B;
			full.bh = (kCh + full.B - 1) / full.B;
			full.scale = 1.0;
			full.codeUnit = 64.0 / 65535.0;
			full.component = 0;
			full.seq = 9u;
			full.version = GrainSplit::kUnitVersion;
			G::Frame cropped = full;
			cropped.active = LetterboxRect();
			// P-REPAIR B2 (rect-anchored lattice): a crop Frame's block grid is the rect grid, ceil(rw/B) x ceil(rh/B).
			cropped.bw = (kCw + full.B - 1) / full.B;
			cropped.bh = (kCh - 2 * kBar + full.B - 1) / full.B;
			const G::ActiveRect fullRect{};
			const G::ActiveRect explicitFull{ 0, 0, kCw, kCh };
			auto fit = [&](const G::Frame& f, const G::ActiveRect& expected) {
				return G::CheckFit(&f, kCw, kCh, full.B, 1.0, full.codeUnit, 0, 9u, expected);
			};
			Assert::IsTrue(G::IsFull(fullRect, kCw, kCh) && G::IsFull(explicitFull, kCw, kCh), L"zeros and (0, 0, w, h) are full");
			Assert::IsFalse(G::IsFull(LetterboxRect(), kCw, kCh), L"the letterbox rect is not full");
			Assert::IsTrue(fit(full, fullRect) == G::FitResult::Fits, L"full frame, full reader");
			Assert::IsTrue(fit(cropped, LetterboxRect()) == G::FitResult::Fits, L"cropped frame, reader expecting that rect");
			Assert::IsTrue(fit(full, LetterboxRect()) == G::FitResult::WrongSize, L"full frame, cropped reader: WrongSize");
			Assert::IsTrue(fit(cropped, fullRect) == G::FitResult::WrongSize, L"cropped frame, full reader: WrongSize");
			Assert::IsTrue(G::CheckFit(&full, kCw, kCh, full.B, 1.0, full.codeUnit, 0) == G::FitResult::Fits,
				L"existing callers (default rect) keep their meaning on a full frame");
			Assert::IsTrue(G::CheckFit(&cropped, kCw, kCh, full.B, 1.0, full.codeUnit, 0) == G::FitResult::WrongSize,
				L"existing callers (default rect) never accept a cropped frame");
			Assert::IsTrue(fit(full, explicitFull) == G::FitResult::Fits, L"(0, 0, w, h) is the full plane (IsFull), not a crop");
			G::ActiveRect other = LetterboxRect();
			other.y1 -= 1;
			Assert::IsTrue(fit(cropped, other) == G::FitResult::WrongSize, L"another crop rect: WrongSize");
		}

		TEST_METHOD(AFullPlaneRectAddsNoCropAxisAndTheCropAxisIsServed)
		{
			// R-E3-c.
			const VpSkeleton::VariantKey plain = G::VariantFor(kCw, kCh, 1.0, 10);
			Assert::IsTrue(G::VariantFor(kCw, kCh, 1.0, 10, G::ActiveRect{}) == plain, L"zeros: the plain key");
			Assert::IsTrue(G::VariantFor(kCw, kCh, 1.0, 10, G::ActiveRect{ 0, 0, kCw, kCh }) == plain, L"(0, 0, w, h): the plain key");
			Assert::IsFalse(plain.HasCrop(), L"no crop on the plain key");
			const G::ActiveRect r = LetterboxRect();
			const VpSkeleton::VariantKey crop = G::VariantFor(kCw, kCh, 1.0, 10, r);
			Assert::IsTrue(crop.HasCrop(), L"a crop rect sets the crop axis");
			Assert::IsFalse(crop == plain, L"control: the crop key is another spot");
			Assert::AreEqual(static_cast<uint32_t>(r.x0), crop.cropX);
			Assert::AreEqual(static_cast<uint32_t>(r.y0), crop.cropY);
			Assert::AreEqual(static_cast<uint32_t>(r.x1 - r.x0), crop.cropW);
			Assert::AreEqual(static_cast<uint32_t>(r.y1 - r.y0), crop.cropH);
			const int cw = kCw / 2, ch = kCh / 2;
			const G::ActiveRect cr{ 0, kBar / 2, cw, ch - kBar / 2 };
			Assert::IsTrue(G::ChromaVariantFor(1, cw, ch, 1.0, 10, G::ActiveRect{ 0, 0, cw, ch }) == G::ChromaVariantFor(1, cw, ch, 1.0, 10),
				L"chroma: a full rect is the plain key");
			Assert::IsTrue(G::ChromaVariantFor(2, cw, ch, 1.0, 10, cr).HasCrop(), L"chroma: a crop rect sets the axis");
			Assert::IsTrue(G::ChromaPairVariantFor(cw, ch, 1.0, 10, G::ActiveRect{}) == G::ChromaPairVariantFor(cw, ch, 1.0, 10),
				L"chroma pair: zeros are the plain key");
			Assert::IsTrue(G::ChromaPairVariantFor(cw, ch, 1.0, 10, cr).HasCrop(), L"chroma pair: a crop rect sets the axis");
			Assert::IsTrue((G::VariantOwner::ServedAxes() & VpSkeleton::VariantKey::kAxisCrop) != 0, L"P10 serves the crop axis");
			Assert::IsTrue((G::VariantOwner::ChromaServedAxes() & VpSkeleton::VariantKey::kAxisCrop) != 0, L"P10c serves the crop axis");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(UncroppedKeyIsTheUncroppedSplitAndTheCropKeyIsItsOwnSpot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(UncroppedKeyIsTheUncroppedSplitAndTheCropKeyIsItsOwnSpot)
		{
			// R-E3-a + R-E3-f.
			CropRig rig;
			ScopedRelease<G::Splitter> lane(rig.gpu), croppedRef(rig.gpu);
			Assert::IsTrue(rig.Create(true), L"WARP device, P13 and the P10 owner");
			Assert::IsTrue(rig.Private(lane.obj, G::ActiveRect{}), ExtendedRangeGpuProbe::ToWide(lane.obj.LastError()).c_str());
			Assert::IsTrue(rig.Private(croppedRef.obj, LetterboxRect()), ExtendedRangeGpuProbe::ToWide(croppedRef.obj.LastError()).c_str());
			Assert::IsFalse(SameProduct(rig.gpu, rig.dispatch, lane.obj.Out(), croppedRef.obj.Out()), L"control: the clamp changes the split on this frame");

			const G::Frame* plain = rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10));
			Assert::IsNotNull(plain, L"the owner serves the uncropped key");
			Assert::IsTrue(G::IsFull(plain->active, kCw, kCh), L"uncropped key: stamped full");
			Assert::IsTrue(SameProduct(rig.gpu, rig.dispatch, *plain, lane.obj.Out()), L"uncropped key: bit-identical to the uncropped (lane) split");
			Assert::IsFalse(SameProduct(rig.gpu, rig.dispatch, *plain, croppedRef.obj.Out()), L"uncropped key: not clamped from P13's facts");
			Assert::AreEqual(uint64_t(1), rig.owner.Computes());
			const G::Frame* plainAgain = rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10, G::ActiveRect{ 0, 0, kCw, kCh }));
			Assert::IsTrue(plainAgain == plain, L"a full rect is the same spot (no second compute)");
			Assert::AreEqual(uint64_t(1), rig.owner.Computes());

			const G::Frame* crop = rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10, LetterboxRect()));
			Assert::IsNotNull(crop, L"the owner serves the crop key");
			Assert::IsTrue(crop != plain, L"the crop key is a different spot");
			Assert::IsTrue(SameRect(crop->active, LetterboxRect()), L"its Frame rect equals the key rect");
			Assert::IsTrue(SameProduct(rig.gpu, rig.dispatch, *crop, croppedRef.obj.Out()), L"crop key: the split clamped to the key rect");
			// P-REPAIR B2: the crop Frame's blocks are the rect grid anchored at the rect origin; the split stays plane-sized.
			{
				const G::ActiveRect r = LetterboxRect();
				Assert::AreEqual(kCw, crop->w, L"crop split: plane width");
				Assert::AreEqual(kCh, crop->h, L"crop split: plane height");
				Assert::AreEqual((r.x1 - r.x0 + crop->B - 1) / crop->B, crop->bw, L"B2: crop bw = ceil(rw / B)");
				Assert::AreEqual((r.y1 - r.y0 + crop->B - 1) / crop->B, crop->bh, L"B2: crop bh = ceil(rh / B)");
				Assert::AreEqual((kCw + plain->B - 1) / plain->B, plain->bw, L"uncropped bw = ceil(w / B)");
				Assert::AreEqual((kCh + plain->B - 1) / plain->B, plain->bh, L"uncropped bh = ceil(h / B)");
				Assert::IsTrue(crop->bh < plain->bh, L"control: the letterbox rect grid is shorter than the plane grid");
			}
			Assert::AreEqual(uint64_t(2), rig.owner.Computes(), L"one compute for the crop variant");

			// R-E3-f: a second reader of the same crop key reuses it; another rect is another compute.
			const G::Frame* cropAgain = rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10, LetterboxRect()));
			Assert::IsTrue(cropAgain == crop, L"compute-once: the second reader gets the same Frame");
			Assert::AreEqual(uint64_t(2), rig.owner.Computes(), L"compute-once: no second compute for the same crop key");
			G::ActiveRect other = LetterboxRect();
			other.y0 += 8;
			Assert::IsNotNull(rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10, other)), L"another crop rect is served");
			Assert::AreEqual(uint64_t(3), rig.owner.Computes(), L"control: another rect is another compute");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderOnALetterboxedFrameTakesTheP10CropVariant)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderOnALetterboxedFrameTakesTheP10CropVariant)
		{
			// R-E3-d.
			CropRig rig;
			ScopedRelease<VpDebander::Module> deband(rig.gpu);
			Assert::IsTrue(rig.Create(true), L"WARP device, P13 and the P10 owner");
			pl_frame frame = rig.Frame();
			frame.crop = { 0.0f, static_cast<float>(kBar), static_cast<float>(kCw), static_cast<float>(kCh - kBar) };
			VpDebander::Params p;
			p.thresholdCodes = VpDebander::Strength(8.0, 10, 1.0, true);
			p.colorDepth = 10;
			p.radiusScale = 1.0;
			p.grainGuard = true;
			p.grainSplit = true;
			p.memo = rig.memo.get();
			p.sequence = CropRig::kSeq;
			// CF-D A: the split needs the shared P11 too (no private tensor): the P11 owner serves the crop variant of the active rect.
			Assert::IsTrue(rig.memo->RegisterOwnerFill(VpSkeleton::kP11RegionBlockStats, VpSkeleton::AcquireForm::Gpu,
				Vpv::Regions::kP11CropUnit, Vpv::Regions::MakeP11CropOwnerFill()) == VpSkeleton::SkeletonMemo::Registration::Registered,
				L"P11 owner registered");
			pl_frame out{};
			VpvTestSupport::PassCensus census(rig.dispatch);   // CF-D: the private-pass check reads the passes run (accessor deleted)
			Assert::IsTrue(deband.obj.Apply(rig.gpu, rig.dispatch, frame, p, out), ExtendedRangeGpuProbe::ToWide(deband.obj.LastError()).c_str());
			Assert::AreEqual(uint64_t(1), rig.owner.Computes(), L"the owner computed P10 for the debander (the crop variant)");
			const G::Frame* crop = rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10, LetterboxRect()));
			Assert::IsNotNull(crop);
			Assert::AreEqual(uint64_t(1), rig.owner.Computes(), L"... under the crop key (reused, not recomputed)");
			Assert::AreEqual(0, census.Count("VideoProcessor deband: grain split (half"), L"no private low-band pass");
			Assert::IsTrue(VpvTestSupport::PauseReason(deband.obj).empty(),
				ExtendedRangeGpuProbe::ToWide("served by the P10 + P11 crop variants: " + VpvTestSupport::PauseReason(deband.obj)).c_str());

			const std::vector<uint8_t> outBytes = RawBytes(rig.gpu, rig.dispatch, out.planes[0].texture);
			Assert::AreEqual(static_cast<size_t>(kCw) * kCh * 2, outBytes.size(), L"r16 output");
			const uint16_t* outRaw = reinterpret_cast<const uint16_t*>(outBytes.data());
			int barChanged = 0, activeChanged = 0, btbKept = 0, barPixels = 0;
			for (int y = 0; y < kCh; ++y)
				for (int x = 0; x < kCw; ++x)
				{
					const size_t i = static_cast<size_t>(y) * kCw + x;
					const bool bar = y < kBar || y >= kCh - kBar;
					if (bar)
					{
						++barPixels;
						barChanged += outRaw[i] != rig.raw[i] ? 1 : 0;
						btbKept += (outRaw[i] >> 6) < 64 ? 1 : 0;
					}
					else
						activeChanged += outRaw[i] != rig.raw[i] ? 1 : 0;
				}
			Assert::AreEqual(0, barChanged, L"bars byte-exact (S5-H1 bar-bleed guarantee)");
			Assert::AreEqual(barPixels, btbKept, L"BTB in the bars kept below black");
			Assert::IsTrue(activeChanged > 0, L"control: the picture was debanded (the byte-exact bars are not a no-op)");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TextureRestoreOnACroppedPlaneTakesTheP10CropVariant)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TextureRestoreOnACroppedPlaneTakesTheP10CropVariant)
		{
			// R-E3-e.
			const pl_rect2df picture{ 0.0f, static_cast<float>(kBar) / kCh, 1.0f, static_cast<float>(kCh - kBar) / kCh };
			{
				CropRig rig;
				ScopedRelease<TextureRestore::Module> tr(rig.gpu);
				Assert::IsTrue(rig.Create(true), L"WARP device, P13 and the P10 owner");
				TextureRestore::Params p = PRepairTexture::Frame(CropRig::kSeq);
				p.memo = rig.memo.get();
				p.picture = picture;
				pl_frame out{};
				Assert::IsTrue(tr.obj.Apply(rig.gpu, rig.dispatch, rig.Frame(), p, out, false), ExtendedRangeGpuProbe::ToWide(tr.obj.LastError()).c_str());
				Assert::AreEqual(0ull, tr.obj.LocalSplitRuns(), L"no local split: the shared crop variant served");
				Assert::AreEqual(uint64_t(1), rig.owner.Computes(), L"the owner computed the crop variant");
				Assert::IsNotNull(rig.Acquire(G::VariantFor(kCw, kCh, 1.0, 10, LetterboxRect())), L"under the crop key");
				Assert::AreEqual(uint64_t(1), rig.owner.Computes(), L"... reused");
			}
			{
				// Control: a P10 producer that serves nothing (declines): the visible local-split fallback runs once.
				CropRig rig;
				ScopedRelease<TextureRestore::Module> tr(rig.gpu);
				Assert::IsTrue(rig.Create(false), L"WARP device and P13");
				VpSkeleton::OwnerFill none;
				none.view = true;
				none.frameScoped = true;
				none.variantAxes = G::VariantOwner::ServedAxes();
				none.fill = [](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput&) { return false; };
				Assert::IsTrue(rig.memo->RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), std::move(none)) == Reg::Registered, L"declining P10");
				TextureRestore::Params p = PRepairTexture::Frame(CropRig::kSeq);
				p.memo = rig.memo.get();
				p.picture = picture;
				pl_frame out{};
				Assert::IsTrue(tr.obj.Apply(rig.gpu, rig.dispatch, rig.Frame(), p, out, false), ExtendedRangeGpuProbe::ToWide(tr.obj.LastError()).c_str());
				Assert::AreEqual(1ull, tr.obj.LocalSplitRuns(), L"control: without a served variant the local split runs (counter live)");
			}
		}

		// SW-REPAIR RE-G2 (lows-repair-colour-plan.md s4; sw-repair-spec.md pinned cause). The luma P10 owner fill
		// (GrainSplitVariantOwner.h Fill) has no facts->rgb check, while its chroma sibling (FillChroma: "RGB source has no
		// chroma plane") declines an RGB P13 frame. An RGB frame has no luma plane: tex[0] is a colour channel, so a "luma"
		// split of it would be published under the luma key as if it were Y.
		// RED at e25669215: the RGB request is served (Ok, Computes() 1 -> 2). GREEN: declined visibly (OwnerDeclined), the
		// owner's LastError() is exactly the pinned cause, and no split is computed.
		// Negative control: the same texture offered as a YCbCr frame (the rig's own frame) is served with one compute, so the
		// decline is caused by the RGB fact alone (same size, scale, code unit and key).
		BEGIN_TEST_METHOD_ATTRIBUTE(LumaVariantDeclinesAnRgbSourceWithThePinnedCauseAndStillServesYCbCr)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LumaVariantDeclinesAnRgbSourceWithThePinnedCauseAndStillServesYCbCr)
		{
			CropRig rig;
			Assert::IsTrue(rig.Create(true), L"WARP device, P13 and the P10 owner");
			const VpSkeleton::VariantKey key = G::VariantFor(kCw, kCh, 1.0, 10);

			// Negative control: the YCbCr frame (rgb = false) is served under the plain luma key.
			Assert::IsNotNull(rig.Acquire(key), L"control: the YCbCr frame is served under the luma key");
			Assert::AreEqual(uint64_t(1), rig.owner.Computes(), L"control: one compute for the YCbCr frame");
			Assert::IsTrue(rig.owner.LastError().empty(), L"control: a served request records no decline");
			rig.memo->OnSeal(CropRig::kSeq);
			Vpv::Capture::SourcePlanes::BeginFrame(&rig.hostTag);

			// The same plane offered as planar RGB (the P13 facts say rgb, repr.sys RGB).
			const uint64_t seqRgb = CropRig::kSeq + 1u;
			Vpv::Capture::SourcePlaneSet rgbSet;
			rgbSet.seq = seqRgb;
			rgbSet.planes = 3;
			for (int i = 0; i < 3; ++i)
			{
				rgbSet.tex[i] = rig.luma;
				rgbSet.components[i] = 1;
			}
			rgbSet.rgb = true;
			rgbSet.repr = rig.Frame().repr;
			rgbSet.repr.sys = PL_COLOR_SYSTEM_RGB;
			rgbSet.repr.levels = PL_COLOR_LEVELS_FULL;
			rgbSet.sourceBits = 10;
			rgbSet.origin = "sw-repair re-g2 rgb luma decline";
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&rig.hostTag, rgbSet), L"RGB P13 frame offered");

			const VpSkeleton::AcquireResult r = rig.memo->Acquire(VpSkeleton::kP10GrainSplit, seqRgb, VpSkeleton::AcquireForm::Gpu, key);
			Assert::IsFalse(r.Ok(), L"RE-G2: an RGB source has no luma plane; the luma variant must decline (served at e25669215)");
			Assert::IsTrue(r.cause == VpSkeleton::AcquireCause::OwnerDeclined, L"RE-G2: the decline is the owner's (visible)");
			// CF-D D3 (blue df5bff141): an RGB frame is split per component (plane 1..3); the luma key (plane 0) still declines, saying so.
			Assert::AreEqual(std::string("grain split variant: RGB source has no luma plane (ask plane 1..3 = the R, G, B component)"),
				rig.owner.LastError(),
				L"RE-G2: the pinned decline cause");
			Assert::AreEqual(uint64_t(1), rig.owner.Computes(), L"RE-G2: no split is computed for the declined RGB request");
			rig.memo->OnSeal(seqRgb);
		}
	};
}
