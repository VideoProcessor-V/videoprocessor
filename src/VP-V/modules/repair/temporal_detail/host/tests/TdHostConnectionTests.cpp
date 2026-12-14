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
#include <VP-V/tests/support/SharedTestPlCache.h>

#include <algorithm>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/log.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/repair/grain_split/GrainLevelGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <chrono>
#include <cstdio>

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

		BEGIN_TEST_METHOD_ATTRIBUTE(Stage4HorizonDrivesAheadDeclaredSyncsFallbackAndPreservesOffOriginalZeroCost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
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

		BEGIN_TEST_METHOD_ATTRIBUTE(FullSourceRasterCropBuildsFullPlaneGridAndPipelineSlotsOffReleasesImmediately)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FullSourceRasterCropBuildsFullPlaneGridAndPipelineSlotsOffReleasesImmediately)
		{
			// PROD-04: 2.39:1 letterboxed movie on 1920x1080 plane (crop 1920x800 at cropOriginY = 140).
			// Full-raster FaceMask (1920x1080) has a face at source y=[540, 700). ReadProducts MUST build input_.grid
			// over the full 1920x1080 source plane (120x68 cells) with zero FaceMaskSizeMismatch shutoff!
			VpvRenderer::Fields fields = FieldsWith("on");
			RecordingDemand demand;
			demand.faceWanted = true;
			RecordingProducts products;
			PublishAll(products, 40u);
			products.face[40u] = TdHostTestSupport::FaceBytes(1920, 1080,
				{ TdHostTestSupport::BoxAt(800.0f, 540.0f, 960.0f, 700.0f) });

			TdHostConnection conn;
			TdHostConnection::Frame f = FrameOf(fields, false, 40u, demand, products);
			f.width = 1920;
			f.height = 800;
			f.sourceWidth = 1920;
			f.sourceHeight = 1080;
			f.cropOriginX = 0.0f;
			f.cropOriginY = 140.0f;
			conn.OnFrame(f);

			Assert::IsFalse(conn.StandIns().IsActive(StandInKind::FaceMaskSizeMismatch),
				L"2.39:1 cropped frame with full-source 1920x1080 FaceMask must NOT trigger FaceMaskSizeMismatch");
			const TdV2::TdHostFrameInput& in = conn.LastInput();
			Assert::AreEqual(120, in.grid.cellsW);
			Assert::AreEqual(68, in.grid.cellsH);
			Assert::IsTrue(in.hasFaceMask);
			// Source y=560 -> full-plane cell row 35 (560/16 = 35), col 52 (832/16 = 52) must be masked, while bottom active row 56 (y=896) is unmasked!
			Assert::AreEqual(uint8_t(1), in.faceMask.cells[size_t(35) * size_t(in.grid.cellsW) + size_t(52)]);
			Assert::AreEqual(uint8_t(0), in.faceMask.cells[size_t(56) * size_t(in.grid.cellsW) + size_t(52)],
				L"Bottom active-picture quarter must NOT be shut off by fail-closed face mask");

			// PROD-20: pipeline_slots_off = "repair.temporal_detail" must withdraw demand and deactivate immediately.
			fields.pipelineSlotsOff = "scaling.rebase, repair.temporal_detail";
			f.seq = 41u;
			conn.OnFrame(f);
			Assert::IsFalse(conn.Active(), L"pipeline_slots_off = repair.temporal_detail must deactivate TdHostConnection");
			Assert::IsFalse(demand.registered[HostKey()], L"pipeline_slots_off must withdraw external demand");
		}
	};

	TEST_CLASS(TdHostConnectionSeamAuditTests)
	{
	private:
		struct HostWarpCtx
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;
			pl_gpu gpu = nullptr;
			pl_dispatch dispatch = nullptr;

			HostWarpCtx()
			{
				pl_log_params lp = pl_log_default_params;
				lp.log_level = PL_LOG_ERR;
				log = pl_log_create(PL_API_VER, &lp);
				Assert::IsNotNull(log, L"pl_log_create failed on WARP");
				const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
				d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
				Assert::IsNotNull(d3d11, L"pl_d3d11_create failed on WARP");
				gpu = d3d11->gpu;
				Assert::IsNotNull(gpu, L"WARP pl_gpu is null");
				dispatch = pl_dispatch_create(log, gpu);
				Assert::IsNotNull(dispatch, L"pl_dispatch_create failed on WARP");
			}

			~HostWarpCtx()
			{
				if (dispatch) pl_dispatch_destroy(&dispatch);
				if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
				if (log) pl_log_destroy(&log);
			}
		};

		struct HostTexGuard
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			HostTexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			HostTexGuard(const HostTexGuard&) = delete;
			HostTexGuard& operator=(const HostTexGuard&) = delete;
			HostTexGuard(HostTexGuard&& o) noexcept : gpu(o.gpu), tex(o.tex) { o.tex = nullptr; }
			~HostTexGuard() { if (tex && gpu) pl_tex_destroy(gpu, &tex); }
		};

		struct ScopedGovernorPlanGuard
		{
			const void* owner = nullptr;
			explicit ScopedGovernorPlanGuard(const void* o) : owner(o) {}
			~ScopedGovernorPlanGuard()
			{
				if (owner != nullptr)
					VpSkeleton::VramUsers::Instance().ClearGovernorPlan(owner);
			}
		};

		static HostTexGuard UploadFloatTex(pl_gpu gpu, int w, int h, const std::vector<float>& vals)
		{
			pl_tex_params tp{};
			tp.w = w;
			tp.h = h;
			tp.format = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R32F);
			tp.sampleable = true;
			tp.storable = false;
			tp.host_writable = true;
			tp.host_readable = true;
			pl_tex t = pl_tex_create(gpu, &tp);
			Assert::IsNotNull(t);
			pl_tex_transfer_params x{};
			x.tex = t;
			x.ptr = const_cast<float*>(vals.data());
			Assert::IsTrue(pl_tex_upload(gpu, &x));
			return HostTexGuard(gpu, t);
		}

		static std::vector<float> DownloadFloatTex(pl_gpu gpu, pl_tex t)
		{
			Assert::IsNotNull(t);
			std::vector<float> out(static_cast<size_t>(t->params.w) * static_cast<size_t>(t->params.h), 0.0f);
			pl_tex srcTex = t;
			HostTexGuard staging(gpu, nullptr);
			if (!t->params.host_readable)
			{
				pl_tex_params sp{};
				sp.w = t->params.w;
				sp.h = t->params.h;
				sp.format = t->params.format;
				sp.blit_dst = true;
				sp.host_readable = true;
				staging.tex = pl_tex_create(gpu, &sp);
				Assert::IsNotNull(staging.tex);
				pl_tex_blit_params bp{};
				bp.src = t;
				bp.dst = staging.tex;
				bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
				pl_tex_blit(gpu, &bp);
				srcTex = staging.tex;
			}
			pl_tex_transfer_params x{};
			x.tex = srcTex;
			x.ptr = out.data();
			Assert::IsTrue(pl_tex_download(gpu, &x));
			return out;
		}

	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam04_FullPlaneGridOffsetsCropLocalProductsWithoutDoubleOffset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam04_FullPlaneGridOffsetsCropLocalProductsWithoutDoubleOffset)
		{
			struct ScopedMemoDemand : public RecordingDemand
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

			const int fullW = 1920;
			const int fullH = 1080;
			const int cropW = 1920;
			const int cropH = 800;
			const float cropY = 144.0f;

			std::shared_ptr<VpSkeleton::SkeletonMemo> memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			memo->SetHost(HostKey());
			memo->SetRenderThread(std::this_thread::get_id());

			const FaceMask::Box localFaceBox = TdHostTestSupport::BoxAt(96.0f, 32.0f, 160.0f, 96.0f);
			const std::vector<uint8_t> cropLocalFace = TdHostTestSupport::FaceBytes(cropW, cropH, { localFaceBox });
			const std::vector<uint8_t> cropLocalFocus = TdHostTestSupport::FocusBytes(
				cropW, cropH, 6, 2, uint16_t(FocusMap::kValid | FocusMap::kChanged), 0.8f);

			const FaceMask::Box fullFaceBox = TdHostTestSupport::BoxAt(96.0f, 176.0f, 160.0f, 240.0f);
			const std::vector<uint8_t> fullRasterFace = TdHostTestSupport::FaceBytes(fullW, fullH, { fullFaceBox });
			const std::vector<uint8_t> fullRasterFocus = TdHostTestSupport::FocusBytes(
				fullW, fullH, 6, 10, uint16_t(FocusMap::kValid | FocusMap::kChanged), 0.8f);

			VpSkeleton::OwnerFill faceFill;
			faceFill.frameScoped = true;
			faceFill.fill = [&cropLocalFace, &fullRasterFace, cropW, cropH, fullW, fullH](
				const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				const bool useCropLocal = (req.seq == 100u);
				out.bytes = useCropLocal ? cropLocalFace : fullRasterFace;
				out.gpu.width = uint32_t(useCropLocal ? cropW : fullW);
				out.gpu.height = uint32_t(useCropLocal ? cropH : fullH);
				return true;
			};
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kFaceMask), std::move(faceFill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			VpSkeleton::OwnerFill focusFill;
			focusFill.frameScoped = true;
			focusFill.fill = [&cropLocalFocus, &fullRasterFocus, cropW, cropH, fullW, fullH](
				const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				const bool useCropLocal = (req.seq == 100u);
				out.bytes = useCropLocal ? cropLocalFocus : fullRasterFocus;
				out.gpu.width = uint32_t(useCropLocal ? cropW : fullW);
				out.gpu.height = uint32_t(useCropLocal ? cropH : fullH);
				return true;
			};
			Assert::IsTrue(memo->RegisterOwnerFill(VpSkeleton::kFocusMap, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kFocusMap), std::move(focusFill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			VpvRenderer::Fields fields;
			fields.temporalDetail = "shadow";
			ScopedMemoDemand demand;
			demand.memo = memo;
			demand.faceWanted = true;

			TdHostConnection conn;
			TdHostConnection::Frame f;
			f.settings = &fields;
			f.host = HostKey();
			f.seq = 100u;
			f.width = cropW;
			f.height = cropH;
			f.sourceWidth = fullW;
			f.sourceHeight = fullH;
			f.cropOriginX = 0.0f;
			f.cropOriginY = cropY;
			f.timeUs = 100 * 41708;
			f.demand = &demand;
			conn.OnFrame(f);

			Assert::AreEqual(fullW, conn.LastInput().width, L"SEAM-04: input width uses full source raster");
			Assert::AreEqual(fullH, conn.LastInput().height, L"SEAM-04: input height uses full source raster");
			Assert::AreEqual(120, conn.LastInput().grid.cellsW, L"SEAM-04: 1920px -> 120 TD cells");
			Assert::AreEqual(68, conn.LastInput().grid.cellsH, L"SEAM-04: 1080px -> 68 TD cells");
			Assert::IsTrue(conn.LastInput().hasFocus);
			Assert::IsTrue(conn.LastInput().hasFaceMask);
			Assert::IsFalse(conn.StandIns().IsActive(TdV2::StandInKind::FaceMaskSizeMismatch));
			Assert::AreEqual(uint8_t(1), conn.LastInput().focusChange.cells[size_t(11) * 120u + 6u],
				L"SEAM-04: crop-local focus y=[32,64) shifted by cropOriginY=144 lands on full-plane row 11");
			Assert::AreEqual(uint8_t(0), conn.LastInput().focusChange.cells[size_t(2) * 120u + 6u],
				L"negative control: un-offset row 2 stays 0");
			Assert::AreEqual(uint8_t(1), conn.LastInput().faceMask.cells[size_t(11) * 120u + 6u],
				L"SEAM-04: crop-local face y=[32,96) shifted by cropOriginY=144 lands on full-plane row 11");
			Assert::AreEqual(uint8_t(0), conn.LastInput().faceMask.cells[size_t(2) * 120u + 6u],
				L"negative control: un-offset face row 2 stays 0");

			f.seq = 101u;
			f.timeUs = 101 * 41708;
			conn.OnFrame(f);
			Assert::IsTrue(conn.LastInput().hasFocus);
			Assert::IsTrue(conn.LastInput().hasFaceMask);
			Assert::AreEqual(uint8_t(1), conn.LastInput().focusChange.cells[size_t(10) * 120u + 6u],
				L"SEAM-04: already full-plane focus y=[160,192) lands at row 10 without double-offset");
			Assert::AreEqual(uint8_t(0), conn.LastInput().focusChange.cells[size_t(19) * 120u + 6u],
				L"negative control: full-plane focus is never double-offset by +144px to row 19");
			Assert::AreEqual(uint8_t(1), conn.LastInput().faceMask.cells[size_t(11) * 120u + 6u],
				L"SEAM-04: already full-plane face y=[176,240) lands at row 11 without double-offset");
			Assert::AreEqual(uint8_t(0), conn.LastInput().faceMask.cells[size_t(20) * 120u + 6u],
				L"negative control: full-plane face is never double-offset by +144px to row 20");
			conn.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Seam10_11_12_CameraDemandRebaseFactorsAndEpochSignature)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam10_11_12_CameraDemandRebaseFactorsAndEpochSignature)
		{
			TdHostConnection::Frame defFrame;
			Assert::AreEqual(1.0, defFrame.rebaseFactorX, 1e-12, L"SEAM-12: rebaseFactorX defaults to 1.0");
			Assert::AreEqual(1.0, defFrame.rebaseFactorY, 1e-12, L"SEAM-12: rebaseFactorY defaults to 1.0");

			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";
			fields.tdLimitKappa = 1.0;
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 200);

			TdHostConnection conn;
			TdHostConnection::Frame f = FrameOf(fields, false, 200, demand, products);
			conn.OnFrame(f);
			Assert::IsTrue(conn.Active());
			Assert::IsFalse(demand.declarations.empty());

			const VpSkeleton::ConsumerDecl camDecl =
				CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail);
			bool sawCameraConsumer = false;
			for (const VpSkeleton::ConsumerDecl& c : demand.declarations.back().consumers)
			{
				if (c.id == camDecl.id)
					sawCameraConsumer = true;
			}
			Assert::IsTrue(sawCameraConsumer, L"SEAM-10: EnsureDemand must declare CameraConsumer::TemporalDetail");

			const uint64_t sigBase = conn.EpochSignature();
			conn.OnFrame(f);
			Assert::AreEqual(sigBase, conn.EpochSignature(),
				L"negative control: unchanged seq, config, and rebase factors preserve EpochSignature");

			f.rebaseFactorX = 0.5;
			f.rebaseFactorY = 0.5;
			conn.OnFrame(f);
			const uint64_t sigRebased = conn.EpochSignature();
			Assert::AreNotEqual(sigBase, sigRebased,
				L"SEAM-11/12: changing rebaseFactorX/Y at same seq must update EpochSignature");

			fields.tdLimitKappa = 2.0;
			conn.OnFrame(f);
			Assert::AreNotEqual(sigRebased, conn.EpochSignature(),
				L"SEAM-11: changing non-sequence TD config tdLimitKappa at same seq must update EpochSignature");
			conn.Release();
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Seam25_TdProductsReadTodayReflectsLiveSnapshotAndClearsOnRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam25_TdProductsReadTodayReflectsLiveSnapshotAndClearsOnRelease)
		{
			const TdProducts::Consumer kAnyConsumer = static_cast<TdProducts::Consumer>(0);
			TdProducts::ClearLiveSnapshot();
			Assert::IsFalse(TdProducts::EngineRequested(), L"negative control: no active TD host initially");
			const TdProducts::ReadResult idleRead = TdProducts::ReadToday(kAnyConsumer, 0);
			Assert::IsFalse(idleRead.usable, L"negative control: idle ReadToday is not usable");
			Assert::IsFalse(idleRead.fallback.engaged, L"negative control: idle ReadToday engages no fallback");

			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";
			RecordingDemand demand;
			RecordingProducts products;
			PublishAll(products, 300);

			TdHostConnection conn;
			TdHostConnection::Frame f = FrameOf(fields, false, 300, demand, products);
			f.picturePassConnected = true;
			conn.OnFrame(f);

			Assert::IsTrue(TdProducts::EngineRequested());
			TdProducts::Snapshot publishedSnap{};
			Assert::IsTrue(TdProducts::TryGetLiveSnapshot(publishedSnap),
				L"SEAM-25: active TdHostConnection must publish live TdProducts::Snapshot");
			Assert::IsTrue(publishedSnap.Of(VpSkeleton::kCodingEvidence).published,
				L"SEAM-25: OnFrame live snapshot must publish kCodingEvidence");
			Assert::IsTrue(publishedSnap.Of(VpSkeleton::kQualityPattern).published,
				L"SEAM-25: OnFrame live snapshot must publish kQualityPattern");
			// Before ApplyEntrancePicturePass runs, Deband (needs kTdMaps + kCodingEvidence) sees kCodingEvidence
			// present and ONLY kTdMaps absent (proving ReadToday reads the live snapshot, not PlaceholderSnapshot).
			const TdProducts::ReadResult prePassDeband = TdProducts::ReadToday(TdProducts::Consumer::Deband, f.timeUs);
			Assert::AreEqual(1u << unsigned(TdProducts::IndexOf(VpSkeleton::kTdMaps)), prePassDeband.missingMask,
				L"SEAM-25: ReadToday must read live published kCodingEvidence and report only kTdMaps absent before picture pass");
			// Once the picture pass publishes kTdMaps + kRefinedField, ReadToday reports usable with zero fallback.
			TdProducts::Snapshot fullSnap = publishedSnap;
			fullSnap.entry[TdProducts::IndexOf(VpSkeleton::kTdMaps)] = { true, TdProducts::kMapsViewUnit, f.timeUs, 0 };
			fullSnap.entry[TdProducts::IndexOf(VpSkeleton::kRefinedField)] = { true, TdProducts::kFieldRefineUnit, f.timeUs, 0 };
			TdProducts::PublishLiveSnapshot(fullSnap);
			const TdProducts::ReadResult liveRead = TdProducts::ReadToday(kAnyConsumer, f.timeUs);
			Assert::IsTrue(liveRead.usable,
				L"SEAM-25: ReadToday must see published live snapshot products as usable");
			Assert::IsFalse(liveRead.fallback.engaged,
				L"SEAM-25: usable live snapshot must not engage classical stand-in fallback");

			conn.Release();
			Assert::IsFalse(TdProducts::EngineRequested());
			Assert::IsFalse(TdProducts::TryGetLiveSnapshot(publishedSnap),
				L"SEAM-25: releasing last requesting host clears published live snapshot");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Seam09_14_GrainSplitFrameScopedAndOriginalLifecycleRelease)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam09_14_GrainSplitFrameScopedAndOriginalLifecycleRelease)
		{
			::GrainSplit::Gpu::VariantOwner owner;
			const VpSkeleton::OwnerFill lumaFill = owner.MakeOwnerFill(1920, 1080);
			const VpSkeleton::OwnerFill chromaFill = owner.MakeChromaOwnerFill(960, 540);
			Assert::IsTrue(lumaFill.frameScoped, L"SEAM-14: P10 luma owner fill must set frameScoped = true");
			Assert::IsTrue(chromaFill.frameScoped, L"SEAM-14: P10c chroma owner fill must set frameScoped = true");

			::GrainSplit::LevelGpu::GrainLevelModule gm;
			int fakeHost = 42;
			::GrainSplit::LevelGpu::TemporalRuntimeConfig cfg;
			cfg.mode = static_cast<::GrainLevel::GrainSeparationMode>(1);
			gm.SetTemporalConfigForHost(&fakeHost, cfg);

			::GrainSplit::LevelGpu::TemporalFrameOffer offer;
			offer.nowMs = 16.6;
			offer.sourceHz = 24.0;
			offer.engineOn = true;
			gm.OfferTemporalFrame(&fakeHost, 12u, offer);

			std::shared_ptr<::GrainSplit::LevelGpu::TemporalRuntime> rt = gm.TemporalForHost(&fakeHost);
			Assert::IsNotNull(rt.get());
			Assert::IsTrue(rt->hasOffer);

			RendererExtension::LifecycleFacts keepVpv;
			keepVpv.host = &fakeHost;
			keepVpv.kind = RendererExtension::Lifecycle::SettingsApplied;
			keepVpv.code = 0;
			gm.OnLifecycle(keepVpv);
			Assert::IsTrue(rt->hasOffer,
				L"negative control: SettingsApplied with code == 0 preserves VP-V temporal offer state");

			RendererExtension::LifecycleFacts switchOrig;
			switchOrig.host = &fakeHost;
			switchOrig.kind = RendererExtension::Lifecycle::SettingsApplied;
			switchOrig.code = 1;
			gm.OnLifecycle(switchOrig);
			Assert::IsFalse(rt->hasOffer,
				L"SEAM-09: SettingsApplied with code != 0 immediately clears temporal host state on Original switch");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Seam01_02_06_08_11_HostConnectionPhasePassScratchExtraShedDvAndProcessBAsA)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam01_02_06_08_11_HostConnectionPhasePassScratchExtraShedDvAndProcessBAsA)
		{
			HostWarpCtx ctx;
			constexpr int w = 64, h = 48;

			std::vector<float> mainVals(static_cast<size_t>(w * h), 0.25f);
			std::vector<float> phaseVals(static_cast<size_t>(w * h), 0.88f);
			std::vector<float> chromaVals(static_cast<size_t>((w / 2) * (h / 2)), 0.50f);
			HostTexGuard tMainY = UploadFloatTex(ctx.gpu, w, h, mainVals);
			HostTexGuard tPhaseY = UploadFloatTex(ctx.gpu, w, h, phaseVals);
			HostTexGuard tCb = UploadFloatTex(ctx.gpu, w / 2, h / 2, chromaVals);
			HostTexGuard tCr = UploadFloatTex(ctx.gpu, w / 2, h / 2, chromaVals);

			struct MemoHostDemand : public RecordingDemand
			{
				std::shared_ptr<VpSkeleton::SkeletonMemo> memo;
				Vpv::Skeleton::FrameMemo MemoFor(const void* hKey, uint64_t s) override
				{
					++memoFor;
					Vpv::Skeleton::FrameMemo fm;
					fm.memo = memo;
					fm.host = hKey;
					fm.seq = s;
					return fm;
				}
			};

			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";
			int hostTag = 77;
			MemoHostDemand demand;
			demand.memo = std::make_shared<VpSkeleton::SkeletonMemo>();
			demand.memo->SetHost(&hostTag);
			demand.memo->SetRenderThread(std::this_thread::get_id());

			VpSkeleton::OwnerFill p15Fill;
			p15Fill.frameScoped = true;
			p15Fill.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				const QualityPattern::FrameRole role = (req.seq == 11u)
					? QualityPattern::FrameRole::Peak
					: QualityPattern::FrameRole::NonReference;
				const QualityPattern::Record r = TdHostTestSupport::P15Record(req.seq, role, true);
				out.bytes.resize(sizeof(r));
				std::memcpy(out.bytes.data(), &r, sizeof(r));
				return true;
			};
			Assert::IsTrue(demand.memo->RegisterOwnerFill(VpSkeleton::kQualityPattern, VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kQualityPattern), std::move(p15Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			pl_frame mainFrame{};
			mainFrame.num_planes = 3;
			mainFrame.planes[0].texture = tMainY.tex;
			mainFrame.planes[0].components = 1;
			mainFrame.planes[0].component_mapping[0] = 0;
			mainFrame.planes[1].texture = tCb.tex;
			mainFrame.planes[1].components = 1;
			mainFrame.planes[1].component_mapping[0] = 1;
			mainFrame.planes[2].texture = tCr.tex;
			mainFrame.planes[2].components = 1;
			mainFrame.planes[2].component_mapping[0] = 2;
			mainFrame.repr.sys = PL_COLOR_SYSTEM_BT_709;
			mainFrame.repr.levels = PL_COLOR_LEVELS_PC;
			mainFrame.repr.bits.color_depth = 10;
			mainFrame.repr.bits.sample_depth = 10;
			mainFrame.crop = { 0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h) };

			TdHostConnection conn;
			TdHostConnection::Frame hf;
			hf.settings = &fields;
			hf.host = &hostTag;
			hf.seq = 10u;
			hf.width = w;
			hf.height = h;
			hf.sourceWidth = w;
			hf.sourceHeight = h;
			hf.picturePassConnected = true;
			hf.demand = &demand;
			conn.OnFrame(hf);
			conn.ArmRenderContext(ctx.gpu, ctx.dispatch, mainFrame, nullptr, 24.0, false, nullptr);

			Assert::IsTrue(conn.AllocatedGpuBytes() > 0u, L"ArmRenderContext must reserve GPU arena and persistent buffers");
			{
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				uint64_t arenaExtraHeld = 0;
				for (const auto& kv : snap.heldById)
				{
					if (kv.first == VpSkeleton::kUserScratchArenaExtra)
						arenaExtraHeld = kv.second;
				}
				Assert::IsTrue(arenaExtraHeld > 0u, L"SEAM-08: kUserScratchArenaExtra must declare non-zero reserved arena bytes");
			}

			pl_frame outMain10{};
			Assert::IsTrue(conn.ApplyEntrancePicturePass(
				ctx.gpu, ctx.dispatch, mainFrame, outMain10, 10u, 1.0, 1.0, 0, false, false, nullptr));

			pl_frame phaseFrame = mainFrame;
			phaseFrame.planes[0].texture = tPhaseY.tex;
			pl_frame outPhase10{};
			Assert::IsTrue(conn.ApplyEntrancePicturePass(
				ctx.gpu, ctx.dispatch, phaseFrame, outPhase10, 10u, 1.0, 1.0, 1, false, true, nullptr),
				L"SEAM-01: perPictureOnly phase pass must succeed using scratch texture without overwriting codeRing");
			const std::vector<float> phaseOutVals = DownloadFloatTex(ctx.gpu, outPhase10.planes[0].texture);
			Assert::IsTrue(std::fabs(phaseOutVals[static_cast<size_t>(h / 2) * static_cast<size_t>(w) + static_cast<size_t>(w / 2)] - 0.88f) < 0.05f,
				L"SEAM-01: perPictureOnly phase pass must unpack phaseFrame luma rather than reading cached mainFrame codeRing");

			pl_frame outBAsA11{};
			Assert::IsTrue(conn.ApplyEntrancePicturePass(
				ctx.gpu, ctx.dispatch, mainFrame, outBAsA11, 11u, 1.0, 1.0, 2, false, false, nullptr),
				L"SEAM-11: ProcessBAsA pass at seq=11 while input_.seq==10 must succeed with seq=11 products");
			Assert::AreEqual(static_cast<uint64_t>(10u), conn.LastInput().seq,
				L"SEAM-11: ProcessBAsA pass for seq=11 must preserve Frame A LastInput().seq == 10");

			pl_frame dvFrame = mainFrame;
			dvFrame.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			pl_frame outDv{};
			Assert::IsTrue(conn.ApplyEntrancePicturePass(
				ctx.gpu, ctx.dispatch, dvFrame, outDv, 10u, 1.0, 1.0, 0, false, true, nullptr));
			Assert::AreEqual(reinterpret_cast<uintptr_t>(tCb.tex), reinterpret_cast<uintptr_t>(outDv.planes[1].texture),
				L"SEAM-02: Dolby Vision frame must bypass YCbCr chroma TD pass and preserve chroma plane 1 untouched");
			Assert::AreEqual(reinterpret_cast<uintptr_t>(tCr.tex), reinterpret_cast<uintptr_t>(outDv.planes[2].texture),
				L"SEAM-02: Dolby Vision frame must bypass YCbCr chroma TD pass and preserve chroma plane 2 untouched");

			int planOwnerTag = 99;
			ScopedGovernorPlanGuard planGuard(&planOwnerTag);
			std::shared_ptr<VpSkeleton::GovernorPlan> shedPlan = std::make_shared<VpSkeleton::GovernorPlan>();
			VpSkeleton::UserGrant shedGrant{};
			shedGrant.id = VpSkeleton::kUserTemporalDetail;
			shedGrant.bytes = 0u;
			shedGrant.reduced = true;
			shedGrant.shed = true;
			shedPlan->grants.push_back(shedGrant);
			VpSkeleton::VramUsers::Instance().SetGovernorPlan(&planOwnerTag, shedPlan);

			FallbackCatalog::Decision shedFb{};
			conn.ArmRenderContext(ctx.gpu, ctx.dispatch, mainFrame, nullptr, 24.0, false,
				[&](const FallbackCatalog::Decision& d) { shedFb = d; });
			Assert::AreEqual(static_cast<uint64_t>(0u), conn.AllocatedGpuBytes(),
				L"SEAM-06: ArmRenderContext when shed must destroy persistent and arena GPU allocations");
			Assert::IsTrue(shedFb.engaged, L"SEAM-06: shed must engage visible fallback");
			{
				const VpSkeleton::VramUsers::Snapshot snapShed = VpSkeleton::VramUsers::Instance().Take();
				uint64_t tdHeldShed = 999u, arenaExtraShed = 0u;
				for (const auto& kv : snapShed.heldById)
				{
					if (kv.first == VpSkeleton::kUserTemporalDetail) tdHeldShed = kv.second;
					if (kv.first == VpSkeleton::kUserScratchArenaExtra) arenaExtraShed = kv.second;
				}
				Assert::AreEqual(static_cast<uint64_t>(0u), tdHeldShed,
					L"SEAM-06: shed must re-declare kUserTemporalDetail heldBytes == 0 to prevent CB-B-4 holdLevel deadlock");
				Assert::AreEqual(static_cast<uint64_t>(0u), arenaExtraShed,
					L"SEAM-08: shed must withdraw kUserScratchArenaExtra");
			}

			conn.Release(ctx.gpu);
		}
	};

	namespace HostHwBenchDetail
	{
		enum HostStageBucket : int
		{
			kStageSparePrecompute = 0,
			kStageP10UnpackSplit = 1,
			kStageMotionAtlasPack = 2,
			kStageLumaEngine = 3,
			kStageLateCarry = 4,
			kStageLumaRepack = 5,
			kStageChromaEngine = 6,
			kStageChromaRepackAndHist = 7,
			kStageBucketCount = 8
		};

		struct HostStageDispatchCollector
		{
			std::array<double, kStageBucketCount> frameMs{};
			int dispatchesThisFrame = 0;

			void ResetFrame()
			{
				frameMs.fill(0.0);
				dispatchesThisFrame = 0;
			}

			static int ClassifyShader(const char* desc)
			{
				if (desc == nullptr)
					return kStageLumaEngine;
				if (std::strstr(desc, "td_stage4_unpack_") != nullptr)
					return kStageP10UnpackSplit;
				if (std::strstr(desc, "td_stage4_pack_motion_atlas") != nullptr)
					return kStageMotionAtlasPack;
				if (std::strstr(desc, "td_v2_lc_") != nullptr || std::strstr(desc, "td_stage4_apply_late_carry") != nullptr)
					return kStageLateCarry;
				if (std::strstr(desc, "td_stage4_repack_luma_plane") != nullptr)
					return kStageLumaRepack;
				if (std::strstr(desc, "td_v2_c") != nullptr || std::strstr(desc, "td_v2_chroma_") != nullptr)
					return kStageChromaEngine;
				if (std::strstr(desc, "td_stage4_repack_uv_") != nullptr || std::strstr(desc, "td_stage4_copy_hist_uv") != nullptr)
					return kStageChromaRepackAndHist;
				return kStageLumaEngine;
			}

			static void Callback(void* priv, const pl_dispatch_info* info)
			{
				auto* self = static_cast<HostStageDispatchCollector*>(priv);
				if (self == nullptr || info == nullptr)
					return;
				const double ms = static_cast<double>(info->last) / 1.0e6;
				const char* desc = (info->shader != nullptr) ? info->shader->description : nullptr;
				const int bucket = ClassifyShader(desc);
				self->frameMs[static_cast<size_t>(bucket)] += ms;
				++self->dispatchesThisFrame;
			}
		};

		inline double PercentileMs(std::vector<double> samples, double p)
		{
			if (samples.empty())
				return 0.0;
			std::sort(samples.begin(), samples.end());
			const size_t idx = static_cast<size_t>(p * static_cast<double>(samples.size() - 1));
			return samples[idx];
		}
	}

	TEST_CLASS(TdHostConnectionGpuHwTimingTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(BenchmarkStageClassifierAndReadOnlyGetters)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BenchmarkStageClassifierAndReadOnlyGetters)
		{
			using namespace HostHwBenchDetail;
			Assert::AreEqual(static_cast<int>(kStageP10UnpackSplit), HostStageDispatchCollector::ClassifyShader("td_stage4_unpack_luma_codes"));
			Assert::AreEqual(static_cast<int>(kStageMotionAtlasPack), HostStageDispatchCollector::ClassifyShader("td_stage4_pack_motion_atlas"));
			Assert::AreEqual(static_cast<int>(kStageLumaEngine), HostStageDispatchCollector::ClassifyShader("td_v2_p2a_cell_stats"));
			Assert::AreEqual(static_cast<int>(kStageLateCarry), HostStageDispatchCollector::ClassifyShader("td_stage4_apply_late_carry"));
			Assert::AreEqual(static_cast<int>(kStageLumaRepack), HostStageDispatchCollector::ClassifyShader("td_stage4_repack_luma_plane"));
			Assert::AreEqual(static_cast<int>(kStageChromaEngine), HostStageDispatchCollector::ClassifyShader("td_v2_c3_blend_bound"));
			Assert::AreEqual(static_cast<int>(kStageChromaRepackAndHist), HostStageDispatchCollector::ClassifyShader("td_stage4_repack_uv_semi"));

			TdHostConnection host;
			Assert::AreEqual(uint64_t(0), host.LastBandRingHits());
			Assert::AreEqual(uint64_t(0), host.LastBandRingMisses());
			Assert::AreEqual(uint64_t(0), host.LastActiveRefs());
			Assert::IsFalse(host.LastLateCarryApplied());

			std::vector<double> vals = { 9.5, 8.1, 11.2, 8.4, 10.0 };
			Assert::IsTrue(PercentileMs(vals, 0.50) > 9.0 && PercentileMs(vals, 0.95) >= 10.0);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LiveApplyEntrancePicturePass_1080pAnd4kP010_GpuHwBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveApplyEntrancePicturePass_1080pAnd4kP010_GpuHwBench)
		{
			using namespace HostHwBenchDetail;
			char* gpuModeBuf = nullptr;
			size_t gpuModeLen = 0;
			std::string gpuMode;
			if (_dupenv_s(&gpuModeBuf, &gpuModeLen, "VP_TEST_GPU") == 0 && gpuModeBuf != nullptr)
				gpuMode = gpuModeBuf;
			std::free(gpuModeBuf);
			const bool hwOptIn = HardwarePrerequisites::BenchOptedIn() && (gpuMode == "hardware");
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"TdHostConnectionGpuHwTimingTests::LiveApplyEntrancePicturePass_1080pAnd4kP010_GpuHwBench",
				hwOptIn,
				"requires VP_TEST_BENCH=1 and VP_TEST_GPU=hardware"))
			{
				return;
			}

			std::vector<std::string> plErrors;
			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			lp.log_priv = &plErrors;
			lp.log_cb = [](void* priv, enum pl_log_level level, const char* msg)
			{
				if (level <= PL_LOG_ERR && priv != nullptr && msg != nullptr)
				{
					auto* errs = static_cast<std::vector<std::string>*>(priv);
					if (errs->size() < 16u)
						errs->emplace_back(msg);
				}
			};
			pl_log log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed");
			IDXGIAdapter1* chosenAdapter = nullptr;
			std::string adapterName = "default";
			{
				IDXGIFactory1* factory = nullptr;
				if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory != nullptr)
				{
					SIZE_T bestVram = 0u;
					for (UINT idx = 0;; ++idx)
					{
						IDXGIAdapter1* cand = nullptr;
						if (factory->EnumAdapters1(idx, &cand) == DXGI_ERROR_NOT_FOUND)
							break;
						DXGI_ADAPTER_DESC1 desc{};
						if (SUCCEEDED(cand->GetDesc1(&desc)))
						{
							const bool isSw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
							                  (desc.VendorId == 0x1414 && desc.DeviceId == 0x8C);
							if (!isSw && (chosenAdapter == nullptr || desc.VendorId == 0x10DE || desc.DedicatedVideoMemory > bestVram))
							{
								const bool prevIsNv = (chosenAdapter != nullptr && adapterName.find("NVIDIA") != std::string::npos);
								if (!prevIsNv || (desc.VendorId == 0x10DE && desc.DedicatedVideoMemory > bestVram))
								{
									if (chosenAdapter != nullptr)
										chosenAdapter->Release();
									chosenAdapter = cand;
									bestVram = desc.DedicatedVideoMemory;
									char utf8[256] = {};
									WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
									adapterName = utf8;
									continue;
								}
							}
						}
						cand->Release();
					}
					factory->Release();
				}
			}
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.adapter = chosenAdapter;
			dp.allow_software = false;
			dp.force_software = false;
			pl_d3d11 d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (!d3d11 || !d3d11->gpu)
			{
				if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
				if (chosenAdapter) chosenAdapter->Release();
				pl_log_destroy(&log);
				HardwarePrerequisites::RequireOrSkip(
					HardwarePrerequisites::Kind::Bench,
					"TdHostConnectionGpuHwTimingTests::LiveApplyEntrancePicturePass_1080pAnd4kP010_GpuHwBench",
					false,
					"No discrete hardware D3D11 GPU available for TdHostConnection benchmark");
				return;
			}
			{
				std::string hdr = "[TdHostBench] Bound adapter: " + adapterName + "\n";
				Logger::WriteMessage(hdr.c_str());
			}
			pl_gpu gpu = d3d11->gpu;
			pl_dispatch dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");

			HostStageDispatchCollector collector{};
			pl_dispatch_callback(dispatch, &collector, HostStageDispatchCollector::Callback);

			auto runCase = [&](const char* label, int w, int h, double hz)
			{
				const int cw = w / 2;
				const int ch = h / 2;
				const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
				const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
				Assert::IsNotNull(fmtR16, L"R16 format required for P010");
				Assert::IsNotNull(fmtRG16, L"RG16 format required for P010");

				std::array<pl_tex, 3> yTex{};
				std::array<pl_tex, 3> uvTex{};
				std::vector<uint16_t> yData(static_cast<size_t>(w) * static_cast<size_t>(h));
				std::vector<uint16_t> uvData(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 2u);
				for (int k = 0; k < 3; ++k)
				{
					for (int y = 0; y < h; ++y)
					{
						for (int x = 0; x < w; ++x)
						{
							const int code = 120 + ((x * 3 + y * 5 + k * 7) % 640);
							yData[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
								static_cast<uint16_t>(code << 6);
						}
					}
					for (int y = 0; y < ch; ++y)
					{
						for (int x = 0; x < cw; ++x)
						{
							const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(cw) + static_cast<size_t>(x)) * 2u;
							const int cb = 440 + ((x + y + k * 3) % 140);
							const int cr = 460 + ((x * 2 + y + k * 5) % 120);
							uvData[idx + 0u] = static_cast<uint16_t>(cb << 6);
							uvData[idx + 1u] = static_cast<uint16_t>(cr << 6);
						}
					}
					pl_tex_params tpY{};
					tpY.w = w; tpY.h = h; tpY.format = fmtR16;
					tpY.sampleable = true; tpY.host_writable = true;
					yTex[static_cast<size_t>(k)] = pl_tex_create(gpu, &tpY);
					Assert::IsNotNull(yTex[static_cast<size_t>(k)]);
					pl_tex_transfer_params xy{};
					xy.tex = yTex[static_cast<size_t>(k)];
					xy.ptr = yData.data();
					Assert::IsTrue(pl_tex_upload(gpu, &xy));

					pl_tex_params tpUv{};
					tpUv.w = cw; tpUv.h = ch; tpUv.format = fmtRG16;
					tpUv.sampleable = true; tpUv.host_writable = true;
					uvTex[static_cast<size_t>(k)] = pl_tex_create(gpu, &tpUv);
					Assert::IsNotNull(uvTex[static_cast<size_t>(k)]);
					pl_tex_transfer_params xuv{};
					xuv.tex = uvTex[static_cast<size_t>(k)];
					xuv.ptr = uvData.data();
					Assert::IsTrue(pl_tex_upload(gpu, &xuv));
				}

				const int cellsW = (w + TdV2::kCanonicalBlockPx - 1) / TdV2::kCanonicalBlockPx;
				const int cellsH = (h + TdV2::kCanonicalBlockPx - 1) / TdV2::kCanonicalBlockPx;
				const size_t nCells = static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH);
				const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
				Assert::IsNotNull(fmtRGBA32, L"RGBA32F format required for VerifiedField");
				std::vector<float> vfData(nCells * 4u, 0.0f);
				for (size_t i = 0; i < nCells; ++i)
				{
					vfData[i * 4u + 0u] = -1.0f;
					vfData[i * 4u + 1u] = 0.0f;
					vfData[i * 4u + 2u] = 0.95f;
					vfData[i * 4u + 3u] = 48.0f;
				}
				pl_tex_params tpVf{};
				tpVf.w = cellsW; tpVf.h = cellsH; tpVf.format = fmtRGBA32;
				tpVf.sampleable = true; tpVf.host_writable = true;
				pl_tex vfTex = pl_tex_create(gpu, &tpVf);
				Assert::IsNotNull(vfTex, L"VerifiedField texture creation failed");
				pl_tex_transfer_params xvf{};
				xvf.tex = vfTex;
				xvf.ptr = vfData.data();
				Assert::IsTrue(pl_tex_upload(gpu, &xvf), L"VerifiedField upload failed");

				struct BenchVecEngine final : public VpMotion::IVectorEngine
				{
					pl_tex bwdTex = nullptr;
					int gw = 0;
					int gh = 0;
					uint64_t latest = 0;
					uint64_t LatestVerifiedFieldSeq() const override { return latest; }
					uint64_t FieldEra() const override { return 1u; }
					bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
					{
						if (seq <= 1u || bwdTex == nullptr)
							return false;
						out = VpMotion::VerifiedField{};
						out.seq = seq;
						out.pairFrom = seq - 1u;
						out.pairTo = seq;
						out.bwd = bwdTex;
						out.gridW = gw;
						out.gridH = gh;
						out.blockSize = TdV2::kCanonicalBlockPx;
						out.scaleToSourcePx = 1.0f;
						return true;
					}
					float FieldScale() const override { return 1.0f; }
					bool GlobalFromEngine() const override { return false; }
					bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
					bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
					bool FlowIsCpuResident() const override { return false; }
					bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
					void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				} vecEng;
				vecEng.bwdTex = vfTex;
				vecEng.gw = cellsW;
				vecEng.gh = cellsH;

				VpvRenderer::Fields settings = FieldsWith("on");
				settings.tdGamesMode = true;
				RecordingDemand demand;
				RecordingProducts products;
				TdHostConnection conn;
				std::string lastFbMsg;
				auto onFallback = [&](const FallbackCatalog::Decision& fb)
				{
					if (fb.engaged && !fb.reason.empty())
						lastFbMsg = fb.reason;
				};

				constexpr int kWarmup = 6;
				constexpr int kTimed = 24;
				std::vector<double> wallMs;
				std::vector<double> kernelMs;
				std::array<std::vector<double>, kStageBucketCount> stageMs{};
				wallMs.reserve(kTimed);
				kernelMs.reserve(kTimed);
				int lastDisp = 0;

				for (int f = 1; f <= kWarmup + kTimed; ++f)
				{
					const uint64_t seq = static_cast<uint64_t>(f);
					const bool isPeak = ((f % 4) == 1);
					products.p15[seq] = TdHostTestSupport::P15Record(
						seq, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, isPeak);
					products.p15[seq].SetBitDepthForensics(isPeak ? 1.0f : 20.0f, 0u);
					products.p16[seq] = TdHostTestSupport::P16Entry(seq, isPeak ? 1.0 : 5.0, 8.0, 0x2000u + static_cast<uint32_t>(seq));
					vecEng.latest = seq;

					pl_frame src{};
					src.num_planes = 2;
					src.repr.sys = PL_COLOR_SYSTEM_BT_709;
					src.repr.levels = PL_COLOR_LEVELS_LIMITED;
					src.repr.bits.sample_depth = 16;
					src.repr.bits.color_depth = 10;
					src.repr.bits.bit_shift = 6;
					src.color.primaries = PL_COLOR_PRIM_BT_709;
					src.planes[0].texture = yTex[static_cast<size_t>(f % 3)];
					src.planes[0].components = 1;
					src.planes[0].component_mapping[0] = 0;
					src.planes[1].texture = uvTex[static_cast<size_t>(f % 3)];
					src.planes[1].components = 2;
					src.planes[1].component_mapping[0] = 1;
					src.planes[1].component_mapping[1] = 2;

					TdHostConnection::Frame hf{};
					hf.settings = &settings;
					hf.originalPathway = false;
					hf.host = HostKey();
					hf.seq = seq;
					hf.width = w;
					hf.height = h;
					hf.timeUs = static_cast<int64_t>(f) * static_cast<int64_t>(1000000.0 / hz);
					hf.demand = &demand;
					hf.products = &products;
					hf.backwardOnly = true;
					conn.OnFrame(hf);
					conn.ArmRenderContext(gpu, dispatch, src, &vecEng, hz, false, onFallback);

					collector.ResetFrame();
					pl_gpu_finish(gpu);
					const auto t0 = std::chrono::steady_clock::now();
					pl_frame dst{};
					const bool ok = conn.ApplyEntrancePicturePass(
						gpu, dispatch, src, dst, seq, 1.0, 1.0, 0, false, false, onFallback);
					pl_gpu_finish(gpu);
					const auto t1 = std::chrono::steady_clock::now();
					if (!ok)
					{
						for (const std::string& e : plErrors)
						{
							std::string line = "[TdHostBench PL_LOG_ERR] " + e + "\n";
							Logger::WriteMessage(line.c_str());
						}
						if (!lastFbMsg.empty())
						{
							std::string line = "[TdHostBench Fallback] " + lastFbMsg + "\n";
							Logger::WriteMessage(line.c_str());
						}
					}
					Assert::IsTrue(ok, L"Live ApplyEntrancePicturePass must succeed on P010");
					Assert::IsNotNull(dst.planes[0].texture, L"Repaired Y plane must be non-null");
					Assert::IsNotNull(dst.planes[1].texture, L"Repaired UV plane must be non-null");

					if (f > kWarmup)
					{
						const double wMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
						double kSum = 0.0;
						for (int b = 0; b < kStageBucketCount; ++b)
						{
							const double bm = collector.frameMs[static_cast<size_t>(b)];
							stageMs[static_cast<size_t>(b)].push_back(bm);
							kSum += bm;
						}
						wallMs.push_back(wMs);
						kernelMs.push_back(kSum);
						lastDisp = collector.dispatchesThisFrame;
					}
				}

				const double vramMiB = static_cast<double>(conn.AllocatedGpuBytes()) / (1024.0 * 1024.0);
				if (!plErrors.empty())
				{
					for (const std::string& e : plErrors)
					{
						std::string line = "[TdHostBench PL_LOG_ERR] " + e + "\n";
						Logger::WriteMessage(line.c_str());
					}
				}
				Assert::IsTrue(conn.LastActiveRefs() >= 1u, L"Live P010 benchmark must fuse >= 1 temporal reference");
				Assert::IsTrue(conn.AllocatedGpuBytes() > 0u, L"Live P010 benchmark must report non-zero AllocatedGpuBytes");
				Assert::IsTrue(PercentileMs(wallMs, 0.50) > 0.0, L"Live P010 SyncedWall p50 must be > 0");

				char msg[768] = {};
				std::snprintf(msg, sizeof(msg),
					"[TdHostBench] %s %dx%d@%.0fHz P010: disp=%d refs=%llu bandRing=%llu/%llu | "
					"KernelSum p50=%.3fms p95=%.3fms | SyncedWall p50=%.3fms p95=%.3fms | VRAM=%.2f MiB | "
					"stages p50(ms): unpack=%.3f mot=%.3f luma=%.3f lc=%.3f lRepack=%.3f chroma=%.3f cRepack=%.3f\n",
					label, w, h, hz, lastDisp,
					static_cast<unsigned long long>(conn.LastActiveRefs()),
					static_cast<unsigned long long>(conn.LastBandRingHits()),
					static_cast<unsigned long long>(conn.LastBandRingMisses()),
					PercentileMs(kernelMs, 0.50), PercentileMs(kernelMs, 0.95),
					PercentileMs(wallMs, 0.50), PercentileMs(wallMs, 0.95), vramMiB,
					PercentileMs(stageMs[kStageP10UnpackSplit], 0.50),
					PercentileMs(stageMs[kStageMotionAtlasPack], 0.50),
					PercentileMs(stageMs[kStageLumaEngine], 0.50),
					PercentileMs(stageMs[kStageLateCarry], 0.50),
					PercentileMs(stageMs[kStageLumaRepack], 0.50),
					PercentileMs(stageMs[kStageChromaEngine], 0.50),
					PercentileMs(stageMs[kStageChromaRepackAndHist], 0.50));
				Logger::WriteMessage(msg);

				conn.Release(gpu);
				pl_tex_destroy(gpu, &vfTex);
				for (int k = 0; k < 3; ++k)
				{
					pl_tex_destroy(gpu, &yTex[static_cast<size_t>(k)]);
					pl_tex_destroy(gpu, &uvTex[static_cast<size_t>(k)]);
				}
			};

			runCase("1080p60", 1920, 1080, 60.0);
			runCase("4K60", 3840, 2160, 60.0);

			pl_dispatch_callback(dispatch, nullptr, nullptr);
			pl_dispatch_destroy(&dispatch);
			::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (chosenAdapter) chosenAdapter->Release();
			pl_log_destroy(&log);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LiveApplyEntrancePicturePass_4k60Lean_GpuHwBench)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LiveApplyEntrancePicturePass_4k60Lean_GpuHwBench)
		{
			using namespace HostHwBenchDetail;
			std::string gpuMode;
			char* gpuModeBuf = nullptr;
			size_t gpuModeLen = 0;
			if (_dupenv_s(&gpuModeBuf, &gpuModeLen, "VP_TEST_GPU") == 0 && gpuModeBuf != nullptr)
				gpuMode = gpuModeBuf;
			std::free(gpuModeBuf);
			const bool hwOptIn = HardwarePrerequisites::BenchOptedIn() && (gpuMode == "hardware");
			if (!HardwarePrerequisites::RequireOrSkip(
				HardwarePrerequisites::Kind::Bench,
				"TdHostConnectionGpuHwTimingTests::LiveApplyEntrancePicturePass_4k60Lean_GpuHwBench",
				hwOptIn,
				"requires VP_TEST_BENCH=1 and VP_TEST_GPU=hardware"))
			{
				return;
			}

			pl_log_params lp = pl_log_default_params;
			lp.log_level = PL_LOG_ERR;
			pl_log log = pl_log_create(PL_API_VER, &lp);
			Assert::IsNotNull(log, L"pl_log_create failed");
			IDXGIAdapter1* chosenAdapter = nullptr;
			std::string adapterName = "default";
			{
				IDXGIFactory1* factory = nullptr;
				if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory != nullptr)
				{
					SIZE_T bestVram = 0u;
					for (UINT idx = 0;; ++idx)
					{
						IDXGIAdapter1* cand = nullptr;
						if (factory->EnumAdapters1(idx, &cand) == DXGI_ERROR_NOT_FOUND)
							break;
						DXGI_ADAPTER_DESC1 desc{};
						if (SUCCEEDED(cand->GetDesc1(&desc)))
						{
							const bool isSw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
							                  (desc.VendorId == 0x1414 && desc.DeviceId == 0x8C);
							if (!isSw && (chosenAdapter == nullptr || desc.VendorId == 0x10DE || desc.DedicatedVideoMemory > bestVram))
							{
								const bool prevIsNv = (chosenAdapter != nullptr && adapterName.find("NVIDIA") != std::string::npos);
								if (!prevIsNv || (desc.VendorId == 0x10DE && desc.DedicatedVideoMemory > bestVram))
								{
									if (chosenAdapter != nullptr)
										chosenAdapter->Release();
									chosenAdapter = cand;
									bestVram = desc.DedicatedVideoMemory;
									char utf8[256] = {};
									WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
									adapterName = utf8;
									continue;
								}
							}
						}
						cand->Release();
					}
					factory->Release();
				}
			}
			pl_d3d11_params dp = pl_d3d11_default_params;
			dp.adapter = chosenAdapter;
			dp.allow_software = false;
			dp.force_software = false;
			pl_d3d11 d3d11 = ::vpv::tests::AttachSharedTestPlCacheOnCreate(pl_d3d11_create(log, &dp));
			if (!d3d11 || !d3d11->gpu)
			{
				if (d3d11) ::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
				if (chosenAdapter) chosenAdapter->Release();
				pl_log_destroy(&log);
				HardwarePrerequisites::RequireOrSkip(
					HardwarePrerequisites::Kind::Bench,
					"TdHostConnectionGpuHwTimingTests::LiveApplyEntrancePicturePass_4k60Lean_GpuHwBench",
					false,
					"No discrete hardware D3D11 GPU available for TdHostConnection 4K60-Lean benchmark");
				return;
			}
			pl_gpu gpu = d3d11->gpu;
			pl_dispatch dispatch = pl_dispatch_create(log, gpu);
			Assert::IsNotNull(dispatch, L"pl_dispatch_create failed");
			HostStageDispatchCollector collector{};
			pl_dispatch_callback(dispatch, &collector, HostStageDispatchCollector::Callback);

			auto runLeanCase = [&](const char* label, int w, int h, double hz)
			{
				const int cw = w / 2, ch = h / 2;
				const pl_fmt fmtR16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::R16);
				const pl_fmt fmtRG16 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RG16);
				const pl_fmt fmtRGBA32 = VpSkeleton::PlTexBackend::FindFormat(gpu, VpSkeleton::TexFormat::RGBA32F);
				Assert::IsTrue(fmtR16 != nullptr && fmtRG16 != nullptr && fmtRGBA32 != nullptr);

				std::array<pl_tex, 3> yTex{};
				std::array<pl_tex, 3> uvTex{};
				std::vector<uint16_t> yData(static_cast<size_t>(w) * static_cast<size_t>(h));
				std::vector<uint16_t> uvData(static_cast<size_t>(cw) * static_cast<size_t>(ch) * 2u);
				for (int k = 0; k < 3; ++k)
				{
					for (int y = 0; y < h; ++y)
						for (int x = 0; x < w; ++x)
							yData[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
								static_cast<uint16_t>((120 + ((x * 3 + y * 5 + k * 7) % 640)) << 6);
					for (int y = 0; y < ch; ++y)
						for (int x = 0; x < cw; ++x)
						{
							const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(cw) + static_cast<size_t>(x)) * 2u;
							uvData[idx + 0u] = static_cast<uint16_t>((440 + ((x + y + k * 3) % 140)) << 6);
							uvData[idx + 1u] = static_cast<uint16_t>((460 + ((x * 2 + y + k * 5) % 120)) << 6);
						}
					pl_tex_params tpY{}; tpY.w = w; tpY.h = h; tpY.format = fmtR16; tpY.sampleable = true; tpY.host_writable = true;
					yTex[static_cast<size_t>(k)] = pl_tex_create(gpu, &tpY);
					pl_tex_transfer_params xy{}; xy.tex = yTex[static_cast<size_t>(k)]; xy.ptr = yData.data();
					Assert::IsTrue(yTex[static_cast<size_t>(k)] != nullptr && pl_tex_upload(gpu, &xy));
					pl_tex_params tpUv{}; tpUv.w = cw; tpUv.h = ch; tpUv.format = fmtRG16; tpUv.sampleable = true; tpUv.host_writable = true;
					uvTex[static_cast<size_t>(k)] = pl_tex_create(gpu, &tpUv);
					pl_tex_transfer_params xuv{}; xuv.tex = uvTex[static_cast<size_t>(k)]; xuv.ptr = uvData.data();
					Assert::IsTrue(uvTex[static_cast<size_t>(k)] != nullptr && pl_tex_upload(gpu, &xuv));
				}
				const int cellsW = (w + TdV2::kCanonicalBlockPx - 1) / TdV2::kCanonicalBlockPx;
				const int cellsH = (h + TdV2::kCanonicalBlockPx - 1) / TdV2::kCanonicalBlockPx;
				std::vector<float> vfData(static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH) * 4u, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(cellsW) * static_cast<size_t>(cellsH); ++i)
				{
					vfData[i * 4u + 0u] = -1.0f; vfData[i * 4u + 1u] = 0.0f;
					vfData[i * 4u + 2u] = 0.95f; vfData[i * 4u + 3u] = 48.0f;
				}
				pl_tex_params tpVf{}; tpVf.w = cellsW; tpVf.h = cellsH; tpVf.format = fmtRGBA32; tpVf.sampleable = true; tpVf.host_writable = true;
				pl_tex vfTex = pl_tex_create(gpu, &tpVf);
				pl_tex_transfer_params xvf{}; xvf.tex = vfTex; xvf.ptr = vfData.data();
				Assert::IsTrue(vfTex != nullptr && pl_tex_upload(gpu, &xvf));

				struct LeanBenchVecEngine final : public VpMotion::IVectorEngine
				{
					pl_tex bwdTex = nullptr; int gw = 0, gh = 0; uint64_t latest = 0;
					uint64_t LatestVerifiedFieldSeq() const override { return latest; }
					uint64_t FieldEra() const override { return 1u; }
					bool FieldOf(uint64_t seq, VpMotion::VerifiedField& out) const override
					{
						if (seq <= 1u || bwdTex == nullptr) return false;
						out = VpMotion::VerifiedField{}; out.seq = seq; out.pairFrom = seq - 1u; out.pairTo = seq;
						out.bwd = bwdTex; out.gridW = gw; out.gridH = gh; out.blockSize = TdV2::kCanonicalBlockPx; out.scaleToSourcePx = 1.0f;
						return true;
					}
					float FieldScale() const override { return 1.0f; }
					bool GlobalFromEngine() const override { return false; }
					bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
					bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
					bool FlowIsCpuResident() const override { return false; }
					bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
					void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				} vecEng;
				vecEng.bwdTex = vfTex; vecEng.gw = cellsW; vecEng.gh = cellsH;

				VpvRenderer::Fields settings = FieldsWith("on");
				settings.tdGamesMode = true;
				settings.tdChromaWeights = "reuse_luma";
				RecordingDemand demand;
				RecordingProducts products;
				TdHostConnection conn;
				auto onFallback = [](const FallbackCatalog::Decision&) {};

				constexpr int kWarmup = 6, kTimed = 24;
				std::vector<double> wallMs, kernelMs;
				std::array<std::vector<double>, kStageBucketCount> stageMs{};
				int lastDisp = 0;
				for (int f = 1; f <= kWarmup + kTimed; ++f)
				{
					const uint64_t seq = static_cast<uint64_t>(f);
					const bool isPeak = ((f % 4) == 1);
					products.p15[seq] = TdHostTestSupport::P15Record(seq, isPeak ? QualityPattern::FrameRole::Peak : QualityPattern::FrameRole::NonReference, isPeak);
					products.p15[seq].SetBitDepthForensics(isPeak ? 1.0f : 20.0f, 0u);
					products.p16[seq] = TdHostTestSupport::P16Entry(seq, isPeak ? 1.0 : 5.0, 8.0, 0x2000u + static_cast<uint32_t>(seq));
					vecEng.latest = seq;

					pl_frame src{};
					src.num_planes = 2; src.repr.sys = PL_COLOR_SYSTEM_BT_709; src.repr.levels = PL_COLOR_LEVELS_LIMITED;
					src.repr.bits.sample_depth = 16; src.repr.bits.color_depth = 10; src.repr.bits.bit_shift = 6;
					src.color.primaries = PL_COLOR_PRIM_BT_709;
					src.planes[0].texture = yTex[static_cast<size_t>(f % 3)]; src.planes[0].components = 1; src.planes[0].component_mapping[0] = 0;
					src.planes[1].texture = uvTex[static_cast<size_t>(f % 3)]; src.planes[1].components = 2;
					src.planes[1].component_mapping[0] = 1; src.planes[1].component_mapping[1] = 2;

					TdHostConnection::Frame hf{};
					hf.settings = &settings;
					hf.originalPathway = false;
					hf.host = HostKey();
					hf.seq = seq;
					hf.width = w;
					hf.height = h;
					hf.timeUs = static_cast<int64_t>(f) * static_cast<int64_t>(1000000.0 / hz);
					hf.demand = &demand;
					hf.products = &products;
					hf.backwardOnly = true;
					conn.OnFrame(hf);
					conn.ArmRenderContext(gpu, dispatch, src, &vecEng, hz, false, onFallback);

					collector.ResetFrame();
					pl_gpu_finish(gpu);
					const auto t0 = std::chrono::steady_clock::now();
					pl_frame dst{};
					const bool ok = conn.ApplyEntrancePicturePass(
						gpu, dispatch, src, dst, seq, 1.0, 1.0, 0, false, false, onFallback);
					pl_gpu_finish(gpu);
					const auto t1 = std::chrono::steady_clock::now();
					Assert::IsTrue(ok && dst.planes[0].texture != nullptr && dst.planes[1].texture != nullptr);
					if (f > kWarmup)
					{
						const double wMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
						double kSum = 0.0;
						for (int b = 0; b < kStageBucketCount; ++b)
						{
							const double bm = collector.frameMs[static_cast<size_t>(b)];
							stageMs[static_cast<size_t>(b)].push_back(bm);
							kSum += bm;
						}
						wallMs.push_back(wMs); kernelMs.push_back(kSum); lastDisp = collector.dispatchesThisFrame;
					}
				}
				Assert::IsTrue(conn.LastActiveRefs() >= 1u && conn.AllocatedGpuBytes() > 0u && PercentileMs(wallMs, 0.50) > 0.0);
				char msg[768] = {};
				std::snprintf(msg, sizeof(msg),
					"[TdHostBench] %s %dx%d@%.0fHz P010: disp=%d refs=%llu | KernelSum p50=%.3fms p95=%.3fms | SyncedWall p50=%.3fms p95=%.3fms | VRAM=%.2f MiB | stages p50(ms): unpack=%.3f mot=%.3f luma=%.3f chroma=%.3f cRepack=%.3f\n",
					label, w, h, hz, lastDisp, static_cast<unsigned long long>(conn.LastActiveRefs()),
					PercentileMs(kernelMs, 0.50), PercentileMs(kernelMs, 0.95),
					PercentileMs(wallMs, 0.50), PercentileMs(wallMs, 0.95),
					static_cast<double>(conn.AllocatedGpuBytes()) / (1024.0 * 1024.0),
					PercentileMs(stageMs[kStageP10UnpackSplit], 0.50), PercentileMs(stageMs[kStageMotionAtlasPack], 0.50),
					PercentileMs(stageMs[kStageLumaEngine], 0.50), PercentileMs(stageMs[kStageChromaEngine], 0.50),
					PercentileMs(stageMs[kStageChromaRepackAndHist], 0.50));
				Logger::WriteMessage(msg);
				conn.Release(gpu);
				pl_tex_destroy(gpu, &vfTex);
				for (int k = 0; k < 3; ++k) { pl_tex_destroy(gpu, &yTex[static_cast<size_t>(k)]); pl_tex_destroy(gpu, &uvTex[static_cast<size_t>(k)]); }
			};
			runLeanCase("4K60-Lean", 3840, 2160, 60.0);
			runLeanCase("4K24-Lean", 3840, 2160, 24.0);
			pl_dispatch_callback(dispatch, nullptr, nullptr);
			pl_dispatch_destroy(&dispatch);
			::vpv::tests::DetachCacheAndDestroyD3d11(&d3d11);
			if (chosenAdapter) chosenAdapter->Release();
			pl_log_destroy(&log);
		}
	};

}
