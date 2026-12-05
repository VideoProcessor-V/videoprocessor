// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Item 16: the Dolby Vision metadata reader of the central Indicator (DvResyncReader.h), driven through the real
// Indicator and observed through the reader's own hooks (Reader::SetHooks), its counters and Take().
//
// PKG-INA1 (2026-12-05): the test-only MetadataHolder adapter, its Mode enum and the dv_metadata_lost builder are
// retired (no production caller; test sweep area 1 L1: those tests passed on a stub). The tests that only drove the
// adapter are gone; their production coverage is DvHostStageTests' DvBlackPictureRowTests (the black-picture row, on
// the real formatter + DvTunnelMetadataExtension chain), the GPU harness DM-loss check, and DvFidelityTier2Tests NEW-01
// (the FULL drop of the formatter's DM at a new queue generation). Assumed signatures (unchanged at c9a7edae8):
//   void Reader::SetHooks(Hook onRelatch, Hook onHold);  Hook = std::function<void(const Reader::Act&)>
//   void Reader::RegisterOn(const std::shared_ptr<VpIndicator::Indicator>&);  Reader::Pending Reader::Take();
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/Indicator.h>
#include <VP-V/core/ResyncCause.h>
#include <VP-V/modules/input/signal/DvResyncReader.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpDvResync;
using VpResync::Cause;

namespace Tests
{
	namespace DvResync
	{
		inline std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		// The real Indicator and Reader; the host's hooks record every act they are handed.
		struct Rig
		{
			std::shared_ptr<VpIndicator::Indicator> ind;
			Reader reader;
			std::vector<Reader::Act> relatches;
			std::vector<Reader::Act> holds;
			uint64_t next = 1;

			Rig()
			{
				ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
				reader.SetHooks([this](const Reader::Act& a) { relatches.push_back(a); },
					[this](const Reader::Act& a) { holds.push_back(a); });
				reader.RegisterOn(ind);
			}
			Rig(const Rig&) = delete;
			Rig& operator=(const Rig&) = delete;

			// Seals the next frame: the reader acts inside, before that frame's picture.
			void Frame() { ind->SealAndObserve(next++); }
			void Run(unsigned frames)
			{
				for (unsigned i = 0; i < frames; ++i)
					Frame();
			}
		};
	}

	TEST_CLASS(DvResyncReaderTests)
	{
	public:
		TEST_METHOD(SpecReadsFullContinuityAndOutputSettings)
		{
			const ReaderSpec& s = Spec();
			Assert::AreEqual<std::string>("dv-metadata", s.name);
			const VpIndicator::CounterMask want = VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity) |
				VpIndicator::Bit(VpIndicator::kSettingsOutput);
			Assert::AreEqual<uint32_t>(want, s.reads);
			Assert::IsTrue(s.policies[VpIndicator::kFull] == VpIndicator::Policy::Relatch);
			Assert::IsTrue(s.policies[VpIndicator::kContinuity] == VpIndicator::Policy::Hold);
			Assert::IsTrue(s.policies[VpIndicator::kSettingsOutput] == VpIndicator::Policy::Relatch);
			Assert::IsTrue(s.policies[VpIndicator::kTiming] == VpIndicator::Policy::Ignore);
			DvResync::Rig r;
			Assert::IsTrue(r.reader.ReaderId() >= 0);
			Assert::AreEqual<std::string>("dv-metadata", r.ind->ReaderName(r.reader.ReaderId()));
		}

		// Every FULL cause reaches the host as one Relatch act at its carrying frame (was: the adapter's drop).
		TEST_METHOD(EveryFullCauseRelatchesThroughTheHostHook)
		{
			const Cause causes[] = { Cause::InPlaceSourceChange, Cause::RendererReset, Cause::LiveQueueReset, Cause::FileDiscontinuity,
				Cause::QueueGenerationOther, Cause::SourceFormatChanged, Cause::CounterBackwards, Cause::TimestampBreakLarge,
				Cause::StartAfterSourceChange, Cause::CalibrationStart, Cause::CalibrationEnd };
			for (Cause c : causes)
			{
				const std::wstring name = DvResync::W(VpResync::Token(c));
				DvResync::Rig r;
				r.Run(4);   // seq 1..4
				Assert::AreEqual<size_t>(0, r.relatches.size(), (L"the latching first observe does not act: " + name).c_str());
				r.ind->Advance(VpIndicator::kFull, c, 5);
				r.Frame();   // seq 5: the reader acts here, before the picture
				Assert::AreEqual<size_t>(1, r.relatches.size(), name.c_str());
				Assert::AreEqual<uint64_t>(5, r.relatches[0].seq, name.c_str());
				Assert::IsTrue(r.relatches[0].action == Reader::Action::Relatch, name.c_str());
				Assert::IsTrue((r.relatches[0].counters & VpIndicator::Bit(VpIndicator::kFull)) != 0, name.c_str());
				Assert::AreEqual<size_t>(0, r.holds.size(), name.c_str());
				r.Run(3);
				Assert::AreEqual<size_t>(1, r.relatches.size(), (L"quiet frames do not act: " + name).c_str());
			}
		}

		TEST_METHOD(MinorKeepsTheMetadata)
		{
			const Cause causes[] = { Cause::MissedFrames, Cause::TimestampBreak, Cause::StaleDelivery, Cause::OverflowDrop,
				Cause::GapOther, Cause::DriftDrop, Cause::PulldownRephase };
			for (Cause c : causes)
			{
				const std::wstring name = DvResync::W(VpResync::Token(c));
				DvResync::Rig r;
				r.Run(4);
				r.ind->Advance(VpIndicator::kContinuity, c, 5, 2);
				r.ind->SealAndObserve(5);
				Assert::AreEqual<uint64_t>(1, r.reader.Holds(), name.c_str());
				Assert::AreEqual<uint64_t>(0, r.reader.Relatches());
				Assert::AreEqual<size_t>(1, r.holds.size(), (L"MINOR reaches the host as a Hold: " + name).c_str());
				Assert::AreEqual<uint64_t>(5, r.holds[0].seq);
				Assert::IsTrue(r.holds[0].action == Reader::Action::Hold);
				Assert::AreEqual<size_t>(0, r.relatches.size(), (L"MINOR never relatches: " + name).c_str());
			}
		}

		TEST_METHOD(TimingAndUnrelatedCountersAreIgnored)
		{
			DvResync::Rig r;
			r.Run(3);
			r.ind->Advance(VpIndicator::kTiming, Cause::RateStep, 4);
			r.ind->Advance(VpIndicator::kRebaseH, Cause::RebaseDecision, 4);
			r.ind->Advance(VpIndicator::kGraph, Cause::GraphRebuild, 4);
			r.ind->Advance(VpIndicator::kSettingsMotion, Cause::SettingsApply, 4);
			r.ind->Advance(VpIndicator::kSettingsAnalysis, Cause::SettingsApply, 4);
			r.Run(3);
			Assert::AreEqual<uint64_t>(0, r.reader.Relatches());
			Assert::AreEqual<uint64_t>(0, r.reader.Holds());
			Assert::AreEqual<uint64_t>(1, r.reader.Calls(), L"only the latching first call");
			Assert::IsTrue(r.relatches.empty() && r.holds.empty(), L"no act reached the host");
			// Negative control on the same rig: a counter the reader reads does act.
			r.ind->Advance(VpIndicator::kFull, Cause::RendererReset, r.next);
			r.Frame();
			Assert::AreEqual<size_t>(1, r.relatches.size(), L"a FULL after the ignored counters acts");
		}

		TEST_METHOD(OutputSettingsRelatch)
		{
			DvResync::Rig r;
			r.Run(4);
			r.ind->Advance(VpIndicator::kSettingsOutput, Cause::SettingsApply, 5);
			r.Frame();
			Assert::AreEqual<uint64_t>(1, r.reader.Relatches());
			Assert::AreEqual<size_t>(1, r.relatches.size());
			Assert::AreEqual<uint64_t>(5, r.relatches[0].seq);
			Assert::IsTrue((r.relatches[0].counters & VpIndicator::Bit(VpIndicator::kSettingsOutput)) != 0);
			Assert::IsTrue((r.relatches[0].counters & VpIndicator::Bit(VpIndicator::kFull)) == 0, L"not a FULL");
		}

		TEST_METHOD(ActsExactlyOncePerCarryingFrame)
		{
			DvResync::Rig r;
			r.Run(4);
			// A storm: three FULL events and a MINOR at the same frame act once, as a relatch.
			r.ind->Advance(VpIndicator::kFull, Cause::LiveQueueReset, 5);
			r.ind->Advance(VpIndicator::kFull, Cause::RendererReset, 5);
			r.ind->Advance(VpIndicator::kFull, Cause::InPlaceSourceChange, 5);
			r.ind->Advance(VpIndicator::kContinuity, Cause::MissedFrames, 5);
			r.Frame();
			Assert::AreEqual<uint64_t>(1, r.reader.Relatches());
			Assert::AreEqual<uint64_t>(0, r.reader.Holds(), L"the relatch covers the continuity change");
			Assert::AreEqual<size_t>(1, r.relatches.size(), L"one hook call for the storm");
			Assert::AreEqual<size_t>(0, r.holds.size());
			const Reader::Pending p = r.reader.Take();
			Assert::IsTrue(p.relatch && !p.hold);
			Assert::AreEqual<uint32_t>(1, p.relatches);
			Assert::AreEqual<uint64_t>(5, p.seq);
			const Reader::Pending again = r.reader.Take();
			Assert::IsFalse(again.relatch || again.hold, L"Take clears");
			r.Run(2);
			Assert::AreEqual<uint64_t>(1, r.reader.Relatches(), L"quiet frames do not act");
			r.ind->Advance(VpIndicator::kFull, Cause::FileDiscontinuity, 8);
			r.Frame();
			Assert::AreEqual<uint64_t>(2, r.reader.Relatches(), L"the next carrying frame acts once more");
			Assert::AreEqual<size_t>(2, r.relatches.size());
			Assert::AreEqual<uint64_t>(8, r.relatches[1].seq);
			Assert::AreEqual<uint64_t>(0, r.reader.Duplicates());
		}

		TEST_METHOD(ANewEraDoesNotApplyASpuriousFull)
		{
			DvResync::Rig r;
			r.Run(3);
			r.ind->Advance(VpIndicator::kFull, Cause::RendererReset, 4);
			r.Frame();
			Assert::AreEqual<uint64_t>(1, r.reader.Relatches());
			r.reader.Take();

			// A new Indicator (Shadow::Configure): its history already holds FULL events, but the reader
			// latches at its first observe and acts only on what changes AT that frame.
			auto era2 = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			era2->Advance(VpIndicator::kFull, Cause::Start, 0);
			era2->Advance(VpIndicator::kFull, Cause::StartAfterSourceChange, 0);
			era2->Advance(VpIndicator::kContinuity, Cause::GapOther, 0);
			r.reader.RegisterOn(era2);
			r.reader.RegisterOn(era2);   // a no-op for the Indicator already registered
			Assert::AreEqual<uint32_t>(2, r.reader.Eras());
			era2->SealAndObserve(100);
			Assert::AreEqual<uint64_t>(1, r.reader.Relatches(), L"no spurious FULL on the new era");
			Assert::AreEqual<uint64_t>(0, r.reader.Holds());
			Assert::IsFalse(r.reader.Peek().relatch);
			Assert::AreEqual<size_t>(1, r.relatches.size(), L"the host hook was not called by the latch");
			Assert::AreEqual<size_t>(0, r.holds.size());
			// but a real change on the new era acts
			era2->Advance(VpIndicator::kFull, Cause::InPlaceSourceChange, 102);
			era2->SealAndObserve(101);
			Assert::AreEqual<uint64_t>(1, r.reader.Relatches());
			era2->SealAndObserve(102);
			Assert::AreEqual<uint64_t>(2, r.reader.Relatches());
			Assert::AreEqual<size_t>(2, r.relatches.size());
			Assert::AreEqual<uint64_t>(102, r.relatches[1].seq);
		}

		// Audit 2 SHOULD: a relatch owed from the old era is still owed after a new era registers.
		TEST_METHOD(ReRegistrationKeepsPendingFlags)
		{
			DvResync::Rig r;
			r.Run(3);
			r.ind->Advance(VpIndicator::kFull, Cause::RendererReset, 4);
			r.Frame();
			Assert::IsTrue(r.reader.Peek().relatch);
			auto era2 = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			r.reader.RegisterOn(era2);
			Assert::IsTrue(r.reader.Peek().relatch, L"kept across the era");
			const VpDvResync::Reader::Pending p = r.reader.Take();
			Assert::IsTrue(p.relatch && p.seq == 4);
			Assert::IsFalse(r.reader.Peek().relatch, L"Take clears it");
		}

		// The host moves tunnel -> lldv -> hdr10 -> sdr -> lldv: each switch is a FULL (SourceFormatChanged) and reaches
		// the host hook once at its carrying frame; the frames between switches never act, however long they last.
		TEST_METHOD(DvSwitchSequenceThroughTheHostHooks)
		{
			DvResync::Rig r;
			r.Run(3);
			for (size_t i = 1; i <= 4; ++i)
			{
				const uint64_t seq = r.next;
				r.ind->Advance(VpIndicator::kFull, Cause::SourceFormatChanged, seq);
				r.Frame();
				Assert::AreEqual<size_t>(i, r.relatches.size(), L"one relatch per switch");
				Assert::AreEqual<uint64_t>(seq, r.relatches.back().seq, L"at the switch's carrying frame");
				r.Run(i == 3 ? 200 : 2);   // hdr10 / sdr without metadata: no act
				Assert::AreEqual<size_t>(i, r.relatches.size(), L"no act between switches");
			}
			Assert::AreEqual<size_t>(0, r.holds.size());
			Assert::AreEqual<uint64_t>(4, r.reader.Relatches());
			Assert::AreEqual<uint64_t>(0, r.reader.Duplicates());
		}

		TEST_METHOD(GenericHooksActObserverAndRefusedRegistration)
		{
			DvResync::Rig r;   // the rig's hooks, then replaced with a plain recorder
			std::vector<std::pair<Reader::Action, uint64_t>> got;
			std::vector<std::pair<std::string, uint64_t>> acks;
			r.reader.SetHooks([&](const Reader::Act& a) { got.emplace_back(a.action, a.seq); },
				[&](const Reader::Act& a) { got.emplace_back(a.action, a.seq); });
			r.reader.SetActObserver([&](const char* name, uint64_t seq) { acks.emplace_back(name, seq); });
			r.Run(3);
			r.ind->Advance(VpIndicator::kContinuity, Cause::MissedFrames, 4);
			r.ind->Advance(VpIndicator::kFull, Cause::RendererReset, 6);
			r.Run(4);
			Assert::AreEqual<size_t>(2, got.size());
			Assert::IsTrue(got[0].first == Reader::Action::Hold && got[0].second == 4);
			Assert::IsTrue(got[1].first == Reader::Action::Relatch && got[1].second == 6);
			Assert::AreEqual<size_t>(2, acks.size());
			Assert::AreEqual<std::string>("dv-metadata", acks[0].first);
			Assert::AreEqual<uint64_t>(6, acks[1].second);
			Assert::IsTrue(r.relatches.empty() && r.holds.empty(), L"the replaced hooks are no longer called");

			// an Indicator that has already observed refuses the registration: said, never silent
			auto late = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			late->SealAndObserve(1);
			Reader refused;
			refused.RegisterOn(late);
			Assert::AreEqual<int>(-1, refused.ReaderId());
			Assert::IsTrue(refused.StatusText().find("NOT registered") != std::string::npos);
			Assert::IsTrue(Reader().StatusText().find("not registered") != std::string::npos);
		}
	};
}
