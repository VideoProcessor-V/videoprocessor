// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include "pch.h"
#include "CppUnitTest.h"

// Camera consumers, lane A (T16, T24, T32): the sigma-delta (dither vectors) camera ask the renderer's DitherVectorSourceHost.inl
// makes through VpRepair::PrepareDitherCamera / DitherCameraAsk::NoteRun (the .inl calls exactly these two). CPU only, fake directory
// and consumer: no camera consumer or Off / NoRecord / NoLabels = today's call (input null); Applied = labels for B with the
// pair-start check A; an Applied ask whose pass did not apply the labels is counted failed exactly once (never silent).
#include <VP-V/modules/repair/CameraConsumerInterface.h>
#include <VP-V/modules/repair/CameraDitherPrepare.h>

#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct DitherFakeConsumer : VpRepair::ICameraConsumer
		{
			int prepares = 0;
			int failed = 0;
			VpRepair::CameraConsumerKind lastKind = VpRepair::CameraConsumerKind::GrainMap;
			uint64_t lastSeq = 0, lastPairFrom = 0;
			VpRepair::CameraConsumerKind failedKind = VpRepair::CameraConsumerKind::GrainMap;
			VpRepair::CameraConsumerOutcome answer = VpRepair::CameraConsumerOutcome::Applied;
			VpRepair::CameraConsumerInput fill;
			VpRepair::CameraConsumerOutcome Prepare(VpRepair::CameraConsumerKind kind, uint64_t seq, VpRepair::CameraConsumerInput& out,
				uint64_t pairFrom = 0) override
			{
				++prepares;
				lastKind = kind; lastSeq = seq; lastPairFrom = pairFrom;
				out = (answer == VpRepair::CameraConsumerOutcome::Applied) ? fill : VpRepair::CameraConsumerInput();
				return answer;
			}
			void NotePassFailed(VpRepair::CameraConsumerKind kind) override { ++failed; failedKind = kind; }
		};

		struct DitherFakeDirectory : VpRepair::ICameraConsumerDirectory
		{
			DitherFakeConsumer consumer;
			bool hasConsumer = true;
			int asks = 0;
			const void* lastHost = nullptr;
			VpRepair::ICameraConsumer* ConsumersFor(const void* host) override
			{
				++asks;
				lastHost = host;
				return hasConsumer ? &consumer : nullptr;
			}
		};

		VpRepair::CameraConsumerInput DitherLabels()
		{
			VpRepair::CameraConsumerInput in;
			in.labels = reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2340));
			in.gridW = 120; in.gridH = 68;
			in.weight = 0.25f; in.prefer = 0;
			in.absThr = 0.5f; in.relThr = 0.0625f;
			return in;
		}
	}

	TEST_CLASS(DitherCameraHostTests)
	{
	public:
		TEST_METHOD(NoDirectoryIsTodaysCallWithNoInputAndNoCount)
		{
			VpRepair::CameraConsumerInput out;
			const VpRepair::DitherCameraAsk ask = VpRepair::PrepareDitherCamera(nullptr, this, 10, 11, out);
			Assert::IsTrue(ask.consumer == nullptr);
			Assert::IsTrue(ask.input == nullptr);
			ask.NoteRun(false);   // nothing was asked: nothing to count (no crash either)
		}

		TEST_METHOD(DirectoryWithoutAConsumerForTheHostIsTodaysCall)
		{
			DitherFakeDirectory dir;
			dir.hasConsumer = false;
			VpRepair::CameraConsumerInput out;
			const VpRepair::DitherCameraAsk ask = VpRepair::PrepareDitherCamera(&dir, this, 10, 11, out);
			Assert::AreEqual(1, dir.asks);
			Assert::IsTrue(dir.lastHost == static_cast<const void*>(this), L"the consumer is the one of THIS renderer");
			Assert::IsTrue(ask.consumer == nullptr);
			Assert::IsTrue(ask.input == nullptr);
			Assert::AreEqual(0, dir.consumer.prepares);
		}

		TEST_METHOD(OffNoRecordAndNoLabelsLeaveTheInputNullAndNeverFailThePass)
		{
			const VpRepair::CameraConsumerOutcome outcomes[] = { VpRepair::CameraConsumerOutcome::Off, VpRepair::CameraConsumerOutcome::NoRecord,
				VpRepair::CameraConsumerOutcome::NoLabels };
			for (VpRepair::CameraConsumerOutcome o : outcomes)
			{
				DitherFakeDirectory dir;
				dir.consumer.answer = o;
				dir.consumer.fill = DitherLabels();   // must not leak through a non-Applied answer
				VpRepair::CameraConsumerInput out;
				const VpRepair::DitherCameraAsk ask = VpRepair::PrepareDitherCamera(&dir, this, 10, 11, out);
				Assert::AreEqual(1, dir.consumer.prepares);
				Assert::IsTrue(ask.consumer == &dir.consumer, L"the consumer was asked (its late counting is the source's)");
				Assert::IsTrue(ask.input == nullptr, L"today's call: no labels");
				Assert::IsTrue(out.labels == nullptr);
				ask.NoteRun(false);
				Assert::AreEqual(0, dir.consumer.failed, L"no labels were given, so no pass failed the camera");
			}
		}

		TEST_METHOD(AppliedHandsTheLabelsOfBWithThePairStartAndAsksOncePerCall)
		{
			DitherFakeDirectory dir;
			dir.consumer.fill = DitherLabels();
			VpRepair::CameraConsumerInput out;
			const VpRepair::DitherCameraAsk ask = VpRepair::PrepareDitherCamera(&dir, this, 40, 41, out);
			Assert::AreEqual(1, dir.consumer.prepares);
			Assert::IsTrue(dir.consumer.lastKind == VpRepair::CameraConsumerKind::DitherVectors);
			Assert::AreEqual(uint64_t(41), dir.consumer.lastSeq, L"the labels are P8 of B, the field's end frame");
			Assert::AreEqual(uint64_t(40), dir.consumer.lastPairFrom, L"the pair-start check is A (audit S5)");
			Assert::IsTrue(ask.input == &out, L"the ask's input points at the caller's storage");
			Assert::IsTrue(out.labels == dir.consumer.fill.labels);
			Assert::AreEqual(120, out.gridW);
			Assert::AreEqual(68, out.gridH);
			Assert::AreEqual(0.25f, out.weight);
			Assert::AreEqual(0.5f, out.absThr);
			Assert::AreEqual(0.0625f, out.relThr);
		}

		TEST_METHOD(AppliedThenAPassThatDidNotApplyIsCountedFailedExactlyOnce)
		{
			// T24: the early Run return ("no motion field") leaves CameraApplied false after an Applied Prepare.
			DitherFakeDirectory dir;
			dir.consumer.fill = DitherLabels();
			VpRepair::CameraConsumerInput out;
			const VpRepair::DitherCameraAsk ask = VpRepair::PrepareDitherCamera(&dir, this, 40, 41, out);
			ask.NoteRun(false);
			Assert::AreEqual(1, dir.consumer.failed);
			Assert::IsTrue(dir.consumer.failedKind == VpRepair::CameraConsumerKind::DitherVectors);
		}

		TEST_METHOD(AppliedThenAPassThatAppliedIsNotCounted)
		{
			DitherFakeDirectory dir;
			dir.consumer.fill = DitherLabels();
			VpRepair::CameraConsumerInput out;
			const VpRepair::DitherCameraAsk ask = VpRepair::PrepareDitherCamera(&dir, this, 40, 41, out);
			ask.NoteRun(true);
			Assert::AreEqual(0, dir.consumer.failed);
		}

		TEST_METHOD(EachFrameAsksAgainWithItsOwnPair)
		{
			DitherFakeDirectory dir;
			dir.consumer.fill = DitherLabels();
			VpRepair::CameraConsumerInput out;
			VpRepair::PrepareDitherCamera(&dir, this, 40, 41, out);
			VpRepair::PrepareDitherCamera(&dir, this, 41, 42, out);
			Assert::AreEqual(2, dir.consumer.prepares);
			Assert::AreEqual(uint64_t(42), dir.consumer.lastSeq);
			Assert::AreEqual(uint64_t(41), dir.consumer.lastPairFrom);
		}
	};
}
