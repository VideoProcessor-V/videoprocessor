// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP3-FBCOV (fp3-fbcov-spec.md tests F1-F3): the P15 frame-role lead reduction is VISIBLE (no silent fallback, ADR-0001).
//   F1  the detector counts every record it emits with fewer frames ahead than its lead (DetectorCounters::leadReduced) at the
//       flushes that reduce it (stream end, causal flush); a full-lead run and a causal (lead 0) detector count none.
//   F2  QualityPatternProducer::Fallbacks() engages "frame_pattern_lead_reduced" for a P15 node with a short lead and for a reduced
//       flush at full lead (a gap), and releases it once the node's history window (Node::history, QualityPatternHistoryFrames of the
//       source period) ran without a reduction; full lead: released. A graph lead above kMaxLeadFrames is counted (leadClamped) but
//       is not a reduction below need: released.
//   F3  the id is a catalog id with its own plain sentence (the checker's required test reference).
// RED on 0db64e0f9: no DetectorCounters::leadReduced, no QualityPatternProducer::Fallbacks(), no FallbackCatalog::FramePatternLeadReduced
// and no "frame_pattern_lead_reduced" id (the reduction reached only the provisional record bits and a StatusLine Ctrl+I never shows).
// Bars are derived from the detector's own constants (kMaxLeadFrames) and the records it returns; nothing is pasted.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/FrameRoleDetector.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternProducer.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace QualityPatternFallbackNs
	{
		using QualityPattern::FrameRoleDecision;
		using QualityPattern::FrameRoleDetector;
		using QualityPattern::FrameRoleEvidence;
		using QualityPattern::QualityPatternProducer;
		using QualityPattern::Record;
		using VpUnit::CodingEvidence::SummaryEntry;
		using VpUnit::CodingEvidence::SummaryRegistry;

		const char* const kLeadReducedId = "frame_pattern_lead_reduced";
		// The rig's source: 23.976 fps film; the P15 node's history (the report window) is derived from it as the graph derives it.
		constexpr double kFilmPeriodMs = 1001.0 / 24.0;

		// A 1-peak-in-4 saw-tooth frame (peak score 0.95, others 0.55): ordinary finite evidence, never a copy, never a cut.
		FrameRoleEvidence SawEvidence(uint64_t seq)
		{
			FrameRoleEvidence ev;
			ev.seq = seq;
			const bool peak = seq % 4u == 0u;
			ev.qualityScore = peak ? 0.95 : 0.55;
			ev.stepMean = peak ? 0.2 : 1.0;
			ev.stepP90 = ev.stepMean * 1.5;
			ev.stepMax = ev.stepMean * 2.0;
			ev.periodX = 8;
			ev.periodY = 8;
			ev.sourceBits = 10;
			return ev;
		}

		// The records a decision emits (its flushed records first), each with whether it was emitted below `lead`.
		size_t ReducedIn(const FrameRoleDecision& dec, uint8_t lead)
		{
			size_t n = 0;
			for (const FrameRoleDecision& f : dec.flushedBeforeCut)
				n += (f.produced && f.record.leadUsed < lead) ? 1u : 0u;
			return n + ((dec.produced && dec.record.leadUsed < lead) ? 1u : 0u);
		}

		const FallbackCatalog::Decision* Find(const std::vector<FallbackCatalog::Decision>& list, const char* id)
		{
			for (const FallbackCatalog::Decision& d : list)
				if (d.id == id)
					return &d;
			return nullptr;
		}

		bool Engaged(const std::vector<FallbackCatalog::Decision>& list, const char* id)
		{
			const FallbackCatalog::Decision* d = Find(list, id);
			return d != nullptr && d->engaged;
		}

		// One P15 producer driven exactly as the lane drives it (Begin + one RunChunk per job), its summaries published just in time.
		struct ProducerRig
		{
			const void* host;
			VpSkeleton::Node node;
			QualityPatternProducer producer;
			uint64_t published = 0;
			bool any = false;

			ProducerRig(const void* h, VpSkeleton::ProductId id, uint8_t lead)
				: host(h), producer(h, id)
			{
				SummaryRegistry::Instance().ClearHost(host);
				SummaryRegistry::Instance().SetActive(host, true);
				node.id = id;
				node.lead = lead;
				node.orderedChain = true;
				node.history = VpSkeleton::QualityPatternHistoryFrames(kFilmPeriodMs);
			}
			~ProducerRig()
			{
				SummaryRegistry::Instance().SetActive(host, false);
				SummaryRegistry::Instance().ClearHost(host);
			}

			void PublishThrough(uint64_t from, uint64_t seq)
			{
				for (uint64_t s = any ? (std::max)(from, published + 1u) : from; s <= seq; ++s)
				{
					SummaryEntry e;
					e.seq = s;
					e.epoch = 0;
					e.summary.blockiness = s % 4u == 0u ? 1.0 : 2.0;
					e.summary.blockiness8 = e.summary.blockiness;
					e.summary.dominantPeriod = 8.0;
					e.summary.frameHash32 = uint32_t(s * 2654435761u) | 1u;
					e.sourceBits = 10;
					SummaryRegistry::Instance().Publish(host, e);
				}
				published = (std::max)(published, seq);
				any = true;
			}

			Record Run(uint64_t seq, bool chainReduced)
			{
				const uint64_t lead = node.id == VpSkeleton::kQualityPattern ? (std::min)(node.lead, FrameRoleDetector::kMaxLeadFrames) : 0u;
				PublishThrough(seq, seq + lead);
				std::vector<uint8_t> buf(sizeof(Record), 0xCD);
				VpSkeleton::LaneJobContext job;
				job.node = &node;
				job.seq = seq;
				job.out = buf.data();
				job.outBytes = buf.size();
				job.chainReduced = chainReduced;
				Assert::IsTrue(producer.Begin(job), L"Begin");
				Assert::IsTrue(producer.RunChunk(job, 1000u) == VpSkeleton::ChunkResult::Done, L"every summary present: one chunk");
				Record r;
				std::memcpy(&r, buf.data(), sizeof(Record));
				Assert::AreEqual(seq, r.seq, L"the job writes its own frame's record");
				return r;
			}
		};
	}

	using namespace QualityPatternFallbackNs;

	TEST_CLASS(QualityPatternFallbackTests)
	{
	public:
		// F1: at the stream end the lead-2 detector flushes the frames it still held for their look-ahead, each with the lead it really
		// had; leadReduced equals the number of those reduced emissions (derived: the window holds kMaxLeadFrames un-emitted frames, at
		// leads kMaxLeadFrames - 1 .. 0). Negative control: the full-lead run before it counts none; a repeated flush adds none.
		TEST_METHOD(AStreamEndFlushCountsEachRecordEmittedBelowTheLead)
		{
			FrameRoleDetector det(FrameRoleDetector::kMaxLeadFrames);
			size_t steadyReduced = 0;
			for (uint64_t s = 100; s < 100 + FrameRoleDetector::kMaxWindowFrames + 3u; ++s)
				steadyReduced += ReducedIn(det.PushAndClassify(SawEvidence(s)), det.LeadFrames());
			Assert::AreEqual(size_t(0), steadyReduced, L"fixture: every steady emission had its full lead");
			Assert::AreEqual(uint64_t(0), det.Counters().leadReduced, L"negative control: a full lead counts no reduction");

			const std::vector<FrameRoleDecision> flushed = det.FlushEndOfStream();
			size_t reduced = 0;
			for (const FrameRoleDecision& d : flushed)
				reduced += ReducedIn(d, det.LeadFrames());
			Assert::AreEqual(size_t(FrameRoleDetector::kMaxLeadFrames), reduced, L"the trailing kMaxLeadFrames frames are emitted below the lead");
			Assert::AreEqual(uint64_t(reduced), det.Counters().leadReduced, L"each reduced emission is counted once");

			Assert::IsTrue(det.FlushEndOfStream().empty());
			Assert::AreEqual(uint64_t(reduced), det.Counters().leadReduced, L"a repeated flush emits nothing and counts nothing");
		}

		// F1: a causal flush of the lead-2 detector (a short queue) emits the held frames at the lead each really had; each one below the
		// lead is counted. The count is taken from the records the call returned, not a pasted number.
		TEST_METHOD(ACausalFlushOfALeadTwoDetectorCountsEachReducedRecord)
		{
			FrameRoleDetector det(FrameRoleDetector::kMaxLeadFrames);
			for (uint64_t s = 200; s < 200 + FrameRoleDetector::kMaxWindowFrames; ++s)
				det.PushAndClassify(SawEvidence(s));
			Assert::AreEqual(uint64_t(0), det.Counters().leadReduced, L"negative control: before the flush nothing was reduced");
			const FrameRoleDecision causal = det.ClassifyLatestCausal();
			const size_t reduced = ReducedIn(causal, det.LeadFrames());
			Assert::AreEqual(size_t(FrameRoleDetector::kMaxLeadFrames), reduced, L"fixture: the held frames are emitted below the lead");
			Assert::AreEqual(uint64_t(reduced), det.Counters().leadReduced);
		}

		// F1 negative control: a causal (lead 0, P15c) detector runs at its own declared lead; its flushes are not reductions.
		TEST_METHOD(ACausalDetectorNeverCountsALeadReduction)
		{
			FrameRoleDetector det(0);
			size_t emitted = 0;
			for (uint64_t s = 300; s < 300 + FrameRoleDetector::kMaxWindowFrames; ++s)
				emitted += det.PushAndClassify(SawEvidence(s)).produced ? 1u : 0u;
			Assert::IsTrue(emitted > 0u, L"fixture: the causal detector emits");
			det.ClassifyLatestCausal();
			det.FlushEndOfStream();
			Assert::AreEqual(uint64_t(0), det.Counters().leadReduced);
		}

		// F2: a P15 node whose graph lead is below kMaxLeadFrames (a short queue) makes records at that lead; Fallbacks() engages the
		// entry. Negative control: the same frames at the full lead release it.
		TEST_METHOD(AShortLeadP15NodeEngagesTheLeadReducedEntry)
		{
			for (uint8_t lead : { uint8_t(FrameRoleDetector::kMaxLeadFrames - 1u), FrameRoleDetector::kMaxLeadFrames })
			{
				static const int hostTag = 0;
				ProducerRig rig(&hostTag, VpSkeleton::kQualityPattern, lead);
				for (uint64_t s = 10; s < 10 + FrameRoleDetector::kMaxWindowFrames; ++s)
				{
					const Record r = rig.Run(s, s == 10);
					Assert::AreEqual(lead, r.leadUsed, L"fixture: the records are made at the node's lead");
				}
				const std::vector<FallbackCatalog::Decision> fb = rig.producer.Fallbacks();
				if (lead < FrameRoleDetector::kMaxLeadFrames)
				{
					Assert::IsTrue(Engaged(fb, kLeadReducedId), L"a short lead is shown, never silent");
					Assert::IsFalse(Find(fb, kLeadReducedId)->reason.empty(), L"with a reason for Ctrl+I");
				}
				else
					Assert::IsFalse(Engaged(fb, kLeadReducedId), L"negative control: the full lead shows nothing");
			}
		}

		// F2: at the full lead a gap is a chain start: the detector flushes the frames it held below the lead (detector leadReduced) and the
		// entry engages. It stays while the reduction is within the node's history window (jobs) and releases at that bound (the bound's
		// edge is the negative control).
		TEST_METHOD(AReducedFlushAtFullLeadEngagesThenReleasesAfterTheWindow)
		{
			static const int hostTag = 0;
			ProducerRig rig(&hostTag, VpSkeleton::kQualityPattern, FrameRoleDetector::kMaxLeadFrames);
			uint64_t s = 10;
			for (; s < 10 + FrameRoleDetector::kMaxWindowFrames; ++s)
				rig.Run(s, s == 10);
			Assert::AreEqual(uint64_t(0), rig.producer.Detector().Counters().leadReduced);
			Assert::IsFalse(Engaged(rig.producer.Fallbacks(), kLeadReducedId), L"negative control: a continuous full-lead run");

			s += 5;   // frames never ran: a gap
			rig.Run(s++, false);
			Assert::IsTrue(rig.producer.Detector().Counters().leadReduced > 0u, L"fixture: the gap flushed held frames below the lead");
			Assert::IsTrue(Engaged(rig.producer.Fallbacks(), kLeadReducedId), L"a reduced flush is shown");

			const uint64_t window = rig.node.history;
			Assert::IsTrue(window > 1u, L"fixture: a derived window of more than one job");
			const uint64_t reducedAtGap = rig.producer.Detector().Counters().leadReduced;
			for (uint64_t k = 1; k < window; ++k)
				rig.Run(s++, false);
			Assert::AreEqual(reducedAtGap, rig.producer.Detector().Counters().leadReduced, L"fixture: no reduction after the gap");
			Assert::IsTrue(Engaged(rig.producer.Fallbacks(), kLeadReducedId), L"one job short of the window: still shown");
			rig.Run(s++, false);
			Assert::IsFalse(Engaged(rig.producer.Fallbacks(), kLeadReducedId), L"a whole window without a reduction: released");
		}

		// F2 negative control: P15c runs at its declared lead 0; it has no lead-reduced decision.
		TEST_METHOD(TheCausalProducerHasNoLeadReducedDecision)
		{
			static const int hostTag = 0;
			ProducerRig rig(&hostTag, VpSkeleton::kQualityPatternCausal, 0);
			for (uint64_t s = 10; s < 10 + FrameRoleDetector::kMaxWindowFrames; ++s)
				rig.Run(s, s == 10);
			Assert::IsFalse(Engaged(rig.producer.Fallbacks(), kLeadReducedId));
		}

		// F2: a graph lead above the detector maximum is clamped to kMaxLeadFrames: every job is counted in leadClamped, the records have
		// the full lead and the entry stays released (no reduction below need). Negative control: the counter is 0 at a lead of exactly
		// kMaxLeadFrames.
		TEST_METHOD(AClampedGraphLeadIsCountedButNotEngaged)
		{
			for (uint8_t lead : { FrameRoleDetector::kMaxLeadFrames, uint8_t(FrameRoleDetector::kMaxLeadFrames + 1u) })
			{
				static const int hostTag = 0;
				ProducerRig rig(&hostTag, VpSkeleton::kQualityPattern, lead);
				const uint64_t jobs = FrameRoleDetector::kMaxWindowFrames;
				for (uint64_t s = 10; s < 10 + jobs; ++s)
				{
					const Record r = rig.Run(s, s == 10);
					Assert::AreEqual(FrameRoleDetector::kMaxLeadFrames, r.leadUsed, L"fixture: the detector runs its full lead");
				}
				const uint64_t expectClamped = lead > FrameRoleDetector::kMaxLeadFrames ? jobs : 0u;
				Assert::AreEqual(expectClamped, rig.producer.Counters().leadClamped.load(), L"each clamped job is counted");
				Assert::AreEqual(uint64_t(0), rig.producer.Counters().leadShort.load());
				Assert::IsFalse(Engaged(rig.producer.Fallbacks(), kLeadReducedId), L"a clamp is not a reduction below need");
			}
		}

		// F3: the id is in the catalog with its own plain sentence; the builder engages it with a reason only when records were reduced.
		TEST_METHOD(TheLeadReducedIdIsACatalogIdWithItsOwnSentence)
		{
			const std::vector<std::string> ids = FallbackCatalog::AllIds();
			Assert::IsTrue(std::find(ids.begin(), ids.end(), std::string(kLeadReducedId)) != ids.end(), L"listed by AllIds");
			Assert::IsFalse(std::string(FallbackPlainText::Sentence(kLeadReducedId)).empty(), L"its own Ctrl+I / notice sentence");
			Assert::AreEqual(std::string(), std::string(FallbackPlainText::Sentence("frame_pattern_lead")), L"negative control: not an id");

			const int wanted = int(FrameRoleDetector::kMaxLeadFrames);
			const FallbackCatalog::Decision on = FallbackCatalog::FramePatternLeadReduced(2u, wanted - 1, wanted);
			Assert::AreEqual(std::string(kLeadReducedId), on.id);
			Assert::IsTrue(on.engaged);
			Assert::IsFalse(on.reason.empty());
			const FallbackCatalog::Decision off = FallbackCatalog::FramePatternLeadReduced(0u, wanted, wanted);
			Assert::AreEqual(std::string(kLeadReducedId), off.id);
			Assert::IsFalse(off.engaged, L"negative control: no reduced record releases it");
		}
	};
}
