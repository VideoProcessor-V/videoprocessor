// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face, SW-FACESID FS-5 (audit-face-sid row 5; contract pinned by the integrator 2026-12-05):
// face_detect on with no frame ever offered used to stay silent: Producer::Lookup answered "pending" for every seq while nothing
// had been offered, so a reader waited forever and no Fallbacks line showed. Now the asked frame is the unit (readers ask once per
// rendered frame): on a producer that has NEVER been offered, Lookup of the first kNoOfferFrames - 1 DISTINCT seqs stays pending,
// the kNoOfferFrames-th distinct seq is answered with the definite Absence::NoSource ("no source luma"), repeated Lookups of one
// seq count once, one Offer releases the no-source answer, and Reset() clears the count. kNoOfferFrames == kRingFrames (16).
//
// Every test runs the production Producer (non-threaded: Offer processes synchronously) with a detector injected through the
// Producer's detector factory that opens and runs on the CPU without ONNX Runtime (no model, no GPU).
// Fails on base because: FaceMask::kNoOfferFrames does not exist (compile), and base Lookup stays pending for every seq of a
// never-offered producer (the "N-th distinct seq answers NoSource" assertions). Negative controls: N - 1 distinct seqs, and N
// (or 2N) lookups of ONE seq, engage nothing.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/source_analysis/face/FaceMaskFill.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>

#include <memory>
#include <string>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		std::wstring NoOfferWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// A detector that opens at once and finds no face (a valid run): the producer's own logic is under test, not the network.
		class NoFaceDetector final : public FaceMask::DetectorInterface
		{
		public:
			bool Open(const FaceMask::DetectorConfig&) override
			{
				open_ = true;
				return true;
			}
			bool IsOpen() const override { return open_; }
			FaceMask::Absence State() const override { return FaceMask::Absence::None; }
			std::string LastError() const override { return std::string(); }
			std::string DeviceName() const override { return "injected"; }
			bool Detect(const FaceMask::ModelInput&, int, int, std::vector<FaceMask::Box>& faces, bool* truncated) override
			{
				faces.clear();
				if (truncated)
					*truncated = false;
				return true;
			}
			void RequestTerminate() override {}

		private:
			bool open_ = false;
		};

		FaceMask::DetectorConfig NoOfferConfig()
		{
			FaceMask::DetectorConfig c;
			c.backend = FaceMask::Backend::Cpu;
			c.maxModelWidth = 640;
			return c;
		}

		std::unique_ptr<FaceMask::Producer> MakeUnthreaded()
		{
			FaceMask::DetectorFactory factory = []() { return std::unique_ptr<FaceMask::DetectorInterface>(new NoFaceDetector()); };
			return std::unique_ptr<FaceMask::Producer>(new FaceMask::Producer(NoOfferConfig(), false, factory));
		}

		std::shared_ptr<FaceMask::Producer> MakeUnthreadedShared()
		{
			FaceMask::DetectorFactory factory = []() { return std::unique_ptr<FaceMask::DetectorInterface>(new NoFaceDetector()); };
			return std::make_shared<FaceMask::Producer>(NoOfferConfig(), false, factory);
		}

		bool Pending(const FaceMask::Producer& p, uint64_t seq)
		{
			FaceMask::Producer::Result r;
			return !p.Lookup(seq, r);
		}

		bool Engaged(const FaceMask::Producer& p)
		{
			return FaceMask::StatusDecision(true, &p, true, false).engaged;
		}

		const uint64_t kN = uint64_t(FaceMask::kNoOfferFrames);
	}

	TEST_CLASS(FaceMaskNoOfferTests)
	{
	public:
		// The pinned value: the no-offer threshold is the result ring's depth (16 asked frames).
		TEST_METHOD(FS5_NoOfferThresholdIsTheResultRingDepth)
		{
			Assert::AreEqual(size_t(FaceMask::kRingFrames), size_t(FaceMask::kNoOfferFrames), L"kNoOfferFrames == kRingFrames");
			Assert::AreEqual(size_t(16), size_t(FaceMask::kNoOfferFrames), L"the 16-entry result ring");
		}

		// N - 1 distinct asked seqs stay pending (negative control); the N-th is the definite NoSource absence.
		TEST_METHOD(FS5_NeverOfferedLookupIsPendingForNMinusOneDistinctSeqsThenNoSource)
		{
			const std::unique_ptr<FaceMask::Producer> p = MakeUnthreaded();
			for (uint64_t seq = 1; seq < kN; ++seq)
				Assert::IsTrue(Pending(*p, seq), (L"distinct asked frame " + std::to_wstring(seq) + L" of N - 1 stays pending").c_str());
			Assert::IsFalse(Engaged(*p), L"N - 1 asked frames engage nothing");
			FaceMask::Producer::Result r;
			Assert::IsTrue(p->Lookup(kN, r), L"the N-th distinct asked frame gets a definite answer");
			Assert::IsTrue(r.absence == FaceMask::Absence::NoSource, L"the answer is Absence::NoSource");
			Assert::AreEqual(std::string("no source luma"), std::string(FaceMask::Token(r.absence)), L"read as 'no source luma'");
		}

		// Repeated lookups of ONE seq count once: N and 2N lookups of seq 1 stay pending (negative control); the count then
		// continues over distinct seqs only, so seq N (the N-th distinct) is the first no-source answer.
		TEST_METHOD(FS5_RepeatedLookupsOfOneSeqCountOnce)
		{
			const std::unique_ptr<FaceMask::Producer> p = MakeUnthreaded();
			for (uint64_t i = 0; i < 2 * kN; ++i)
				Assert::IsTrue(Pending(*p, 1), L"the same asked frame repeated stays pending");
			Assert::IsFalse(Engaged(*p), L"one asked frame, however often, engages nothing");
			for (uint64_t seq = 2; seq < kN; ++seq)
				Assert::IsTrue(Pending(*p, seq), L"distinct asked frames 2 .. N - 1 stay pending");
			FaceMask::Producer::Result r;
			Assert::IsTrue(p->Lookup(kN, r) && r.absence == FaceMask::Absence::NoSource, L"the N-th DISTINCT asked frame is NoSource");
		}

		// The reader path (owner fill through the skeleton memo): pending (ReadbackPending, nothing engaged, no status text) for
		// N - 1 frames; at the N-th the fill declines visibly and the Fallbacks decision / status line read "no source luma".
		TEST_METHOD(FS5_OwnerFillReaderEngagesNoSourceLumaAtTheNthAskedFrame)
		{
			using namespace VpSkeleton;
			const std::shared_ptr<FaceMask::Producer> p = MakeUnthreadedShared();
			SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(p)) ==
				SkeletonMemo::Registration::Registered, L"fixture: the owner fill is registered");
			for (uint64_t seq = 1; seq < kN; ++seq)
			{
				const AcquireResult a = memo.Acquire(kFaceMask, seq, AcquireForm::Cpu);
				Assert::IsTrue(a.cause == AcquireCause::ReadbackPending, L"before the N-th asked frame the reader is told pending");
			}
			Assert::IsFalse(Engaged(*p), L"N - 1 asked frames: product.face_mask is not engaged");
			Assert::IsTrue(FaceMask::StatusLine(true, p.get()).find("no source luma") == std::string::npos, L"and the status line is quiet");

			const AcquireResult nth = memo.Acquire(kFaceMask, kN, AcquireForm::Cpu);
			Assert::IsFalse(nth.Ok());
			Assert::IsTrue(nth.cause == AcquireCause::OwnerDeclined, L"the N-th asked frame is declined, not pending");
			Assert::IsTrue(memo.LastCause(kFaceMask).find("Faces: not detected (no source luma)") != std::string::npos,
				NoOfferWide(memo.LastCause(kFaceMask)).c_str());
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, p.get(), true, false);
			Assert::IsTrue(d.engaged, L"product.face_mask is engaged");
			Assert::IsTrue(d.reason.find("Faces: not detected (no source luma)") != std::string::npos, NoOfferWide(d.reason).c_str());
			const std::string line = FaceMask::StatusLine(true, p.get());
			Assert::IsTrue(line.find("no source luma") != std::string::npos, NoOfferWide(line).c_str());
		}

		// One Offer releases the no-source answer: the offered frame's result is found again, the reader is served, and the
		// Fallbacks decision is released.
		TEST_METHOD(FS5_OneOfferReleasesTheNoSourceAnswer)
		{
			using namespace VpSkeleton;
			const std::shared_ptr<FaceMask::Producer> p = MakeUnthreadedShared();
			SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(p)) ==
				SkeletonMemo::Registration::Registered, L"fixture: the owner fill is registered");
			for (uint64_t seq = 1; seq <= kN; ++seq)
				memo.Acquire(kFaceMask, seq, AcquireForm::Cpu);
			Assert::IsTrue(Engaged(*p), L"fixture: engaged on 'no source luma' after N asked frames");

			const uint64_t offered = kN + 1;
			const FaceFixture::Plane plane = FaceFixture::UniformPlane(1920, 1080, 502u);
			p->Offer(plane.View(offered));
			FaceMask::Producer::Result r;
			Assert::IsTrue(p->Lookup(offered, r), L"the offered frame has a result");
			Assert::IsTrue(r.absence == FaceMask::Absence::None, L"and it is the product, not the no-source answer");
			const AcquireResult served = memo.Acquire(kFaceMask, offered, AcquireForm::Cpu);
			Assert::IsTrue(served.Ok(), NoOfferWide(memo.LastCause(kFaceMask)).c_str());
			Assert::IsTrue(Pending(*p, offered + 1), L"a frame after the offered one is pending again (not reached yet), not NoSource");
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, p.get(), true, false);
			Assert::IsFalse(d.engaged, NoOfferWide(d.reason).c_str());
			Assert::IsTrue(FaceMask::StatusLine(true, p.get()).find("no source luma") == std::string::npos, L"the status line is quiet again");
		}

		// Reset() clears the count: N - 1 distinct asked frames, Reset, then N - 1 more stay pending (without the clear the first of
		// them would have been the N-th); one more is the N-th since the reset and answers NoSource.
		TEST_METHOD(FS5_ResetClearsTheAskedFrameCount)
		{
			const std::unique_ptr<FaceMask::Producer> p = MakeUnthreaded();
			uint64_t seq = 1;
			for (uint64_t i = 1; i < kN; ++i, ++seq)
				Assert::IsTrue(Pending(*p, seq), L"before Reset: N - 1 distinct asked frames stay pending");
			p->Reset();
			for (uint64_t i = 1; i < kN; ++i, ++seq)
				Assert::IsTrue(Pending(*p, seq), L"after Reset: the count starts again, N - 1 more stay pending");
			Assert::IsFalse(Engaged(*p), L"nothing engaged after Reset and N - 1 asked frames");
			FaceMask::Producer::Result r;
			Assert::IsTrue(p->Lookup(seq, r) && r.absence == FaceMask::Absence::NoSource, L"the N-th since Reset is NoSource");
		}
	};
}
