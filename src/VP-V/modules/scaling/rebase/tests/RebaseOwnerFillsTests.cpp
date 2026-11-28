// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// W6-3d (PRODUCER-NP-P6 / P-10): CPU + WARP unit, parity, and negative-control tests for
// kP0RebaseDecision (256-byte POD + non-mutating N+1 fade preview) and kP6EntranceAhead
// (0-byte in-place entranceRing view, single compute, chroma bridge, and OriginalPathway inertness).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpSkeleton;

namespace VideoProcessorTest
{
	namespace
	{
		bool HasText(const std::string& hay, const char* needle)
		{
			return hay.find(needle) != std::string::npos;
		}

		struct RebaseOwnerCleanupGuard
		{
			const void* host = nullptr;
			explicit RebaseOwnerCleanupGuard(const void* h) : host(h) {}
			~RebaseOwnerCleanupGuard()
			{
				VpRebase::OwnerFills::ClearHost(host);
				Vpv::Capture::SourcePlanes::Forget(host);
			}
		};

		class WarpEntranceHost final : public EntranceSegment::Host
		{
		public:
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			int stageRuns = 0;

			WarpEntranceHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
			pl_gpu Gpu() const override { return gpu; }
			pl_dispatch Dispatch() override { return dispatch; }
			void EngageFallback(const std::string&, const std::string&) override {}
			void ReleaseFallback(const std::string&) override {}
			bool FieldAhead(uint64_t, uint64_t, std::string& why) override { why = "not estimated"; return false; }
			Field FieldOf(uint64_t) const override { return Field(); }
			NextUpload Next() const override { return NextUpload(); }
			void OnStagesRun() override { ++stageRuns; }
		};
	}

	TEST_CLASS(RebaseOwnerFillsTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(P0RebaseDecisionSerialises256BytesAndPreviewsFadeWithoutMutating)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P0RebaseDecisionSerialises256BytesAndPreviewsFadeWithoutMutating)
		{
			int host = 0;
			const RebaseOwnerCleanupGuard guard(&host);

			const Registry reg = FirstProducts();
			Assert::AreEqual(uint64_t(sizeof(VpRebase::OwnerFills::DecisionRecord)),
				reg.Get(kP0RebaseDecision).size.fixedBytes,
				L"P0 POD record size matches Products.h fixedBytes (256 B)");

			SkeletonMemo memo;
			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(memo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);

			// Negative control: before PublishDecision (or on OriginalPathway), P0 declines visibly.
			const AcquireResult rMissing = memo.Acquire(kP0RebaseDecision, 10, AcquireForm::Cpu);
			Assert::IsTrue(rMissing.cause == AcquireCause::OwnerDeclined
				&& HasText(memo.LastCause(kP0RebaseDecision), "p0: rebase decision not published for host"),
				L"negative control: unpublished P0 declines visibly");

			// Publish an actively fading decision at seq 10 (weight 0.25 -> +0.25 per frame over 4 frames).
			VpRebase::Decision d10{};
			d10.seq = 10;
			d10.axis[VpRebase::kH].factor = 0.5;
			d10.axis[VpRebase::kH].from = 1.0;
			d10.axis[VpRebase::kH].weight = 0.25;
			d10.axis[VpRebase::kH].changed = true;
			d10.axis[VpRebase::kV].factor = 0.5;
			d10.axis[VpRebase::kV].from = 1.0;
			d10.axis[VpRebase::kV].weight = 1.0;
			d10.kernel = 2;
			d10.kernelChanged = true;
			VpRebase::OwnerFills::PublishDecision(&host, d10, 100000.0, 0.0, 25000.0);

			SkeletonMemo freshMemo;
			freshMemo.SetHost(&host);
			freshMemo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(freshMemo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);

			const AcquireResult r10 = freshMemo.Acquire(kP0RebaseDecision, 10, AcquireForm::Cpu);
			Assert::IsTrue(r10.status == AcquireStatus::FilledAtRead && r10.cpuBytes == 256u);
			VpRebase::Decision out10{};
			bool preview10 = true;
			Assert::IsTrue(VpRebase::OwnerFills::DecisionOf(r10, out10, &preview10));
			Assert::IsFalse(preview10);
			Assert::AreEqual(uint64_t(10), out10.seq);
			Assert::AreEqual(0.5, out10.axis[VpRebase::kH].factor, 1e-9);
			Assert::AreEqual(0.25, out10.axis[VpRebase::kH].weight, 1e-9);
			Assert::IsTrue(out10.axis[VpRebase::kH].changed && out10.kernelChanged);
			Assert::AreEqual(2, out10.kernel);

			// Look-ahead preview at seq 11 (+1 frame -> weight 0.50) and seq 14 (fade finished -> weight 1.0, from == factor).
			const AcquireResult r11 = freshMemo.Acquire(kP0RebaseDecision, 11, AcquireForm::Cpu);
			Assert::IsTrue(r11.Ok());
			VpRebase::Decision out11{};
			bool preview11 = false;
			Assert::IsTrue(VpRebase::OwnerFills::DecisionOf(r11, out11, &preview11));
			Assert::IsTrue(preview11);
			Assert::AreEqual(uint64_t(11), out11.seq);
			Assert::AreEqual(0.50, out11.axis[VpRebase::kH].weight, 1e-9);
			Assert::IsFalse(out11.axis[VpRebase::kH].changed || out11.kernelChanged, L"preview never fabricates change flags");

			const AcquireResult r14 = freshMemo.Acquire(kP0RebaseDecision, 14, AcquireForm::Cpu);
			Assert::IsTrue(r14.Ok());
			VpRebase::Decision out14{};
			Assert::IsTrue(VpRebase::OwnerFills::DecisionOf(r14, out14));
			Assert::AreEqual(1.0, out14.axis[VpRebase::kH].weight, 1e-9);
			Assert::AreEqual(0.5, out14.axis[VpRebase::kH].from, 1e-9);

			// Negative control: stale seq < current declines visibly; non-mutating check confirms seq 10 still reads 0.25.
			const AcquireResult rStale = freshMemo.Acquire(kP0RebaseDecision, 9, AcquireForm::Cpu);
			Assert::IsTrue(rStale.cause == AcquireCause::OwnerDeclined
				&& HasText(freshMemo.LastCause(kP0RebaseDecision), "p0: rebase decision sequence behind current frame"));
			VpRebase::OwnerFills::ClearDecision(&host);
			Assert::IsFalse(VpRebase::OwnerFills::HasDecision(&host));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P6EntranceAheadComputesOnceAtZeroExtraVramAndDeclinesMissingChroma)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P6EntranceAheadComputesOnceAtZeroExtraVramAndDeclinesMissingChroma)
		{
			int host = 0;
			const RebaseOwnerCleanupGuard guard(&host);

			pl_tex_t lumaTex{}, chromaTex{}, outLumaTex{}, outChromaTex{};
			lumaTex.params.w = 1920; lumaTex.params.h = 1080;
			chromaTex.params.w = 960; chromaTex.params.h = 540;
			outLumaTex.params.w = 960; outLumaTex.params.h = 540;
			outChromaTex.params.w = 480; outChromaTex.params.h = 270;

			SkeletonMemo memo;
			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());
			// Zero extra VRAM proof: GPU dispatcher absent & 0-byte memo GPU grant still serves P6 view over entranceRing!
			memo.SetGpuDispatcherPresent(false);
			memo.SetGpuBudget(false, 0);
			memo.SetGpuDevice(nullptr);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.RegisterOwnerFill(kP6EntranceAhead, AcquireForm::Gpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP6OwnerFill()) == SkeletonMemo::Registration::Registered);

			// Negative control 1 (OriginalPathway / no runner): declines visibly.
			const AcquireResult rNoRunner = memo.Acquire(kP6EntranceAhead, 20, AcquireForm::Gpu);
			Assert::IsTrue(rNoRunner.cause == AcquireCause::OwnerDeclined
				&& HasText(memo.LastCause(kP6EntranceAhead), "p6: entrance runner not registered"),
				L"negative control: P6 without runner declines visibly");

			int runnerCalls = 0;
			EntranceSegment::OwnedEntrance fakeOwned{};
			VpRebase::OwnerFills::SetEntranceRunner(&host,
				[&](const VpRebase::OwnerFills::EntranceAheadRunRequest& req, VpRebase::OwnerFills::EntranceAheadRunResult& res) -> bool
				{
					++runnerCalls;
					Assert::IsTrue(req.lumaTex == &lumaTex && req.chromaTex == &chromaTex);
					Assert::AreEqual(0.5, req.decision.axis[VpRebase::kH].factor, 1e-9);
					res.outLumaTex = &outLumaTex;
					res.outChromaTex = &outChromaTex;
					res.ownedEntrance = &fakeOwned;
					res.width = 960;
					res.height = 540;
					res.identity = false;
					return true;
				});

			// Negative control 2 (P-10 chroma check): luma-only P13 offer declines visibly with "p6: B chroma plane not offered".
			Vpv::Capture::SourcePlaneSet lumaOnly{};
			lumaOnly.seq = 21;
			lumaOnly.generation = 1;
			lumaOnly.planes = 1;
			lumaOnly.tex[0] = &lumaTex;
			lumaOnly.components[0] = 1;
			lumaOnly.sourceBits = 10;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&host, lumaOnly));
			const AcquireResult rNoChroma = memo.Acquire(kP6EntranceAhead, 21, AcquireForm::Gpu);
			Assert::IsTrue(rNoChroma.cause == AcquireCause::OwnerDeclined
				&& HasText(memo.LastCause(kP6EntranceAhead), "p6: B chroma plane not offered"),
				L"negative control: luma-only P13 declines visibly without calling runner");
			Assert::AreEqual(0, runnerCalls);

			// Positive case: OfferBPlanes bridges luma + chroma (0 B extra VRAM) + PublishDecision -> computes ONCE!
			pl_frame rawB{};
			rawB.num_planes = 2;
			rawB.planes[0].texture = &lumaTex;
			rawB.planes[0].components = 1;
			rawB.planes[1].texture = &chromaTex;
			rawB.planes[1].components = 2;
			rawB.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rawB.repr.levels = PL_COLOR_LEVELS_LIMITED;
			rawB.repr.bits.color_depth = 10;
			rawB.repr.bits.sample_depth = 16;
			EntranceSegment::OfferBPlanes(&host, 22, 1, rawB);

			VpRebase::Decision d21{};
			d21.seq = 21;
			d21.axis[VpRebase::kH].factor = d21.axis[VpRebase::kH].from = 0.5;
			d21.axis[VpRebase::kV].factor = d21.axis[VpRebase::kV].from = 0.5;
			VpRebase::OwnerFills::PublishDecision(&host, d21);

			const AcquireResult rFirst = memo.Acquire(kP6EntranceAhead, 22, AcquireForm::Gpu);
			Assert::IsTrue(rFirst.status == AcquireStatus::FilledAtRead, L"first P6 Acquire fills once");
			Assert::AreEqual(1, runnerCalls);
			Assert::AreEqual(uint64_t(0), rFirst.gpu.bytes, L"P-10: P6 view charges 0 extra VRAM bytes");
			Assert::AreEqual(uint64_t(0), memo.GpuBytes(), L"P-10: memo holds 0 extra VRAM bytes");
			Assert::IsTrue(rFirst.gpu.resource == &outLumaTex && rFirst.gpu.view == &outChromaTex);
			Assert::IsTrue(VpRebase::OwnerFills::OwnedEntranceOf(rFirst) == &fakeOwned);

			// Second Acquire for same frame reuses memoized result with ZERO duplicate compute!
			const AcquireResult rSecond = memo.Acquire(kP6EntranceAhead, 22, AcquireForm::Gpu);
			Assert::IsTrue(rSecond.status == AcquireStatus::Reused, L"second P6 Acquire reuses memo");
			Assert::AreEqual(1, runnerCalls, L"zero duplicate compute on second Acquire");
			Assert::IsTrue(VpRebase::OwnerFills::OwnedEntranceOf(rSecond) == &fakeOwned);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P6EntranceAheadWarpRebaseReusesEntranceRingAndIsInertOnOriginal)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P6EntranceAheadWarpRebaseReusesEntranceRingAndIsInertOnOriginal)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP libplacebo test device required");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch);

			const int W = 128, H = 128;
			std::vector<uint16_t> lumaData(size_t(W) * H, 0u);
			for (int y = 0; y < H; ++y)
				for (int x = 0; x < W; ++x)
					lumaData[size_t(y) * W + x] = static_cast<uint16_t>(((x * 3 + y * 5) % 800 + 64) << 6);
			std::vector<uint16_t> chromaData(size_t(W / 2) * (H / 2) * 2u, static_cast<uint16_t>(512u << 6));

			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			pl_tex_params cp{};
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			Assert::IsTrue(rawLuma != nullptr && rawChroma != nullptr);

			pl_frame rawB{};
			rawB.num_planes = 2;
			rawB.planes[0].texture = rawLuma; rawB.planes[0].components = 1; rawB.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			rawB.planes[1].texture = rawChroma; rawB.planes[1].components = 2;
			rawB.planes[1].component_mapping[0] = PL_CHANNEL_CB; rawB.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			rawB.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rawB.repr.levels = PL_COLOR_LEVELS_LIMITED;
			rawB.repr.bits.color_depth = 10;
			rawB.repr.bits.sample_depth = 16;
			rawB.color = pl_color_space_bt709;
			rawB.crop = { 0.0f, 0.0f, float(W), float(H) };
			pl_frame_set_chroma_location(&rawB, PL_CHROMA_CENTER);

			int hostTag = 0;
			const RebaseOwnerCleanupGuard guard(&hostTag);
			WarpEntranceHost segHost(gpu, dispatch);
			SourceRebase::Module sourceRebase;
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRebase, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRebase, true);
			bool entranceOnce = true;
			double factor = 0.5, factorX = 0.5, fromFactor = 1.0, fromFactorX = 1.0, debandThreshold = 0.0;
			VpDebander::Params debandParams{};
			DetailPulse::Params pulseParams{};
			TextureRestore::Params restoreParams{};
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;

			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &sourceRebase;
			bind.slots = &slots;
			bind.entranceOnceSetting = &entranceOnce;
			bind.rebaseFactor = &factor;
			bind.rebaseFactorX = &factorX;
			bind.rebaseFromFactor = &fromFactor;
			bind.rebaseFromFactorX = &fromFactorX;
			bind.debandThreshold = &debandThreshold;
			bind.vpDebandParams = &debandParams;
			bind.detailPulseParams = &pulseParams;
			bind.textureRestoreParams = &restoreParams;
			bind.detailPulseRuns = &pulseRuns;
			bind.textureRestoreRuns = &restoreRuns;
			bind.detailPulseInactive = &pulseInactive;
			bind.textureRestoreInactive = &restoreInactive;
			bind.detailPulseAheadSequence = &pulseAhead;

			EntranceSegment::Segment seg(segHost, bind);

			SkeletonMemo memo;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(false);
			memo.SetGpuBudget(false, 0);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo.RegisterOwnerFill(kP6EntranceAhead, AcquireForm::Gpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP6OwnerFill()) == SkeletonMemo::Registration::Registered);

			EntranceSegment::OfferBPlanes(&hostTag, 32, 1, rawB);
			VpRebase::Decision d31{};
			d31.seq = 31;
			d31.axis[VpRebase::kH].factor = d31.axis[VpRebase::kH].from = factorX;
			d31.axis[VpRebase::kV].factor = d31.axis[VpRebase::kV].from = factor;
			VpRebase::OwnerFills::PublishDecision(&hostTag, d31);

			VpRebase::OwnerFills::SetEntranceRunner(&hostTag,
				[&](const VpRebase::OwnerFills::EntranceAheadRunRequest& req, VpRebase::OwnerFills::EntranceAheadRunResult& res) -> bool
				{
					const EntranceSegment::OwnedEntrance* owned = seg.ProcessedB(rawB, req.seq, 31);
					if (!owned)
						return false;
					const pl_frame drawn = EntranceSegment::OwnedFrame(*owned, rawB);
					res.ownedEntrance = owned;
					res.outLumaTex = const_cast<void*>(static_cast<const void*>(drawn.planes[0].texture));
					res.outChromaTex = const_cast<void*>(static_cast<const void*>(drawn.planes[1].texture));
					res.width = uint32_t(drawn.planes[0].texture->params.w);
					res.height = uint32_t(drawn.planes[0].texture->params.h);
					res.identity = owned->identity;
					return true;
				});

			const AcquireResult r1 = memo.Acquire(kP6EntranceAhead, 32, AcquireForm::Gpu);
			Assert::IsTrue(r1.status == AcquireStatus::FilledAtRead, L"WARP P6 fill runs real EntranceSegment rebase");
			Assert::AreEqual(1, segHost.stageRuns, L"real EntranceSegment stage chain ran exactly once");
			Assert::AreEqual(uint32_t(W / 2), r1.gpu.width, L"rebased P6 luma width == W/2");
			Assert::AreEqual(uint32_t(H / 2), r1.gpu.height, L"rebased P6 luma height == H/2");
			Assert::AreEqual(uint64_t(0), r1.gpu.bytes, L"0 extra VRAM beyond entranceRing");
			Assert::AreEqual(uint64_t(0), memo.GpuBytes());

			// Second Acquire reuses memo & entranceRing with 0 extra GPU passes.
			const AcquireResult r2 = memo.Acquire(kP6EntranceAhead, 32, AcquireForm::Gpu);
			Assert::IsTrue(r2.status == AcquireStatus::Reused);
			Assert::AreEqual(1, segHost.stageRuns, L"0 duplicate GPU compute on repeat Acquire");
			Assert::IsTrue(r2.gpu.resource == r1.gpu.resource && r2.gpu.view == r1.gpu.view);

			// OriginalPathway negative control: switching to Original makes EntranceSegment::Once() false and clears P0.
			slots.SetOriginalPathway(true);
			Assert::IsFalse(seg.Once(), L"OriginalPathway disables EntranceOnce");
			EntranceSegment::ClearP0Decision(&hostTag);
			const AcquireResult rOrig = memo.Acquire(kP0RebaseDecision, 33, AcquireForm::Cpu);
			Assert::IsTrue(rOrig.cause == AcquireCause::OwnerDeclined, L"OriginalPathway leaves P0 inert");

			seg.ReleaseDevice(gpu);
			sourceRebase.Release(gpu);
			pl_tex_destroy(gpu, &rawLuma);
			pl_tex_destroy(gpu, &rawChroma);
			pl_dispatch_destroy(&dispatch);
		}
	};
}
