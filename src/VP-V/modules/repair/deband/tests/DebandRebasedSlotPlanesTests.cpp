// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CF-D job D red tests, re-based part (p3-audit\cf-d-spec.md "OQ1" = option 1 and "ADDENDUM 1", contract "Red D"; owner 11-29
// OD:1126 "(a) extend P11 to RGB/cropped, delete the private prepass, ceiling 0"; rule 16 one computation per shared unit, no
// silent fallbacks, BTB/WTW preserved). D1: the re-base stage publishes its output planes (the textures it already made, no new
// compute) as ONE ProductCatalog row (GPU form, keyed per plane, stage = StageAfter(scaling.rebase)); D2: the P10 / P10c /
// kBandMemo / P11 / P12 owners serve stage > 0 keys by acquiring it; the debander asks them on re-based planes instead of pausing.
// The re-based frames go through the REAL entrance segment (scaling.rebase then repair.deband, SourceRebase at factor 1/2), so the
// slot planes are the ones the re-base stage published, not a test stand-in.
//   R-D1  a re-based (factor 1/2) YCbCr frame, lane off, production owners: debanded in its banded region with zero private passes
//         (DispatchPassCensus), the slot-plane product acquired, and every grain product computed ONCE per (frame, key) with two
//         readers (the segment's debander, then a second debander on the same re-based picture: no new compute).
//   R-D2  a re-based letterboxed frame measured against the test-side oracle of the 953515e85 private path (GrainModel::DebandSplit
//         on the re-based plane, bars replicated as the private path's rect clamp read them, as R-A3), bound = the deband threshold.
//   R-D3  the same frame: bars byte-exact; BTB / WTW codes carried (a clip is caught: negative control).
//   R-D4  no slot-plane product (its owner not registered): the re-based plane is returned unchanged, the debander says why, the row
//         deband.grain_products_missing is engaged with that reason; with the product registered the next frame is served: released
//         and debanded (negative control of the bit-exact check).
//   D-2   (R9) A's published planes decline once a later entrance run re-uses their slot (fresh read and an earlier spot); A
//         before the re-use, B and another slot's set are served with their own pixels.
//   R-D6  an uncropped stage-0 YCbCr frame (lane off) is bit-identical with and without the D producers registered (after the module
//         ran an RGB frame), asks the stage-0 P10 key, and never acquires the slot planes.
// RED at the job A tip (claude/cfd-deb-blue): the re-based slot planes PAUSE (the production P10 owner serves only the P13 planes:
// "the source plane is not the requested size"), so nothing is debanded and the reasons are non-empty (R-D1, R-D2/3, R-D4 served
// half). RED at 953515e85: the private passes run. D1 names as committed by blue (0339d1401): VpSkeleton::kRebasedPlanes,
// VpRebase::OwnerFills::MakeP38OwnerFill / ClearRebasedPlanes (published by Segment::Rebase for the BindHost host).
#include "pch.h"
#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/tests/support/LightLevelKernelRig.h>
#include <VP-V/tests/support/DispatchPassCensus.h>
#include <VP-V/tests/support/DebandRgbRebasedRig.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/regions/P11CropFill.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>
#include <VP-V/modules/scaling/rebase/SourceRebase.h>
#include <VP-V/segments/EntranceSegment.h>

#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		namespace PC = VpvTestSupport;

		// D1 (blue 0339d1401): kRebasedPlanes (id 38, rebased_planes) and its owner fill, registered under the catalog's owning unit.
		VpSkeleton::ProductId SlotPlanesId() { return VpSkeleton::kRebasedPlanes; }
		VpSkeleton::OwnerFill SlotPlanesOwnerFill() { return VpRebase::OwnerFills::MakeP38OwnerFill(); }

		constexpr double kFactor = 0.5;                              // the re-base factor (both axes): native px -> plane px
		constexpr double kFieldScale = 1.0 / kFactor;                // native px per re-based plane px
		constexpr int kNW = 2 * kW, kNH = 2 * kH, kNBar = 2 * kBar;  // the native picture behind a kW x kH re-based plane
		constexpr uint64_t kSeqR1 = 8101u, kSeqR2 = 8102u, kSeqR3 = 8103u;
		const char* const kGrainRow = "deband.grain_products_missing";

		const VpSkeleton::ProductId kGrainProducts[] = { VpSkeleton::kP10GrainSplit, VpSkeleton::kP10cGrainSplitChroma, VpSkeleton::kBandMemo,
			VpSkeleton::kP11RegionBlockStats, VpSkeleton::kP12LightLevel };

		uint64_t Computed(Side& s, VpSkeleton::ProductId id) { return s.memo->CountersOf(id).Computed(); }

		uint64_t Asked(Side& s, VpSkeleton::ProductId id)
		{
			const VpSkeleton::AcquireCounters c = s.memo->CountersOf(id);
			return c.ownerFillCalls + c.reusedMemo + c.reusedLane;
		}

		// ---- the native picture --------------------------------------------------------------------------------------------

		// Native luma codes (kNW x kNH): stairs of 4 codes every 32 native px (16 re-based px), grain sigma 2, a +-6 checker on the right
		// half; `bars` = 2 kBar native rows of code kBtbCode top and bottom (kBar rows of the re-based plane); `patches` = a BTB and a WTW
		// patch at twice the re-based layout's (LayoutFor(kBar, true)) position.
		std::vector<int> NativeLuma(unsigned seed, bool bars, bool patches)
		{
			const PicLayout l = LayoutFor(bars ? kBar : 0, patches);
			std::mt19937 rng(seed);
			std::normal_distribution<double> grain(0.0, 2.0);
			std::vector<int> c(static_cast<size_t>(kNW) * kNH, kBtbCode);
			for (int y = 2 * l.bar; y < kNH - 2 * l.bar; ++y)
				for (int x = 0; x < kNW; ++x)
				{
					const double texture = x >= kNW / 2 ? (((x / 6 + y / 6) % 2) ? 6.0 : -6.0) : 0.0;
					double v = 300.0 + 4.0 * (x / 32) + texture;
					if (InBtbPatch(l, x / 2, y / 2))
						v = kBtbCode;
					else if (InWtwPatch(l, x / 2, y / 2))
						v = kWtwCode;
					c[static_cast<size_t>(y) * kNW + x] = (std::max)(4, (std::min)(1019, static_cast<int>(std::lround(v + grain(rng)))));
				}
			return c;
		}

		// A semi-planar rg16 CbCr plane (cw x ch): Cb rising / Cr falling stairs of 4 codes every 16 px, grain sigma 2. The native
		// 4:2:0 chroma is kNW / 2 x kNH / 2.
		pl_tex ChromaPlane(World& w, unsigned seed, int cw, int ch)
		{
			std::mt19937 rng(seed);
			std::normal_distribution<double> grain(0.0, 2.0);
			std::vector<uint16_t> raw(static_cast<size_t>(cw) * ch * 2u);
			for (int y = 0; y < ch; ++y)
				for (int x = 0; x < cw; ++x)
				{
					const size_t i = (static_cast<size_t>(y) * cw + x) * 2u;
					const int cb = static_cast<int>(std::lround(480.0 + 4.0 * (x / 16) + grain(rng)));
					const int cr = static_cast<int>(std::lround(560.0 - 4.0 * (x / 16) + grain(rng)));
					raw[i] = static_cast<uint16_t>((std::max)(0, (std::min)(1023, cb)) << 6);
					raw[i + 1] = static_cast<uint16_t>((std::max)(0, (std::min)(1023, cr)) << 6);
				}
			pl_tex_params p{};
			p.w = cw;
			p.h = ch;
			p.format = pl_find_named_fmt(w.gpu, "rg16");
			p.sampleable = true;
			p.blit_src = true;
			p.initial_data = raw.data();
			pl_tex t = pl_tex_create(w.gpu, &p);
			Assert::IsNotNull(t, L"rg16 chroma upload");
			return t;
		}

		pl_frame NativeFrame(pl_tex luma, pl_tex chroma, bool letterbox)
		{
			pl_frame f = LumaFrame(luma);
			if (chroma != nullptr)
			{
				f.num_planes = 2;
				f.planes[1].texture = chroma;
				f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				pl_frame_set_chroma_location(&f, PL_CHROMA_CENTER);
			}
			if (letterbox)
				f.crop = { 0.0f, static_cast<float>(kNBar), static_cast<float>(kNW), static_cast<float>(kNH - kNBar) };
			return f;
		}

		// ---- the entrance segment ------------------------------------------------------------------------------------------

		// The skeleton demand entry MemoForHost reaches (the pattern of DebandExtraProductsTests / RebaseOwnerFillsTests).
		struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
		{
			const void* targetHost = nullptr;
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
			const char* Name() const override { return "test.cfd_red_d_memo"; }
			void* Query(const char* id) override
			{
				return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
					? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
			}
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
			{
				Vpv::Skeleton::FrameMemo fm;
				if (h == targetHost && memo)
				{
					fm.memo = memo;
					fm.host = h;
					fm.seq = seq;
				}
				return fm;
			}
		};

		// Records every fallback call the segment makes (id, text, engaged).
		class RecordingHost final : public EntranceSegment::Host
		{
		public:
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			struct Call
			{
				std::string id, text;
				bool engaged = false;
			};
			std::vector<Call> calls;
			RecordingHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
			pl_gpu Gpu() const override { return gpu; }
			pl_dispatch Dispatch() override { return dispatch; }
			void EngageFallback(const std::string& id, const std::string& text) override { calls.push_back({ id, text, true }); }
			void ReleaseFallback(const std::string& id) override { calls.push_back({ id, std::string(), false }); }
			bool FieldAhead(uint64_t, uint64_t, std::string& why) override
			{
				why = "not estimated (test)";
				return false;
			}
			Field FieldOf(uint64_t) const override { return Field(); }
			NextUpload Next() const override { return NextUpload(); }
			const Call* Last(const std::string& id) const
			{
				for (size_t i = calls.size(); i > 0; --i)
					if (calls[i - 1].id == id)
						return &calls[i - 1];
				return nullptr;
			}
		};

		// One side's memo behind the hub (MemoForHost), the segment's bindings (scaling.rebase + repair.deband on, factor 1/2) and the
		// debander parameters the host would hand the stage for a re-based plane (fieldScale 2; radiusScale 1, as the CF-D red tests).
		struct RebaseRig
		{
			Side& s;
			LiveMemoDemand* demand = nullptr;
			PipelineSlots::Registry slots;
			bool entranceOnce = true;
			double factor = kFactor, factorX = kFactor, fromFactor = 1.0, fromFactorX = 1.0, threshold = DebandRun::Threshold();
			VpDebander::Params debandParams;
			DetailPulse::Params pulseParams;
			TextureRestore::Params restoreParams;
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;

			explicit RebaseRig(Side& side) : s(side)
			{
				demand = new LiveMemoDemand();
				demand->targetHost = &s.hostTag;
				demand->memo = std::shared_ptr<VpSkeleton::SkeletonMemo>(s.memo.get(), [](VpSkeleton::SkeletonMemo*) {});
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(demand));
				for (const PipelineSlots::Id id : { PipelineSlots::Id::ScalingRebase, PipelineSlots::Id::RepairDeband })
				{
					slots.SetComponent(id, true);
					slots.SetEnabled(id, true);
				}
				debandParams = DebandParamsD(s.memo.get(), 0u, kFieldScale);
				debandParams.fieldScaleX = kFieldScale;
			}
			~RebaseRig()
			{
				VpRebase::OwnerFills::ClearRebasedPlanes(&s.hostTag);
				Vpv::Hub::ForgetCurrentFrame(&s.hostTag);
				Vpv::Hub::ResetThisThreadFrameForTesting();
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
			RebaseRig(const RebaseRig&) = delete;
			RebaseRig& operator=(const RebaseRig&) = delete;

			EntranceSegment::Bindings Bind(SourceRebase::Module& rebase, VpDebander::Module& debander)
			{
				EntranceSegment::Bindings b{};
				b.sourceRebase = &rebase;
				b.debander = &debander;
				b.slots = &slots;
				b.entranceOnceSetting = &entranceOnce;
				b.rebaseFactor = &factor;
				b.rebaseFactorX = &factorX;
				b.rebaseFromFactor = &fromFactor;
				b.rebaseFromFactorX = &fromFactorX;
				b.debandThreshold = &threshold;
				b.vpDebandParams = &debandParams;
				b.detailPulseParams = &pulseParams;
				b.textureRestoreParams = &restoreParams;
				b.detailPulseRuns = &pulseRuns;
				b.textureRestoreRuns = &restoreRuns;
				b.detailPulseInactive = &pulseInactive;
				b.textureRestoreInactive = &restoreInactive;
				b.detailPulseAheadSequence = &pulseAhead;
				return b;
			}

			// The render frame of `seq` (the hub's current frame on this side's host), its P13 offer, and the debander's sequence.
			void BeginFrame(uint64_t seq, const pl_frame& native)
			{
				RendererExtension::FrameContext fc{};
				fc.host = &s.hostTag;
				fc.phase = RendererExtension::FramePhase::Entrance;
				fc.seq = static_cast<int64_t>(seq);
				fc.nextSeq = static_cast<int64_t>(seq + 1u);
				Vpv::Hub::RecordCurrentFrame(fc);
				Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&s.hostTag, seq, 0, native), L"P13 offer of the native frame");
				debandParams.sequence = seq;
			}
		};

		// The production owners of a lane-OFF memo for a native kNW x kNH source (as R-A1, sized for it): P10 + P10c, kBandMemo,
		// kEdgeMap, P11, P12 (P12 declines without the light-level kernel: the JND is not this file's subject). `slotPlanes` = D1 too.
		void ServeOwners(Side& s, bool slotPlanes)
		{
			Assert::IsTrue(s.p10.Register(*s.memo, kNW, kNH) == Reg::Registered, L"P10 registered");
			Assert::IsTrue(s.p10.RegisterChroma(*s.memo, kNW / 2, kNH / 2) == Reg::Registered, L"P10c registered");
			VpSkeleton::Dims d;
			d.width = kNW;
			d.height = kNH;
			s.Register(VpSkeleton::kBandMemo, GB::kBandMemoUnit, GB::MakeBandMemoOwnerFill(GB::BandMemoReserveBytes(d), s.band));
			s.Register(VpSkeleton::kEdgeMap, R::kEdgeMapUnit, R::MakeEdgeMapOwnerFill(R::EdgeMapFillReserveBytes(d)));
			s.Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
			s.Register(VpSkeleton::kP12LightLevel, R::kP12CropUnit, R::MakeP12CropOwnerFill());
			if (slotPlanes)
				s.Register(SlotPlanesId(), VpSkeleton::SkeletonMemo::OwnerUnitOf(SlotPlanesId()), SlotPlanesOwnerFill());
		}

		// The re-based picture the segment's re-base stage makes of `native` (the same module, factor and slot: deterministic), for the
		// oracle, the bar / BTB / WTW checks and the second reader.
		struct RebasedRef
		{
			SourceRebase::Module mod;
			pl_frame frame{};
			std::vector<double> luma;
		};

		void MakeRebasedRef(World& w, const pl_frame& native, RebasedRef& ref)
		{
			Assert::IsTrue(ref.mod.Apply(w.gpu, w.dispatch, native, kFactor, kFactor, ref.frame, 0),
				ExtendedRangeGpuProbe::ToWide("test-side re-base: " + ref.mod.LastError()).c_str());
			Assert::IsTrue(ref.frame.planes[0].texture->params.w == kW && ref.frame.planes[0].texture->params.h == kH,
				L"setup: the re-based luma is kW x kH");
			ref.luma = ChannelCodes(w, ref.frame.planes[0].texture, 0);
		}

		const EntranceSegment::OwnedEntrance* RunSegment(EntranceSegment::Segment& segment, const pl_frame& native, uint64_t seq)
		{
			pl_frame image = native;
			const EntranceSegment::OwnedEntrance* owned = segment.ProcessedA(native, seq, seq + 1u, &image);
			Assert::IsNotNull(owned, L"the entrance segment processed the frame");
			return owned;
		}
	}

	TEST_CLASS(DebandRebasedSlotPlanesTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedFrameIsDebandedFromThePublishedSlotPlanesWithNoPrivatePassAndOneComputePerKey)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedFrameIsDebandedFromThePublishedSlotPlanesWithNoPrivatePassAndOneComputePerKey)
		{
			// R-D1 (re-based). Native 512 x 256 YCbCr 4:2:0, uncropped; the segment re-bases it to 256 x 128 and debands it.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			ServeOwners(s, true);
			RebaseRig rig(s);
			pl_tex luma = w.Upload(ToRaw(NativeLuma(911u, false, false)), kNW, kNH);
			pl_tex chroma = ChromaPlane(w, 912u, kNW / 2, kNH / 2);
			const pl_frame native = NativeFrame(luma, chroma, false);
			rig.BeginFrame(kSeqR1, native);
			RebasedRef ref;
			MakeRebasedRef(w, native, ref);

			SourceRebase::Module rebase;
			VpDebander::Module debander;
			RecordingHost host(w.gpu, w.dispatch);
			EntranceSegment::Segment segment(host, rig.Bind(rebase, debander));
			segment.BindHost(&s.hostTag);
			const EntranceSegment::OwnedEntrance* owned = nullptr;
			{
				PC::PassCensus census(w.dispatch);
				owned = RunSegment(segment, native, kSeqR1);
				Assert::AreEqual(0, census.PrivateSplitPasses(),
					ExtendedRangeGpuProbe::ToWide("no private low band / contour tensor pass: " + census.Joined()).c_str());
				Assert::IsTrue(census.MainSplitPasses() >= 1,
					ExtendedRangeGpuProbe::ToWide("the re-based planes went through the grain-split pass (a paused plane runs none): "
						+ census.Joined()).c_str());
			}
			Assert::IsTrue(debander.LastGrainGuardFallback().empty() && debander.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("the re-based planes read the shared products: " + ReasonsOf(debander)).c_str());
			Assert::IsFalse(owned->identity, L"the re-based frame was processed (not passed through)");
			const std::vector<double> out = ChannelCodes(w, owned->frame.planes[0].texture, 0);
			Assert::IsTrue(ChangesIn(out, ref.luma, kW, 0, kW / 2, 0, kH) > 0, L"the re-based luma is debanded in its banded region");
			Assert::IsTrue(Asked(s, SlotPlanesId()) >= 1u, L"the owners acquired the re-base stage's published slot planes");
			Assert::IsTrue(Computed(s, VpSkeleton::kP10GrainSplit) + Computed(s, VpSkeleton::kP10cGrainSplitChroma) >= 1u,
				L"the re-based planes' grain split was computed by the owners (from the slot planes)");

			// The second reader: a debander on the same re-based picture (the test-side re-base), the same frame and memo.
			uint64_t before[5] = {};
			for (size_t i = 0; i < 5; ++i)
				before[i] = Computed(s, kGrainProducts[i]);
			const VpSkeleton::AcquireCounters p10Before = s.memo->CountersOf(VpSkeleton::kP10GrainSplit);
			VpDebander::Module second;
			pl_frame secondOut{};
			Assert::IsTrue(second.Apply(w.gpu, w.dispatch, ref.frame, rig.debandParams, secondOut),
				ExtendedRangeGpuProbe::ToWide("second reader: " + second.LastError()).c_str());
			Assert::IsTrue(second.LastGrainGuardFallback().empty(), ExtendedRangeGpuProbe::ToWide("second reader: " + ReasonsOf(second)).c_str());
			const VpSkeleton::AcquireCounters p10After = s.memo->CountersOf(VpSkeleton::kP10GrainSplit);
			Assert::IsTrue(p10After.reusedMemo > p10Before.reusedMemo, L"the second reader was served the first P10 computation");
			for (size_t i = 0; i < 5; ++i)
				Assert::AreEqual(before[i], Computed(s, kGrainProducts[i]),
					ExtendedRangeGpuProbe::ToWide("product " + std::to_string(kGrainProducts[i]) + ": one compute per (frame, key)").c_str());
			segment.ReleaseDevice(w.gpu);
			debander.Release(w.gpu);
			second.Release(w.gpu);
			rebase.Release(w.gpu);
			ref.mod.Release(w.gpu);
			pl_tex_destroy(w.gpu, &luma);
			pl_tex_destroy(w.gpu, &chroma);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedLetterboxIsMeasuredAgainstThePrivatePathKeepsTheBarsAndCarriesBtbWtw)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedLetterboxIsMeasuredAgainstThePrivatePathKeepsTheBarsAndCarriesBtbWtw)
		{
			// R-D2 + R-D3 (re-based). Native letterbox (2 kBar bar rows, code kBtbCode) with a BTB and a WTW patch, luma only.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			ServeOwners(s, true);
			RebaseRig rig(s);
			pl_tex luma = w.Upload(ToRaw(NativeLuma(921u, true, true)), kNW, kNH);
			const pl_frame native = NativeFrame(luma, nullptr, true);
			rig.BeginFrame(kSeqR1, native);
			RebasedRef ref;
			MakeRebasedRef(w, native, ref);

			SourceRebase::Module rebase;
			VpDebander::Module debander;
			RecordingHost host(w.gpu, w.dispatch);
			EntranceSegment::Segment segment(host, rig.Bind(rebase, debander));
			segment.BindHost(&s.hostTag);
			const EntranceSegment::OwnedEntrance* owned = nullptr;
			{
				PC::PassCensus census(w.dispatch);
				owned = RunSegment(segment, native, kSeqR1);
				Assert::AreEqual(0, census.PrivateSplitPasses(), ExtendedRangeGpuProbe::ToWide("no private pass: " + census.Joined()).c_str());
			}
			Assert::IsTrue(debander.LastGrainGuardFallback().empty() && debander.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("the letterboxed re-based plane read the shared crop products: " + ReasonsOf(debander)).c_str());
			const std::vector<double> out = ChannelCodes(w, owned->frame.planes[0].texture, 0);
			const PicLayout l = LayoutFor(kBar, true);
			const double thr = DebandRun::Threshold();

			// R-D3: bars byte-exact (against the re-based plane the stage debanded), the picture really changed, BTB / WTW carried.
			Assert::AreEqual(0, ChangesIn(out, ref.luma, kW, 0, kW, 0, kBar) + ChangesIn(out, ref.luma, kW, 0, kW, kH - kBar, kH),
				L"bars byte-exact");
			Assert::IsTrue(ChangesIn(out, ref.luma, kW, 0, kW / 2, l.bandY0, l.bandY1) > 0,
				L"control: the picture was debanded (the bar check is not of an untouched plane)");
			std::string why;
			Assert::IsTrue(BtbWtwKept(out, ref.luma, kW, kBar, kH - kBar, thr, why),
				(L"BTB / WTW carried: " + ExtendedRangeGpuProbe::ToWide(why)).c_str());
			std::string clipWhy;
			Assert::IsFalse(BtbWtwKept(ClampedToNominal(ref.luma), ref.luma, kW, kBar, kH - kBar, thr, clipWhy),
				(L"control: a clip to the nominal range is caught: " + ExtendedRangeGpuProbe::ToWide(clipWhy)).c_str());

			// R-D2: the private path of 953515e85 clamped every tap to the rect; the oracle reads the re-based plane with its bars replaced
			// by the nearest picture row (what clamp-replicate at the rect edge reads), measured inside the rect only (as R-A3).
			GrainModel::Image img = ImageOfCodes(ref.luma, kW, kH);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW && IsBar(y, kBar, kH); ++x)
					img.at(x, y) = ref.luma[static_cast<size_t>(y < kBar ? kBar : kH - kBar - 1) * kW + x];
			const GrainModel::Image oracle = GrainModel::DebandSplit(img, thr, 16.0, SplitScale953(1.0, kH));
			MeasureVsPrivatePath(out, oracle, kW, kBar, kH - kBar, thr, "re-based letterbox (factor 1/2, published slot planes)");
			segment.ReleaseDevice(w.gpu);
			debander.Release(w.gpu);
			rebase.Release(w.gpu);
			ref.mod.Release(w.gpu);
			pl_tex_destroy(w.gpu, &luma);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(WithoutTheSlotPlaneProductTheRebasedPlanePausesVisiblyAndTheNextServedFrameReleasesIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(WithoutTheSlotPlaneProductTheRebasedPlanePausesVisiblyAndTheNextServedFrameReleasesIt)
		{
			// R-D4. Luma-only frames (every plane of the served frame must be served for the row to release). Frame 1: the slot-plane
			// owner is not registered (the product is absent). Frame 2: registered.
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			ServeOwners(s, false);
			RebaseRig rig(s);
			pl_tex luma1 = w.Upload(ToRaw(NativeLuma(931u, false, false)), kNW, kNH);
			pl_tex luma2 = w.Upload(ToRaw(NativeLuma(932u, false, false)), kNW, kNH);
			const pl_frame native1 = NativeFrame(luma1, nullptr, false);
			const pl_frame native2 = NativeFrame(luma2, nullptr, false);

			SourceRebase::Module rebase;
			VpDebander::Module debander;
			RecordingHost host(w.gpu, w.dispatch);
			EntranceSegment::Segment segment(host, rig.Bind(rebase, debander));
			segment.BindHost(&s.hostTag);

			rig.BeginFrame(kSeqR1, native1);
			RebasedRef ref1;
			MakeRebasedRef(w, native1, ref1);
			const EntranceSegment::OwnedEntrance* owned1 = nullptr;
			{
				PC::PassCensus census(w.dispatch);
				owned1 = RunSegment(segment, native1, kSeqR1);
				Assert::AreEqual(0, census.PrivateSplitPasses(), L"the absent product is not replaced by a private pass");
			}
			Assert::AreEqual(0, ChangesIn(ChannelCodes(w, owned1->frame.planes[0].texture, 0), ref1.luma, kW, 0, kW, 0, kH),
				L"the paused re-based plane is the re-base output, bit for bit (never debanded without the shared grain split)");
			const std::string why = !debander.LastGrainGuardFallback().empty() ? debander.LastGrainGuardFallback() : debander.LastBandMemoFallback();
			Assert::IsFalse(why.empty(), L"the debander says why the plane was paused");
			Logger::WriteMessage(("CF-D R-D4 slot planes absent: " + ReasonsOf(debander)).c_str());
			const RecordingHost::Call* engaged = host.Last(kGrainRow);
			Assert::IsNotNull(engaged, L"the catalog row deband.grain_products_missing was synced");
			Assert::IsTrue(engaged->engaged, L"engaged on the paused frame");
			Assert::IsTrue(!engaged->text.empty() && engaged->text.find(why) != std::string::npos,
				ExtendedRangeGpuProbe::ToWide("its text names the debander's reason: " + engaged->text + " / " + why).c_str());

			// The product appears: the next frame is served, released and debanded (negative control of the bit-exact check above).
			s.Register(SlotPlanesId(), VpSkeleton::SkeletonMemo::OwnerUnitOf(SlotPlanesId()), SlotPlanesOwnerFill());
			rig.BeginFrame(kSeqR2, native2);
			RebasedRef ref2;
			MakeRebasedRef(w, native2, ref2);
			const EntranceSegment::OwnedEntrance* owned2 = RunSegment(segment, native2, kSeqR2);
			Assert::IsTrue(debander.LastGrainGuardFallback().empty() && debander.LastBandMemoFallback().empty(),
				ExtendedRangeGpuProbe::ToWide("served: " + ReasonsOf(debander)).c_str());
			Assert::IsTrue(ChangesIn(ChannelCodes(w, owned2->frame.planes[0].texture, 0), ref2.luma, kW, 0, kW / 2, 0, kH) > 0,
				L"control: the served re-based frame is debanded");
			const RecordingHost::Call* released = host.Last(kGrainRow);
			Assert::IsNotNull(released, L"the row was synced on the served frame");
			Assert::IsFalse(released->engaged, L"released on the next served frame");
			segment.ReleaseDevice(w.gpu);
			debander.Release(w.gpu);
			rebase.Release(w.gpu);
			ref1.mod.Release(w.gpu);
			ref2.mod.Release(w.gpu);
			pl_tex_destroy(w.gpu, &luma1);
			pl_tex_destroy(w.gpu, &luma2);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(StageZeroYuvFrameIsBitIdenticalWithTheDProducersAndNeverAsksTheSlotPlanes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StageZeroYuvFrameIsBitIdenticalWithTheDProducersAndNeverAsksTheSlotPlanes)
		{
			// R-D6. Side J = job A's owners (lane off); side D = the same plus the slot-plane product. On D the module first debands an
			// RGB frame (the D3 path), then the uncropped stage-0 YCbCr frame; a fresh module debands that frame on J. Guard: it holds at
			// the job A tip by construction; it fails when D moves stage-0 planes onto other products or keys (or leaves state behind).
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& sideJ = w.AddSide();
			Side& sideD = w.AddSide();
			for (Side* s : { &sideJ, &sideD })
			{
				s->ServeP10();
				Assert::IsTrue(s->p10.RegisterChroma(*s->memo, kW / 2, kH / 2) == Reg::Registered, L"P10c registered");
				s->ServeHalfLuma();
				s->ServeBandMemo();
				s->ServeEdgeMap();
				s->Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
			}
			sideD.Register(SlotPlanesId(), VpSkeleton::SkeletonMemo::OwnerUnitOf(SlotPlanesId()), SlotPlanesOwnerFill());
			const FrameTex& a = w.Frame(kSeqR1, Bars::Flat);
			pl_tex chroma = ChromaPlane(w, 941u, kW / 2, kH / 2);   // 4:2:0 CbCr of the kW x kH luma
			const pl_frame yuv = NativeFrame(a.luma, chroma, false);
			for (Side* s : { &sideJ, &sideD })
			{
				Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&s->hostTag, kSeqR1, 0, yuv), L"P13 offer");
				s->halves.emplace_back(kSeqR1, a.half);
			}
			const RgbPic rgbPic = MakeRgbPic(942u, false, LayoutFor(0, false));
			pl_tex rgbTex = UploadRgb(w, rgbPic);
			const pl_frame rgb = RgbFrame(rgbTex, pl_color_space_bt709);
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&sideD.hostTag, kSeqR3, 0, rgb), L"P13 offer of the RGB frame");

			VpDebander::Module onD;
			pl_frame rgbOut{};
			Assert::IsTrue(onD.Apply(w.gpu, w.dispatch, rgb, DebandParamsD(sideD.memo.get(), kSeqR3), rgbOut),
				ExtendedRangeGpuProbe::ToWide("RGB frame: " + onD.LastError()).c_str());
			const uint64_t slotAsksBefore = Asked(sideD, SlotPlanesId());
			pl_frame outD{};
			Assert::IsTrue(onD.Apply(w.gpu, w.dispatch, yuv, DebandParamsD(sideD.memo.get(), kSeqR1), outD),
				ExtendedRangeGpuProbe::ToWide("stage-0 frame on D: " + onD.LastError()).c_str());
			Assert::AreEqual(slotAsksBefore, Asked(sideD, SlotPlanesId()), L"a stage-0 frame never acquires the slot planes");
			const uint64_t p10Fills = sideD.Fills(VpSkeleton::kP10GrainSplit);
			Assert::IsTrue(sideD.Get(VpSkeleton::kP10GrainSplit, kSeqR1, G::VariantFor(kW, kH, SplitScale953(1.0, kH), 10)).Ok(),
				L"the stage-0 P10 key is served");
			Assert::AreEqual(p10Fills, sideD.Fills(VpSkeleton::kP10GrainSplit), L"the debander asked the stage-0 P10 key (reused, no new fill)");

			VpDebander::Module onJ;
			pl_frame outJ{};
			Assert::IsTrue(onJ.Apply(w.gpu, w.dispatch, yuv, DebandParamsD(sideJ.memo.get(), kSeqR1), outJ),
				ExtendedRangeGpuProbe::ToWide("stage-0 frame on J: " + onJ.LastError()).c_str());
			Assert::IsTrue(onJ.LastGrainGuardFallback().empty(), ExtendedRangeGpuProbe::ToWide("job A's set serves the frame: " + ReasonsOf(onJ)).c_str());
			for (int plane = 0; plane < 2; ++plane)
				Assert::IsTrue(TexelsRgba(w, outD.planes[plane].texture) == TexelsRgba(w, outJ.planes[plane].texture),
					(L"plane " + std::to_wstring(plane) + L": bit-identical with and without the D producers").c_str());
			Assert::IsTrue(ChangesIn(ChannelCodes(w, outJ.planes[0].texture, 0), a.codes, kW, 0, kW, kBar, kH - kBar) > 0,
				L"control: the frame was debanded (the identity is not of two untouched planes)");
			onD.Release(w.gpu);
			onJ.Release(w.gpu);
			pl_tex_destroy(w.gpu, &chroma);
			pl_tex_destroy(w.gpu, &rgbTex);
		}
		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedPlanesOfAFrameDeclineOnceALaterEntranceRunReusesTheirSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedPlanesOfAFrameDeclineOnceALaterEntranceRunReusesTheirSlot)
		{
			// D-2 (R9 MEDIUM, blue df3313b8e). The real entrance segment re-bases A into slot 0 and publishes it; a later entrance run in
			// the same render frame (B) re-bases into the same slot, overwriting the textures A's published set points at. After it:
			//   - a fresh read of kRebasedPlanes(A) DECLINES with "rebased planes: the slot was re-used by a later entrance run" (never B's
			//     pixels, never freed ones);
			//   - a grain owner that reaches A's planes through a spot acquired EARLIER in the render frame declines too (AcquireSourceSet:
			//     "no re-based plane for the frame (rebased planes: the slot was re-used by a later entrance run)").
			// Negative controls: A read before B's run is served with A's re-based pixels; B (the slot's current run) is served with B's;
			// a set published from another slot (1) is unaffected by the slot-0 re-use.
			const std::string kStale = "rebased planes: the slot was re-used by a later entrance run";
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			Side& s = w.AddSide();
			ServeOwners(s, true);
			RebaseRig rig(s);
			// Readers on the same host with their own memos (no spot of the segment's memo is reused): one before B's run, one after.
			Side& before = w.AddSide();
			Side& after = w.AddSide();
			for (Side* probe : { &before, &after })
			{
				probe->memo->SetHost(&s.hostTag);
				probe->Register(SlotPlanesId(), VpSkeleton::SkeletonMemo::OwnerUnitOf(SlotPlanesId()), SlotPlanesOwnerFill());
			}
			pl_tex lumaA = w.Upload(ToRaw(NativeLuma(951u, false, false)), kNW, kNH);
			pl_tex lumaB = w.Upload(ToRaw(NativeLuma(952u, false, false)), kNW, kNH);
			pl_tex lumaC = w.Upload(ToRaw(NativeLuma(953u, false, false)), kNW, kNH);
			const pl_frame nativeA = NativeFrame(lumaA, nullptr, false);
			const pl_frame nativeB = NativeFrame(lumaB, nullptr, false);
			const pl_frame nativeC = NativeFrame(lumaC, nullptr, false);
			RebasedRef refA, refB, refC;
			MakeRebasedRef(w, nativeA, refA);
			MakeRebasedRef(w, nativeB, refB);
			MakeRebasedRef(w, nativeC, refC);
			Assert::IsTrue(ChangesIn(refA.luma, refB.luma, kW, 0, kW, 0, kH) > 0, L"setup: A and B re-base to different pixels");
			const VK planeKey = VpRebase::OwnerFills::RebasedPlaneKey(1, kW, kH);

			SourceRebase::Module rebase;
			VpDebander::Module debander;
			RecordingHost host(w.gpu, w.dispatch);
			EntranceSegment::Segment segment(host, rig.Bind(rebase, debander));
			segment.BindHost(&s.hostTag);
			rig.BeginFrame(kSeqR1, nativeA);
			RunSegment(segment, nativeA, kSeqR1);

			// Negative control: A before the re-use is served, and it is A's re-based picture.
			const VpSkeleton::AcquireResult aBefore = before.Get(SlotPlanesId(), kSeqR1, planeKey);
			Assert::IsTrue(aBefore.Ok(), ExtendedRangeGpuProbe::ToWide("A before B's run: " + before.memo->LastCause(SlotPlanesId())).c_str());
			Assert::AreEqual(0, ChangesIn(ChannelCodes(w, TexOf(aBefore), 0), refA.luma, kW, 0, kW, 0, kH), L"A before: A's re-based pixels");

			// A set of another slot (1), published as the segment publishes A's own planes from slot 1.
			const uint64_t kSeqC = kSeqR3;
			VpRebase::OwnerFills::NoteRebaseApply(&s.hostTag, 1);
			VpRebase::OwnerFills::PublishRebasedPlanes(&s.hostTag, kSeqC, refC.frame, 1, 0u);

			// The later entrance run: B through the same segment, slot 0 re-based again.
			rig.BeginFrame(kSeqR2, nativeB);
			RunSegment(segment, nativeB, kSeqR2);

			const VpSkeleton::AcquireResult aAfter = after.Get(SlotPlanesId(), kSeqR1, planeKey);
			const std::string aCause = after.memo->LastCause(SlotPlanesId());
			Logger::WriteMessage(("CF-D D-2 A after B: " + aCause).c_str());
			Assert::IsFalse(aAfter.Ok(), L"A after B's run in the same slot: declined (its textures now hold B)");
			Assert::IsTrue(aCause.find(kStale) != std::string::npos, ExtendedRangeGpuProbe::ToWide("the decline says why: " + aCause).c_str());

			// A grain owner reaching A's planes through the segment memo's EARLIER spot (a new P10 key of A at the re-based stage).
			const VpSkeleton::AcquireResult p10A = s.Get(VpSkeleton::kP10GrainSplit, kSeqR1,
				G::VariantFor(kW, kH, 2.0, 10, G::ActiveRect{}, VpRebase::OwnerFills::RebasedStage()));
			const std::string p10Cause = s.memo->LastCause(VpSkeleton::kP10GrainSplit);
			Logger::WriteMessage(("CF-D D-2 P10 of A via the earlier spot: " + p10Cause).c_str());
			Assert::IsFalse(p10A.Ok(), L"a grain owner never computes from A's re-used slot");
			Assert::IsTrue(p10Cause.find(kStale) != std::string::npos, ExtendedRangeGpuProbe::ToWide("the owner says why: " + p10Cause).c_str());

			// Controls: B (the slot's current run) is served with B's pixels; slot 1's set is unaffected by the slot-0 re-use.
			const VpSkeleton::AcquireResult bAfter = after.Get(SlotPlanesId(), kSeqR2, planeKey);
			Assert::IsTrue(bAfter.Ok(), ExtendedRangeGpuProbe::ToWide("B is served: " + after.memo->LastCause(SlotPlanesId())).c_str());
			Assert::AreEqual(0, ChangesIn(ChannelCodes(w, TexOf(bAfter), 0), refB.luma, kW, 0, kW, 0, kH), L"B: B's re-based pixels");
			const VpSkeleton::AcquireResult cAfter = after.Get(SlotPlanesId(), kSeqC, planeKey);
			Assert::IsTrue(cAfter.Ok(), ExtendedRangeGpuProbe::ToWide("slot 1 unaffected: " + after.memo->LastCause(SlotPlanesId())).c_str());
			Assert::AreEqual(0, ChangesIn(ChannelCodes(w, TexOf(cAfter), 0), refC.luma, kW, 0, kW, 0, kH), L"slot 1: C's pixels");
			segment.ReleaseDevice(w.gpu);
			debander.Release(w.gpu);
			rebase.Release(w.gpu);
			for (RebasedRef* r : { &refA, &refB, &refC })
				r->mod.Release(w.gpu);
			for (pl_tex* t : { &lumaA, &lumaB, &lumaC })
				pl_tex_destroy(w.gpu, t);
		}

		// CF-1132 #2: kSlotCrossfade with fieldScale = 2.0 on a native stage-0 texture (no published
		// rebased plane for that seq) uses stage 0 (debands cleanly) AND a non-main crossfade slot
		// never overwrites main's lastGrainProductsMissing or last*Fallback status. Negative control:
		// running the exact same bare-memo call on main slot 0 populates those main status fields.
		BEGIN_TEST_METHOD_ATTRIBUTE(CrossfadeSlotFieldScaleOnNativeStageZeroPreservesMainStatus)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CrossfadeSlotFieldScaleOnNativeStageZeroPreservesMainStatus)
		{
			World w;
			Assert::IsTrue(w.Create(), L"WARP device");
			LightRig light(w);
			Side& full = w.AddSide();
			full.ServeP10();
			full.ServeHalfLuma();
			full.ServeBandMemo();
			full.ServeEdgeMap();
			full.Register(VpSkeleton::kP11RegionBlockStats, R::kP11CropUnit, R::MakeP11CropOwnerFill());
			full.Register(VpSkeleton::kP12LightLevel, R::kP12CropUnit, R::MakeP12CropOwnerFill());

			Side& bare = w.AddSide();

			const uint64_t kSeqMain = 8401u;
			const uint64_t kSeqCross = 8402u;
			const FrameTex& fMain = w.Frame(kSeqMain, Bars::Flat);
			const FrameTex& fCross = w.Frame(kSeqCross, Bars::Flat);
			const pl_frame mainImg = LumaFrame(fMain.luma);
			const pl_frame crossImg = LumaFrame(fCross.luma);
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&full.hostTag, kSeqMain, 0, mainImg));
			full.halves.emplace_back(kSeqMain, fMain.half);
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&full.hostTag, kSeqCross, 0, crossImg));
			full.halves.emplace_back(kSeqCross, fCross.half);
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&bare.hostTag, kSeqCross, 0, crossImg));

			Assert::IsFalse(VpRebase::OwnerFills::HasPublishedRebasedPlane(kSeqCross, 0, fCross.luma, kW, kH),
				L"setup: kSeqCross has no published rebased plane");

			VpDebander::Module deb;
			struct DebGuard
			{
				pl_gpu g;
				VpDebander::Module& m;
				DebGuard(pl_gpu gpu, VpDebander::Module& mod) : g(gpu), m(mod) {}
				~DebGuard() { m.Release(g); }
			} debGuard(w.gpu, deb);

			// 1. Main frame (slot 0) on full memo succeeds cleanly with empty fallback/missing status.
			pl_frame mainOut{};
			Assert::IsTrue(deb.Apply(w.gpu, w.dispatch, mainImg, DebandParamsD(full.memo.get(), kSeqMain), mainOut, 0),
				ExtendedRangeGpuProbe::ToWide("main slot 0 failed: " + deb.LastError()).c_str());
			Assert::IsTrue(deb.GrainProductsMissingReason().empty(), L"main clean: no grain products missing");
			Assert::IsTrue(deb.LastGrainGuardFallback().empty(), L"main clean: no grain guard fallback");
			Assert::IsTrue(deb.LastBandMemoFallback().empty(), L"main clean: no band memo fallback");
			Assert::IsTrue(deb.LastJndFallback().empty(), L"main clean: no JND fallback");
			Assert::IsTrue(deb.LastEdgeMapFallback().empty(), L"main clean: no edge map fallback");

			// 2. kSlotCrossfade with fieldScale = 2.0 on native stage-0 texture (no published rebased plane)
			// must fall back to stage 0 (not ask RebasedStage()) and deband the banded region cleanly.
			VpDebander::Params cfFull = DebandParamsD(full.memo.get(), kSeqCross);
			cfFull.fieldScale = 2.0;
			pl_frame cfFullOut{};
			Assert::IsTrue(deb.Apply(w.gpu, w.dispatch, crossImg, cfFull, cfFullOut, VpDebander::Module::kSlotCrossfade),
				ExtendedRangeGpuProbe::ToWide("crossfade stage-0 failed: " + deb.LastError()).c_str());
			Assert::IsTrue(ChangesIn(ChannelCodes(w, cfFullOut.planes[0].texture, 0), fCross.codes, kW, 0, kW, 0, kH) > 0,
				L"CF-1132 #2: kSlotCrossfade with fieldScale=2.0 on native stage-0 texture must deband via stage 0");
			Assert::IsTrue(deb.GrainProductsMissingReason().empty(), L"main missing reason stays empty");

			// 3. kSlotCrossfade with fieldScale = 2.0 on a bare memo (missing all products) must NOT
			// overwrite main's lastGrainProductsMissing or last*Fallback fields.
			VpDebander::Params cfBare = DebandParamsD(bare.memo.get(), kSeqCross);
			cfBare.fieldScale = 2.0;
			pl_frame cfBareOut{};
			Assert::IsTrue(deb.Apply(w.gpu, w.dispatch, crossImg, cfBare, cfBareOut, VpDebander::Module::kSlotCrossfade),
				ExtendedRangeGpuProbe::ToWide("crossfade bare failed: " + deb.LastError()).c_str());
			Assert::IsTrue(deb.GrainProductsMissingReason().empty(),
				L"CF-1132 #2: kSlotCrossfade must not overwrite main GrainProductsMissingReason");
			Assert::IsTrue(deb.LastGrainGuardFallback().empty(),
				L"CF-1132 #2: kSlotCrossfade must not overwrite main LastGrainGuardFallback");
			Assert::IsTrue(deb.LastBandMemoFallback().empty(),
				L"CF-1132 #2: kSlotCrossfade must not overwrite main LastBandMemoFallback");
			Assert::IsTrue(deb.LastJndFallback().empty(),
				L"CF-1132 #2: kSlotCrossfade must not overwrite main LastJndFallback");
			Assert::IsTrue(deb.LastEdgeMapFallback().empty(),
				L"CF-1132 #2: kSlotCrossfade must not overwrite main LastEdgeMapFallback");

			// Negative control: running the exact same bare-memo call on main slot 0 MUST populate
			// main's GrainProductsMissingReason and LastGrainGuardFallback.
			pl_frame mainBareOut{};
			Assert::IsTrue(deb.Apply(w.gpu, w.dispatch, crossImg, cfBare, mainBareOut, 0),
				ExtendedRangeGpuProbe::ToWide("main bare control failed: " + deb.LastError()).c_str());
			Assert::IsFalse(deb.GrainProductsMissingReason().empty(),
				L"negative control: bare memo on main slot 0 populates GrainProductsMissingReason");
			Assert::IsFalse(deb.LastGrainGuardFallback().empty(),
				L"negative control: bare memo on main slot 0 populates LastGrainGuardFallback");
			Assert::IsFalse(deb.LastJndFallback().empty(),
				L"negative control: bare memo on main slot 0 populates LastJndFallback");
		}
	};
}
