// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// FP3 T3 (fp3-spec.md scope 2): CodingEvidence::SummaryRegistry, the ONE per-frame CPU summary of the fused P16 grids, keyed
// (host, seq, epoch), bounded, cleared wherever GpuRegistry::ClearHost runs. Publish / Find / epoch mismatch / bounded eviction /
// ClearHost, plus the visible missing mark.
//
// RED on 6bd6f7e0e: SummaryRegistry / SummaryEntry do not exist (no CPU P16 summary today) - compile-excluded in the red phase.
// Each method has its negative control (another epoch, another host, a replaced seq that does not evict, a cleared era's generation).
// Bars are derived: the capacity is the P16 ring window RingWindowFrames(2, kAheadCeiling) (history 2 + current + the ahead ceiling,
// the same window GpuRegistry keeps the textures for: a summary cannot outlive its grids' window). Hosts are distinct static addresses
// per method so the process-wide singleton never mixes two tests.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/RingContract.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>

#include <cstdint>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using VpUnit::CodingEvidence::GpuBlockOutput;
		using VpUnit::CodingEvidence::GpuFrameSummary;
		using VpUnit::CodingEvidence::GpuRegistry;
		using VpUnit::CodingEvidence::SummaryEntry;
		using VpUnit::CodingEvidence::SummaryRegistry;

		SummaryEntry Entry(uint64_t seq, uint64_t epoch, double blockiness, uint32_t hash)
		{
			SummaryEntry e;
			e.seq = seq;
			e.epoch = epoch;
			e.summary.blockiness = blockiness;
			e.summary.blockiness8 = blockiness;
			e.summary.dominantPeriod = 8.0;
			e.summary.frameHash32 = hash;
			e.sourceBits = 10;
			return e;
		}

		struct ScopedSummaryClear
		{
			SummaryRegistry& reg;
			const void* host = nullptr;
			ScopedSummaryClear(SummaryRegistry& r, const void* h) : reg(r), host(h) { if (host) reg.ClearHost(host); }
			~ScopedSummaryClear() { if (host) reg.ClearHost(host); }
			ScopedSummaryClear(const ScopedSummaryClear&) = delete;
			ScopedSummaryClear& operator=(const ScopedSummaryClear&) = delete;
		};
	}

	TEST_CLASS(CodingEvidenceSummaryRegistryTests)
	{
	public:
		TEST_METHOD(PublishedSummaryIsFoundByItsExactKeyAndNotUnderAnotherEpochOrHost)
		{
			static const int hostTag = 0, otherTag = 0;
			const void* host = &hostTag;
			SummaryRegistry& reg = SummaryRegistry::Instance();
			ScopedSummaryClear clearHost(reg, host);
			reg.Publish(host, Entry(41, 7, 1.75, 0xABCDu));
			SummaryEntry out;
			Assert::IsTrue(reg.Find(host, 41, 7, &out));
			Assert::AreEqual(uint64_t(41), out.seq);
			Assert::AreEqual(uint64_t(7), out.epoch);
			Assert::AreEqual(1.75, out.summary.blockiness);
			Assert::AreEqual(uint32_t(0xABCDu), out.summary.frameHash32);
			Assert::IsFalse(out.missing);
			// Negative controls: another epoch of the same seq (a stale cross-discontinuity read), another seq, another host.
			Assert::IsFalse(reg.Find(host, 41, 8, nullptr), L"epoch mismatch is a miss (H-02 epoch rule, as GpuRegistry::Find)");
			Assert::IsFalse(reg.Find(host, 42, 7, nullptr));
			Assert::IsFalse(reg.Find(&otherTag, 41, 7, nullptr));
			// The lane reader's epoch-free lookup finds the one entry of the seq.
			Assert::IsTrue(reg.FindSeq(host, 41, &out) && out.epoch == 7);
			uint64_t newest = 0;
			Assert::IsTrue(reg.NewestSeq(host, &newest));
			Assert::AreEqual(uint64_t(41), newest);
		}

		TEST_METHOD(RegistryIsBoundedToTheP16RingWindowAndEvictsTheOldestSeq)
		{
			static const int hostTag = 0;
			const void* host = &hostTag;
			SummaryRegistry& reg = SummaryRegistry::Instance();
			ScopedSummaryClear clearHost(reg, host);
			// Derived bound: the P16 grids live in a ring of RingWindowFrames(2, kAheadCeiling) frames (GpuRegistry kMaxPerHost).
			const size_t cap = size_t(VpSkeleton::RingWindowFrames(2u, VpSkeleton::kAheadCeiling));
			Assert::AreEqual(cap, SummaryRegistry::CapacityPerHost());
			// Fill it with the ahead frames arriving FIRST (render-ahead publishes newer seqs before older ones).
			const uint64_t base = 1000;
			for (size_t i = 0; i < cap; ++i)
				reg.Publish(host, Entry(base + cap - 1 - i, 1, 1.0, uint32_t(i)));
			Assert::AreEqual(cap, reg.CountOf(host));
			// Negative control: republishing a held seq replaces it in place and evicts nothing.
			reg.Publish(host, Entry(base + 2, 1, 2.5, 0x55u));
			Assert::AreEqual(cap, reg.CountOf(host));
			SummaryEntry out;
			Assert::IsTrue(reg.Find(host, base + 2, 1, &out) && out.summary.blockiness == 2.5);
			Assert::IsTrue(reg.Find(host, base, 1, nullptr), L"nothing was evicted by a replacement");
			// One new seq past the window: the OLDEST seq (base, which arrived LAST) goes, not the oldest arrival (base + cap - 1).
			reg.Publish(host, Entry(base + cap, 1, 1.0, 0u));
			Assert::AreEqual(cap, reg.CountOf(host), L"bounded");
			Assert::IsFalse(reg.Find(host, base, 1, nullptr), L"the oldest seq is evicted");
			Assert::IsTrue(reg.Find(host, base + cap - 1, 1, nullptr), L"the first arrival (a newer seq) is kept");
			Assert::IsTrue(reg.Find(host, base + cap, 1, nullptr));
		}

		// CPU only: "Gpu" is CodingEvidence::GpuRegistry::ClearHost in the name; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuRegistryClearHostDropsTheSummariesAndEndsTheirEra)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuRegistryClearHostDropsTheSummariesAndEndsTheirEra)
		{
			static const int hostTag = 0, keptTag = 0;
			const void* host = &hostTag;
			SummaryRegistry& reg = SummaryRegistry::Instance();
			ScopedSummaryClear clearHost(reg, host);
			ScopedSummaryClear clearKept(reg, &keptTag);
			reg.Publish(host, Entry(5, 3, 1.2, 1u));
			reg.Publish(host, Entry(6, 3, 1.3, 2u));
			reg.Publish(&keptTag, Entry(5, 3, 1.2, 1u));
			const uint64_t era = reg.Generation(host);
			// Every site that drops the host's P16 grids calls GpuRegistry::ClearHost: the summaries made from them must go too.
			GpuRegistry::Instance().ClearHost(host);
			Assert::AreEqual(size_t(0), reg.CountOf(host));
			Assert::IsFalse(reg.Find(host, 5, 3, nullptr));
			Assert::IsFalse(reg.FindSeq(host, 6, nullptr));
			Assert::IsFalse(reg.NewestSeq(host, nullptr));
			Assert::AreEqual(era + 1, reg.Generation(host), L"the clear ends the era");
			// A readback started in the cleared era never publishes into the next one; one of the current era does.
			Assert::IsFalse(reg.PublishIfCurrent(host, era, Entry(7, 3, 1.0, 3u)));
			Assert::IsFalse(reg.Find(host, 7, 3, nullptr));
			Assert::IsTrue(reg.PublishIfCurrent(host, era + 1, Entry(7, 4, 1.0, 3u)));
			Assert::IsTrue(reg.Find(host, 7, 4, nullptr));
			// Negative control: another host's summaries are untouched.
			Assert::IsTrue(reg.Find(&keptTag, 5, 3, nullptr));
		}

		TEST_METHOD(AMissingSummaryIsAVisibleMarkNotASummary)
		{
			static const int hostTag = 0;
			const void* host = &hostTag;
			SummaryRegistry& reg = SummaryRegistry::Instance();
			ScopedSummaryClear clearHost(reg, host);
			const unsigned long long missing0 = reg.MissingMarked(), published0 = reg.Published();
			reg.MarkMissing(host, 9, 2, 12);
			SummaryEntry out;
			Assert::IsTrue(reg.Find(host, 9, 2, &out));
			Assert::IsTrue(out.missing, L"the entry says no summary exists for (seq, epoch)");
			Assert::AreEqual(12, out.sourceBits);
			Assert::AreEqual(missing0 + 1, reg.MissingMarked());
			Assert::AreEqual(published0, reg.Published(), L"a missing mark is not counted as a summary");
			// Negative control: a real summary of another seq is counted as published and is not missing.
			reg.Publish(host, Entry(10, 2, 1.0, 4u));
			Assert::IsTrue(reg.Find(host, 10, 2, &out) && !out.missing);
			Assert::AreEqual(published0 + 1, reg.Published());
		}
	};
}
