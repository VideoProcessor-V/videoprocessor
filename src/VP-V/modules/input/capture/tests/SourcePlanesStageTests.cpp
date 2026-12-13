// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

// CB slice 18 S1 (coreplan-CB-18-edgemap.md S1; lead14/design-EDGEMAP-DOMAIN-AXIS.md rev 2 s2a): P13 STAGE PICTURES. A stage
// picture offered with SourcePlanes::OfferStage is served through Acquire(kP13SourceRing, seq, Gpu, StageKey(stage, w, h,
// ordinal)) as a VIEW (0 bytes), frame-scoped, render thread only; size and ordinal tell pictures apart; every decline says
// why; the table is bounded and a refusal is counted. CPU only (textures are plain structs), single process, bounded.

#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <memory>
#include <string>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SourcePlanesStageTestsNs
{
	using namespace VpSkeleton;
	using Vpv::Capture::SourcePlanes;
	using Vpv::Capture::StagePicture;

	bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

	const uint8_t kStage = 5;   // any non-zero stage id (the X5 offer uses StageAfter(the PipelineSlots id))

	StagePicture Picture(uint64_t seq, uint16_t ordinal, pl_tex tex)
	{
		StagePicture p;
		p.seq = seq;
		p.stage = kStage;
		p.ordinal = ordinal;
		p.tex = tex;
		p.system = PL_COLOR_SYSTEM_BT_709;
		p.primaries = PL_COLOR_PRIM_BT_709;
		p.origin = "test stage";
		return p;
	}

	struct SourcePlanesHostGuard
	{
		const void* host;
		~SourcePlanesHostGuard() { SourcePlanes::Forget(host); }
	};

	struct SourceRingFeedGuard
	{
		const void* host;
		std::shared_ptr<Vpv::Capture::SourceRing> ring;
		~SourceRingFeedGuard()
		{
			SourceRingFeeds::Unregister(host);
			if (ring)
			{
				ring->SetWanted(false);
				ring->ReleaseGraveyard();
			}
		}
	};

	TEST_CLASS(SourcePlanesStageTests)
	{
	public:
		TEST_METHOD(StagePictureServedBySizeAndOrdinalFrameScoped)
		{
			int host = 0;
			SourcePlanesHostGuard hostGuard{ &host };
			pl_tex_t full{}, half{}, rerender{};
			full.params.w = 64;
			full.params.h = 48;
			half.params.w = 32;
			half.params.h = 24;
			rerender.params.w = 64;
			rerender.params.h = 48;

			SkeletonMemo m;
			m.SetHost(&host);
			m.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered, L"P13 owner = input/capture");
			Assert::IsTrue(SourcePlanes::OfferStage(&host, Picture(7, 0, &full)), L"the full picture offered");
			Assert::IsTrue(SourcePlanes::OfferStage(&host, Picture(7, 0, &half)), L"a half-size picture of the same frame offered");
			Assert::IsTrue(SourcePlanes::OfferStage(&host, Picture(7, 1, &rerender)), L"a re-render (ordinal 1) offered");
			Assert::IsTrue(SourcePlanes::OfferStage(&host, Picture(7, 1, &rerender)), L"a second offer of one key replaces the first");
			Assert::IsTrue(SourcePlanes::CountersOf(&host).stageCurrent == 3, L"three distinct stage pictures held");

			// Served as a view by stage + size + ordinal; no dispatcher and no ledger grant needed.
			const AcquireResult a = m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 64, 48, 0));
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.gpu.resource == &full && a.gpu.bytes == 0 && a.gpu.width == 64
				&& a.gpu.height == 48, L"the full picture, a 0-byte view");
			const StagePicture* facts = SourcePlanes::FactsOfStage(a);
			Assert::IsTrue(facts != nullptr && facts->seq == 7 && facts->system == PL_COLOR_SYSTEM_BT_709
				&& facts->primaries == PL_COLOR_PRIM_BT_709 && std::string(facts->origin) == "test stage", L"the stage facts come with the view");
			Assert::IsTrue(SourcePlanes::FactsOf(a) == nullptr, L"a stage result is not a source-plane set");
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 32, 24, 0)).gpu.resource == &half,
				L"the size tells the half-size picture from the full one");
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 64, 48, 1)).gpu.resource == &rerender,
				L"the ordinal tells a re-render from the first picture");
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 64, 48, 0)).status == AcquireStatus::Reused
				&& m.GpuBytes() == 0, L"reused, 0 bytes");

			// Declines say why.
			const AcquireResult other = m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage + 1, 64, 48, 0));
			Assert::IsTrue(other.cause == AcquireCause::OwnerDeclined && Has(m.LastCause(kP13SourceRing), "stage not offered this frame"),
				L"another stage: not offered, said so");
			const AcquireResult wrongSize = m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 48, 48, 0));
			Assert::IsTrue(wrongSize.cause == AcquireCause::OwnerDeclined && Has(m.LastCause(kP13SourceRing), "stage not offered this frame"),
				L"a size nobody offered: declined");
			VariantKey twoPlanes = SourcePlanes::StageKey(kStage, 64, 48, 0);
			twoPlanes.plane = 2;
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, twoPlanes).cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "stage picture has one plane"), L"a second plane of a stage picture: declined");
			VariantKey sizeOnly;
			sizeOnly.width = 64;
			sizeOnly.height = 48;
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, sizeOnly).cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "size / ordinal only with a stage"), L"size without a stage: declined, said so");
			VariantKey cropped = SourcePlanes::StageKey(kStage, 64, 48, 0);
			cropped.cropW = 16;
			cropped.cropH = 16;
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, cropped).cause == AcquireCause::VariantUndeclared,
				L"the crop axis is not served (a whole-picture view)");

			// Frame scope: the next seal releases the views, the next Begin drops the offers.
			SourcePlanes::BeginFrame(&host);
			m.OnSeal(8);
			Assert::IsTrue(m.MemoCount() == 0, L"frame-scoped views released at the next seal");
			Assert::IsTrue(SourcePlanes::CountersOf(&host).stageCurrent == 0, L"the offers dropped at the next Begin");
			const AcquireResult gone = m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 64, 48, 0));
			Assert::IsTrue(gone.cause == AcquireCause::FrameReleased || (gone.cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "stage not offered this frame")), L"the previous frame's picture is not served again");

			// Off the render thread: refused.
			SourcePlanes::OfferStage(&host, Picture(9, 0, &full));
			AcquireResult off;
			std::thread t([&]() { off = m.Acquire(kP13SourceRing, 9, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 64, 48, 0)); });
			t.join();
			Assert::IsTrue(off.cause == AcquireCause::WrongThread, L"render thread only");
			SourcePlanes::Forget(&host);
		}

		TEST_METHOD(StageTableBoundedRefusalCounted)
		{
			int host = 0;
			SourcePlanesHostGuard hostGuard{ &host };
			pl_tex_t tex{};
			tex.params.w = 16;
			tex.params.h = 16;
			Assert::IsFalse(SourcePlanes::OfferStage(&host, Picture(3, 0, nullptr)), L"no texture: not offered");
			StagePicture noStage = Picture(3, 0, &tex);
			noStage.stage = 0;
			Assert::IsFalse(SourcePlanes::OfferStage(&host, noStage), L"stage 0 is not a stage picture");
			for (uint16_t i = 0; i < uint16_t(SourcePlanes::kMaxStageOffers); ++i)
				Assert::IsTrue(SourcePlanes::OfferStage(&host, Picture(3, i, &tex)), L"within the bound: offered");
			Assert::IsFalse(SourcePlanes::OfferStage(&host, Picture(3, uint16_t(SourcePlanes::kMaxStageOffers), &tex)), L"over the bound: refused");
			const SourcePlanes::Counters c = SourcePlanes::CountersOf(&host);
			Assert::IsTrue(c.stageRefused == 1 && c.stageCurrent == SourcePlanes::kMaxStageOffers && c.stageOffered == SourcePlanes::kMaxStageOffers,
				L"the refusal is counted");
			Assert::IsTrue(c.current == 0 && c.refused == 0, L"the source-frame offers are untouched");
			SourcePlanes::Forget(&host);
		}

		// W5-4a (G5 / G8 / SA10 / P-08):
		//   1. SourcePlanes::SourceBitsOf reports canonical 8/10/12-bit source depth even on 16-bit containers (0 on stage / declined).
		//   2. Case (i) render-frame views stay Scope::Frame, 0 bytes, and succeed when gpu == nullptr (no dispatcher / no grant, MEMO-T9).
		//   3. Case (ii) queued-frame lookup uses non-mutating SourceRing::PeekAttached (leaving EarlyUploadHandoff::Take intact),
		//      declines chroma ahead visibly ("p13: chroma ahead not built"), and retains zero raw-slot references (SA10).
		TEST_METHOD(SourcePlanesServeZeroByteFrameViewsCarrySourceBitsAndPeekRingWithoutConsuming)
		{
			int host = 0;
			SourcePlanesHostGuard hostGuard{ &host };
			pl_tex_t lumaTex{}, chromaTex{};
			lumaTex.params.w = 1920;
			lumaTex.params.h = 1080;
			chromaTex.params.w = 960;
			chromaTex.params.h = 540;

			SkeletonMemo m;
			m.SetHost(&host);
			m.SetRenderThread(std::this_thread::get_id());
			// MEMO-T9 negative control: no GPU dispatcher, no VRAM grant, and no GPU device attached (req.gpu == nullptr).
			m.SetGpuDispatcherPresent(false);
			m.SetGpuBudget(false, 0);
			m.SetGpuDevice(nullptr);
			Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);

			pl_frame img{};
			img.num_planes = 2;
			img.planes[0].texture = &lumaTex;
			img.planes[0].components = 1;
			img.planes[1].texture = &chromaTex;
			img.planes[1].components = 2;
			img.repr.sys = PL_COLOR_SYSTEM_BT_709;
			img.repr.levels = PL_COLOR_LEVELS_LIMITED;
			img.repr.bits.sample_depth = 16;   // 16-bit container (e.g. P010 / R16): color_depth must win, never container/link bits

			for (int depth : { 8, 10, 12 })
			{
				const uint64_t seq = uint64_t(10 + depth);
				SourcePlanes::BeginFrame(&host);
				m.OnSeal(seq);
				img.repr.bits.color_depth = depth;
				Assert::IsTrue(SourcePlanes::OfferFrame(&host, seq, 1, img));

				const AcquireResult rLuma = m.Acquire(kP13SourceRing, seq, AcquireForm::Gpu);
				Assert::IsTrue(rLuma.status == AcquireStatus::FilledAtRead && rLuma.gpu.resource == &lumaTex
					&& rLuma.gpu.bytes == 0 && m.GpuBytes() == 0, L"Case (i) 0-byte view succeeds with req.gpu == nullptr");
				Assert::AreEqual(depth, SourcePlanes::SourceBitsOf(rLuma), L"G8: canonical 8/10/12-bit source depth preserved");
				const Vpv::Capture::SourcePlaneSet* facts = SourcePlanes::FactsOf(rLuma);
				Assert::IsTrue(facts != nullptr && facts->sourceBits == depth && !facts->rgb && !facts->fullRange);

				VariantKey p2;
				p2.plane = 2;
				const AcquireResult rChroma = m.Acquire(kP13SourceRing, seq, AcquireForm::Gpu, p2);
				Assert::IsTrue(rChroma.Ok() && rChroma.gpu.resource == &chromaTex && rChroma.gpu.bytes == 0,
					L"offered render-frame chroma view is served at 0 bytes");
			}

			// Negative controls for SourceBitsOf & Case (i): stage views, missing planes, RGB luma, and next-seal expiry.
			Assert::IsTrue(SourcePlanes::OfferStage(&host, Picture(30, 0, &lumaTex)));
			const AcquireResult rStage = m.Acquire(kP13SourceRing, 30, AcquireForm::Gpu, SourcePlanes::StageKey(kStage, 1920, 1080, 0));
			Assert::IsTrue(rStage.Ok());
			Assert::AreEqual(0, SourcePlanes::SourceBitsOf(rStage), L"negative control: stage picture has no source-plane bit depth");

			VariantKey p3;
			p3.plane = 3;
			const AcquireResult rAbsent = m.Acquire(kP13SourceRing, 22, AcquireForm::Gpu, p3);
			Assert::IsTrue(rAbsent.cause == AcquireCause::OwnerDeclined && Has(m.LastCause(kP13SourceRing), "plane absent"));
			Assert::AreEqual(0, SourcePlanes::SourceBitsOf(rAbsent), L"negative control: unavailable AcquireResult returns 0 bits");

			pl_frame rgbImg = img;
			rgbImg.repr.sys = PL_COLOR_SYSTEM_RGB;
			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 31, 1, rgbImg));
			const AcquireResult rRgb = m.Acquire(kP13SourceRing, 31, AcquireForm::Gpu);
			Assert::IsTrue(rRgb.cause == AcquireCause::OwnerDeclined && Has(m.LastCause(kP13SourceRing), "RGB source has no luma plane"));

			SourcePlanes::BeginFrame(&host);
			m.OnSeal(40);
			Assert::AreEqual(size_t(0), m.MemoCount(), L"Case (i) Scope::Frame views expire on next BeginFrame + OnSeal");

			// Case (ii) queued-frame non-mutating PeekAttached, chroma ahead visible decline, and SA10 zero raw-slot retention.
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);
			QueueWindowTerms terms;
			terms.renderAhead = 1;
			terms.history = 1;
			terms.laneLead = 3;
			terms.aheadNeed = 3;
			terms.aheadNeedBy = "p13 test";
			terms.wired = QueueWindowTerms::kRenderAhead | QueueWindowTerms::kHistory | QueueWindowTerms::kLaneLead | QueueWindowTerms::kAheadNeed;
			const QueueWindow win = DeriveWindow(terms, 40, m.Epoch());
			ring->Board().Publish(win);
			m.SetWindow(win);
			SourceRingFeeds::Register(&host, ring);
			SourceRingFeedGuard feedGuard{ &host, ring };

			std::shared_ptr<EarlyUploadHandoff> handoff = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoff->BeginUpload());
			std::shared_ptr<int> fakeSlot = std::make_shared<int>(77);
			handoff->Finish(fakeSlot);

			std::shared_ptr<Vpv::Capture::PayloadExtension> payload = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload->earlyHandoff = handoff;
			payload->rawEncoding = VideoFrameEncoding::P010;
			payload->rawRowBytes = 3840 * 2;
			payload->earlyHeight = 2160;
			AheadFrame af;
			af.seq = 42;
			af.width = 3840;
			af.height = 2160;
			af.extension = std::static_pointer_cast<void>(payload);
			ring->Update(&af, 1);
			payload.reset();

			Vpv::Capture::SourceRing::Entry peekEntry;
			EarlyUploadHandoff::State obsState = EarlyUploadHandoff::State::Pending;
			bool foundInRing = false;
			std::shared_ptr<void> peeked = ring->PeekAttached(42, m.Epoch(), peekEntry, &obsState, &foundInRing);
			Assert::IsTrue(foundInRing && obsState == EarlyUploadHandoff::State::Attached && peeked == fakeSlot);
			peeked.reset();

			VariantKey chromaAheadKey;
			chromaAheadKey.plane = 2;
			const AcquireResult rChromaAhead = m.Acquire(kP13SourceRing, 42, AcquireForm::Gpu, chromaAheadKey);
			Assert::IsTrue(rChromaAhead.cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "p13: chroma ahead not built"),
				L"queued chroma ahead declines visibly");

			const AcquireResult rQueuedNoGrant = m.Acquire(kP13SourceRing, 42, AcquireForm::Gpu);
			Assert::IsTrue(rQueuedNoGrant.cause == AcquireCause::OwnerDeclined);
#if defined(_WIN64)
			Assert::IsTrue(Has(m.LastCause(kP13SourceRing), "p13: no GPU context or VRAM grant for queued unpack"),
				L"negative control: Case (ii) queued unpack without GPU grant declines visibly while Case (i) succeeded");
#endif
			Assert::AreEqual(long(2), fakeSlot.use_count(),
				L"SA10: raw slot reference is held strictly by test local + EarlyUploadHandoff (0 retained by ring or memo)");

			EarlyUploadHandoff::Outcome takeOutcome{};
			bool firstTake = false;
			Assert::IsTrue(handoff->Take(&takeOutcome, &firstTake) == fakeSlot
				&& firstTake && takeOutcome == EarlyUploadHandoff::Outcome::Early,
				L"PeekAttached left queued frame's first Take intact for render");
			bool secondTake = true;
			Assert::IsTrue(handoff->Take(&takeOutcome, &secondTake) == fakeSlot && !secondTake,
				L"negative control: a mutating Take consumes firstTake");

			SourceRingFeeds::Unregister(&host);
			ring->SetWanted(false);
			ring->ReleaseGraveyard();
			SourcePlanes::Forget(&host);
		}

		// W5-SEAL-FIX (H-01): HubBootstrap registers SourcePlanesModule BEFORE SkeletonModule so Entrance offers the
		// render frame before SkeletonModule::RunDeferredLive queries P13, preventing premature Entry::Declined latching.
		TEST_METHOD(HubBootstrapOrdersSourcePlanesBeforeSkeletonEntranceWithoutDeclinedLatch)
		{
			// 1. Pin real HubBootstrap registration order: HubBootstrap.cpp expands VPV_HUB_MODULE_TABLE from
			//    HubBootstrap.h, where SourcePlanesModule strictly precedes SkeletonModule.
			const std::string bootCpp = SettingsTestSupport::ReadFile(
				SettingsTestSupport::RepoRoot() + "src\\VP-V\\core\\hub\\HubBootstrap.cpp");
			Assert::IsFalse(bootCpp.empty(), L"HubBootstrap.cpp readable");
			Assert::IsTrue(bootCpp.find("VPV_HUB_MODULE_TABLE(") != std::string::npos,
				L"H-01: HubBootstrap.cpp must expand VPV_HUB_MODULE_TABLE");
			const std::string bootHdr = SettingsTestSupport::ReadFile(
				SettingsTestSupport::RepoRoot() + "src\\VP-V\\core\\hub\\HubBootstrap.h");
			Assert::IsFalse(bootHdr.empty(), L"HubBootstrap.h readable");
			const size_t tableStart = bootHdr.find("#define VPV_HUB_MODULE_TABLE(");
			Assert::IsTrue(tableStart != std::string::npos, L"H-01: VPV_HUB_MODULE_TABLE defined in HubBootstrap.h");
			const size_t posPlanes = bootHdr.find("Vpv::Capture::RegisterSourcePlanesModule", tableStart);
			const size_t posSkel = bootHdr.find("Vpv::Skeleton::RegisterSkeletonModule", tableStart);
			Assert::IsTrue(posPlanes != std::string::npos && posSkel != std::string::npos && posPlanes < posSkel,
				L"H-01: HubBootstrap VPV_HUB_MODULE_TABLE must register SourcePlanesModule before SkeletonModule");

			// 2. Runtime proof: offering frame N at Entrance BEFORE Acquire(kP13SourceRing, N) serves Case (i) with
			//    canonical 12-bit sourceBits; negative control proves inverted order permanently latches Entry::Declined!
			int host = 0;
			SourcePlanesHostGuard hostGuard{ &host };
			pl_tex_t yTex{};
			yTex.params.w = 1920;
			yTex.params.h = 1080;
			pl_frame f{};
			f.num_planes = 1;
			f.planes[0].texture = &yTex;
			f.planes[0].components = 1;
			f.repr.bits.color_depth = 12;
			f.repr.bits.sample_depth = 16;
			f.repr.bits.bit_shift = 4;

			SkeletonMemo m;
			m.SetHost(&host);
			m.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);

			// Positive control (correct Entrance order: OfferFrame -> Acquire): succeeds with canonical 12-bit sourceBits!
			SourcePlanes::BeginFrame(&host);
			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 50u, 1, f));
			const AcquireResult okRes = m.Acquire(kP13SourceRing, 50u, AcquireForm::Gpu);
			Assert::IsTrue(okRes.Ok(), L"H-01: offering before Entrance Acquire succeeds on Case (i)");
			Assert::AreEqual(12, SourcePlanes::SourceBitsOf(okRes), L"Case (i) carries canonical 12-bit sourceBits");

			// Negative control (old inverted order: Acquire before OfferFrame): latches Entry::Declined even after OfferFrame!
			SourcePlanes::BeginFrame(&host);
			const AcquireResult earlyMiss = m.Acquire(kP13SourceRing, 51u, AcquireForm::Gpu);
			Assert::IsTrue(earlyMiss.cause == AcquireCause::OwnerDeclined, L"negative control: pre-offer Acquire declines");
			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 51u, 1, f));
			const AcquireResult latchedMiss = m.Acquire(kP13SourceRing, 51u, AcquireForm::Gpu);
			Assert::IsTrue(latchedMiss.cause == AcquireCause::OwnerDeclined,
				L"negative control: premature pre-offer Acquire latches Entry::Declined for remainder of frame");

			SourcePlanes::Forget(&host);
		}
	};
}
