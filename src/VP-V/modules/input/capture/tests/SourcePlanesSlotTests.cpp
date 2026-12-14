// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CFA-3A P13-AHEAD-VIEWS (p3-audit/cf-a-spec.md "CFA-3A"; OD:1176; MO-11): P13 serves source planes in the POST-PRESENT SLOT of
// render frame N (SkeletonModule OnAfterPresent / SpareHost), so the P3 slot work (LaneAheadSpareWork) can Acquire its pair:
//   (a) the frame just rendered: its plane set is kept for the slot (scope "Slot": a view of the same texture, no copy) and
//       dropped at the next Begin; counted by the contract Vpv::Capture::SourcePlanes::SlotScopedCount(host);
//   (b) every queued frame whose early upload is attached (Case (ii)), with the slot's GPU context; every remaining decline
//       names its cause (exact strings: "p13: no GPU context or VRAM grant for queued unpack", "p13: chroma ahead not built",
//       "p13: no VRAM grant for queued unpack").
// The phases are driven in the live host order (LvrHostAccess.inl: Begin :2303, Entrance :3568, AfterRender, AfterPresent
// :3747 before the next Begin) through the P13 owner's hub observer (SourcePlanesModule, an ISkeletonModule); the memo is
// sealed after the observer's Begin as SkeletonModule does (HubBootstrap registers SourcePlanesModule first, H-01).
// CPU classes: textures are plain structs (no device). GPU class: WARP unless VP_TEST_GPU=hardware (TargetLutGpuFixture);
// it skips (says SKIP) only when no D3D11 device can be made.
#include "pch.h"
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/gpu/OwnerGpuDevice.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/input/capture/EarlyUploadHandoff.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>
#include <VP-V/modules/drive/led_measure/NativeReadback.h>
#include <AnalysisLumaSource.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SourcePlanesSlotTestsNs
{
	using namespace VpSkeleton;
	using Vpv::Capture::SourcePlanes;
	namespace RE = RendererExtension;

	bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

	// The queue window of the slot rigs: render frame `current`, two frames queued ahead (the P3 pair of the slot).
	// Same terms as SourcePlanesStageTests' Case (ii) rig (renderAhead 1, history 1, lane lead 3, ahead need 3).
	QueueWindow SlotWindow(uint64_t current, uint64_t epoch, const char* by)
	{
		QueueWindowTerms terms;
		terms.renderAhead = 1;
		terms.history = 1;
		terms.laneLead = 3;
		terms.aheadNeed = 3;
		terms.aheadNeedBy = by;
		terms.wired = QueueWindowTerms::kRenderAhead | QueueWindowTerms::kHistory | QueueWindowTerms::kLaneLead | QueueWindowTerms::kAheadNeed;
		return DeriveWindow(terms, current, epoch);
	}

	// The P13 owner (real SourcePlanes::MakeOwnerFill) on a memo with no dispatcher and no grant (as SourcePlanesStageTests),
	// and the P13 hub observer driven through the live phase order of one render frame.
	struct SlotRig
	{
		const void* host;
		pl_tex_t luma{}, chroma{};
		SkeletonMemo m;
		Vpv::Capture::SourcePlanesModule module;

		explicit SlotRig(const void* h) : host(h)
		{
			luma.params.w = 64;
			luma.params.h = 36;
			chroma.params.w = 32;
			chroma.params.h = 18;
			m.SetHost(host);
			m.SetRenderThread(std::this_thread::get_id());
			m.SetGpuDispatcherPresent(false);
			m.SetGpuBudget(false, 0);
			m.SetGpuDevice(nullptr);
			Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered, L"P13 owner = input/capture");
		}
		~SlotRig() { SourcePlanes::Forget(host); }

		// Begin of render frame n: the observer first (drops the previous frame's offers), then the memo seal (SkeletonModule).
		void Begin(uint64_t n)
		{
			RE::FrameContext c;
			c.host = host;
			c.phase = RE::FramePhase::Begin;
			c.seq = int64_t(n);
			module.OnFrame(c);
			m.OnSeal(n);
		}
		// Entrance of render frame n: the host's image (two planes: luma + chroma of a YUV source, 10-bit in 16-bit words).
		void Entrance(uint64_t n)
		{
			pl_frame image{};
			image.num_planes = 2;
			image.planes[0].texture = &luma;
			image.planes[0].components = 1;
			image.planes[1].texture = &chroma;
			image.planes[1].components = 2;
			image.repr.sys = PL_COLOR_SYSTEM_BT_709;
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;
			image.repr.bits.color_depth = 10;
			image.repr.bits.sample_depth = 16;
			RE::FrameContext c;
			c.host = host;
			c.phase = RE::FramePhase::Entrance;
			c.seq = int64_t(n);
			c.generation = 1;
			c.image = &image;
			module.OnFrame(c);
		}
		void AfterRender(uint64_t n)
		{
			RE::DrawJob job;
			job.rendered = true;
			RE::FrameContext c;
			c.host = host;
			c.phase = RE::FramePhase::AfterRender;
			c.seq = int64_t(n);
			c.generation = 1;
			c.phaseData = &job;
			module.OnFrame(c);
		}
		// R12 AfterPresent of render frame n (NoExtras: rendered + submitted): the post-present slot of n opens here.
		void AfterPresent(uint64_t n)
		{
			RE::PresentContext p;
			p.kind = RE::AfterPresentKind::NoExtras;
			p.rendered = true;
			p.submitted = true;
			RE::FrameContext c;
			c.host = host;
			c.phase = RE::FramePhase::AfterPresent;
			c.seq = int64_t(n);
			c.generation = 1;
			c.phaseData = &p;
			module.OnAfterPresent(c, p);
			m.NotePresented(n);   // SkeletonModule::OnAfterPresent feeds the presented seq (QKP B)
		}
		// One whole render frame up to its post-present slot.
		void RenderAndPresent(uint64_t n)
		{
			Begin(n);
			Entrance(n);
			AfterRender(n);
			AfterPresent(n);
		}
		AcquireResult Acquire(uint64_t n, uint8_t plane = 0)
		{
			VariantKey v;
			v.plane = plane;
			return m.Acquire(kP13SourceRing, n, AcquireForm::Gpu, v);
		}
		std::string Cause() const { return m.LastCause(kP13SourceRing); }
	};

	// A queued frame of the source ring: its early-upload hand-off and its capture payload (P010, 64x36).
	struct QueuedFrame
	{
		uint64_t seq = 0;
		std::shared_ptr<EarlyUploadHandoff> handoff = std::make_shared<EarlyUploadHandoff>();
		AheadFrame Frame() const
		{
			std::shared_ptr<Vpv::Capture::PayloadExtension> payload = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload->earlyHandoff = handoff;
			payload->rawEncoding = VideoFrameEncoding::P010;
			payload->rawRowBytes = 64 * 2;
			payload->earlyHeight = 36;
			AheadFrame af;
			af.seq = seq;
			af.width = 64;
			af.height = 36;
			af.extension = std::static_pointer_cast<void>(payload);
			return af;
		}
	};

	// Restores the VP-V pathway of a host even when an assertion throws (the hub's pathway table is process-wide).
	struct OriginalPathwayScope
	{
		const void* host;
		explicit OriginalPathwayScope(const void* h) : host(h)
		{
			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(host, true), L"the Original pathway recorded");
		}
		~OriginalPathwayScope() { Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(host, false); }
	};

	TEST_CLASS(SourcePlanesSlotTests)
	{
	public:
		// (a) In the post-present slot of render frame N the just-rendered frame is served (its plane set kept for the slot:
		// SlotScopedCount 1, a view of the same textures, 0 bytes); the next Begin drops it (negative control).
		// Fails on base: SourcePlanes::SlotScopedCount does not exist (the slot-scoped plane set is not built: C2039 at compile).
		// Negative control / production mutation: drop the slot-scoped set at AfterRender or AfterPresent instead of at the next
		// Begin -> the slot's chroma Acquire (a key first asked in the slot) declines "p13: seq not offered this frame" and
		// SlotScopedCount reads 0; keep it past the next Begin -> SlotScopedCount reads 1 (or 2 in the second slot).
		TEST_METHOD(JustRenderedFrameServedInItsPostPresentSlotAndDroppedAtNextBegin)
		{
			static int hostKey = 0;   // a host address of this test only
			SlotRig r(&hostKey);

			// Positive control (Case (i), unchanged): the render frame is served during its render.
			r.Begin(40);
			r.Entrance(40);
			const AcquireResult atRender = r.Acquire(40);
			Assert::IsTrue(atRender.Ok() && atRender.gpu.resource == &r.luma && atRender.gpu.bytes == 0, L"render frame served at render");
			r.AfterRender(40);
			r.AfterPresent(40);

			// The slot of frame 40: one plane set kept (the frame just rendered; this rig offers no other frame).
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"the just-rendered frame's plane set is kept for its slot");
			const AcquireResult slotLuma = r.Acquire(40);
			Assert::IsTrue(slotLuma.Ok() && slotLuma.gpu.resource == &r.luma && slotLuma.gpu.bytes == 0,
				(L"slot: luma of the just-rendered frame served as a view; cause: " + std::wstring(r.Cause().begin(), r.Cause().end())).c_str());
			const Vpv::Capture::SourcePlaneSet* facts = SourcePlanes::FactsOf(slotLuma);
			Assert::IsTrue(facts != nullptr && facts->seq == 40 && facts->sourceBits == 10, L"slot: the frame's own facts come with the view");
			// A key first asked IN the slot (no memo spot from the render): the owner fill itself must find the kept set.
			const AcquireResult slotChroma = r.Acquire(40, 2);
			Assert::IsTrue(slotChroma.Ok() && slotChroma.gpu.resource == &r.chroma && slotChroma.gpu.bytes == 0,
				(L"slot: a plane first asked in the slot is served from the kept set; cause: "
					+ std::wstring(r.Cause().begin(), r.Cause().end())).c_str());
			Assert::IsTrue(r.m.GpuBytes() == 0, L"views only: 0 bytes, no texture made");

			// Negative control: the next Begin ends the slot of 40 and drops its set.
			r.Begin(41);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 0u, L"the next Begin drops the slot-scoped set");
			// Luma: no set and no queued entry for 40 -> FrameReleased or the named "not offered" decline. Chroma: no set -> the fill
			// takes the queued-frame route, where chroma is declined by name (either way, not served).
			const AcquireResult goneLuma = r.Acquire(40);
			Assert::IsTrue(!goneLuma.Ok() && (goneLuma.cause == AcquireCause::FrameReleased
				|| (goneLuma.cause == AcquireCause::OwnerDeclined && Has(r.Cause(), "p13: seq not offered this frame"))),
				L"after the next Begin the previous frame's luma is not served from the slot set");
			const AcquireResult goneChroma = r.Acquire(40, 2);
			Assert::IsTrue(!goneChroma.Ok() && goneChroma.gpu.resource != &r.chroma,
				L"after the next Begin the previous frame's chroma is not served from the slot set");

			// The next slot keeps exactly its own frame (no accumulation across slots: derived bar = 1 frame rendered per slot).
			r.Entrance(41);
			r.AfterRender(41);
			r.AfterPresent(41);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"the second slot keeps only its own frame");
			Assert::IsTrue(r.Acquire(41).Ok(), L"the second slot serves its frame");

			// Teardown (GpuReleased / Shutdown forget the host): nothing kept.
			SourcePlanes::Forget(&hostKey);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 0u, L"Forget leaves no slot-scoped set");
		}

		// (b) In the slot of N, queued frames are Case (ii); a queued frame that cannot be served declines with its named cause, and
		// none of them is counted as slot-scoped (queued planes are memo-owned Window spots, not kept views).
		// Fails on base: SlotScopedCount does not exist (C2039). The decline causes below already exist on base and are pinned here so
		// the slot change keeps them exact (spec CFA-3A: "a queued seq without an attached upload declines with the exact cause").
		// Production mutations caught: a pending upload served or reported as "seq not offered"; chroma ahead built or silent (the
		// P3 matcher reads luma only, VectorEngine.cpp Acquire(kP13SourceRing, seq, Gpu) with the default plane); a queued unpack
		// attempted without a GPU context; the raw early-upload slot retained by the ring or memo (SA10).
		TEST_METHOD(QueuedFramesInThePostPresentSlotDeclineWithTheirNamedCause)
		{
			static int hostKey = 0;
			SlotRig r(&hostKey);
			r.Begin(40);
			const QueueWindow win = SlotWindow(40, r.m.Epoch(), "cfa-3a slot test");
			r.m.SetWindow(win);
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			struct CpuSlotRingGuard
			{
				const void* host;
				std::shared_ptr<Vpv::Capture::SourceRing>& ringRef;
				~CpuSlotRingGuard()
				{
					SourceRingFeeds::Unregister(host);
					if (ringRef)
					{
						ringRef->SetWanted(false);
						ringRef->ReleaseGraveyard();
					}
					SourcePlanes::Forget(host);
				}
			} ringGuard{ &hostKey, ring };
			ring->SetWanted(true);
			ring->Board().Publish(win);
			SourceRingFeeds::Register(&hostKey, ring);

			QueuedFrame pending;   // 41: the conversion thread is still uploading
			pending.seq = 41;
			Assert::IsTrue(pending.handoff->BeginUpload(), L"upload of 41 started");
			QueuedFrame attached;   // 42: the upload finished and attached (a slot with no pool: never read without a GPU context)
			attached.seq = 42;
			Assert::IsTrue(attached.handoff->BeginUpload(), L"upload of 42 started");
			std::shared_ptr<EarlyUpload::Slot> rawSlot = std::make_shared<EarlyUpload::Slot>();
			attached.handoff->Finish(rawSlot);
			const AheadFrame queued[2] = { pending.Frame(), attached.Frame() };
			ring->Update(queued, 2);

			r.Entrance(40);
			r.AfterRender(40);
			r.AfterPresent(40);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"slot of 40: the just-rendered frame only");

			const AcquireResult notAttached = r.Acquire(41);
			Assert::IsTrue(notAttached.cause == AcquireCause::OwnerDeclined && Has(r.Cause(), "p13: early upload not attached yet"),
				L"a queued frame without an attached upload declines with its cause");
			const AcquireResult chromaAhead = r.Acquire(42, 2);
			Assert::IsTrue(chromaAhead.cause == AcquireCause::OwnerDeclined && Has(r.Cause(), "p13: chroma ahead not built"),
				L"chroma of a queued frame: no reader, not built, said so");
			const AcquireResult noGpu = r.Acquire(42);
			Assert::IsTrue(noGpu.cause == AcquireCause::OwnerDeclined
				&& Has(r.Cause(), "p13: no GPU context or VRAM grant for queued unpack"),
				L"an attached queued frame without the slot's GPU context declines with its cause");
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"declined queued frames add no slot-scoped set");
			Assert::IsTrue(r.m.GpuBytes() == 0, L"nothing allocated");
			Assert::AreEqual(long(2), rawSlot.use_count(), L"SA10: the raw slot is held by this test and its hand-off only");

			// The just-rendered frame is still served in the same slot (the queued declines do not disturb it).
			Assert::IsTrue(r.Acquire(40).Ok(), L"slot of 40 still serves 40");
		}

		// Original pathway: the observer offers nothing at Entrance, so nothing is kept for the slot (Bill's pathway untouched).
		// Fails on base: SlotScopedCount does not exist (C2039). Negative control of the first test: the same phases on the VP-V
		// pathway keep 1 set. Production mutation caught: keeping (or offering) the render frame for the slot on Original.
		TEST_METHOD(OriginalPathwayKeepsNothingForTheSlot)
		{
			static int hostKey = 0;
			SlotRig r(&hostKey);
			{
				OriginalPathwayScope original(&hostKey);
				r.RenderAndPresent(50);
				Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 0u, L"Original: nothing kept for the slot");
				const AcquireResult none = r.Acquire(50);
				Assert::IsTrue(none.cause == AcquireCause::OwnerDeclined && Has(r.Cause(), "p13: seq not offered this frame"),
					L"Original: the render frame is not served in the slot");
			}
			// Back on VP-V (positive control on the same host): the next frame is kept for its slot.
			r.RenderAndPresent(51);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"VP-V: the just-rendered frame kept for its slot");
			Assert::IsTrue(r.Acquire(51).Ok(), L"VP-V: served in the slot");
		}

		// R8-M3: a Begin of the SAME seq (a re-render / cadence repeat of the frame just presented) drops the kept slot set; the
		// frame is served again only from its new Entrance offer. Fails on the pre-R8-M3 code (it dropped kept sets only at a Begin of
		// a different seq): SlotScopedCount stays 1 and the plane first asked after the same-seq Begin is served from the stale set.
		// Negative control: after the re-render's own Entrance the frame is served again (from the fresh offer, not the kept set).
		TEST_METHOD(SameSeqBeginDropsTheKeptSlotSet)
		{
			static int hostKey = 0;
			SlotRig r(&hostKey);
			r.RenderAndPresent(60);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"precondition: frame 60 kept for its slot");

			r.Begin(60);   // the same seq begins again (re-render)
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 0u, L"a Begin of the same seq drops the kept set");
			// Chroma: a key not acquired before, so the owner fill must look for a set; none may be left.
			const AcquireResult stale = r.Acquire(60, 2);
			Assert::IsTrue(!stale.Ok() && stale.gpu.resource != &r.chroma,
				L"after the same-seq Begin the kept set is not served (before this frame's Entrance)");

			// Negative control: the re-render's Entrance offers the frame again and it is served from that offer.
			r.Entrance(60);
			const AcquireResult fresh = r.Acquire(60);
			Assert::IsTrue(fresh.Ok() && fresh.gpu.resource == &r.luma, L"after the re-render's Entrance the frame is served again");
		}

		// R8-M3: the slot's end (SourcePlanes::EndSlot, called by SkeletonModule::OnAfterPresent once the spare slot fired) drops the
		// kept set: SlotScopedCount 0 and FindSlotKept finds nothing. Fails on the pre-R8-M3 code (no EndSlot: the set outlived its
		// slot until a Begin of another seq). Negative control: before EndSlot the same lookup finds the set (count 1).
		// The Entrance offer itself (Case (i), frame-scoped) lives until the next Begin as before, so "not served through the kept
		// set" is checked on FindSlotKept, not on Acquire.
		TEST_METHOD(EndSlotDropsTheKeptSet)
		{
			static int hostKey = 0;
			SlotRig r(&hostKey);
			r.RenderAndPresent(80);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"negative control: kept for the slot before its end");
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> before = SourcePlanes::FindSlotKept(&hostKey, 80, 1);
			Assert::IsTrue(before != nullptr && before->seq == 80 && before->tex[0] == &r.luma, L"negative control: found before EndSlot");

			SourcePlanes::EndSlot(&hostKey);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 0u, L"EndSlot drops the kept set");
			Assert::IsTrue(SourcePlanes::FindSlotKept(&hostKey, 80, 1) == nullptr, L"after EndSlot the kept set is not found");
			SourcePlanes::EndSlot(&hostKey);   // a second end (and the next Begin) finds nothing to drop
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 0u, L"EndSlot is idempotent");

			// The next frame is kept for its own slot again (EndSlot does not disable keeping).
			r.RenderAndPresent(81);
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u && SourcePlanes::FindSlotKept(&hostKey, 81, 1) != nullptr,
				L"the next slot keeps its frame");
			static int otherHost = 0;
			SourcePlanes::EndSlot(&otherHost);   // a host with no table: no effect on this host
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"EndSlot of another host leaves this host's set");
		}

		// R8-M3: FindSlotKept serves a kept set only when BOTH seq and generation match (a re-queued generation of the same seq, or
		// another seq, is not the frame that was rendered). Fails on the pre-R8-M3 code (it matched the seq only): the generation-2
		// lookup returned the generation-1 set. Negative control: the exact (seq, generation) lookup returns the set.
		TEST_METHOD(FindSlotKeptMatchesSeqAndGeneration)
		{
			static int hostKey = 0;
			SlotRig r(&hostKey);
			Assert::IsTrue(SourcePlanes::FindSlotKept(&hostKey, 90, 1) == nullptr, L"nothing kept before any slot");
			r.RenderAndPresent(90);   // the rig's Entrance offers generation 1
			const std::shared_ptr<const Vpv::Capture::SourcePlaneSet> exact = SourcePlanes::FindSlotKept(&hostKey, 90, 1);
			Assert::IsTrue(exact != nullptr && exact->seq == 90 && exact->generation == 1 && exact->tex[0] == &r.luma,
				L"negative control: the exact (seq, generation) is found");
			Assert::IsTrue(SourcePlanes::FindSlotKept(&hostKey, 90, 2) == nullptr, L"same seq, another generation: not found");
			Assert::IsTrue(SourcePlanes::FindSlotKept(&hostKey, 90, 0) == nullptr, L"same seq, generation 0: not found");
			Assert::IsTrue(SourcePlanes::FindSlotKept(&hostKey, 91, 1) == nullptr, L"another seq, same generation: not found");
			Assert::IsTrue(SourcePlanes::FindSlotKept(&hostKey, 89, 1) == nullptr, L"the previous seq: not found");
			static int otherHost = 0;
			Assert::IsTrue(SourcePlanes::FindSlotKept(&otherHost, 90, 1) == nullptr, L"another host: not found");
			Assert::IsTrue(SourcePlanes::SlotScopedCount(&hostKey) == 1u, L"lookups do not drop the set");
		}
	};

	// GPU: a queued P010 frame's luma is served in the slot with the slot's GPU context (memo-owned R16, Window scope) and equals
	// the production CPU decode exactly; a grant that cannot hold the plane is a visible decline with the exact cause.
	// Derived bars: the unpack is integer (10-bit code << 6 into R16, SourceUnpackGpuTests' law against AnalysisLumaSource), so
	// the bar is 0 code difference over every sample. The R16 plane needs ShapeBytes({w, h, R16}) = w * h * 2 bytes: the refusal
	// grant is exactly one byte short of it, the serving grant exactly it.
	// Fails on base: the short grant declines with the context's own refusal ("p13: a texture of N bytes would pass the fill's
	// reserve ...", CaptureExtension.cpp Allocate branch), not "p13: no VRAM grant for queued unpack" (spec CFA-3A item 3).
	// Negative control: the serving half (full grant, same frame, same attached upload) is served and exact, so the refusal is the
	// grant's, not the frame's; nothing is allocated by the refusal.
	TEST_CLASS(SourcePlanesSlotGpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(QueuedP010LumaServedInTheSlotExactlyAndShortGrantDeclinedByName)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueuedP010LumaServedInTheSlotExactlyAndShortGrantDeclinedByName)
		{
			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&plLog);
			const int w = 66, hgt = 36;   // a width not a multiple of 4 texels' worth of P010, as SourceUnpackGpuTests
			const size_t rowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::Planar16, w) + 8;   // padded stride
			const size_t chromaRows = size_t(hgt + 1) / 2;
			std::vector<uint8_t> raw(rowBytes * (size_t(hgt) + chromaRows));
			uint32_t seed = 0x9e3779b9u;
			for (uint8_t& b : raw)
			{
				seed ^= seed << 13;
				seed ^= seed >> 17;
				seed ^= seed << 5;
				b = static_cast<uint8_t>(seed >> 11);
			}

			EarlyUpload early;
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 2), L"EarlyUpload::Open");
			EarlyUpload::SlotHandle uploaded = early.Upload(raw.data(), rowBytes, int(size_t(hgt) + chromaRows));
			Assert::IsTrue(uploaded != nullptr, L"EarlyUpload::Upload");

			static int hostKey = 0;
			const uint64_t rendered = 40, queuedSeq = 41;   // the slot of render frame 40; 41 is queued (the `to` of the P3 pair)
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);
			std::shared_ptr<EarlyUploadHandoff> handoff = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoff->BeginUpload());
			handoff->Finish(std::static_pointer_cast<void>(uploaded));
			uploaded.reset();
			std::shared_ptr<Vpv::Capture::PayloadExtension> payload = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload->earlyHandoff = handoff;
			payload->rawEncoding = VideoFrameEncoding::P010;
			payload->rawRowBytes = rowBytes;
			payload->earlyHeight = hgt;
			payload->earlyUploadRows = int(size_t(hgt) + chromaRows);
			AheadFrame af;
			af.seq = queuedSeq;
			af.width = w;
			af.height = hgt;
			af.extension = std::static_pointer_cast<void>(payload);
			payload.reset();

			TexShape r16;
			r16.w = uint32_t(w);
			r16.h = uint32_t(hgt);
			r16.fmt = TexFormat::R16;
			const uint64_t planeBytes = ShapeBytes(r16);
			Assert::AreEqual(uint64_t(w) * uint64_t(hgt) * 2u, planeBytes, L"R16 plane bytes = w * h * 2 (the derivation of both grants)");

			Vpv::Skeleton::OwnerGpuDevice ownerGpu(fixture.Gpu());
			// One memo per grant (a decline is kept for its frame: the owner is not asked twice for one key in one frame).
			auto slotMemo = [&](SkeletonMemo& memo, uint64_t grant) {
				memo.SetHost(&hostKey);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuDevice(&ownerGpu);
				memo.SetGpuBudget(true, grant);
				Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
					== SkeletonMemo::Registration::Registered);
				memo.OnSeal(rendered);
				const QueueWindow win = SlotWindow(rendered, memo.Epoch(), "cfa-3a slot gpu test");
				memo.SetWindow(win);
				ring->Board().Publish(win);
				memo.NotePresented(rendered);   // the post-present slot of `rendered`
			};
			SkeletonMemo shortMemo, fullMemo;
			struct SlotGpuScopeGuard
			{
				const void* host;
				std::shared_ptr<Vpv::Capture::SourceRing>& ring;
				SkeletonMemo& shortM;
				SkeletonMemo& fullM;
				Vpv::Skeleton::OwnerGpuDevice& owner;
				EarlyUpload& earlyUp;
				~SlotGpuScopeGuard()
				{
					SourceRingFeeds::Unregister(host);
					if (ring)
					{
						ring->SetWanted(false);
						ring->ReleaseGraveyard();
					}
					shortM.ReleaseGpuSpots();
					fullM.ReleaseGpuSpots();
					owner.Release();
					earlyUp.Close();
					SourcePlanes::Forget(host);
				}
			} scopeGuard{ &hostKey, ring, shortMemo, fullMemo, ownerGpu, early };
			slotMemo(shortMemo, planeBytes - 1u);
			SourceRingFeeds::Register(&hostKey, ring);
			ring->Update(&af, 1);
			af = AheadFrame{};

			const AcquireResult refused = shortMemo.Acquire(kP13SourceRing, queuedSeq, AcquireForm::Gpu);
			const std::string why = shortMemo.LastCause(kP13SourceRing);
			Assert::IsTrue(!refused.Ok() && Has(why, "p13: no VRAM grant for queued unpack"),
				(L"short grant: declined by name; cause: " + std::wstring(why.begin(), why.end())).c_str());
			Assert::IsTrue(shortMemo.GpuBytes() == 0 && ownerGpu.GetStats().live == 0, L"short grant: nothing allocated");

			slotMemo(fullMemo, planeBytes);
			const AcquireResult served = fullMemo.Acquire(kP13SourceRing, queuedSeq, AcquireForm::Gpu);
			const std::string cause = fullMemo.LastCause(kP13SourceRing);
			Assert::IsTrue(served.Ok(), (L"full grant: queued luma served in the slot; cause: " + std::wstring(cause.begin(), cause.end())).c_str());
			Assert::IsTrue(served.gpu.width == uint32_t(w) && served.gpu.height == uint32_t(hgt) && served.gpu.bytes == planeBytes,
				L"full grant: one R16 plane of the frame's size, charged to the grant");
			const Vpv::Capture::SourcePlaneSet* facts = SourcePlanes::FactsOf(served);
			Assert::IsTrue(facts != nullptr && facts->seq == queuedSeq && facts->sourceBits == 10 && !facts->fullRange,
				L"full grant: the queued frame's facts (P010: 10-bit, limited)");

			const pl_tex plane = static_cast<pl_tex>(served.gpu.resource);
			Assert::IsTrue(plane != nullptr && (plane->params.format->caps & PL_FMT_CAP_HOST_READABLE) != 0, L"R16 is host readable here");
			pl_tex_params rp{};
			rp.w = plane->params.w;
			rp.h = plane->params.h;
			rp.format = plane->params.format;
			rp.host_readable = true;
			rp.blit_dst = true;
			struct PlTexGuard
			{
				pl_gpu gpu;
				pl_tex tex = nullptr;
				~PlTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
			} readable{ fixture.Gpu(), pl_tex_create(fixture.Gpu(), &rp) };
			Assert::IsNotNull(readable.tex, L"readable copy");
			pl_tex_blit_params bp{};
			bp.src = plane;
			bp.dst = readable.tex;
			pl_tex_blit(fixture.Gpu(), &bp);
			std::vector<uint16_t> got(size_t(w) * size_t(hgt));
			pl_tex_transfer_params d{};
			d.tex = readable.tex;
			d.ptr = got.data();
			Assert::IsTrue(pl_tex_download(fixture.Gpu(), &d), L"download");
			pl_tex_destroy(fixture.Gpu(), &readable.tex);

			AnalysisLumaSource src;
			src.data = raw.data();
			src.dataBytes = raw.size();
			src.width = w;
			src.height = hgt;
			src.rowBytes = rowBytes;
			src.chromaRowBytes = rowBytes;
			src.format = AnalysisLumaFormat::P010;
			src.encoding = VideoFrameEncoding::P010;
			Assert::IsTrue(src.IsValid(), L"the CPU reference accepts the frame");
			size_t differ = 0;
			for (int y = 0; y < hgt; ++y)
				for (int x = 0; x < w; ++x)
				{
					AnalysisLumaSample s;
					Assert::IsTrue(src.Sample(x, y, s));
					if (got[size_t(y) * size_t(w) + size_t(x)] != static_cast<uint16_t>(s.luma << 6))
						++differ;
				}
			Assert::AreEqual(size_t(0), differ, L"queued luma served in the slot equals the CPU unpack (integer law: 0 code difference)");
			AssertCleanLibplaceboLog(plLog);
		}

		// P13 strictly demand-gated queued chroma ahead (VariantKey{plane=2}, RG16) + packed 12-bit RGB (R12B) luma/chroma
		// ahead + RawSlotReleaseGuard zero-retention proof (a 1-slot EarlyUpload pool recycles its single raw slot for the
		// next arrival while SkeletonMemo continues holding both unpacked Scope::Window R16 + RG16 planes).
		BEGIN_TEST_METHOD_ATTRIBUTE(DemandGatedChromaAheadAndPackedRgbZeroSlotRetention)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DemandGatedChromaAheadAndPackedRgbZeroSlotRetention)
		{
			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&plLog);

			const int w = 64, hgt = 16;
			const size_t p010RowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::Planar16, w) + 8u;
			const size_t p010Rows = static_cast<size_t>(Vpv::Capture::EarlyUploadRowsFor(VideoFrameEncoding::P010, hgt));
			Assert::AreEqual<size_t>(24u, p010Rows, L"P010 64x16 earlyUploadRows == 16 + 8 == 24 while earlyHeight == 16");
			std::vector<uint8_t> p010Raw(p010RowBytes * p010Rows, 0u);
			std::vector<uint16_t> expectedP010Y(static_cast<size_t>(w) * static_cast<size_t>(hgt), 0u);
			std::vector<uint16_t> expectedP010Uv(static_cast<size_t>(w / 2) * static_cast<size_t>(hgt / 2) * 2u, 0u);
			for (int y = 0; y < hgt; ++y)
			{
				uint8_t* yRow = p010Raw.data() + static_cast<size_t>(y) * p010RowBytes;
				for (int x = 0; x < w; ++x)
				{
					const uint16_t y16 = static_cast<uint16_t>((96 + ((y * 19 + x * 7) % 800)) << 6);
					yRow[x * 2 + 0] = static_cast<uint8_t>(y16 & 0xFFu);
					yRow[x * 2 + 1] = static_cast<uint8_t>(y16 >> 8);
					expectedP010Y[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] = y16;
				}
			}
			for (int cy = 0; cy < hgt / 2; ++cy)
			{
				uint8_t* uvRow = p010Raw.data() + static_cast<size_t>(hgt + cy) * p010RowBytes;
				for (int cx = 0; cx < w / 2; ++cx)
				{
					const uint16_t cb = static_cast<uint16_t>((300 + cx) << 6);
					const uint16_t cr = static_cast<uint16_t>((700 - cy) << 6);
					uvRow[cx * 4 + 0] = static_cast<uint8_t>(cb & 0xFFu);
					uvRow[cx * 4 + 1] = static_cast<uint8_t>(cb >> 8);
					uvRow[cx * 4 + 2] = static_cast<uint8_t>(cr & 0xFFu);
					uvRow[cx * 4 + 3] = static_cast<uint8_t>(cr >> 8);
					const size_t uvAt = (static_cast<size_t>(cy) * static_cast<size_t>(w / 2) + static_cast<size_t>(cx)) * 2u;
					expectedP010Uv[uvAt + 0u] = cb;
					expectedP010Uv[uvAt + 1u] = cr;
				}
			}

			auto downloadPlane16 = [&](pl_tex srcTex, int components) -> std::vector<uint16_t> {
				Assert::IsNotNull(srcTex);
				pl_tex_params rp{};
				rp.w = srcTex->params.w;
				rp.h = srcTex->params.h;
				rp.format = srcTex->params.format;
				rp.host_readable = true;
				rp.blit_dst = true;
				struct PlTexGuard
				{
					pl_gpu gpu;
					pl_tex tex = nullptr;
					~PlTexGuard() { if (gpu && tex) pl_tex_destroy(gpu, &tex); }
				} copy{ fixture.Gpu(), pl_tex_create(fixture.Gpu(), &rp) };
				Assert::IsNotNull(copy.tex);
				pl_tex_blit_params bp{};
				bp.src = srcTex;
				bp.dst = copy.tex;
				pl_tex_blit(fixture.Gpu(), &bp);
				std::vector<uint16_t> out(static_cast<size_t>(rp.w) * static_cast<size_t>(rp.h) * static_cast<size_t>(components), 0u);
				pl_tex_transfer_params dl{};
				dl.tex = copy.tex;
				dl.ptr = out.data();
				Assert::IsTrue(pl_tex_download(fixture.Gpu(), &dl));
				return out;
			};

			EarlyUpload early;
			static int hostKey = 0;
			const uint64_t rendered = 100u, seqP010 = 101u, seqR12B = 102u;
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			Vpv::Skeleton::OwnerGpuDevice ownerGpu(fixture.Gpu());
			SkeletonMemo gateOffMemo, activeMemo;
			struct ChromaSlotScopeGuard
			{
				const void* host;
				std::shared_ptr<Vpv::Capture::SourceRing>& ring;
				SkeletonMemo& offM;
				SkeletonMemo& actM;
				Vpv::Skeleton::OwnerGpuDevice& owner;
				EarlyUpload& earlyUp;
				~ChromaSlotScopeGuard()
				{
					SourceRingFeeds::Unregister(host);
					if (ring)
					{
						ring->SetWanted(false);
						ring->ReleaseGraveyard();
					}
					offM.ReleaseGpuSpots();
					actM.ReleaseGpuSpots();
					owner.Release();
					earlyUp.Close();
					SourcePlanes::Forget(host);
				}
			} scopeGuard{ &hostKey, ring, gateOffMemo, activeMemo, ownerGpu, early };

			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1), L"EarlyUpload::Open(1 slot)");
			EarlyUpload::SlotHandle slot1 = early.Upload(p010Raw.data(), p010RowBytes, static_cast<int>(p010Rows));
			Assert::IsTrue(slot1 != nullptr, L"slot1 uploaded");

			ring->SetWanted(true);
			Assert::IsFalse(ring->ChromaAheadWanted(), L"ChromaAheadWanted defaults to false (strictly demand-gated)");

			std::shared_ptr<EarlyUploadHandoff> handoff1 = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoff1->BeginUpload());
			handoff1->Finish(std::static_pointer_cast<void>(slot1));
			slot1.reset();

			std::shared_ptr<Vpv::Capture::PayloadExtension> payload1 = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload1->earlyHandoff = handoff1;
			payload1->rawEncoding = VideoFrameEncoding::P010;
			payload1->rawRowBytes = p010RowBytes;
			payload1->earlyHeight = hgt;
			payload1->earlyUploadRows = static_cast<int>(p010Rows);
			payload1->rawBt2020 = true;
			AheadFrame af1;
			af1.seq = seqP010;
			af1.width = w;
			af1.height = hgt;
			af1.extension = std::static_pointer_cast<void>(payload1);
			payload1.reset();
			handoff1.reset();

			auto initMemo = [&](SkeletonMemo& m) {
				m.SetHost(&hostKey);
				m.SetRenderThread(std::this_thread::get_id());
				m.SetGpuDispatcherPresent(true);
				m.SetGpuDevice(&ownerGpu);
				m.SetGpuBudget(true, 16ull << 20);
				Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
					== SkeletonMemo::Registration::Registered);
				m.OnSeal(rendered);
				const QueueWindow win = SlotWindow(rendered, m.Epoch(), "p13 chroma ahead test");
				m.SetWindow(win);
				ring->Board().Publish(win);
				m.NotePresented(rendered);
			};
			initMemo(gateOffMemo);
			SourceRingFeeds::Register(&hostKey, ring);
			ring->Update(&af1, 1);

			VariantKey chromaKey;
			chromaKey.plane = 2;
			const AcquireResult offRes = gateOffMemo.Acquire(kP13SourceRing, seqP010, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(!offRes.Ok() && Has(gateOffMemo.LastCause(kP13SourceRing), "p13: chroma ahead not built"));
			Assert::AreEqual<uint64_t>(0u, gateOffMemo.GpuBytes(), L"0 bytes allocated when chroma ahead is not demanded");

			ring->SetChromaAheadWanted(true);
			Assert::IsTrue(ring->ChromaAheadWanted());
			initMemo(activeMemo);
			ring->Update(&af1, 1);
			af1 = AheadFrame{};
			{
				Vpv::Capture::SourceRing::Entry decoded;
				Assert::IsTrue(ring->Find(seqP010, activeMemo.Epoch(), decoded));
				Assert::AreEqual<int32_t>(hgt, decoded.height, L"SourceRing preserves picture height 16 while earlyUploadRows == 24");
			}

			const AcquireResult p010Y = activeMemo.Acquire(kP13SourceRing, seqP010, AcquireForm::Gpu);
			const AcquireResult p010Uv = activeMemo.Acquire(kP13SourceRing, seqP010, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(p010Y.Ok() && p010Uv.Ok(), L"P010 luma + demand-gated RG16 chroma served");
			Assert::IsTrue(p010Y.gpu.width == uint32_t(w) && p010Y.gpu.height == uint32_t(hgt));
			Assert::IsTrue(p010Uv.gpu.width == uint32_t(w / 2) && p010Uv.gpu.height == uint32_t(hgt / 2) && p010Uv.gpu.index == 1);
			const Vpv::Capture::SourcePlaneSet* uvFacts = SourcePlanes::FactsOf(p010Uv);
			Assert::IsTrue(uvFacts != nullptr && uvFacts->planes == 2 && uvFacts->components[1] == 2 && uvFacts->sourceBits == 10);
			Assert::IsTrue(uvFacts->shiftX[1] == -0.5f && uvFacts->shiftY[1] == -0.5f, L"BT.2020 4:2:0 carries PL_CHROMA_TOP_LEFT (-0.5, -0.5)");

			const std::vector<uint16_t> gotP010Y = downloadPlane16(static_cast<pl_tex>(p010Y.gpu.resource), 1);
			const std::vector<uint16_t> gotP010Uv = downloadPlane16(static_cast<pl_tex>(p010Uv.gpu.resource), 2);
			Assert::IsTrue(gotP010Y == expectedP010Y, L"P010 luma texels match CPU reference bit-for-bit");
			Assert::IsTrue(gotP010Uv == expectedP010Uv, L"P010 RG16 chroma texels match CPU reference bit-for-bit");

			ring->Update(nullptr, 0);
			Assert::AreEqual<size_t>(1u, ring->ReleaseGraveyard());
			pl_gpu_finish(fixture.Gpu());

			const size_t r12RowBytes = ((SourceUnpack::MinRowBytes(SourceUnpack::Packing::Rgb12, w) + 255u) / 256u) * 256u;
			std::vector<uint8_t> r12Raw(r12RowBytes * static_cast<size_t>(hgt), 0u);
			std::vector<uint16_t> expectedR12Y(static_cast<size_t>(w) * static_cast<size_t>(hgt), 0u);
			std::vector<uint16_t> expectedR12Uv(static_cast<size_t>(w) * static_cast<size_t>(hgt) * 2u, 0u);
			auto roundDiv64 = [](int64_t num, int64_t den) -> int64_t {
				return num >= 0 ? (num + den / 2) / den : -(((-num) + den / 2) / den);
			};
			auto clamp12 = [](int v) -> int { return v < 0 ? 0 : (v > 4095 ? 4095 : v); };
			const Vpv::AnalysisDomain::FullRgbCoefficients& fc = Vpv::AnalysisDomain::BT709_FULL;
			for (int y = 0; y < hgt; ++y)
			{
				uint8_t* row = r12Raw.data() + static_cast<size_t>(y) * r12RowBytes;
				for (int bx = 0; bx < w; bx += 8)
				{
					int rCh[8], gCh[8], bCh[8];
					for (int i = 0; i < 8; ++i)
					{
						const int idx = y * w + bx + i;
						const bool gray = (y == 0);
						const int g12 = (idx * 67) & 4095;
						rCh[i] = gray ? g12 : ((idx * 371 + 19) & 4095);
						gCh[i] = gray ? g12 : ((idx * 997 + 2048) & 4095);
						bCh[i] = gray ? g12 : ((idx * 1613 + 4095) & 4095);

						int64_t ys = int64_t(fc.yR) * rCh[i] + int64_t(fc.yG) * gCh[i] + int64_t(fc.yB) * bCh[i];
						if (ys > 4095LL * 65536LL) ys = 4095LL * 65536LL;
						const int64_t cbs = int64_t(fc.cbR) * rCh[i] + int64_t(fc.cbG) * gCh[i] + int64_t(fc.cbB) * bCh[i];
						const int64_t crs = int64_t(fc.crR) * rCh[i] + int64_t(fc.crG) * gCh[i] + int64_t(fc.crB) * bCh[i];
						const int y12 = clamp12(256 + static_cast<int>(roundDiv64(ys * 3504LL, 4095LL * 65536LL)));
						const int cb12 = clamp12(2048 + static_cast<int>(roundDiv64(cbs * 3584LL, 4095LL * 65536LL)));
						const int cr12 = clamp12(2048 + static_cast<int>(roundDiv64(crs * 3584LL, 4095LL * 65536LL)));
						const size_t at = static_cast<size_t>(idx);
						expectedR12Y[at] = static_cast<uint16_t>(y12 << 4);
						expectedR12Uv[at * 2u + 0u] = static_cast<uint16_t>(cb12 << 4);
						expectedR12Uv[at * 2u + 1u] = static_cast<uint16_t>(cr12 << 4);
					}
					uint8_t stream[36]{};
					for (int j = 0; j < 4; ++j)
					{
						const int r0 = rCh[2 * j], g0 = gCh[2 * j], b0 = bCh[2 * j];
						const int r1 = rCh[2 * j + 1], g1 = gCh[2 * j + 1], b1 = bCh[2 * j + 1];
						const int base = 9 * j;
						stream[base + 0] = static_cast<uint8_t>(r0 & 0xFF);
						stream[base + 1] = static_cast<uint8_t>(((r0 >> 8) & 0x0F) | ((g0 & 0x0F) << 4));
						stream[base + 2] = static_cast<uint8_t>((g0 >> 4) & 0xFF);
						stream[base + 3] = static_cast<uint8_t>(b0 & 0xFF);
						stream[base + 4] = static_cast<uint8_t>(((b0 >> 8) & 0x0F) | ((r1 & 0x0F) << 4));
						stream[base + 5] = static_cast<uint8_t>((r1 >> 4) & 0xFF);
						stream[base + 6] = static_cast<uint8_t>(g1 & 0xFF);
						stream[base + 7] = static_cast<uint8_t>(((g1 >> 8) & 0x0F) | ((b1 & 0x0F) << 4));
						stream[base + 8] = static_cast<uint8_t>((b1 >> 4) & 0xFF);
					}
					uint8_t* dstBlk = row + static_cast<size_t>(bx / 8) * 36u;
					for (int m = 0; m < 36; ++m)
						dstBlk[m] = stream[m ^ 3];
				}
			}

			EarlyUpload::SlotHandle slot2 = early.Upload(r12Raw.data(), r12RowBytes, hgt);
			Assert::IsTrue(slot2 != nullptr, L"1-slot EarlyUpload pool recycled cleanly while memo holds unpacked planes (0 slot retention!)");

			std::shared_ptr<EarlyUploadHandoff> handoff2 = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoff2->BeginUpload());
			handoff2->Finish(std::static_pointer_cast<void>(slot2));
			slot2.reset();

			std::shared_ptr<Vpv::Capture::PayloadExtension> payload2 = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload2->earlyHandoff = handoff2;
			payload2->rawEncoding = VideoFrameEncoding::R12B;
			payload2->rawRowBytes = r12RowBytes;
			payload2->earlyHeight = hgt;
			payload2->earlyUploadRows = hgt;
			payload2->rawFullRange = true;
			payload2->rawBt2020 = false;
			AheadFrame af2;
			af2.seq = seqR12B;
			af2.width = w;
			af2.height = hgt;
			af2.extension = std::static_pointer_cast<void>(payload2);
			payload2.reset();
			handoff2.reset();
			ring->Update(&af2, 1);
			af2 = AheadFrame{};

			const AcquireResult r12Y = activeMemo.Acquire(kP13SourceRing, seqR12B, AcquireForm::Gpu);
			const AcquireResult r12Uv = activeMemo.Acquire(kP13SourceRing, seqR12B, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(r12Y.Ok() && r12Uv.Ok(), L"Queued R12B 12-bit packed RGB unpacked to studio-limited R16 + 4:4:4 RG16");
			const Vpv::Capture::SourcePlaneSet* r12Facts = SourcePlanes::FactsOf(r12Y);
			const Vpv::Capture::SourcePlaneSet* r12UvFacts = SourcePlanes::FactsOf(r12Uv);
			Assert::IsTrue(r12Facts != nullptr && !r12Facts->rgb && !r12Facts->fullRange && r12Facts->sourceBits == 12 &&
				r12Facts->repr.levels == PL_COLOR_LEVELS_LIMITED && r12Facts->repr.bits.bit_shift == 4);
			Assert::IsTrue(r12UvFacts != nullptr && r12Uv.gpu.width == uint32_t(w) && r12Uv.gpu.height == uint32_t(hgt) &&
				r12UvFacts->shiftX[1] == 0.0f && r12UvFacts->shiftY[1] == 0.0f);

			const std::vector<uint16_t> gotR12Y = downloadPlane16(static_cast<pl_tex>(r12Y.gpu.resource), 1);
			const std::vector<uint16_t> gotR12Uv = downloadPlane16(static_cast<pl_tex>(r12Uv.gpu.resource), 2);
			Assert::IsTrue(gotR12Y == expectedR12Y, L"Queued R12B luma texels match 64-bit integer BT.709 studio-limited law bit-for-bit");
			Assert::IsTrue(gotR12Uv == expectedR12Uv, L"Queued R12B RG16 chroma texels match 64-bit integer BT.709 studio-limited law bit-for-bit");

			ring->SetWanted(false);
			Assert::IsFalse(ring->ChromaAheadWanted());
			AssertCleanLibplaceboLog(plLog);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(QueuedUploadingHandoffIsRetryableUntilFinishAndNullFinishLatchesDecline)
		TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(QueuedUploadingHandoffIsRetryableUntilFinishAndNullFinishLatchesDecline)
		{
			struct DeferredCopiesGuard
			{
				DeferredCopiesGuard() { LedDrive::DeferredCopies::ForThisThread().Flush(); }
				~DeferredCopiesGuard() { LedDrive::DeferredCopies::ForThisThread().Flush(); }
			} deferredGuard;

			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&plLog);

			const int w = 64, hgt = 36;
			const size_t rowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::Planar16, w);
			const size_t chromaRows = size_t(hgt + 1) / 2;
			std::vector<uint8_t> raw(rowBytes * (size_t(hgt) + chromaRows), 0x40u);

			EarlyUpload early;
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 2), L"EarlyUpload::Open");
			EarlyUpload::SlotHandle uploaded = early.Upload(raw.data(), rowBytes, int(size_t(hgt) + chromaRows));
			Assert::IsTrue(uploaded != nullptr, L"EarlyUpload::Upload");
			EarlyUpload::Slot* rawUploaded = uploaded.get();
			const uint64_t realUploadValue = rawUploaded->uploadValue;

			int hostKey = 0;
			const uint64_t rendered = 50, seqUploading = 51, seqNullFinish = 52;
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);

			std::shared_ptr<EarlyUploadHandoff> handoffA = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoffA->BeginUpload());
			std::shared_ptr<Vpv::Capture::PayloadExtension> payloadA = std::make_shared<Vpv::Capture::PayloadExtension>();
			payloadA->earlyHandoff = handoffA;
			payloadA->rawEncoding = VideoFrameEncoding::P010;
			payloadA->rawRowBytes = rowBytes;
			payloadA->earlyHeight = hgt;
			payloadA->earlyUploadRows = int(size_t(hgt) + chromaRows);

			std::shared_ptr<EarlyUploadHandoff> handoffB = std::make_shared<EarlyUploadHandoff>();
			Assert::IsTrue(handoffB->BeginUpload());
			handoffB->Finish(nullptr);
			std::shared_ptr<Vpv::Capture::PayloadExtension> payloadB = std::make_shared<Vpv::Capture::PayloadExtension>();
			payloadB->earlyHandoff = handoffB;
			payloadB->rawEncoding = VideoFrameEncoding::P010;
			payloadB->rawRowBytes = rowBytes;
			payloadB->earlyHeight = hgt;
			payloadB->earlyUploadRows = int(size_t(hgt) + chromaRows);

			AheadFrame frames[2]{};
			frames[0].seq = seqUploading;
			frames[0].width = w;
			frames[0].height = hgt;
			frames[0].extension = std::static_pointer_cast<void>(payloadA);
			frames[1].seq = seqNullFinish;
			frames[1].width = w;
			frames[1].height = hgt;
			frames[1].extension = std::static_pointer_cast<void>(payloadB);
			payloadA.reset();
			payloadB.reset();

			const uint64_t planeBytes = uint64_t(w) * uint64_t(hgt) * 2u;
			Vpv::Skeleton::OwnerGpuDevice ownerGpu(fixture.Gpu());
			SkeletonMemo memo;
			struct RetryableScopeGuard
			{
				const void* host;
				std::shared_ptr<Vpv::Capture::SourceRing>& ring;
				std::shared_ptr<EarlyUploadHandoff>& hA;
				SkeletonMemo& m;
				Vpv::Skeleton::OwnerGpuDevice& owner;
				EarlyUpload& earlyUp;
				~RetryableScopeGuard()
				{
					LedDrive::DeferredCopies::ForThisThread().Flush();
					if (hA)
						hA->Finish(nullptr);
					SourceRingFeeds::Unregister(host);
					if (ring)
					{
						ring->SetWanted(false);
						ring->ReleaseGraveyard();
					}
					m.ReleaseGpuSpots();
					owner.Release();
					earlyUp.Close();
					SourcePlanes::Forget(host);
				}
			} scopeGuard{ &hostKey, ring, handoffA, memo, ownerGpu, early };

			memo.SetHost(&hostKey);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, planeBytes * 4u);
			memo.SetGpuDevice(&ownerGpu);
			Assert::IsTrue(memo.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered);
			memo.OnSeal(rendered);
			const QueueWindow win = SlotWindow(rendered, memo.Epoch(), "aud02-g03 retryable");
			memo.SetWindow(win);
			ring->Board().Publish(win);
			memo.NotePresented(rendered);

			SourceRingFeeds::Register(&hostKey, ring);
			ring->Update(frames, 2);
			frames[0] = AheadFrame{};
			frames[1] = AheadFrame{};

			// 1. State::Uploading: retryable decline does NOT latch Entry::Declined in SkeletonMemo.
			const AcquireResult rUploading = memo.Acquire(kP13SourceRing, seqUploading, AcquireForm::Gpu);
			Assert::IsFalse(rUploading.Ok(), L"State::Uploading must decline until upload finishes");
			Assert::IsTrue(Has(memo.LastCause(kP13SourceRing), "p13: early upload not attached yet"),
				L"Uploading decline must report retryable cause");

			handoffA->Finish(std::static_pointer_cast<void>(uploaded));
			uploaded.reset();

			// 2. Armed DeferredCopies + unretired uploadValue exercises FillSourcePlane out.pending = true
			// (CaptureExtension.cpp:416-426 -> AcquireCause::ReadbackPending) without latching Entry::Declined.
			{
				struct UploadValueRestoreGuard
				{
					EarlyUpload::Slot* slot;
					uint64_t saved;
					~UploadValueRestoreGuard() { if (slot) slot->uploadValue = saved; }
				} restoreUploadValue{ rawUploaded, realUploadValue };
				rawUploaded->uploadValue = realUploadValue + 1000ull;
				LedDrive::DeferredCopies::ForThisThread().Arm();

				const AcquireResult rPending = memo.Acquire(kP13SourceRing, seqUploading, AcquireForm::Gpu);
				Assert::IsFalse(rPending.Ok(), L"Unretired upload fence under armed DeferredCopies must report pending");
				Assert::IsTrue(rPending.cause == AcquireCause::ReadbackPending,
					L"out.pending = true in FillSourcePlane must surface AcquireCause::ReadbackPending");
			}
			LedDrive::DeferredCopies::ForThisThread().Flush();

			const AcquireResult rReady = memo.Acquire(kP13SourceRing, seqUploading, AcquireForm::Gpu);
			Assert::IsTrue(rReady.Ok(),
				L"After DeferredCopies::Flush() and retired uploadValue, same seq must succeed without latched decline");

			// 3. Negative control: Finish(nullptr) latches OwnerDeclined.
			const AcquireResult rNull1 = memo.Acquire(kP13SourceRing, seqNullFinish, AcquireForm::Gpu);
			Assert::IsFalse(rNull1.Ok(), L"Finish(nullptr) must decline");
			Assert::IsTrue(rNull1.cause == AcquireCause::OwnerDeclined, L"Finish(nullptr) must report OwnerDeclined");
			Assert::IsTrue(Has(memo.LastCause(kP13SourceRing), "p13: early upload slot unavailable"));
			const AcquireResult rNull2 = memo.Acquire(kP13SourceRing, seqNullFinish, AcquireForm::Gpu);
			Assert::IsFalse(rNull2.Ok());
			Assert::IsTrue(rNull2.cause == AcquireCause::OwnerDeclined, L"Latched decline must stay OwnerDeclined");

			AssertCleanLibplaceboLog(plLog);
		}
	};

	TEST_CLASS(SourcePlanesSeamAuditRegressionTests)
	{
	public:
		// SEAM-02: offered Dolby Vision SourcePlaneSet (PL_COLOR_SYSTEM_DOLBYVISION) rejects plane >= 1
		// ("p13: dv_chroma_unsupported") while serving plane 0 luma, and PopulateMatcherDefaults never
		// propagates PL_COLOR_SYSTEM_DOLBYVISION onto non-DV matcher-uploaded sets.
		TEST_METHOD(OfferedDolbyVisionPlaneSetRejectsChromaWhileServingLumaAndIsolatingMatcherDefaults)
		{
			int hostDv = 0, hostBt2020 = 0, hostPrior709 = 0;
			CleanupGuard guardDv(&hostDv), guardBt(&hostBt2020), guard709(&hostPrior709);

			SlotRig rigDv(&hostDv);
			rigDv.Begin(1);
			OfferTwoPlaneEntrance(rigDv, 1, PL_COLOR_SYSTEM_DOLBYVISION, 12);

			const AcquireResult dvY = rigDv.m.Acquire(kP13SourceRing, 1, AcquireForm::Gpu);
			Assert::IsTrue(dvY.Ok() && dvY.gpu.resource == &rigDv.luma,
				L"DV offered plane 0 (reshaped luma/I) remains served");

			VariantKey chromaKey;
			chromaKey.plane = 2;
			const AcquireResult dvUv = rigDv.m.Acquire(kP13SourceRing, 1, AcquireForm::Gpu, chromaKey);
			Assert::IsFalse(dvUv.Ok(), L"DV offered plane >= 1 must be declined on P13");
			Assert::AreEqual(std::string("owner fill declined, frame 1 (p13: dv_chroma_unsupported)"), rigDv.m.LastCause(kP13SourceRing),
				L"exact SEAM-02 decline reason prevents IPT opponent channels from leaking to YCbCr consumers");

			// Same-input negative control: identical 2-plane offer with BT.2020_NC serves plane 2 normally.
			SlotRig rigBt(&hostBt2020);
			rigBt.Begin(1);
			OfferTwoPlaneEntrance(rigBt, 1, PL_COLOR_SYSTEM_BT_2020_NC, 12);
			const AcquireResult btUv = rigBt.m.Acquire(kP13SourceRing, 1, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(btUv.Ok() && btUv.gpu.resource == &rigBt.chroma,
				L"same-input negative control: non-DV BT.2020_NC plane 2 succeeds");

			// PopulateMatcherDefaults on DV-first host maps to BT_2020_NC (never PL_COLOR_SYSTEM_DOLBYVISION).
			Vpv::Capture::SourcePlaneSet matcherFromDv;
			matcherFromDv.seq = 2;
			matcherFromDv.generation = 1;
			matcherFromDv.planes = 2;
			matcherFromDv.tex[0] = &rigDv.luma;
			matcherFromDv.tex[1] = &rigDv.chroma;
			SourcePlanes::PopulateMatcherDefaults(&hostDv, matcherFromDv);
			Assert::IsTrue(matcherFromDv.repr.sys == PL_COLOR_SYSTEM_BT_2020_NC,
				L"DV-first host maps PopulateMatcherDefaults to BT_2020_NC, never DOLBYVISION");
			Assert::IsTrue(SourcePlanes::Offer(&hostDv, matcherFromDv));
			const AcquireResult matcherUv = rigDv.m.Acquire(kP13SourceRing, 2, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(matcherUv.Ok() && matcherUv.gpu.resource == &rigDv.chroma,
				L"matcher-uploaded YCbCr set on DV host is not blocked by inherited DOLBYVISION tag");

			// Host that previously saw BT.709 preserves BT.709 across a DV OfferFrame.
			SlotRig rig709(&hostPrior709);
			rig709.Begin(1);
			OfferTwoPlaneEntrance(rig709, 1, PL_COLOR_SYSTEM_BT_709, 10);
			rig709.Begin(2);
			OfferTwoPlaneEntrance(rig709, 2, PL_COLOR_SYSTEM_DOLBYVISION, 12);
			Vpv::Capture::SourcePlaneSet matcherAfter709;
			matcherAfter709.seq = 3;
			matcherAfter709.generation = 1;
			matcherAfter709.planes = 1;
			matcherAfter709.tex[0] = &rig709.luma;
			SourcePlanes::PopulateMatcherDefaults(&hostPrior709, matcherAfter709);
			Assert::IsTrue(matcherAfter709.repr.sys == PL_COLOR_SYSTEM_BT_709,
				L"DV OfferFrame does not overwrite prior non-DV lastLumaSys");
		}

		// SEAM-09: live VP-V -> OriginalPathway switch (SettingsApplied with code != 0) immediately forgets
		// offered and slot-scoped SourcePlaneSets, while VP-V SettingsApplied (code == 0) retains them.
		TEST_METHOD(SettingsAppliedOriginalPathwayForgetsOfferedAndSlotScopedPlanesImmediately)
		{
			int hostKey = 0;
			CleanupGuard guard(&hostKey);

			SlotRig rig(&hostKey);
			rig.Begin(10);
			rig.Entrance(10);
			rig.AfterRender(10);
			Assert::IsTrue(SourcePlanes::Find(&hostKey, 10) != nullptr);
			Assert::AreEqual<size_t>(1u, SourcePlanes::SlotScopedCount(&hostKey));

			// Negative control: SettingsApplied staying on VP-V (code == 0) keeps live offers & slot-kept sets.
			RE::LifecycleFacts vpvApply{};
			vpvApply.host = &hostKey;
			vpvApply.kind = RE::Lifecycle::SettingsApplied;
			vpvApply.code = 0;
			rig.module.OnLifecycle(vpvApply);
			Assert::IsTrue(SourcePlanes::Find(&hostKey, 10) != nullptr,
				L"negative control: VP-V SettingsApplied (code == 0) preserves active offers");
			Assert::AreEqual<size_t>(1u, SourcePlanes::SlotScopedCount(&hostKey));

			// Live switch to OriginalPathway (code != 0) releases host offers immediately.
			RE::LifecycleFacts origApply{};
			origApply.host = &hostKey;
			origApply.kind = RE::Lifecycle::SettingsApplied;
			origApply.code = 1;
			rig.module.OnLifecycle(origApply);
			Assert::IsTrue(SourcePlanes::Find(&hostKey, 10) == nullptr,
				L"OriginalPathway SettingsApplied (code != 0) drops offered SourcePlaneSet immediately");
			Assert::AreEqual<size_t>(0u, SourcePlanes::SlotScopedCount(&hostKey),
				L"OriginalPathway SettingsApplied (code != 0) drops slot-kept sets immediately");
		}

		// SEAM-17: two-plane PayloadExtension carries full buffer rows (H + ChromaH) in earlyUploadRows for
		// AfterPublish upload while keeping earlyHeight == H so SourceRing::Decode never corrupts Entry::height.
		TEST_METHOD(TwoPlaneEarlyUploadRowsPreservesPictureHeightInSourceRingDecode)
		{
			const int w = 1920;
			const int pictureH = 1080;
			const int totalRows = pictureH + pictureH / 2;   // P010 4:2:0: 1080 + 540 = 1620 rows
			const size_t rowBytes = static_cast<size_t>(w) * sizeof(uint16_t);

			auto payload = std::make_shared<Vpv::Capture::PayloadExtension>();
			payload->rawFrame = std::make_shared<VideoFrame>();
			payload->earlyHandoff = std::make_shared<EarlyUploadHandoff>();
			payload->rawEncoding = VideoFrameEncoding::P010;
			payload->rawRowBytes = rowBytes;
			payload->rawBytes = rowBytes * static_cast<size_t>(totalRows);
			payload->earlyHeight = pictureH;
			payload->earlyUploadRows = static_cast<int>(payload->rawBytes / payload->rawRowBytes);

			const std::shared_ptr<void> opaque = std::static_pointer_cast<void>(payload);
			const Vpv::Capture::PayloadExtension* due = Vpv::Capture::EarlyUploadDue(opaque);
			Assert::IsNotNull(due);
			Assert::AreEqual(totalRows, due->earlyUploadRows > 0 ? due->earlyUploadRows : due->earlyHeight,
				L"AfterPublish uploads all H + H/2 two-plane rows (1620)");

			AheadFrame af;
			af.seq = 42u;
			af.width = w;
			af.height = pictureH;
			af.extension = opaque;

			Vpv::Capture::SourceRing::Entry decoded;
			Vpv::Capture::SourceRing::Decode(af, decoded);
			Assert::AreEqual(pictureH, decoded.height,
				L"SourceRing::Decode preserves picture height H (1080), never 1.5*H (1620)");

			SourceUnpack::Request reqGood;
			reqGood.packing = SourceUnpack::Packing::Planar16;
			reqGood.width = decoded.width;
			reqGood.height = decoded.height;
			reqGood.rowBytes = decoded.rawRowBytes;
			reqGood.chromaSubsampleY = 2;
			Assert::IsTrue(SourceUnpack::ValidateChroma(reqGood) == SourceUnpack::Cause::None);
			Assert::AreEqual(pictureH / 2, SourceUnpack::ChromaHeight(reqGood));

			// Negative control: overwriting earlyHeight with 1.5*H corrupts decoded Entry::height and chroma height.
			SourceUnpack::Request reqCorrupt = reqGood;
			reqCorrupt.height = totalRows;
			Assert::AreEqual(totalRows / 2, SourceUnpack::ChromaHeight(reqCorrupt),
				L"negative control: 1.5*H in Entry::height inflates chroma height from 540 to 810");
		}

		// SEAM-18: polymorphic VpSkeleton::ISourceRingFeed::SetChromaAheadWanted / ChromaAheadWanted contract.
		TEST_METHOD(ISourceRingFeedPolymorphicChromaAheadWantedBridge)
		{
			BaseOnlyFeedStub baseStub;
			ISourceRingFeed* baseFeed = &baseStub;
			Assert::IsFalse(baseFeed->ChromaAheadWanted(), L"base ISourceRingFeed defaults ChromaAheadWanted() to false");
			baseFeed->SetChromaAheadWanted(true);
			Assert::IsFalse(baseFeed->ChromaAheadWanted(), L"base ISourceRingFeed no-op keeps ChromaAheadWanted() false");

			int hostKey = 0;
			auto ring = std::make_shared<Vpv::Capture::SourceRing>();
			Assert::IsTrue(SourceRingFeeds::Register(&hostKey, ring));
			FeedUnregisterGuard feedGuard(&hostKey);

			const std::shared_ptr<ISourceRingFeed> feed = SourceRingFeeds::Find(&hostKey);
			Assert::IsTrue(feed != nullptr);
			Assert::IsFalse(feed->ChromaAheadWanted(), L"SourceRing defaults ChromaAheadWanted() to false");

			// While SetWanted(false), ChromaAheadWanted() stays gated false even after SetChromaAheadWanted(true).
			feed->SetChromaAheadWanted(true);
			Assert::IsFalse(feed->ChromaAheadWanted(), L"ChromaAheadWanted requires ring Wanted() == true");

			ring->SetWanted(true);
			Assert::IsTrue(feed->ChromaAheadWanted(), L"polymorphic SetChromaAheadWanted(true) takes effect on SourceRing");
			feed->SetChromaAheadWanted(false);
			Assert::IsFalse(feed->ChromaAheadWanted(), L"polymorphic SetChromaAheadWanted(false) clears demand");

			feed->SetChromaAheadWanted(true);
			Assert::IsTrue(feed->ChromaAheadWanted());
			ring->SetWanted(false);
			Assert::IsFalse(feed->ChromaAheadWanted(), L"SetWanted(false) resets ChromaAheadWanted() to false");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SourcePlanesModuleSyncReserveTracksDynamicVramReservationAcrossHostsAndLifecycle)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SourcePlanesModuleSyncReserveTracksDynamicVramReservationAcrossHostsAndLifecycle)
		{
			struct MockReserveDemand final : Vpv::Skeleton::IExternalDemand
			{
				uint64_t currentReserve = 0;
				int registerCalls = 0;
				int replaceCalls = 0;
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::SkeletonMemo::Registration RegisterOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
					const std::string& unit, VpSkeleton::OwnerFill fill) override
				{
					Assert::IsTrue(id == kP13SourceRing && form == AcquireForm::Gpu && unit == SourcePlanes::kUnit);
					currentReserve = fill.reserveBytes;
					++registerCalls;
					return VpSkeleton::SkeletonMemo::Registration::Registered;
				}
				VpSkeleton::SkeletonMemo::Registration ReplaceOwnerFill(VpSkeleton::ProductId id, VpSkeleton::AcquireForm form,
					const std::string& unit, VpSkeleton::OwnerFill fill) override
				{
					Assert::IsTrue(id == kP13SourceRing && form == AcquireForm::Gpu && unit == SourcePlanes::kUnit);
					currentReserve = fill.reserveBytes;
					++replaceCalls;
					return VpSkeleton::SkeletonMemo::Registration::Registered;
				}
			};

			int host1080 = 0;
			int host4k = 0;
			CleanupGuard clean1080(&host1080), clean4k(&host4k);
			auto ring1080 = std::make_shared<Vpv::Capture::SourceRing>();
			auto ring4k = std::make_shared<Vpv::Capture::SourceRing>();
			Assert::IsTrue(SourceRingFeeds::Register(&host1080, ring1080));
			FeedUnregisterGuard feed1080(&host1080);
			Assert::IsTrue(SourceRingFeeds::Register(&host4k, ring4k));
			FeedUnregisterGuard feed4k(&host4k);

			MockReserveDemand demand;
			Vpv::Capture::SourcePlanesModule mod;
			Assert::IsTrue(mod.EnsureRegistered(&demand));
			Assert::AreEqual(1, demand.registerCalls);
			Assert::AreEqual<uint64_t>(0ull, demand.currentReserve);

			auto sendBegin = [&](const void* host, int w, int h, int64_t seq) {
				RE::FrameContext c;
				c.host = host;
				c.phase = RE::FramePhase::Begin;
				c.width = w;
				c.height = h;
				c.seq = seq;
				mod.OnFrame(c);
			};

			// Wanted() == false -> 0 B reservation.
			ring1080->SetWanted(false);
			sendBegin(&host1080, 1920, 1080, 1);
			Assert::AreEqual<uint64_t>(0ull, demand.currentReserve);
			Assert::AreEqual(0, demand.replaceCalls);

			// 1080p luma only -> 1920 * 1080 * 2 = 4,147,200 B.
			ring1080->SetWanted(true);
			sendBegin(&host1080, 1920, 1080, 2);
			Assert::AreEqual<uint64_t>(4147200ull, demand.currentReserve);

			// Chroma ahead enabled -> 1920 * 1080 * 4 = 8,294,400 B.
			ring1080->SetChromaAheadWanted(true);
			sendBegin(&host1080, 1920, 1080, 3);
			Assert::AreEqual<uint64_t>(8294400ull, demand.currentReserve);

			// Second 4K luma host -> max(8,294,400, 3840 * 2160 * 2) = 16,588,800 B.
			ring4k->SetWanted(true);
			sendBegin(&host4k, 3840, 2160, 1);
			Assert::AreEqual<uint64_t>(16588800ull, demand.currentReserve);

			// GpuReleased on 4K host -> drops back to 1080p host's 8,294,400 B.
			RE::LifecycleFacts rel4k;
			rel4k.host = &host4k;
			rel4k.kind = RE::Lifecycle::GpuReleased;
			mod.OnLifecycle(rel4k);
			Assert::AreEqual<uint64_t>(8294400ull, demand.currentReserve);

			// OriginalPathway(true) on remaining host -> 0 B.
			{
				OriginalPathwayScope orig(&host1080);
				sendBegin(&host1080, 1920, 1080, 4);
				Assert::AreEqual<uint64_t>(0ull, demand.currentReserve);
			}

			// Restored to VP-V -> 8,294,400 B again, then Shutdown -> 0 B.
			sendBegin(&host1080, 1920, 1080, 5);
			Assert::AreEqual<uint64_t>(8294400ull, demand.currentReserve);
			RE::LifecycleFacts shut1080;
			shut1080.host = &host1080;
			shut1080.kind = RE::Lifecycle::Shutdown;
			mod.OnLifecycle(shut1080);
			Assert::AreEqual<uint64_t>(0ull, demand.currentReserve);
		}

	private:
		struct CleanupGuard
		{
			const void* host;
			explicit CleanupGuard(const void* h) : host(h) {}
			~CleanupGuard() { SourcePlanes::Forget(host); }
		};

		struct FeedUnregisterGuard
		{
			const void* host;
			explicit FeedUnregisterGuard(const void* h) : host(h) {}
			~FeedUnregisterGuard() { SourceRingFeeds::Unregister(host); }
		};

		class BaseOnlyFeedStub : public ISourceRingFeed
		{
		public:
			bool Wanted() const override { return false; }
			void Feed(const AheadFrame*, size_t) override {}
		};

		static void OfferTwoPlaneEntrance(SlotRig& rig, uint64_t seq, pl_color_system sys, int colorDepth)
		{
			pl_frame image{};
			image.num_planes = 2;
			image.planes[0].texture = &rig.luma;
			image.planes[0].components = 1;
			image.planes[1].texture = &rig.chroma;
			image.planes[1].components = 2;
			image.repr.sys = sys;
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;
			image.repr.bits.color_depth = colorDepth;
			image.repr.bits.sample_depth = 16;
			RE::FrameContext c;
			c.host = rig.host;
			c.phase = RE::FramePhase::Entrance;
			c.seq = int64_t(seq);
			c.generation = 1;
			c.image = &image;
			rig.module.OnFrame(c);
		}
	};
}
