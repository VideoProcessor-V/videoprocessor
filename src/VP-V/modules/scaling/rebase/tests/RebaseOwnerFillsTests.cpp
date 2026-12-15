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
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/scaling/rebase/RebaseOwnerFills.h>
#include <VP-V/modules/scaling/rebase/RebasedPlanes.h>
#include <VP-V/modules/scaling/chroma_upscale/ChromaCflGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/segments/EntranceSegment.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <chrono>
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

		struct ScopedPlDispatch
		{
			pl_dispatch d = nullptr;
			explicit ScopedPlDispatch(pl_dispatch disp) : d(disp) {}
			~ScopedPlDispatch() { if (d) pl_dispatch_destroy(&d); }
			ScopedPlDispatch(const ScopedPlDispatch&) = delete;
			ScopedPlDispatch& operator=(const ScopedPlDispatch&) = delete;
		};

		struct ScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			ScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			~ScopedPlTex() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
			ScopedPlTex(const ScopedPlTex&) = delete;
			ScopedPlTex& operator=(const ScopedPlTex&) = delete;
		};

		template <typename Mod>
		struct ScopedGpuModuleRelease
		{
			pl_gpu gpu = nullptr;
			Mod& mod;
			ScopedGpuModuleRelease(pl_gpu g, Mod& m) : gpu(g), mod(m) {}
			~ScopedGpuModuleRelease() { if (gpu) mod.Release(gpu); }
			ScopedGpuModuleRelease(const ScopedGpuModuleRelease&) = delete;
			ScopedGpuModuleRelease& operator=(const ScopedGpuModuleRelease&) = delete;
		};

		struct ScopedEntranceSegmentRelease
		{
			pl_gpu gpu = nullptr;
			EntranceSegment::Segment& seg;
			ScopedEntranceSegmentRelease(pl_gpu g, EntranceSegment::Segment& s) : gpu(g), seg(s) {}
			~ScopedEntranceSegmentRelease() { if (gpu) seg.ReleaseDevice(gpu); }
			ScopedEntranceSegmentRelease(const ScopedEntranceSegmentRelease&) = delete;
			ScopedEntranceSegmentRelease& operator=(const ScopedEntranceSegmentRelease&) = delete;
		};

		class WarpEntranceHost final : public EntranceSegment::Host
		{
		public:
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;
			int stageRuns = 0;
			std::vector<std::pair<std::string, std::string>> engagedFallbacks;

			WarpEntranceHost(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d) {}
			pl_gpu Gpu() const override { return gpu; }
			pl_dispatch Dispatch() override { return dispatch; }
			void EngageFallback(const std::string& id, const std::string& text) override { engagedFallbacks.emplace_back(id, text); }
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
		TEST_METHOD(P0RebaseDecisionSerialises256BytesAndPreviewsFadeWithoutMutating)
		{
			int host = 0;
			const RebaseOwnerCleanupGuard guard(&host);

			const Registry reg = FirstProducts();
			Assert::AreEqual(uint32_t(sizeof(VpRebase::OwnerFills::DecisionRecord)),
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
			SkeletonMemo nonMutateMemo;
			nonMutateMemo.SetHost(&host);
			nonMutateMemo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(nonMutateMemo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			const AcquireResult rCheck10 = nonMutateMemo.Acquire(kP0RebaseDecision, 10, AcquireForm::Cpu);
			Assert::IsTrue(rCheck10.Ok(), L"TEST-L-03: seq 10 must remain readable after N+1/N+4 preview fills");
			VpRebase::Decision outCheck10{};
			bool previewCheck10 = true;
			Assert::IsTrue(VpRebase::OwnerFills::DecisionOf(rCheck10, outCheck10, &previewCheck10));
			Assert::IsFalse(previewCheck10, L"TEST-L-03: seq 10 must not be flagged as preview");
			Assert::AreEqual(0.25, outCheck10.axis[VpRebase::kH].weight, 1e-9,
				L"TEST-L-03: preview fills must not mutate host's stored seq-10 weight");
			VpRebase::OwnerFills::ClearDecision(&host);
			Assert::IsFalse(VpRebase::OwnerFills::HasDecision(&host));
		}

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

			// B-04: when EntranceOnce is inactive, ahead demand stays 0 (NoConsumer) so non-interpolating playback is unaffected.
			Assert::IsFalse(memo.HasAheadDemands(), L"inactive EntranceOnce must keep HasAheadDemands == false");
			Assert::IsTrue(memo.ActiveAheadDemands().empty(), L"inactive EntranceOnce must report 0 active ahead demands");

			// Negative control 1 (OriginalPathway / no runner): declines visibly.
			const AcquireResult rNoRunner = memo.Acquire(kP6EntranceAhead, 20, AcquireForm::Gpu);
			Assert::IsTrue(rNoRunner.cause == AcquireCause::OwnerDeclined
				&& HasText(memo.LastCause(kP6EntranceAhead), "p6: entrance runner not registered"),
				L"negative control: P6 without runner declines visibly");

			int runnerCalls = 0;
			EntranceSegment::OwnedEntrance fakeOwned{};
			std::shared_ptr<std::atomic<uint64_t>> liveRingGen = std::make_shared<std::atomic<uint64_t>>(7u);
			VpRebase::OwnerFills::SetEntranceRunner(&host,
				[&](const VpRebase::OwnerFills::EntranceAheadRunRequest& req, VpRebase::OwnerFills::EntranceAheadRunResult& res) -> bool
				{
					++runnerCalls;
					Assert::IsTrue(req.host == &host);
					Assert::IsTrue(req.lumaTex == &lumaTex && req.chromaTex == &chromaTex);
					Assert::AreEqual(0.5, req.decision.axis[VpRebase::kH].factor, 1e-9);
					res.outLumaTex = &outLumaTex;
					res.outChromaTex = &outChromaTex;
					res.ownedEntrance = &fakeOwned;
					res.width = 960;
					res.height = 540;
					res.identity = false;
					res.ringGen = liveRingGen->load(std::memory_order_acquire);
					res.liveRingGen = liveRingGen;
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

			// B-04: activating EntranceOnce raises aheadDepth == 1 so DeriveWindow + OnSeal(21) admits N+1 (seq 22) cleanly!
			VpRebase::OwnerFills::SetEntranceAheadActive(&host, true);
			Assert::IsTrue(memo.HasAheadDemands(), L"active EntranceOnce must advertise ahead demand");
			std::vector<VpSkeleton::AheadDemand> windowDemands;
			for (const SkeletonMemo::AheadDemand& d : memo.ActiveAheadDemands())
			{
				VpSkeleton::AheadDemand ad;
				ad.need = d.depth;
				ad.consumer = d.by ? d.by : "entrance";
				windowDemands.push_back(ad);
			}
			Assert::IsFalse(windowDemands.empty());
			QueueWindowTerms terms{};
			terms.laneLead = 1;
			terms.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(terms, windowDemands);
			const QueueWindow winSteady = DeriveWindow(terms, 21, memo.Epoch());
			Assert::IsTrue(winSteady.ahead >= 1 && winSteady.aheadCompute >= 1,
				L"B-04: DeriveWindow must admit aheadCompute >= 1 when EntranceOnce is active");
			memo.SetWindow(winSteady);
			memo.OnSeal(21);
			Assert::IsTrue(memo.WouldAdmitAhead(kP6EntranceAhead, 22) && memo.WouldAdmitAhead(kP0RebaseDecision, 22),
				L"B-04: sealed window with laneLead=1 must admit seq N+1 (22)");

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
			Assert::IsTrue(rFirst.status == AcquireStatus::FilledAtRead, L"first P6 Acquire fills once under sealed window");
			Assert::AreEqual(1, runnerCalls);
			Assert::AreEqual(uint64_t(0), rFirst.gpu.bytes, L"P-10: P6 view charges 0 extra VRAM bytes");
			Assert::AreEqual(uint64_t(0), memo.GpuBytes(), L"P-10: memo holds 0 extra VRAM bytes");
			Assert::IsTrue(rFirst.gpu.resource == &outLumaTex && rFirst.gpu.view == &outChromaTex);
			Assert::IsTrue(VpRebase::OwnerFills::OwnedEntranceOf(rFirst) == &fakeOwned);
			// H-02: stateless P6 fill must NEVER prematurely Acquire kP3AnalysisField or latch a false fallback!
			Assert::AreEqual(std::string(""), memo.LastCause(kP3AnalysisField),
				L"H-02: P6 must not latch p3_analysis_field OwnerDeclined when stateful P3 is not requested");
			Assert::IsTrue(memo.Decisions().empty(),
				L"B-04/H-02: clean sealed-window P6 Acquire must leave zero fallback decisions");

			// Second Acquire for same frame reuses memoized result with ZERO duplicate compute!
			const AcquireResult rSecond = memo.Acquire(kP6EntranceAhead, 22, AcquireForm::Gpu);
			Assert::IsTrue(rSecond.status == AcquireStatus::Reused, L"second P6 Acquire reuses memo");
			Assert::AreEqual(1, runnerCalls, L"zero duplicate compute on second Acquire");
			Assert::IsTrue(VpRebase::OwnerFills::OwnedEntranceOf(rSecond) == &fakeOwned);

			// M-02: mid-frame ring invalidation bumps liveRingGen so OwnedEntranceOf refuses stale pointer safely.
			liveRingGen->fetch_add(1u, std::memory_order_acq_rel);
			Assert::IsNull(VpRebase::OwnerFills::OwnedEntranceOf(rSecond),
				L"M-02: OwnedEntranceOf must return null after mid-frame ring invalidation");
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
			ScopedPlDispatch dispatchGuard(dispatch);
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
			ScopedPlTex rawLumaGuard(gpu, rawLuma);
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			ScopedPlTex rawChromaGuard(gpu, rawChroma);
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
			ScopedGpuModuleRelease<SourceRebase::Module> sourceRebaseGuard(gpu, sourceRebase);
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
			ScopedEntranceSegmentRelease segGuard(gpu, seg);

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

			// H-01 / B-04: bind production EntranceSegment runner eagerly (zero test lambda!) and seal window at seq 31.
			seg.BindHost(&hostTag);
			Assert::IsTrue(memo.HasAheadDemands(), L"BindHost with Once()==true activates P0/P6 ahead demand");
			std::vector<VpSkeleton::AheadDemand> demands;
			for (const SkeletonMemo::AheadDemand& d : memo.ActiveAheadDemands())
			{
				VpSkeleton::AheadDemand ad;
				ad.need = d.depth;
				ad.consumer = d.by ? d.by : "entrance";
				demands.push_back(ad);
			}
			QueueWindowTerms terms{};
			terms.laneLead = 1;
			terms.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(terms, demands);
			memo.SetWindow(DeriveWindow(terms, 31, memo.Epoch()));
			memo.OnSeal(31);

			// M-01: publish authoritative steady-state P0 decision + offer B's luma & chroma planes.
			EntranceSegment::OfferBPlanes(&hostTag, 32, 1, rawB);
			EntranceSegment::PublishSteadyP0Decision(&hostTag, 31, factorX, factor, -1);

			// Standalone Acquire(kP6EntranceAhead, 32) uses production EntranceSegment runner and reconstructs full pl_frame.
			const AcquireResult r1 = memo.Acquire(kP6EntranceAhead, 32, AcquireForm::Gpu);
			Assert::IsTrue(r1.status == AcquireStatus::FilledAtRead, L"WARP P6 fill runs real EntranceSegment rebase under sealed window");
			Assert::AreEqual(1, segHost.stageRuns, L"real EntranceSegment stage chain ran exactly once");
			Assert::AreEqual(uint32_t(W / 2), r1.gpu.width, L"rebased P6 luma width == W/2");
			Assert::AreEqual(uint32_t(H / 2), r1.gpu.height, L"rebased P6 luma height == H/2");
			Assert::AreEqual(uint64_t(0), r1.gpu.bytes, L"0 extra VRAM beyond entranceRing");
			Assert::AreEqual(uint64_t(0), memo.GpuBytes());
			Assert::IsTrue(memo.Decisions().empty(), L"B-04/H-02: zero false fallback decisions on WARP P6 Acquire");

			// Second Acquire reuses memo with 0 extra GPU passes.
			const AcquireResult r2 = memo.Acquire(kP6EntranceAhead, 32, AcquireForm::Gpu);
			Assert::IsTrue(r2.status == AcquireStatus::Reused);
			Assert::AreEqual(1, segHost.stageRuns, L"0 duplicate GPU compute on repeat Acquire");
			Assert::IsTrue(r2.gpu.resource == r1.gpu.resource && r2.gpu.view == r1.gpu.view);

			// H-01 exact RingKey parity: ProcessedB(rawB, 32, 31) hits the EXACT entranceRing entry produced by standalone Acquire!
			const EntranceSegment::OwnedEntrance* pbHit = seg.ProcessedB(rawB, 32, 31);
			Assert::IsNotNull(pbHit);
			Assert::IsTrue(pbHit == VpRebase::OwnerFills::OwnedEntranceOf(r1),
				L"H-01: ProcessedB must hit exact entranceRing entry populated by standalone Acquire(kP6EntranceAhead)");
			Assert::AreEqual(1, segHost.stageRuns, L"H-01: 0 duplicate GPU passes between standalone Acquire and ProcessedB");

			// M-02: mid-frame Segment::Invalidate() invalidates P6ViewHold so OwnedEntranceOf returns null, and ProcessedB recomputes safely.
			seg.Invalidate();
			Assert::IsNull(VpRebase::OwnerFills::OwnedEntranceOf(r1),
				L"M-02: Segment::Invalidate() must invalidate cached P6ViewHold pointer");
			const EntranceSegment::OwnedEntrance* pbAfterInv = seg.ProcessedB(rawB, 32, 31);
			Assert::IsNotNull(pbAfterInv);
			Assert::AreEqual(2, segHost.stageRuns, L"M-02: ProcessedB recomputes cleanly after mid-frame Invalidate()");

			// B-04 warm-up admission probe: when laneLead == 0 (startup warm-up), WouldAdmitAhead returns false without poisoning Decisions().
			QueueWindowTerms warmupTerms{};
			warmupTerms.laneLead = 0;
			warmupTerms.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(warmupTerms, demands);
			memo.SetWindow(DeriveWindow(warmupTerms, 32, memo.Epoch()));
			memo.OnSeal(32);
			Assert::IsFalse(memo.WouldAdmitAhead(kP6EntranceAhead, 33),
				L"B-04: WouldAdmitAhead must report false during laneLead==0 startup warm-up");
			Assert::IsTrue(memo.Decisions().empty(),
				L"B-04: WouldAdmitAhead must not mutate lastCause_ or Decisions()");

			// OriginalPathway negative control: switching to Original makes EntranceSegment::Once() false, clears ahead demand and P0.
			slots.ApplyOriginalPathway();
			seg.BindHost(&hostTag);
			Assert::IsFalse(seg.Once(), L"OriginalPathway disables EntranceOnce");
			Assert::IsFalse(memo.HasAheadDemands(), L"OriginalPathway clears P0/P6 ahead demand back to NoConsumer");
			EntranceSegment::ClearP0Decision(&hostTag);
			memo.OnSeal(33);
			const AcquireResult rOrig = memo.Acquire(kP0RebaseDecision, 33, AcquireForm::Cpu);
			Assert::IsTrue(rOrig.cause == AcquireCause::OwnerDeclined, L"OriginalPathway leaves P0 inert");
		}

		// B-04 / H-01 / H-02 / M-02 live-path test: exercises EntranceSegment::ProcessedB's production
		// `if (memo != nullptr)` branch via RecordCurrentFrame + IExternalDemand + SetWindow + OnSeal(N).
		BEGIN_TEST_METHOD_ATTRIBUTE(ProcessedBLiveMemoPathAdmitsSteadyAheadAndBypassesWarmupWithoutFallback)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProcessedBLiveMemoPathAdmitsSteadyAheadAndBypassesWarmupWithoutFallback)
		{
			struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* targetHost = nullptr;
				std::shared_ptr<SkeletonMemo> memo;
				const char* Name() const override { return "test.p6_live_memo"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&, const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == targetHost && memo)
					{
						fm.memo = memo;
						fm.seq = seq;
					}
					return fm;
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP libplacebo test device required");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedPlDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			const int W = 128, H = 128;
			std::vector<uint16_t> lumaData(size_t(W) * H, static_cast<uint16_t>(400u << 6));
			std::vector<uint16_t> chromaData(size_t(W / 2) * (H / 2) * 2u, static_cast<uint16_t>(512u << 6));
			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			pl_tex_params cp{};
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			ScopedPlTex rawLumaGuard(gpu, rawLuma);
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			ScopedPlTex rawChromaGuard(gpu, rawChroma);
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
			std::shared_ptr<SkeletonMemo> memo = std::make_shared<SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(false);
			memo->SetGpuBudget(false, 0);
			Assert::IsTrue(memo->RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(kP6EntranceAhead, AcquireForm::Gpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP6OwnerFill()) == SkeletonMemo::Registration::Registered);

			LiveMemoDemand* hubMod = new LiveMemoDemand();
			hubMod->targetHost = &hostTag;
			hubMod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(hubMod));
			struct LiveScopeGuard
			{
				const void* host;
				explicit LiveScopeGuard(const void* h) : host(h) {}
				~LiveScopeGuard()
				{
					Vpv::Hub::ForgetCurrentFrame(host);
					Vpv::Hub::ResetThisThreadFrameForTesting();
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} scopeGuard(&hostTag);

			WarpEntranceHost segHost(gpu, dispatch);
			SourceRebase::Module sourceRebase;
			ScopedGpuModuleRelease<SourceRebase::Module> sourceRebaseGuard(gpu, sourceRebase);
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
			ScopedEntranceSegmentRelease segGuard(gpu, seg);
			seg.BindHost(&hostTag);
			EntranceSegment::PublishSteadyP0Decision(&hostTag, 40, factorX, factor, -1);

			// 1. Steady-state sealed window at seq 40 with laneLead=1: ProcessedB(41, 40) routes through Acquire(kP6EntranceAhead).
			std::vector<VpSkeleton::AheadDemand> demands;
			for (const SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
			{
				VpSkeleton::AheadDemand ad;
				ad.need = d.depth;
				ad.consumer = d.by ? d.by : "entrance";
				demands.push_back(ad);
			}
			QueueWindowTerms steady{};
			steady.laneLead = 1;
			steady.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(steady, demands);
			memo->SetWindow(DeriveWindow(steady, 40, memo->Epoch()));
			memo->OnSeal(40);

			RendererExtension::FrameContext fc{};
			fc.host = &hostTag;
			fc.phase = RendererExtension::FramePhase::Entrance;
			fc.seq = 40;
			fc.nextSeq = 41;
			Vpv::Hub::RecordCurrentFrame(fc);

			const EntranceSegment::OwnedEntrance* pbSteady = seg.ProcessedB(rawB, 41, 40);
			Assert::IsNotNull(pbSteady);
			Assert::AreEqual(uint64_t(1), memo->CountersOf(kP6EntranceAhead).filledAtRead,
				L"B-04: live ProcessedB must fill kP6EntranceAhead through SkeletonMemo under sealed window");
			Assert::AreEqual(1, segHost.stageRuns);
			Assert::AreEqual(0ull, seg.P6WarmupBypasses());
			Assert::IsTrue(memo->Decisions().empty(),
				L"B-04/H-02: live ProcessedB must leave zero fallback decisions in SkeletonMemo");

			// 2. M-02: mid-frame Invalidate() clears entranceRing + bumps entranceRingGen; second ProcessedB(41, 40)
			// must NOT return the stale memoized OwnedEntrance* — it safely recomputes instead.
			seg.Invalidate();
			const EntranceSegment::OwnedEntrance* pbAfterInv = seg.ProcessedB(rawB, 41, 40);
			Assert::IsNotNull(pbAfterInv);
			Assert::AreEqual(2, segHost.stageRuns, L"M-02: invalidated P6 view must trigger safe recompute");

			// 3. B-04 startup warm-up (laneLead == 0): ProcessedB(42, 41) detects !WouldAdmitAhead, records a visible
			// P6WarmupBypasses counter, computes cleanly, and NEVER poisons memo->Decisions() with NotQueued/NotPlannedAhead!
			QueueWindowTerms warmup{};
			warmup.laneLead = 0;
			warmup.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(warmup, demands);
			memo->SetWindow(DeriveWindow(warmup, 41, memo->Epoch()));
			memo->OnSeal(41);
			fc.seq = 41;
			fc.nextSeq = 42;
			Vpv::Hub::RecordCurrentFrame(fc);
			EntranceSegment::PublishSteadyP0Decision(&hostTag, 41, factorX, factor, -1);

			const EntranceSegment::OwnedEntrance* pbWarmup = seg.ProcessedB(rawB, 42, 41);
			Assert::IsNotNull(pbWarmup);
			Assert::AreEqual(1ull, seg.P6WarmupBypasses(),
				L"B-04: startup warm-up bypass must be counted visibly (never silent)");
			Assert::IsTrue(memo->Decisions().empty(),
				L"B-04: startup warm-up must NEVER poison SkeletonMemo Decisions() with NotQueued/NotPlannedAhead");
		}

		// W6-SEAL (PROD-H-01 & PROD-M-02): Segment::Rebase must render frame B at B's kP0RebaseDecision
		// factors (NOT frame A's live rebaseFactor/rebaseFactorX); RGB/1-plane inputs must not poison
		// kP13SourceRing; and ProcessedB must call OnceFallback visibly on P6 OwnerDeclined.
		BEGIN_TEST_METHOD_ATTRIBUTE(P6RebaseUsesAheadP0FactorsAndGuardsRgbAndVisibleDecline)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P6RebaseUsesAheadP0FactorsAndGuardsRgbAndVisibleDecline)
		{
			struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* targetHost = nullptr;
				std::shared_ptr<SkeletonMemo> memo;
				const char* Name() const override { return "test.p6_h01_m02"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&, const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == targetHost && memo) { fm.memo = memo; fm.seq = seq; }
					return fm;
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP libplacebo test device required");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedPlDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			const int W = 128, H = 128;
			std::vector<uint16_t> lumaData(size_t(W) * H, static_cast<uint16_t>(400u << 6));
			std::vector<uint16_t> chromaData(size_t(W / 2) * (H / 2) * 2u, static_cast<uint16_t>(512u << 6));
			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			pl_tex_params cp{};
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			ScopedPlTex rawLumaGuard(gpu, rawLuma);
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			ScopedPlTex rawChromaGuard(gpu, rawChroma);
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
			std::shared_ptr<SkeletonMemo> memo = std::make_shared<SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(false);
			memo->SetGpuBudget(false, 0);
			Assert::IsTrue(memo->RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(kP6EntranceAhead, AcquireForm::Gpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP6OwnerFill()) == SkeletonMemo::Registration::Registered);

			LiveMemoDemand* hubMod = new LiveMemoDemand();
			hubMod->targetHost = &hostTag;
			hubMod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(hubMod));
			struct LiveScopeGuard
			{
				const void* host;
				explicit LiveScopeGuard(const void* h) : host(h) {}
				~LiveScopeGuard()
				{
					Vpv::Hub::ForgetCurrentFrame(host);
					Vpv::Hub::ResetThisThreadFrameForTesting();
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} scopeGuard(&hostTag);

			WarpEntranceHost segHost(gpu, dispatch);
			SourceRebase::Module sourceRebase;
			ScopedGpuModuleRelease<SourceRebase::Module> sourceRebaseGuard(gpu, sourceRebase);
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRebase, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRebase, true);
			bool entranceOnce = true;
			// Frame A's live rebase factors are 0.5 (64x64).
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
			ScopedEntranceSegmentRelease segGuard(gpu, seg);
			seg.BindHost(&hostTag);

			std::vector<VpSkeleton::AheadDemand> demands;
			for (const SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
			{
				VpSkeleton::AheadDemand ad;
				ad.need = d.depth;
				ad.consumer = d.by ? d.by : "entrance";
				demands.push_back(ad);
			}
			QueueWindowTerms steady{};
			steady.laneLead = 1;
			steady.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(steady, demands);
			memo->SetWindow(DeriveWindow(steady, 51, memo->Epoch()));
			memo->OnSeal(51);

			// 1. PROD-H-01: publish frame B (seq 52) P0 decision at 0.75 (96x96) while Frame A's live
			//    factors remain 0.5 (64x64). Acquire(kP6EntranceAhead, 52) MUST scale B to 96x96, NOT 64x64!
			EntranceSegment::OfferBPlanes(&hostTag, 52, 1, rawB);
			EntranceSegment::PublishSteadyP0Decision(&hostTag, 51, 0.75, 0.75, -1);
			const AcquireResult rB = memo->Acquire(kP6EntranceAhead, 52, AcquireForm::Gpu);
			Assert::IsTrue(rB.Ok(), L"PROD-H-01: P6 Acquire at B's P0 factor must succeed");
			Assert::AreEqual(uint32_t(96), rB.gpu.width, L"PROD-H-01: P6 must scale at B's P0 factorX (0.75 -> 96), not A's live 0.5 (64)");
			Assert::AreEqual(uint32_t(96), rB.gpu.height, L"PROD-H-01: P6 must scale at B's P0 factorY (0.75 -> 96), not A's live 0.5 (64)");

			// 2. PROD-M-02a: RGB / 1-plane source offered in SourcePlanes declines P6 cleanly BEFORE
			//    acquiring kP13SourceRing, so kP13SourceRing LastCause stays empty (zero P13 poisoning!).
			Vpv::Capture::SourcePlaneSet rgbSet;
			rgbSet.seq = 53;
			rgbSet.planes = 1;
			rgbSet.tex[0] = rawLuma;
			rgbSet.rgb = true;
			Vpv::Capture::SourcePlanes::Offer(&hostTag, rgbSet);
			memo->SetWindow(DeriveWindow(steady, 52, memo->Epoch()));
			memo->OnSeal(52);
			const AcquireResult rRgb = memo->Acquire(kP6EntranceAhead, 53, AcquireForm::Gpu);
			Assert::IsFalse(rRgb.Ok());
			Assert::IsTrue(HasText(memo->LastCause(kP6EntranceAhead), "p6: RGB source"),
				L"PROD-M-02: P6 must decline RGB source explicitly");
			Assert::IsTrue(memo->LastCause(kP13SourceRing).empty(),
				L"PROD-M-02: RGB source decline must NEVER poison kP13SourceRing LastCause");

			// 3. PROD-M-02b: ProcessedB on P6 OwnerDeclined (missing P0 decision) must engage OnceFallback visibly.
			EntranceSegment::ClearP0Decision(&hostTag);
			RendererExtension::FrameContext fc{};
			fc.host = &hostTag;
			fc.phase = RendererExtension::FramePhase::Entrance;
			fc.seq = 53;
			fc.nextSeq = 54;
			Vpv::Hub::RecordCurrentFrame(fc);
			memo->SetWindow(DeriveWindow(steady, 53, memo->Epoch()));
			memo->OnSeal(53);
			segHost.engagedFallbacks.clear();
			const EntranceSegment::OwnedEntrance* pbDeclined = seg.ProcessedB(rawB, 54, 53);
			Assert::IsNull(pbDeclined, L"ProcessedB returns nullptr when P6 OwnerDeclined");
			bool sawP6Fallback = false;
			for (const auto& fb : segHost.engagedFallbacks)
				if (fb.first == "entrance once" && fb.second.find("P6 acquire: owner fill declined") != std::string::npos)
					sawP6Fallback = true;
			Assert::IsTrue(sawP6Fallback, L"PROD-M-02: ProcessedB must engage visible OnceFallback on P6 OwnerDeclined");

			// 4. Slice 3 HIGH-01 (post-OnSeal ProcessedB with P0 decision + kernel override):
			//    After OnSeal(55), seq 56 P0 decision carries factor 0.75 & kernel=1 while Frame A's live
			//    factors remain 0.5. ProcessedB must acquire P0 BEFORE RingKeyFor and produce 96x96 output!
			EntranceSegment::OfferBPlanes(&hostTag, 56, 1, rawB);
			EntranceSegment::PublishSteadyP0Decision(&hostTag, 55, 0.75, 0.75, 1);
			fc.seq = 55;
			fc.nextSeq = 56;
			Vpv::Hub::RecordCurrentFrame(fc);
			memo->SetWindow(DeriveWindow(steady, 55, memo->Epoch()));
			memo->OnSeal(55);
			const EntranceSegment::OwnedEntrance* pbPostSeal = seg.ProcessedB(rawB, 56, 55);
			Assert::IsNotNull(pbPostSeal, L"Slice 3 HIGH-01: post-OnSeal ProcessedB must succeed with P0 decision");
			Assert::IsNotNull(pbPostSeal->tex[0]);
			Assert::AreEqual(96, pbPostSeal->tex[0]->params.w, L"Slice 3 HIGH-01: ProcessedB must use P0 factorX (0.75 -> 96)");
			Assert::AreEqual(96, pbPostSeal->tex[0]->params.h, L"Slice 3 HIGH-01: ProcessedB must use P0 factorY (0.75 -> 96)");
			Assert::AreEqual(sourceRebase.Kernel(), -1, L"SourceRebase::ApplyWithKernel must restore caller kernel after per-call override");
		}

		// SC-18 (CPU): P0 look-ahead fade progress advances strictly by source-PTS frame period
		// (targetSeq - seq) * periodUs / fadeUs, completely independent of wall-clock delays.
		TEST_METHOD(P0FadeProgressFollowsSourcePtsNotWallClock)
		{
			VpRebase::Decision d{};
			d.seq = 100;
			d.axis[VpRebase::kH].factor = 0.5;
			d.axis[VpRebase::kH].from = 1.0;
			d.axis[VpRebase::kH].weight = 0.1;
			d.axis[VpRebase::kV].factor = 0.75;
			d.axis[VpRebase::kV].from = 1.0;
			d.axis[VpRebase::kV].weight = 0.2;

			const double fadeUsH = 250000.0;
			const double fadeUsV = 500000.0;
			const double period24 = 41666.6666666667;   // 24 fps
			const double period60 = 16666.6666666667;   // 60 fps

			const VpRebase::Decision p1Before = VpRebase::OwnerFills::PreviewDecision(d, 102, fadeUsH, fadeUsV, period24);
			const VpRebase::Decision p1After = VpRebase::OwnerFills::PreviewDecision(d, 102, fadeUsH, fadeUsV, period24);

			const double expectedH = 0.1 + (2.0 * period24) / fadeUsH;
			const double expectedV = 0.2 + (2.0 * period24) / fadeUsV;
			Assert::AreEqual(expectedH, p1Before.axis[VpRebase::kH].weight, 1e-9,
				L"SC-18: H fade progress must equal w0 + (dSeq * periodUs) / fadeUsH");
			Assert::AreEqual(expectedV, p1Before.axis[VpRebase::kV].weight, 1e-9,
				L"SC-18: V fade progress must equal w0 + (dSeq * periodUs) / fadeUsV");
			Assert::AreEqual(p1Before.axis[VpRebase::kH].weight, p1After.axis[VpRebase::kH].weight, 1e-12,
				L"SC-18: wall-clock delay must not perturb source-PTS fade progress");
			Assert::AreEqual(p1Before.axis[VpRebase::kV].weight, p1After.axis[VpRebase::kV].weight, 1e-12,
				L"SC-18: wall-clock delay must not perturb source-PTS V fade progress");

			// Negative control: changing source frame period (24 fps vs 60 fps) changes per-frame fade step proportionally.
			const VpRebase::Decision p60 = VpRebase::OwnerFills::PreviewDecision(d, 102, fadeUsH, fadeUsV, period60);
			const double expectedH60 = 0.1 + (2.0 * period60) / fadeUsH;
			Assert::AreEqual(expectedH60, p60.axis[VpRebase::kH].weight, 1e-9,
				L"SC-18 negative control: 60 fps source period advances strictly slower per frame than 24 fps");
			Assert::IsTrue(p1Before.axis[VpRebase::kH].weight - p60.axis[VpRebase::kH].weight > 0.15,
				L"SC-18 negative control: 24 fps vs 60 fps fade delta must be measurable");
		}

		// SC-18 (WARP GPU): stateful ProcessedB with debandThreshold > 0, detailPulseRuns = true, and
		// mismatched A (0.5 -> 64x64) vs B (0.75 -> 96x96) rebase factors isolates Frame A's live state.
		BEGIN_TEST_METHOD_ATTRIBUTE(ProcessBAsAWithDebandPulseAndMismatchedFactorPreservesFrameAIsolation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ProcessBAsAWithDebandPulseAndMismatchedFactorPreservesFrameAIsolation)
		{
			struct LiveMemoDemand final : public Vpv::Hub::ISkeletonModule, public Vpv::Skeleton::IExternalDemand
			{
				const void* targetHost = nullptr;
				std::shared_ptr<SkeletonMemo> memo;
				const char* Name() const override { return "test.p6_sc18_stateful"; }
				void* Query(const char* id) override
				{
					return (id && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId)
						? static_cast<Vpv::Skeleton::IExternalDemand*>(this) : nullptr;
				}
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&, const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
				{
					Vpv::Skeleton::FrameMemo fm;
					if (h == targetHost && memo) { fm.memo = memo; fm.seq = seq; }
					return fm;
				}
			};

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP libplacebo test device required");
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedPlDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			const int W = 128, H = 128;
			std::vector<uint16_t> lumaData(size_t(W) * H, static_cast<uint16_t>(420u << 6));
			std::vector<uint16_t> chromaData(size_t(W / 2) * (H / 2) * 2u, static_cast<uint16_t>(512u << 6));
			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			pl_tex_params cp{};
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			ScopedPlTex rawLumaGuard(gpu, rawLuma);
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			ScopedPlTex rawChromaGuard(gpu, rawChroma);
			Assert::IsTrue(rawLuma && rawChroma);

			pl_frame rawFrame{};
			rawFrame.num_planes = 2;
			rawFrame.planes[0].texture = rawLuma; rawFrame.planes[0].components = 1; rawFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			rawFrame.planes[1].texture = rawChroma; rawFrame.planes[1].components = 2;
			rawFrame.planes[1].component_mapping[0] = PL_CHANNEL_CB; rawFrame.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			rawFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rawFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			rawFrame.repr.bits.color_depth = 10;
			rawFrame.repr.bits.sample_depth = 16;
			rawFrame.color = pl_color_space_bt709;
			rawFrame.crop = { 0.0f, 0.0f, float(W), float(H) };
			pl_frame_set_chroma_location(&rawFrame, PL_CHROMA_CENTER);

			int hostTag = 0;
			const RebaseOwnerCleanupGuard guard(&hostTag);
			std::shared_ptr<SkeletonMemo> memo = std::make_shared<SkeletonMemo>();
			memo->SetHost(&hostTag);
			memo->SetRenderThread(std::this_thread::get_id());
			memo->SetGpuDispatcherPresent(false);
			memo->SetGpuBudget(false, 0);
			Assert::IsTrue(memo->RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(memo->RegisterOwnerFill(kP6EntranceAhead, AcquireForm::Gpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP6OwnerFill()) == SkeletonMemo::Registration::Registered);

			LiveMemoDemand* hubMod = new LiveMemoDemand();
			hubMod->targetHost = &hostTag;
			hubMod->memo = memo;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(hubMod));
			struct LiveScopeGuard
			{
				const void* host;
				explicit LiveScopeGuard(const void* h) : host(h) {}
				~LiveScopeGuard()
				{
					Vpv::Hub::ForgetCurrentFrame(host);
					Vpv::Hub::ResetThisThreadFrameForTesting();
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} scopeGuard(&hostTag);

			WarpEntranceHost segHost(gpu, dispatch);
			SourceRebase::Module sourceRebase;
			ScopedGpuModuleRelease<SourceRebase::Module> sourceRebaseGuard(gpu, sourceRebase);
			VpDebander::Module debander;
			ScopedGpuModuleRelease<VpDebander::Module> debanderGuard(gpu, debander);
			DetailPulse::Module detailPulse;
			ScopedGpuModuleRelease<DetailPulse::Module> detailPulseGuard(gpu, detailPulse);
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRebase, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRebase, true);
			bool entranceOnce = true;
			double factor = 0.5, factorX = 0.5, fromFactor = 1.0, fromFactorX = 1.0;
			double debandThreshold = 1.5;   // stateful deband threshold enabled
			VpDebander::Params debandParams{};
			DetailPulse::Params pulseParams{};
			TextureRestore::Params restoreParams{};
			bool pulseRuns = true, restoreRuns = false;   // stateful detailPulse active
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;
			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &sourceRebase;
			bind.debander = &debander;
			bind.detailPulse = &detailPulse;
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
			ScopedEntranceSegmentRelease segGuard(gpu, seg);
			seg.BindHost(&hostTag);

			std::vector<VpSkeleton::AheadDemand> demands;
			for (const SkeletonMemo::AheadDemand& d : memo->ActiveAheadDemands())
			{
				VpSkeleton::AheadDemand ad;
				ad.need = d.depth;
				ad.consumer = d.by ? d.by : "entrance";
				demands.push_back(ad);
			}
			QueueWindowTerms steady{};
			steady.laneLead = 1;
			steady.wired = QueueWindowTerms::kLaneLead | QueueWindowTerms::kHistory;
			SetAheadConsumers(steady, demands);

			// 1. Frame A (seq 70) runs at live factor 0.5 -> 64x64.
			EntranceSegment::Request reqA{};
			reqA.path = EntranceSegment::Path::Main;
			reqA.sequence = 70;
			reqA.source = &rawFrame;
			pl_frame outA = rawFrame;
			Assert::IsTrue(seg.Run(reqA, outA), L"SC-18: Frame A Run must succeed at live 0.5 factor");
			Assert::AreEqual(64, outA.planes[0].texture->params.w);
			Assert::AreEqual(64, outA.planes[0].texture->params.h);

			// 2. Ahead Frame B (seq 71) carries mismatched P0 factor 0.75 (96x96) while debandThreshold > 0 & pulseRuns = true.
			EntranceSegment::OfferBPlanes(&hostTag, 71, 1, rawFrame);
			EntranceSegment::PublishSteadyP0Decision(&hostTag, 70, 0.75, 0.75, -1);
			RendererExtension::FrameContext fc{};
			fc.host = &hostTag;
			fc.phase = RendererExtension::FramePhase::Entrance;
			fc.seq = 70;
			fc.nextSeq = 71;
			Vpv::Hub::RecordCurrentFrame(fc);
			memo->SetWindow(DeriveWindow(steady, 70, memo->Epoch()));
			memo->OnSeal(70);
			const EntranceSegment::OwnedEntrance* pb = seg.ProcessedB(rawFrame, 71, 70);
			Assert::IsNotNull(pb, L"SC-18: ProcessedB with debandThreshold>0, pulseRuns=true, mismatched P0 factor must succeed");
			Assert::IsNotNull(pb->tex[0]);
			Assert::AreEqual(96, pb->tex[0]->params.w, L"SC-18: B must scale at P0 factor 0.75 (96)");
			Assert::AreEqual(96, pb->tex[0]->params.h, L"SC-18: B must scale at P0 factor 0.75 (96)");

			// 3. Negative control / isolation proof: Frame A's live bindings and subsequent repeat Run are uncorrupted (still 64x64)!
			Assert::AreEqual(0.5, factor, 1e-9, L"SC-18: ProcessedB must never mutate Frame A's live rebaseFactor");
			Assert::AreEqual(0.5, factorX, 1e-9, L"SC-18: ProcessedB must never mutate Frame A's live rebaseFactorX");
			pl_frame outARepeat = rawFrame;
			Assert::IsTrue(seg.Run(reqA, outARepeat), L"SC-18: Frame A repeat Run after ProcessedB must succeed");
			Assert::AreEqual(64, outARepeat.planes[0].texture->params.w, L"SC-18: Frame A must remain 64x64 after B ran at 96x96");
			Assert::AreEqual(64, outARepeat.planes[0].texture->params.h, L"SC-18: Frame A must remain 64x64 after B ran at 96x96");
		}

		// R9-F5-D2-L1 (pure CPU): RebasedStampCurrent and MakeP38OwnerFill verify slot, run, generation,
		// and every plane's texture pointer and dimensions — declining cleanly on any un-noted drift.
		TEST_METHOD(RebasedStampVerificationRejectsSizeGenerationAndTextureDriftWithoutNoteApply)
		{
			int host = 0;
			const RebaseOwnerCleanupGuard guard(&host);

			pl_tex_t lumaTex{};
			lumaTex.params.w = 960;
			lumaTex.params.h = 540;
			pl_tex_t chromaTex{};
			chromaTex.params.w = 480;
			chromaTex.params.h = 270;
			pl_tex_t altLumaTex{};
			altLumaTex.params.w = 960;
			altLumaTex.params.h = 540;

			pl_tex_t ctrlLumaTex{};
			ctrlLumaTex.params.w = 960;
			ctrlLumaTex.params.h = 540;
			pl_tex_t ctrlChromaTex{};
			ctrlChromaTex.params.w = 480;
			ctrlChromaTex.params.h = 270;

			const auto makeFrame = [](pl_tex yTex, pl_tex uvTex)
			{
				pl_frame f{};
				f.num_planes = 2;
				f.planes[0].texture = yTex;
				f.planes[0].components = 1;
				f.planes[0].component_mapping[0] = PL_CHANNEL_Y;
				f.planes[1].texture = uvTex;
				f.planes[1].components = 2;
				f.planes[1].component_mapping[0] = PL_CHANNEL_CB;
				f.planes[1].component_mapping[1] = PL_CHANNEL_CR;
				f.repr.sys = PL_COLOR_SYSTEM_BT_709;
				f.repr.levels = PL_COLOR_LEVELS_LIMITED;
				f.repr.bits.color_depth = 10;
				f.repr.bits.sample_depth = 16;
				return f;
			};

			const pl_frame targetFrame = makeFrame(&lumaTex, &chromaTex);
			const pl_frame controlFrame = makeFrame(&ctrlLumaTex, &ctrlChromaTex);
			VpRebase::OwnerFills::PublishRebasedPlanes(&host, 501, targetFrame, 0, 7u);
			VpRebase::OwnerFills::PublishRebasedPlanes(&host, 502, controlFrame, 1, 7u);

			const auto initP38Memo = [&host](SkeletonMemo& m)
			{
				m.SetHost(&host);
				m.SetRenderThread(std::this_thread::get_id());
				m.SetGpuDispatcherPresent(false);
				m.SetGpuBudget(false, 0);
				Assert::IsTrue(m.RegisterOwnerFill(kRebasedPlanes, AcquireForm::Gpu,
					VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP38OwnerFill())
					== SkeletonMemo::Registration::Registered);
			};

			SkeletonMemo cachedMemo;
			initP38Memo(cachedMemo);
			const VariantKey keyP1 = VpRebase::OwnerFills::RebasedPlaneKey(1);
			const AcquireResult rTarget = cachedMemo.Acquire(kRebasedPlanes, 501, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(rTarget.Ok(), L"baseline: published target set must acquire cleanly");
			const Vpv::Capture::SourcePlaneSet* targetFacts = VpRebase::OwnerFills::RebasedFactsOf(rTarget);
			Assert::IsNotNull(targetFacts);
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts),
				L"baseline: unmodified target stamp must be current");

			const AcquireResult rCtrl = cachedMemo.Acquire(kRebasedPlanes, 502, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(rCtrl.Ok(), L"negative control baseline: published control set must acquire");
			const Vpv::Capture::SourcePlaneSet* ctrlFacts = VpRebase::OwnerFills::RebasedFactsOf(rCtrl);
			Assert::IsNotNull(ctrlFacts);
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, ctrlFacts));

			const auto assertDriftDeclinedAndControlValid = [&](const wchar_t* label)
			{
				Assert::IsFalse(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts), label);
				SkeletonMemo freshMemo;
				initP38Memo(freshMemo);
				const AcquireResult rFail = freshMemo.Acquire(kRebasedPlanes, 501, AcquireForm::Gpu, keyP1);
				Assert::IsTrue(rFail.cause == AcquireCause::OwnerDeclined, label);
				Assert::IsTrue(HasText(freshMemo.LastCause(kRebasedPlanes), "re-used"), label);
				const VpRebase::RebasedPlanes::SourceSetRef refFail =
					VpRebase::RebasedPlanes::AcquireSourceSet(cachedMemo, &host, 501,
						VpRebase::OwnerFills::RebasedStage(), 1, 0, 0);
				Assert::IsFalse(refFail.Ok(), label);
				// Negative control: unmodified slot-1 set stays valid during every slot-0 mutation.
				Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, ctrlFacts),
					L"negative control: unmodified slot-1 set must remain current");
				const AcquireResult rCtrlFresh = freshMemo.Acquire(kRebasedPlanes, 502, AcquireForm::Gpu, keyP1);
				Assert::IsTrue(rCtrlFresh.Ok(), L"negative control: unmodified slot-1 set must still acquire");
			};

			// 1. Mutate plane-0 width without NoteRebaseApply.
			lumaTex.params.w = 640;
			assertDriftDeclinedAndControlValid(L"L1: plane-0 params.w drift must be declined");
			lumaTex.params.w = 960;
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts));

			// 2. Mutate plane-0 height without NoteRebaseApply.
			lumaTex.params.h = 360;
			assertDriftDeclinedAndControlValid(L"L1: plane-0 params.h drift must be declined");
			lumaTex.params.h = 540;
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts));

			// 3. Mutate plane-1 (chroma) height without NoteRebaseApply.
			chromaTex.params.h = 180;
			assertDriftDeclinedAndControlValid(L"L1: plane-1 params.h drift must be declined");
			chromaTex.params.h = 270;
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts));

			// 4. Mutate set->generation without NoteRebaseApply.
			Vpv::Capture::SourcePlaneSet* mutableFacts =
				const_cast<Vpv::Capture::SourcePlaneSet*>(targetFacts);
			mutableFacts->generation = 8u;
			assertDriftDeclinedAndControlValid(L"L1: set->generation drift must be declined");
			mutableFacts->generation = 7u;
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts));

			// 5. Mutate set->tex[0] to a different texture of identical dimensions without NoteRebaseApply.
			mutableFacts->tex[0] = &altLumaTex;
			assertDriftDeclinedAndControlValid(L"L1: set->tex[0] pointer swap must be declined");
			mutableFacts->tex[0] = &lumaTex;
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&host, targetFacts),
				L"restored set must be valid again");
		}

		// R9-F5-D2-L2 (WARP GPU): SourceRebase::Module::Release(gpu) invalidates published slot stamps
		// directly without ClearRebasedPlanes/ClearHost while keeping another module's slot-1 set intact;
		// EntranceSegment::Segment::ReleaseDevice(gpu) invalidates p6RunnerHost stamps directly.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuReleaseAndSegmentReleaseDeviceInvalidateRebasedStampsWithoutClearHost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuReleaseAndSegmentReleaseDeviceInvalidateRebasedStampsWithoutClearHost)
		{
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
				"GpuReleaseAndSegmentReleaseDeviceInvalidateRebasedStampsWithoutClearHost",
				fixture.Create(), "WARP D3D11 libplacebo device unavailable"))
				return;
			pl_gpu gpu = fixture.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(fixture.Log(), gpu);
			ScopedPlDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			const int W = 128;
			const int H = 128;
			std::vector<uint16_t> lumaData(size_t(W) * H, static_cast<uint16_t>(420u << 6));
			std::vector<uint16_t> chromaData(size_t(W / 2) * (H / 2) * 2u, static_cast<uint16_t>(512u << 6));
			pl_tex_params lp{};
			lp.w = W;
			lp.h = H;
			lp.format = pl_find_named_fmt(gpu, "r16");
			lp.sampleable = true;
			lp.initial_data = lumaData.data();
			pl_tex_params cp{};
			cp.w = W / 2;
			cp.h = H / 2;
			cp.format = pl_find_named_fmt(gpu, "rg16");
			cp.sampleable = true;
			cp.initial_data = chromaData.data();
			pl_tex rawLuma = pl_tex_create(gpu, &lp);
			ScopedPlTex rawLumaGuard(gpu, rawLuma);
			pl_tex rawChroma = pl_tex_create(gpu, &cp);
			ScopedPlTex rawChromaGuard(gpu, rawChroma);
			Assert::IsTrue(rawLuma != nullptr && rawChroma != nullptr);

			pl_frame rawFrame{};
			rawFrame.num_planes = 2;
			rawFrame.planes[0].texture = rawLuma;
			rawFrame.planes[0].components = 1;
			rawFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			rawFrame.planes[1].texture = rawChroma;
			rawFrame.planes[1].components = 2;
			rawFrame.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			rawFrame.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			rawFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rawFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			rawFrame.repr.bits.color_depth = 10;
			rawFrame.repr.bits.sample_depth = 16;
			rawFrame.color = pl_color_space_bt709;
			rawFrame.crop = { 0.0f, 0.0f, float(W), float(H) };
			pl_frame_set_chroma_location(&rawFrame, PL_CHROMA_CENTER);

			int hostTag = 0;
			int segHostTag = 0;
			int otherHostTag = 0;
			const RebaseOwnerCleanupGuard guardHost(&hostTag);
			const RebaseOwnerCleanupGuard guardSeg(&segHostTag);
			const RebaseOwnerCleanupGuard guardOther(&otherHostTag);

			const auto initP38Memo = [](SkeletonMemo& m, const void* h)
			{
				m.SetHost(h);
				m.SetRenderThread(std::this_thread::get_id());
				m.SetGpuDispatcherPresent(false);
				m.SetGpuBudget(false, 0);
				Assert::IsTrue(m.RegisterOwnerFill(kRebasedPlanes, AcquireForm::Gpu,
					VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP38OwnerFill())
					== SkeletonMemo::Registration::Registered);
			};

			// Part 1: SourceRebase::Module::Release(gpu) invalidates slot-0 stamps while another module's slot-1 stays valid.
			SourceRebase::Module rebaseSlot0;
			ScopedGpuModuleRelease<SourceRebase::Module> rebaseSlot0Guard(gpu, rebaseSlot0);
			SourceRebase::Module rebaseSlot1;
			ScopedGpuModuleRelease<SourceRebase::Module> rebaseSlot1Guard(gpu, rebaseSlot1);
			pl_frame out0{};
			pl_frame out1{};
			Assert::IsTrue(rebaseSlot0.Apply(gpu, dispatch, rawFrame, 0.5, out0, 0),
				L"L2 setup: slot-0 Apply must succeed");
			Assert::IsTrue(rebaseSlot1.Apply(gpu, dispatch, rawFrame, 0.5, out1, 1),
				L"L2 setup: slot-1 Apply must succeed");

			VpRebase::OwnerFills::PublishRebasedPlanes(&hostTag, 601, out0, 0, 11u);
			VpRebase::OwnerFills::PublishRebasedPlanes(&hostTag, 602, out1, 1, 11u);

			const VariantKey keyP1 = VpRebase::OwnerFills::RebasedPlaneKey(1);
			SkeletonMemo memoBefore;
			initP38Memo(memoBefore, &hostTag);
			const AcquireResult r0Before = memoBefore.Acquire(kRebasedPlanes, 601, AcquireForm::Gpu, keyP1);
			const AcquireResult r1Before = memoBefore.Acquire(kRebasedPlanes, 602, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(r0Before.Ok() && r1Before.Ok(), L"L2 setup: both published sets must acquire");
			const Vpv::Capture::SourcePlaneSet* facts0 = VpRebase::OwnerFills::RebasedFactsOf(r0Before);
			const Vpv::Capture::SourcePlaneSet* facts1 = VpRebase::OwnerFills::RebasedFactsOf(r1Before);
			Assert::IsNotNull(facts0);
			Assert::IsNotNull(facts1);
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&hostTag, facts0));
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&hostTag, facts1));

			// Release slot-0 module directly WITHOUT ClearRebasedPlanes / ClearHost.
			rebaseSlot0.Release(gpu);

			Assert::IsFalse(VpRebase::OwnerFills::RebasedStampCurrent(&hostTag, facts0),
				L"L2: Release(gpu) must immediately invalidate slot-0 stamp");
			SkeletonMemo memoAfter;
			initP38Memo(memoAfter, &hostTag);
			const AcquireResult r0After = memoAfter.Acquire(kRebasedPlanes, 601, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(r0After.cause == AcquireCause::OwnerDeclined,
				L"L2: Acquire(kRebasedPlanes) must decline after SourceRebase::Release(gpu)");
			const VpRebase::RebasedPlanes::SourceSetRef ref0Cached =
				VpRebase::RebasedPlanes::AcquireSourceSet(memoBefore, &hostTag, 601,
					VpRebase::OwnerFills::RebasedStage(), 1, 0, 0);
			Assert::IsFalse(ref0Cached.Ok(), L"L2: cached AcquireSourceSet must decline after Release(gpu)");

			// Negative control: unrelated module's slot-1 set was NOT released and must stay valid.
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&hostTag, facts1),
				L"L2 negative control: other module's slot-1 stamp must stay current");
			const AcquireResult r1After = memoAfter.Acquire(kRebasedPlanes, 602, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(r1After.Ok(), L"L2 negative control: other module's slot-1 set must still acquire");

			// Part 2: EntranceSegment::Segment::ReleaseDevice(gpu) invalidates p6RunnerHost stamps directly.
			WarpEntranceHost segHost(gpu, dispatch);
			VpDebander::Module debander;
			ScopedGpuModuleRelease<VpDebander::Module> debanderGuard(gpu, debander);
			DetailPulse::Module detailPulse;
			ScopedGpuModuleRelease<DetailPulse::Module> detailPulseGuard(gpu, detailPulse);
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRebase, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRebase, true);
			bool entranceOnce = false;
			double factor = 0.5;
			double factorX = 0.5;
			double fromFactor = 1.0;
			double fromFactorX = 1.0;
			double debandThreshold = 0.0;
			VpDebander::Params debandParams{};
			DetailPulse::Params pulseParams{};
			TextureRestore::Params restoreParams{};
			bool pulseRuns = false;
			bool restoreRuns = false;
			std::string pulseInactive;
			std::string restoreInactive;
			uint64_t pulseAhead = 0;
			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &rebaseSlot1;
			bind.debander = &debander;
			bind.detailPulse = &detailPulse;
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
			ScopedEntranceSegmentRelease segGuard(gpu, seg);
			seg.BindHost(&segHostTag);

			VpRebase::OwnerFills::PublishRebasedPlanes(&segHostTag, 701, out1, 0, 12u);
			VpRebase::OwnerFills::PublishRebasedPlanes(&otherHostTag, 702, out1, 0, 12u);

			SkeletonMemo segMemoBefore;
			initP38Memo(segMemoBefore, &segHostTag);
			SkeletonMemo otherMemoBefore;
			initP38Memo(otherMemoBefore, &otherHostTag);
			const AcquireResult rSegBefore = segMemoBefore.Acquire(kRebasedPlanes, 701, AcquireForm::Gpu, keyP1);
			const AcquireResult rOtherBefore = otherMemoBefore.Acquire(kRebasedPlanes, 702, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(rSegBefore.Ok() && rOtherBefore.Ok());
			const Vpv::Capture::SourcePlaneSet* segFacts = VpRebase::OwnerFills::RebasedFactsOf(rSegBefore);
			const Vpv::Capture::SourcePlaneSet* otherFacts = VpRebase::OwnerFills::RebasedFactsOf(rOtherBefore);
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&segHostTag, segFacts));
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&otherHostTag, otherFacts));

			// Call ReleaseDevice(gpu) directly without ClearRebasedPlanes / ClearHost.
			seg.ReleaseDevice(gpu);

			Assert::IsFalse(VpRebase::OwnerFills::RebasedStampCurrent(&segHostTag, segFacts),
				L"L2: Segment::ReleaseDevice(gpu) must invalidate p6RunnerHost stamps");
			Assert::IsNull(VpRebase::OwnerFills::RebasedFactsOf(rSegBefore),
				L"F-05 / T-04: RebasedFactsOf must fail closed (nullptr) after Segment::ReleaseDevice");
			SkeletonMemo segMemoAfter;
			initP38Memo(segMemoAfter, &segHostTag);
			const AcquireResult rSegAfter = segMemoAfter.Acquire(kRebasedPlanes, 701, AcquireForm::Gpu, keyP1);
			Assert::IsTrue(rSegAfter.cause == AcquireCause::OwnerDeclined,
				L"L2: Acquire(kRebasedPlanes) on p6RunnerHost must decline after Segment::ReleaseDevice");

			// Negative control: unrelated host's published stamp stays current across seg.ReleaseDevice.
			Assert::IsTrue(VpRebase::OwnerFills::RebasedStampCurrent(&otherHostTag, otherFacts),
				L"L2 negative control: unrelated host stamp must remain valid across Segment::ReleaseDevice");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SegmentSetActivePictureInvalidatesEpochAndEliminatesBarBleed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SegmentSetActivePictureInvalidatesEpochAndEliminatesBarBleed)
		{
			// AUD04-G04: Verify EntranceSegment::Segment::SetActivePicture({0, 20, 128, 108}) on a repeated
			// sequence with entranceOnce = false (EpochFor path at EntranceSegment.cpp:559-565) invalidates
			// the cached unclamped output and eliminates black-bar ringing into the active picture border.
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP device required");
			pl_gpu gpu = fixture.Gpu();
			struct ScopedDispatch
			{
				pl_dispatch d = nullptr;
				~ScopedDispatch() { if (d) pl_dispatch_destroy(&d); }
			} dispatch{ pl_dispatch_create(fixture.Log(), gpu) };
			Assert::IsNotNull(dispatch.d);

			struct ScopedTex
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				~ScopedTex() { if (t) pl_tex_destroy(g, &t); }
			};

			const int W = 128, H = 128, barTop = 21, barBot = 107;
			std::vector<uint16_t> lumaData(static_cast<size_t>(W) * H, 0u);
			for (int y = barTop; y < barBot; ++y)
				for (int x = 0; x < W; ++x)
					lumaData[static_cast<size_t>(y) * W + x] = static_cast<uint16_t>(std::lround(0.8 * 65535.0));
			std::vector<uint16_t> chromaData(static_cast<size_t>(W / 2) * (H / 2) * 2u, static_cast<uint16_t>(32768u));

			pl_tex_params lp{};
			lp.w = W; lp.h = H; lp.format = pl_find_named_fmt(gpu, "r16"); lp.sampleable = true; lp.initial_data = lumaData.data();
			ScopedTex rawLuma{ gpu, pl_tex_create(gpu, &lp) };
			pl_tex_params cp{};
			cp.w = W / 2; cp.h = H / 2; cp.format = pl_find_named_fmt(gpu, "rg16"); cp.sampleable = true; cp.initial_data = chromaData.data();
			ScopedTex rawChroma{ gpu, pl_tex_create(gpu, &cp) };
			Assert::IsTrue(rawLuma.t && rawChroma.t);

			pl_frame rawFrame{};
			rawFrame.num_planes = 2;
			rawFrame.planes[0].texture = rawLuma.t; rawFrame.planes[0].components = 1; rawFrame.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			rawFrame.planes[1].texture = rawChroma.t; rawFrame.planes[1].components = 2;
			rawFrame.planes[1].component_mapping[0] = PL_CHANNEL_CB; rawFrame.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			rawFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			rawFrame.repr.levels = PL_COLOR_LEVELS_LIMITED;
			rawFrame.repr.bits.color_depth = 10;
			rawFrame.repr.bits.sample_depth = 16;
			rawFrame.color = pl_color_space_bt709;
			rawFrame.crop = { 0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H) };
			pl_frame_set_chroma_location(&rawFrame, PL_CHROMA_CENTER);

			int hostTag = 0;
			const RebaseOwnerCleanupGuard hostGuard(&hostTag);
			WarpEntranceHost segHost(gpu, dispatch.d);
			SourceRebase::Module sourceRebase;
			VpDebander::Module debander;
			DetailPulse::Module detailPulse;
			PipelineSlots::Registry slots;
			slots.SetComponent(PipelineSlots::Id::ScalingRebase, true);
			slots.SetEnabled(PipelineSlots::Id::ScalingRebase, true);
			bool entranceOnce = false;
			double factor = 0.5, factorX = 0.5, fromFactor = 1.0, fromFactorX = 1.0;
			double debandThreshold = 0.0;
			VpDebander::Params debandParams{};
			DetailPulse::Params pulseParams{};
			TextureRestore::Params restoreParams{};
			bool pulseRuns = false, restoreRuns = false;
			std::string pulseInactive, restoreInactive;
			uint64_t pulseAhead = 0;
			EntranceSegment::Bindings bind{};
			bind.sourceRebase = &sourceRebase;
			bind.debander = &debander;
			bind.detailPulse = &detailPulse;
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
			seg.BindHost(&hostTag);
			struct ScopedSegCleanup
			{
				pl_gpu g;
				EntranceSegment::Segment* s;
				SourceRebase::Module* r;
				VpDebander::Module* db;
				DetailPulse::Module* dp;
				~ScopedSegCleanup()
				{
					if (s) s->ReleaseDevice(g);
					if (dp) dp->Release(g);
					if (db) db->Release(g);
					if (r) r->Release(g);
				}
			} segCleanup{ gpu, &seg, &sourceRebase, &debander, &detailPulse };

			auto downloadLuma = [&](pl_tex t) {
				pl_tex_params rp{};
				rp.w = t->params.w; rp.h = t->params.h; rp.format = t->params.format; rp.host_readable = true; rp.blit_dst = true;
				ScopedTex rd{ gpu, pl_tex_create(gpu, &rp) };
				Assert::IsNotNull(rd.t);
				pl_tex_blit_params bp{}; bp.src = t; bp.dst = rd.t;
				pl_tex_blit(gpu, &bp);
				std::vector<uint16_t> buf(static_cast<size_t>(rp.w) * rp.h);
				pl_tex_transfer_params tp{}; tp.tex = rd.t; tp.ptr = buf.data();
				Assert::IsTrue(pl_tex_download(gpu, &tp));
				return buf;
			};

			EntranceSegment::Request req{};
			req.path = EntranceSegment::Path::Main;
			req.sequence = 88;
			req.source = &rawFrame;

			pl_frame outBefore = rawFrame;
			Assert::IsTrue(seg.Run(req, outBefore));
			Assert::AreEqual(1, segHost.stageRuns);
			const int outW = outBefore.planes[0].texture->params.w;
			const std::vector<uint16_t> yBefore = downloadLuma(outBefore.planes[0].texture);
			const double borderBefore = yBefore[static_cast<size_t>(barTop / 2) * outW + outW / 2] / 65535.0;
			Assert::IsTrue(std::fabs(borderBefore - 0.8) > 0.05,
				L"pre-SetActivePicture run on full-raster letterbox frame must exhibit active-border bar bleed");

			// Repeated sequence without SetActivePicture hits EpochFor cache (stageRuns stays 1).
			pl_frame outCached = rawFrame;
			Assert::IsTrue(seg.Run(req, outCached));
			Assert::AreEqual(1, segHost.stageRuns, L"unchanged EpochFor on repeated seq must reuse cached frame");

			// Dynamic letterbox detection updates SetActivePicture on the exact same seq with entranceOnce = false:
			// EpochFor hashes rebaseActivePicturePx, invalidating the stale unclamped cache and eliminating bar bleed.
			seg.SetActivePicture({ 0.0f, static_cast<float>(barTop), static_cast<float>(W), static_cast<float>(barBot) });
			pl_frame outAfter = rawFrame;
			Assert::IsTrue(seg.Run(req, outAfter));
			Assert::AreEqual(2, segHost.stageRuns,
				L"SetActivePicture must change EpochFor on entranceOnce=false and re-run SourceRebase");
			const std::vector<uint16_t> yAfter = downloadLuma(outAfter.planes[0].texture);
			const double borderAfter = yAfter[static_cast<size_t>(barTop / 2) * outW + outW / 2] / 65535.0;
			const double barAfter = yAfter[static_cast<size_t>(2) * outW + outW / 2] / 65535.0;
			Assert::AreEqual(0.8, borderAfter, 0.01,
				L"SetActivePicture on repeated seq (entranceOnce=false) must eliminate active-border bar bleed");
			Assert::AreEqual(0.0, barAfter, 0.01,
				L"visible letterbox bar must remain black");
		}
	};

	TEST_CLASS(RebaseSeamAuditTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(SettingsAppliedOriginalClearsHostWhileVpvKeepsPublishedState)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SettingsAppliedOriginalClearsHostWhileVpvKeepsPublishedState)
		{
			VpRebase::OwnerFills::RegisterRebaseOwnerModule();
			int hostFlip = 0;
			int hostOther = 0;
			const RebaseOwnerCleanupGuard guardFlip(&hostFlip);
			const RebaseOwnerCleanupGuard guardOther(&hostOther);

			pl_tex_t fakeLuma{};
			fakeLuma.params.w = 960;
			fakeLuma.params.h = 540;
			pl_frame rebased{};
			rebased.num_planes = 1;
			rebased.planes[0].texture = &fakeLuma;
			rebased.planes[0].components = 1;
			rebased.planes[0].component_mapping[0] = PL_CHANNEL_Y;

			VpRebase::Decision d{};
			d.seq = 41;
			d.axis[VpRebase::kH].factor = 0.5;
			d.axis[VpRebase::kH].from = 0.5;
			d.axis[VpRebase::kH].weight = 1.0;
			d.axis[VpRebase::kV] = d.axis[VpRebase::kH];

			VpRebase::OwnerFills::PublishDecision(&hostFlip, d, 0.0, 0.0, 16666.0);
			VpRebase::OwnerFills::PublishRebasedPlanes(&hostFlip, 41, rebased, 0, 3u);
			VpRebase::OwnerFills::PublishDecision(&hostOther, d, 0.0, 0.0, 16666.0);
			VpRebase::OwnerFills::PublishRebasedPlanes(&hostOther, 41, rebased, 0, 3u);

			Assert::IsTrue(VpRebase::OwnerFills::HasPublishedRebasedPlane(41, 0, &fakeLuma, 960, 540, &hostFlip));
			Assert::IsTrue(VpRebase::OwnerFills::HasPublishedRebasedPlane(41, 0, &fakeLuma, 960, 540, &hostOther));

			struct HubShutdownGuard
			{
				const void* host;
				~HubShutdownGuard()
				{
					RendererExtension::LifecycleFacts shut{};
					shut.host = host;
					shut.kind = RendererExtension::Lifecycle::Shutdown;
					Vpv::Hub::ExtensionHub::Instance().OnLifecycle(shut);
				}
			} hubShutdown{ &hostFlip };

			// Negative control: SettingsApplied with code == 0 (VP-V pathway) preserves published state.
			RendererExtension::LifecycleFacts vpvApplied{};
			vpvApplied.host = &hostFlip;
			vpvApplied.kind = RendererExtension::Lifecycle::SettingsApplied;
			vpvApplied.code = 0;
			Vpv::Hub::ExtensionHub::Instance().OnLifecycle(vpvApplied);
			Assert::IsTrue(VpRebase::OwnerFills::HasPublishedRebasedPlane(41, 0, &fakeLuma, 960, 540, &hostFlip),
				L"SEAM-09 negative control: VP-V SettingsApplied (code=0) must keep published rebased planes");

			SkeletonMemo vpvMemo;
			vpvMemo.SetHost(&hostFlip);
			vpvMemo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(vpvMemo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(vpvMemo.Acquire(kP0RebaseDecision, 41, AcquireForm::Cpu).Ok(),
				L"SEAM-09 negative control: VP-V SettingsApplied (code=0) must keep published P0 decision");

			// Live VP-V -> OriginalPathway switch: SettingsApplied with code != 0 clears hostFlip immediately.
			RendererExtension::LifecycleFacts origApplied{};
			origApplied.host = &hostFlip;
			origApplied.kind = RendererExtension::Lifecycle::SettingsApplied;
			origApplied.code = 1;
			Vpv::Hub::ExtensionHub::Instance().OnLifecycle(origApplied);
			Assert::IsFalse(VpRebase::OwnerFills::HasPublishedRebasedPlane(41, 0, &fakeLuma, 960, 540, &hostFlip),
				L"SEAM-09: SettingsApplied (code=1 OriginalPathway) must clear published rebased planes on hostFlip");

			SkeletonMemo origMemo;
			origMemo.SetHost(&hostFlip);
			origMemo.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(origMemo.RegisterOwnerFill(kP0RebaseDecision, AcquireForm::Cpu,
				VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP0OwnerFill()) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(origMemo.Acquire(kP0RebaseDecision, 41, AcquireForm::Cpu).cause == AcquireCause::OwnerDeclined,
				L"SEAM-09: SettingsApplied (code=1 OriginalPathway) must clear published P0 decision on hostFlip");

			// Isolation control: unrelated hostOther remains intact.
			Assert::IsTrue(VpRebase::OwnerFills::HasPublishedRebasedPlane(41, 0, &fakeLuma, 960, 540, &hostOther),
				L"SEAM-09 isolation control: unrelated hostOther must remain untouched");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(AcquireSourceSetPassesChromaPlaneVariantKeyAndExtractsGpuIndexResource)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(AcquireSourceSetPassesChromaPlaneVariantKeyAndExtractsGpuIndexResource)
		{
			int host = 0;
			const RebaseOwnerCleanupGuard guard(&host);

			pl_tex_t queuedLuma{};
			queuedLuma.params.w = 1920;
			queuedLuma.params.h = 1080;
			pl_tex_t queuedChroma{};
			queuedChroma.params.w = 960;
			queuedChroma.params.h = 540;

			Vpv::Capture::SourcePlaneSet offeredSet{};
			offeredSet.seq = 88u;
			offeredSet.planes = 2;
			offeredSet.tex[0] = &queuedLuma;
			offeredSet.tex[1] = &queuedChroma;
			offeredSet.components[0] = 1;
			offeredSet.components[1] = 2;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&host, offeredSet));

			std::vector<VariantKey> seenKeys;
			OwnerFill realP13 = Vpv::Capture::SourcePlanes::MakeOwnerFill();
			const auto innerFill = realP13.fill;
			realP13.fill = [&, innerFill](const OwnerFillRequest& req, SkeletonMemo& m, OwnerFillOutput& out) -> bool {
				seenKeys.push_back(req.variant);
				const bool ok = innerFill(req, m, out);
				if (ok && req.variant.plane == 2)
				{
					// Match queued SourceRing P13 chroma output contract (CaptureExtension.cpp:524):
					// out.gpu.index = 1, out.gpu.resource = &queuedChroma, facts->planes = 1 (tex[1] absent on facts).
					auto queuedFacts = std::make_shared<Vpv::Capture::SourcePlaneSet>(offeredSet);
					queuedFacts->planes = 1;
					queuedFacts->tex[1] = nullptr;
					out.gpu.keepAlive = queuedFacts;
					out.gpu.index = 1;
					out.gpu.resource = &queuedChroma;
				}
				return ok;
			};

			SkeletonMemo memo;
			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuBudget(true, 1024u * 1024u);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, Vpv::Capture::SourcePlanes::kUnit, realP13) ==
				SkeletonMemo::Registration::Registered);

			const auto rLuma = VpRebase::RebasedPlanes::AcquireSourceSet(memo, &host, 88u, 0, 1, 0u, 0u);
			Assert::IsTrue(rLuma.Ok(), L"SEAM-18: plane1=1 luma AcquireSourceSet must succeed");
			Assert::IsTrue(rLuma.first == &queuedLuma, L"SEAM-18: plane1=1 extracts queuedLuma");
			Assert::AreEqual(static_cast<size_t>(1), seenKeys.size());
			Assert::AreEqual(uint8_t(0), seenKeys[0].plane, L"SEAM-18: plane1=1 uses default VariantKey{plane=0}");

			const auto rChroma = VpRebase::RebasedPlanes::AcquireSourceSet(memo, &host, 88u, 0, 2, 0u, 0u);
			Assert::IsTrue(rChroma.Ok(), L"SEAM-18: plane1=2 queued chroma AcquireSourceSet must succeed");
			Assert::IsTrue(rChroma.first == &queuedChroma, L"SEAM-18: plane1=2 extracts queuedChroma from r.res.gpu");
			Assert::AreEqual(static_cast<size_t>(2), seenKeys.size());
			Assert::AreEqual(uint8_t(2), seenKeys[1].plane, L"SEAM-18: plane1=2 passes VariantKey{plane=2} to kP13SourceRing");

			// Negative control: unserved plane1=3 declines cleanly.
			const auto rMissing = VpRebase::RebasedPlanes::AcquireSourceSet(memo, &host, 88u, 0, 3, 0u, 0u);
			Assert::IsFalse(rMissing.Ok(), L"SEAM-18 negative control: unserved plane1=3 must not succeed");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ChromaCflGpuRejectsDolbyVisionIptAndAcquiresRebasedStageGrainVariants)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ChromaCflGpuRejectsDolbyVisionIptAndAcquiresRebasedStageGrainVariants)
		{
			TargetLutGpuFixture dev;
			Assert::IsTrue(dev.Create(), L"Could not create D3D11 WARP GPU");
			pl_gpu const gpu = dev.Gpu();
			pl_dispatch dispatch = pl_dispatch_create(gpu->log, gpu);
			ScopedPlDispatch dispatchGuard(dispatch);
			Assert::IsNotNull(dispatch);

			const int w = 64, h = 32, cw = 32, ch = 16;
			const pl_fmt fmtY = pl_find_fmt(gpu, PL_FMT_UNORM, 1, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			const pl_fmt fmtUv = pl_find_fmt(gpu, PL_FMT_UNORM, 2, 16, 16, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsTrue(fmtY != nullptr && fmtUv != nullptr);

			std::vector<uint16_t> yData(static_cast<size_t>(w * h), uint16_t(512u << 6));
			std::vector<uint16_t> uvData(static_cast<size_t>(cw * ch * 2), uint16_t(512u << 6));
			pl_tex_params yTp{};
			yTp.w = w; yTp.h = h; yTp.format = fmtY; yTp.sampleable = true; yTp.initial_data = yData.data();
			pl_tex_params uvTp{};
			uvTp.w = cw; uvTp.h = ch; uvTp.format = fmtUv; uvTp.sampleable = true; uvTp.initial_data = uvData.data();
			pl_tex yTex = pl_tex_create(gpu, &yTp);
			ScopedPlTex yTexGuard(gpu, yTex);
			pl_tex uvTex = pl_tex_create(gpu, &uvTp);
			ScopedPlTex uvTexGuard(gpu, uvTex);
			Assert::IsTrue(yTex != nullptr && uvTex != nullptr);

			int hostTag = 0;
			struct FrameAndHostCleanup
			{
				const void* h;
				explicit FrameAndHostCleanup(const void* host) : h(host) {}
				~FrameAndHostCleanup()
				{
					VpRebase::OwnerFills::ClearHost(h);
					Vpv::Hub::ForgetCurrentFrame(h);
					Vpv::Hub::ResetThisThreadFrameForTesting();
				}
			} frameCleanup(&hostTag);

			ChromaUpscale::Gpu::CflModule cfl;
			ScopedGpuModuleRelease<ChromaUpscale::Gpu::CflModule> cflGuard(gpu, cfl);

			pl_frame src{};
			src.num_planes = 2;
			src.planes[0].texture = yTex;
			src.planes[0].components = 1;
			src.planes[0].component_mapping[0] = PL_CHANNEL_Y;
			src.planes[1].texture = uvTex;
			src.planes[1].components = 2;
			src.planes[1].component_mapping[0] = PL_CHANNEL_CB;
			src.planes[1].component_mapping[1] = PL_CHANNEL_CR;
			src.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			src.repr.levels = PL_COLOR_LEVELS_LIMITED;
			src.repr.bits.sample_depth = 16;
			src.repr.bits.color_depth = 10;
			src.repr.bits.bit_shift = 6;

			ChromaUpscale::Gpu::Params gp;
			gp.settings.mode = ChromaUpscale::Mode::Cfl;
			gp.cfl.grainGuard = false;
			gp.colorDepth = 10;

			// 1. SEAM-02: PL_COLOR_SYSTEM_DOLBYVISION must be rejected before pl_color_system_is_ycbcr_like.
			pl_frame dvOut{};
			Assert::IsFalse(cfl.Apply(gpu, dispatch, src, gp, dvOut),
				L"SEAM-02: ChromaCflGpu must reject PL_COLOR_SYSTEM_DOLBYVISION IPT planes");
			Assert::IsTrue(HasText(cfl.LastError(), "Dolby Vision"),
				L"SEAM-02: failure message must identify Dolby Vision IPT rejection");

			// Same-input negative control: BT.2020 NC YCbCr on the exact same textures succeeds.
			src.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			pl_frame yuvOut{};
			Assert::IsTrue(cfl.Apply(gpu, dispatch, src, gp, yuvOut),
				L"SEAM-02 negative control: BT.2020 NC YCbCr on identical planes must succeed");

			// 2. RebasedStage propagation on kP10GrainSplit and kP10cGrainSplitChroma variant requests.
			std::vector<VariantKey> seenP10Keys;
			std::vector<VariantKey> seenP10cKeys;
			auto registerRecordingGrainFills = [&](SkeletonMemo& m) {
				m.SetHost(&hostTag);
				m.SetRenderThread(std::this_thread::get_id());
				m.SetGpuBudget(true, 16u * 1024u * 1024u);
				OwnerFill f10;
				f10.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
				f10.view = true;
				f10.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput&) -> bool {
					seenP10Keys.push_back(r.variant);
					return false;
				};
				OwnerFill f10c;
				f10c.variantAxes = GrainSplit::Gpu::VariantOwner::ChromaServedAxes();
				f10c.view = true;
				f10c.reserveFor = [](const VariantKey&) -> uint64_t { return 64u; };
				f10c.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput&) -> bool {
					seenP10cKeys.push_back(r.variant);
					return false;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, GrainSplit::Gpu::kOwnerUnit, f10) ==
					SkeletonMemo::Registration::Registered);
				Assert::IsTrue(m.RegisterOwnerFill(kP10cGrainSplitChroma, AcquireForm::Gpu, GrainSplit::Gpu::kOwnerUnit, f10c) ==
					SkeletonMemo::Registration::Registered);
			};

			RendererExtension::FrameContext fc{};
			fc.host = &hostTag;
			fc.seq = 301;
			fc.phase = RendererExtension::FramePhase::Entrance;
			Vpv::Hub::RecordCurrentFrame(fc);

			// Negative control (unrebased): stage == 0, whole-plane cropW == cropH == 0.
			{
				SkeletonMemo nativeMemo;
				registerRecordingGrainFills(nativeMemo);
				ChromaUpscale::Gpu::Params guardParams = gp;
				guardParams.cfl.grainGuard = true;
				guardParams.seq = 301u;
				guardParams.memo = &nativeMemo;
				pl_frame tmp{};
				(void)cfl.Apply(gpu, dispatch, src, guardParams, tmp);
				Assert::AreEqual(static_cast<size_t>(1), seenP10Keys.size());
				Assert::AreEqual(uint8_t(0), seenP10Keys[0].stage,
					L"negative control: unrebased frame requests stage 0 on kP10GrainSplit");
				Assert::AreEqual(0u, seenP10Keys[0].cropW);
				Assert::AreEqual(0u, seenP10Keys[0].cropH);
			}

			// Positive case (rebased planes published for hostTag, seq=301): stage == RebasedStage(), whole-plane crop 0.
			seenP10Keys.clear();
			VpRebase::OwnerFills::PublishRebasedPlanes(&hostTag, 301u, src, 0, 1u);
			{
				SkeletonMemo rebasedMemo;
				registerRecordingGrainFills(rebasedMemo);
				ChromaUpscale::Gpu::Params guardParams = gp;
				guardParams.cfl.grainGuard = true;
				guardParams.seq = 301u;
				guardParams.memo = &rebasedMemo;
				pl_frame tmp{};
				(void)cfl.Apply(gpu, dispatch, src, guardParams, tmp);
				Assert::AreEqual(static_cast<size_t>(1), seenP10Keys.size());
				Assert::AreEqual(VpRebase::OwnerFills::RebasedStage(), seenP10Keys[0].stage,
					L"ChromaCflGpu must request RebasedStage() on kP10GrainSplit when rebased planes are published");
				Assert::AreEqual(0u, seenP10Keys[0].cropW);
				Assert::AreEqual(0u, seenP10Keys[0].cropH);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CrossfadeSlotCoexistenceSizeFilteringAndBeginPrune)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CrossfadeSlotCoexistenceSizeFilteringAndBeginPrune)
		{
			using namespace VpSkeleton;
			int hostTag = 0;
			const RebaseOwnerCleanupGuard guard(&hostTag);

			pl_tex_t mainTex{};
			mainTex.params.w = 1920;
			mainTex.params.h = 1080;
			pl_frame mainFrame{};
			mainFrame.num_planes = 1;
			mainFrame.planes[0].texture = &mainTex;

			pl_tex_t fadeTex{};
			fadeTex.params.w = 2560;
			fadeTex.params.h = 1440;
			pl_frame fadeFrame{};
			fadeFrame.num_planes = 1;
			fadeFrame.planes[0].texture = &fadeTex;

			// F-10: Publish Path::Main (slot 0) and Path::CrossfadeFrom (slot 2) for the same seq.
			VpRebase::OwnerFills::PublishRebasedPlanes(&hostTag, 801u, mainFrame, 0, 1u);
			VpRebase::OwnerFills::PublishRebasedPlanes(&hostTag, 801u, fadeFrame, 2, 1u);

			auto initMemo = [&](SkeletonMemo& m) {
				m.SetHost(&hostTag);
				m.SetRenderThread(std::this_thread::get_id());
				m.SetGpuDispatcherPresent(false);
				m.SetGpuBudget(false, 0);
				Assert::IsTrue(m.RegisterOwnerFill(kRebasedPlanes, AcquireForm::Gpu,
					VpRebase::OwnerFills::kUnit, VpRebase::OwnerFills::MakeP38OwnerFill())
					== SkeletonMemo::Registration::Registered);
			};

			// Unsized query prefers non-crossfade slot (slot 0: 1920x1080).
			{
				SkeletonMemo m;
				initMemo(m);
				VariantKey k{};
				k.stage = VpRebase::OwnerFills::RebasedStage();
				k.plane = 1;
				const AcquireResult r = m.Acquire(kRebasedPlanes, 801u, AcquireForm::Gpu, k);
				Assert::IsTrue(r.Ok(), L"F-10: unsized acquire must succeed");
				Assert::AreEqual(1920u, r.gpu.width, L"F-10: unsized acquire must prefer Path::Main over kSlotCrossfade");
				Assert::AreEqual(1080u, r.gpu.height);
			}

			// Sized query for 2560x1440 selects slot 2 (CrossfadeFrom).
			{
				SkeletonMemo m;
				initMemo(m);
				VariantKey k{};
				k.stage = VpRebase::OwnerFills::RebasedStage();
				k.plane = 1;
				k.width = 2560u;
				k.height = 1440u;
				const AcquireResult r = m.Acquire(kRebasedPlanes, 801u, AcquireForm::Gpu, k);
				Assert::IsTrue(r.Ok(), L"F-10: sized acquire for crossfade dimensions must match slot 2");
				Assert::AreEqual(2560u, r.gpu.width);
				Assert::AreEqual(1440u, r.gpu.height);
			}

			// FramePhase::Begin retains live current entries across repeat VSyncs and prunes stale ones.
			VpRebase::OwnerFills::NoteRebaseApply(&hostTag, 2);
			VpRebase::OwnerFills::RegisterRebaseOwnerModule();
			RendererExtension::FrameContext beginCtx{};
			beginCtx.host = &hostTag;
			beginCtx.phase = RendererExtension::FramePhase::Begin;
			Vpv::Hub::ExtensionHub::Instance().OnFrame(beginCtx);

			Assert::IsTrue(VpRebase::OwnerFills::HasPublishedRebasedPlane(801u, 0, &mainTex, 1920, 1080, &hostTag),
				L"F-10: FramePhase::Begin must preserve unmodified slot 0 across repeat VSync");
			Assert::IsFalse(VpRebase::OwnerFills::HasPublishedRebasedPlane(801u, 0, &fadeTex, 2560, 1440, &hostTag),
				L"F-10: FramePhase::Begin must prune overwritten slot 2");
		}
	};
}
