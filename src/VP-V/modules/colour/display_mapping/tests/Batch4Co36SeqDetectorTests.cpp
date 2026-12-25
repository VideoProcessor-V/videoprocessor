// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// New standalone test file — register in VideoProcessor-Test.vcxproj.items.props (NOT a Bill file).
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/colour/display_mapping/DvHostFidelity.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionMetadata.h>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvBatch4Tests
{
	TEST_CLASS(Batch4Co36SeqDetectorTests)
	{
	public:
		TEST_METHOD(LiveIngestionAndDirectDetectorTrackMetadataSequenceMismatchAndResetOnRelatch)
		{
			DvHostFidelity::FrameState st;
			DvHostFidelity::ColorMapSwitchState cm;
			DvFidelity::Switches swOff{}; // All switches OFF: CO-36 must still detect & surface mismatches!

			pl_frame dvImage{};
			dvImage.repr.sys = PL_COLOR_SYSTEM_DOLBYVISION;
			VpvDolbyVisionMetadata dm{};
			dm.valid = true;

			// 1. Live ingestion negative control: exact match via PrepareDvFidelityFrame yields 0 mismatches and empty status.
			DvHostFidelity::FrameInputs inMatch{};
			inMatch.dm = &dm;
			inMatch.switches = swOff;
			inMatch.isFreshFrame = true;
			inMatch.sourceSequence = 41;
			inMatch.hasMetadataSequence = true;
			inMatch.metadataSequence = 41;
			DvHostFidelity::PrepareDvFidelityFrame(st, dvImage, inMatch);
			Assert::IsTrue(st.hasLastMetadataSequence);
			Assert::AreEqual(41ull, st.lastMetadataSequence);
			Assert::AreEqual<int64_t>(0, st.lastMetadataSeqDelta);
			Assert::AreEqual(0ull, st.metadataSeqMismatchCount);
			Assert::AreEqual(std::string(), DvHostFidelity::StatusText(swOff, st, cm),
				L"Negative control: matched metadata sequence keeps StatusText silent when switches are off");

			// 2. Live ingestion +1 frame-off mismatch via PrepareDvFidelityFrame.
			DvHostFidelity::FrameInputs inPlusOne = inMatch;
			inPlusOne.sourceSequence = 42;
			inPlusOne.metadataSequence = 43;
			DvHostFidelity::PrepareDvFidelityFrame(st, dvImage, inPlusOne);
			Assert::AreEqual<int64_t>(1, st.lastMetadataSeqDelta);
			Assert::AreEqual(1ull, st.metadataSeqMismatchCount);

			// 3. Live ingestion -1 frame-off lag detected automatically when fresh frame reuses previous DM (hasMetadataSequence=false).
			VpvDolbyVisionMetadata reusedDm = dm;
			reusedDm.reusedPreviousDm = true;
			DvHostFidelity::FrameInputs inReused{};
			inReused.dm = &reusedDm;
			inReused.switches = swOff;
			inReused.isFreshFrame = true;
			inReused.sourceSequence = 44; // lastMetadataSequence was 43 -> inferred delta = -1
			inReused.hasMetadataSequence = false;
			DvHostFidelity::PrepareDvFidelityFrame(st, dvImage, inReused);
			Assert::AreEqual<int64_t>(-1, st.lastMetadataSeqDelta);
			Assert::AreEqual(2ull, st.metadataSeqMismatchCount);

			// Visible in StatusText even with switches off, AND with switches on.
			const std::string statusOff = DvHostFidelity::StatusText(swOff, st, cm);
			Assert::IsTrue(statusOff.find("metadata seq mismatch 2") != std::string::npos,
				L"CO-36: metadata sequence mismatch must be visible in StatusText even when switches are off");
			DvFidelity::Switches swOn{};
			swOn.l1Authority = true;
			const std::string statusOn = DvHostFidelity::StatusText(swOn, st, cm);
			Assert::IsTrue(statusOn.find("metadata seq mismatch 2") != std::string::npos,
				L"CO-36: metadata sequence mismatch must be visible in StatusText when switches are on");

			// 4. Relatch must clear all CO-36 sequence mismatch state cleanly.
			DvHostFidelity::OnDvResyncRelatch(st, cm, nullptr, nullptr);
			Assert::IsFalse(st.hasLastMetadataSequence);
			Assert::AreEqual(0ull, st.lastMetadataSequence);
			Assert::AreEqual<int64_t>(0, st.lastMetadataSeqDelta);
			Assert::AreEqual(0ull, st.metadataSeqMismatchCount);
			Assert::AreEqual(std::string(), DvHostFidelity::StatusText(swOff, st, cm));
		}
	};
}
