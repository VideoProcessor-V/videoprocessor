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
#include <VP-V/tests/support/HardwarePrerequisites.h>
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

			SourceRingFeeds::Unregister(&hostKey);
			ring->SetWanted(false);
			ring->ReleaseGraveyard();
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
			TargetLutGpuFixture fixture;
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Gpu,
				"QueuedP010LumaServedInTheSlotExactlyAndShortGrantDeclinedByName",
				fixture.Create(),
				"no D3D11 device for the CFA-3A slot GPU test"))
			{
				return;
			}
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
			slotMemo(shortMemo, planeBytes - 1u);
			SourceRingFeeds::Register(&hostKey, ring);
			ring->Update(&af, 1);

			// The short grant: a visible decline, by name, nothing allocated.
			const AcquireResult refused = shortMemo.Acquire(kP13SourceRing, queuedSeq, AcquireForm::Gpu);
			const std::string why = shortMemo.LastCause(kP13SourceRing);
			Assert::IsTrue(!refused.Ok() && Has(why, "p13: no VRAM grant for queued unpack"),
				(L"short grant: declined by name; cause: " + std::wstring(why.begin(), why.end())).c_str());
			Assert::IsTrue(shortMemo.GpuBytes() == 0 && ownerGpu.GetStats().live == 0, L"short grant: nothing allocated");

			// The full grant: served in the slot, a memo-owned R16 plane of the queued frame.
			slotMemo(fullMemo, planeBytes);
			const AcquireResult served = fullMemo.Acquire(kP13SourceRing, queuedSeq, AcquireForm::Gpu);
			const std::string cause = fullMemo.LastCause(kP13SourceRing);
			Assert::IsTrue(served.Ok(), (L"full grant: queued luma served in the slot; cause: " + std::wstring(cause.begin(), cause.end())).c_str());
			Assert::IsTrue(served.gpu.width == uint32_t(w) && served.gpu.height == uint32_t(hgt) && served.gpu.bytes == planeBytes,
				L"full grant: one R16 plane of the frame's size, charged to the grant");
			const Vpv::Capture::SourcePlaneSet* facts = SourcePlanes::FactsOf(served);
			Assert::IsTrue(facts != nullptr && facts->seq == queuedSeq && facts->sourceBits == 10 && !facts->fullRange,
				L"full grant: the queued frame's facts (P010: 10-bit, limited)");

			// Read the served plane back through a host-readable copy of the same format (a blit: no conversion).
			const pl_tex plane = static_cast<pl_tex>(served.gpu.resource);
			Assert::IsTrue(plane != nullptr && (plane->params.format->caps & PL_FMT_CAP_HOST_READABLE) != 0, L"R16 is host readable here");
			pl_tex_params rp{};
			rp.w = plane->params.w;
			rp.h = plane->params.h;
			rp.format = plane->params.format;
			rp.host_readable = true;
			rp.blit_dst = true;
			pl_tex readable = pl_tex_create(fixture.Gpu(), &rp);
			Assert::IsNotNull(readable, L"readable copy");
			pl_tex_blit_params bp{};
			bp.src = plane;
			bp.dst = readable;
			pl_tex_blit(fixture.Gpu(), &bp);
			std::vector<uint16_t> got(size_t(w) * size_t(hgt));
			pl_tex_transfer_params d{};
			d.tex = readable;
			d.ptr = got.data();
			Assert::IsTrue(pl_tex_download(fixture.Gpu(), &d), L"download");
			pl_tex_destroy(fixture.Gpu(), &readable);

			// The production CPU decode (AnalysisLumaSource, P010) of the same bytes: 0 code difference.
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

			SourceRingFeeds::Unregister(&hostKey);
			ring->SetWanted(false);
			ring->ReleaseGraveyard();
			shortMemo.ReleaseGpuSpots();
			fullMemo.ReleaseGpuSpots();
			ownerGpu.Release();
			early.Close();
			SourcePlanes::Forget(&hostKey);
		}

		// P13 strictly demand-gated queued chroma ahead (VariantKey{plane=2}, RG16) + packed 12-bit RGB (R12B) luma/chroma
		// ahead + RawSlotReleaseGuard zero-retention proof (a 1-slot EarlyUpload pool recycles its single raw slot for the
		// next arrival while SkeletonMemo continues holding both unpacked Scope::Window R16 + RG16 planes).
		BEGIN_TEST_METHOD_ATTRIBUTE(DemandGatedChromaAheadAndPackedRgbZeroSlotRetention)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DemandGatedChromaAheadAndPackedRgbZeroSlotRetention)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"WARP D3D11 + libplacebo test device");

			const int w = 64, hgt = 16;
			const size_t p010RowBytes = SourceUnpack::MinRowBytes(SourceUnpack::Packing::Planar16, w) + 8u;
			const size_t p010Rows = static_cast<size_t>(hgt + hgt / 2);
			std::vector<uint8_t> p010Raw(p010RowBytes * p010Rows, 0u);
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
				}
			}

			// 1-slot EarlyUpload pool: proves RawSlotReleaseGuard releases the raw slot immediately inside FillSourcePlane!
			EarlyUpload early;
			Assert::IsTrue(early.Open(fixture.Device(), fixture.Gpu(), 1), L"EarlyUpload::Open(1 slot)");
			EarlyUpload::SlotHandle slot1 = early.Upload(p010Raw.data(), p010RowBytes, static_cast<int>(p010Rows));
			Assert::IsTrue(slot1 != nullptr, L"slot1 uploaded");

			static int hostKey = 0;
			const uint64_t rendered = 100u, seqP010 = 101u, seqR12B = 102u;
			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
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
			payload1->rawBt2020 = true;
			AheadFrame af1;
			af1.seq = seqP010;
			af1.width = w;
			af1.height = hgt;
			af1.extension = std::static_pointer_cast<void>(payload1);
			payload1.reset();
			handoff1.reset();

			Vpv::Skeleton::OwnerGpuDevice ownerGpu(fixture.Gpu());
			SkeletonMemo gateOffMemo, activeMemo;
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

			// Negative control: with ChromaAheadWanted() == false, VariantKey{plane=2} declines with 0 bytes allocated.
			VariantKey chromaKey;
			chromaKey.plane = 2;
			const AcquireResult offRes = gateOffMemo.Acquire(kP13SourceRing, seqP010, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(!offRes.Ok() && Has(gateOffMemo.LastCause(kP13SourceRing), "p13: chroma ahead not built"));
			Assert::AreEqual<uint64_t>(0u, gateOffMemo.GpuBytes(), L"0 bytes allocated when chroma ahead is not demanded");

			// Enable chroma ahead demand and acquire BOTH plane 0 (R16) and plane 2 (RG16) on seqP010.
			ring->SetChromaAheadWanted(true);
			Assert::IsTrue(ring->ChromaAheadWanted());
			initMemo(activeMemo);
			ring->Update(&af1, 1);
			af1 = AheadFrame{};

			const AcquireResult p010Y = activeMemo.Acquire(kP13SourceRing, seqP010, AcquireForm::Gpu);
			const AcquireResult p010Uv = activeMemo.Acquire(kP13SourceRing, seqP010, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(p010Y.Ok() && p010Uv.Ok(), L"P010 luma + demand-gated RG16 chroma served");
			Assert::IsTrue(p010Uv.gpu.width == uint32_t(w / 2) && p010Uv.gpu.height == uint32_t(hgt / 2) && p010Uv.gpu.index == 1);
			const Vpv::Capture::SourcePlaneSet* uvFacts = SourcePlanes::FactsOf(p010Uv);
			Assert::IsTrue(uvFacts != nullptr && uvFacts->planes == 2 && uvFacts->components[1] == 2 && uvFacts->sourceBits == 10);
			Assert::IsTrue(uvFacts->shiftX[1] == -0.5f && uvFacts->shiftY[1] == -0.5f, L"BT.2020 4:2:0 carries PL_CHROMA_TOP_LEFT (-0.5, -0.5)");

			// Drop seqP010 from SourceRing + ReleaseGraveyard + pl_gpu_finish: while activeMemo STILL holds p010Y + p010Uv,
			// the 1-slot EarlyUpload pool MUST immediately recycle its single raw slot for seqR12B (0 raw slot retention!).
			ring->Update(nullptr, 0);
			Assert::AreEqual<size_t>(1u, ring->ReleaseGraveyard());
			pl_gpu_finish(fixture.Gpu());

			const size_t r12RowBytes = ((SourceUnpack::MinRowBytes(SourceUnpack::Packing::Rgb12, w) + 255u) / 256u) * 256u;
			std::vector<uint8_t> r12Raw(r12RowBytes * static_cast<size_t>(hgt), 0u);   // all-zero 12-bit full-range black -> Y12=256 (4096), Cb12=Cr12=2048 (32768)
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
			payload2->rawFullRange = true;
			payload2->rawBt2020 = false;
			AheadFrame af2;
			af2.seq = seqR12B;
			af2.width = w;
			af2.height = hgt;
			af2.extension = std::static_pointer_cast<void>(payload2);
			ring->Update(&af2, 1);

			const AcquireResult r12Y = activeMemo.Acquire(kP13SourceRing, seqR12B, AcquireForm::Gpu);
			const AcquireResult r12Uv = activeMemo.Acquire(kP13SourceRing, seqR12B, AcquireForm::Gpu, chromaKey);
			Assert::IsTrue(r12Y.Ok() && r12Uv.Ok(), L"Queued R12B 12-bit packed RGB unpacked to studio-limited R16 + 4:4:4 RG16");
			const Vpv::Capture::SourcePlaneSet* r12Facts = SourcePlanes::FactsOf(r12Y);
			const Vpv::Capture::SourcePlaneSet* r12UvFacts = SourcePlanes::FactsOf(r12Uv);
			Assert::IsTrue(r12Facts != nullptr && !r12Facts->rgb && !r12Facts->fullRange && r12Facts->sourceBits == 12 &&
				r12Facts->repr.levels == PL_COLOR_LEVELS_LIMITED && r12Facts->repr.bits.bit_shift == 4);
			Assert::IsTrue(r12UvFacts != nullptr && r12Uv.gpu.width == uint32_t(w) && r12Uv.gpu.height == uint32_t(hgt) &&
				r12UvFacts->shiftX[1] == 0.0f && r12UvFacts->shiftY[1] == 0.0f);

			// SetWanted(false) resets ChromaAheadWanted() automatically.
			ring->SetWanted(false);
			Assert::IsFalse(ring->ChromaAheadWanted());

			SourceRingFeeds::Unregister(&hostKey);
			ring->ReleaseGraveyard();
			gateOffMemo.ReleaseGpuSpots();
			activeMemo.ReleaseGpuSpots();
			ownerGpu.Release();
			early.Close();
			SourcePlanes::Forget(&hostKey);
		}
	};
}
