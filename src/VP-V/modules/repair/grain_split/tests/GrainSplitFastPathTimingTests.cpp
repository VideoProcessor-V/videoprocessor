// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-GRAIN-FASTPATH proof 3: the Unit-5 32x32 STATS (Whole32) is faster than the chunked STATS it replaces at the 4K lane
// pairing, on the hardware GPU at steady clocks, with no picture change.
//   Case: 3840x2160 R16 plane, the lane law (LaneGpuGrainKernel.cpp GrainSplitKernel::Step): B = RegionEvidence::BlockSizeFor(h)
//   (= 32, asserted), scale B / 16 (= 2), GrainSplit::DefaultParams() with the kernel's sourceBits, the kernel's code unit,
//   no arena, outputs supplied as targets in the kernel's layout; Compact (the production default) and Full.
//   "after"  = Options::statsVariant = Auto        (Splitter::LastStatsPath() == Whole32 on every frame, asserted);
//   "before" = Options::statsVariant = ChunkedOnly (the pre-fast-path 16x16 chunked STATS kernel; Chunked, asserted).
//   Timing: one pl_timer per step (the read-out of GrainSplitV3CostBench), device time per frame; 60 warm-up frames per variant,
//   then 4 rounds x 30 frames per variant, the variant order rotated every round so a slow clock drift loads every variant alike.
//   Clocks: nvidia-smi (pstate, clocks.gr, clocks.mem) after the warm-up and after the last round, both logged; the test FAILS
//   when nvidia-smi is unavailable or the pstate changed between the two samples ("clocks not steady").
//   Speed bar (derived from the run, no constant): median STATS ms of "after" + noise < median STATS ms of "before", where
//   noise = the largest spread (max - min) of the per-round medians of either variant: the run-to-run variation the same kernel
//   shows at these clocks; a smaller difference cannot be told from it.
//   Negative control of the bar: a second, independent ChunkedOnly Splitter timed in the same rotation must NOT be "faster" than
//   the first one in either direction (the comparison is not vacuous, and the noise estimate covers a null difference).
//   No picture change: the last frame of "after" and of "before" each lie within the derived FP32 budget of CheckV3Bound against
//   GrainSplit::Compute (GrainSplitV3GpuShared.h; GrainSplitV3GpuTests.cpp MakeV3Budget, order- and FMA-independent), so they
//   differ by at most its interval width per value; the bit-differing value count is logged.
// Category Bench: requires VP_TEST_BENCH=1 and VP_TEST_GPU=hardware via HardwarePrerequisites::RequireOrSkip.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <VP-V/modules/input/source_analysis/lane/LaneGpuGrainKernel.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/tests/GrainSplitV3GpuShared.h>

#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace GrainSplitFastPathTimingNs
{
	using GrainSplit::Storage;
	using GrainSplit::Gpu::StatsPath;
	using GrainSplit::Gpu::StatsVariant;

	constexpr int kWarmFrames = 60;
	constexpr int kRounds = 4;
	constexpr int kFramesPerRound = 30;
	constexpr uint32_t kSteps = GrainSplit::Gpu::Splitter::StepCount();
	constexpr uint32_t kStatsStep = 2;   // Step order: half, low down, STATS, reduce, level, minimum, Wiener share

	void Log(const std::string& s) { Logger::WriteMessage(s.c_str()); }
	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	std::string Fmt(const char* fmt, double a = 0, double b = 0, double c = 0, double d = 0, double e = 0, double f = 0)
	{
		char line[512];
		std::snprintf(line, sizeof line, fmt, a, b, c, d, e, f);
		return std::string(line);
	}

	double Median(std::vector<double> v)
	{
		if (v.empty())
			return 0.0;
		std::sort(v.begin(), v.end());
		const size_t n = v.size();
		return n % 2u ? v[n / 2u] : 0.5 * (v[n / 2u - 1u] + v[n / 2u]);
	}

	using Rounds = std::vector<std::vector<double>>;   // per round, the per-frame milliseconds

	std::vector<double> Flatten(const Rounds& r)
	{
		std::vector<double> all;
		for (const std::vector<double>& v : r)
			all.insert(all.end(), v.begin(), v.end());
		return all;
	}

	double RoundSpread(const Rounds& r)
	{
		double lo = 1e300, hi = -1e300;
		for (const std::vector<double>& v : r)
		{
			const double m = Median(v);
			lo = (std::min)(lo, m);
			hi = (std::max)(hi, m);
		}
		return r.empty() ? 0.0 : hi - lo;
	}

	// The speed claim: `after` is faster than `before` by more than the measured round-to-round noise of either.
	bool FasterBeyondNoise(const Rounds& after, const Rounds& before, double* noiseOut = nullptr)
	{
		const double noise = (std::max)(RoundSpread(after), RoundSpread(before));
		if (noiseOut)
			*noiseOut = noise;
		return Median(Flatten(after)) + noise < Median(Flatten(before));
	}

	// nvidia-smi pstate / clocks of every NVIDIA GPU (one line each).
	struct ClockSample
	{
		bool ok = false;
		std::string raw;
		std::vector<std::string> pstates;
	};

	ClockSample SampleClocks()
	{
		ClockSample c;
		FILE* p = _popen("nvidia-smi --query-gpu=pstate,clocks.gr,clocks.mem --format=csv,noheader 2>NUL", "r");
		if (!p)
			return c;
		char buf[256];
		while (std::fgets(buf, sizeof buf, p))
		{
			std::string line(buf);
			while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
				line.pop_back();
			if (line.empty())
				continue;
			c.raw += (c.raw.empty() ? "" : " | ") + line;
			const std::string pstate = line.substr(0, line.find(','));
			c.pstates.push_back(pstate);
		}
		const int rc = _pclose(p);
		c.ok = rc == 0 && !c.pstates.empty();
		for (const std::string& s : c.pstates)
			c.ok = c.ok && s.size() >= 2 && s[0] == 'P';
		return c;
	}

	struct DispatchGuard
	{
		pl_dispatch dispatch = nullptr;
		explicit DispatchGuard(pl_dispatch d) : dispatch(d) {}
		~DispatchGuard()
		{
			if (dispatch)
				pl_dispatch_destroy(&dispatch);
		}
		DispatchGuard(const DispatchGuard&) = delete;
		DispatchGuard& operator=(const DispatchGuard&) = delete;
	};

	struct TexGuard
	{
		pl_gpu gpu = nullptr;
		pl_tex tex = nullptr;
		TexGuard(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
		~TexGuard()
		{
			if (tex && gpu)
				pl_tex_destroy(gpu, &tex);
		}
		TexGuard(const TexGuard&) = delete;
		TexGuard& operator=(const TexGuard&) = delete;
	};

	// One lane-form Splitter with its own output targets (the kernel's layout) and one timer per step.
	struct Lane
	{
		pl_gpu gpu = nullptr;
		StatsVariant variant = StatsVariant::Auto;
		bool compact = false;
		GrainSplit::Gpu::Splitter sp;
		GrainSplit::Gpu::Options o;
		VpSkeleton::PlTexBackend backend;
		std::vector<pl_tex> outs;
		pl_timer timers[kSteps] = {};
		Rounds stats, frame;

		Lane(pl_gpu g, Storage requested, StatsVariant v, VpSkeleton::Dims dims) : gpu(g), variant(v), backend(g)
		{
			const VpLaneProducts::GrainSplitKernel kernel(requested);
			const VpSkeleton::ProductTexLayout layout = kernel.Layout(dims);
			for (size_t i = 0; i < layout.terms.size(); ++i)
				outs.push_back(backend.Create(layout.ShapeOf(i, dims)));
			compact = kernel.Granted() == Storage::Compact;
			o.storage = kernel.Granted();
			o.arena = nullptr;
			o.statsVariant = v;
			if (outs.size() == (compact ? 3u : 2u))
			{
				o.targets.split = outs[0];
				o.targets.splitB = compact ? outs[1] : nullptr;
				o.targets.blocks = outs[compact ? 2 : 1];
			}
			for (uint32_t s = 0; s < kSteps; ++s)
				timers[s] = pl_timer_create(gpu);
			stats.resize(kRounds);
			frame.resize(kRounds);
		}
		~Lane()
		{
			sp.Release(gpu);
			for (pl_tex& t : outs)
				backend.Destroy(t);
			for (uint32_t s = 0; s < kSteps; ++s)
				pl_timer_destroy(gpu, &timers[s]);
		}
		Lane(const Lane&) = delete;
		Lane& operator=(const Lane&) = delete;

		bool Ready() const
		{
			bool ok = o.targets.split && o.targets.blocks && (!compact || o.targets.splitB);
			for (uint32_t s = 0; s < kSteps; ++s)
				ok = ok && timers[s];
			return ok;
		}

		// One frame (all steps), its STATS and whole-frame device milliseconds and the STATS variant reported.
		bool Frame(pl_dispatch d, pl_tex plane, int B, double scale, const GrainSplit::Params& law, uint64_t seq,
			double* statsMs, double* frameMs, StatsPath* path, std::string* error)
		{
			o.seq = seq;
			for (uint32_t s = 0; s < kSteps; ++s)
			{
				o.timer = timers[s];
				if (!sp.Step(gpu, d, plane, 0, VpLaneProducts::GrainSplitKernel::CodeUnit(), scale, B, law, o, s))
				{
					*error = sp.LastError();
					return false;
				}
			}
			*path = sp.LastStatsPath();
			pl_gpu_finish(gpu);
			double sum = 0.0;
			for (uint32_t s = 0; s < kSteps; ++s)
			{
				uint64_t ns = 0, acc = 0;
				while ((ns = pl_timer_query(gpu, timers[s])) != 0)
					acc += ns;
				const double ms = static_cast<double>(acc) / 1.0e6;
				if (s == kStatsStep)
					*statsMs = ms;
				sum += ms;
			}
			*frameMs = sum;
			return true;
		}
	};
}

TEST_CLASS(GrainSplitFastPathTimingTests)
{
public:
	BEGIN_TEST_METHOD_ATTRIBUTE(LaneStats4KWhole32FasterThanChunkedAtSteadyClocks)
		TEST_METHOD_ATTRIBUTE(L"Category", L"Bench")
	END_TEST_METHOD_ATTRIBUTE()
	TEST_METHOD(LaneStats4KWhole32FasterThanChunkedAtSteadyClocks)
	{
		using namespace GrainSplitFastPathTimingNs;
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Bench,
			"LaneStats4KWhole32FasterThanChunkedAtSteadyClocks",
			HardwarePrerequisites::BenchOptedIn(), "set VP_TEST_BENCH=1"))
			return;
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu,
			"LaneStats4KWhole32FasterThanChunkedAtSteadyClocks",
			ExtendedRangeGpuProbe::OnHardwareGpu(), "needs VP_TEST_GPU=hardware"))
			return;

		// The comparison itself, on fixed numbers (independent of the GPU): a clear gap passes, a gap inside the noise and a
		// null difference do not.
		{
			const Rounds slow = { { 10.0, 10.2 }, { 10.1, 10.3 } }, fast = { { 7.0, 7.1 }, { 7.2, 7.1 } };
			const Rounds marginal = { { 10.0, 10.2 }, { 10.1, 10.2 } };   // median 10.15 + noise 0.1 is not below 10.15
			Assert::IsTrue(FasterBeyondNoise(fast, slow), L"comparison: a gap far above the round spread is faster");
			Assert::IsFalse(FasterBeyondNoise(marginal, slow), L"comparison: a gap inside the round spread is not faster");
			Assert::IsFalse(FasterBeyondNoise(slow, slow), L"comparison: identical timings are not faster");
		}

		TargetLutGpuFixture fixture;
		Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo hardware test device");
		pl_gpu gpu = fixture.Gpu();
		DispatchGuard dispatchGuard(pl_dispatch_create(gpu->log, gpu));
		pl_dispatch dispatch = dispatchGuard.dispatch;
		Assert::IsNotNull(dispatch, L"dispatch");

		// The 4K lane pairing, derived from the lane law.
		const int w = 3840, h = 2160;
		const int B = RegionEvidence::BlockSizeFor(h);
		const double scale = double(B) / 16.0;
		GrainSplit::Params law = GrainSplit::DefaultParams();
		law.sourceBits = VpLaneProducts::GrainSplitKernel::SourceBits();
		Assert::AreEqual(32, B, L"the lane law gives B 32 at 2160 lines");
		Assert::IsTrue(scale == 2.0, L"the lane law gives scale 2 at 2160 lines");
		Assert::IsTrue(VpLaneProducts::GrainSplitKernel::CodeUnit() == GrainSplitV3GpuShared::kFixtureCodeUnit,
			L"the fixture upload uses the lane kernel's code unit");
		const VpSkeleton::Dims dims{ uint32_t(w), uint32_t(h) };
		const GrainSplit::Plane y = GrainSplitV3GpuShared::MakePlane(w, h, 1801u);
		TexGuard planeGuard(gpu, GrainSplitV3GpuShared::UploadLuma(gpu, y));
		pl_tex plane = planeGuard.tex;
		Assert::IsNotNull(plane, L"4K upload");

		for (Storage storage : { Storage::Compact, Storage::Full })
		{
			const std::string name = storage == Storage::Full ? "Full" : "Compact";
			const std::wstring tag = Wide("4K lane pairing " + name);
			Lane after(gpu, storage, StatsVariant::Auto, dims);
			Lane before(gpu, storage, StatsVariant::ChunkedOnly, dims);
			Lane control(gpu, storage, StatsVariant::ChunkedOnly, dims);
			Assert::IsTrue(after.Ready() && before.Ready() && control.Ready(), (tag + L": targets and timers").c_str());
			Lane* lanes[3] = { &after, &before, &control };
			const StatsPath expected[3] = { StatsPath::Whole32, StatsPath::Chunked, StatsPath::Chunked };
			const wchar_t* laneName[3] = { L"Auto", L"ChunkedOnly", L"ChunkedOnly (control)" };
			uint64_t seq = 1;
			auto runFrame = [&](int k, int round) {
				double statsMs = 0.0, frameMs = 0.0;
				StatsPath path = StatsPath::None;
				std::string error;
				const bool ok = lanes[k]->Frame(dispatch, plane, B, scale, law, seq++, &statsMs, &frameMs, &path, &error);
				Assert::IsTrue(ok, (tag + L" " + laneName[k] + L": frame failed: " + Wide(error)).c_str());
				Assert::AreEqual(static_cast<int>(expected[k]), static_cast<int>(path),
					(tag + L" " + laneName[k] + L": STATS variant of the timed kernel (2 Whole32, 1 Chunked)").c_str());
				if (round < 0)
					return;
				Assert::IsTrue(statsMs > 0.0 && frameMs >= statsMs, (tag + L" " + laneName[k] + L": device time read back").c_str());
				lanes[k]->stats[static_cast<size_t>(round)].push_back(statsMs);
				lanes[k]->frame[static_cast<size_t>(round)].push_back(frameMs);
			};

			for (int f = 0; f < kWarmFrames; ++f)
				for (int k = 0; k < 3; ++k)
					runFrame(k, -1);
			const ClockSample c0 = SampleClocks();
			Log("4K lane pairing " + name + ": clocks after warm-up (pstate, clocks.gr, clocks.mem): " + c0.raw);
			Assert::IsTrue(c0.ok, L"nvidia-smi unavailable or unreadable: steady clocks cannot be shown");
			for (int r = 0; r < kRounds; ++r)
				for (int i = 0; i < 3; ++i)
				{
					const int k = (r + i) % 3;
					for (int f = 0; f < kFramesPerRound; ++f)
						runFrame(k, r);
				}
			const ClockSample c1 = SampleClocks();
			Log("4K lane pairing " + name + ": clocks after the last round (pstate, clocks.gr, clocks.mem): " + c1.raw);
			Assert::IsTrue(c1.ok, L"nvidia-smi unavailable or unreadable: steady clocks cannot be shown");
			Assert::IsTrue(c0.pstates == c1.pstates, (tag + L": clocks not steady (pstate changed between the two samples)").c_str());

			double noise = 0.0;
			const bool faster = FasterBeyondNoise(after.stats, before.stats, &noise);
			const double mA = Median(Flatten(after.stats)), mB = Median(Flatten(before.stats)), mC = Median(Flatten(control.stats));
			const double fA = Median(Flatten(after.frame)), fB = Median(Flatten(before.frame));
			Log("4K lane pairing " + name + Fmt(": STATS median ms Whole32 %.4f, chunked %.4f (ratio %.3f), control chunked %.4f, noise %.4f",
				mA, mB, mB > 0.0 ? mA / mB : 0.0, mC, noise));
			Log("4K lane pairing " + name + Fmt(": whole-frame (7 steps) median ms Whole32 %.4f, chunked %.4f (ratio %.3f)", fA, fB,
				fB > 0.0 ? fA / fB : 0.0));
			Assert::IsFalse(FasterBeyondNoise(control.stats, before.stats), (tag + L": negative control: chunked vs chunked is not faster").c_str());
			Assert::IsFalse(FasterBeyondNoise(before.stats, control.stats), (tag + L": negative control: chunked vs chunked is not faster").c_str());
			Assert::IsTrue(faster, (tag + L": the 32x32 STATS is faster than the chunked STATS beyond the round-to-round noise").c_str());

			// No picture change: the last frame of either variant against the CPU law at the derived FP32 budget.
			auto product = [&](const Lane& l, std::vector<float>* a, std::vector<float>* b, std::vector<float>* blocks) {
				*a = GrainSplitV3GpuShared::DownloadRGBA(gpu, dispatch, l.o.targets.split);
				*b = l.compact ? GrainSplitV3GpuShared::DownloadRGBA(gpu, dispatch, l.o.targets.splitB) : std::vector<float>();
				*blocks = GrainSplitV3GpuShared::DownloadRGBA(gpu, dispatch, l.o.targets.blocks);
				Assert::IsTrue(!a->empty() && !blocks->empty() && (!l.compact || !b->empty()), (tag + L": product downloaded").c_str());
			};
			std::vector<float> aA, bA, kA, aB, bB, kB;
			product(after, &aA, &bA, &kA);
			product(before, &aB, &bB, &kB);
			size_t bitDiff = 0;
			for (size_t i = 0; i < aA.size() && i < aB.size(); ++i) bitDiff += std::memcmp(&aA[i], &aB[i], sizeof(float)) != 0 ? 1u : 0u;
			for (size_t i = 0; i < bA.size() && i < bB.size(); ++i) bitDiff += std::memcmp(&bA[i], &bB[i], sizeof(float)) != 0 ? 1u : 0u;
			for (size_t i = 0; i < kA.size() && i < kB.size(); ++i) bitDiff += std::memcmp(&kA[i], &kB[i], sizeof(float)) != 0 ? 1u : 0u;
			const GrainSplitV3GpuShared::BoundCheck rA = GrainSplitV3GpuShared::CheckAgainstCpuLaw(y, scale, B, law, after.compact, aA, bA, kA);
			const GrainSplitV3GpuShared::BoundCheck rB = GrainSplitV3GpuShared::CheckAgainstCpuLaw(y, scale, B, law, before.compact, aB, bB, kB);
			Log("4K lane pairing " + name + Fmt(": Whole32 violations %.0f of %.0f, chunked violations %.0f of %.0f, bit-differing values %.0f",
				static_cast<double>(rA.violations), static_cast<double>(rA.checked), static_cast<double>(rB.violations),
				static_cast<double>(rB.checked), static_cast<double>(bitDiff)));
			Assert::IsTrue(rA.precondition && rB.precondition, (tag + L": fixture precondition: " + Wide(rA.preconditionMiss + rB.preconditionMiss)).c_str());
			Assert::IsTrue(rA.checked > 0u && rB.checked > 0u, (tag + L": nothing checked").c_str());
			Assert::AreEqual(static_cast<size_t>(0), rA.violations, (tag + L": Whole32 vs CPU law; first: " + Wide(rA.firstViolation)).c_str());
			Assert::AreEqual(static_cast<size_t>(0), rB.violations, (tag + L": chunked vs CPU law; first: " + Wide(rB.firstViolation)).c_str());
		}
	}
};
