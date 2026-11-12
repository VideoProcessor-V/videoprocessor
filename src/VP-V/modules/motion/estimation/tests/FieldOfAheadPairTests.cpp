// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Y1b: IVectorEngine::FieldOf answers the LIVE pair and, after an ahead snapshot, the pair before it (keyed by `to`). The older pair moves to
// a snapshot slot only when the matcher's snapshot of exactly that pair was taken (NoteSnapshotTaken) and its epoch is still current; it is
// answered from the matcher's snapshot field only while the snapshot still holds that pair (a lost lease or a newer capture = absent).
// LatestVerifiedFieldSeq stays the live pair. Pure CPU with a fake matcher view.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpMotion;

namespace VideoProcessorTest
{
	namespace
	{
		struct FakeView : IMatcherView
		{
			pl_tex live = nullptr, snap = nullptr;
			uint64_t liveFrom = 0, snapFrom = 0;
			pl_tex LiveField() const override { return live; }
			uint64_t LiveFieldFrom() const override { return liveFrom; }
			bool MatcherGlobalFromEngine() const override { return false; }
			pl_tex SnapField() const override { return snap; }
			uint64_t SnapFieldFrom() const override { return snapFrom; }
		};

		// An estimate that succeeded, under the epoch current now (not hookable: the matcher argument is never touched).
		bool Estimate(VectorEngine& e, uint64_t a, uint64_t b)
		{
			int matcher = 0;
			return e.Estimate(a, b, true, 24.0, e.motionValidity.Epoch(), false, matcher, []() { return true; }, [](const FallbackCatalog::Decision&) {});
		}

		struct Fixture
		{
			VectorEngine engine;
			FakeView view;
			pl_tex_t liveTex{}, snapTex{};
			Fixture()
			{
				liveTex.params.w = 120; liveTex.params.h = 68;
				snapTex.params.w = 60; snapTex.params.h = 34;
				engine.BindMatcher(&view);
			}
			// pair (5, 6) estimated and snapshotted (or not), then (6, 7) becomes live
			void TwoPairs(bool snapshot)
			{
				Assert::IsTrue(Estimate(engine, 5, 6));
				if (snapshot)
					engine.NoteSnapshotTaken(5);
				Assert::IsTrue(Estimate(engine, 6, 7));
				view.live = &liveTex; view.liveFrom = 6;
			}
		};
	}

	TEST_CLASS(FieldOfAheadPairTests)
	{
	public:
		TEST_METHOD(AfterASnapshotTheOlderPairIsAnsweredFromTheSnapshotAndTheNewOneFromTheLiveField)
		{
			Fixture f;
			f.TwoPairs(true);
			f.view.snap = &f.snapTex; f.view.snapFrom = 5;
			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(7, vf));
			Assert::AreEqual(uint64_t(6), vf.pairFrom);
			Assert::AreEqual(120, vf.gridW);
			Assert::IsTrue(f.engine.FieldOf(6, vf), L"the older pair, from the snapshot");
			Assert::AreEqual(uint64_t(5), vf.pairFrom);
			Assert::AreEqual(60, vf.gridW);
			Assert::AreEqual(uint64_t(7), f.engine.LatestVerifiedFieldSeq(), L"latest is always the live pair");
		}

		TEST_METHOD(WithoutASnapshotTheOlderPairIsGoneAsBefore)
		{
			Fixture f;
			f.TwoPairs(false);
			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(7, vf));
			Assert::IsFalse(f.engine.FieldOf(6, vf), L"no snapshot was taken: only the live pair");
		}

		TEST_METHOD(ALostOrReplacedSnapshotAnswersAbsent)
		{
			Fixture f;
			f.TwoPairs(true);
			VerifiedField vf;
			f.view.snap = &f.snapTex; f.view.snapFrom = 0;   // the snapshot lease was lost (the matcher view counts it)
			Assert::IsFalse(f.engine.FieldOf(6, vf));
			f.view.snapFrom = 4;                              // a newer capture of another pair
			Assert::IsFalse(f.engine.FieldOf(6, vf));
			f.view.snapFrom = 5; f.view.snap = nullptr;
			Assert::IsFalse(f.engine.FieldOf(6, vf), L"no texture");
			f.view.snap = &f.snapTex;
			Assert::IsTrue(f.engine.FieldOf(6, vf));
		}

		TEST_METHOD(AnInvalidationWithdrawsTheSnapshotPairToo)
		{
			Fixture f;
			f.TwoPairs(true);
			f.view.snap = &f.snapTex; f.view.snapFrom = 5;
			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(6, vf));
			f.engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
			Assert::IsFalse(f.engine.FieldOf(6, vf), L"vectors of an older epoch are never served, snapshot or not");
			Assert::IsFalse(f.engine.FieldOf(7, vf));
		}

		TEST_METHOD(ASnapshotOfAPairFromAnOlderEpochIsNotKept)
		{
			Fixture f;
			Assert::IsTrue(Estimate(f.engine, 5, 6));
			f.engine.NoteSnapshotTaken(5);
			f.engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);   // the snapshotted pair is now of an older epoch
			Assert::IsTrue(Estimate(f.engine, 6, 7));
			f.view.live = &f.liveTex; f.view.liveFrom = 6; f.view.snap = &f.snapTex; f.view.snapFrom = 5;
			VerifiedField vf;
			Assert::IsTrue(f.engine.FieldOf(7, vf));
			Assert::IsFalse(f.engine.FieldOf(6, vf), L"the record did not move to the snapshot slot: its epoch was gone");
		}
	};
}
