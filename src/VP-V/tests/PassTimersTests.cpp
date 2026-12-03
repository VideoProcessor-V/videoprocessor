// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"
#include <VP-V/core/PassTimers.h>
#include <VP-V/core/PassTimerInbox.h>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// Efficiency timer plan (audit 2026-10-24 section 4): sampling, statistics, the waits kept out
// of the work totals, and the Ctrl+Alt+D readout. The GPU side (no waits, no drains) is in the
// GPU test plan, docs/design/efficiency-byte-identical-tests.md (T1-T5).
namespace VideoProcessorTest
{
	TEST_CLASS(PassTimersTests)
	{
	public:
		TEST_METHOD(SamplerTakesOneFrameInN)
		{
			PassTimers::Sampler s(8);
			int taken = 0;
			for (uint64_t f = 0; f < 800; ++f) taken += s.Take(f) ? 1 : 0;
			Assert::AreEqual(100, taken);
			s.SetEveryN(0);   // never divides by zero: every frame
			Assert::IsTrue(s.Take(7) && s.EveryN() == 1);
		}

		TEST_METHOD(UnreadDeviceTimersAreNotSamples)
		{
			PassTimers::Accumulator a;
			a.AddGpuPassNs("VP extended range: clipped picture + remainder", 0);   // not read back yet
			Assert::IsTrue(a.Empty());
			a.AddGpuPassNs("VP extended range: clipped picture + remainder", 500000);
			a.AddGpuPassNs("VP extended range: clipped picture + remainder", 1500000);
			const PassTimers::Stat* s = a.Find("VP extended range: clipped picture + remainder");
			Assert::IsNotNull(s);
			Assert::AreEqual(2ull, static_cast<unsigned long long>(s->samples));
			Assert::AreEqual(1.0, s->MeanMs(), 1e-9);
			Assert::AreEqual(1.5, s->maxMs, 1e-9);
			a.AddGpuPassNs(nullptr, 1000000);
			Assert::IsNotNull(a.Find("(unnamed pass)"));
		}

		TEST_METHOD(WaitsAreNeverCountedAsWork)
		{
			PassTimers::Accumulator a;
			PassTimers::CpuSplit split;
			split.Begin(0.0);
			split.Mark(a, "analysis", PassTimers::Kind::CpuWork, 1.0);
			split.Mark(a, "hook assembly", PassTimers::Kind::CpuWork, 1.5);
			split.Mark(a, "vblank wait", PassTimers::Kind::CpuWait, 9.5);
			split.Mark(a, "submit", PassTimers::Kind::CpuWork, 10.0);
			split.End();
			split.Mark(a, "after end", PassTimers::Kind::CpuWork, 50.0);   // ignored
			Assert::AreEqual(2.0, a.TotalMeanMs(PassTimers::Kind::CpuWork), 1e-9);
			Assert::AreEqual(8.0, a.TotalMeanMs(PassTimers::Kind::CpuWait), 1e-9);
			Assert::IsNull(a.Find("after end"));
		}

		TEST_METHOD(ReadoutListsLargestFirstPerKind)
		{
			PassTimers::Accumulator a;
			a.Add(PassTimers::Kind::GpuPass, "small", 0.1);
			a.Add(PassTimers::Kind::GpuPass, "large", 2.0);
			a.Add(PassTimers::Kind::GpuGroup, "entrance: deband", 0.4);
			a.Add(PassTimers::Kind::CpuWork, "upload CPU copy", 2.4);
			a.Add(PassTimers::Kind::CpuWait, "early-slot fence wait", 0.05);
			const std::string r = a.Readout(8, 1);
			Assert::IsTrue(r.find("sampled 1 in 8") != std::string::npos);
			Assert::IsTrue(r.find("large") != std::string::npos);
			Assert::IsTrue(r.find("small") == std::string::npos, L"maxLines 1 keeps the largest only");
			Assert::IsTrue(r.find("... 1 more") != std::string::npos);
			Assert::IsTrue(r.find("GPU group") < r.find("CPU work") && r.find("CPU work") < r.find("CPU wait"));
			Assert::IsTrue(PassTimers::Accumulator().Readout(4).find("no samples yet") != std::string::npos);
		}

		TEST_METHOD(RecentFiguresTrackChangesAndForgetSpikes)
		{
			// Bug hunt 38 M2: sample-based EWMA and a windowed max beside the cumulative figures.
			PassTimers::Accumulator a;
			a.Add(PassTimers::Kind::CpuWork, "x", 50.0);   // startup spike seeds the EWMA
			Assert::AreEqual(50.0, a.Find("x")->recentMs, 1e-12);
			for (int i = 0; i < 300; ++i) a.Add(PassTimers::Kind::CpuWork, "x", 2.0);
			const PassTimers::Stat* s = a.Find("x");
			Assert::AreEqual(2.0, s->recentMs, 0.01);          // converged to the step
			Assert::AreEqual(2.0, s->recentMaxMs, 1e-12);      // spike forgotten after 256 samples
			Assert::AreEqual(50.0, s->maxMs, 1e-12);           // cumulative max unchanged
			Assert::AreEqual(301ull, static_cast<unsigned long long>(s->samples));
			Assert::AreEqual((50.0 + 300 * 2.0) / 301.0, s->MeanMs(), 1e-9);
			a.Add(PassTimers::Kind::CpuWork, "x", 9.0);
			Assert::AreEqual(9.0, a.Find("x")->recentMaxMs, 1e-12);
			const std::string r = a.Readout(8);
			Assert::IsTrue(r.find("recent max") != std::string::npos);
		}

		TEST_METHOD(LongPassNameKeepsRecentFiguresAndNewline)
		{
			PassTimers::Accumulator a;
			a.Add(PassTimers::Kind::CpuWork, std::string(300, 'n'), 1.0);
			const std::string r = a.Readout(8);
			const std::string tail = "recent max\n";
			Assert::IsTrue(r.size() > tail.size());
			Assert::AreEqual(tail, r.substr(r.size() - tail.size()));
		}
		TEST_METHOD(AMotionJobPostedOffTheRenderThreadReachesTheHooksAccumulatorAndTheSkeletonLines)
		{
			// MV7: the producers post completed measurements; the render thread drains them into the pass-timer accumulator.
			PassTimers::Inbox inbox;
			inbox.Post(PassTimers::Kind::GpuGroup, "motion: NVOF producer engine (idle to completion)", 0.0);   // not a sample
			Assert::AreEqual(0ull, static_cast<unsigned long long>(inbox.Posted()));
			inbox.Post(PassTimers::Kind::GpuGroup, "motion: NVOF producer engine (idle to completion)", 2.0);
			inbox.Post(PassTimers::Kind::GpuGroup, "motion: NVOF producer engine (idle to completion)", 4.0);
			PassTimers::Accumulator acc;
			Assert::AreEqual(size_t(2), inbox.DrainInto(acc));
			const PassTimers::Stat* s = acc.Find("motion: NVOF producer engine (idle to completion)");
			Assert::IsNotNull(s);
			Assert::AreEqual(3.0, s->MeanMs(), 1e-9);
			Assert::AreEqual(size_t(0), inbox.DrainInto(acc), L"drained samples are not delivered twice");
			// The skeleton's own lines are cumulative and survive the drain.
			const std::vector<std::string> lines = inbox.Lines();
			Assert::AreEqual(size_t(1), lines.size());
			Assert::IsTrue(lines[0].find("3.000 ms avg") != std::string::npos);
			Assert::IsTrue(lines[0].find("(2 sample(s))") != std::string::npos);
		}

		TEST_METHOD(TheCameraRowsAreCpuWorkAndAWaitKeyedByTheBenchmarkNames)
		{
			PassTimers::Inbox inbox;
			inbox.PostCameraFit(0.4);
			inbox.PostCameraReadback(1.6);
			inbox.PostCameraReadback(0.0);   // a CPU row accepts a zero (nothing waited)
			PassTimers::Accumulator acc;
			Assert::AreEqual(size_t(3), inbox.DrainInto(acc));
			const PassTimers::Stat* fit = acc.Find("camera.fit");
			const PassTimers::Stat* rb = acc.Find("camera.readback");
			Assert::IsNotNull(fit);
			Assert::IsNotNull(rb);
			Assert::IsTrue(fit->kind == PassTimers::Kind::CpuWork);
			Assert::IsTrue(rb->kind == PassTimers::Kind::CpuWait, L"a wait, never counted as work");
			Assert::AreEqual(0.8, rb->MeanMs(), 1e-9);
			Assert::AreEqual(0.4, acc.TotalMeanMs(PassTimers::Kind::CpuWork), 1e-9);
		}


		TEST_METHOD(TheMotionInboxIsBoundedWhenNobodyDrainsIt)
		{
			PassTimers::Inbox inbox;
			for (size_t i = 0; i < PassTimers::Inbox::kCapacity + 10; ++i)
				inbox.Post(PassTimers::Kind::GpuGroup, "motion: job", 1.0);
			Assert::AreEqual(10ull, static_cast<unsigned long long>(inbox.Dropped()));
			PassTimers::Accumulator acc;
			Assert::AreEqual(size_t(PassTimers::Inbox::kCapacity), inbox.DrainInto(acc));
		}
	};
}
