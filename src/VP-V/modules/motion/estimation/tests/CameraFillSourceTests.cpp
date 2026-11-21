// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// K8-2: the camera side of the occlusion / trust filler: Off reads nothing; an on-time record plus its P8 labels give the fill
// inputs; a missing, late or stale record, or missing labels, is a counted visible fallback (no fill pass); a failed pass is counted.
#include <VP-V/modules/motion/estimation/global_model/link/CameraFillSource.h>

#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct FillLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> rec;
			bool labels = true;
			int reads = 0;
			std::shared_ptr<const CameraModel::CameraMotion> OnTimeRecord(uint64_t, CameraLink::OnTimeCheck, CameraLink::OnTimeMiss& why) const override
			{
				const_cast<FillLink*>(this)->reads++;
				if (!rec)
					why = CameraLink::OnTimeMiss::NoAheadPair;
				return rec;
			}
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return rec; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override { return rec; }
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView& out) override
			{
				if (!labels)
					return false;
				out.available = true;
				out.tex = reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x3000));
				out.gridW = 4; out.gridH = 3;
				return true;
			}
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }
		};

		std::shared_ptr<const CameraModel::CameraMotion> Rec()
		{
			auto r = std::make_shared<CameraModel::CameraMotion>();
			r->valid = true;
			r->confidence = 0.95;
			r->reason = CameraModel::Reason::Ok;
			r->picture.left = 0; r->picture.top = 0; r->picture.right = 64; r->picture.bottom = 48;
			auto b = std::make_shared<CameraModel::BlockData>();
			b->gridW = 4; b->gridH = 3; b->blockSize = 16;
			b->absThresholdPx = 0.5f; b->relThreshold = 0.05f;
			r->blocks = b;
			return r;
		}
	}

	TEST_CLASS(CameraFillSourceTests)
	{
	public:
		TEST_METHOD(OffReadsNothingAndCountsNothing)
		{
			FillLink link;
			link.rec = Rec();
			CameraLink::CameraFillSource s([&] { return &link; }, false);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(1, in) == VpMotion::CameraFillOutcome::Off);
			Assert::AreEqual(0, link.reads, L"off: the link is not read");
			Assert::AreEqual(static_cast<int64_t>(0), s.Late());
			Assert::IsTrue(in.labels == nullptr);
		}

		TEST_METHOD(OnTimeRecordAndLabelsGiveTheFillInputs)
		{
			FillLink link;
			link.rec = Rec();
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(7, in) == VpMotion::CameraFillOutcome::Applied);
			Assert::IsTrue(in.labels != nullptr);
			Assert::AreEqual(4, in.gridW);
			Assert::AreEqual(3, in.gridH);
			Assert::AreEqual(64, in.picture[2]);
			Assert::AreEqual(48, in.picture[3]);
			Assert::AreEqual(0.5f, in.absThr);
			Assert::AreEqual(static_cast<int64_t>(0), s.Late());
		}

		TEST_METHOD(MissingRecordIsACountedFallback)
		{
			FillLink link;
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(1, in) == VpMotion::CameraFillOutcome::NoRecord);
			Assert::IsTrue(in.labels == nullptr, L"no fill inputs: the host runs no pass");
			Assert::AreEqual(static_cast<int64_t>(1), s.Late());
			Assert::IsTrue(s.LastMiss() == CameraLink::OnTimeMiss::NoAheadPair);
			CameraLink::CameraFillSource none([] { return static_cast<CameraLink::ICameraLink*>(nullptr); }, true);
			Assert::IsTrue(none.Prepare(1, in) == VpMotion::CameraFillOutcome::NoRecord, L"no link at all");
			Assert::AreEqual(static_cast<int64_t>(1), none.Late());
		}

		TEST_METHOD(MissingLabelsAreACountedFallback)
		{
			FillLink link;
			link.rec = Rec();
			link.labels = false;
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(3, in) == VpMotion::CameraFillOutcome::NoLabels);
			Assert::IsTrue(in.labels == nullptr);
			Assert::AreEqual(static_cast<int64_t>(1), s.Late());
		}

		TEST_METHOD(AFailedPassIsCounted)
		{
			FillLink link;
			link.rec = Rec();
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(1, in) == VpMotion::CameraFillOutcome::Applied);
			s.NotePassFailed();
			Assert::AreEqual(static_cast<int64_t>(1), s.Late());
			Assert::AreEqual(static_cast<uint64_t>(1), s.PassFailed());
		}
	};
}
