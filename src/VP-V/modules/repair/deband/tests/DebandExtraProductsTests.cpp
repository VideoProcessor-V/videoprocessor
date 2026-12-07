// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR DB-2 red tests (prepair-spec.md DB-2): a de-judder extra (B's pixels, EntranceSegment Path::Extra through
// Segment::ProcessedB) must be debanded with B's own shared products, not frame A's.
//   R-DB2-a  A and B differ (B = A's banded ramp shifted by half a stair); P10 (+ P11) published for seq A and seq B. The extra's
//            luma equals a VpDebander applied to B with B's products (slot 1) within 1 code; negative control: the same debander
//            applied to B with A's products (A's sequence) fails that 1-code bar.
//   R-DB2-b  B's products absent (P10 published for A only): the extra equals the debander's private-split result on B, and the
//            host engages "product.debander.extra" with ProductFallbackReason(); the main frame's "product.debander" is neither
//            engaged nor released by the extra.
//   R-DB2-c  A's hold (HoldSequence) is unchanged by the extra.
// Existing API only (compiles at c9a7edae8); RED there: the extra reads A's products (p.sequence = A) and has no status id.
// CF-D red A (cf-d-spec.md Item 1, R-A4 segment level): a main frame whose plane lacks the shared grain products is returned
// unchanged and engages the catalog row "deband.grain_products_missing" with a non-empty reason (the debander's own reason in it);
// the next served frame releases the row and is debanded. RED at 953515e85: the plane is debanded privately and the row does not
// exist.
#include "pch.h"
#include <VP-V/tests/support/DebandSharedProductsRig.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/P11TestMemoRig.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/segments/EntranceSegment.h>
#include <libplacebo/dispatch.h>

#include <cmath>
#include <cstring>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		constexpr int kExW = 256;
		constexpr int kExH = 128;
		constexpr uint64_t kSeqA = 501u;
		constexpr uint64_t kSeqB = 502u;
		constexpr double kStairCodes = 8.0;   // an 8-code staircase (7-bit content in 10) every 16 px
		constexpr double kThreshold = 12.0;   // VpDebander::Strength's low-bitrate maximum at 10 bits (3 x the 8-bit step)

		// A: 300 + 8 x floor(x / 16); B: the same staircase shifted by half a stair (its steps fall mid-stair of A's).
		std::vector<int> Staircase(int shift)
		{
			std::vector<int> codes(static_cast<size_t>(kExW) * kExH);
			for (int y = 0; y < kExH; ++y)
				for (int x = 0; x < kExW; ++x)
					codes[static_cast<size_t>(y) * kExW + x] = 300 + static_cast<int>(kStairCodes) * ((x + shift) / 16);
			return codes;
		}

		pl_tex UploadR16(pl_gpu gpu, const std::vector<int>& codes, int w, int h)
		{
			std::vector<uint16_t> data(codes.size());
			for (size_t i = 0; i < codes.size(); ++i)
				data[i] = static_cast<uint16_t>(codes[i] << 6);
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = pl_find_named_fmt(gpu, "r16");
			p.sampleable = true;
			p.blit_src = true;
			p.initial_data = data.data();
			return pl_tex_create(gpu, &p);
		}

		pl_tex UploadRg16Flat(pl_gpu gpu, int w, int h)
		{
			std::vector<uint16_t> data(static_cast<size_t>(w) * h * 2u, static_cast<uint16_t>(512u << 6));
			pl_tex_params p{};
			p.w = w;
			p.h = h;
			p.format = pl_find_named_fmt(gpu, "rg16");
			p.sampleable = true;
			p.blit_src = true;
			p.initial_data = data.data();
			return pl_tex_create(gpu, &p);
		}

		pl_frame TwoPlaneFrame(pl_tex luma, pl_tex chroma)
		{
			pl_frame f{};
			f.num_planes = 2;
			f.planes[0].texture = luma;
			f.planes[0].components = 1;
			f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			f.planes[1].texture = chroma;
			f.planes[1].components = 2;
			f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			f.repr.sys = PL_COLOR_SYSTEM_BT_709;
			f.repr.levels = PL_COLOR_LEVELS_LIMITED;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.color_depth = 10;
			f.repr.bits.bit_shift = 6;
			f.color = pl_color_space_bt709;
			f.crop = { 0.0f, 0.0f, static_cast<float>(kExW), static_cast<float>(kExH) };
			pl_frame_set_chroma_location(&f, PL_CHROMA_CENTER);
			return f;
		}

		// Component 0 of a plane in 10-bit codes, whatever storable format the debander / the ring chose.
		std::vector<double> DownloadCodes(pl_gpu gpu, pl_tex tex)
		{
			pl_tex_params rp{};
			rp.w = tex->params.w;
			rp.h = tex->params.h;
			rp.format = tex->params.format;
			rp.host_readable = true;
			rp.blit_dst = true;
			pl_tex readable = pl_tex_create(gpu, &rp);
			Assert::IsNotNull(readable, L"readable copy");
			pl_tex_blit_params bp{};
			bp.src = tex;
			bp.dst = readable;
			pl_tex_blit(gpu, &bp);
			const pl_fmt fmt = tex->params.format;
			const int nc = fmt->num_components;
			const size_t n = static_cast<size_t>(rp.w) * rp.h;
			std::vector<double> codes(n, 0.0);
			pl_tex_transfer_params d{};
			d.tex = readable;
			if (fmt->type == PL_FMT_FLOAT && fmt->component_depth[0] == 32)
			{
				std::vector<float> raw(n * nc);
				d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"download");
				for (size_t i = 0; i < n; ++i)
					codes[i] = raw[i * nc] * 65535.0 / 64.0;
			}
			else if (fmt->type == PL_FMT_FLOAT)
			{
				std::vector<uint16_t> raw(n * nc);
				d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"download");
				for (size_t i = 0; i < n; ++i)
					codes[i] = HalfBits(raw[i * nc]) * 65535.0 / 64.0;
			}
			else
			{
				std::vector<uint16_t> raw(n * nc);
				d.ptr = raw.data();
				Assert::IsTrue(pl_tex_download(gpu, &d), L"download");
				for (size_t i = 0; i < n; ++i)
					codes[i] = raw[i * nc] / 64.0;
			}
			pl_tex_destroy(gpu, &readable);
			return codes;
		}

		double WorstDiff(const std::vector<double>& a, const std::vector<double>& b)
		{
			double worst = 0.0;
			for (size_t i = 0; i < a.size(); ++i)
				worst = (std::max)(worst, std::fabs(a[i] - b[i]));
			return worst;
		}

		// The skeleton demand entry MemoForHost reaches (the pattern of RebaseOwnerFillsTests' live-memo tests).
		struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
		{
			const void* targetHost = nullptr;
			std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
			const char* Name() const override { return "test.prepair_extra_memo"; }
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
		class RecordingEntranceHost final : public EntranceSegment::Host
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
			RecordingEntranceHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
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

		// One world: the WARP device, A and B (luma + flat chroma), a memo with P11 for both frames and P10 for `p10Seqs`, the hub
		// current frame (A, next B) and the entrance segment with only repair.deband on, bound to `debander`.
		struct ExtraWorld
		{
			TargetLutGpuFixture fixture;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			pl_tex lumaA = nullptr, lumaB = nullptr, chroma = nullptr;
			std::unique_ptr<VpvTestSupport::P11MemoRig> rig;
			LiveMemoDemand* demand = nullptr;
			PipelineSlots::Registry slots;
			bool entranceOnce = true;
			double factor = 1.0, factorX = 1.0, fromFactor = 1.0, fromFactorX = 1.0, debandThreshold = kThreshold;
			VpDebander::Params debandParams;
			DetailPulse::Params pulseParams;
			TextureRestore::Params restoreParams;
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;

			bool Create(const std::vector<uint64_t>& p10Seqs)
			{
				if (!fixture.Create())
					return false;
				gpu = fixture.Gpu();
				dispatch = pl_dispatch_create(fixture.Log(), gpu);
				const std::vector<int> a = Staircase(0);
				const std::vector<int> b = Staircase(8);
				lumaA = UploadR16(gpu, a, kExW, kExH);
				lumaB = UploadR16(gpu, b, kExW, kExH);
				chroma = UploadRg16Flat(gpu, kExW / 2, kExH / 2);
				if (!dispatch || !lumaA || !lumaB || !chroma)
					return false;
				rig = std::make_unique<VpvTestSupport::P11MemoRig>(gpu);
				for (const auto& seqCodes : { std::make_pair(kSeqA, &a), std::make_pair(kSeqB, &b) })
				{
					TextureRestoreModel::Image img(kExW, kExH);
					for (size_t i = 0; i < img.v.size(); ++i)
						img.v[i] = (*seqCodes.second)[i];
					rig->Offer(seqCodes.first, img);
				}
				const pl_frame fa = FrameA();
				const double cu = VpvGpu::CodeUnit(lumaA, fa.repr.bits, 10);
				for (uint64_t s : p10Seqs)
					rig->OfferP10(dispatch, s, s == kSeqA ? lumaA : lumaB, cu, 1.0);
				demand = new LiveMemoDemand();
				demand->targetHost = &rig->hostTag;
				demand->memo = std::shared_ptr<VpSkeleton::SkeletonMemo>(&rig->memo, [](VpSkeleton::SkeletonMemo*) {});
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(demand));
				RendererExtension::FrameContext fc{};
				fc.host = &rig->hostTag;
				fc.phase = RendererExtension::FramePhase::Entrance;
				fc.seq = static_cast<int64_t>(kSeqA);
				fc.nextSeq = static_cast<int64_t>(kSeqB);
				Vpv::Hub::RecordCurrentFrame(fc);

				slots.SetComponent(PipelineSlots::Id::RepairDeband, true);
				slots.SetEnabled(PipelineSlots::Id::RepairDeband, true);
				debandParams.thresholdCodes = kThreshold;
				debandParams.colorDepth = 10;
				debandParams.radiusScale = 1.0;
				debandParams.grainGuard = true;
				debandParams.grainSplit = true;
				debandParams.sequence = kSeqA;         // the host's per-frame parameters belong to A (EntrancePlanner.inl)
				debandParams.memo = &rig->memo;
				return true;
			}
			~ExtraWorld()
			{
				if (rig)
				{
					Vpv::Hub::ForgetCurrentFrame(&rig->hostTag);
					Vpv::Capture::SourcePlanes::Forget(&rig->hostTag);
				}
				Vpv::Hub::ResetThisThreadFrameForTesting();
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				rig.reset();
				for (pl_tex* t : { &lumaA, &lumaB, &chroma })
					if (*t)
						pl_tex_destroy(gpu, t);
				if (dispatch)
					pl_dispatch_destroy(&dispatch);
			}
			pl_frame FrameA() const { return TwoPlaneFrame(lumaA, chroma); }
			pl_frame FrameB() const { return TwoPlaneFrame(lumaB, chroma); }
			EntranceSegment::Bindings Bind(VpDebander::Module& debander)
			{
				EntranceSegment::Bindings b{};
				b.debander = &debander;
				b.slots = &slots;
				b.entranceOnceSetting = &entranceOnce;
				b.rebaseFactor = &factor;
				b.rebaseFactorX = &factorX;
				b.rebaseFromFactor = &fromFactor;
				b.rebaseFromFactorX = &fromFactorX;
				b.debandThreshold = &debandThreshold;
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
			// The debander on B at slot 1 (the extra's slot) with the products of `productSeq`.
			std::vector<double> Reference(uint64_t productSeq, VpDebander::Module& mod)
			{
				VpDebander::Params p = debandParams;
				p.sequence = productSeq;
				pl_frame out{};
				Assert::IsTrue(mod.Apply(gpu, dispatch, FrameB(), p, out, 1), ExtendedRangeGpuProbe::ToWide(mod.LastError()).c_str());
				return DownloadCodes(gpu, out.planes[0].texture);
			}
		};
	}

	TEST_CLASS(DebandExtraProductsTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(DejudderExtraIsDebandedWithFrameBsProducts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DejudderExtraIsDebandedWithFrameBsProducts)
		{
			// R-DB2-a + R-DB2-c.
			ExtraWorld world;
			Assert::IsTrue(world.Create({ kSeqA, kSeqB }), L"WARP device, frames and memo");
			VpDebander::Module debander;
			// A's main frame first: the hold advances on A (slot 0).
			pl_frame heldA{};
			Assert::IsTrue(debander.Apply(world.gpu, world.dispatch, world.FrameA(), world.debandParams, heldA, 0),
				ExtendedRangeGpuProbe::ToWide(debander.LastError()).c_str());
			const uint64_t holdBefore = debander.HoldSequence();
			Assert::AreEqual(kSeqA, holdBefore, L"setup: A's hold");

			RecordingEntranceHost host(world.gpu, world.dispatch);
			EntranceSegment::Segment segment(host, world.Bind(debander));
			segment.BindHost(&world.rig->hostTag);
			const EntranceSegment::OwnedEntrance* extra = segment.ProcessedB(world.FrameB(), kSeqB, kSeqA);
			Assert::IsNotNull(extra, L"the extra (B per picture) was processed");
			Assert::IsFalse(extra->identity, L"the deband stage changed B");
			const std::vector<double> got = DownloadCodes(world.gpu, extra->frame.planes[0].texture);

			VpDebander::Module refB, refA;
			const std::vector<double> withB = world.Reference(kSeqB, refB);
			const std::vector<double> withA = world.Reference(kSeqA, refA);
			Assert::IsTrue(refB.GrainGuardHits() >= 1 && refA.GrainGuardHits() >= 1, L"setup: both references read shared P10 + P11");
			const double errB = WorstDiff(got, withB);
			const double ctlA = WorstDiff(withA, withB);
			char text[200];
			snprintf(text, sizeof(text), "extra vs B's products: worst %.3f codes; A's products vs B's (control): worst %.3f codes", errB, ctlA);
			Logger::WriteMessage(text);
			const std::wstring wtext(text, text + strlen(text));
			Assert::IsTrue(errB <= 1.0, (L"the extra equals the debander on B with B's products (1 code); " + wtext).c_str());
			// Negative control: A's products on B's pixels fail the same 1-code bar (the bar can tell the two apart).
			Assert::IsTrue(ctlA > 1.0, (L"control: A's products on B differ by more than 1 code; " + wtext).c_str());

			// R-DB2-c: slot 1 leaves A's hold alone.
			Assert::AreEqual(holdBefore, debander.HoldSequence(), L"A's hold unchanged by the extra");
			segment.ReleaseDevice(world.gpu);
			debander.Release(world.gpu);
			refB.Release(world.gpu);
			refA.Release(world.gpu);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DejudderExtraWithoutFrameBsProductsRunsPrivatelyAndSaysSoUnderItsOwnId)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DejudderExtraWithoutFrameBsProductsRunsPrivatelyAndSaysSoUnderItsOwnId)
		{
			// R-DB2-b: P10 published for A only.
			ExtraWorld world;
			Assert::IsTrue(world.Create({ kSeqA }), L"WARP device, frames and memo");
			VpDebander::Module debander;
			RecordingEntranceHost host(world.gpu, world.dispatch);
			EntranceSegment::Segment segment(host, world.Bind(debander));
			segment.BindHost(&world.rig->hostTag);
			const EntranceSegment::OwnedEntrance* extra = segment.ProcessedB(world.FrameB(), kSeqB, kSeqA);
			Assert::IsNotNull(extra, L"the extra (B per picture) was processed");
			const std::vector<double> got = DownloadCodes(world.gpu, extra->frame.planes[0].texture);

			VpDebander::Module privateB, withAProducts;
			const std::vector<double> privateRef = world.Reference(kSeqB, privateB);
			Assert::IsTrue(privateB.GrainGuardFallbacks() >= 1, L"setup: B has no shared P10, the reference ran its private split");
			Assert::IsTrue(privateB.LastGrainGuardFallback().empty(), L"62e87d77c: slot-1 Extra scope does not clobber main-path LastGrainGuardFallback");
			Assert::IsFalse(privateB.ExtraProductFallbackReason().empty(), L"setup: ... and says why on the Extra status scope");
			const std::vector<double> aRef = world.Reference(kSeqA, withAProducts);
			const double err = WorstDiff(got, privateRef);
			const double ctl = WorstDiff(aRef, privateRef);
			char text[200];
			snprintf(text, sizeof(text), "extra vs B private split: worst %.3f codes; A's products vs B private (control): worst %.3f codes", err, ctl);
			Logger::WriteMessage(text);
			const std::wstring wtext(text, text + strlen(text));
			Assert::IsTrue(err <= 1.0, (L"the extra equals the private split on B (1 code); " + wtext).c_str());
			Assert::IsTrue(ctl > 1.0, (L"control: A's products on B fail the same bar; " + wtext).c_str());

			// The status: the extra engages its own id with the debander's product reason; the main frame's id is untouched.
			const RecordingEntranceHost::Call* extraCall = host.Last("product.debander.extra");
			Assert::IsNotNull(extraCall, L"\"product.debander.extra\" synced by the extra");
			Assert::IsTrue(extraCall->engaged, L"engaged: B's products are absent");
			Assert::IsFalse(extraCall->text.empty(), L"with a reason");
			Assert::IsTrue(extraCall->text.find(privateB.ExtraProductFallbackReason()) != std::string::npos,
				ExtendedRangeGpuProbe::ToWide("the reason names the missing product: " + extraCall->text).c_str());
			Assert::IsNull(host.Last("product.debander"), L"the main frame's product.debander is neither engaged nor released by the extra");
			segment.ReleaseDevice(world.gpu);
			debander.Release(world.gpu);
			privateB.Release(world.gpu);
			withAProducts.Release(world.gpu);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(MainFrameWithoutGrainProductsEngagesTheCatalogRowAndTheNextServedFrameReleasesIt)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MainFrameWithoutGrainProductsEngagesTheCatalogRowAndTheNextServedFrameReleasesIt)
		{
			// CF-D R-A4 (segment). P11 for A and B, P10 for B only, no kBandMemo: A's plane has no (P10 or kBandMemo) -> paused; B is
			// served. Luma-only frames (every plane of the served frame must be served for the row to release).
			const char* const kRow = "deband.grain_products_missing";
			ExtraWorld world;
			Assert::IsTrue(world.Create({ kSeqB }), L"WARP device, frames and memo");
			VpDebander::Module debander;
			RecordingEntranceHost host(world.gpu, world.dispatch);
			EntranceSegment::Segment segment(host, world.Bind(debander));
			segment.BindHost(&world.rig->hostTag);

			pl_frame a = world.FrameA();
			a.num_planes = 1;
			world.debandParams.sequence = kSeqA;
			const EntranceSegment::OwnedEntrance* ownedA = segment.ProcessedA(a, kSeqA, kSeqB, &a);
			const std::vector<int> srcA = Staircase(0);
			if (ownedA != nullptr && !ownedA->identity)
			{
				const std::vector<double> got = DownloadCodes(world.gpu, ownedA->frame.planes[0].texture);
				int changed = 0;
				for (size_t i = 0; i < got.size(); ++i)
					changed += got[i] != static_cast<double>(srcA[i]) ? 1 : 0;
				Assert::AreEqual(0, changed, L"the paused plane is the input, bit for bit (never debanded without the shared grain split)");
			}
			const std::string why = VpvTestSupport::PauseReason(debander);
			Assert::IsFalse(why.empty(), L"the debander says why the plane was paused");
			Assert::IsFalse(debander.LastGrainGuardFallback().empty() && debander.LastBandMemoFallback().empty(), L"... per product too");
			const RecordingEntranceHost::Call* engaged = host.Last(kRow);
			Assert::IsNotNull(engaged, L"the catalog row deband.grain_products_missing was synced");
			Assert::IsTrue(engaged->engaged, L"engaged on the paused frame");
			Assert::IsTrue(!engaged->text.empty() && engaged->text.find(why) != std::string::npos,
				ExtendedRangeGpuProbe::ToWide("its text names the debander's reason: " + engaged->text + " / " + why).c_str());

			pl_frame b = world.FrameB();
			b.num_planes = 1;
			world.debandParams.sequence = kSeqB;
			const EntranceSegment::OwnedEntrance* ownedB = segment.ProcessedA(b, kSeqB, kSeqB + 1u, &b);
			Assert::IsNotNull(ownedB, L"the served frame was processed");
			Assert::IsFalse(ownedB->identity, L"control: the served frame is debanded (the bit-exact check above can fail)");
			const RecordingEntranceHost::Call* released = host.Last(kRow);
			Assert::IsNotNull(released, L"the row was synced on the served frame");
			Assert::IsFalse(released->engaged, L"released on the next served frame");
			segment.ReleaseDevice(world.gpu);
			debander.Release(world.gpu);
		}
	};
}
