// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP4 T1 / T2 / T7 (fp4-spec.md scope 1, 3, 5): the temporal-detail HOST UNIT (repair/temporal_detail/host/TdHostConnection.h).
//
// T1 TdHostConnectionOffIdentityTests - THE BIT-IDENTITY PROOF. With temporal_detail = off (the default) and in the Original pathway
//    with temporal_detail = on / shadow, the unit does NOTHING: zero calls on the skeleton facade (no demand -> the lane graph and the
//    P16 summary demand are exactly the base's, which only external declarations can change), zero product reads, no state (the per-frame
//    input keeps no buffer, the snapshot is the placeholder, no stand-in, no status text), the TD read of every consumer is byte-identical
//    to the base's constant read (kEngineRequestedToday), VectorDemand::Input is field-by-field the base Input,
//    the TD pipeline slot does not run (entrance list, every UpstreamKey and the
//    plan's log text carry no trace of it), and an active unit switched to Original / off returns to exactly that state.
//    Negative control in every method: the SAME fixtures with temporal_detail = shadow make each observable move (calls, reads, status,
//    request flag), so each zero above is a measurement that can fail.
// T2 TdHostConnectionShadowTests - shadow declares ONE raising demand for P15 / P16 / focus map (+ face mask only while face_detect is
//    on) and TD's camera consumer, withdraws it on off / Original / Release, keeps the snapshot validity equal to what was read, and a
//    role-less P15 record engages the P15 stand-in (negative control: a produced Peak record engages nothing and is a confirmed peak).
// T7 TdCtrlIStatusWiredTests - the shadow / on line says "picture pass not connected" and names every engaged stand-in; with the
//    products present those stand-ins are not named (negative control).
//
// RED on 74653bd4b: TdHostConnection.h, TdV2SharedProducts.h and the PipelineSlots entry "repair.temporal_detail" do not exist
// (compile-excluded in the red phase; the slot check looks the slot up by name).
// No numeric bar is fitted: every count is derived in place (one declaration per module, one withdrawal per declaration, zero while off).
// CPU only. Built with the test project's precompiled header (OutputSegments.h, as AppearanceStatusTests).
#include "pch.h"
#include "CppUnitTest.h"

#include "TdHostTestSupport.h"

#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/SlotRegistry.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/segments/OutputSegments.h>

#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace TdHostConnectionTestsNs
{
	using TdHostTestSupport::RecordingDemand;
	using TdHostTestSupport::RecordingProducts;
	using TdV2::StandInKind;
	using TdV2::TdHostConnection;

	// Any distinct address is a renderer host key for the skeleton (it is only compared).
	const int kHostA = 0;
	const void* HostKey() { return &kHostA; }

	// A 1080-line raster: the delivered size is read from the frame, never fixed in the unit (another size is used in TdAdapterTests).
	constexpr int kW = 1920;
	constexpr int kH = 1080;

	VpvRenderer::Fields FieldsWith(const char* temporalDetail)
	{
		VpvRenderer::Fields f;
		f.temporalDetail = temporalDetail;
		return f;
	}

	TdHostConnection::Frame FrameOf(const VpvRenderer::Fields& s, bool original, uint64_t seq, RecordingDemand& demand,
		RecordingProducts& products)
	{
		TdHostConnection::Frame f;
		f.settings = &s;
		f.originalPathway = original;
		f.host = HostKey();
		f.seq = seq;
		f.width = kW;
		f.height = kH;
		f.timeUs = int64_t(seq) * 41708;
		f.demand = &demand;
		f.products = &products;
		return f;
	}

	// Every product of `seq` present (P15 Peak, P16, focus map, face mask with one face).
	void PublishAll(RecordingProducts& p, uint64_t seq)
	{
		p.p15[seq] = TdHostTestSupport::P15Record(seq, QualityPattern::FrameRole::Peak, true);
		p.p16[seq] = TdHostTestSupport::P16Entry(seq, 1.25, 8.0, 0x1234u + uint32_t(seq));
		p.focus[seq] = TdHostTestSupport::FocusBytes(kW, kH, 3, 4, uint16_t(FocusMap::kValid | FocusMap::kChanged), 0.75f);
		p.face[seq] = TdHostTestSupport::FaceBytes(kW, kH, { TdHostTestSupport::BoxAt(160.0f, 160.0f, 320.0f, 352.0f) });
	}

	bool SameDecision(const FallbackCatalog::Decision& a, const FallbackCatalog::Decision& b)
	{
		return a.engaged == b.engaged && a.id == b.id && a.reason == b.reason;
	}

	bool SameRead(const TdProducts::ReadResult& a, const TdProducts::ReadResult& b)
	{
		return a.requested == b.requested && a.usable == b.usable && a.missingMask == b.missingMask && a.causeMask == b.causeMask &&
			a.reason == b.reason && SameDecision(a.fallback, b.fallback);
	}

	// The TD read of every consumer equals the BASE read (74653bd4b: Read(consumer, PlaceholderSnapshot(), kEngineRequestedToday, 0)).
	void AssertEveryReadIsTheBaseRead(const wchar_t* why)
	{
		using TdProducts::Consumer;
		for (Consumer c : { Consumer::AdaptiveScaler, Consumer::DitherNeed, Consumer::SigmaDelta, Consumer::ChromaStage, Consumer::Deband,
			Consumer::Engine })
		{
			const TdProducts::ReadResult base = TdProducts::Read(c, TdProducts::PlaceholderSnapshot(), TdProducts::kEngineRequestedToday, 0);
			Assert::IsTrue(SameRead(base, TdProducts::ReadToday(c)), why);
		}
	}

	// Every member of VectorDemand::Input (field by field: the struct has padding, so no memcmp).
	bool SameInput(const VectorDemand::Input& a, const VectorDemand::Input& b)
	{
		if (a.enabled != b.enabled || a.slotsRun != b.slotsRun || a.lowLatency != b.lowLatency || a.queueAheadCapacity != b.queueAheadCapacity ||
			a.smoothMotion != b.smoothMotion || a.interlaced != b.interlaced || a.pairsExpected != b.pairsExpected ||
			a.pairsDeliberatelyOff != b.pairsDeliberatelyOff)
			return false;
		for (int i = 0; i < VectorDemand::kConsumerCount; ++i)
			if (a.wants[i] != b.wants[i])
				return false;
		return true;
	}

	// The unit holds exactly the state it had before its first frame (never-constructed-equivalent).
	void AssertPristine(const TdHostConnection& c, const wchar_t* why)
	{
		Assert::IsFalse(c.Active(), why);
		Assert::IsFalse(c.WantsVectors(), why);
		Assert::IsTrue(c.CurrentMode() == TdV2::Mode::Off, why);
		Assert::IsFalse(c.FaceDeclared(), why);
		Assert::IsTrue(c.StatusLine().empty(), why);
		Assert::IsTrue(c.StatusShown().empty(), why);   // the Ctrl+I / Config getter adds no line: the module text is the base text
		Assert::AreEqual(size_t(0), c.StandIns().ActiveCount(), why);
		const TdV2::TdHostFrameInput& in = c.LastInput();
		Assert::AreEqual(uint64_t(0), in.seq, why);
		Assert::IsFalse(in.grid.Valid(), why);
		// No allocation: no cell buffer was ever sized (capacity, not size: a cleared vector keeps its storage).
		Assert::AreEqual(size_t(0), in.faceMask.cells.capacity(), why);
		Assert::AreEqual(size_t(0), in.focusChange.cells.capacity(), why);
		Assert::AreEqual(size_t(0), in.codingGrid.cells.capacity(), why);
		Assert::IsNull(in.FaceMaskCells(), why);
		Assert::IsNull(in.FocusChangeCells(), why);
		Assert::IsFalse(c.Snapshot().engineRequested, why);
		Assert::IsTrue(c.Snapshot().View() == TdProducts::PlaceholderSnapshot(), why);
		Assert::IsFalse(TdProducts::EngineRequested(), why);
	}

	// Detects a member the engine would read as a defocused-cell input (TdV2Gpu.h TryGetExplicitDefocusedImpl reads
	// explicitDefocusedCells) or the removed FP4 field names (defocused / DefocusedCells).
	template <class T> auto HasExplicitDefocused(int) -> decltype(void(&T::explicitDefocusedCells), std::true_type());
	template <class T> std::false_type HasExplicitDefocused(...);
	template <class T> auto HasDefocusedField(int) -> decltype(void(&T::defocused), std::true_type());
	template <class T> std::false_type HasDefocusedField(...);
	template <class T> auto HasDefocusedAccessor(int) -> decltype(void(&T::DefocusedCells), std::true_type());
	template <class T> std::false_type HasDefocusedAccessor(...);
	template <class T> struct HasDefocusedMember
		: std::integral_constant<bool, decltype(HasExplicitDefocused<T>(0))::value || decltype(HasDefocusedField<T>(0))::value ||
			decltype(HasDefocusedAccessor<T>(0))::value> {};
	struct DefocusProbe { std::vector<uint8_t> defocused; };

	// Frames of an ordinary stretch: consecutive seqs, a seq jump (seek) and a repeat.
	const uint64_t kSeqs[] = { 100, 101, 102, 140, 140, 141 };

	TEST_CLASS(TdHostConnectionOffIdentityTests)
	{
	public:

		TEST_METHOD(DefaultSettingsMakeNoCallNoReadNoStateAndTheBaseReads)
		{
			const VpvRenderer::Fields defaults;
			Assert::AreEqual(std::string("off"), defaults.temporalDetail, L"fixture: temporal_detail defaults to off (owner 12-05)");
			RecordingDemand demand;
			RecordingProducts products;
			demand.faceWanted = true;   // even with face_detect on, off asks nothing
			for (uint64_t s : kSeqs)
				PublishAll(products, s);
			TdHostConnection conn;
			for (uint64_t s : kSeqs)
				conn.OnFrame(FrameOf(defaults, false, s, demand, products));
			Assert::AreEqual(0ull, demand.TotalCalls(), L"off: not one call on the skeleton facade (demand, memo, queries)");
			Assert::AreEqual(0ull, products.TotalReads(), L"off: no shared product is read");
			Assert::AreEqual(0ull, conn.DemandDeclarations());
			AssertPristine(conn, L"off: the unit is exactly as constructed");
			AssertEveryReadIsTheBaseRead(L"off: every TD consumer read is the base read");
			conn.Release();
			Assert::AreEqual(0ull, demand.TotalCalls(), L"off: Release of a never-active unit calls nothing");

			// Negative control: the same fixtures with shadow move every observable above.
			RecordingDemand liveDemand;
			RecordingProducts liveProducts;
			for (uint64_t s : kSeqs)
				PublishAll(liveProducts, s);
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			TdHostConnection live;
			live.OnFrame(FrameOf(shadow, false, kSeqs[0], liveDemand, liveProducts));
			Assert::IsTrue(liveDemand.setRaising > 0, L"control: shadow declares");
			Assert::IsTrue(liveProducts.TotalReads() > 0, L"control: shadow reads");
			Assert::IsTrue(live.Active() && live.WantsVectors() && !live.StatusLine().empty(), L"control: shadow has state");
			Assert::IsTrue(live.LastInput().grid.Valid(), L"control: shadow fills the frame input");
			Assert::IsTrue(TdProducts::EngineRequested(), L"control: shadow raises the request");
			bool anyDiffers = false;
			for (TdProducts::Consumer c : { TdProducts::Consumer::DitherNeed, TdProducts::Consumer::Deband })
				anyDiffers = anyDiffers || !SameRead(TdProducts::Read(c, TdProducts::PlaceholderSnapshot(), false, 0), TdProducts::ReadToday(c));
			Assert::IsTrue(anyDiffers, L"control: a requested read is not the base read (the identity check can fail)");
			live.Release();
		}

		TEST_METHOD(OriginalPathwayWithTdOnOrShadowMakesNoCallNoReadNoState)
		{
			for (const char* mode : { "on", "shadow" })
			{
				const VpvRenderer::Fields s = FieldsWith(mode);
				RecordingDemand demand;
				RecordingProducts products;
				demand.faceWanted = true;
				for (uint64_t q : kSeqs)
					PublishAll(products, q);
				TdHostConnection conn;
				for (uint64_t q : kSeqs)
					conn.OnFrame(FrameOf(s, true, q, demand, products));
				Assert::AreEqual(0ull, demand.TotalCalls(), L"Original: not one call on the skeleton facade");
				Assert::AreEqual(0ull, products.TotalReads(), L"Original: no product read");
				AssertPristine(conn, L"Original: the unit is exactly as constructed");
				AssertEveryReadIsTheBaseRead(L"Original: every TD consumer read is the base read");

				// Negative control: the same settings outside the Original pathway do declare.
				RecordingDemand control;
				TdHostConnection live;
				live.OnFrame(FrameOf(s, false, kSeqs[0], control, products));
				Assert::AreEqual(1ull, control.setRaising, L"control: the same settings outside Original declare once");
				live.Release();
			}
		}

		TEST_METHOD(AnActiveUnitSwitchedToOriginalOrOffReturnsToThePristineState)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			const VpvRenderer::Fields on = FieldsWith("on");
			const VpvRenderer::Fields off;
			for (int leave = 0; leave < 2; ++leave)   // 0: temporal_detail -> off; 1: the pathway -> Original (setting still on)
			{
				RecordingDemand demand;
				RecordingProducts products;
				for (uint64_t q : kSeqs)
					PublishAll(products, q);
				TdHostConnection conn;
				conn.OnFrame(FrameOf(leave == 0 ? shadow : on, false, kSeqs[0], demand, products));
				Assert::IsTrue(conn.Active(), L"fixture: active");
				Assert::AreEqual(1ull, demand.setRaising);
				conn.OnFrame(FrameOf(leave == 0 ? off : on, leave == 1, kSeqs[1], demand, products));
				// One withdrawal per declaration, of this owner on this host.
				Assert::AreEqual(1ull, demand.clears, L"leaving withdraws the one declaration");
				Assert::IsFalse(demand.registered[HostKey()], L"no entry left registered");
				const unsigned long long callsAfterLeave = demand.TotalCalls();
				const unsigned long long readsAfterLeave = products.TotalReads();
				AssertPristine(conn, L"after leaving: pristine (the status line, stand-ins, input and request are gone)");
				AssertEveryReadIsTheBaseRead(L"after leaving: every TD consumer read is the base read");
				for (size_t i = 2; i < sizeof(kSeqs) / sizeof(kSeqs[0]); ++i)
					conn.OnFrame(FrameOf(leave == 0 ? off : on, leave == 1, kSeqs[i], demand, products));
				Assert::AreEqual(callsAfterLeave, demand.TotalCalls(), L"the frames after leaving call nothing");
				Assert::AreEqual(readsAfterLeave, products.TotalReads(), L"the frames after leaving read nothing");
			}
		}

		TEST_METHOD(VectorDemandInputIsTheBaseInputWhileOff)
		{
			// The renderer feeds VectorDemandHost::temporalDetailActive from TdHostConnection::WantsVectors(); the base build had no such
			// field, so its Input is the one with the flag at its default.
			const VpvRenderer::Fields defaults;
			VpvRenderer::Fields originalOn = FieldsWith("on");
			const PipelineSlots::Registry slots;
			RecordingDemand demand;
			RecordingProducts products;
			TdHostConnection offConn, originalConn;
			for (uint64_t q : kSeqs)
			{
				offConn.OnFrame(FrameOf(defaults, false, q, demand, products));
				originalConn.OnFrame(FrameOf(originalOn, true, q, demand, products));
			}
			const Vpv::MotionHost::VectorDemandHost base{ defaults, slots };
			const VectorDemand::Input baseIn = Vpv::MotionHost::BuildVectorDemandInput(base, false);
			for (const TdHostConnection* c : { &offConn, &originalConn })
			{
				Vpv::MotionHost::VectorDemandHost h{ defaults, slots };
				h.temporalDetailActive = c->WantsVectors();
				const VectorDemand::Input in = Vpv::MotionHost::BuildVectorDemandInput(h, false);
				Assert::IsTrue(SameInput(baseIn, in), L"off / Original: VectorDemand::Input identical, field by field, to the base Input");
				Assert::IsFalse(in.wants[static_cast<int>(VectorDemand::Consumer::TemporalDetail)]);
			}

			// Negative control: a shadow unit asks the engine, and the byte comparison sees it.
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			TdHostConnection live;
			live.OnFrame(FrameOf(shadow, false, kSeqs[0], demand, products));
			Vpv::MotionHost::VectorDemandHost h{ defaults, slots };
			h.temporalDetailActive = live.WantsVectors();
			const VectorDemand::Input liveIn = Vpv::MotionHost::BuildVectorDemandInput(h, false);
			Assert::IsTrue(liveIn.wants[static_cast<int>(VectorDemand::Consumer::TemporalDetail)], L"control: shadow wants vectors");
			Assert::IsFalse(SameInput(baseIn, liveIn), L"control: the comparison can fail");
			live.Release();
		}

		TEST_METHOD(TheTdSlotDoesNotRunInTheDefaultOriginalOrShadowPlan)
		{
			const PipelineSlots::Id td = PipelineSlots::FromName("repair.temporal_detail");
			Assert::IsTrue(td != PipelineSlots::Id::Count, L"repair.temporal_detail is a pipeline slot (scope 4)");
			const char* name = PipelineSlots::Get(td).name;

			VpvRenderer::Fields defaults;
			VpvRenderer::Fields originalOn = FieldsWith("on");
			originalOn.pipelineOriginalPathway = true;
			const VpvRenderer::Fields shadow = FieldsWith("shadow");   // ruling 12-05: a placeholder until the picture pass exists
			for (const VpvRenderer::Fields* s : std::initializer_list<const VpvRenderer::Fields*>{ &defaults, &originalOn, &shadow })
			{
				const OutputSegments::PipelineSlotsPlan plan = OutputSegments::BuildPipelineSlotsPlan(*s);
				Assert::IsFalse(plan.next.Runs(td), L"TD off / Original / shadow: the TD slot runs no pass and registers no hook");
				const std::vector<PipelineSlots::Id>& entrance = plan.next.ActiveEntrance();
				Assert::IsTrue(std::find(entrance.begin(), entrance.end(), td) == entrance.end(), L"not an entrance stage");
				for (const PipelineSlots::Info& info : PipelineSlots::Slots())
					Assert::IsTrue(plan.next.UpstreamKey(info.id).find(name) == std::string::npos,
						L"no net fingerprint key (UpstreamKey) changes while TD is off");
				Assert::IsTrue(plan.logState.find(name) == std::string::npos, L"the logged entrance is the base one");
			}

			// Negative control: the same plan with the slot made to run carries it into the keys the checks above read.
			OutputSegments::PipelineSlotsPlan control = OutputSegments::BuildPipelineSlotsPlan(defaults);
			control.next.SetComponent(td, true);
			control.next.SetEnabled(td, true);
			Assert::IsTrue(control.next.UpstreamKey(PipelineSlots::Id::RepairDeband).find(name) != std::string::npos,
				L"control: a running TD slot changes deband's UpstreamKey");
		}
	};

	TEST_CLASS(TdHostConnectionShadowTests)
	{
	public:

		TEST_METHOD(ShadowDeclaresOneRaisingDemandForP15P16FocusAndNoFaceWhileFaceDetectIsOff)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			RecordingDemand demand;
			RecordingProducts products;
			demand.faceWanted = false;
			TdHostConnection conn;
			for (uint64_t q : kSeqs)
				conn.OnFrame(FrameOf(shadow, false, q, demand, products));
			// One entry per module: declared on the first frame, never re-declared while nothing about it changed.
			Assert::AreEqual(1ull, demand.setRaising, L"one raising declaration");
			Assert::AreEqual(0ull, demand.setPlain, L"raising, not plain: the lane runs FOR temporal detail");
			Assert::AreEqual(0ull, demand.clears);
			const RecordingDemand::Declaration& d = demand.declarations.back();
			Assert::IsTrue(d.host == HostKey() && d.owner == static_cast<const void*>(&conn), L"this renderer, this unit");
			Assert::AreEqual(std::string("temporal detail"), d.reason, L"Ctrl+I names the consumer");
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kQualityPattern), L"P15");
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kCodingEvidence), L"P16");
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kFocusMap), L"focus map");
			Assert::IsFalse(demand.LastDeclares(VpSkeleton::kFaceMask), L"no face mask while face_detect is off");
			const uint16_t cameraTd = uint16_t(CameraLink::kCameraConsumerIdBase + int(CameraLink::CameraConsumer::TemporalDetail));
			bool camera = false;
			for (const VpSkeleton::ConsumerDecl& c : d.consumers)
				camera = camera || c.id == cameraTd;
			Assert::IsTrue(camera, L"TD's camera consumer is declared with it");
			Assert::AreEqual(0ull, products.faceReads, L"the face mask is not read while face_detect is off");
			Assert::IsTrue(conn.StatusLine().find("face mask: off") != std::string::npos, L"visible: face mask off");
			Assert::IsTrue(conn.Active() && conn.WantsVectors() && TdProducts::EngineRequested());
			conn.Release();
		}

		TEST_METHOD(FaceDetectOnAddsTheFaceMaskAndATurnBackRedeclaresWithoutIt)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 1);
			PublishAll(products, 2);
			demand.faceWanted = true;
			TdHostConnection conn;
			conn.OnFrame(FrameOf(shadow, false, 1, demand, products));
			Assert::AreEqual(1ull, demand.setRaising);
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kFaceMask), L"face_detect on: face mask declared");
			Assert::IsTrue(conn.FaceDeclared());
			Assert::IsTrue(products.faceReads > 0, L"face_detect on: face mask read");
			Assert::IsTrue(conn.LastInput().FaceMaskCells() != nullptr, L"the face mask reaches the frame input");
			// Present face mask: the face-mask-absent stand-in is not engaged (negative control of the next frame).
			// Counted without FaceNonRigidMask (it says "faces present", which frame 2 has not): frames 1 and 2 differ only in the face mask.
			auto otherThanFacesPresent = [&conn]() {
				return conn.StandIns().ActiveCount() - (conn.StandIns().IsActive(StandInKind::FaceNonRigidMask) ? 1u : 0u);
			};
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FaceMaskAbsent), L"control: mask present -> FaceMaskAbsent not engaged");
			const size_t presentStandIns = otherThanFacesPresent();
			products.face.erase(2);   // face_detect still on, the mask of frame 2 absent
			conn.OnFrame(FrameOf(shadow, false, 2, demand, products));
			Assert::AreEqual(presentStandIns + 1, otherThanFacesPresent(),
				L"face_detect on + mask absent engages exactly one more named stand-in (ruling 12-05)");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::FaceMaskAbsent), L"it is StandInKind::FaceMaskAbsent");
			Assert::IsTrue(conn.StatusLine().find("face") != std::string::npos, L"and the line names the face mask");
			Assert::IsNull(conn.LastInput().FaceMaskCells(), L"absent: no face mask in the frame input");
			demand.faceWanted = false;
			PublishAll(products, 3);
			conn.OnFrame(FrameOf(shadow, false, 3, demand, products));
			Assert::AreEqual(1ull, demand.clears, L"the old entry is withdrawn before the new one (never two entries)");
			Assert::AreEqual(2ull, demand.setRaising);
			Assert::IsFalse(demand.LastDeclares(VpSkeleton::kFaceMask), L"face_detect off again: no face mask");
			Assert::IsNull(conn.LastInput().FaceMaskCells(), L"no face mask in the frame input");
			conn.Release();
		}

		TEST_METHOD(SwitchingToOffOrReleaseWithdrawsTheDemandOnce)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			const VpvRenderer::Fields off;
			RecordingDemand demand;
			RecordingProducts products;
			TdHostConnection conn;
			conn.OnFrame(FrameOf(shadow, false, 1, demand, products));
			conn.OnFrame(FrameOf(off, false, 2, demand, products));
			Assert::AreEqual(1ull, demand.clears, L"off: withdrawn");
			Assert::IsFalse(demand.registered[HostKey()]);
			Assert::IsFalse(TdProducts::EngineRequested(), L"off: the request is withdrawn too");
			// Release (GpuReleased / shutdown) withdraws a live declaration exactly once and is idempotent.
			conn.OnFrame(FrameOf(shadow, false, 3, demand, products));
			Assert::AreEqual(2ull, demand.setRaising, L"on again: declared again");
			conn.Release();
			conn.Release();
			Assert::AreEqual(2ull, demand.clears, L"one withdrawal per declaration");
			Assert::IsFalse(demand.registered[HostKey()]);
			Assert::IsFalse(conn.Active());
			// Negative control: an active unit that is NOT released keeps its entry.
			RecordingDemand kept;
			TdHostConnection live;
			live.OnFrame(FrameOf(shadow, false, 1, kept, products));
			live.OnFrame(FrameOf(shadow, false, 2, kept, products));
			Assert::AreEqual(0ull, kept.clears, L"control: no withdrawal while shadow continues");
			Assert::IsTrue(kept.registered[HostKey()]);
			live.Release();
		}

		TEST_METHOD(TheEngineRequestIsHeldWhileAnyTdHostIsActive)
		{
			// Integrator ruling 12-05: TdProducts::EngineRequested() counts the active TD hosts (two renderers never clear each other).
			Assert::IsFalse(TdProducts::EngineRequested(), L"fixture: no active TD host at the start");
			static const int kHostB = 0;
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			const VpvRenderer::Fields off;
			RecordingDemand demand;
			RecordingProducts products;
			TdHostConnection a, b, idle;
			TdHostConnection::Frame fa = FrameOf(shadow, false, 1, demand, products);
			TdHostConnection::Frame fb = FrameOf(shadow, false, 1, demand, products);
			fb.host = &kHostB;
			a.OnFrame(fa);
			b.OnFrame(fb);
			Assert::IsTrue(TdProducts::EngineRequested(), L"two active hosts: requested");
			// Negative control: an idle (off) unit and its Release change nothing.
			idle.OnFrame(FrameOf(off, false, 1, demand, products));
			idle.Release();
			Assert::IsTrue(TdProducts::EngineRequested(), L"an off unit does not withdraw another host's request");
			a.Release();
			Assert::IsTrue(TdProducts::EngineRequested(), L"one host released: the other still requests");
			a.Release();
			Assert::IsTrue(TdProducts::EngineRequested(), L"a second Release of the same host does not count twice");
			fb.settings = &off;
			fb.seq = 2;
			b.OnFrame(fb);
			Assert::IsFalse(TdProducts::EngineRequested(), L"both inactive: not requested");
			AssertEveryReadIsTheBaseRead(L"no active host: every TD consumer read is the base read again");
		}

		TEST_METHOD(AFocusMapFillsFocusChangeCellsOnlyAndNoDefocusedField)
		{
			// Owner ruling 12-05: TD's behaviour is unchanged; option A (a defocus / bokeh veto) is NOT built. The per-frame input carries the
			// focus-change cells and no member the engine would read as explicitDefocusedCells (TdV2Gpu.h TryGetExplicitDefocusedImpl) nor the
			// removed FP4 names (defocused / DefocusedCells), so the engine's defocused input stays null as on the base.
			static_assert(!HasDefocusedMember<TdV2::TdHostFrameInput>::value, "TdHostFrameInput carries no defocused / bokeh cells");
			static_assert(!HasDefocusedMember<TdV2::FocusCellsResult>::value, "FocusCellsFrom classifies no defocused cells");
			static_assert(HasDefocusedMember<DefocusProbe>::value, "negative control: the trait sees such a member");

			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 30);
			// Block (3, 4) changed focus; block (6, 4) is fully defocused without a change. At 1080 lines the P11 block is 16 px = one TD
			// cell (RegionEvidence::BlockSizeFor(1080) == kBlockGridCellEdge), so a block index is its TD cell index.
			const FocusMap::Geometry g = FocusMap::Geometry::Make(kW, kH);
			Assert::AreEqual(int(QualityPattern::kBlockGridCellEdge), g.block, L"fixture: ratio 1 at 1080 lines");
			std::vector<uint8_t> focus = TdHostTestSupport::FocusBytes(kW, kH, 3, 4, uint16_t(FocusMap::kValid | FocusMap::kChanged), 0.0f);
			FocusMap::Block blurred;
			blurred.confidence = 1.0f;
			blurred.defocus = 1.0f;
			blurred.flags = FocusMap::kValid;
			FocusMap::Pack(blurred, focus.data() + (size_t(4) * size_t(g.gw) + size_t(6)) * size_t(FocusMap::kBytesPerBlock));
			products.focus[30] = focus;
			TdHostConnection conn;
			conn.OnFrame(FrameOf(shadow, false, 30, demand, products));
			const TdV2::TdHostFrameInput& in = conn.LastInput();
			Assert::IsTrue(in.FocusChangeCells() != nullptr, L"negative control: the focus-change cells ARE filled");
			Assert::AreEqual(size_t(1), in.focusChange.Count(), L"exactly the changed block's cell");
			Assert::AreEqual(uint8_t(1), in.focusChange.cells[size_t(4) * size_t(in.grid.cellsW) + size_t(3)]);
			Assert::AreEqual(uint8_t(0), in.focusChange.cells[size_t(4) * size_t(in.grid.cellsW) + size_t(6)],
				L"the defocused-only block is not vetoed");
			conn.Release();
		}

		TEST_METHOD(SnapshotValidityFollowsEachProductsPresence)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 10);   // seq 11: nothing published
			TdHostConnection conn;
			conn.OnFrame(FrameOf(shadow, false, 10, demand, products));
			Assert::IsTrue(conn.Snapshot().engineRequested);
			Assert::IsTrue(conn.Snapshot().snapshot.Of(VpSkeleton::kQualityPattern).published, L"P15 present -> published");
			Assert::IsTrue(conn.Snapshot().snapshot.Of(VpSkeleton::kCodingEvidence).published, L"P16 present -> published");
			Assert::IsTrue(conn.LastInput().codingGrid.valid, L"P16 present -> the coding grid is the shared summary");
			Assert::IsTrue(conn.LastInput().FocusChangeCells() != nullptr, L"focus present -> focus cells");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::P16BlockGrid), L"P16 present -> no P16 stand-in");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FocusMapK32), L"focus present -> no focus stand-in");
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::P15FramePattern), L"P15 present -> no P15 stand-in");

			conn.OnFrame(FrameOf(shadow, false, 11, demand, products));
			Assert::IsFalse(conn.Snapshot().snapshot.Of(VpSkeleton::kQualityPattern).published, L"P15 absent -> not published");
			Assert::IsFalse(conn.Snapshot().snapshot.Of(VpSkeleton::kCodingEvidence).published, L"P16 absent -> not published");
			Assert::IsFalse(conn.LastInput().codingGrid.valid);
			Assert::IsNull(conn.LastInput().FocusChangeCells(), L"focus absent -> no focus cells");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::P16BlockGrid), L"P16 absent -> P16 stand-in engaged");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::FocusMapK32), L"focus absent -> focus stand-in engaged");
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::P15FramePattern), L"P15 absent -> P15 stand-in engaged");
			Assert::AreEqual(uint64_t(11), conn.LastInput().seq, L"the input is the frame's own");
			conn.Release();
		}

		TEST_METHOD(AnUnknownP15RecordEngagesTheP15StandIn)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 20);
			PublishAll(products, 21);
			products.p15[21] = TdHostTestSupport::P15Record(21, QualityPattern::FrameRole::Peak, false);   // produced, no role
			TdHostConnection conn;
			conn.OnFrame(FrameOf(shadow, false, 21, demand, products));
			Assert::IsTrue(conn.StandIns().IsActive(StandInKind::P15FramePattern), L"a role-less record engages the P15 stand-in");
			Assert::IsTrue(conn.LastInput().role.role == QualityPattern::FrameRole::Unknown, L"its role is Unknown");
			Assert::IsFalse(conn.LastInput().role.isConfirmedPeak, L"never a confirmed peak");
			// Negative control: a produced Peak record engages nothing and is a confirmed peak.
			conn.OnFrame(FrameOf(shadow, false, 20, demand, products));
			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::P15FramePattern), L"control: produced Peak, no stand-in");
			Assert::IsTrue(conn.LastInput().role.isConfirmedPeak, L"control: confirmed peak");
			conn.Release();
		}

		// CF-1132 #3: Cropped frame (1920x800) with full-raster (1920x1080) kFaceMask and kFocusMap
		// resolves cleanly (hasFaceMask == true, hasFocus == true, zero FaceMaskSizeMismatch / FocusMapK32)
		// via both RecordingProducts and SkeletonMemo/SkeletonTdProducts. Negative controls:
		// (a) truncated uncropped 1920x1080 FaceMask (missing 1 soft row -> 1920x1076),
		// (b) smaller 64x64 FaceMask for 1920x1080,
		// (c) truncated cropped FaceMask with exact producer raster dims (1920x1080)
		// ALL fail closed with StandInKind::FaceMaskSizeMismatch!
		BEGIN_TEST_METHOD_ATTRIBUTE(CroppedFrameResolvesFullRasterFaceAndFocusWhileTruncatedFailClosed)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CroppedFrameResolvesFullRasterFaceAndFocusWhileTruncatedFailClosed)
		{
			const VpvRenderer::Fields shadow = FieldsWith("shadow");
			constexpr int kCropW = 1920;
			constexpr int kCropH = 800;
			const std::vector<FaceMask::Box> oneFace = {
				TdHostTestSupport::BoxAt(160.0f, 160.0f, 320.0f, 352.0f)
			};

			// 1. Cropped 1920x800 frame with full-raster 1920x1080 kFaceMask + kFocusMap via RecordingProducts.
			{
				RecordingDemand demand;
				demand.faceWanted = true;
				RecordingProducts products;
				PublishAll(products, 30);
				TdHostConnection conn;
				TdHostConnection::Frame f = FrameOf(shadow, false, 30, demand, products);
				f.width = kCropW;
				f.height = kCropH;
				conn.OnFrame(f);
				Assert::IsTrue(conn.LastInput().hasFaceMask,
					L"CF-1132 #3: cropped 1920x800 frame must resolve full-raster 1920x1080 kFaceMask");
				Assert::IsTrue(conn.LastInput().hasFocus,
					L"CF-1132 #3: cropped 1920x800 frame must resolve full-raster 1920x1080 kFocusMap");
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
					L"CF-1132 #3: zero FaceMaskSizeMismatch on valid full-raster FaceMask");
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FocusMapK32),
					L"CF-1132 #3: zero FocusMapK32 on valid full-raster FocusMap");
				conn.Release();
			}

			// 2. Cropped 1920x800 frame via production SkeletonTdProducts + SkeletonMemo carrying exact
			//    producer raster metadata (out.gpu.width = 1920, out.gpu.height = 1080), plus negative
			//    control (c): truncated FaceMask with exact raster metadata fails closed!
			{
				struct MemoDemand : public RecordingDemand
				{
					std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
					Vpv::Skeleton::FrameMemo MemoFor(const void* h, uint64_t seq) override
					{
						++memoFor;
						Vpv::Skeleton::FrameMemo fm;
						fm.memo = memo;
						fm.host = h;
						fm.seq = seq;
						return fm;
					}
				};

				std::shared_ptr<VpSkeleton::SkeletonMemo> memo = std::make_shared<VpSkeleton::SkeletonMemo>();
				memo->SetHost(HostKey());
				memo->SetRenderThread(std::this_thread::get_id());

				const std::vector<uint8_t> fullFace = TdHostTestSupport::FaceBytes(kW, kH, oneFace);
				const std::vector<uint8_t> fullFocus = TdHostTestSupport::FocusBytes(
					kW, kH, 3, 4, uint16_t(FocusMap::kValid | FocusMap::kChanged), 0.75f);
				std::vector<uint8_t> truncFace = fullFace;
				const size_t oneSoftRow = size_t(kW / FaceMask::kSoftPx);
				Assert::IsTrue(truncFace.size() > oneSoftRow, L"fixture: valid FaceMask exceeds one soft row");
				truncFace.resize(truncFace.size() - oneSoftRow);

				VpSkeleton::OwnerFill faceFill;
				faceFill.frameScoped = true;
				faceFill.fill = [&fullFace, &truncFace](const VpSkeleton::OwnerFillRequest& req,
					VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					out.bytes = (req.seq == 41u) ? truncFace : fullFace;
					out.gpu.width = uint32_t(kW);
					out.gpu.height = uint32_t(kH);
					return true;
				};
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kFaceMask), std::move(faceFill))
					== VpSkeleton::SkeletonMemo::Registration::Registered, L"kFaceMask CPU fill registered");

				VpSkeleton::OwnerFill focusFill;
				focusFill.frameScoped = true;
				focusFill.fill = [&fullFocus](const VpSkeleton::OwnerFillRequest&,
					VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
					out.bytes = fullFocus;
					out.gpu.width = uint32_t(kW);
					out.gpu.height = uint32_t(kH);
					return true;
				};
				Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kFocusMap), std::move(focusFill))
					== VpSkeleton::SkeletonMemo::Registration::Registered, L"kFocusMap CPU fill registered");

				MemoDemand memoDemand;
				memoDemand.memo = memo;
				memoDemand.faceWanted = true;

				TdHostConnection conn;
				TdHostConnection::Frame okFrame;
				okFrame.settings = &shadow;
				okFrame.host = HostKey();
				okFrame.seq = 40u;
				okFrame.width = kCropW;
				okFrame.height = kCropH;
				okFrame.timeUs = 40 * 41708;
				okFrame.demand = &memoDemand;
				okFrame.products = nullptr;
				conn.OnFrame(okFrame);
				Assert::IsTrue(conn.LastInput().hasFaceMask,
					L"SkeletonMemo cropped frame: full-raster kFaceMask resolved via exact raster metadata");
				Assert::IsTrue(conn.LastInput().hasFocus,
					L"SkeletonMemo cropped frame: full-raster kFocusMap resolved via exact raster metadata");
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
					L"SkeletonMemo cropped frame: zero FaceMaskSizeMismatch");
				Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FocusMapK32),
					L"SkeletonMemo cropped frame: zero FocusMapK32");

				// Negative control (c): truncated cropped FaceMask WITH exact raster dims (1920x1080)
				// MUST fail closed with FaceMaskSizeMismatch.
				TdHostConnection::Frame truncCropFrame = okFrame;
				truncCropFrame.seq = 41u;
				truncCropFrame.timeUs = 41 * 41708;
				conn.OnFrame(truncCropFrame);
				Assert::IsFalse(conn.LastInput().hasFaceMask,
					L"negative control (c): truncated cropped FaceMask with exact raster dims must fail closed");
				Assert::IsTrue(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
					L"negative control (c): truncated cropped FaceMask must engage FaceMaskSizeMismatch");
				conn.Release();
			}

			// 3. Negative control (a): truncated uncropped 1920x1080 FaceMask (missing 1 soft row -> 1920x1076)
			//    and negative control (b): smaller 64x64 FaceMask for 1920x1080 MUST fail closed.
			{
				RecordingDemand demand;
				demand.faceWanted = true;
				RecordingProducts products;
				PublishAll(products, 50);
				PublishAll(products, 51);

				std::vector<uint8_t> truncUncropped = TdHostTestSupport::FaceBytes(kW, kH, oneFace);
				const size_t oneSoftRow = size_t(kW / FaceMask::kSoftPx);
				truncUncropped.resize(truncUncropped.size() - oneSoftRow);
				products.face[50] = truncUncropped;
				products.face[51] = TdHostTestSupport::FaceBytes(64, 64, oneFace);

				TdHostConnection conn;
				conn.OnFrame(FrameOf(shadow, false, 50, demand, products));
				Assert::IsFalse(conn.LastInput().hasFaceMask,
					L"negative control (a): truncated uncropped 1920x1076 FaceMask must fail closed");
				Assert::IsTrue(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
					L"negative control (a): truncated uncropped FaceMask must engage FaceMaskSizeMismatch");

				conn.OnFrame(FrameOf(shadow, false, 51, demand, products));
				Assert::IsFalse(conn.LastInput().hasFaceMask,
					L"negative control (b): smaller 64x64 FaceMask for 1920x1080 must fail closed");
				Assert::IsTrue(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
					L"negative control (b): smaller 64x64 FaceMask must engage FaceMaskSizeMismatch");
				conn.Release();
			}
		}

		// CF-1132 #3: OnSettingsApplied releases an active TdHostConnection immediately while paused
		// (no further OnFrame) when switched to off or Original, while keeping it active on a no-op
		// shadow settings update (negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(OnSettingsAppliedReleasesActiveConnectionImmediatelyWhilePaused)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OnSettingsAppliedReleasesActiveConnectionImmediatelyWhilePaused)
		{
			const VpvRenderer::Fields shadowSettings = FieldsWith("shadow");
			const VpvRenderer::Fields offSettings = FieldsWith("off");
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 60);
			PublishAll(products, 61);

			TdHostConnection conn;
			conn.OnFrame(FrameOf(shadowSettings, false, 60, demand, products));
			Assert::IsTrue(conn.Active(), L"setup: connection active after OnFrame(shadow)");
			Assert::IsTrue(conn.WantsVectors(), L"setup: wants vectors while active");
			Assert::IsTrue(TdProducts::EngineRequested(), L"setup: TdProducts::EngineRequested true");
			Assert::IsFalse(conn.StatusShown().empty(), L"setup: status shown non-empty");

			// Negative control: SettingsApplied keeping shadow outside Original leaves connection active.
			conn.OnSettingsApplied(&shadowSettings, false);
			Assert::IsTrue(conn.Active(), L"negative control: shadow OnSettingsApplied keeps connection active");
			Assert::IsTrue(conn.WantsVectors(), L"negative control: still wants vectors");
			Assert::IsTrue(TdProducts::EngineRequested(), L"negative control: engine still requested");
			Assert::IsFalse(conn.StatusShown().empty(), L"negative control: status still shown");
			Assert::AreEqual(0ull, demand.clears, L"negative control: demand not cleared");

			// Case 1: while paused (no OnFrame), switch temporal_detail -> off.
			conn.OnSettingsApplied(&offSettings, false);
			Assert::IsFalse(conn.Active(), L"CF-1132 #3: off OnSettingsApplied deactivates immediately");
			Assert::IsFalse(conn.WantsVectors(), L"CF-1132 #3: off OnSettingsApplied clears WantsVectors");
			Assert::IsFalse(TdProducts::EngineRequested(),
				L"CF-1132 #3: off OnSettingsApplied releases TdProducts::EngineRequested");
			Assert::IsTrue(conn.StatusShown().empty(),
				L"CF-1132 #3: off OnSettingsApplied clears StatusShown");
			Assert::AreEqual(1ull, demand.clears, L"off OnSettingsApplied withdrew skeleton demand");

			// Case 2: reactivate, then while paused switch pathway -> Original (with shadowSettings).
			conn.OnFrame(FrameOf(shadowSettings, false, 61, demand, products));
			Assert::IsTrue(conn.Active() && conn.WantsVectors() && TdProducts::EngineRequested(),
				L"setup: connection reactivated for Original test");
			conn.OnSettingsApplied(&shadowSettings, true);
			Assert::IsFalse(conn.Active(), L"CF-1132 #3: Original OnSettingsApplied deactivates immediately");
			Assert::IsFalse(conn.WantsVectors(), L"CF-1132 #3: Original OnSettingsApplied clears WantsVectors");
			Assert::IsFalse(TdProducts::EngineRequested(),
				L"CF-1132 #3: Original OnSettingsApplied releases TdProducts::EngineRequested");
			Assert::IsTrue(conn.StatusShown().empty(),
				L"CF-1132 #3: Original OnSettingsApplied clears StatusShown");
			Assert::AreEqual(2ull, demand.clears, L"Original OnSettingsApplied withdrew skeleton demand");
		}
	};

	TEST_CLASS(TdCtrlIStatusWiredTests)
	{
	public:

		TEST_METHOD(ShadowAndOnLinesSayThePicturePassIsNotConnectedAndNameEngagedStandIns)
		{
			for (const char* mode : { "shadow", "on" })
			{
				const VpvRenderer::Fields s = FieldsWith(mode);
				RecordingDemand demand;
				RecordingProducts products;   // nothing published: every stand-in engages
				TdHostConnection conn;
				conn.OnFrame(FrameOf(s, false, 5, demand, products));
				const std::string line = conn.StatusLine();
				Assert::AreEqual(line, conn.StatusShown(), L"the Ctrl+I / Config getter shows the same line");
				Assert::IsTrue(line.find(std::string("Temporal detail: ") + mode) != std::string::npos, L"the mode, wired wording");
				Assert::IsTrue(line.find("picture pass not connected") == std::string::npos,
					L"Stage 4: connected Entrance picture pass never claims it is disconnected");
				Assert::IsTrue(line.find("not wired to live renderer") == std::string::npos, L"the read path IS wired: no stale wording");
				for (StandInKind k : { StandInKind::P15FramePattern, StandInKind::P16BlockGrid, StandInKind::FocusMapK32 })
				{
					Assert::IsTrue(conn.StandIns().IsActive(k), L"fixture: the stand-in is engaged");
					Assert::IsTrue(line.find(TdV2::MetaOf(k).statusText) != std::string::npos, L"every engaged stand-in is named");
				}
				const bool on = std::string(mode) == "on";
				Assert::AreEqual(on, line.find("picture pass active") != std::string::npos,
					L"Stage 4: mode on reports picture pass active; shadow reports shadow evaluation only");
				Assert::AreEqual(!on, line.find("shadow evaluation only (picture unchanged") != std::string::npos,
					L"Stage 4: mode shadow explicitly reports non-mutating shadow evaluation");

				// Disconnected fallback control: when picturePassConnected is false, the explicit unwired wording still surfaces.
				TdHostConnection::Frame unwired = FrameOf(s, false, 6, demand, products);
				unwired.picturePassConnected = false;
				conn.OnFrame(unwired);
				const std::string unwiredLine = conn.StatusLine();
				Assert::IsTrue(unwiredLine.find("picture pass not connected") != std::string::npos,
					L"never silent when picturePassConnected is false");
				Assert::AreEqual(on, unwiredLine.find("picture pass not connected yet (shadow only)") != std::string::npos,
					L"disconnected mode on says it runs as shadow only; shadow does not claim it");

				conn.Release();
				Assert::IsTrue(conn.StatusLine().empty(), L"released: no line");
			}
		}

		TEST_METHOD(PresentProductsAreNotNamedAsStandIns)
		{
			const VpvRenderer::Fields s = FieldsWith("shadow");
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 7);
			PublishAll(products, 6);
			PublishAll(products, 5);
			TdHostConnection conn;
			conn.OnFrame(FrameOf(s, false, 7, demand, products));
			const std::string line = conn.StatusLine();
			Assert::IsTrue(line.find("shadow evaluation only (picture unchanged") != std::string::npos);
			Assert::IsTrue(line.find("picture pass not connected") == std::string::npos);
			for (StandInKind k : { StandInKind::P15FramePattern, StandInKind::P16BlockGrid, StandInKind::FocusMapK32 })
			{
				Assert::IsFalse(conn.StandIns().IsActive(k), L"product present: its stand-in is not engaged");
				Assert::IsTrue(line.find(TdV2::MetaOf(k).statusText) == std::string::npos, L"and not named on the line");
			}
			conn.Release();
		}

		TEST_METHOD(Stage4HorizonDrivesAheadDeclaredSyncsFallbackAndPreservesOffOriginalZeroCost)
		{
			const VpvRenderer::Fields offS = FieldsWith("off");
			const VpvRenderer::Fields shadowS = FieldsWith("shadow");
			const VpvRenderer::Fields onS = FieldsWith("on");
			RecordingDemand demand;
			RecordingProducts products;
			TdHostConnection conn;

			// 1. Negative controls: temporal_detail = off and OriginalPathway perform zero demand, zero GPU alloc, zero picture mutation.
			conn.OnFrame(FrameOf(offS, false, 1, demand, products));
			conn.OnFrame(FrameOf(onS, true, 2, demand, products));
			Assert::AreEqual(0ull, demand.TotalCalls(), L"off and OriginalPathway must make zero demand calls");
			Assert::IsFalse(conn.HoldsGpuResources(), L"off and OriginalPathway must hold zero GPU resources");
			Assert::AreEqual(uint64_t(0), conn.AllocatedGpuBytes(), L"off and OriginalPathway must allocate zero GPU bytes");
			Assert::AreEqual(uint64_t(0), conn.LastDispatches(), L"off and OriginalPathway must run zero dispatches");
			Assert::AreEqual(uint64_t(0), conn.SparePrecomputeRuns(), L"off and OriginalPathway must run zero P3 spare slices");

			pl_frame srcDummy{}, outDummy{};
			srcDummy.num_planes = 1;
			Assert::IsFalse(conn.ApplyEntrancePicturePass(nullptr, nullptr, srcDummy, outDummy, 2, 1.0, 1.0, 0, false, false, nullptr),
				L"ApplyEntrancePicturePass must return false when inactive");

			// 2. Live Mode::On drives AheadDeclared() from UnifiedHorizonLadder::ActiveLeadE() and syncs FallbackCatalog decisions.
			FallbackCatalog::Decision lastFb{};
			auto captureFb = [&](const FallbackCatalog::Decision& d) { lastFb = d; };

			TdHostConnection::Frame f = FrameOf(onS, false, 10, demand, products);
			f.syncFallback = captureFb;
			conn.OnFrame(f);
			Assert::AreEqual(uint16_t(DelayBudget::kDesignDepth), conn.AheadDeclared(), L"H0: full design lookahead declared");
			Assert::IsTrue(conn.LastHorizonDecision().level == TdV2::HorizonLevel::FullH0);
			Assert::IsFalse(lastFb.engaged, L"H0 releases product.temporal_detail fallback");

			// H2 render assist trims persistent ActiveLeadE() 4 -> 3 and engages fallback visibly.
			f.seq = 11;
			f.farthestDerivativeMissing = true;
			f.renderHeadroomAllowsAssist = true;
			conn.OnFrame(f);
			Assert::IsTrue(conn.LastHorizonDecision().level == TdV2::HorizonLevel::RenderAssistH2);
			Assert::AreEqual(uint16_t(3), conn.AheadDeclared(), L"H2 trims AheadDeclared 4 -> 3");
			Assert::IsTrue(lastFb.engaged && lastFb.id == std::string("product.temporal_detail"),
				L"H2 must visibly engage product.temporal_detail fallback");

			// Sustained spare shortfall steps AheadDeclared 3 -> 2 -> 1 -> 0 (H3 backward-only).
			f.farthestDerivativeMissing = false;
			f.spareBudgetShort = true;
			f.seq = 12; conn.OnFrame(f); Assert::AreEqual(uint16_t(2), conn.AheadDeclared());
			f.seq = 13; conn.OnFrame(f); Assert::AreEqual(uint16_t(1), conn.AheadDeclared());
			f.seq = 14; conn.OnFrame(f);
			Assert::AreEqual(uint16_t(0), conn.AheadDeclared(), L"H3 backward-only declares 0 ahead frames");
			Assert::IsTrue(conn.LastHorizonDecision().level == TdV2::HorizonLevel::BackwardOnlyH3);

			// Shadow mode never mutates output pixels in ApplyEntrancePicturePass.
			TdHostConnection::Frame sh = FrameOf(shadowS, false, 15, demand, products);
			conn.OnFrame(sh);
			Assert::IsFalse(conn.ApplyEntrancePicturePass(nullptr, nullptr, srcDummy, outDummy, 15, 1.0, 1.0, 0, false, false, nullptr),
				L"Mode::Shadow must never alter Entrance picture planes");
			conn.Release();
		}
	};

	TEST_CLASS(TdHostConnectionCropAndLatencySeamTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CroppedLetterboxFaceAndFocusCellsAlignToCropOrigin)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CroppedLetterboxFaceAndFocusCellsAlignToCropOrigin)
		{
			// 320x240 full source raster letterboxed to 320x160 at cropOriginY = 48 (3 cells down).
			// A focus-change region at full-frame x=[96,128), y=[64,96) overlaps crop y=[16,48) (TD cell rows 1..2),
			// NOT crop y=[64,96) (TD cell rows 4..5).
			const FocusMap::Geometry g = FocusMap::Geometry::Make(320, 240);
			std::vector<uint8_t> bytes(g.Blocks() * size_t(FocusMap::kBytesPerBlock), 0u);
			FocusMap::Block hot{};
			hot.flags = FocusMap::kValid | FocusMap::kChanged;
			hot.defocus = 0.8f;
			hot.confidence = 1.0f;
			for (int by = 64 / g.block; by < 96 / g.block; ++by)
				for (int bx = 96 / g.block; bx < 128 / g.block; ++bx)
					FocusMap::Pack(hot, bytes.data() + (size_t(by) * size_t(g.gw) + size_t(bx)) * size_t(FocusMap::kBytesPerBlock));

			const TdV2::TdCellGrid tdCrop = TdV2::TdCellGrid::ForFrame(320, 160);
			TdV2::StandInRegistry siCrop;
			const TdV2::FocusCellsResult cropped = TdV2::FocusCellsFrom(
				g, bytes.data(), bytes.size(), tdCrop, &siCrop, 0.0f, 48.0f, 320, 160, 320, 240);
			Assert::IsTrue(cropped.produced);
			// Block row 2 covers source y=[64, 96) -> crop-local y=[16, 48) -> TD 16-px cell rows dy=1 and dy=2 at dx=6..7.
			Assert::AreEqual(uint8_t(1), cropped.focusChange.cells[size_t(1) * size_t(tdCrop.cellsW) + size_t(6)]);
			Assert::AreEqual(uint8_t(1), cropped.focusChange.cells[size_t(2) * size_t(tdCrop.cellsW) + size_t(6)]);
			Assert::AreEqual(uint8_t(0), cropped.focusChange.cells[size_t(0) * size_t(tdCrop.cellsW) + size_t(6)]);

			// Negative control: uncropped stretch (cropOriginY=0, cropH=240) puts block row 2 at different normalized rows.
			const TdV2::FocusCellsResult stretched = TdV2::FocusCellsFrom(
				g, bytes.data(), bytes.size(), tdCrop, nullptr, 0.0f, 0.0f, 0, 0, 0, 0);
			Assert::IsTrue(stretched.produced);
			Assert::AreEqual(uint8_t(0), stretched.focusChange.cells[size_t(1) * size_t(tdCrop.cellsW) + size_t(6)]);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CompetitiveAndDefaultGamesLatencyModesRefuseTdHostActivation)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CompetitiveAndDefaultGamesLatencyModesRefuseTdHostActivation)
		{
			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";
			fields.latencyMode = VpSkeleton::Admission::LatencyMode::Standard;

			TdV2::TdHostConnection conn;
			TdV2::TdHostConnection::Frame f;
			f.settings = &fields;
			f.host = &conn;
			f.seq = 1u;
			f.width = 320;
			f.height = 180;
			conn.OnFrame(f);
			Assert::IsTrue(conn.Active(), L"Standard latency mode activates TdHostConnection");

			// Switching to Competitive withdraws demand and deactivates immediately.
			fields.latencyMode = VpSkeleton::Admission::LatencyMode::Competitive;
			fields.tdGamesMode = true;
			f.seq = 2u;
			conn.OnFrame(f);
			Assert::IsFalse(conn.Active(), L"Competitive mode must refuse TD products even when tdGamesMode is true");

			// Games mode with tdGamesMode == false stays inactive; tdGamesMode == true activates with 0 lookahead.
			fields.latencyMode = VpSkeleton::Admission::LatencyMode::Games;
			fields.tdGamesMode = false;
			f.seq = 3u;
			conn.OnFrame(f);
			Assert::IsFalse(conn.Active(), L"Games mode with default tdGamesMode=false must stay inactive");

			fields.tdGamesMode = true;
			f.seq = 4u;
			conn.OnFrame(f);
			Assert::IsTrue(conn.Active(), L"Games mode with tdGamesMode=true activates backward-only TD");
			Assert::AreEqual(0, conn.UsableLeadE(), L"Games mode forces usable lookahead lead to 0");
			conn.Release();
		}
	};
}
