// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera consumers, lane A: CameraConsumerSource (the one directory the repair consumers ask) over a FAKE ICameraLink.
// Off makes no link call; Applied hands back the P8 labels, the grid, the weight and the picture rectangle; every miss is counted
// (Late) with its cause (LastMiss); the pairFrom check (audit S5) runs before LabelsFor; an invalid kind never aliases another;
// the counters are readable from another thread. CPU only.
#include <VP-V/modules/repair/CameraConsumerSource.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using VpRepair::CameraConsumerKind;
		using VpRepair::CameraConsumerOutcome;

		std::shared_ptr<CameraModel::CameraMotion> CamRec(uint64_t pairFrom, int gw = 4, int gh = 3)
		{
			auto r = std::make_shared<CameraModel::CameraMotion>();
			r->valid = true;
			r->confidence = 0.95;
			r->reason = CameraModel::Reason::Ok;
			r->pairFrom = pairFrom;
			r->picture.left = 3; r->picture.top = 5; r->picture.right = 1917; r->picture.bottom = 1075;
			auto b = std::make_shared<CameraModel::BlockData>();
			b->gridW = gw; b->gridH = gh; b->blockSize = 16;
			b->absThresholdPx = 0.5f; b->relThreshold = 0.05f;
			r->blocks = b;
			return r;
		}

		struct FakeLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> record;
			CameraLink::OnTimeMiss missToReport = CameraLink::OnTimeMiss::NotPublished;
			bool labelsAvailable = true;
			int labelGw = 4, labelGh = 3;
			mutable int onTimeCalls = 0;
			mutable bool sawFullCheck = true;
			int labelCalls = 0;
			CameraLink::CameraConsumer lastConsumer = CameraLink::CameraConsumer::Debander;

			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return record; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override { return record; }
			std::shared_ptr<const CameraModel::CameraMotion> OnTimeRecord(uint64_t, CameraLink::OnTimeCheck check, CameraLink::OnTimeMiss& why) const override
			{
				++onTimeCalls;
				if (check != CameraLink::OnTimeCheck::Full)
					sawFullCheck = false;
				why = record ? CameraLink::OnTimeMiss::None : missToReport;
				return record;
			}
			bool FitEntryOf(uint64_t, std::shared_ptr<const CameraModel::CameraMotion>&, std::shared_ptr<const CameraLink::FieldCopy>&) const override { return false; }
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer c, CameraLink::CameraLabelsView& out) override
			{
				++labelCalls;
				lastConsumer = c;
				out = CameraLink::CameraLabelsView();
				if (!labelsAvailable)
					return false;
				out.available = true;
				out.tex = reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000));
				out.gridW = labelGw; out.gridH = labelGh;
				return true;
			}
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }
		};

		const CameraConsumerKind kAll[] = { CameraConsumerKind::GrainMap, CameraConsumerKind::DetailPulse, CameraConsumerKind::TextureRestore,
			CameraConsumerKind::DitherVectors, CameraConsumerKind::Debander };
	}

	TEST_CLASS(CameraConsumerSourceTests)
	{
	public:
		TEST_METHOD(OffMakesNoLinkCallAndGivesOff)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			VpRepair::CameraConsumerInput in; in.gridW = 99;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 7, in) == CameraConsumerOutcome::Off);
			Assert::AreEqual(0, link.onTimeCalls, L"a switch that is off reads nothing");
			Assert::AreEqual(0, link.labelCalls);
			Assert::AreEqual(0, in.gridW, L"out is reset");
			Assert::IsTrue(in.labels == nullptr);
			Assert::AreEqual(int64_t(0), src.Late(CameraConsumerKind::GrainMap), L"off is not a miss");
			Assert::IsFalse(src.AnyEnabled());
		}

		TEST_METHOD(AppliedHandsBackLabelsGridWeightAndPicture)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::TextureRestore, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::TextureRestore, 7, in) == CameraConsumerOutcome::Applied);
			Assert::IsTrue(in.labels == reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000)));
			Assert::AreEqual(4, in.gridW);
			Assert::AreEqual(3, in.gridH);
			Assert::AreEqual(0.5f, in.absThr);
			Assert::AreEqual(0.05f, in.relThr);
			Assert::AreEqual(0.25f, in.weight, L"first frame: the default rate limit 0.25 toward target 1");
			Assert::AreEqual(1, in.prefer, L"the TextureRestore preset prefers the model");
			Assert::AreEqual(1, link.onTimeCalls);
			Assert::AreEqual(1, link.labelCalls);
			Assert::AreEqual(static_cast<double>(in.weight), src.Weight(CameraConsumerKind::TextureRestore), 1e-6);
			Assert::AreEqual(3, in.picture[0]); Assert::AreEqual(5, in.picture[1]);
			Assert::AreEqual(1917, in.picture[2]); Assert::AreEqual(1075, in.picture[3]);
			Assert::IsTrue(link.sawFullCheck, L"the render thread reads with the full check");
			Assert::IsTrue(link.lastConsumer == CameraLink::CameraConsumer::TextureRestore, L"the label pass is asked for THIS consumer");
			Assert::AreEqual(int64_t(0), src.Late(CameraConsumerKind::TextureRestore));
			Assert::IsTrue(src.LastMiss(CameraConsumerKind::TextureRestore) == CameraLink::OnTimeMiss::None);
		}

		TEST_METHOD(NoRecordIsCountedWithItsCauseAndSkipsLabels)
		{
			FakeLink link; link.record = nullptr; link.missToReport = CameraLink::OnTimeMiss::Stale;
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::Debander, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::Debander, 3, in) == CameraConsumerOutcome::NoRecord);
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::Debander));
			Assert::IsTrue(src.LastMiss(CameraConsumerKind::Debander) == CameraLink::OnTimeMiss::Stale);
			Assert::AreEqual(0, link.labelCalls, L"no record -> no P8 read");
			Assert::IsTrue(in.labels == nullptr && in.weight == 0.0f, L"the consumer runs today's variant");
			Assert::IsTrue(in.gridW == 0 && in.picture[2] == 0, L"nothing of a record is handed on");
			Assert::IsTrue(src.Prepare(CameraConsumerKind::Debander, 4, in) == CameraConsumerOutcome::NoRecord);
			Assert::AreEqual(int64_t(2), src.Late(CameraConsumerKind::Debander), L"one count per missed frame");
		}

		TEST_METHOD(NoLinkIsNoRecord)
		{
			CameraLink::CameraConsumerSource src([]() -> CameraLink::ICameraLink* { return nullptr; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 1, in) == CameraConsumerOutcome::NoRecord);
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::GrainMap));
			Assert::IsTrue(src.LastMiss(CameraConsumerKind::GrainMap) == CameraLink::OnTimeMiss::NoAheadPair);
		}

		TEST_METHOD(MissingLabelsAreNoLabels)
		{
			FakeLink link; link.record = CamRec(10); link.labelsAvailable = false;
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 5, in) == CameraConsumerOutcome::NoLabels);
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::GrainMap));
			Assert::IsTrue(in.labels == nullptr);
			Assert::IsTrue(in.gridW == 0 && in.picture[2] == 0, L"nothing of the record is handed on");
		}

		TEST_METHOD(AnInvalidRecordIsNoRecordAndSkipsLabels)
		{
			FakeLink link; link.record = CamRec(10);
			std::const_pointer_cast<CameraModel::CameraMotion>(link.record)->valid = false;
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 5, in) == CameraConsumerOutcome::NoRecord);
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::GrainMap));
			Assert::AreEqual(1, link.onTimeCalls);
			Assert::AreEqual(0, link.labelCalls, L"an invalid record is not read for labels");
			Assert::IsTrue(src.LastMiss(CameraConsumerKind::GrainMap) == CameraLink::OnTimeMiss::Stale, L"the cause is visible: Stale, not None (on time)");
			Assert::IsTrue(in.gridW == 0 && in.picture[2] == 0);
		}

		TEST_METHOD(GrainMapPreferComesFromItsOwnPresetNotAConstant)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			src.SetEnabled(CameraConsumerKind::Debander, true);
			VpRepair::CameraConsumerInput g, d;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 5, g) == CameraConsumerOutcome::Applied);
			Assert::IsTrue(src.Prepare(CameraConsumerKind::Debander, 5, d) == CameraConsumerOutcome::Applied);
			Assert::AreEqual(0, g.prefer, L"GrainMap does not prefer the model");
			Assert::AreEqual(0, d.prefer, L"Debander does not prefer the model");
		}

		// T28: the pair check.
		TEST_METHOD(PairFromMismatchIsNotThePairBeforeLabelsAreRead)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::DitherVectors, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::DitherVectors, 11, in, 9) == CameraConsumerOutcome::NoRecord);
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::DitherVectors));
			Assert::IsTrue(src.LastMiss(CameraConsumerKind::DitherVectors) == CameraLink::OnTimeMiss::NotThePair);
			Assert::AreEqual(0, link.labelCalls, L"the check runs before LabelsFor");
			Assert::IsTrue(in.labels == nullptr);
		}

		TEST_METHOD(PairFromEqualIsAppliedAndZeroSkipsTheCheck)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::DitherVectors, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::DitherVectors, 11, in, 10) == CameraConsumerOutcome::Applied);
			Assert::IsTrue(src.Prepare(CameraConsumerKind::DitherVectors, 12, in, 0) == CameraConsumerOutcome::Applied, L"0 = no check");
			Assert::IsTrue(src.Prepare(CameraConsumerKind::DitherVectors, 13, in) == CameraConsumerOutcome::Applied, L"default = no check");
			Assert::AreEqual(int64_t(0), src.Late(CameraConsumerKind::DitherVectors));
		}

		// T29: an invalid kind never aliases another.
		TEST_METHOD(InvalidKindIsOffAndNeverAliasesAnotherKind)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			const CameraConsumerKind bad[] = { CameraConsumerKind::Count, static_cast<CameraConsumerKind>(200) };
			for (CameraConsumerKind k : bad)
			{
				src.SetEnabled(k, true);
				Assert::IsFalse(src.Enabled(k));
				Assert::IsFalse(src.AnyEnabled(), L"no real kind was switched on by a bad index");
				VpRepair::CameraConsumerInput in; in.gridW = 5;
				Assert::IsTrue(src.Prepare(k, 1, in) == CameraConsumerOutcome::Off);
				Assert::AreEqual(0, in.gridW);
				src.NotePassFailed(k);
				Assert::AreEqual(int64_t(0), src.Late(k));
				Assert::AreEqual(uint64_t(0), src.PassFailed(k));
				Assert::AreEqual(0.0, src.Weight(k));
			}
			Assert::AreEqual(0, link.onTimeCalls);
			for (CameraConsumerKind k : kAll)
			{
				Assert::AreEqual(int64_t(0), src.Late(k));
				Assert::AreEqual(uint64_t(0), src.PassFailed(k));
			}
		}

		TEST_METHOD(KindsAreIndependent)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			Assert::IsTrue(src.Enabled(CameraConsumerKind::GrainMap));
			Assert::IsFalse(src.Enabled(CameraConsumerKind::Debander));
			Assert::IsTrue(src.AnyEnabled());
			src.NotePassFailed(CameraConsumerKind::GrainMap);
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::GrainMap), L"a failed pass is a late frame");
			Assert::AreEqual(uint64_t(1), src.PassFailed(CameraConsumerKind::GrainMap));
			Assert::AreEqual(int64_t(0), src.Late(CameraConsumerKind::TextureRestore));
			Assert::AreEqual(uint64_t(0), src.PassFailed(CameraConsumerKind::TextureRestore));
		}

		// T30: the labels grid must be the record's grid.
		TEST_METHOD(LabelsGridDifferingFromTheRecordGridIsNoLabels)
		{
			FakeLink link; link.record = CamRec(10, 4, 3); link.labelGw = 5; link.labelGh = 3;
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::TextureRestore, true);
			VpRepair::CameraConsumerInput in;
			const CameraConsumerOutcome o = src.Prepare(CameraConsumerKind::TextureRestore, 2, in);
			Assert::IsTrue(o == CameraConsumerOutcome::NoLabels, L"a mismatched grid is never handed to a consumer");
			Assert::AreEqual(int64_t(1), src.Late(CameraConsumerKind::TextureRestore));
			Assert::IsTrue(in.labels == nullptr && in.gridW == 0 && in.gridH == 0, L"out stays default");
		}

		// T18: a repeated source frame is answered again without stepping the ramp a second time.
		TEST_METHOD(RepeatedSourceFrameIsAppliedAndDoesNotStepTheRampAgain)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			VpRepair::CameraConsumerInput a, b;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 20, a) == CameraConsumerOutcome::Applied);
			const double w1 = src.Weight(CameraConsumerKind::GrainMap);
			Assert::AreEqual(0.25, w1, 1e-6, L"below 1, so a second step would show");
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 20, b) == CameraConsumerOutcome::Applied, L"the repeat is not a miss");
			Assert::AreEqual(w1, src.Weight(CameraConsumerKind::GrainMap), 0.0, L"the ramp advances once per SOURCE frame");
			Assert::AreEqual(a.weight, b.weight);
			Assert::AreEqual(int64_t(0), src.Late(CameraConsumerKind::GrainMap));
			Assert::AreEqual(uint64_t(1), src.Stats(CameraConsumerKind::GrainMap).repeats);
			Assert::AreEqual(uint64_t(1), src.Stats(CameraConsumerKind::GrainMap).applied);
			VpRepair::CameraConsumerInput c;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::GrainMap, 21, c) == CameraConsumerOutcome::Applied);
			Assert::AreEqual(0.5, src.Weight(CameraConsumerKind::GrainMap), 1e-6, L"a NEW source frame steps the ramp");
			Assert::AreEqual(0.5f, c.weight);
		}

		TEST_METHOD(SwitchingOffAgainStopsReadsAndReturnsOff)
		{
			FakeLink link; link.record = CamRec(10);
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::Debander, true);
			VpRepair::CameraConsumerInput in;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::Debander, 1, in) == CameraConsumerOutcome::Applied);
			src.SetEnabled(CameraConsumerKind::Debander, false);
			const int calls = link.onTimeCalls;
			Assert::IsTrue(src.Prepare(CameraConsumerKind::Debander, 2, in) == CameraConsumerOutcome::Off);
			Assert::AreEqual(calls, link.onTimeCalls);
			Assert::IsTrue(in.labels == nullptr);
			Assert::AreEqual(0.0, src.Weight(CameraConsumerKind::Debander), L"off resets the blend to today's value");
		}

		// T31: the counters are atomics: a status thread reads them while the render thread prepares.
		TEST_METHOD(CountersAreReadableFromASecondThreadDuringPrepare)
		{
			FakeLink link; link.record = nullptr;
			CameraLink::CameraConsumerSource src([&]() -> CameraLink::ICameraLink* { return &link; });
			src.SetEnabled(CameraConsumerKind::GrainMap, true);
			std::atomic<bool> stop(false);
			std::atomic<bool> monotonic(true);
			std::thread reader([&]()
			{
				int64_t prev = 0;
				while (!stop.load())
				{
					const int64_t v = src.Late(CameraConsumerKind::GrainMap);
					(void)src.LastMiss(CameraConsumerKind::GrainMap);
					(void)src.PassFailed(CameraConsumerKind::GrainMap);
					if (v < prev)
						monotonic.store(false);
					prev = v;
				}
			});
			VpRepair::CameraConsumerInput in;
			for (uint64_t f = 1; f <= 2000; ++f)
				src.Prepare(CameraConsumerKind::GrainMap, f, in);
			stop.store(true);
			reader.join();
			Assert::IsTrue(monotonic.load(), L"a count only grows");
			Assert::AreEqual(int64_t(2000), src.Late(CameraConsumerKind::GrainMap));
		}

		// T33: the status note for a kind with no vector site.
		TEST_METHOD(OnlyDetailPulseCarriesANotApplicableNote)
		{
			Assert::AreEqual(std::string("camera: not applicable (no motion step yet)"),
				std::string(VpRepair::CameraConsumerNotApplicable(CameraConsumerKind::DetailPulse)));
			Assert::IsTrue(VpRepair::CameraConsumerNotApplicable(CameraConsumerKind::GrainMap) == nullptr);
			Assert::IsTrue(VpRepair::CameraConsumerNotApplicable(CameraConsumerKind::TextureRestore) == nullptr);
			Assert::IsTrue(VpRepair::CameraConsumerNotApplicable(CameraConsumerKind::DitherVectors) == nullptr);
			Assert::IsTrue(VpRepair::CameraConsumerNotApplicable(CameraConsumerKind::Debander) == nullptr);
		}

		TEST_METHOD(DirectoryQueryIdIsTheV1Name)
		{
			Assert::AreEqual(std::string("vpv.camera_consumers.v1"), std::string(VpRepair::kCameraConsumerQueryId));
		}
	};
}
