// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// N#3 (Y1b-3): VectorEngine 1 + D (kFieldSlots == 7) verified-field ring tests.
// Verifies:
//   1. FieldOf serves BOTH live slot 0 AND multiple snapshot/ahead slots (NoteSnapshotTaken slot 0 +
//      NoteAheadField slots 1..D) via IMatcherView::LiveField/LiveFieldFrom/SnapFieldAt/SnapFieldFromAt.
//   2. NoteEstimated evicts stale matcherSlot == 0 records without evicting live matcherSlot >= 1
//      records, and AheadFieldSeqs returns ONLY matcher-validated current-epoch sequences in ascending
//      unique order.
//   3. In-test negative controls: epoch invalidation withdraws all pairs from FieldOf and AheadFieldSeqs;
//      mismatched SnapFieldFromAt(slot) or null SnapFieldAt(slot) withdraws that pair from both;
//      older-epoch snapshots and stale-epoch NoteAheadField calls are rejected.
// Pure CPU; built without PCH.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>

#include <array>
#include <cstdint>
#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpMotion;

namespace FieldOfAheadPairTestsNs
{
	struct MultiSlotMatcherView : IMatcherView
	{
		static constexpr int kMaxSlots = 8;
		pl_tex live = nullptr;
		uint64_t liveFrom = 0;
		std::array<pl_tex, kMaxSlots> snapTex{};
		std::array<uint64_t, kMaxSlots> snapFrom{};
		std::array<uint64_t, kMaxSlots> snapTo{};

		pl_tex LiveField() const override { return live; }
		uint64_t LiveFieldFrom() const override { return liveFrom; }
		bool MatcherGlobalFromEngine() const override { return false; }
		pl_tex SnapField() const override { return snapTex[0]; }
		uint64_t SnapFieldFrom() const override { return snapFrom[0]; }
		pl_tex SnapFieldAt(int slot) const override
		{
			return (slot >= 0 && slot < kMaxSlots) ? snapTex[static_cast<size_t>(slot)] : nullptr;
		}
		uint64_t SnapFieldFromAt(int slot) const override
		{
			return (slot >= 0 && slot < kMaxSlots) ? snapFrom[static_cast<size_t>(slot)] : 0;
		}
		uint64_t SnapFieldToAt(int slot) const override
		{
			return (slot >= 0 && slot < kMaxSlots) ? snapTo[static_cast<size_t>(slot)] : 0;
		}
	};

	struct DummyMatcher
	{
		struct CameraGuidanceUse
		{
			bool modelGlobal = false, staticFromModel = false, matcherSkipped = false, narrowPass = false, e1Pass = false;
			bool narrowDroppedEngine = false, e1DroppedEngine = false;
			const char* rejected = "";
		};
		void SetCameraGuidance(std::shared_ptr<const CameraModel::GuidanceFrame>) {}
		CameraGuidanceUse CameraGuidanceUsed() const { return {}; }
		pl_tex CameraGuidanceCounts() const { return nullptr; }
	};

	bool RunEstimate(VectorEngine& e, uint64_t a, uint64_t b)
	{
		DummyMatcher dummyMatcher;
		return e.Estimate(a, b, true, 24.0, e.motionValidity.Epoch(), false, dummyMatcher,
			[]() { return true; }, [](const FallbackCatalog::Decision&) {});
	}

	struct FieldFixture
	{
		VectorEngine engine;
		MultiSlotMatcherView view;
		pl_tex_t liveTex{};
		std::array<pl_tex_t, MultiSlotMatcherView::kMaxSlots> snapTexStorage{};

		FieldFixture()
		{
			liveTex.params.w = 120;
			liveTex.params.h = 68;
			for (int i = 0; i < MultiSlotMatcherView::kMaxSlots; ++i)
			{
				snapTexStorage[static_cast<size_t>(i)].params.w = 60 + i * 4;
				snapTexStorage[static_cast<size_t>(i)].params.h = 34 + i * 2;
			}
			engine.BindMatcher(&view);
		}
	};

	TEST_CLASS(FieldOfAheadPairTests)
	{
	public:
		TEST_METHOD(FieldOfAnswersLiveSlotZeroAndMultipleAheadSlotsInAscendingOrder)
		{
			Assert::AreEqual(size_t(1u + VpSkeleton::kAheadCeiling), VectorEngine::kFieldSlots,
				L"derived 1 + D field ring capacity must equal 1 + kAheadCeiling (7)");

			FieldFixture f;
			const uint64_t epoch = f.engine.motionValidity.Epoch();

			// Live pair (5, 6) snapshotted into matcher slot 0, then live advances to (6, 7).
			Assert::IsTrue(RunEstimate(f.engine, 5, 6));
			f.engine.NoteSnapshotTaken(5);
			Assert::IsTrue(RunEstimate(f.engine, 6, 7));
			f.view.live = &f.liveTex;
			f.view.liveFrom = 6;
			f.view.snapTex[0] = &f.snapTexStorage[0];
			f.view.snapFrom[0] = 5;

			// Populate ahead slots 1..5 in non-monotonic order to prove AheadFieldSeqs sorts ascending.
			const uint64_t aheadPairs[5][2] = { { 11, 12 }, { 7, 8 }, { 10, 11 }, { 8, 9 }, { 9, 10 } };
			for (int idx = 0; idx < 5; ++idx)
			{
				const int matcherSlot = idx + 1;
				f.engine.NoteAheadField(aheadPairs[idx][0], aheadPairs[idx][1], epoch, matcherSlot);
				f.view.snapTex[static_cast<size_t>(matcherSlot)] = &f.snapTexStorage[static_cast<size_t>(matcherSlot)];
				f.view.snapFrom[static_cast<size_t>(matcherSlot)] = aheadPairs[idx][0];
			}

			// Verify live slot 0.
			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(7, vf));
			Assert::AreEqual(uint64_t(6), vf.pairFrom);
			Assert::AreEqual(uint64_t(7), vf.pairTo);
			Assert::AreEqual(120, vf.gridW);
			Assert::AreEqual(uint64_t(7), f.engine.LatestVerifiedFieldSeq(),
				L"LatestVerifiedFieldSeq always reports the live pair");

			// Verify snapshot slot 0.
			Assert::IsTrue(f.engine.FieldOf(6, vf));
			Assert::AreEqual(uint64_t(5), vf.pairFrom);
			Assert::AreEqual(60, vf.gridW);

			// Verify all 5 ahead slots return their exact distinct textures.
			for (int idx = 0; idx < 5; ++idx)
			{
				const int matcherSlot = idx + 1;
				const uint64_t from = aheadPairs[idx][0];
				const uint64_t to = aheadPairs[idx][1];
				Assert::IsTrue(f.engine.FieldOf(to, vf), L"ahead slot must be served by FieldOf");
				Assert::AreEqual(from, vf.pairFrom);
				Assert::AreEqual(to, vf.pairTo);
				Assert::AreEqual(60 + matcherSlot * 4, vf.gridW);
			}

			// AheadFieldSeqs returns all 7 valid sequences in strictly ascending unique order.
			uint64_t seqs[16] = {};
			const size_t n = f.engine.AheadFieldSeqs(seqs, 16);
			Assert::AreEqual(size_t(7), n);
			const uint64_t expected[7] = { 6, 7, 8, 9, 10, 11, 12 };
			for (size_t i = 0; i < 7; ++i)
				Assert::AreEqual(expected[i], seqs[i]);

			// Bounded cap truncation check.
			uint64_t smallBuf[3] = {};
			Assert::AreEqual(size_t(3), f.engine.AheadFieldSeqs(smallBuf, 3));
			Assert::AreEqual(uint64_t(6), smallBuf[0]);
			Assert::AreEqual(uint64_t(7), smallBuf[1]);
			Assert::AreEqual(uint64_t(8), smallBuf[2]);

			// In-test negative control: without NoteSnapshotTaken, older live pair is NOT moved into snapshot ring.
			FieldFixture noSnap;
			Assert::IsTrue(RunEstimate(noSnap.engine, 5, 6));
			Assert::IsTrue(RunEstimate(noSnap.engine, 6, 7));
			noSnap.view.live = &noSnap.liveTex;
			noSnap.view.liveFrom = 6;
			noSnap.view.snapTex[0] = &noSnap.snapTexStorage[0];
			noSnap.view.snapFrom[0] = 5;
			Assert::IsTrue(noSnap.engine.FieldOf(7, vf));
			Assert::IsFalse(noSnap.engine.FieldOf(6, vf),
				L"negative control: without NoteSnapshotTaken, older pair is absent");
			uint64_t noSnapSeqs[8] = {};
			Assert::AreEqual(size_t(1), noSnap.engine.AheadFieldSeqs(noSnapSeqs, 8));
			Assert::AreEqual(uint64_t(7), noSnapSeqs[0]);
		}

		TEST_METHOD(NoteEstimatedEvictsStaleSlotZeroWithoutEvictingLiveAheadSlots)
		{
			FieldFixture f;
			const uint64_t epoch = f.engine.motionValidity.Epoch();

			// Fill all 5 ahead slots (matcherSlot 1..5) with live ahead pairs (21..25).
			for (int slot = 1; slot <= 5; ++slot)
			{
				const uint64_t from = 20u + static_cast<uint64_t>(slot - 1);
				const uint64_t to = from + 1u;
				f.engine.NoteAheadField(from, to, epoch, slot);
				f.view.snapTex[static_cast<size_t>(slot)] = &f.snapTexStorage[static_cast<size_t>(slot)];
				f.view.snapFrom[static_cast<size_t>(slot)] = from;
			}

			// Repeatedly overwrite matcherSlot 0 via NoteSnapshotTaken + Estimate (4 cycles).
			// If stale matcherSlot == 0 records were not evicted, these 4 snapshots would push out ahead slots!
			Assert::IsTrue(RunEstimate(f.engine, 100, 101));
			for (uint64_t step = 0; step < 4; ++step)
			{
				f.engine.NoteSnapshotTaken(100 + step);
				Assert::IsTrue(RunEstimate(f.engine, 101 + step, 102 + step));
			}

			// Current live is (104, 105); current matcherSlot 0 holds (103, 104).
			f.view.live = &f.liveTex;
			f.view.liveFrom = 104;
			f.view.snapTex[0] = &f.snapTexStorage[0];
			f.view.snapFrom[0] = 103;

			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(105, vf), L"live pair (104, 105) present");
			Assert::IsTrue(f.engine.FieldOf(104, vf), L"latest slot-0 snapshot (103, 104) present");

			// ALL 5 live matcherSlot >= 1 ahead pairs MUST remain intact!
			for (int slot = 1; slot <= 5; ++slot)
			{
				const uint64_t to = 20u + static_cast<uint64_t>(slot);
				Assert::IsTrue(f.engine.FieldOf(to, vf),
					L"repeated slot-0 snapshots must never evict live matcherSlot >= 1 records");
				Assert::AreEqual(to - 1u, vf.pairFrom);
			}

			// In-test negative control: overwritten stale slot-0 pairs (101, 102, 103) were evicted by NoteEstimated.
			for (uint64_t evictedTo = 101; evictedTo <= 103; ++evictedTo)
			{
				f.view.snapFrom[0] = evictedTo - 1u;
				Assert::IsFalse(f.engine.FieldOf(evictedTo, vf),
					L"negative control: overwritten slot-0 record must be evicted");
			}
			f.view.snapFrom[0] = 103;

			uint64_t seqs[16] = {};
			Assert::AreEqual(size_t(7), f.engine.AheadFieldSeqs(seqs, 16));
			const uint64_t expected[7] = { 21, 22, 23, 24, 25, 104, 105 };
			for (size_t i = 0; i < 7; ++i)
				Assert::AreEqual(expected[i], seqs[i]);
		}

		TEST_METHOD(NegativeControlsEpochInvalidationAndMatcherMismatchWithdrawFieldsAndAheadSeqs)
		{
			FieldFixture f;
			const uint64_t epoch0 = f.engine.motionValidity.Epoch();

			Assert::IsTrue(RunEstimate(f.engine, 5, 6));
			f.engine.NoteSnapshotTaken(5);
			Assert::IsTrue(RunEstimate(f.engine, 6, 7));
			f.engine.NoteAheadField(7, 8, epoch0, 1);
			f.engine.NoteAheadField(8, 9, epoch0, 2);

			f.view.live = &f.liveTex;
			f.view.liveFrom = 6;
			f.view.snapTex[0] = &f.snapTexStorage[0];
			f.view.snapFrom[0] = 5;
			f.view.snapTex[1] = &f.snapTexStorage[1];
			f.view.snapFrom[1] = 7;
			f.view.snapTex[2] = &f.snapTexStorage[2];
			f.view.snapFrom[2] = 8;

			// Positive baseline: all 4 pairs served.
			VerifiedField vf;
			uint64_t seqs[16] = {};
			Assert::AreEqual(size_t(4), f.engine.AheadFieldSeqs(seqs, 16));
			for (uint64_t s = 6; s <= 9; ++s)
				Assert::IsTrue(f.engine.FieldOf(s, vf));

			// Negative control 1: mismatched SnapFieldFromAt(slot) withdraws that pair from FieldOf AND AheadFieldSeqs.
			f.view.snapFrom[1] = 999;
			Assert::IsFalse(f.engine.FieldOf(8, vf),
				L"negative control: mismatched SnapFieldFromAt(1) must reject FieldOf(8)");
			Assert::AreEqual(size_t(3), f.engine.AheadFieldSeqs(seqs, 16));
			Assert::AreEqual(uint64_t(6), seqs[0]);
			Assert::AreEqual(uint64_t(7), seqs[1]);
			Assert::AreEqual(uint64_t(9), seqs[2]);
			f.view.snapFrom[1] = 7;
			Assert::IsTrue(f.engine.FieldOf(8, vf));

			// Negative control 2: null SnapFieldAt(slot) withdraws that pair from FieldOf AND AheadFieldSeqs.
			f.view.snapTex[2] = nullptr;
			Assert::IsFalse(f.engine.FieldOf(9, vf),
				L"negative control: null SnapFieldAt(2) must reject FieldOf(9)");
			Assert::AreEqual(size_t(3), f.engine.AheadFieldSeqs(seqs, 16));
			Assert::AreEqual(uint64_t(6), seqs[0]);
			Assert::AreEqual(uint64_t(7), seqs[1]);
			Assert::AreEqual(uint64_t(8), seqs[2]);
			f.view.snapTex[2] = &f.snapTexStorage[2];
			Assert::IsTrue(f.engine.FieldOf(9, vf));

			// Negative control 3: epoch invalidation withdraws ALL live + ahead pairs from FieldOf and AheadFieldSeqs.
			f.engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
			for (uint64_t s = 6; s <= 9; ++s)
				Assert::IsFalse(f.engine.FieldOf(s, vf),
					L"negative control: invalidated epoch must withdraw all live and ahead fields");
			Assert::AreEqual(size_t(0), f.engine.AheadFieldSeqs(seqs, 16),
				L"negative control: invalidated epoch must return 0 AheadFieldSeqs");
			Assert::AreEqual(uint64_t(0), f.engine.LatestVerifiedFieldSeq());

			// Negative control 4: snapshot taken before invalidation is NOT carried into the new epoch,
			// and NoteAheadField with stale epoch0 is ignored.
			const uint64_t epoch1 = f.engine.motionValidity.Epoch();
			Assert::IsTrue(epoch1 > epoch0);
			Assert::IsTrue(RunEstimate(f.engine, 20, 21));
			f.engine.NoteSnapshotTaken(20);
			f.engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);   // moves to epoch2
			Assert::IsTrue(RunEstimate(f.engine, 21, 22));                     // live in epoch2
			f.engine.NoteAheadField(22, 23, epoch1, 1);                        // stale epoch1: must be rejected!

			f.view.live = &f.liveTex;
			f.view.liveFrom = 21;
			f.view.snapTex[0] = &f.snapTexStorage[0];
			f.view.snapFrom[0] = 20;
			f.view.snapTex[1] = &f.snapTexStorage[1];
			f.view.snapFrom[1] = 22;

			Assert::IsTrue(f.engine.FieldOf(22, vf), L"new-epoch live pair (21, 22) must be served");
			Assert::IsFalse(f.engine.FieldOf(21, vf),
				L"negative control: older-epoch snapshot must not be carried across invalidation");
			Assert::IsFalse(f.engine.FieldOf(23, vf),
				L"negative control: stale-epoch NoteAheadField must be ignored");
			Assert::AreEqual(size_t(1), f.engine.AheadFieldSeqs(seqs, 16));
			Assert::AreEqual(uint64_t(22), seqs[0]);
		}

		TEST_METHOD(FieldOfResolvesValidAheadSlotWhenLiveSlotHasStaleDuplicateTo)
		{
			FieldFixture f;
			const uint64_t epoch = f.engine.motionValidity.Epoch();

			// fields_[0] holds live pair (10, 11), and NoteAheadField also records (10, 11) in matcher slot 1.
			Assert::IsTrue(RunEstimate(f.engine, 10, 11));
			f.engine.NoteAheadField(10, 11, epoch, 1);

			// Live slot becomes stale (liveFrom = 99 != 10) while matcher slot 1 still validly holds from = 10.
			f.view.live = &f.liveTex;
			f.view.liveFrom = 99;
			f.view.snapTex[1] = &f.snapTexStorage[1];
			f.view.snapFrom[1] = 10;

			uint64_t seqs[8] = {};
			Assert::AreEqual(size_t(1), f.engine.AheadFieldSeqs(seqs, 8),
				L"AheadFieldSeqs must advertise 11 from valid matcher slot 1");
			Assert::AreEqual(uint64_t(11), seqs[0]);

			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(11, vf),
				L"FieldOf(11) must skip stale live slot 0 and resolve valid ahead slot 1 (matching AheadFieldSeqs)");
			Assert::AreEqual(uint64_t(10), vf.pairFrom);
			Assert::AreEqual(uint64_t(11), vf.pairTo);
			Assert::IsTrue(vf.fwd == &f.snapTexStorage[1], L"FieldOf(11) must serve ahead slot 1 texture");
			Assert::AreEqual(64, vf.gridW);

			// In-test negative control: once slot 1 also mismatches, BOTH FieldOf(11) and AheadFieldSeqs withdraw 11.
			f.view.snapFrom[1] = 999;
			Assert::IsFalse(f.engine.FieldOf(11, vf),
				L"negative control: when both live slot and ahead slot 1 mismatch, FieldOf(11) must return false");
			Assert::AreEqual(size_t(0), f.engine.AheadFieldSeqs(seqs, 8),
				L"negative control: AheadFieldSeqs must return 0 when no matching slot remains");
		}

		TEST_METHOD(NoteAheadFieldOnFreshEpochSeedsEraForPairSpansSlipAndSurvivesLaterEstimate)
		{
			FieldFixture f;
			const uint64_t epoch = f.engine.motionValidity.Epoch();

			// In-test negative control: before any field is recorded in the fresh epoch, PairSpansSlip is conservative true.
			Assert::IsTrue(f.engine.PairSpansSlip(10, 11),
				L"negative control: unseeded fresh epoch must conservatively report PairSpansSlip == true");

			// Record (10, 11) via NoteAheadField on a fresh epoch BEFORE any NoteEstimated.
			f.engine.NoteAheadField(10, 11, epoch, 0);
			Assert::IsFalse(f.engine.PairSpansSlip(10, 11),
				L"NoteAheadField(10, 11) on fresh epoch must seed era so PairSpansSlip(10, 11) == false");
			Assert::IsTrue(f.engine.PairSpansSlip(9, 10),
				L"negative control: pair starting before first recorded seq 10 still spans slip");

			// Subsequent NoteEstimated(true, 11, 12, epoch) in the same epoch must preserve the earlier era start 10.
			Assert::IsTrue(RunEstimate(f.engine, 11, 12));
			Assert::IsFalse(f.engine.PairSpansSlip(10, 11),
				L"PairSpansSlip(10, 11) must remain false after NoteEstimated(11, 12) in the same epoch");
			Assert::IsFalse(f.engine.PairSpansSlip(10, 12),
				L"contiguous span [10, 12] in the same epoch must report PairSpansSlip == false");

			// Negative control: invalidating the epoch returns PairSpansSlip(10, 11) to conservative true.
			f.engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
			Assert::IsTrue(f.engine.PairSpansSlip(10, 11),
				L"negative control: epoch invalidation must make PairSpansSlip(10, 11) true again");
		}

		// Seg-02 NEW-03 (B4 + Z3): FieldOf checks matcher backing BEFORE calling PairServes once per ask
		// (never double-counting ConfirmedCutRefusals across duplicate live/snapshot slots), and AheadFieldSeqs
		// stays strictly aligned with FieldOf on confirmed cuts, SnapFieldToAt mismatches, non-adjacent pairs,
		// and Indicator SpanState::Invalid (without inflating cut refusals).
		TEST_METHOD(FieldOfCountsCutRefusalOnceAcrossDuplicateSlotsAndMatchesAheadFieldSeqs)
		{
			struct CutScope
			{
				MotionValidity::State::ConfirmedCutFn before;
				explicit CutScope(MotionValidity::State::ConfirmedCutFn fn)
					: before(MotionValidity::State::ConfirmedCutReader().load())
				{
					MotionValidity::State::ConfirmedCutReader().store(fn);
				}
				~CutScope() { MotionValidity::State::ConfirmedCutReader().store(before); }
			};
			struct CutAtElevenFn { static bool Eval(uint64_t seq) { return seq == 11; } };
			const CutScope cutScope(&CutAtElevenFn::Eval);

			FieldFixture f;
			const uint64_t epoch = f.engine.motionValidity.Epoch();

			// 1. Live slot 0 AND snapshot slot 0 BOTH backed for confirmed-cut pair (10, 11):
			Assert::IsTrue(RunEstimate(f.engine, 10, 11));
			f.engine.NoteSnapshotTaken(10);
			f.view.live = &f.liveTex;
			f.view.liveFrom = 10;
			f.view.snapTex[0] = &f.snapTexStorage[0];
			f.view.snapFrom[0] = 10;
			f.view.snapTo[0] = 11;

			// Also add:
			//  - slot 1: mismatched SnapFieldToAt (from=12, to=13, but matcher snapTo=99 != 13) -> unservable
			//  - slot 2: non-adjacent gap pair (14, 16) -> unservable
			//  - slot 3: valid adjacent pair (12, 13) -> servable positive control!
			f.engine.NoteAheadField(12, 13, epoch, 1);
			f.view.snapTex[1] = &f.snapTexStorage[1];
			f.view.snapFrom[1] = 12;
			f.view.snapTo[1] = 99;

			f.engine.NoteAheadField(14, 16, epoch, 2);
			f.view.snapTex[2] = &f.snapTexStorage[2];
			f.view.snapFrom[2] = 14;
			f.view.snapTo[2] = 16;

			f.engine.NoteAheadField(17, 18, epoch, 3);
			f.view.snapTex[3] = &f.snapTexStorage[3];
			f.view.snapFrom[3] = 17;
			f.view.snapTo[3] = 18;

			// AheadFieldSeqs must advertise ONLY servable seq 18 (not cut 11, not mismatched snapTo 13, not gap 16)
			// and must NOT increment ConfirmedCutRefusals():
			uint64_t seqs[8] = {};
			Assert::AreEqual(size_t(1), f.engine.AheadFieldSeqs(seqs, 8),
				L"NEW-03: AheadFieldSeqs must filter cut, SnapFieldToAt mismatch, and non-adjacent gap pairs");
			Assert::AreEqual(uint64_t(18), seqs[0]);
			Assert::AreEqual(uint64_t(0), f.engine.motionValidity.ConfirmedCutRefusals(),
				L"AheadFieldSeqs must use a non-counting cut check");

			// Single FieldOf(11) over duplicate live+snapshot cut pair MUST increment ConfirmedCutRefusals by EXACTLY 1 (not 2!):
			VerifiedField vf;
			Assert::IsFalse(f.engine.FieldOf(11, vf), L"confirmed cut 11 must be refused by FieldOf");
			Assert::AreEqual(uint64_t(1), f.engine.motionValidity.ConfirmedCutRefusals(),
				L"NEW-03: single FieldOf(11) across duplicate live + snapshot slots must count exactly 1 cut refusal");

			// Negative control: when BOTH live and snapshot slots for cut 11 are unbacked, FieldOf(11) records 0 extra refusals.
			f.view.liveFrom = 999;
			f.view.snapFrom[0] = 999;
			Assert::IsFalse(f.engine.FieldOf(11, vf));
			Assert::AreEqual(uint64_t(1), f.engine.motionValidity.ConfirmedCutRefusals(),
				L"NEW-03: unbacked cut slots must not increment ConfirmedCutRefusals");

			// Parity check: FieldOf refuses mismatched snapTo (13) and gap (16), and serves valid (18):
			Assert::IsFalse(f.engine.FieldOf(13, vf), L"mismatched SnapFieldToAt must be refused by FieldOf");
			Assert::IsFalse(f.engine.FieldOf(16, vf), L"non-adjacent gap pair must be refused by FieldOf");
			Assert::IsTrue(f.engine.FieldOf(18, vf), L"positive control: valid adjacent pair (17, 18) must be served");
			Assert::AreEqual(uint64_t(17), vf.pairFrom);
			Assert::AreEqual(uint64_t(18), vf.pairTo);

			// Indicator SpanState::Invalid check: a FULL at seq 18 withdraws 18 from BOTH AheadFieldSeqs and FieldOf.
			auto ind = std::make_shared<VpIndicator::Indicator>(1u, 32u);
			f.engine.motionValidity.Bind(ind);
			ind->Advance(VpIndicator::kFull, VpResync::Cause::QueueGenerationOther, 18);
			Assert::AreEqual(size_t(0), f.engine.AheadFieldSeqs(seqs, 8),
				L"NEW-03: SpanState::Invalid must withdraw seq 18 from AheadFieldSeqs");
			Assert::IsFalse(f.engine.FieldOf(18, vf),
				L"NEW-03: SpanState::Invalid must withdraw seq 18 from FieldOf");
		}

		// GAP-14: NoteEstimated(false, ...) clears pending snapshotOfFrom_ before its early return so a later successful
		// estimate never misattributes the stale snapshot.
		TEST_METHOD(FailedNoteEstimatedClearsPendingSnapshotFromBeforeEarlyReturn)
		{
			FieldFixture f;
			const uint64_t epoch = f.engine.motionValidity.Epoch();

			Assert::IsTrue(RunEstimate(f.engine, 10, 11));
			f.engine.NoteSnapshotTaken(10);
			// Aborted/failed estimate must clear snapshotOfFrom_ before returning early.
			DummyMatcher dummyMatcher;
			Assert::IsFalse(f.engine.Estimate(11, 12, true, 24.0, epoch, false, dummyMatcher,
				[]() { return false; }, [](const FallbackCatalog::Decision&) {}));

			// A subsequent successful estimate (12, 13) must NOT promote stale snapshot (10, 11) into slot 0.
			Assert::IsTrue(RunEstimate(f.engine, 12, 13));
			f.view.live = &f.liveTex;
			f.view.liveFrom = 12;
			f.view.snapTex[0] = &f.snapTexStorage[0];
			f.view.snapFrom[0] = 10;
			f.view.snapTo[0] = 11;

			VerifiedField vf;
			Assert::IsFalse(f.engine.FieldOf(11, vf),
				L"GAP-14: failed NoteEstimated must clear snapshotOfFrom_ so stale (10,11) is not served");
			Assert::IsTrue(f.engine.FieldOf(13, vf), L"live pair (12,13) is served cleanly");
			Assert::AreEqual(uint64_t(12), vf.pairFrom);
			Assert::AreEqual(uint64_t(13), vf.pairTo);

			// Rule-3 negative control: without an intervening failed NoteEstimated, NoteSnapshotTaken(10) IS promoted.
			FieldFixture ctrl;
			Assert::IsTrue(RunEstimate(ctrl.engine, 10, 11));
			ctrl.engine.NoteSnapshotTaken(10);
			Assert::IsTrue(RunEstimate(ctrl.engine, 11, 12));
			ctrl.view.live = &ctrl.liveTex;
			ctrl.view.liveFrom = 11;
			ctrl.view.snapTex[0] = &ctrl.snapTexStorage[0];
			ctrl.view.snapFrom[0] = 10;
			ctrl.view.snapTo[0] = 11;

			VerifiedField ctrlVf;
			Assert::IsTrue(ctrl.engine.FieldOf(11, ctrlVf),
				L"negative control: snapshot (10,11) is preserved when next estimate succeeds");
			Assert::AreEqual(uint64_t(10), ctrlVf.pairFrom);
			Assert::AreEqual(uint64_t(11), ctrlVf.pairTo);
		}
	};
}
