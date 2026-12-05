// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR E3b red tests, P11 / P12 half (prepair-e3b-api.md + INTEGRATOR DECISIONS + INTEGRATOR AMENDMENT 2): the crop variants of
// kP11RegionBlockStats and kP12LightLevel, their readers on letterboxed frames and the lane-slot rule. kEdgeMap / GPU kBandMemo /
// the measured picture path are in grain_split/tests/CropVariantE3bTests.cpp.
// Names as committed (blue b4fec6a91 / e1138819a):
//   regions/P11CropFill.h: Vpv::Regions::P11VariantFor / P12VariantFor(w, h, rect), MakeP11CropOwnerFill(), kP11CropUnit,
//     P11CropProduct (rect = the stamp, block, gw, gh, terms[6], bands, note), P11CropOf, P11CropMatches, BandTexturesOf.
//   regions/P12CropFill.h: MakeP12CropOwnerFill(), kP12CropUnit, P12CropProduct (rect, block, gw, gh, light, smoothed, note),
//     P12CropOf, P12CropMatches, P12CropModule (its Fallbacks status shows "p12_crop_smoothing_reset: ..." per host).
//   Skeleton::IExternalDemand::LightLevelKernelOf(host) (SkeletonFacts.h): the P12 crop owner's law / LUT; here a real
//     LightLevelKernel prepared on the test device behind a hub stand-in for the skeleton (LightRig).
//   GrainSplit::Gpu::RectOfKey / ApplyRectToKey (GrainSplitGpu.h).
//   E3b-K11  builders: a full rect adds no crop axis; crop fields == rect; RectOfKey / ApplyRectToKey are each other's inverse.
//   E3b-P11  P11 owner: grid RECT-anchored (ceil(rectW / B) x ceil(rectH / B), off-lattice rect), re_s4 in_pic = 1 on every cell;
//            bands from the P10 crop blocks of the same rect, exact on a block-aligned rect origin (bands, BandTexturesOf, re_s4.w
//            != -1, one P10 compute; control: no P10 owner -> no bands, w = -1); an off-multiple origin only changes the note;
//            perturbed bars -> same bytes (control: a rect reaching into the bars); compute-once. P12 from the same rect's P11
//            (no second P11), rect-anchored, bar-blind, compute-once.
//   E3b-R11  readers: the debander takes P10 + P11 (GrainGuardHits), the P12 crop variant (JndHits) and kEdgeMap; DetailPulse takes
//            the P11 crop variant WITH bands (P11EnergyHits, not a decline; control: no bands -> visible decline); one P11 compute.
//   E3b-T12  P12 crop one-pole: the same rect on the next frame continues (smoothed; bytes differ from a fresh owner's: the state
//            is observable); a rect change or a frame gap resets it (not smoothed, equal to a fresh owner's) and the reset is a
//            Fallbacks status line of that host (control: none on the host that continued).
//   E3b-L12  P12 crop state lifecycle (AMENDMENT 3), through the hub (production P12CropModule::OnLifecycle): after GpuReleased /
//            GpuCreated for H, H's next crop is not smoothed and equals a fresh owner's; host K is unaffected (continues); another
//            device on H's host (consecutive frame, same rect) does not continue and shows the reset line (control: same device).
//   E3b-S11  stamp = the memo key: a P11 / P12 crop key is never answered by the lane slot (control: the plain key is).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuRegionKernel.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kOddBar = 13;   // a rect edge off the block lattice (13 is not a multiple of B = 8)
		constexpr int kLift = 16;     // the picture lift of the second frame (another light level for the P12 one-pole)
		constexpr uint64_t kSeqGap = 5105u;   // not the frame after kSeqB: a frame gap for the P12 one-pole
		const char* const kResetPrefix = "p12_crop_smoothing_reset: ";

		int BlockEdge() { return RegionEvidence::BlockSizeFor(kH); }
		int CellsOf(int extent) { return (extent + BlockEdge() - 1) / BlockEdge(); }

		G::ActiveRect OddRect()
		{
			G::ActiveRect r;
			r.x0 = 0;
			r.y0 = kOddBar;
			r.x1 = kW;
			r.y1 = kH - kOddBar;
			return r;
		}

		// The light-level kernel's texture store (the dispatcher's role: the kernel creates no textures; as SkeletonGpuDispatcher's
		// StaticStore: sampleable rgba32f, (owner, slot) keyed).
		struct TestStaticTextures : VpLaneProducts::IStaticTextures
		{
			pl_gpu gpu = nullptr;
			std::map<std::pair<const void*, int>, pl_tex> tex;
			std::string error;
			pl_tex Rgba32f(const void* owner, int slot, int w, int h, const float* rgba, bool replace) override
			{
				const auto key = std::make_pair(owner, slot);
				const auto it = tex.find(key);
				if (it != tex.end())
				{
					if (!replace)
						return it->second;
					pl_tex_destroy(gpu, &it->second);
					tex.erase(it);
				}
				pl_tex_params p{};
				p.w = w;
				p.h = h;
				p.format = pl_find_named_fmt(gpu, "rgba32f");
				p.sampleable = true;
				p.initial_data = rgba;
				const pl_tex t = p.format != nullptr ? pl_tex_create(gpu, &p) : nullptr;
				if (t == nullptr)
				{
					error = "test store: rgba32f texture refused";
					return nullptr;
				}
				tex[key] = t;
				return t;
			}
			void Forget(const void* owner) override
			{
				for (auto it = tex.begin(); it != tex.end();)
				{
					if (it->first.first != owner)
					{
						++it;
						continue;
					}
					pl_tex_destroy(gpu, &it->second);
					it = tex.erase(it);
				}
			}
			std::string LastError() const override { return error; }
			void Clear()
			{
				for (auto& t : tex)
					pl_tex_destroy(gpu, &t.second);
				tex.clear();
			}
		};

		// The skeleton's external demand as the P12 crop owner sees it: only the host's lane P12 kernel (`kernel` for every host;
		// `kernel` is switched when a host moves to another device: the lane kernel is the device's).
		struct LightDemand : Vpv::Skeleton::IExternalDemand
		{
			VpLaneProducts::LightLevelKernel* kernel = nullptr;
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			VpLaneProducts::LightLevelKernel* LightLevelKernelOf(const void*) override { return kernel; }
		};

		// A real LightLevelKernel prepared on one World's device (and its texture store); released with the device alive.
		struct PreparedKernel
		{
			pl_gpu gpu = nullptr;
			TestStaticTextures store;
			VpLaneProducts::LightLevelKernel kernel;
			explicit PreparedKernel(World& w)
			{
				gpu = w.gpu;
				store.gpu = w.gpu;
				kernel.SetStaticTextures(&store);
				VpSkeleton::Dims d;
				d.width = kW;
				d.height = kH;
				const bool prepared = kernel.Prepare(w.gpu, w.dispatch, d);
				Assert::IsTrue(prepared, ExtendedRangeGpuProbe::ToWide("P12 kernel: " + kernel.LastError() + " / " + store.error).c_str());
			}
			~PreparedKernel()
			{
				kernel.Release(gpu);
				store.Clear();
			}
			PreparedKernel(const PreparedKernel&) = delete;
			PreparedKernel& operator=(const PreparedKernel&) = delete;
		};

		struct LightSkeleton : Vpv::Hub::ISkeletonModule
		{
			LightDemand demand;
			const char* Name() const override { return "test.p_repair_e3b.light_skeleton"; }
			void* Query(const char* id) override
			{
				return id != nullptr && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId
					? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
			}
		};

		// A real LightLevelKernel prepared on the World's device, handed out by a hub stand-in for the skeleton; with `p12Module`
		// the production P12CropModule is in the hub too (its OnLifecycle receives the hub's lifecycle fan-out). Declare it AFTER
		// the World (it goes first: the hub is reset, the kernel and its store released while the device lives).
		struct LightRig
		{
			PreparedKernel prepared;
			LightDemand* demand = nullptr;   // owned by the hub's stand-in module
			explicit LightRig(World& w, bool p12Module = false) : prepared(w)
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				std::unique_ptr<LightSkeleton> skeleton(new LightSkeleton());
				skeleton->demand.kernel = &prepared.kernel;
				demand = &skeleton->demand;
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(skeleton));
				if (p12Module)
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new R::P12CropModule()));
			}
			~LightRig()
			{
				demand = nullptr;
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
			LightRig(const LightRig&) = delete;
			LightRig& operator=(const LightRig&) = delete;
		};

		// A side with P13, the half plane, optionally the P10 variant owner (E3a), and the P11 / P12 crop owners.
		struct RegionSide
		{
			Side* side = nullptr;
			void Init(World& w, bool withP10 = true)
			{
				side = &w.AddSide();
				side->ServeHalfLuma();
				if (withP10)
					side->ServeP10();
				side->Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
				side->Register(VpSkeleton::kP12LightLevel, R::kP12CropUnit, R::MakeP12CropOwnerFill());
			}
		};

		// The P12 crop module's Fallbacks status lines of one host: whether one reports a one-pole reset.
		bool ShowsP12Reset(Side& s)
		{
			R::P12CropModule module;
			RendererExtension::Context ctx;
			ctx.host = &s.hostTag;
			std::vector<std::string> lines;
			module.OnStatus(ctx, RendererExtension::StatusKind::Fallbacks, lines, nullptr, nullptr);
			for (const std::string& l : lines)
				if (l.compare(0, std::strlen(kResetPrefix), kResetPrefix) == 0)
					return true;
			return false;
		}

		// One renderer lifecycle fact for `host`, through the hub's fan-out (the path the renderer's Notify takes).
		void NotifyLifecycle(const void* host, RendererExtension::Lifecycle kind, pl_gpu gpu)
		{
			RendererExtension::LifecycleFacts f;
			f.host = host;
			f.kind = kind;
			f.gpu = gpu;
			Vpv::Hub::ExtensionHub::Instance().OnLifecycle(f);
		}

		std::vector<float> FloatsOf(const std::vector<uint8_t>& bytes)
		{
			std::vector<float> v(bytes.size() / sizeof(float));
			std::memcpy(v.data(), bytes.data(), v.size() * sizeof(float));
			return v;
		}

		struct P11Bytes
		{
			int gw = 0, gh = 0;
			bool bands = false;
			bool bandTextures = false;   // BandTexturesOf: s2 / s4 handed out with hasBands
			std::string note;
			std::vector<uint8_t> s2;
			std::vector<float> s4;
			int Cells() const { return gw * gh; }
			int NoBandCells() const
			{
				int n = 0;
				for (size_t c = 3; c < s4.size(); c += 4)
					n += s4[c] == -1.0f ? 1 : 0;
				return n;
			}
		};

		P11Bytes ReadP11(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP11RegionBlockStats, seq, R::P11VariantFor(kW, kH, rect));
			const R::P11CropProduct* p = R::P11CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("P11 crop: " + s.memo->LastCause(VpSkeleton::kP11RegionBlockStats)).c_str());
			Assert::IsTrue(R::P11CropMatches(*p, rect), L"P11 crop: the product is for the asked rect");
			Assert::IsTrue(p->terms[2] != nullptr && p->terms[4] != nullptr, L"P11 crop: re_s2 and re_s4 served");
			Assert::IsTrue(p->terms[4]->params.w == p->gw && p->terms[4]->params.h == p->gh, L"P11 crop: the terms are the product's grid");
			P11Bytes b;
			b.gw = p->gw;
			b.gh = p->gh;
			b.bands = p->bands;
			const VpLaneProducts::P11BandTextures bt = R::BandTexturesOf(*p);
			b.bandTextures = bt.hasBands && bt.s2 != nullptr && bt.s4 != nullptr;
			b.note = p->note;
			b.s2 = RawBytes(w.gpu, p->terms[2]);
			b.s4 = FloatsOf(RawBytes(w.gpu, p->terms[4]));
			Assert::AreEqual(static_cast<size_t>(4 * b.Cells()), b.s4.size(), L"re_s4 is rgba32f");
			return b;
		}

		struct P12Bytes
		{
			int gw = 0, gh = 0;
			bool smoothed = false;
			std::string note;
			std::vector<uint8_t> bytes;
		};

		P12Bytes ReadP12(World& w, Side& s, uint64_t seq, const G::ActiveRect& rect)
		{
			const VpSkeleton::AcquireResult r = s.Get(VpSkeleton::kP12LightLevel, seq, R::P12VariantFor(kW, kH, rect));
			const R::P12CropProduct* p = R::P12CropOf(r);
			Assert::IsNotNull(p, ExtendedRangeGpuProbe::ToWide("P12 crop: " + s.memo->LastCause(VpSkeleton::kP12LightLevel)).c_str());
			Assert::IsTrue(R::P12CropMatches(*p, rect), L"P12 crop: the product is for the asked rect");
			P12Bytes b;
			b.gw = p->gw;
			b.gh = p->gh;
			b.smoothed = p->smoothed;
			b.note = p->note;
			b.bytes = RawBytes(w.gpu, p->light);
			return b;
		}

		// E3b-L12 (AMENDMENT 3): one lifecycle `kind` for host H between frame A and the next frame B (consecutive seqs, one rect, B
		// lifted: without the event the one-pole continues). Host K sees the same frames and no event (control); F is fresh.
		void CheckLifecycleDropsTheP12Pole(RendererExtension::Lifecycle kind, const std::wstring& what)
		{
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w, true);
			RegionSide h, k, f;
			for (RegionSide* s : { &h, &k, &f })
				s->Init(w, false);
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat, kLift);
			const G::ActiveRect r = LetterboxRect();
			h.side->Offer(a);
			k.side->Offer(a);
			ReadP12(w, *h.side, kSeqA, r);
			ReadP12(w, *k.side, kSeqA, r);
			NotifyLifecycle(&h.side->hostTag, kind, w.gpu);
			for (RegionSide* s : { &h, &k, &f })
				s->side->Offer(b);
			const P12Bytes hb = ReadP12(w, *h.side, kSeqB, r);
			const P12Bytes kb = ReadP12(w, *k.side, kSeqB, r);
			const P12Bytes fb = ReadP12(w, *f.side, kSeqB, r);
			Assert::IsFalse(hb.smoothed, (what + L": H's next crop is not smoothed (its state was dropped)").c_str());
			Assert::IsTrue(hb.bytes == fb.bytes, (what + L": H's next crop equals a fresh owner's byte for byte").c_str());
			Assert::IsTrue(kb.smoothed, (what + L": another host is unaffected (its pole continues)").c_str());
			Assert::IsFalse(kb.bytes == fb.bytes, (what + L" control: the continued pole is observable (K differs from a fresh owner)").c_str());
			// Tidy: no host's state outlives this device.
			for (RegionSide* s : { &h, &k, &f })
				NotifyLifecycle(&s->side->hostTag, RendererExtension::Lifecycle::Shutdown, w.gpu);
		}
	}

	TEST_CLASS(RegionCropOwnerE3bTests)
	{
	public:
		TEST_METHOD(P11AndP12KeyBuildersDropAFullRectAndCarryTheCropRect)
		{
			// E3b-K11 (no device).
			const G::ActiveRect zeros{};
			const G::ActiveRect full{ 0, 0, kW, kH };
			const G::ActiveRect r = LetterboxRect();
			const G::ActiveRect inset{ 8, 20, 200, 100 };
			const VK p11Full = R::P11VariantFor(kW, kH, zeros);
			const VK p12Full = R::P12VariantFor(kW, kH, zeros);
			Assert::IsTrue(!p11Full.HasCrop() && NoCropFields(p11Full), L"P11: zeros add no crop axis");
			Assert::IsTrue(!p12Full.HasCrop() && NoCropFields(p12Full), L"P12: zeros add no crop axis");
			Assert::IsTrue(R::P11VariantFor(kW, kH, full) == p11Full, L"P11: (0, 0, w, h) is the plain key");
			Assert::IsTrue(R::P12VariantFor(kW, kH, full) == p12Full, L"P12: (0, 0, w, h) is the plain key");
			const VK p11Crop = R::P11VariantFor(kW, kH, r);
			const VK p12Crop = R::P12VariantFor(kW, kH, r);
			Assert::IsTrue(p11Crop.HasCrop() && CropIs(p11Crop, 0, kBar, kW, kH - 2 * kBar), L"P11: crop fields == rect");
			Assert::IsTrue(p12Crop.HasCrop() && CropIs(p12Crop, 0, kBar, kW, kH - 2 * kBar), L"P12: crop fields == rect");
			Assert::IsFalse(p11Crop == p11Full, L"P11 control: the crop key is another spot");
			Assert::IsFalse(p12Crop == p12Full, L"P12 control: the crop key is another spot");
			Assert::IsTrue(CropIs(R::P11VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P11: a rect off the origin");
			Assert::IsTrue(CropIs(R::P12VariantFor(kW, kH, inset), 8, 20, 192, 80), L"P12: a rect off the origin");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Crop, kW, kH), r) && SameRect(G::RectOfKey(p12Crop, kW, kH), r), L"RectOfKey inverts both");
			Assert::IsTrue(SameRect(G::RectOfKey(p11Full, kW, kH), zeros), L"RectOfKey: no crop -> zeros");
			VK applied;
			G::ApplyRectToKey(applied, inset, kW, kH);
			Assert::IsTrue(CropIs(applied, 8, 20, 192, 80) && SameRect(G::RectOfKey(applied, kW, kH), inset), L"ApplyRectToKey writes the rect exactly");
			VK appliedFull;
			G::ApplyRectToKey(appliedFull, full, kW, kH);
			Assert::IsTrue(!appliedFull.HasCrop() && NoCropFields(appliedFull), L"ApplyRectToKey: a full rect writes no crop");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropVariantsAreRectAnchoredCarryBandsReadNothingOutsideAndAreComputedOnce)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropVariantsAreRectAnchoredCarryBandsReadNothingOutsideAndAreComputedOnce)
		{
			// E3b-P11. Memos with fresh owners (no temporal state of one reaches another) see the same picture under the same seq:
			// flat bars on X and N (N: no P10 owner, the bands control), noisy bars on Y. Exactness claims on the block-aligned
			// letterbox rect (origin kBar, a multiple of B); the off-lattice rect pins the grid anchoring and the note only.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x, y, n;
			x.Init(w);
			y.Init(w);
			n.Init(w, false);
			x.side->Offer(w.Frame(kSeqA, Bars::Flat));
			y.side->Offer(w.Frame(kSeqA, Bars::Noisy));
			n.side->Offer(w.Frame(kSeqA, Bars::Flat));
			const int B = BlockEdge();
			const G::ActiveRect r = LetterboxRect();
			const G::ActiveRect odd = OddRect();
			Assert::IsTrue(r.y0 % B == 0 && odd.y0 % B != 0, L"precondition: one rect origin on the block lattice, one off it");
			const RegionEvidence::Grid frameGrid = RegionEvidence::MakeGrid(kW, kH, B);
			Assert::IsTrue(frameGrid.gh != CellsOf(odd.y1 - odd.y0), L"precondition: the frame grid and the rect grid differ");

			const P11Bytes a = ReadP11(w, *x.side, kSeqA, r);
			Assert::IsTrue(a.gw == CellsOf(kW) && a.gh == CellsOf(r.y1 - r.y0), L"P11 grid = the rect's cells");
			int notInPic = 0;
			for (size_t c = 0; c < a.s4.size(); c += 4)
				notInPic += a.s4[c] != 1.0f ? 1 : 0;
			Assert::AreEqual(0, notInPic, L"re_s4 in_pic = 1 on every cell (no cell outside the rect exists)");
			// E3b-2: the grain-split bands of the same rect are bound (the P10 crop blocks).
			Assert::IsTrue(a.bands, ExtendedRangeGpuProbe::ToWide("P11 crop carries grain-split bands: " + a.note).c_str());
			Assert::IsTrue(a.bandTextures, L"BandTexturesOf hands the readers the band terms");
			Assert::AreEqual(0, a.NoBandCells(), L"re_s4.w carries the band on every cell (no -1 'no bands' marker)");
			Assert::AreEqual(uint64_t(1), x.side->p10.Computes(), L"the bands are the P10 crop blocks of this rect (one P10 compute)");
			// Negative control: without a P10 owner the product says so and term 4 w carries the -1 marker.
			const P11Bytes nb = ReadP11(w, *n.side, kSeqA, r);
			Assert::IsFalse(nb.bands || nb.bandTextures, L"control: no P10 owner -> no bands");
			Assert::IsFalse(nb.note.empty(), L"control: the missing bands are visible on the product");
			Assert::AreEqual(nb.Cells(), nb.NoBandCells(), L"control: without bands every cell carries w = -1 (the marker is observable)");
			Assert::IsFalse(nb.s2 == a.s2, L"control: the bands change re_s2");
			Assert::IsFalse(nb.note == a.note, L"control: the note tells the two apart");

			// Off the block lattice: the grid is rect-anchored (ceil), and the inexact band mapping is said on the note.
			const P11Bytes o = ReadP11(w, *x.side, kSeqA, odd);
			Assert::IsTrue(o.gw == CellsOf(kW) && o.gh == CellsOf(odd.y1 - odd.y0), L"P11 grid = ceil(rectW / B) x ceil(rectH / B)");
			Assert::IsFalse(o.note == a.note, L"an off-multiple rect origin is said on the note (inexact bands)");

			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const uint64_t p10Computes = x.side->p10.Computes();
			const P11Bytes again = ReadP11(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P11 compute-once per (frame, rect)");
			Assert::AreEqual(p10Computes, x.side->p10.Computes(), L"P10 crop compute-once");
			Assert::IsTrue(again.s2 == a.s2, L"the same product");

			const P11Bytes b = ReadP11(w, *y.side, kSeqA, r);
			Assert::IsTrue(b.s2 == a.s2 && b.s4 == a.s4, L"P11: perturbed bars leave the crop product unchanged");
			// Negative control: a rect reaching 8 rows into the bars (still a crop, still aligned) sees the perturbation.
			const G::ActiveRect reach{ 0, kBar - 8, kW, kH - kBar + 8 };
			const P11Bytes ra = ReadP11(w, *x.side, kSeqA, reach);
			const P11Bytes rb = ReadP11(w, *y.side, kSeqA, reach);
			Assert::IsFalse(ra.s2 == rb.s2 && ra.s4 == rb.s4, L"control: a P11 whose rect includes bar rows sees the bars");
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is one more P11 fill");

			// P12 from the same rect's P11: no second P11, rect-anchored, bar-blind, compute-once.
			const uint64_t p11Before = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			const P12Bytes la = ReadP12(w, *x.side, kSeqA, r);
			Assert::AreEqual(p11Before, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"P12 reuses the crop P11 of its rect");
			Assert::IsTrue(la.gw == a.gw && la.gh == a.gh, L"P12 grid = the rect-anchored P11 grid");
			const uint64_t p12Fills = x.side->Fills(VpSkeleton::kP12LightLevel);
			ReadP12(w, *x.side, kSeqA, r);
			Assert::AreEqual(p12Fills, x.side->Fills(VpSkeleton::kP12LightLevel), L"P12 compute-once per (frame, rect)");
			const P12Bytes lb = ReadP12(w, *y.side, kSeqA, r);
			Assert::IsTrue(la.bytes == lb.bytes, L"P12: perturbed bars leave the crop product unchanged");
			const P12Bytes lra = ReadP12(w, *x.side, kSeqA, reach);
			const P12Bytes lrb = ReadP12(w, *y.side, kSeqA, reach);
			Assert::IsFalse(lra.bytes == lrb.bytes, L"control: a P12 whose rect includes bar rows sees the bars");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DebanderAndDetailPulseTakeTheP11WithBandsAndP12CropVariantsOnALetterboxedFrame)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DebanderAndDetailPulseTakeTheP11WithBandsAndP12CropVariantsOnALetterboxedFrame)
		{
			// E3b-R11 (E3b-2: DetailPulse takes the P11 crop variant because it carries bands; the debander's JND takes P12 crop).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x;
			x.Init(w);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			x.side->Offer(a);
			DebandRun d(w.gpu);
			const std::vector<double> out = d.Apply(w, *x.side, Letterboxed(a.luma), kSeqA);
			Assert::AreEqual(1ull, d.mod.GrainGuardHits(), ExtendedRangeGpuProbe::ToWide("P10 + P11: " + d.mod.LastGrainGuardFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("P12: " + d.mod.LastJndFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.EdgeMapHits(), ExtendedRangeGpuProbe::ToWide("kEdgeMap: " + d.mod.LastEdgeMapFallback()).c_str());
			Assert::AreEqual(0, BarChanges(out, a.codes), L"debander: bars byte-exact");
			const uint64_t p11Fills = x.side->Fills(VpSkeleton::kP11RegionBlockStats);
			Assert::AreEqual(uint64_t(1), p11Fills, L"one P11 crop fill for the debander (its P12 reuses it)");
			Assert::AreEqual(uint64_t(1), x.side->Fills(VpSkeleton::kP12LightLevel), L"one P12 crop fill for the debander's JND");
			const P12Bytes jnd = ReadP12(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(uint64_t(1), x.side->Fills(VpSkeleton::kP12LightLevel), L"the JND's P12 WAS the letterbox crop variant");
			Assert::IsTrue(jnd.gw == CellsOf(kW) && jnd.gh == CellsOf(kH - 2 * kBar), L"the JND's P12 is rect-anchored");

			PulseRun p(w.gpu);
			const std::vector<double> pulse = p.Apply(w, *x.side, a.luma, kSeqA, true);
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"compute-once: the pulse reuses the debander's P11");
			Assert::AreEqual(0, BarChanges(pulse, a.codes), L"pulse: bars as the source");
			const P11Bytes used = ReadP11(w, *x.side, kSeqA, LetterboxRect());
			Assert::AreEqual(p11Fills, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"the readers' P11 WAS the letterbox crop variant");
			Assert::IsTrue(used.bands && used.bandTextures, L"the P11 the pulse read carries bands");
			ReadP11(w, *x.side, kSeqA, OddRect());
			Assert::AreEqual(p11Fills + 1, x.side->Fills(VpSkeleton::kP11RegionBlockStats), L"control: another rect is a new P11 fill");

			// Negative control: the same P11 crop owner without bands (no P10 owner) -> the pulse declines it visibly.
			RegionSide nb;
			nb.Init(w, false);
			nb.side->Offer(a);
			PulseRun q(w.gpu);
			q.Apply(w, *nb.side, a.luma, kSeqA, true);
			Assert::AreEqual(0ull, q.mod.P11EnergyHits(), L"control: a P11 crop product without bands is not used by the pulse");
			Assert::IsFalse(q.mod.LastP11EnergyFallback().empty(), L"control: that decline is visible");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropOnePoleContinuesOnTheSameRectAndResetsVisiblyOnARectChangeOrAGap)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropOnePoleContinuesOnTheSameRectAndResetsVisiblyOnARectChangeOrAGap)
		{
			// E3b-T12. Frame A, then frame B (the next frame) with the picture lifted kLift codes (another light level; bars
			// unchanged), then frame G after a gap. Four fresh owners (one host each): X (A, B, G on one rect), Y (A, then B under
			// another rect), FA / FB (B only, under each rect: no history).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x, y, fa, fb;
			for (RegionSide* s : { &x, &y, &fa, &fb })
				s->Init(w);
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat, kLift);
			const FrameTex& g = w.Frame(kSeqGap, Bars::Flat);
			for (RegionSide* s : { &x, &y, &fa, &fb })
			{
				s->side->Offer(a);
				s->side->Offer(b);
			}
			x.side->Offer(g);
			const G::ActiveRect r1 = LetterboxRect();
			const G::ActiveRect r2 = OddRect();
			const P12Bytes startX = ReadP12(w, *x.side, kSeqA, r1);
			ReadP12(w, *y.side, kSeqA, r1);
			const P12Bytes same = ReadP12(w, *x.side, kSeqB, r1);
			const P12Bytes moved = ReadP12(w, *y.side, kSeqB, r2);
			const P12Bytes freshSame = ReadP12(w, *fa.side, kSeqB, r1);
			const P12Bytes freshMoved = ReadP12(w, *fb.side, kSeqB, r2);

			// The same rect on the next frame continues the one-pole; it is observable (B differs from a fresh owner's B).
			Assert::IsFalse(startX.smoothed, L"the first frame of a rect is a start (not smoothed)");
			Assert::IsTrue(same.smoothed, L"same rect, next frame: the one-pole continues");
			Assert::IsFalse(same.bytes == freshSame.bytes, L"control: the P12 crop state is observable (A carried into B on one rect)");
			Assert::IsFalse(ShowsP12Reset(*x.side), L"control: a host whose pole continued shows no reset line");
			// A rect change resets it: not smoothed, nothing of the old rect remains, and the reset is a status line.
			Assert::IsFalse(moved.smoothed, L"a rect change resets the P12 crop one-pole");
			Assert::IsTrue(moved.bytes == freshMoved.bytes, L"after the reset nothing of the old rect's state remains");
			Assert::IsTrue(ShowsP12Reset(*y.side), L"the rect-change reset is on the Fallbacks status lines");
			// A frame gap on the same rect resets it too (visible).
			const P12Bytes gap = ReadP12(w, *x.side, kSeqGap, r1);
			Assert::IsFalse(gap.smoothed, L"a frame gap resets the P12 crop one-pole");
			Assert::IsTrue(ShowsP12Reset(*x.side), L"the frame-gap reset is on the Fallbacks status lines");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropStateIsDroppedAtGpuReleasedForThatHostOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropStateIsDroppedAtGpuReleasedForThatHostOnly)
		{
			// E3b-L12 (AMENDMENT 3): P12CropModule::OnLifecycle through the hub erases the host's one-pole state at GpuReleased.
			CheckLifecycleDropsTheP12Pole(RendererExtension::Lifecycle::GpuReleased, L"GpuReleased");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropStateIsDroppedAtGpuCreatedForThatHostOnly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropStateIsDroppedAtGpuCreatedForThatHostOnly)
		{
			// E3b-L12: the same at GpuCreated (a renderer may never have sent GpuReleased).
			CheckLifecycleDropsTheP12Pole(RendererExtension::Lifecycle::GpuCreated, L"GpuCreated");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P12CropOnePoleResetsVisiblyWhenTheHostsGpuChanges)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P12CropOnePoleResetsVisiblyWhenTheHostsGpuChanges)
		{
			// E3b-L12 (AMENDMENT 3, defence in depth): host H renders frame A on device 1, then the NEXT frame B on device 2 (a
			// renderer recreated at the same address without a lifecycle event: a second memo on device 2 under H's host). The
			// pole must not continue across devices and the reset is shown. Control: host C stays on device 1 and continues.
			World w2;
			Assert::IsTrue(w2.Create(), L"second WARP device");
			PreparedKernel kernel2(w2);
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Assert::IsTrue(w.gpu != w2.gpu, L"precondition: two devices");
			LightRig light(w, true);
			RegionSide h, c, h2;
			h.Init(w, false);
			c.Init(w, false);
			h2.Init(w2, false);
			h2.side->memo->SetHost(&h.side->hostTag);
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b1 = w.Frame(kSeqB, Bars::Flat, kLift);
			const FrameTex& b2 = w2.Frame(kSeqB, Bars::Flat, kLift);
			const G::ActiveRect r = LetterboxRect();
			h.side->Offer(a);
			c.side->Offer(a);
			c.side->Offer(b1);
			ReadP12(w, *h.side, kSeqA, r);
			ReadP12(w, *c.side, kSeqA, r);
			const P12Bytes cb = ReadP12(w, *c.side, kSeqB, r);
			Assert::IsTrue(cb.smoothed, L"control: the same device on the next frame continues the pole");
			Assert::IsFalse(ShowsP12Reset(*c.side), L"control: no reset line on the host that continued");

			h.side->Offer(b2);   // H's P13 for frame B: device 2's luma (the host's source planes are keyed by the host)
			light.demand->kernel = &kernel2.kernel;
			const P12Bytes hb = ReadP12(w2, *h2.side, kSeqB, r);
			light.demand->kernel = &light.prepared.kernel;
			Assert::IsFalse(hb.smoothed, L"another device on the same host: the pole does not continue");
			Assert::IsTrue(ShowsP12Reset(*h.side), L"the device-change reset is on the Fallbacks status lines (p12_crop_smoothing_reset)");
			// Tidy: no host's state outlives its device.
			for (RegionSide* s : { &h, &c })
				NotifyLifecycle(&s->side->hostTag, RendererExtension::Lifecycle::Shutdown, w.gpu);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P11AndP12CropKeysAreNeverAnsweredByTheLaneSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P11AndP12CropKeysAreNeverAnsweredByTheLaneSlot)
		{
			// E3b-S11 (INTEGRATOR AMENDMENT 2: the served memo key IS the stamp of a one-producer crop product). The lane slot is
			// bound and answers P11 / P12 with its plain product; a crop key never reaches it, the owner serves it. Negative control:
			// the same lane slot answers the plain key.
			LaneStub lane;
			lane.watched = { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			RegionSide x;
			x.Init(w);
			x.side->ServeEdgeMap();
			x.side->ServeBandMemo();
			const FrameTex& a = w.Frame(kSeqA, Bars::Flat);
			const FrameTex& b = w.Frame(kSeqB, Bars::Flat);
			x.side->Offer(a);
			x.side->Offer(b);
			lane.sentinel = a.half;
			lane.Bind(*x.side->memo);
			const G::ActiveRect r = LetterboxRect();

			const VpSkeleton::AcquireResult c11 = x.side->Get(VpSkeleton::kP11RegionBlockStats, kSeqA, R::P11VariantFor(kW, kH, r));
			Assert::IsTrue(c11.Ok() && c11.source == VpSkeleton::AcquireSource::Memo, L"P11: a crop key is served by the owner");
			Assert::IsTrue(R::P11CropOf(c11) != nullptr && R::P11CropMatches(*R::P11CropOf(c11), r), L"P11: the owner's product for the rect");
			const VpSkeleton::AcquireResult c12 = x.side->Get(VpSkeleton::kP12LightLevel, kSeqA, R::P12VariantFor(kW, kH, r));
			Assert::IsTrue(c12.Ok() && c12.source == VpSkeleton::AcquireSource::Memo, L"P12: a crop key is served by the owner");
			Assert::IsTrue(R::P12CropOf(c12) != nullptr && R::P12CropMatches(*R::P12CropOf(c12), r), L"P12: the owner's product for the rect");
			Assert::AreEqual(0, lane.Total(), L"the lane slot was never asked for a P11 / P12 crop key");
			// Negative control: the plain (default) keys ARE answered by the lane slot.
			const VpSkeleton::ProductId plainIds[] = { VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };
			for (const VpSkeleton::ProductId id : plainIds)
			{
				const VpSkeleton::AcquireResult pr = x.side->Get(id, kSeqA, VK{});
				Assert::IsTrue(pr.Ok() && pr.source == VpSkeleton::AcquireSource::LaneSlot && TexOf(pr) == a.half,
					L"control: the bound lane slot answers the plain key");
				Assert::AreEqual(1, lane.Asks(id), L"control: the lane slot is live for this product");
			}

			// Through the readers on a letterboxed frame: hits, and no P11 / P12 ask reaches the lane slot.
			lane.answer = false;
			lane.asks.clear();
			DebandRun d(w.gpu);
			d.Apply(w, *x.side, Letterboxed(b.luma), kSeqB);
			PulseRun p(w.gpu);
			p.Apply(w, *x.side, b.luma, kSeqB, true);
			Assert::AreEqual(1ull, d.mod.JndHits(), ExtendedRangeGpuProbe::ToWide("P12: " + d.mod.LastJndFallback()).c_str());
			Assert::AreEqual(1ull, d.mod.GrainGuardHits(), ExtendedRangeGpuProbe::ToWide("P10 + P11: " + d.mod.LastGrainGuardFallback()).c_str());
			Assert::AreEqual(1ull, p.mod.P11EnergyHits(), ExtendedRangeGpuProbe::ToWide("pulse P11: " + p.mod.LastP11EnergyFallback()).c_str());
			Assert::AreEqual(0, lane.Total(), L"letterboxed readers: no P11 / P12 ask reached the lane slot");
			// Control: an uncropped frame asks the plain P11 / P12, which the lane slot is asked for first.
			const FrameTex& u = w.Frame(kSeqPad, Bars::Flat);
			x.side->Offer(u);
			DebandRun du(w.gpu);
			du.Apply(w, *x.side, LumaFrame(u.luma), kSeqPad);
			Assert::IsTrue(lane.Total() >= 1, L"control: the uncropped debander asks the lane slot (the count is live)");
		}
	};
}
