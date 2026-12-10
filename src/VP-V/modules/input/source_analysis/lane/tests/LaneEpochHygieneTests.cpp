// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// LS-IN-LANE (lane epochs, U7 hygiene), the CPU tier:
//   CE-3  the fused P16 CPU reference (CodingEvidence::ComputeGpuBlockReference) sums its absolute code steps exactly (integer law)
//   LN-4  the readback ring never hands an older epoch's Ready slot to a restarted seq of a new epoch
//   LN-5  VpFrameAnalysis::Host forgets its last unique frame at a discontinuity and drops jobs queued before it
//   IB-4  the U7 module manifest names the version the code carries
// Every expected value is computed here from the test's own inputs (independent of the production law under test).

#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/LaneInterfaces.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysisHost.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/LaneReadback.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/tests/SyntheticAnalysisFrames.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LaneEpochHygieneTestsNs
{
	// ---- CE-3 helpers ---------------------------------------------------------------------------------------------------

	// A full-frame checkerboard of 0 / codeMax at `bits`: every horizontal and vertical neighbour pair differs by codeMax, the
	// largest step a sample pair can carry, so each block's sum_all is the worst case for its pair count.
	std::vector<int> CheckerCodes(int w, int h, int codeMax)
	{
		std::vector<int> codes(size_t(w) * h, 0);
		for (int y = 0; y < h; ++y)
			for (int x = 0; x < w; ++x)
				codes[size_t(y) * w + x] = ((x + y) & 1) ? codeMax : 0;
		return codes;
	}

	// The MSB-aligned R16 container of a `bits` code (code << (16 - bits)): the input form of ComputeGpuBlockReference and of the
	// fused pass (the existing parity test FusedP16MatchesCpuCodingEvidenceAcrossPeriodsBitDepthsAndCopyFlag uses the same form).
	std::vector<uint16_t> MsbAligned(const std::vector<int>& codes, int bits)
	{
		std::vector<uint16_t> msb(codes.size(), 0u);
		for (size_t i = 0; i < codes.size(); ++i)
			msb[i] = static_cast<uint16_t>(codes[i] << (16 - bits));
		return msb;
	}

	// The exact integer sum_all of every B x B block (row-major grid, full-frame picture rect): for each pixel of the block,
	// |right - here| when the right neighbour is inside the frame, |below - here| when the one below is. Pure uint64 arithmetic on
	// the codes themselves; nothing of the production law (Q6 scale, NativeCodeFromQ6) is used. The production law maps
	// (code << (16 - bits)) / 64 * 2^(bits - 10) + 0.5, floored, back to `code` exactly, so the codes ARE its native codes.
	std::vector<uint64_t> ExactSumAll(const std::vector<int>& codes, int w, int h, int B)
	{
		const int gw = (w + B - 1) / B, gh = (h + B - 1) / B;
		std::vector<uint64_t> sums(size_t(gw) * gh, 0u);
		for (int by = 0; by < gh; ++by)
			for (int bx = 0; bx < gw; ++bx)
			{
				uint64_t s = 0;
				for (int y = by * B; y < (std::min)(h, (by + 1) * B); ++y)
					for (int x = bx * B; x < (std::min)(w, (bx + 1) * B); ++x)
					{
						const int c = codes[size_t(y) * w + x];
						if (x + 1 < w)
							s += uint64_t(std::abs(codes[size_t(y) * w + x + 1] - c));
						if (y + 1 < h)
							s += uint64_t(std::abs(codes[size_t(y + 1) * w + x] - c));
					}
				sums[size_t(by) * gw + bx] = s;
			}
		return sums;
	}

	// ---- LN-4 helpers ---------------------------------------------------------------------------------------------------

	// A readback device whose staging copy carries a copy number (1, 2, ...): the consumer sees WHICH submission it was handed,
	// not only its seq (an old copy and a new copy of the same seq differ only in this number).
	class CopyNumberingDevice : public VpSkeleton::IReadbackDevice
	{
	public:
		explicit CopyNumberingDevice(int slots) : done(size_t(slots), 0), copyOf(size_t(slots), 0u) {}
		bool CopyToStaging(VpSkeleton::ProductId, uint64_t, int i) override
		{
			copyOf[size_t(i)] = ++copies;
			done[size_t(i)] = 0;
			return true;
		}
		bool QueryDone(int i) override { return done[size_t(i)] != 0; }
		const void* MapNoWait(int i, size_t* bytes) override
		{
			*bytes = sizeof(uint32_t);
			return &copyOf[size_t(i)];
		}
		void Unmap(int) override {}

		std::vector<int> done;
		std::vector<uint32_t> copyOf;
		uint32_t copies = 0;
	};

	// The ONE place these tests name LN-4's epoch-carrying ring calls. The spec pins the behaviour ("readback ring slots carry the
	// epoch; a slot from an older epoch is never returned for a new-epoch seq") but not the signature; these tests assume the epoch
	// is passed with the submission and with the lookup (a trailing argument after the existing ones). If the fix carries it
	// another way (for example a ring-wide current epoch), only these two functions change.
	namespace RingEpoch
	{
		inline bool Submit(VpLaneProducts::ReadbackRing& ring, uint64_t seq, uint64_t epoch)
		{
			return ring.Submit(VpSkeleton::kP5MonitorTiles, seq, epoch);
		}
		inline bool Take(VpLaneProducts::ReadbackRing& ring, uint64_t seq, uint64_t epoch, uint32_t* copy)
		{
			return ring.Take(seq, [copy](const void* p, size_t) { *copy = *static_cast<const uint32_t*>(p); }, 0u, epoch);
		}
	}

	// ---- IB-4 helpers ---------------------------------------------------------------------------------------------------

	// The repository root with a trailing backslash (the part of this file's path before "\src\").
	std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		return path;
	}

	std::string ReadText(const std::string& path)
	{
		std::ifstream file(path, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	// The "version" of a manifest's single "shared_unit" object; -1 when the object or the field is absent.
	long long SharedUnitVersion(const std::string& manifest)
	{
		static const std::regex unit("\"shared_unit\"\\s*:\\s*\\{[^}]*?\"version\"\\s*:\\s*([0-9]+)");
		std::smatch m;
		if (!std::regex_search(manifest, m, unit))
			return -1;
		return std::stoll(m[1].str());
	}
}

namespace VideoProcessorTest
{
	using namespace LaneEpochHygieneTestsNs;

	// CE-3: p16_sum_all of the fused P16 CPU reference.
	TEST_CLASS(LaneCodingEvidenceExactSumTests)
	{
	public:
		// A 12-bit, B = 64 worst-case tile: each block sums 63..64 x 64 horizontal plus 63..64 x 64 vertical steps of 4095, i.e.
		// 8064..8192 steps of 4095 = 33,022,080..33,546,240, beyond float's exact integer range (2^24 = 16,777,216).
		// Old behaviour that fails it: the reference accumulates in float (CodingEvidence.cpp ComputeGpuBlockReference
		// `float sumAll += dh`): above 2^24 the float spacing is 2, every odd addend 4095 rounds, and the block sum drifts by
		// thousands (a float32 replay of 8192 additions of 4095 gives 33,550,332 against the exact 33,546,240).
		// Bar: exact equality. Derived: every exact total here is EVEN and below 2^25, so it is a float32 value exactly (the test
		// checks that round trip); an integer accumulation stored once into the rgba32f texel is therefore bit-exact.
		// Negative control (passes on the base too): the same geometry at 8 bits, steps of 255, block sums <= 8192 x 255 =
		// 2,088,960 < 2^24, where float accumulation of integers is exact.
		TEST_METHOD(CpuReferenceSumAllIsExactForTwelveBitSixtyFourPixelBlocks)
		{
			constexpr int w = 128, h = 128, B = 64;   // 2 x 2 blocks: interior pairs cross the block edge, edge blocks lose one
			for (int bits : { 8, 12 })
			{
				const int codeMax = (1 << bits) - 1;
				const std::vector<int> codes = CheckerCodes(w, h, codeMax);
				const std::vector<uint16_t> msb = MsbAligned(codes, bits);
				std::vector<float> blk, per;
				VpUnit::CodingEvidence::ComputeGpuBlockReference(msb.data(), w, w, h, B, 0, 0, w, h, bits, blk, per);
				const std::vector<uint64_t> exact = ExactSumAll(codes, w, h, B);
				Assert::AreEqual(exact.size() * 4u, blk.size(), L"one rgba texel per block");
				uint64_t largest = 0;
				for (size_t i = 0; i < exact.size(); ++i)
				{
					largest = (std::max)(largest, exact[i]);
					Assert::IsTrue(uint64_t(double(float(exact[i]))) == exact[i], L"the exact total is a float32 value (bar derivation)");
					const std::wstring where = std::to_wstring(bits) + L"-bit block " + std::to_wstring(i) + L": got " +
						std::to_wstring(double(blk[i * 4 + 0])) + L", exact " + std::to_wstring(exact[i]);
					Assert::IsTrue(double(blk[i * 4 + 0]) == double(exact[i]), where.c_str());
				}
				if (bits == 12)
					Assert::IsTrue(largest > (uint64_t(1) << 24), L"non-vacuous: the 12-bit tile crosses float's exact integer range");
				else
					Assert::IsTrue(largest < (uint64_t(1) << 24), L"control: the 8-bit tile stays inside float's exact integer range");
			}
		}
	};

	// LN-4: the readback ring and the discontinuity epoch.
	TEST_CLASS(LaneReadbackEpochTests)
	{
	public:
		// A seq restart in a new epoch, without Reset: epoch 1's seq 5 is Ready in slot 0 when epoch 2 submits its own seq 5.
		// Old behaviour that fails it: ReadbackRing keys a slot by seq only (Take matches `slots_[i].seq == seq`), so Take(5) in
		// epoch 2 maps slot 0 and hands epoch 1's bytes (copy 1) to the new frame while the new copy is still in flight.
		TEST_METHOD(OldEpochReadySlotIsNeverReturnedForARestartedSeq)
		{
			CopyNumberingDevice dev(2);
			VpLaneProducts::ReadbackRing ring(&dev, 2);
			Assert::IsTrue(RingEpoch::Submit(ring, 5u, 1u), L"epoch 1, seq 5");
			dev.done[0] = 1;
			ring.Poll();
			Assert::IsTrue(ring.StateOf(0) == VpLaneProducts::ReadbackRing::State::Ready, L"epoch 1's copy is Ready");

			Assert::IsTrue(RingEpoch::Submit(ring, 5u, 2u), L"epoch 2 restarts at seq 5 (no Reset)");
			uint32_t copy = 0;
			Assert::IsFalse(RingEpoch::Take(ring, 5u, 2u, &copy), L"epoch 2's seq 5 is still copying: nothing to take");
			Assert::AreEqual(0u, copy, L"epoch 1's bytes were not handed to epoch 2's frame");

			dev.done[1] = 1;
			ring.Poll();
			Assert::IsTrue(RingEpoch::Take(ring, 5u, 2u, &copy), L"epoch 2's own copy, once done");
			Assert::AreEqual(2u, copy, L"the consumed bytes are epoch 2's copy (copy 2), not epoch 1's (copy 1)");
			copy = 0;
			const bool again = RingEpoch::Take(ring, 5u, 2u, &copy);
			Assert::IsFalse(again, L"epoch 2's seq 5 was taken; epoch 1's Ready slot is not offered in its place");
			Assert::AreEqual(0u, copy, L"epoch 1's bytes are never handed to epoch 2");
		}

		// Negative control (the base behaviour for a single epoch): the same seq in the same epoch is found and its own bytes read.
		TEST_METHOD(SameEpochLookupStillWorks)
		{
			CopyNumberingDevice dev(2);
			VpLaneProducts::ReadbackRing ring(&dev, 2);
			Assert::IsTrue(RingEpoch::Submit(ring, 5u, 1u), L"epoch 1, seq 5");
			Assert::IsTrue(RingEpoch::Submit(ring, 6u, 1u), L"epoch 1, seq 6");
			dev.done[0] = dev.done[1] = 1;
			ring.Poll();
			uint32_t copy = 0;
			Assert::IsTrue(RingEpoch::Take(ring, 5u, 1u, &copy), L"same-epoch lookup");
			Assert::AreEqual(1u, copy, L"seq 5's own copy");
			Assert::IsTrue(RingEpoch::Take(ring, 6u, 1u, &copy), L"same-epoch lookup of the next seq");
			Assert::AreEqual(2u, copy, L"seq 6's own copy");
		}
	};

	// LN-5: VpFrameAnalysis::Host across a discontinuity.
	TEST_CLASS(FrameAnalysisHostEpochTests)
	{
	public:
		// The capture numbering restarts after a resync (the pre-resync unique seq 10 is reused), and the first two post-resync
		// arrivals are flagged as captured repeats. No unique frame has arrived since the resync, so neither may be attributed to
		// one: both are measured as frames.
		// Old behaviour that fails it: m_lastUnique (10) survives OnDiscontinuity, so arrival 11 is linked to "10"
		// (MarkRepeat(11, 10) finds the post-resync record 10 in the current epoch): record 11 reads repeatOfPrevious with
		// repeatOf 10, an attribution taken from before the resync.
		TEST_METHOD(RepeatAfterResyncIsNotAttributedToAPreResyncSeq)
		{
			using namespace SyntheticAnalysisFrames;
			VpFrameAnalysis::Host host;
			host.Configure(true, true, true);
			host.SetRingDepth(4, 4);
			host.Worker().Stop();   // deterministic: jobs run on this thread in Drain
			Frame before = Make(Kind::V210, 1);
			VpFrameAnalysis::Host::AttachIfEnabled(before.source);
			host.OnArrival(10, before.source, FrameAnalysis::Rect{}, 0, false);
			host.Worker().Drain();
			FrameAnalysis::Record record;
			Assert::IsTrue(host.Store().Read(10, FrameAnalysis::Use::Temporal, FrameAnalysis::kLuma, record) ==
				FrameAnalysis::ReadStatus::Ok, L"pre-resync unique frame 10 measured");

			host.OnDiscontinuity(0);   // MotionValidity::Cause 0 = Resync
			Frame after = Make(Kind::V210, 2);
			VpFrameAnalysis::Host::AttachIfEnabled(after.source);
			host.OnArrival(10, after.source, FrameAnalysis::Rect{}, 0, true);
			host.Worker().Drain();
			host.OnArrival(11, after.source, FrameAnalysis::Rect{}, 0, true);
			host.Worker().Drain();
			Assert::IsTrue(host.Store().Read(11, FrameAnalysis::Use::Temporal, FrameAnalysis::kLuma, record) ==
				FrameAnalysis::ReadStatus::Ok, L"post-resync frame 11 has its luma");
			Assert::IsFalse(record.cadence.repeatOfPrevious, L"no repeat link across the resync");
			Assert::AreEqual(uint64_t(0), record.cadence.repeatOf, L"not attributed to the pre-resync unique seq");
		}

		// Negative control (same epoch, no discontinuity): a captured repeat IS attributed to the last unique frame.
		TEST_METHOD(RepeatWithinOneEpochIsAttributedToTheLastUniqueFrame)
		{
			using namespace SyntheticAnalysisFrames;
			VpFrameAnalysis::Host host;
			host.Configure(true, true, true);
			host.SetRingDepth(4, 4);
			host.Worker().Stop();
			Frame frame = Make(Kind::V210, 1);
			VpFrameAnalysis::Host::AttachIfEnabled(frame.source);
			host.OnArrival(10, frame.source, FrameAnalysis::Rect{}, 0, false);
			host.Worker().Drain();
			host.OnArrival(11, frame.source, FrameAnalysis::Rect{}, 0, true);
			host.Worker().Drain();
			FrameAnalysis::Record record;
			Assert::IsTrue(host.Store().Read(11, FrameAnalysis::Use::Temporal, FrameAnalysis::kLuma, record) ==
				FrameAnalysis::ReadStatus::Ok);
			Assert::IsTrue(record.cadence.repeatOfPrevious, L"a same-epoch captured repeat is a repeat");
			Assert::AreEqual(uint64_t(10), record.cadence.repeatOf, L"of the last unique frame");
		}

		// A job queued before Invalidate is dropped, not published; one queued after it is published.
		// Old behaviour that fails it: Producer::Drain runs every queued job and Process publishes it unconditionally
		// (Store::PublishMeasured has no epoch check), so record 1 reads Ok for single-frame use after the discontinuity; and the
		// seam StaleJobsDropped() (spec LN-5) does not exist.
		TEST_METHOD(JobQueuedBeforeInvalidateIsDroppedNotPublished)
		{
			using namespace SyntheticAnalysisFrames;
			VpFrameAnalysis::Host host;
			host.Configure(true, true, true);
			host.SetRingDepth(4, 4);
			host.Worker().Stop();   // the job stays queued until Drain
			Frame frame = Make(Kind::V210, 1);
			VpFrameAnalysis::Host::AttachIfEnabled(frame.source);
			Assert::AreEqual(uint64_t(0), host.StaleJobsDropped(), L"nothing dropped yet");
			host.OnArrival(1, frame.source, FrameAnalysis::Rect{}, 0, false);
			host.OnDiscontinuity(0);
			host.Worker().Drain();
			FrameAnalysis::Record record;
			Assert::IsTrue(host.Store().Read(1, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kLuma, record) !=
				FrameAnalysis::ReadStatus::Ok, L"the pre-Invalidate job was not published");
			Assert::AreEqual(uint64_t(1), host.StaleJobsDropped(), L"the stale job is counted as dropped");

			// Negative control: a job queued after the discontinuity is published and not counted.
			Frame next = Make(Kind::V210, 2);
			VpFrameAnalysis::Host::AttachIfEnabled(next.source);
			host.OnArrival(2, next.source, FrameAnalysis::Rect{}, 0, false);
			host.Worker().Drain();
			Assert::IsTrue(host.Store().Read(2, FrameAnalysis::Use::Temporal, FrameAnalysis::kLuma, record) ==
				FrameAnalysis::ReadStatus::Ok, L"a current-epoch job is published");
			Assert::AreEqual(uint64_t(1), host.StaleJobsDropped(), L"a current-epoch job is not dropped");
		}
	};

	// IB-4: the U7 manifest's shared-unit version is the code's.
	TEST_CLASS(SharedUnitManifestVersionTests)
	{
	public:
		// Reads both at test time: the manifest's "shared_unit" "version" and VpUnit::CutFadeJudge::kUnitVersion.
		// Old behaviour that fails it: events/shared/MANIFEST.json says version 3 while CutFadeJudge.h carries 6.
		// Negative control (passes on the base): the half luma manifest (lane/shared, U3) against VpUnit::HalfLuma::kUnitVersion,
		// read the same way, so the reader itself is shown to find and compare a correct manifest.
		TEST_METHOD(U7ManifestVersionEqualsTheCodeConstant)
		{
			const std::string base = RepoRoot() + "src\\VP-V\\modules\\input\\source_analysis\\";
			const std::string u3 = ReadText(base + "lane\\shared\\MANIFEST.json");
			Assert::IsFalse(u3.empty(), L"the U3 manifest was read");
			Assert::AreEqual(static_cast<long long>(VpUnit::HalfLuma::kUnitVersion), SharedUnitVersion(u3),
				L"control: U3 manifest version == HalfLuma::kUnitVersion");

			const std::string u7 = ReadText(base + "events\\shared\\MANIFEST.json");
			Assert::IsFalse(u7.empty(), L"the U7 manifest was read");
			Assert::AreEqual(static_cast<long long>(VpUnit::CutFadeJudge::kUnitVersion), SharedUnitVersion(u7),
				L"U7 manifest version == CutFadeJudge::kUnitVersion");
		}
	};

	TEST_CLASS(ReadbackRingEpochFailureHygieneTests)
	{
	public:
		struct ControllableReadbackDevice : public VpSkeleton::IReadbackDevice
		{
			bool failCopy = false;
			bool failQuery = false;
			uint32_t value = 77u;
			bool CopyToStaging(VpSkeleton::ProductId, uint64_t, int) override { return !failCopy; }
			bool QueryDone(int) override { return false; }
			bool QueryFailed(int) const override { return failQuery; }
			const void* MapNoWait(int, size_t* bytes) override
			{
				*bytes = sizeof(value);
				return &value;
			}
			void Unmap(int) override {}
		};

		BEGIN_TEST_METHOD_ATTRIBUTE(FailedLatchAndCancelPendingStayScopedToTheirEpoch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FailedLatchAndCancelPendingStayScopedToTheirEpoch)
		{
			ControllableReadbackDevice dev;
			VpLaneProducts::ReadbackRing ring(&dev, 4);

			// 1. Poll failure on (seq=5, epoch=1) must not poison (seq=5, epoch=2).
			Assert::IsTrue(ring.Submit(VpSkeleton::kP5MonitorTiles, 5, 1));
			dev.failQuery = true;
			ring.Poll();
			dev.failQuery = false;
			Assert::IsTrue(ring.WasFailed(5, 1));
			Assert::IsFalse(ring.WasFailed(5, 2), L"failed latch must not leak across epochs");
			Assert::IsFalse(ring.ConsumeFailed(5, 2));
			Assert::IsTrue(ring.WasFailed(5, 1), L"wrong-epoch ConsumeFailed must leave epoch 1 intact");
			Assert::IsTrue(ring.ConsumeFailed(5, 1));
			Assert::IsFalse(ring.WasFailed(5, 1));

			// 2. CancelPending(seq, epoch) cancels only the matching (seq, epoch) slot.
			Assert::IsTrue(ring.Submit(VpSkeleton::kP5MonitorTiles, 7, 1));
			Assert::IsTrue(ring.Submit(VpSkeleton::kP5MonitorTiles, 7, 2));
			Assert::IsTrue(ring.HasPending(7, 1));
			Assert::IsTrue(ring.HasPending(7, 2));
			ring.CancelPending(7, 1);
			Assert::IsFalse(ring.HasPending(7, 1), L"cancelled epoch-1 slot must release immediately");
			Assert::IsTrue(ring.HasPending(7, 2), L"epoch-2 slot with identical seq must survive");
		}
	};
}
