// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// K8-2: the camera side of the occlusion / trust filler: Off reads nothing; an on-time record (asked with the FULL check, for the
// pair's own frame) plus the filler's P8 labels give the fill inputs; a missing, late or stale record, or missing labels, is a
// counted visible fallback with NO fill inputs left behind (no fill pass, even right after an applied pair); a failed pass is counted.
// The fill shader's edge rule is the CPU mirror's (FillerEdgeEntry::AnyPhaseInside): both back-projections, untrusted blocks only.
#include <VP-V/modules/motion/estimation/global_model/link/CameraFillSource.h>

#include <cstring>
#include <memory>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Dejudder
{
	const char* CameraFillBodyGlslForTest();   // matcher/DejudderWarp.cpp (in the test project); declared here to keep its GPU headers out
}

namespace VideoProcessorTest
{
	namespace
	{
		struct FillLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> rec;
			bool labels = true;
			CameraLink::OnTimeMiss miss = CameraLink::OnTimeMiss::NoAheadPair;   // the cause reported when `rec` is null
			int reads = 0, labelReads = 0;
			uint64_t lastSeq = 0, lastLabelSeq = 0;
			CameraLink::OnTimeCheck lastCheck = CameraLink::OnTimeCheck::PublishOnly;
			CameraLink::CameraConsumer lastConsumer = CameraLink::CameraConsumer::Diagnostics;
			std::shared_ptr<const CameraModel::CameraMotion> OnTimeRecord(uint64_t seq, CameraLink::OnTimeCheck check, CameraLink::OnTimeMiss& why) const override
			{
				FillLink* self = const_cast<FillLink*>(this);
				self->reads++;
				self->lastSeq = seq;
				self->lastCheck = check;
				why = rec ? CameraLink::OnTimeMiss::None : miss;
				return rec;
			}
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return rec; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override { return rec; }
			bool FitEntryOf(uint64_t, std::shared_ptr<const CameraModel::CameraMotion>& outRec,
				std::shared_ptr<const CameraLink::FieldCopy>& outField) const override
			{
				outRec = nullptr;
				outField = nullptr;
				return false;
			}
			bool LabelsFor(uint64_t seq, CameraLink::CameraConsumer c, CameraLink::CameraLabelsView& out) override
			{
				labelReads++;
				lastLabelSeq = seq;
				lastConsumer = c;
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
			r->picture.left = 2; r->picture.top = 1; r->picture.right = 64; r->picture.bottom = 48;
			auto b = std::make_shared<CameraModel::BlockData>();
			b->gridW = 4; b->gridH = 3; b->blockSize = 16;
			b->absThresholdPx = 0.5f; b->relThreshold = 0.05f;
			r->blocks = b;
			return r;
		}

		void RequireEmpty(const VpMotion::CameraFillInput& in, const wchar_t* what)
		{
			Assert::IsTrue(in.labels == nullptr, what);
			Assert::AreEqual(0, in.gridW, what);
			Assert::AreEqual(0, in.gridH, what);
			Assert::AreEqual(0.0f, in.weight, what);
			for (int i = 0; i < 4; ++i)
				Assert::AreEqual(0, in.picture[i], what);
		}

		bool Contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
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
			in.labels = reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x9999));   // a caller's stale value is cleared, not passed on
			Assert::IsTrue(s.Prepare(1, in) == VpMotion::CameraFillOutcome::Off);
			Assert::AreEqual(0, link.reads, L"off: the link is not read");
			Assert::AreEqual(0, link.labelReads, L"off: no P8 read");
			Assert::AreEqual(static_cast<int64_t>(0), s.Late());
			RequireEmpty(in, L"off: no fill inputs");
		}

		TEST_METHOD(OnTimeRecordAndLabelsGiveTheFillInputs)
		{
			FillLink link;
			link.rec = Rec();
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(7, in) == VpMotion::CameraFillOutcome::Applied);
			Assert::IsTrue(link.lastCheck == CameraLink::OnTimeCheck::Full, L"the render thread asks with the FULL check (epoch, stamp, seal)");
			Assert::AreEqual(static_cast<uint64_t>(7), link.lastSeq, L"the pair's own frame, not a neighbour");
			Assert::AreEqual(static_cast<uint64_t>(7), link.lastLabelSeq, L"P8 of the same frame");
			Assert::IsTrue(link.lastConsumer == CameraLink::CameraConsumer::OcclusionFiller, L"P8 asked as the occlusion filler");
			Assert::IsTrue(in.labels == reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x3000)), L"the link's P8 texture");
			Assert::AreEqual(4, in.gridW);
			Assert::AreEqual(3, in.gridH);
			Assert::AreEqual(2, in.picture[0]);
			Assert::AreEqual(1, in.picture[1]);
			Assert::AreEqual(64, in.picture[2]);
			Assert::AreEqual(48, in.picture[3]);
			Assert::AreEqual(0.5f, in.absThr);
			Assert::AreEqual(0.05f, in.relThr);
			Assert::AreEqual(static_cast<float>(s.Weight()), in.weight, L"the binding's blend weight");
			Assert::AreEqual(static_cast<int64_t>(0), s.Late());
		}

		TEST_METHOD(MissingRecordIsACountedFallback)
		{
			FillLink link;
			link.miss = CameraLink::OnTimeMiss::Stale;
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(1, in) == VpMotion::CameraFillOutcome::NoRecord);
			RequireEmpty(in, L"no fill inputs: the host runs no pass");
			Assert::AreEqual(static_cast<int64_t>(1), s.Late());
			Assert::IsTrue(s.LastMiss() == CameraLink::OnTimeMiss::Stale, L"the link's miss cause is kept for the status");
			Assert::AreEqual(0, link.labelReads, L"no record: P8 is not read");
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
			RequireEmpty(in, L"no P8: no fill inputs");
			Assert::AreEqual(static_cast<int64_t>(1), s.Late());
		}

		TEST_METHOD(AMissRightAfterAnAppliedPairLeavesNoFillInputs)
		{
			// The host reuses its input struct: a late pair after an applied one must not run a pass on the previous pair's labels.
			FillLink link;
			link.rec = Rec();
			CameraLink::CameraFillSource s([&] { return &link; }, true);
			VpMotion::CameraFillInput in;
			Assert::IsTrue(s.Prepare(10, in) == VpMotion::CameraFillOutcome::Applied);
			Assert::IsTrue(in.labels != nullptr);
			link.rec = nullptr;
			Assert::IsTrue(s.Prepare(11, in) == VpMotion::CameraFillOutcome::NoRecord);
			RequireEmpty(in, L"late after applied: nothing left from pair 10");
			link.rec = Rec();
			Assert::IsTrue(s.Prepare(12, in) == VpMotion::CameraFillOutcome::Applied);
			link.labels = false;
			Assert::IsTrue(s.Prepare(13, in) == VpMotion::CameraFillOutcome::NoLabels);
			RequireEmpty(in, L"no labels after applied: nothing left from pair 12");
			Assert::AreEqual(static_cast<int64_t>(2), s.Late(), L"each miss counted once");
			s.SetEnabled(false);
			link.labels = true;
			const int reads = link.reads;
			Assert::IsTrue(s.Prepare(14, in) == VpMotion::CameraFillOutcome::Off, L"switched off at run time");
			Assert::AreEqual(reads, link.reads, L"off again: no read");
			RequireEmpty(in, L"off: nothing");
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

		TEST_METHOD(FillShaderUsesTheMirrorsEdgeRuleOnUntrustedModelBlocksOnly)
		{
			// The GPU fill (DejudderWarp FillFromCamera) and the CPU mirror (FillerEdgeEntry::AnyPhaseInside) must state the same
			// rule: untrusted blocks only, the model vector (Step 2 codes Model / Blend) only, and BOTH back-projections p - v and
			// p + v inside the active picture (inclusive bounds, as InsidePicture). A one-sided or phase-sampled check would warp
			// new content in at the picture edge.
			const char* body = Dejudder::CameraFillBodyGlslForTest();
			Assert::IsNotNull(body);
			const std::string s(body);
			Assert::IsTrue(Contains(s, "if (f.z < 0.5)"), L"untrusted blocks only (trusted blocks keep the measured vector)");
			Assert::IsTrue(Contains(s, "camera_field_vector(b, false, f.xy, o)"), L"the shared accessor's field vector");
			Assert::IsTrue(Contains(s, "if (c == 1 || c == 2)"), L"Model / Blend only: Object / Unknown / Overlay untouched");
			Assert::IsTrue(Contains(s, "vec2 q0 = p - o;") && Contains(s, "vec2 q1 = p + o;"), L"both back-projections");
			Assert::IsTrue(Contains(s, "all(greaterThanEqual(q0, pic_min)) && all(lessThanEqual(q0, pic_max))"), L"p - v inside, inclusive");
			Assert::IsTrue(Contains(s, "all(greaterThanEqual(q1, pic_min)) && all(lessThanEqual(q1, pic_max))"), L"p + v inside, inclusive");
			Assert::IsTrue(Contains(s, "f = vec4(o, 1.0, 0.0);"), L"a filled block: the model vector, trust 1, error 0");
			Assert::IsTrue(Contains(s, "imageStore(dst, b, f);"), L"every block written (unfilled blocks copied through)");
			Assert::IsFalse(Contains(s, "phase"), L"no phase in the rule: the field is made before the phase is known");
		}
	};
}
