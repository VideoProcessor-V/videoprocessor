// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Skeleton S6/S7 lane products (src/VP-V/modules/input/source_analysis/lane/): P1 half luma, P4
// source stats and the event classifier, the P4 walk either/or, the generic GPU-compute lane job,
// the non-blocking P5 readback ring, and two S7 key tests (VRAM drop order, precomputed cut-aligned
// engage with the cascade). CPU only.

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/modules/input/signal/DvTunnelTapLaw.h>
#include <VP-V/modules/input/signal/VpvDolbyVisionTunnelFormatter.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuJobs.h>
#include <VP-V/modules/input/source_analysis/lane/LaneReadback.h>
#include <VP-V/modules/input/source_analysis/lane/P1EngineHalf.h>
#include <VP-V/modules/input/source_analysis/lane/shared/HalfLuma.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/MotionValidity.h>
#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/tests/SyntheticAnalysisFrames.h>
#ifdef small
#undef small
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace LaneProductsTestsNs
{
	using namespace VpSkeleton;
	using namespace VpLaneProducts;
	using VpIndicator::Bit;
	using VpIndicator::Indicator;
	using VpIndicator::Stamp;
	using VpResync::Cause;

	constexpr uint32_t kHuge = 0xFFFFFFFFu;

	struct Rng {
		uint32_t s;
		explicit Rng(uint32_t seed) : s(seed) {}
		uint32_t Next()
		{
			s = s * 1664525u + 1013904223u;
			return s >> 8;
		}
	};

	struct Frame {
		uint32_t w = 0, h = 0, stride = 0;
		std::vector<uint16_t> px;
		SourceFrameView View(uint8_t shift) const
		{
			SourceFrameView v;
			v.seq = 1;
			v.luma = px.data();
			v.width = w;
			v.height = h;
			v.strideSamples = stride;
			v.msbShift = shift;
			return v;
		}
	};

	Frame MakeFrame(uint32_t w, uint32_t h, uint32_t stride, uint32_t seed, uint32_t rawMax)
	{
		Frame f;
		f.w = w;
		f.h = h;
		f.stride = stride;
		f.px.resize(size_t(stride) * h);
		Rng r(seed);
		for (uint16_t& p : f.px)
			p = uint16_t(r.Next() % (rawMax + 1u));
		return f;
	}

	uint32_t Clamp(uint32_t v, uint32_t hi) { return v < hi ? v : hi - 1u; }

	std::vector<uint16_t> RefHalf(const Frame& f, uint8_t shift)
	{
		const uint32_t hw = (f.w + 1u) / 2u, hh = (f.h + 1u) / 2u;
		std::vector<uint16_t> out(size_t(hw) * hh);
		for (uint32_t y = 0; y < hh; ++y)
			for (uint32_t x = 0; x < hw; ++x) {
				uint32_t sum = 2u;
				for (uint32_t dy = 0; dy < 2u; ++dy)
					for (uint32_t dx = 0; dx < 2u; ++dx)
						sum += uint16_t(f.px[size_t(Clamp(2u * y + dy, f.h)) * f.stride + Clamp(2u * x + dx, f.w)] << shift);
				out[size_t(y) * hw + x] = uint16_t(sum >> 2);
			}
		return out;
	}

	std::vector<uint16_t> RefQuarter(const std::vector<uint16_t>& half, uint32_t hw, uint32_t hh)
	{
		const uint32_t qw = (hw + 1u) / 2u, qh = (hh + 1u) / 2u;
		std::vector<uint16_t> out(size_t(qw) * qh);
		for (uint32_t y = 0; y < qh; ++y)
			for (uint32_t x = 0; x < qw; ++x) {
				uint32_t sum = 2u;
				for (uint32_t dy = 0; dy < 2u; ++dy)
					for (uint32_t dx = 0; dx < 2u; ++dx)
						sum += half[size_t(Clamp(2u * y + dy, hh)) * hw + Clamp(2u * x + dx, hw)];
				out[size_t(y) * qw + x] = uint16_t(sum >> 2);
			}
		return out;
	}

	// Runs the P1 producer to Done; the number of chunks goes to *chunks.
	std::vector<uint8_t> RunHalf(const Frame& f, uint8_t shift, uint32_t budgetUs, std::function<uint64_t()> clock,
		int* chunks = nullptr)
	{
		const SourceFrameView view = f.View(shift);
		const Dims d{ f.w, f.h };
		std::vector<uint8_t> out(HalfLumaBytes(d), 0xCD);
		HalfLumaProducer p(clock);
		LaneJobContext job;
		job.source = &view;
		job.out = out.data();
		job.outBytes = out.size();
		Assert::IsTrue(p.Begin(job), L"begin");
		int n = 0;
		ChunkResult r = ChunkResult::More;
		while (r == ChunkResult::More && n < 100000) {
			r = p.RunChunk(job, budgetUs);
			++n;
		}
		Assert::IsTrue(r == ChunkResult::Done, L"half luma reaches Done");
		if (chunks)
			*chunks = n;
		return out;
	}

	std::vector<uint8_t> RunStats(const std::vector<uint8_t>& half, Dims d, uint32_t budgetUs,
		std::function<uint64_t()> clock)
	{
		std::vector<uint8_t> out(kStatsBytes, 0xCD);
		SourceStatsProducer p(d, clock);
		LaneJobContext job;
		job.inputData[0] = half.data();
		job.out = out.data();
		job.outBytes = out.size();
		Assert::IsTrue(p.Begin(job), L"begin");
		int n = 0;
		ChunkResult r = ChunkResult::More;
		while (r == ChunkResult::More && n < 100000) {
			r = p.RunChunk(job, budgetUs);
			++n;
		}
		Assert::IsTrue(r == ChunkResult::Done, L"stats reach Done");
		return out;
	}

	SourceStatsRecord StatsOfHalf(const std::vector<uint16_t>& half, uint32_t hw, uint32_t hh)
	{
		std::vector<uint8_t> buf(kStatsBytes);
		Assert::IsTrue(ComputeSourceStats(reinterpret_cast<const uint8_t*>(half.data()), Dims{ hw * 2u, hh * 2u },
			buf.data(), buf.size()), L"stats");
		SourceStatsRecord rec;
		Assert::IsTrue(ReadSourceStats(buf.data(), buf.size(), &rec), L"read");
		return rec;
	}

	// ---- fakes ----

	class FakeDispatcher : public IGpuDispatcher {
	public:
		std::vector<std::pair<uint32_t, uint32_t>> chunks;
		uint32_t failAt = ~0u;
		bool Dispatch(const LaneJobContext&, uint32_t chunk, uint32_t chunkCount) override
		{
			if (chunk == failAt)
				return false;
			chunks.push_back(std::make_pair(chunk, chunkCount));
			return true;
		}
		bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
	};

	class FakeReadback : public IReadbackDevice {
	public:
		std::vector<char> done;
		std::vector<std::vector<uint8_t>> data;
		bool busy = false;
		int mapCalls = 0, unmaps = 0, copies = 0;
		explicit FakeReadback(size_t n) : done(n, 0), data(n, std::vector<uint8_t>(16, 0)) {}
		bool CopyToStaging(ProductId, uint64_t seq, int i) override
		{
			++copies;
			data[size_t(i)].assign(16, uint8_t(seq));
			done[size_t(i)] = 0;
			return true;
		}
		bool QueryDone(int i) override { return done[size_t(i)] != 0; }
		const void* MapNoWait(int i, size_t* bytes) override
		{
			++mapCalls;
			if (busy)
				return nullptr;
			*bytes = data[size_t(i)].size();
			return data[size_t(i)].data();
		}
		void Unmap(int) override { ++unmaps; }
	};

	// ---- the S7 cascade registry: P0-like (cpu, reads the re-base axis) and P6-like (reads P0) ----

	Registry CascadeRegistry()
	{
		using namespace VpIndicator;
		std::vector<ProductDecl> d;
		d.push_back(detail::Make(0, "p0like", "p0like", Backend::Cpu, 0, Tier::T0,
			Bit(kFull) | Bit(kRebaseH), Bit(kSettingsRebase)));
		d.push_back(detail::Make(1, "p6like", "p6like", Backend::GpuCompute, 0, Tier::T1,
			Bit(kFull) | Bit(kContinuity), 0));
		detail::AddInput(d[1], 0, 0);
		for (ProductDecl& p : d)
			p.size.fixedBytes = 64;
		return Registry(std::move(d));
	}

	struct Cascade {
		Graph graph;
		SlotTable table;
		Indicator ind;
		uint64_t fills = 0;

		Cascade() : graph(Build()), table(graph), ind(5, 64) {}

		static Graph Build()
		{
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, 1);
			GraphSettings gs;
			gs.dims.width = 64;
			gs.dims.height = 64;
			gs.renderAhead = 0;
			gs.laneLead = 1;
			return BuildGraph(CascadeRegistry(), { c }, gs);
		}

		PublishResult Lane(ProductId p, uint64_t seq)
		{
			SlotSet& s = *table.Find(p);
			LaneTicket t;
			Assert::IsTrue(s.Claim(seq, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed, L"claim");
			Header& h = s.LaneHeader(t);
			LaneInputs pins;
			Assert::IsTrue(table.LaneAncestors(p, seq, h, pins), L"ancestors");
			h.honoured = ind.StampOf(seq);
			const PublishResult r = s.Publish(t);
			pins.Unpin();
			return r;
		}

		const std::vector<ProductFrameResult>& Resolve(uint64_t seq)
		{
			const Stamp st = ind.Seal(seq);
			return table.Resolve(seq, st, [this](const Node&, uint64_t, int, Header&, uint32_t) {
				++fills;
				return true;
			});
		}
	};

	TEST_CLASS(LaneProductsTests)
	{
	public:
		TEST_METHOD(HalfLumaLayoutAndValues)
		{
			const ProductDecl& decl = FirstProducts().Get(kP1HalfLuma);
			const Dims dims[] = { { 1, 1 }, { 2, 2 }, { 3, 5 }, { 7, 9 }, { 16, 16 }, { 1920, 1080 }, { 1921, 1081 },
				{ 3840, 2160 }, { 7680, 4320 }, { 1, 4320 }, { 7680, 1 } };
			for (const Dims& d : dims)
				Assert::IsTrue(HalfLumaBytes(d) == BytesOf(decl.size, d), L"layout == BytesOf");
			Assert::IsTrue(HalfLumaBytes(Dims{ 1, 1 }) == 6u, L"1x1: half R16 + quarter R16 + engine8 half + engine8 quarter");

			const Dims small[] = { { 1, 1 }, { 2, 2 }, { 3, 5 }, { 7, 9 }, { 16, 16 }, { 33, 17 }, { 64, 3 } };
			for (const Dims& d : small)
				for (uint8_t shift : { uint8_t(0), uint8_t(6) }) {
					const Frame f = MakeFrame(d.width, d.height, d.width + 5u, d.width * 31u + d.height,
						shift == 0 ? 65535u : 1023u);
					std::vector<uint8_t> out(HalfLumaBytes(d), 0xCD);
					Assert::IsTrue(ComputeHalfLuma(f.View(shift), out.data(), out.size()), L"compute");
					const uint32_t hw = (d.width + 1u) / 2u, hh = (d.height + 1u) / 2u;
					const std::vector<uint16_t> half = RefHalf(f, shift);
					const std::vector<uint16_t> quarter = RefQuarter(half, hw, hh);
					Assert::IsTrue(std::memcmp(out.data(), half.data(), half.size() * 2u) == 0, L"half plane");
					Assert::IsTrue(std::memcmp(out.data() + half.size() * 2u, quarter.data(), quarter.size() * 2u) == 0,
						L"quarter plane");
				}
			// A short buffer and an invalid view are refused.
			const Frame f = MakeFrame(8, 8, 8, 1, 65535u);
			std::vector<uint8_t> shortBuf(HalfLumaBytes(Dims{ 8, 8 }) - 1u);
			Assert::IsFalse(ComputeHalfLuma(f.View(0), shortBuf.data(), shortBuf.size()), L"short buffer");
			Assert::IsFalse(ComputeHalfLuma(SourceFrameView(), shortBuf.data(), shortBuf.size()), L"invalid view");
		}

		TEST_METHOD(ChunkingIndependenceAndOneShotEquality)
		{
			const Frame f = MakeFrame(75, 59, 80, 77, 65535u);
			const Dims d{ f.w, f.h };
			std::vector<uint8_t> oneShot(HalfLumaBytes(d));
			Assert::IsTrue(ComputeHalfLuma(f.View(0), oneShot.data(), oneShot.size()), L"one shot");

			uint64_t t = 0;
			auto clock = [&t]() { t += 7; return t; };
			int chunksSmall = 0, chunksHuge = 0;
			const std::vector<uint8_t> a = RunHalf(f, 0, 1, nullptr, &chunksSmall);
			const std::vector<uint8_t> b = RunHalf(f, 0, 13, clock);
			const std::vector<uint8_t> c = RunHalf(f, 0, kHuge, nullptr, &chunksHuge);
			Assert::IsTrue(a == oneShot && b == oneShot && c == oneShot, L"P1 identical for any chunking");
			Assert::IsTrue(chunksSmall > chunksHuge && chunksHuge == 2, L"the budget decides only the chunk count");

			std::vector<uint8_t> statsOne(kStatsBytes);
			Assert::IsTrue(ComputeSourceStats(oneShot.data(), d, statsOne.data(), statsOne.size()), L"stats one shot");
			t = 0;
			const std::vector<uint8_t> s1 = RunStats(oneShot, d, 1, nullptr);
			const std::vector<uint8_t> s2 = RunStats(oneShot, d, 13, clock);
			const std::vector<uint8_t> s3 = RunStats(oneShot, d, kHuge, nullptr);
			Assert::IsTrue(s1 == statsOne && s2 == statsOne && s3 == statsOne, L"P4 identical for any chunking");
		}

		TEST_METHOD(SourceStatsRecordContents)
		{
			// Constant frame.
			Frame flat;
			flat.w = 64;
			flat.h = 64;
			flat.stride = 64;
			flat.px.assign(64u * 64u, 40000);
			const Dims d{ 64, 64 };
			std::vector<uint8_t> half(HalfLumaBytes(d));
			Assert::IsTrue(ComputeHalfLuma(flat.View(0), half.data(), half.size()), L"half");
			std::vector<uint8_t> a(kStatsBytes), b(kStatsBytes);
			Assert::IsTrue(ComputeSourceStats(half.data(), d, a.data(), a.size()), L"stats a");
			Assert::IsTrue(ComputeSourceStats(half.data(), d, b.data(), b.size()), L"stats b");
			Assert::IsTrue(a == b, L"deterministic");
			SourceStatsRecord rec;
			Assert::IsTrue(ReadSourceStats(a.data(), a.size(), &rec), L"read");
			Assert::IsTrue(rec.version == kStatsVersion && rec.halfWidth == 32u && rec.halfHeight == 32u, L"header");
			uint64_t sum = 0;
			for (uint32_t i = 0; i < kStatsHistBins; ++i)
				sum += rec.hist[i];
			Assert::IsTrue(sum == 32u * 32u && rec.pixelCount == 1024u, L"histogram sums to the half pixels");
			Assert::IsTrue(rec.mean == 40000u && rec.minCode == 40000u && rec.maxCode == 40000u, L"flat mean/min/max");
			// Unit v2 (2026-11-21 precision fix): the exact sample value. v1 gave the bin centre 40032, above maxCode 40000.
			Assert::IsTrue(rec.p01 == 40000u && rec.p50 == 40000u && rec.p99 == 40000u, L"flat percentiles");
			Assert::IsTrue(rec.grain == 0u, L"flat frame has no grain");
			Assert::IsTrue(rec.rectFound == 0u && rec.rectX1 == 32u && rec.rectY1 == 32u, L"no evidence: whole plane");
			for (size_t i = sizeof(SourceStatsRecord); i < a.size(); ++i)
				Assert::IsTrue(a[i] == 0, L"the rest of the buffer is zero");

			// Percentile order on a ramp: values 0..65535 across the width.
			Frame ramp;
			ramp.w = 256;
			ramp.h = 8;
			ramp.stride = 256;
			ramp.px.resize(256u * 8u);
			for (uint32_t y = 0; y < 8; ++y)
				for (uint32_t x = 0; x < 256; ++x)
					ramp.px[size_t(y) * 256 + x] = uint16_t(x * 257u);
			const Dims rd{ 256, 8 };
			std::vector<uint8_t> rh(HalfLumaBytes(rd)), rs(kStatsBytes);
			Assert::IsTrue(ComputeHalfLuma(ramp.View(0), rh.data(), rh.size()), L"ramp half");
			Assert::IsTrue(ComputeSourceStats(rh.data(), rd, rs.data(), rs.size()), L"ramp stats");
			SourceStatsRecord rr;
			Assert::IsTrue(ReadSourceStats(rs.data(), rs.size(), &rr), L"ramp read");
			Assert::IsTrue(rr.p01 < rr.p50 && rr.p50 < rr.p99, L"percentiles ordered");
			Assert::IsTrue(rr.p50 > 28000u && rr.p50 < 37000u, L"median near the middle of the ramp");
			Assert::IsTrue(rr.minCode <= rr.p01 && rr.p99 <= (rr.maxCode | 63u), L"percentiles inside min..max");

			// Letterboxed synthetic frame: picture rows 24..71 of 96, bars black.
			Frame lb;
			lb.w = 128;
			lb.h = 96;
			lb.stride = 128;
			lb.px.assign(128u * 96u, 0);
			Rng r(5);
			for (uint32_t y = 24; y < 72; ++y)
				for (uint32_t x = 0; x < 128; ++x)
					lb.px[size_t(y) * 128 + x] = uint16_t(29000u + r.Next() % 2000u);
			const Dims ld{ 128, 96 };
			std::vector<uint8_t> lh(HalfLumaBytes(ld)), ls(kStatsBytes);
			Assert::IsTrue(ComputeHalfLuma(lb.View(0), lh.data(), lh.size()), L"letterbox half");
			Assert::IsTrue(ComputeSourceStats(lh.data(), ld, ls.data(), ls.size()), L"letterbox stats");
			SourceStatsRecord lr;
			Assert::IsTrue(ReadSourceStats(ls.data(), ls.size(), &lr), L"letterbox read");
			Assert::IsTrue(lr.rectFound == 1u, L"rect found");
			Assert::IsTrue(lr.rectY0 == 12u && lr.rectY1 == 36u, L"rect rows = the picture rows on the half plane");
			Assert::IsTrue(lr.rectX0 == 0u && lr.rectX1 == 64u, L"rect cols = the full width");

			// Grain: noise above flat.
			Frame noise = MakeFrame(128, 128, 128, 9, 65535u);
			const Dims nd{ 128, 128 };
			std::vector<uint8_t> nh(HalfLumaBytes(nd)), ns(kStatsBytes);
			Assert::IsTrue(ComputeHalfLuma(noise.View(0), nh.data(), nh.size()), L"noise half");
			Assert::IsTrue(ComputeSourceStats(nh.data(), nd, ns.data(), ns.size()), L"noise stats");
			SourceStatsRecord nr;
			Assert::IsTrue(ReadSourceStats(ns.data(), ns.size(), &nr), L"noise read");
			Assert::IsTrue(nr.grain > 1000u && nr.grain > rec.grain, L"noise has more grain than flat");
		}

		TEST_METHOD(EventClassification)
		{
			const uint32_t hw = 64, hh = 64;
			Rng r(11);
			std::vector<uint16_t> A(size_t(hw) * hh), faded(A.size()), narrow(A.size()), bright(A.size());
			for (size_t i = 0; i < A.size(); ++i) {
				A[i] = uint16_t(20000u + r.Next() % 20000u);
				faded[i] = uint16_t(uint32_t(A[i]) * 95u / 100u);
				narrow[i] = uint16_t(5000u + r.Next() % 2000u);
				bright[i] = uint16_t(A[i] + 20000u);
			}
			const SourceStatsRecord a = StatsOfHalf(A, hw, hh);
			const SourceStatsRecord f = StatsOfHalf(faded, hw, hh);
			const SourceStatsRecord n = StatsOfHalf(narrow, hw, hh);
			const SourceStatsRecord s = StatsOfHalf(bright, hw, hh);

			EventSignals e = ClassifyEvents(a, a, true, false);
			Assert::IsTrue(e.cut && e.cutPossible, L"FULL between: cut");
			e = ClassifyEvents(a, a, false, true);
			Assert::IsTrue(!e.cut && e.cutPossible && !e.fade && !e.flash && e.histDistance == 0u, L"continuity slip: cutPossible");
			e = ClassifyEvents(a, a, false, false);
			Assert::IsTrue(!e.cut && !e.cutPossible && !e.fade && !e.flash, L"identical frames: nothing");
			e = ClassifyEvents(a, n, false, false);
			Assert::IsTrue(e.cut && !e.flash && !e.fade, L"histogram jump: cut");
			e = ClassifyEvents(a, f, false, false);
			Assert::IsTrue(e.fade && !e.cut && !e.flash, L"gradual mean ramp: fade");
			e = ClassifyEvents(a, s, false, false);
			Assert::IsTrue(e.flash && !e.cut, L"spike up: flash");
			e = ClassifyEvents(s, a, false, false);
			Assert::IsTrue(e.flash && !e.cut, L"spike back down: flash");
		}

		TEST_METHOD(WalkSourceEitherOr)
		{
			Assert::IsTrue(ParseWalkSource(nullptr) == WalkSource::Original, L"null");
			Assert::IsTrue(ParseWalkSource("") == WalkSource::Original, L"empty");
			Assert::IsTrue(ParseWalkSource("original") == WalkSource::Original, L"original");
			Assert::IsTrue(ParseWalkSource("lane") == WalkSource::Lane, L"lane");
			Assert::IsTrue(ParseWalkSource("LANE") == WalkSource::Lane, L"case-insensitive");
			Assert::IsTrue(ParseWalkSource("lanes") == WalkSource::Original, L"unknown stays original");
			Assert::IsTrue(ParseWalkSource("la") == WalkSource::Original, L"prefix is not lane");
			Assert::IsTrue(EffectiveWalk(WalkSource::Original, true) == WalkSource::Original, L"O,avail");
			Assert::IsTrue(EffectiveWalk(WalkSource::Original, false) == WalkSource::Original, L"O,none");
			Assert::IsTrue(EffectiveWalk(WalkSource::Lane, true) == WalkSource::Lane, L"L,avail");
			Assert::IsTrue(EffectiveWalk(WalkSource::Lane, false) == WalkSource::Original, L"L,none: falls back");
		}

		TEST_METHOD(ChunkPlanAndComputeJob)
		{
			const uint32_t rowsList[] = { 0, 1, 7, 64, 1080, 4320 };
			const double predicted[] = { 0.0, 0.5, 3.0, 40.0 };
			const uint32_t caps[] = { 0, 100, 500, 2000, kHuge };
			for (uint32_t rows : rowsList)
				for (double pm : predicted)
					for (uint32_t cap : caps) {
						const ChunkPlan p = PlanChunks(rows, pm, cap);
						Assert::IsTrue(p.chunkCount >= 1u, L"at least one chunk");
						Assert::IsTrue(p.chunkCount <= (rows == 0u ? 1u : rows), L"at most rows chunks");
						if (rows > 0) {
							Assert::IsTrue(uint64_t(p.rowsPerChunk) * p.chunkCount >= rows, L"covers every row");
							Assert::IsTrue(uint64_t(p.rowsPerChunk) * (p.chunkCount - 1u) < rows, L"no empty chunk");
						}
						if (cap == kHuge || pm == 0.0)
							Assert::IsTrue(p.chunkCount == 1u, L"no reason to split");
					}
			const ChunkPlan p = PlanChunks(4320, 3.0, 500);
			Assert::IsTrue(p.chunkCount == 6u && p.rowsPerChunk == 720u, L"3 ms at a 0.5 ms cap: 6 chunks");
			const ChunkPlan q = PlanChunks(100, 100.0, 1);
			Assert::IsTrue(q.chunkCount == 100u && q.rowsPerChunk == 1u, L"clamped to one row per chunk");

			Assert::IsTrue(RowsFor(kP3AnalysisField, Dims{ 1920, 1080 }) == 135u, L"P3 rows");
			Assert::IsTrue(RowsFor(kP5MonitorTiles, Dims{ 1920, 1080 }) == 17u, L"P5 rows");
			Assert::IsTrue(RowsFor(kP6EntranceAhead, Dims{ 1920, 1080 }) == 1080u, L"P6 rows");
			Assert::IsTrue(RowsFor(kP3AnalysisField, Dims{ 7680, 4320 }) == 540u, L"P3 rows 8K");
			Assert::IsTrue(RowsFor(kP5MonitorTiles, Dims{ 7680, 4320 }) == 68u, L"P5 rows 8K");

			// The job: chunk order, Done after the last chunk.
			FakeDispatcher disp;
			GpuComputeLaneJob job(kP6EntranceAhead, &disp, []() { return 3.0; }, []() { return 500u; }, 4320);
			Assert::IsTrue(job.Product() == kP6EntranceAhead && job.ProducerSignal() == 0u, L"identity, no fence");
			LaneJobContext ctx;
			Assert::IsTrue(job.Begin(ctx), L"begin");
			int n = 0;
			ChunkResult r = ChunkResult::More;
			while (r == ChunkResult::More && n < 100) {
				r = job.RunChunk(ctx, 0);
				++n;
			}
			Assert::IsTrue(r == ChunkResult::Done && n == 6, L"Done exactly after the last chunk");
			for (size_t i = 0; i < disp.chunks.size(); ++i)
				Assert::IsTrue(disp.chunks[i].first == uint32_t(i) && disp.chunks[i].second == 6u, L"chunks in order");
			Assert::IsTrue(job.RunChunk(ctx, 0) == ChunkResult::Failed, L"no chunk past the plan");

			// Failed path.
			FakeDispatcher bad;
			bad.failAt = 2;
			GpuComputeLaneJob job2(kP3AnalysisField, &bad, []() { return 3.0; }, []() { return 500u; }, 4320);
			Assert::IsTrue(job2.Begin(ctx), L"begin 2");
			Assert::IsTrue(job2.RunChunk(ctx, 0) == ChunkResult::More, L"chunk 0");
			Assert::IsTrue(job2.RunChunk(ctx, 0) == ChunkResult::More, L"chunk 1");
			Assert::IsTrue(job2.RunChunk(ctx, 0) == ChunkResult::Failed, L"chunk 2 fails");
			Assert::IsTrue(bad.chunks.size() == 2u, L"nothing recorded for the failed chunk");
			GpuComputeLaneJob none(kP3AnalysisField, nullptr, nullptr, nullptr, 10);
			Assert::IsFalse(none.Begin(ctx), L"no dispatcher: cannot run");
		}

		// S5: Begin after an UNFINISHED job (a graph swap leaves one behind) resets all job state.
		TEST_METHOD(BeginAfterUnfinishedJobGivesCorrectBytes)
		{
			const Frame a = MakeFrame(64, 48, 64, 11u, 0xFFFFu);
			const Frame b = MakeFrame(64, 48, 64, 22u, 0xFFFFu);
			const SourceFrameView va = a.View(0);
			const SourceFrameView vb = b.View(0);
			const Dims d{ 64, 48 };
			std::vector<uint8_t> outA(HalfLumaBytes(d), 0xCD);
			std::vector<uint8_t> outB(HalfLumaBytes(d), 0xCD);
			HalfLumaProducer p;
			LaneJobContext ja;
			ja.source = &va;
			ja.out = outA.data();
			ja.outBytes = outA.size();
			Assert::IsTrue(p.Begin(ja), L"begin A");
			Assert::IsTrue(p.RunChunk(ja, 1) == ChunkResult::More, L"A unfinished");
			LaneJobContext jb;
			jb.source = &vb;
			jb.out = outB.data();
			jb.outBytes = outB.size();
			Assert::IsTrue(p.Begin(jb), L"begin B after the unfinished A");
			ChunkResult r = ChunkResult::More;
			for (int n = 0; r == ChunkResult::More && n < 100000; ++n)
				r = p.RunChunk(jb, 1);
			Assert::IsTrue(r == ChunkResult::Done, L"B done");
			std::vector<uint8_t> ref(HalfLumaBytes(d), 0);
			Assert::IsTrue(ComputeHalfLuma(vb, ref.data(), ref.size()), L"reference");
			Assert::IsTrue(outB == ref, L"B's bytes are correct");
		}

		// M3: the device-cost prediction of a GPU-compute job.
		TEST_METHOD(ComputeJobPredictsChunkCost)
		{
			FakeDispatcher disp;
			double ms = 3.0;
			uint32_t cap = 1000;
			GpuComputeLaneJob job(kP3AnalysisField, &disp, [&ms]() { return ms; }, [&cap]() { return cap; }, 4320);
			Assert::IsTrue(job.PredictChunkUs() == 1000u, L"before Begin: from the plan of the current inputs (3 ms / 3 chunks)");
			cap = 500;
			Assert::IsTrue(job.PredictChunkUs() == 500u, L"a smaller cap: more chunks, each <= cap");
			LaneJobContext ctx;
			Assert::IsTrue(job.Begin(ctx), L"begin");
			Assert::IsTrue(job.Plan().chunkCount == 6u && job.PredictChunkUs() == 500u, L"in a job: its own plan");
			ms = 6.0;   // inputs change mid-job: the plan in flight is unchanged
			Assert::IsTrue(job.PredictChunkUs() == 500u, L"in-flight plan kept");
			ChunkResult r = ChunkResult::More;
			while (r == ChunkResult::More)
				r = job.RunChunk(ctx, 0);
			Assert::IsTrue(job.PredictChunkUs() == 500u, L"after the job: the next job's plan (6 ms at 0.5 ms = 12 chunks)");
			ms = 0.0;
			Assert::IsTrue(job.PredictChunkUs() == 0u, L"no prediction: 0");
			VpSkeleton::ILaneProducer& base = job;
			Assert::IsTrue(base.PredictChunkUs() == 0u, L"virtual dispatch");
			HalfLumaProducer cpu;
			Assert::IsTrue(cpu.PredictChunkUs() == 0u, L"CPU producers: no device prediction");
		}

		// A cancelled job is no longer in progress: the prediction is the next job's plan again.
		TEST_METHOD(ComputeJobCancelEndsTheJob)
		{
			FakeDispatcher disp;
			double ms = 3.0;
			uint32_t cap = 1000;
			GpuComputeLaneJob job(kP3AnalysisField, &disp, [&ms]() { return ms; }, [&cap]() { return cap; }, 4320);
			LaneJobContext ctx;
			Assert::IsTrue(job.Begin(ctx), L"begin");
			Assert::IsTrue(job.PredictChunkUs() == 1000u, L"in the job's own plan");
			ms = 6.0;   // inputs change while the job is in flight
			cap = 500;
			Assert::IsTrue(job.PredictChunkUs() == 1000u, L"in-flight plan kept");
			job.Cancel(ctx);
			Assert::IsTrue(job.PredictChunkUs() == 500u, L"cancelled: the next job's plan (6 ms at 0.5 ms = 12 chunks)");
		}

		TEST_METHOD(ReadbackRingNeverBlocks)
		{
			FakeReadback dev(2);
			ReadbackRing ring(&dev, 2);
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 10), L"submit 10");
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 11), L"submit 11");
			Assert::IsFalse(ring.Submit(kP5MonitorTiles, 12), L"no staging left");
			Assert::IsTrue(ring.Counters().skippedNoStaging == 1u && dev.copies == 2, L"exhaustion counted, no copy");

			// The device is busy: Poll never maps, Take of a Copying frame never maps.
			ring.Poll();
			Assert::IsTrue(ring.StateOf(0) == ReadbackRing::State::Copying, L"still copying");
			bool called = false;
			Assert::IsFalse(ring.Take(10, [&](const void*, size_t) { called = true; }), L"not ready: nothing");
			Assert::IsTrue(!called && dev.mapCalls == 0, L"never mapped before the query is done");

			// Both done, but the map is busy (DO_NOT_WAIT): stays Ready, counted, retried.
			dev.done[0] = dev.done[1] = 1;
			ring.Poll();
			Assert::IsTrue(ring.StateOf(0) == ReadbackRing::State::Ready && ring.StateOf(1) == ReadbackRing::State::Ready, L"ready");
			dev.busy = true;
			Assert::IsFalse(ring.Take(11, [&](const void*, size_t) { called = true; }), L"map busy");
			Assert::IsTrue(!called && ring.Counters().mapBusy == 1u && dev.unmaps == 0, L"busy counted, nothing consumed");
			Assert::IsTrue(ring.StateOf(1) == ReadbackRing::State::Ready, L"stays Ready");
			dev.busy = false;
			uint8_t seen = 0;
			size_t bytes = 0;
			Assert::IsTrue(ring.Take(11, [&](const void* p, size_t n) { seen = static_cast<const uint8_t*>(p)[0]; bytes = n; }),
				L"retry succeeds");
			Assert::IsTrue(seen == 11 && bytes == 16u && dev.unmaps == 1, L"consumed seq 11, unmapped");
			Assert::IsTrue(ring.StateOf(1) == ReadbackRing::State::Free, L"taken buffer freed");
			// The older Ready result (seq 10) is stale once 11 was taken.
			Assert::IsTrue(ring.StateOf(0) == ReadbackRing::State::Free && ring.Counters().staleDropped == 1u, L"stale dropped, counted");
			Assert::IsFalse(ring.Take(10, [&](const void*, size_t) { called = true; }), L"stale frame is gone");
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 12), L"a Free buffer again");

			// Take ordering: a newer Ready taken first keeps an older Copying one.
			FakeReadback dev2(3);
			ReadbackRing ring2(&dev2, 3);
			ring2.Submit(kP5MonitorTiles, 1);
			ring2.Submit(kP5MonitorTiles, 2);
			ring2.Submit(kP5MonitorTiles, 3);
			dev2.done[2] = 1;   // only seq 3 is done
			ring2.Poll();
			Assert::IsTrue(ring2.Take(3, nullptr), L"take the done one");
			Assert::IsTrue(ring2.StateOf(0) == ReadbackRing::State::Copying && ring2.StateOf(1) == ReadbackRing::State::Copying,
				L"older copying buffers are left alone");
			Assert::IsTrue(ring2.Counters().staleDropped == 0u, L"copying is not dropped");
		}

		// S#2 (R2): ReadbackRing::HasInFlight / HasReady / HasPending track Copying -> Ready -> Free transitions
		// per sequence (with same-ring unsubmitted-sequence negative controls) and Reset() clears all slots to Free.
		TEST_METHOD(ReadbackRingTracksInFlightReadyPendingAndResetsCleanly)
		{
			FakeReadback dev(3);
			ReadbackRing ring(&dev, 3);

			// Negative control before any submit: neither seq 10 nor seq 11 is in-flight, ready, or pending.
			Assert::IsFalse(ring.HasInFlight(10u), L"initial: seq 10 not in-flight");
			Assert::IsFalse(ring.HasReady(10u), L"initial: seq 10 not ready");
			Assert::IsFalse(ring.HasPending(10u), L"initial: seq 10 not pending");

			// Submit seq 10 -> Copying (HasInFlight == true, HasReady == false, HasPending == true).
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 10u), L"submit seq 10");
			Assert::IsTrue(ring.HasInFlight(10u), L"submitted seq 10 is in-flight");
			Assert::IsFalse(ring.HasReady(10u), L"submitted seq 10 is not ready before device completes");
			Assert::IsTrue(ring.HasPending(10u), L"submitted seq 10 is pending");
			// Mandatory same-ring negative control: unsubmitted seq 11 must report false across all helpers.
			Assert::IsFalse(ring.HasInFlight(11u), L"negative control: unsubmitted seq 11 is not in-flight");
			Assert::IsFalse(ring.HasReady(11u), L"negative control: unsubmitted seq 11 is not ready");
			Assert::IsFalse(ring.HasPending(11u), L"negative control: unsubmitted seq 11 is not pending");

			// Poll while device not done: remains in-flight only.
			ring.Poll();
			Assert::IsTrue(ring.HasInFlight(10u) && !ring.HasReady(10u) && ring.HasPending(10u),
				L"still in-flight after Poll when device not done");

			// Mark device done + Poll -> Ready (HasInFlight == false, HasReady == true, HasPending == true).
			dev.done[0] = 1;
			ring.Poll();
			Assert::IsFalse(ring.HasInFlight(10u), L"done seq 10 is no longer in-flight after Poll");
			Assert::IsTrue(ring.HasReady(10u), L"done seq 10 is Ready after Poll");
			Assert::IsTrue(ring.HasPending(10u), L"Ready seq 10 remains pending until Take");
			Assert::IsFalse(ring.HasInFlight(11u) || ring.HasReady(11u) || ring.HasPending(11u),
				L"negative control: seq 11 remains absent after Poll");

			// Take(10) -> Free (HasInFlight == false, HasReady == false, HasPending == false).
			uint8_t seen = 0;
			size_t bytes = 0;
			Assert::IsTrue(ring.Take(10u, [&](const void* p, size_t n) {
				seen = static_cast<const uint8_t*>(p)[0];
				bytes = n;
			}), L"Take(10) succeeds");
			Assert::AreEqual(uint8_t(10), seen, L"Take(10) delivered seq 10 payload");
			Assert::AreEqual(size_t(16), bytes, L"Take(10) delivered 16 bytes");
			Assert::IsFalse(ring.HasInFlight(10u), L"taken seq 10 not in-flight");
			Assert::IsFalse(ring.HasReady(10u), L"taken seq 10 not ready");
			Assert::IsFalse(ring.HasPending(10u), L"taken seq 10 not pending");

			// Submit seq 12 (stays Copying) and seq 13 (completes to Ready), then Reset() -> all slots Free.
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 12u), L"submit seq 12");
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 13u), L"submit seq 13");
			dev.done[1] = 1;   // slot 1 holds seq 13
			ring.Poll();
			Assert::IsTrue(ring.HasInFlight(12u) && ring.HasPending(12u), L"pre-reset: seq 12 is Copying / pending");
			Assert::IsTrue(ring.HasReady(13u) && ring.HasPending(13u), L"pre-reset: seq 13 is Ready / pending");

			ring.Reset();
			Assert::IsFalse(ring.HasInFlight(12u), L"post-reset: seq 12 no longer in-flight");
			Assert::IsFalse(ring.HasPending(12u), L"post-reset: seq 12 no longer pending");
			Assert::IsFalse(ring.HasReady(13u), L"post-reset: seq 13 no longer ready");
			Assert::IsFalse(ring.HasPending(13u), L"post-reset: seq 13 no longer pending");
			for (size_t i = 0; i < ring.Count(); ++i)
				Assert::IsTrue(ring.StateOf(i) == ReadbackRing::State::Free, L"post-reset: every slot is State::Free");
			Assert::IsFalse(ring.Take(13u, nullptr), L"post-reset: Take(13) returns false");
			Assert::IsTrue(ring.Submit(kP5MonitorTiles, 14u) && ring.HasInFlight(14u),
				L"post-reset: ring cleanly accepts fresh submit seq 14");
		}

		TEST_METHOD(VramDropMovesP6InRenderFirst)
		{
			std::vector<ProductDecl> decls = FirstProducts().All();
			decls[kP0RebaseDecision].backend = Backend::Cpu;   // P0 laneable in this test
			const Registry reg(std::move(decls));
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kP6EntranceAhead);
			AddConsume(c, kP5MonitorTiles);
			AddConsume(c, kP4SourceStats);
			GraphSettings gs;
			gs.dims.width = 3840;
			gs.dims.height = 2160;
			gs.renderAhead = 2;
			const Graph g = BuildGraph(reg, { c }, gs);
			Assert::IsTrue(g.valid && g.Has(kP6EntranceAhead), L"graph with P6");

			constexpr uint64_t kMB = 1024ull * 1024ull;
			CardProfile big;
			big.key.luid = 3;
			big.vramBudgetBytes = 64000 * kMB;
			big.systemRamFreeBytes = 64000 * kMB;
			const TierPlan open = PlanTiers(reg, g, big, TierInput());
			Assert::IsTrue(open.Laned(kP6EntranceAhead) && open.governor.lines.empty(), L"a big card sheds nothing");
			const uint64_t total0 = open.governor.totalBytes;
			const uint64_t ring6 = g.Find(kP6EntranceAhead)->ringBytes;
			Assert::IsTrue(ring6 > 0, L"P6 has a ring");

			// A card that is short by half of P6's ring: exactly one step is needed.
			CardProfile small = big;
			small.vramBudgetBytes = uint64_t(double(total0 - ring6 / 2) / kHeadroomStart) + 1u;
			const TierPlan p = PlanTiers(reg, g, small, TierInput());
			Assert::IsTrue(p.governor.budgetBytes < total0 && p.governor.budgetBytes >= total0 - ring6, L"short by less than P6's ring");
			Assert::IsTrue(!p.Laned(kP6EntranceAhead), L"P6 is the product moved in-render");
			const TierEntry* e6 = p.Find(kP6EntranceAhead);
			Assert::IsTrue(e6 != nullptr && e6->grant == Grant::InRender && e6->why == GrantWhy::OverBudget, L"P6 over budget");
			for (const TierEntry& e : p.entries)
				if (e.tier == Tier::T0)
					Assert::IsTrue(e.grant == Grant::Lane, L"no T0 product moved before P6");
			Assert::IsTrue(p.Laned(kP5MonitorTiles), L"the cheap-per-MB T1 product keeps its lane");
			Assert::IsTrue(!p.t0OverBudget && p.governor.fits, L"nothing essential lost");
			Assert::IsTrue(p.governor.steps == 1u, L"one level step");
			bool line = false;
			for (const std::string& l : p.governor.lines)
				if (l.find("entrance output ahead") != std::string::npos
					&& l.find("computed in the render (no look-ahead)") != std::string::npos)
					line = true;
			Assert::IsTrue(line, L"the plain status line names P6 and the reduced mode");
		}

		TEST_METHOD(PrecomputedCutAlignedEngage)
		{
			const uint64_t C = 2;   // within the first claimable frames of the small rings

			// Ahead: P0 (the re-base decision) published for the cut frame C, P6 built on it.
			{
				Cascade h;
				Assert::IsTrue(h.Lane(0, C) == PublishResult::Published, L"P0 ahead");
				Assert::IsTrue(h.Lane(1, C) == PublishResult::Published, L"P6 ahead");
				const std::vector<ProductFrameResult>& r = h.Resolve(C);
				Assert::IsTrue(r[0].seal.reason == SealReason::Accepted && r[1].seal.reason == SealReason::Accepted,
					L"both sealed Accepted");
				Assert::IsTrue(!r[0].liveFilled && !r[1].liveFilled && h.fills == 0u, L"nothing live-filled");
				Assert::IsTrue(r[1].final == SealOutcome::Sealed, L"P6 at the cut frame is the ahead result");
			}

			// The render makes a different decision at C: P0 is live-filled, P6 built on the old one
			// is rejected AncestorReplaced and live-filled (the cascade).
			{
				Cascade h;
				Assert::IsTrue(h.Lane(0, C) == PublishResult::Published, L"P0 ahead");
				Assert::IsTrue(h.Lane(1, C) == PublishResult::Published, L"P6 ahead");
				h.ind.Advance(VpIndicator::kRebaseH, Cause::RebaseDecision, C);   // the decision at C changed
				const std::vector<ProductFrameResult>& r = h.Resolve(C);
				Assert::IsTrue(r[0].seal.outcome == SealOutcome::NeedsLive && r[0].seal.reason == SealReason::StampMismatch,
					L"P0 rejected: its decision changed");
				Assert::IsTrue(r[0].liveFilled, L"P0 live-filled");
				Assert::IsTrue(r[1].seal.outcome == SealOutcome::NeedsLive && r[1].seal.reason == SealReason::AncestorReplaced,
					L"P6 rejected AncestorReplaced");
				Assert::IsTrue(r[1].liveFilled && r[1].final == SealOutcome::Sealed, L"P6 live-filled");
				Assert::IsTrue(h.fills == 2u, L"exactly the cascade: two live fills");
			}
		}
	};
}

// U3 (shared half-luma unit): the lane's P1 producer now calls VpUnit::HalfLuma. The frozen copies below are the private
// implementations it replaced; the product bytes must be identical.
namespace HalfLumaUnitTestsNs
{
	using namespace VpSkeleton;
	using LaneProductsTestsNs::Frame;
	using LaneProductsTestsNs::MakeFrame;

	inline void OldHalfLumaRows(const SourceFrameView& v, uint16_t* half, uint32_t rowBegin, uint32_t rowEnd)
	{
		const uint32_t hw = (v.width + 1u) / 2u;
		const uint32_t hh = (v.height + 1u) / 2u;
		if (rowEnd > hh)
			rowEnd = hh;
		for (uint32_t y = rowBegin; y < rowEnd; ++y) {
			const uint32_t y0 = 2u * y;
			const uint32_t y1 = std::min(y0 + 1u, v.height - 1u);
			const uint16_t* r0 = v.luma + size_t(y0) * v.strideSamples;
			const uint16_t* r1 = v.luma + size_t(y1) * v.strideSamples;
			uint16_t* dst = half + size_t(y) * hw;
			for (uint32_t x = 0; x < hw; ++x) {
				const uint32_t x0 = 2u * x;
				const uint32_t x1 = std::min(x0 + 1u, v.width - 1u);
				const uint32_t a = uint32_t(uint16_t(r0[x0] << v.msbShift));
				const uint32_t b = uint32_t(uint16_t(r0[x1] << v.msbShift));
				const uint32_t c = uint32_t(uint16_t(r1[x0] << v.msbShift));
				const uint32_t d = uint32_t(uint16_t(r1[x1] << v.msbShift));
				dst[x] = uint16_t((a + b + c + d + 2u) >> 2);
			}
		}
	}

	inline void OldQuarterFromHalf(const uint16_t* half, uint32_t hw, uint32_t hh, uint16_t* quarter, uint32_t rowBegin, uint32_t rowEnd)
	{
		const uint32_t qw = (hw + 1u) / 2u;
		const uint32_t qh = (hh + 1u) / 2u;
		if (rowEnd > qh)
			rowEnd = qh;
		for (uint32_t y = rowBegin; y < rowEnd; ++y) {
			const uint32_t y0 = 2u * y;
			const uint32_t y1 = std::min(y0 + 1u, hh - 1u);
			const uint16_t* r0 = half + size_t(y0) * hw;
			const uint16_t* r1 = half + size_t(y1) * hw;
			uint16_t* dst = quarter + size_t(y) * qw;
			for (uint32_t x = 0; x < qw; ++x) {
				const uint32_t x0 = 2u * x;
				const uint32_t x1 = std::min(x0 + 1u, hw - 1u);
				dst[x] = uint16_t((uint32_t(r0[x0]) + r0[x1] + r1[x0] + r1[x1] + 2u) >> 2);
			}
		}
	}

	TEST_CLASS(HalfLumaUnitTests)
	{
	public:
		TEST_METHOD(UnitVersionAndGridMatchTheLaneProducts)
		{
			Assert::AreEqual(uint32_t(1), VpUnit::HalfLuma::kUnitVersion);
			Assert::AreEqual(VpUnit::HalfLuma::kUnitVersion, VpLaneProducts::kHalfLumaVersion, L"the lane's version is the unit's");
			for (uint32_t v : { 1u, 2u, 3u, 4u, 5u, 7u, 1080u, 1081u, 3840u, 7680u })
			{
				Assert::AreEqual((v + 1u) / 2u, VpUnit::HalfLuma::HalfDim(v));
				Assert::AreEqual((v + 3u) / 4u, VpUnit::HalfLuma::QuarterDim(v));
				Assert::AreEqual(VpUnit::HalfLuma::QuarterDim(v), VpUnit::HalfLuma::HalfDim(VpUnit::HalfLuma::HalfDim(v)), L"quarter = half of half");
			}
			Assert::IsTrue(VpUnit::HalfLuma::TotalBytes(1921, 1081) == VpLaneProducts::HalfLumaBytes(Dims{ 1921, 1081 }));
		}

		TEST_METHOD(ProductBytesAreIdenticalToTheFrozenPrivateCopy)
		{
			const Dims dims[] = { { 1, 1 }, { 2, 2 }, { 3, 5 }, { 5, 3 }, { 7, 9 }, { 16, 16 }, { 33, 17 }, { 64, 3 }, { 1, 40 }, { 41, 1 }, { 255, 129 } };
			for (const Dims& d : dims)
				for (uint8_t shift : { uint8_t(0), uint8_t(6) })
					for (uint32_t rawMax : { 1023u, 65535u })
					{
						if (shift == 6 && rawMax > 1023u) continue;
						const Frame f = MakeFrame(d.width, d.height, d.width + 3u, d.width * 17u + d.height + shift, rawMax);
						// A fully saturated frame as well as noise.
						Frame sat = f;
						std::fill(sat.px.begin(), sat.px.end(), uint16_t(shift == 6 ? 1023u : 65535u));
						const Frame* const frames[] = { &f, &sat };
						for (const Frame* fr : frames)
						{
							const uint32_t hw = (d.width + 1u) / 2u, hh = (d.height + 1u) / 2u;
							const uint32_t qw = (hw + 1u) / 2u, qh = (hh + 1u) / 2u;
							std::vector<uint16_t> half(size_t(hw) * hh), quarter(size_t(qw) * qh);
							OldHalfLumaRows(fr->View(shift), half.data(), 0, hh);
							OldQuarterFromHalf(half.data(), hw, hh, quarter.data(), 0, qh);
							std::vector<uint8_t> out(VpLaneProducts::HalfLumaBytes(d), 0xCD);
							Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(fr->View(shift), out.data(), out.size()));
							Assert::IsTrue(std::memcmp(out.data(), half.data(), half.size() * 2u) == 0, L"half plane bytes");
							Assert::IsTrue(std::memcmp(out.data() + half.size() * 2u, quarter.data(), quarter.size() * 2u) == 0, L"quarter plane bytes");
						}
					}
		}

		TEST_METHOD(EngineEightBitFinishSaturatesAndTheGlslNamesAreFixed)
		{
			using namespace VpUnit::HalfLuma;
			Assert::AreEqual(uint8_t(0), FinishEngine8(Box4(0, 0, 0, 0)));
			Assert::AreEqual(uint8_t(255), FinishEngine8(Box4(1023, 1023, 1023, 1023)), L"4092 >> 4 = 255");
			Assert::AreEqual(uint8_t(255), FinishEngine8(Box4(1023, 1023, 1023, 1023) + 100), L"clamped at 255");
			Assert::AreEqual(uint8_t(64), FinishEngine8(Box4(256, 256, 256, 256)));
			Assert::AreEqual(uint16_t(3), FinishP1(Box4(2, 3, 3, 3)));
			Assert::AreEqual(uint16_t(2), FinishP1(Box4(1, 2, 2, 2)), L"(7 + 2) >> 2");
			Assert::AreEqual(0, Tap0(0, 3));
			Assert::AreEqual(1, Tap1(0, 3));
			Assert::AreEqual(2, Tap0(1, 3));
			Assert::AreEqual(2, Tap1(1, 3), L"odd edge replicates: the second tap of the last pair is the last sample");
			Assert::AreEqual(5, Tap1(2, 6));
			const std::string g = Glsl();
			Assert::IsTrue(g.find("vpu_half_luma(sampler2D src, ivec2 q)") != std::string::npos);
			Assert::IsTrue(g.find("vpu_quarter_luma(sampler2D halfSrc, ivec2 q)") != std::string::npos);
			Assert::IsTrue(g.find("VPU_HALF_LUMA_VERSION 1") != std::string::npos);
		}

		// U3 one copy (gate-u3fix SHOULD): the three GLSL entries are folded into one generator (Detail::GlslBox). The text
		// each emits must stay byte-identical to the hand-written bodies it replaced (frozen here from HalfLuma.h at
		// 3467448f4), so every shader that splices them compiles the same source. The new mean-only entry carries the same
		// mean expression.
		TEST_METHOD(FoldedGlslEntriesAreByteIdenticalToTheFormerBodies)
		{
			using namespace VpUnit::HalfLuma;
			const std::string oldGlsl = std::string("#define VPU_HALF_LUMA_VERSION 1\n"
				"float vpu_half_luma(sampler2D src, ivec2 q)\n{\n"
				"    ivec2 hi = textureSize(src, 0) - ivec2(1);\n"
				"    ivec2 p0 = min(q * 2, hi);\n"
				"    ivec2 p1 = min(q * 2 + ivec2(1), hi);\n"
				"    float a = texelFetch(src, ivec2(p0.x, p0.y), 0).r;\n"
				"    float b = texelFetch(src, ivec2(p1.x, p0.y), 0).r;\n"
				"    float c = texelFetch(src, ivec2(p0.x, p1.y), 0).r;\n"
				"    float d = texelFetch(src, ivec2(p1.x, p1.y), 0).r;\n"
				"    return (a + b + c + d) * 0.25;\n}\n"
				"float vpu_quarter_luma(sampler2D halfSrc, ivec2 q)\n{\n"
				"    return vpu_half_luma(halfSrc, q);\n}\n");
			const std::string oldComponent = std::string("float vpu_half_luma_comp(sampler2D src, ivec2 q, int comp)\n{\n"
				"    ivec2 hi = textureSize(src, 0) - ivec2(1);\n"
				"    ivec2 p0 = min(q * 2, hi);\n"
				"    ivec2 p1 = min(q * 2 + ivec2(1), hi);\n"
				"    float a = texelFetch(src, ivec2(p0.x, p0.y), 0)[comp];\n"
				"    float b = texelFetch(src, ivec2(p1.x, p0.y), 0)[comp];\n"
				"    float c = texelFetch(src, ivec2(p0.x, p1.y), 0)[comp];\n"
				"    float d = texelFetch(src, ivec2(p1.x, p1.y), 0)[comp];\n"
				"    return (a + b + c + d) * 0.25;\n}\n");
			const std::string oldRgbaAt = std::string("vec4 vpu_half_luma_rgba_at(sampler2D src, ivec2 origin, ivec2 q)\n{\n"
				"    ivec2 hi = textureSize(src, 0) - ivec2(1);\n"
				"    ivec2 p0 = clamp(origin + q * 2, ivec2(0), hi);\n"
				"    ivec2 p1 = clamp(origin + q * 2 + ivec2(1), ivec2(0), hi);\n"
				"    vec4 a = texelFetch(src, ivec2(p0.x, p0.y), 0);\n"
				"    vec4 b = texelFetch(src, ivec2(p1.x, p0.y), 0);\n"
				"    vec4 c = texelFetch(src, ivec2(p0.x, p1.y), 0);\n"
				"    vec4 d = texelFetch(src, ivec2(p1.x, p1.y), 0);\n"
				"    return (a + b + c + d) * 0.25;\n}\n");
			Assert::IsTrue(Glsl() == oldGlsl, L"Glsl() text unchanged by the fold");
			Assert::IsTrue(GlslComponent() == oldComponent, L"GlslComponent() text unchanged by the fold");
			Assert::IsTrue(GlslRgbaAt() == oldRgbaAt, L"GlslRgbaAt() text unchanged by the fold");
			Assert::IsTrue(GlslMean4() == std::string("float vpu_half_luma_mean4(float a, float b, float c, float d)\n{\n"
				"    return (a + b + c + d) * 0.25;\n}\n"), L"the mean-only entry: same order and mean");
		}

		// U3 one copy (owner 2026-11-15, 102b U3-BOX4-VARIANT): the 4x4 variant takes over the three private 4x4 copies
		// (output-domain search LUMAQ tile + LUMAC, matcher PYRAMID_BODY). Each emitted text must be byte-identical to the
		// body it replaced (frozen here from e95832a0c), so the compiled shaders are unchanged. The sigma-delta passes are
		// also pinned whole by OutputDomainSearchTests' b5ae6eda5 + GEM-W1B MUST-1 golden.
		TEST_METHOD(Box4x4VariantIsByteIdenticalToTheFormerPrivateCopies)
		{
			using namespace VpUnit::HalfLuma;
			// DejudderWarp.cpp PYRAMID_BODY at e95832a0c.
			const std::string oldPyramid = std::string("\n"
				"ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
				"ivec2 size = imageSize(dst);\n"
				"if (p.x < size.x && p.y < size.y) {\n"
				"    ivec2 src_size = textureSize(src, 0);\n"
				"    float sum = 0.0;\n"
				"    for (int y = 0; y < 4; y++)\n"
				"        for (int x = 0; x < 4; x++)\n"
				"            sum += texelFetch(src, min(p * 4 + ivec2(x, y), src_size - ivec2(1)), 0).r;\n"
				"    imageStore(dst, p, vec4(sum / 16.0, 0.0, 0.0, 1.0));\n"
				"}\n");
			Assert::IsTrue(GlslBox4x4LevelBody() == oldPyramid, L"the matcher's pyramid step text unchanged by the move");
			// OutputDomainSearchGlsl.h LUMAC loop at e95832a0c.
			const std::string oldCoarse = std::string("    float sum = 0.0;\n"
				"    for (int y = 0; y < 4; y++)\n"
				"        for (int x = 0; x < 4; x++)\n"
				"            sum += (LUMAQ_mul * texelFetch(LUMAQ_raw, min(pos * 4 + ivec2(x, y), lq - ivec2(1)), 0)).r;\n");
			Assert::IsTrue(GlslBox4x4Sum("    ", "(LUMAQ_mul * " + GlslBox4x4Fetch("LUMAQ_raw", "pos", "lq") + ").r") == oldCoarse,
				L"the LUMAC loop text unchanged by the move");
			// OutputDomainSearchGlsl.h LUMAQ tile at e95832a0c.
			Assert::IsTrue(GlslBox4x4TileDecl() == std::string("shared float lq_tile_[4096];\n"), L"the LUMAQ tile declaration");
			const std::string oldLoad = std::string("    ivec2 base = ivec2(gl_WorkGroupID.xy) * 64;\n"
				"    for (int k = 0; k < 16; k++) {\n"
				"        int idx = int(gl_LocalInvocationIndex) + k * 256;\n"
				"        ivec2 p = min(base + ivec2(idx % 64, idx / 64), full - ivec2(1));\n"
				"        vec3 c = (HOOKED_mul * texelFetch(HOOKED_raw, p, 0)).rgb * scale;\n"
				"        lq_tile_[idx] = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
				"    }\n"
				"    memoryBarrierShared();\n"
				"    barrier();\n");
			Assert::IsTrue(GlslBox4x4TileLoad("full", "        vec3 c = (HOOKED_mul * texelFetch(HOOKED_raw, p, 0)).rgb * scale;\n",
				"dot(c, vec3(0.2126, 0.7152, 0.0722))") == oldLoad, L"the LUMAQ tile sweep text unchanged by the move");
			const std::string oldTileSum = std::string("        ivec2 local = ivec2(gl_LocalInvocationID.xy) * 4;\n"
				"        float sum = 0.0;\n"
				"        for (int y = 0; y < 4; y++)\n"
				"            for (int x = 0; x < 4; x++)\n"
				"                sum += lq_tile_[(local.y + y) * 64 + local.x + x];\n");
			Assert::IsTrue(GlslBox4x4TileSum("        ") == oldTileSum, L"the LUMAQ tile sum text unchanged by the move");
			Assert::AreEqual(std::string("sum / 16.0"), std::string(kGlslBox4x4Mean), L"the finish: sum / 16.0");
		}
	};

	// C2 (doc 91 D5, the ONE MSB-align law): SourceFrameView::MsbAlign / Row16 (core/LaneInterfaces.h) are bit-identical to the
	// two private expressions they replaced: UploadTapRows' uint16_t(uint32_t(src[x]) << shift) and HalfLumaRows'
	// uint16_t(r0[x0] << v.msbShift) (int promotion, then truncation). Every shift the lane meets, full 16-bit raw values (the
	// truncation), a stride wider than the row, x0 > 0 and n < width; HalfLumaRows against a reference written with the old form.
	TEST_CLASS(MsbAlignLawTests)
	{
	public:
		TEST_METHOD(MsbAlignAndRow16EqualTheExpressionsTheyReplaced)
		{
			const uint32_t width = 13, height = 5, stride = 19;
			std::vector<uint16_t> luma(size_t(stride) * height);
			uint32_t x = 12345u;
			for (size_t i = 0; i < luma.size(); ++i)
			{
				x = x * 1664525u + 1013904223u;
				luma[i] = uint16_t(x >> 16);
			}
			luma[0] = 0u;
			luma[1] = 0xFFFFu;
			luma[2] = 0x8000u;
			luma[3] = 0x03FFu;
			luma[size_t(stride) + 4u] = 0xFFC0u;
			for (const uint8_t shift : { uint8_t(0), uint8_t(2), uint8_t(4), uint8_t(6), uint8_t(8) })
			{
				SourceFrameView v;
				v.seq = 1;
				v.luma = luma.data();
				v.width = width;
				v.height = height;
				v.strideSamples = stride;
				v.msbShift = shift;
				Assert::IsTrue(v.Valid());
				const std::wstring at = L" (shift " + std::to_wstring(shift) + L")";

				// One sample: every raw value.
				uint32_t upload = 0, half = 0;
				for (uint32_t raw = 0; raw <= 0xFFFFu; ++raw)
				{
					const uint16_t r = uint16_t(raw);
					upload += v.MsbAlign(r) == uint16_t(uint32_t(r) << shift) ? 0u : 1u;
					half += v.MsbAlign(r) == uint16_t(r << v.msbShift) ? 0u : 1u;
				}
				Assert::AreEqual(0u, upload, (L"MsbAlign == UploadTapRows' old expression" + at).c_str());
				Assert::AreEqual(0u, half, (L"MsbAlign == HalfLumaRows' old expression" + at).c_str());

				// A row span: [x0, x0 + n) of row y, nothing written past n.
				const uint32_t spans[][2] = { { 0u, width }, { 3u, 7u }, { 5u, width - 5u }, { width - 1u, 1u } };
				for (uint32_t y = 0; y < height; ++y)
					for (const auto& span : spans)
					{
						const uint32_t x0 = span[0], n = span[1];
						std::vector<uint16_t> dst(size_t(n) + 1u, 0xBEEFu);
						v.Row16(y, x0, n, dst.data());
						const uint16_t* src = luma.data() + size_t(y) * stride + x0;
						for (uint32_t i = 0; i < n; ++i)
							Assert::IsTrue(dst[i] == uint16_t(uint32_t(src[i]) << shift), (L"Row16 sample" + at).c_str());
						Assert::IsTrue(dst[n] == 0xBEEFu, (L"Row16 writes n samples only" + at).c_str());
					}

				// HalfLumaRows (the P1 half plane) against the old form, every row band.
				const uint32_t hw = VpLaneProducts::HalfDim(width), hh = VpLaneProducts::HalfDim(height);
				std::vector<uint16_t> reference(size_t(hw) * hh);
				for (uint32_t yy = 0; yy < hh; ++yy)
				{
					const uint16_t* r0 = luma.data() + size_t(VpUnit::HalfLuma::Tap0(yy, height)) * stride;
					const uint16_t* r1 = luma.data() + size_t(VpUnit::HalfLuma::Tap1(yy, height)) * stride;
					for (uint32_t xx = 0; xx < hw; ++xx)
					{
						const uint32_t x0 = VpUnit::HalfLuma::Tap0(xx, width), x1 = VpUnit::HalfLuma::Tap1(xx, width);
						const uint32_t a = uint32_t(uint16_t(r0[x0] << shift)), b = uint32_t(uint16_t(r0[x1] << shift));
						const uint32_t c = uint32_t(uint16_t(r1[x0] << shift)), d = uint32_t(uint16_t(r1[x1] << shift));
						reference[size_t(yy) * hw + xx] = VpUnit::HalfLuma::FinishP1(VpUnit::HalfLuma::Box4(a, b, c, d));
					}
				}
				std::vector<uint16_t> out(reference.size(), 0xCDCDu);
				VpLaneProducts::HalfLumaRows(v, out.data(), 0, 1);
				VpLaneProducts::HalfLumaRows(v, out.data(), 1, hh);
				Assert::IsTrue(out == reference, (L"HalfLumaRows == the old expression's half plane" + at).c_str());
			}
		}

		// W4-3c (15b A6): P1 lane owner 8-bit NVOF engine half-luma variant across P010, P210, V210, UYVY,
		// R12L, BGRA, and full-range YCbCr fixtures, ComputeOnce("U3") == 1 per frame, HalfLumaPool multi-worker
		// + Stop() safety, visible miss accounting, and same-input wrong-range / unshifted negative controls.
		TEST_METHOD(P1EngineHalfOwnerMatchesFormatsCountsU3OnceAndWrongRangeDiverges)
		{
			struct ComputeOnceScope
			{
				ComputeOnceScope()
				{
					ComputeOnce::SetEnabled(true);
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = ComputeOnce::ThreadFrame();
				}
				~ComputeOnceScope()
				{
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = ComputeOnce::ThreadFrame();
					ComputeOnce::SetEnabled(false);
				}
			} computeOnceScope;

			struct CaseSpec
			{
				SyntheticAnalysisFrames::Kind kind;
				bool forceFullRangeYuv;
				const wchar_t* label;
			};
			const CaseSpec cases[] = {
				{ SyntheticAnalysisFrames::Kind::P010, false, L"P010" },
				{ SyntheticAnalysisFrames::Kind::P210, false, L"P210" },
				{ SyntheticAnalysisFrames::Kind::V210, false, L"V210" },
				{ SyntheticAnalysisFrames::Kind::Uyvy, false, L"UYVY" },
				{ SyntheticAnalysisFrames::Kind::R12L, false, L"R12L" },
				{ SyntheticAnalysisFrames::Kind::Bgra, false, L"BGRA" },
				{ SyntheticAnalysisFrames::Kind::P010Full, false, L"P010Full" },
				{ SyntheticAnalysisFrames::Kind::V210Full, false, L"V210Full" },
				{ SyntheticAnalysisFrames::Kind::P210, true, L"P210Full" },
				{ SyntheticAnalysisFrames::Kind::Uyvy, true, L"UyvyFull" },
			};
			const size_t caseCount = sizeof(cases) / sizeof(cases[0]);
			const int w = SyntheticAnalysisFrames::kWidth;
			const int h = SyntheticAnalysisFrames::kHeight;
			const int wantHw = (w + 1) / 2;
			const int wantHh = (h + 1) / 2;

			auto sampleRefHalf8 = [](const VpvAnalysisLumaSource& src) -> std::vector<uint8_t> {
				const int sw = src.width, sh = src.height;
				const int shw = (sw + 1) / 2, shh = (sh + 1) / 2;
				std::vector<uint8_t> ref(size_t(shw) * size_t(shh), 0u);
				for (int hy = 0; hy < shh; ++hy)
				{
					const int y0 = VpUnit::HalfLuma::Tap0(hy, sh);
					const int y1 = VpUnit::HalfLuma::Tap1(hy, sh);
					for (int hx = 0; hx < shw; ++hx)
					{
						const int x0 = VpUnit::HalfLuma::Tap0(hx, sw);
						const int x1 = VpUnit::HalfLuma::Tap1(hx, sw);
						AnalysisLumaSample s00{}, s10{}, s01{}, s11{};
						const uint16_t c00 = src.Sample(x0, y0, s00) ? s00.luma : 0u;
						const uint16_t c10 = src.Sample(x1, y0, s10) ? s10.luma : 0u;
						const uint16_t c01 = src.Sample(x0, y1, s01) ? s01.luma : 0u;
						const uint16_t c11 = src.Sample(x1, y1, s11) ? s11.luma : 0u;
						ref[size_t(hy) * size_t(shw) + size_t(hx)] =
							VpUnit::HalfLuma::FinishEngine8(VpUnit::HalfLuma::Box4(c00, c10, c01, c11));
					}
				}
				return ref;
			};

			VpFrameAnalysis::P1Reader liveReader;
			for (size_t i = 0; i < caseCount; ++i)
			{
				SyntheticAnalysisFrames::Frame f = SyntheticAnalysisFrames::Make(cases[i].kind, 2);
				if (cases[i].forceFullRangeYuv)
					f.source.fullRangeYuv = true;
				const uint64_t seq = 500u + uint64_t(i);
				const std::vector<uint8_t> ref = sampleRefHalf8(f.source);

				std::vector<uint8_t> ownerOut, fwdOut, directOut;
				int hw = 0, hh = 0, fhw = 0, fhh = 0, dhw = 0, dhh = 0;
				P1ReadKind how = P1ReadKind::None;
				Assert::IsTrue(liveReader.ReadEngine8(seq, f.source, ownerOut, hw, hh, how), cases[i].label);
				Assert::IsTrue(how == P1ReadKind::LiveFill, cases[i].label);
				Assert::AreEqual(wantHw, hw, cases[i].label);
				Assert::AreEqual(wantHh, hh, cases[i].label);
				Assert::IsTrue(ownerOut == ref, (std::wstring(cases[i].label) + L": P1 owner matches Sample+Box4+FinishEngine8").c_str());

				// Forwarder and direct uncounted entry stay byte-identical without duplicating ComputeOnce("U3").
				SyntheticAnalysisFrames::Frame fresh = SyntheticAnalysisFrames::Make(cases[i].kind, 2);
				if (cases[i].forceFullRangeYuv)
					fresh.source.fullRangeYuv = true;
				Assert::IsTrue(MotionAhead::HalfLuma8(fresh.source, fwdOut, fhw, fhh), cases[i].label);
				Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(fresh.source, directOut, dhw, dhh), cases[i].label);
				Assert::IsTrue(fhw == wantHw && fhh == wantHh && fwdOut == ownerOut, cases[i].label);
				Assert::IsTrue(dhw == wantHw && dhh == wantHh && directOut == ownerOut, cases[i].label);
			}
			Assert::AreEqual(uint64_t(caseCount), liveReader.FilledByMotion(), L"every live-filled format counted once");

			// Verify VPV_COMPUTE_ONCE_AT("U3", seq, Variant(w, h)) recorded exactly 1 call per frame (0 duplicates).
			const std::string wantVar = ComputeOnce::detail::HexVariant(ComputeOnce::Variant(w, h));
			bool foundU3Row = false;
			for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows())
			{
				if (row.unit == "U3" && row.variant == wantVar)
				{
					foundU3Row = true;
					Assert::AreEqual(uint64_t(caseCount), row.calls, L"U3 ComputeOnce calls == caseCount");
					Assert::AreEqual(uint64_t(caseCount), row.frames, L"U3 ComputeOnce distinct frames == caseCount");
					Assert::AreEqual(uint64_t(0), row.dupFrames, L"zero duplicate U3 frames");
					Assert::AreEqual(uint32_t(1), row.maxPerFrame, L"at most 1 U3 compute per frame");
				}
			}
			Assert::IsTrue(foundU3Row, L"ComputeOnce U3 row present for P1 owner variant");
			Assert::IsTrue(ComputeOnce::Global().Gaps().empty(), L"zero unattributed frame gaps");

			// Multi-worker HalfLumaPool (halfH = 260 >= 256 threshold) matches single-threaded output byte-for-byte.
			{
				const int bigW = 384, bigH = 520;
				std::vector<uint16_t> p010Words(size_t(bigW) * size_t(bigH) * 3u / 2u, uint16_t(512u * 64u));
				LaneProductsTestsNs::Rng rng(20261127u);
				for (int y = 0; y < bigH; ++y)
					for (int x = 0; x < bigW; ++x)
						p010Words[size_t(y) * size_t(bigW) + size_t(x)] = uint16_t((rng.Next() & 0x3FFu) * 64u);
				VpvAnalysisLumaSource bigSrc{};
				bigSrc.data = reinterpret_cast<const uint8_t*>(p010Words.data());
				bigSrc.dataBytes = p010Words.size() * sizeof(uint16_t);
				bigSrc.width = bigW;
				bigSrc.height = bigH;
				bigSrc.rowBytes = size_t(bigW) * sizeof(uint16_t);
				bigSrc.chromaRowBytes = size_t(bigW) * sizeof(uint16_t);
				bigSrc.format = AnalysisLumaFormat::P010;
				bigSrc.colorspace = ColorSpace::REC_709;
				bigSrc.limitedDomain = true;

				std::vector<uint8_t> singleOut, pooledOut;
				int shw = 0, shh = 0, phw = 0, phh = 0;
				VpLaneProducts::HalfLumaPool noPool;
				Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(bigSrc, singleOut, shw, shh, &noPool));
				VpLaneProducts::HalfLumaPool pool;
				pool.Start(3);
				Assert::IsTrue(pool.Active(), L"HalfLumaPool started 3 workers");
				Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(bigSrc, pooledOut, phw, phh, &pool));
				pool.Stop();
				Assert::IsFalse(pool.Active(), L"HalfLumaPool stopped cleanly");
				Assert::IsTrue(shw == 192 && shh == 260 && phw == shw && phh == shh && pooledOut == singleOut,
					L"multi-worker HalfLumaPool matches single-threaded P1EngineHalf byte-for-byte");
			}

			// Visible failure on invalid source: returns false with P1ReadKind::None and increments Unread().
			{
				VpvAnalysisLumaSource invalidSrc{};
				std::vector<uint8_t> badOut;
				int bhw = 0, bhh = 0;
				P1ReadKind badHow = P1ReadKind::LanePublished;
				Assert::IsFalse(liveReader.ReadEngine8(999u, invalidSrc, badOut, bhw, bhh, badHow),
					L"invalid source must fail ReadEngine8");
				Assert::IsTrue(badHow == P1ReadKind::None, L"failed ReadEngine8 sets P1ReadKind::None");
				Assert::AreEqual(uint64_t(1), liveReader.Unread(), L"failed ReadEngine8 increments visible Unread() counter");
			}

			// In-test same-input negative controls:
			// (1) Wrong-range control: passing exact same P010Full pixel bytes with fullRangeYuv=false skips full->limited
			//     studio mapping and diverges measurably from P1 owner output.
			{
				SyntheticAnalysisFrames::Frame fullFrame = SyntheticAnalysisFrames::Make(SyntheticAnalysisFrames::Kind::P010Full, 2);
				VpvAnalysisLumaSource wrongRangeSrc = fullFrame.source;
				wrongRangeSrc.fullRangeYuv = false;
				std::vector<uint8_t> rightOut, wrongRangeOut;
				int rhw = 0, rhh = 0, whw = 0, whh = 0;
				P1ReadKind rHow = P1ReadKind::None;
				Assert::IsTrue(liveReader.ReadEngine8(700u, fullFrame.source, rightOut, rhw, rhh, rHow));
				Assert::IsTrue(VpLaneProducts::ComputeEngine8Half(wrongRangeSrc, wrongRangeOut, whw, whh));
				size_t rangeDiffs = 0;
				for (size_t i = 0; i < rightOut.size(); ++i)
					if (rightOut[i] != wrongRangeOut[i])
						++rangeDiffs;
				Assert::IsTrue(rangeDiffs > rightOut.size() / 4u,
					L"negative control: wrong-range decode on same P010Full buffer produces widespread pixel error");
			}
			// (2) Unshifted 10-bit control: reading raw low 10 bits of MSB-aligned P010 words without MSB extraction diverges.
			{
				SyntheticAnalysisFrames::Frame p010Frame = SyntheticAnalysisFrames::Make(SyntheticAnalysisFrames::Kind::P010, 2);
				std::vector<uint8_t> p1Out;
				int ohw = 0, ohh = 0;
				P1ReadKind oHow = P1ReadKind::None;
				Assert::IsTrue(liveReader.ReadEngine8(701u, p010Frame.source, p1Out, ohw, ohh, oHow));
				std::vector<uint8_t> unshiftedOut(size_t(ohw) * size_t(ohh), 0u);
				for (int hy = 0; hy < ohh; ++hy)
				{
					const uint16_t* r0 = reinterpret_cast<const uint16_t*>(
						p010Frame.source.data + size_t(VpUnit::HalfLuma::Tap0(hy, h)) * p010Frame.source.rowBytes);
					const uint16_t* r1 = reinterpret_cast<const uint16_t*>(
						p010Frame.source.data + size_t(VpUnit::HalfLuma::Tap1(hy, h)) * p010Frame.source.rowBytes);
					for (int hx = 0; hx < ohw; ++hx)
					{
						const int x0 = VpUnit::HalfLuma::Tap0(hx, w), x1 = VpUnit::HalfLuma::Tap1(hx, w);
						unshiftedOut[size_t(hy) * size_t(ohw) + size_t(hx)] = VpUnit::HalfLuma::FinishEngine8(
							VpUnit::HalfLuma::Box4(r0[x0] & 0x3FFu, r0[x1] & 0x3FFu, r1[x0] & 0x3FFu, r1[x1] & 0x3FFu));
					}
				}
				size_t unshiftedDiffs = 0;
				for (size_t i = 0; i < p1Out.size(); ++i)
					if (p1Out[i] != unshiftedOut[i])
						++unshiftedDiffs;
				Assert::IsTrue(unshiftedDiffs > p1Out.size() / 2u,
					L"negative control: unshifted 10-bit words fail to recover P010 luma");
			}
		}

		// Part B3 + T14 + A12 F80: bit-exact old scalar vs new SIMD across all widths mod 6 and 16,
		// odd heights, both ranges, and a random 4K (3840x2160) frame; logs old vs new ms/frame + F80 ms/frame.
		TEST_METHOD(PartB3_SimdBitExactnessAnd4KTimingAndF80)
		{
			std::mt19937 rng(20261227u);
			// 1. A1: v210 SIMD SampleLumaRow vs scalar Sample across all 4:2:2 widths mod 6 & 16,
			//    plus odd x0 and odd count slices (covering all residues 0..5 mod 6 and 0..15 mod 16), odd heights, both ranges.
			const int widths[] = { 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 24, 30, 32, 34, 36, 48, 50, 64 };
			const int heights[] = { 1, 3, 5, 17 };
			for (int w : widths)
			{
				const size_t rowBytes = ((static_cast<size_t>(w) + 47u) / 48u) * 128u;
				for (int h : heights)
				{
					std::vector<uint8_t> buf(rowBytes * static_cast<size_t>(h));
					for (uint8_t& b : buf) b = static_cast<uint8_t>(rng() & 0xFFu);
					for (bool full : { false, true })
					{
						VpvAnalysisLumaSource src{};
						src.data = buf.data();
						src.dataBytes = buf.size();
						src.rowBytes = rowBytes;
						src.width = w;
						src.height = h;
						src.encoding = VideoFrameEncoding::V210;
						src.format = AnalysisLumaFormat::NativeYuv422;
						src.limitedDomain = true;
						src.fullRangeYuv = full;
						std::vector<uint16_t> simdRow(static_cast<size_t>(w));
						for (int y = 0; y < h; ++y)
						{
							Assert::IsTrue(src.SampleLumaRow(0, y, w, simdRow.data()), L"v210 SampleLumaRow");
							for (int x = 0; x < w; ++x)
							{
								AnalysisLumaSample s{};
								Assert::IsTrue(src.Sample(x, y, s), L"v210 scalar Sample");
								Assert::AreEqual(s.luma, simdRow[static_cast<size_t>(x)], L"v210 SIMD == scalar bit-exact");
							}
						}
						if (w == 64 && h == 5)
						{
							for (int x0 = 0; x0 < 6; ++x0)
								for (int cnt : { 1, 2, 3, 5, 6, 7, 11, 15, 16, 17, 31, 33, 37 })
								{
									std::vector<uint16_t> slice(static_cast<size_t>(cnt));
									Assert::IsTrue(src.SampleLumaRow(x0, 2, cnt, slice.data()), L"v210 odd-slice SampleLumaRow");
									for (int i = 0; i < cnt; ++i)
									{
										AnalysisLumaSample s{};
										Assert::IsTrue(src.Sample(x0 + i, 2, s));
										Assert::AreEqual(s.luma, slice[static_cast<size_t>(i)], L"v210 odd-slice SIMD == scalar");
									}
								}
						}
					}
				}
			}

			// 2. A2 + A12: DV tunnel 12-bit TapRow12 vs TapRow12Scalar (all odd & even widths mod 6/16)
			//    + 10-bit SampleLumaRow vs Sample across all containers (R210, R10b, R10l), alignments (1, 2), limited & full range.
			const VideoFrameEncoding dvEncs[] = { VideoFrameEncoding::R210, VideoFrameEncoding::R10b, VideoFrameEncoding::R10l };
			for (VideoFrameEncoding enc : dvEncs)
			{
				for (uint8_t align : { uint8_t(1), uint8_t(2) })
				{
					for (bool full : { false, true })
					{
						for (int w : { 1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 15, 16, 17, 18, 31, 32, 33, 36, 37, 38 })
						{
							const int h = 5;
							const size_t rowBytes = static_cast<size_t>(w) * 4u;
							std::vector<uint8_t> buf(rowBytes * static_cast<size_t>(h));
							for (uint8_t& b : buf) b = static_cast<uint8_t>(rng() & 0xFFu);
							std::vector<uint16_t> simd12(static_cast<size_t>(w)), ref12(static_cast<size_t>(w));
							for (int y = 0; y < h; ++y)
							{
								const uint8_t* rowPtr = buf.data() + static_cast<size_t>(y) * rowBytes;
								DvTunnelTapLaw::TapRow12(rowPtr, w, enc, align, full, simd12.data());
								DvTunnelTapLaw::TapRow12Scalar(rowPtr, w, enc, align, full, ref12.data());
								Assert::AreEqual(0, std::memcmp(simd12.data(), ref12.data(), simd12.size() * 2u),
									L"DV TapRow12 SIMD == TapRow12Scalar bit-exact");
							}
							if ((w & 1) == 0)
							{
								VpvAnalysisLumaSource src{};
								src.data = buf.data();
								src.dataBytes = buf.size();
								src.rowBytes = rowBytes;
								src.width = w;
								src.height = h;
								src.encoding = enc;
								src.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
								src.rgbBitAlignment = align;
								src.limitedDomain = true;
								src.fullRangeYuv = full;
								std::vector<uint16_t> simd10(static_cast<size_t>(w));
								for (int y = 0; y < h; ++y)
								{
									const uint8_t* rowPtr = buf.data() + static_cast<size_t>(y) * rowBytes;
									DvTunnelTapLaw::TapRow12(rowPtr, w, enc, align, full, simd12.data());
									Assert::IsTrue(src.SampleLumaRow(0, y, w, simd10.data()), L"DV 10-bit SampleLumaRow");
									for (int x = 0; x < w; ++x)
									{
										AnalysisLumaSample s{};
										Assert::IsTrue(src.Sample(x, y, s));
										Assert::AreEqual(s.luma, simd10[static_cast<size_t>(x)], L"DV 10-bit SIMD == scalar Sample");
										if (!full)
											Assert::AreEqual(static_cast<uint16_t>(simd12[static_cast<size_t>(x)] >> 2),
												simd10[static_cast<size_t>(x)], L"limited DV code12 >> 2 == code10");
									}
								}
								if (w == 38)
								{
									for (int x0 : { 1, 3 })
										for (int cnt : { 1, 3, 5, 7, 15, 16, 17, 33 })
										{
											std::vector<uint16_t> slice(static_cast<size_t>(cnt));
											Assert::IsTrue(src.SampleLumaRow(x0, 2, cnt, slice.data()), L"DV 10-bit odd-slice");
											for (int i = 0; i < cnt; ++i)
											{
												AnalysisLumaSample s{};
												Assert::IsTrue(src.Sample(x0 + i, 2, s));
												Assert::AreEqual(s.luma, slice[static_cast<size_t>(i)], L"DV 10-bit odd-slice == scalar");
											}
										}
								}
							}
						}
					}
				}
			}

			// 3. A3 + A5 + A9 (T14): P1 HalfRow/QuarterRow/Engine8QuarterRow + P4 SourceStats SIMD vs scalar.
			for (uint32_t w : { 1u, 2u, 3u, 5u, 7u, 8u, 15u, 16u, 17u, 31u, 33u, 64u, 65u, 129u })
			{
				for (uint32_t h : { 1u, 3u, 5u, 17u, 37u })
				{
					std::vector<uint16_t> plane(size_t(w) * h);
					for (uint32_t shift : { 0u, 4u, 6u })
					{
						const uint32_t mask = shift == 0u ? 0xFFFFu : (shift == 4u ? 0x0FFFu : 0x03FFu);
						for (uint16_t& v : plane) v = static_cast<uint16_t>(rng() & mask);
						const uint32_t hw = VpUnit::HalfLuma::HalfDim(w), hh = VpUnit::HalfLuma::HalfDim(h);
						const uint32_t qw = VpUnit::HalfLuma::QuarterDim(w), qh = VpUnit::HalfLuma::QuarterDim(h);
						std::vector<uint16_t> halfSimd(size_t(hw) * hh), halfRef(size_t(hw) * hh);
						std::vector<uint8_t> e8hSimd(size_t(hw) * hh), e8hRef(size_t(hw) * hh);
						for (uint32_t hy = 0; hy < hh; ++hy)
						{
							const uint16_t* r0 = plane.data() + size_t(VpUnit::HalfLuma::Tap0(hy, h)) * w;
							const uint16_t* r1 = plane.data() + size_t(VpUnit::HalfLuma::Tap1(hy, h)) * w;
							VpUnit::HalfLuma::HalfRow(r0, r1, w, shift, halfSimd.data() + size_t(hy) * hw, e8hSimd.data() + size_t(hy) * hw);
							VpUnit::HalfLuma::HalfRowScalar(r0, r1, w, shift, halfRef.data() + size_t(hy) * hw, e8hRef.data() + size_t(hy) * hw);
						}
						Assert::AreEqual(0, std::memcmp(halfSimd.data(), halfRef.data(), halfSimd.size() * 2u), L"HalfRow SIMD == scalar");
						Assert::AreEqual(0, std::memcmp(e8hSimd.data(), e8hRef.data(), e8hSimd.size()), L"HalfRow engine8 SIMD == scalar");

						std::vector<uint16_t> qSimd(size_t(qw) * qh), qRef(size_t(qw) * qh);
						std::vector<uint8_t> e8qSimd(size_t(qw) * qh), e8qRef(size_t(qw) * qh);
						for (uint32_t qy = 0; qy < qh; ++qy)
						{
							const uint16_t* h0 = halfSimd.data() + size_t(VpUnit::HalfLuma::Tap0(qy, hh)) * hw;
							const uint16_t* h1 = halfSimd.data() + size_t(VpUnit::HalfLuma::Tap1(qy, hh)) * hw;
							VpUnit::HalfLuma::QuarterRow(h0, h1, hw, qSimd.data() + size_t(qy) * qw);
							VpUnit::HalfLuma::QuarterRowScalar(h0, h1, hw, qRef.data() + size_t(qy) * qw);
							const uint8_t* e0 = e8hSimd.data() + size_t(VpUnit::HalfLuma::Tap0(qy, hh)) * hw;
							const uint8_t* e1 = e8hSimd.data() + size_t(VpUnit::HalfLuma::Tap1(qy, hh)) * hw;
							VpUnit::HalfLuma::Engine8QuarterRow(e0, e1, hw, e8qSimd.data() + size_t(qy) * qw);
							VpUnit::HalfLuma::Engine8QuarterRowScalar(e0, e1, hw, e8qRef.data() + size_t(qy) * qw);
						}
						Assert::AreEqual(0, std::memcmp(qSimd.data(), qRef.data(), qSimd.size() * 2u), L"QuarterRow SIMD == scalar");
						Assert::AreEqual(0, std::memcmp(e8qSimd.data(), e8qRef.data(), e8qSimd.size()), L"Engine8QuarterRow SIMD == scalar");

						// T14: P4 SourceStats SIMD vs scalar bit-for-bit on every byte of Record.
						VpUnit::SourceStats::Accumulator accSimd, accRef;
						accSimd.Reset(hw, hh);
						accRef.Reset(hw, hh);
						accSimd.AddRows(halfSimd.data(), 0, hh);
						accRef.AddRowsScalar(halfSimd.data(), 0, hh);
						VpUnit::SourceStats::Record recSimd{}, recRef{};
						accSimd.Finish(&recSimd);
						accRef.Finish(&recRef);
						Assert::AreEqual(0, std::memcmp(&recSimd, &recRef, sizeof(recSimd)), L"T14: SourceStats SIMD == scalar bit-exact");
					}
				}
			}

			// 4. Random 4K (3840x2160) bit-exactness + old vs new ms/frame benchmark + F80 ms/frame.
			constexpr int k4kW = 3840, k4kH = 2160;
			constexpr uint32_t kHw = k4kW / 2, kHh = k4kH / 2, kQw = k4kW / 4, kQh = k4kH / 4;
			using Clock = std::chrono::steady_clock;
			auto elapsedMs = [](Clock::time_point t0) {
				return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
			};

			// 4a. v210 4K
			const size_t v210RowBytes = ((static_cast<size_t>(k4kW) + 47u) / 48u) * 128u;
			std::vector<uint8_t> v210Buf(v210RowBytes * k4kH);
			for (size_t i = 0; i < v210Buf.size(); i += 4)
			{
				const uint32_t v = rng();
				std::memcpy(v210Buf.data() + i, &v, (std::min)(size_t(4), v210Buf.size() - i));
			}
			VpvAnalysisLumaSource v210Src{};
			v210Src.data = v210Buf.data(); v210Src.dataBytes = v210Buf.size(); v210Src.rowBytes = v210RowBytes;
			v210Src.width = k4kW; v210Src.height = k4kH; v210Src.encoding = VideoFrameEncoding::V210;
			v210Src.format = AnalysisLumaFormat::NativeYuv422; v210Src.limitedDomain = true;
			std::vector<uint16_t> v210Simd(size_t(k4kW) * k4kH), v210Scalar(size_t(k4kW) * k4kH);
			const auto tV210Old = Clock::now();
			for (int y = 0; y < k4kH; ++y)
				for (int x = 0; x < k4kW; ++x)
				{
					AnalysisLumaSample s{};
					v210Src.Sample(x, y, s);
					v210Scalar[size_t(y) * k4kW + size_t(x)] = s.luma;
				}
			const double v210OldMs = elapsedMs(tV210Old);
			const auto tV210New = Clock::now();
			for (int y = 0; y < k4kH; ++y)
				v210Src.SampleLumaRow(0, y, k4kW, v210Simd.data() + size_t(y) * k4kW);
			const double v210NewMs = elapsedMs(tV210New);
			Assert::AreEqual(0, std::memcmp(v210Simd.data(), v210Scalar.data(), v210Simd.size() * 2u), L"4K v210 SIMD == scalar");

			// 4b. DV tunnel 4K (12-bit TapRow12 + 10-bit SampleLumaRow + F80 UnpackPicture)
			const size_t dvRowBytes = size_t(k4kW) * 4u;
			std::vector<uint8_t> dvBuf(dvRowBytes * k4kH);
			for (size_t i = 0; i < dvBuf.size(); i += 4)
			{
				const uint32_t v = rng();
				std::memcpy(dvBuf.data() + i, &v, 4);
			}
			std::vector<uint16_t> dv12Simd(size_t(k4kW) * k4kH), dv12Old(size_t(k4kW) * k4kH);
			const auto tDv12Old = Clock::now();
			for (int y = 0; y < k4kH; ++y)
				DvTunnelTapLaw::TapRow12Scalar(dvBuf.data() + size_t(y) * dvRowBytes, k4kW, VideoFrameEncoding::R210, 1, false, dv12Old.data() + size_t(y) * k4kW);
			const double dv12OldMs = elapsedMs(tDv12Old);
			const auto tDv12New = Clock::now();
			for (int y = 0; y < k4kH; ++y)
				DvTunnelTapLaw::TapRow12(dvBuf.data() + size_t(y) * dvRowBytes, k4kW, VideoFrameEncoding::R210, 1, false, dv12Simd.data() + size_t(y) * k4kW);
			const double dv12NewMs = elapsedMs(tDv12New);
			Assert::AreEqual(0, std::memcmp(dv12Simd.data(), dv12Old.data(), dv12Simd.size() * 2u), L"4K DV12 limited SIMD == scalar");
			// 4K DV12 full range + 4K DV10 SampleLumaRow (SF-7)
			for (int y = 0; y < k4kH; ++y)
			{
				DvTunnelTapLaw::TapRow12Scalar(dvBuf.data() + size_t(y) * dvRowBytes, k4kW, VideoFrameEncoding::R210, 1, true, dv12Old.data() + size_t(y) * k4kW);
				DvTunnelTapLaw::TapRow12(dvBuf.data() + size_t(y) * dvRowBytes, k4kW, VideoFrameEncoding::R210, 1, true, dv12Simd.data() + size_t(y) * k4kW);
			}
			Assert::AreEqual(0, std::memcmp(dv12Simd.data(), dv12Old.data(), dv12Simd.size() * 2u), L"4K DV12 full SIMD == scalar");
			{
				VpvAnalysisLumaSource dv10Src{};
				dv10Src.data = dvBuf.data(); dv10Src.dataBytes = dvBuf.size(); dv10Src.rowBytes = dvRowBytes;
				dv10Src.width = k4kW; dv10Src.height = k4kH; dv10Src.encoding = VideoFrameEncoding::R210;
				dv10Src.format = Vpv::AnalysisLuma::kPackedDolbyVision422; dv10Src.rgbBitAlignment = 1;
				dv10Src.limitedDomain = true; dv10Src.fullRangeYuv = true;
				std::vector<uint16_t> dv10RowSimd(k4kW), dv10RowScalar(k4kW);
				for (int y : { 0, 1079, 2159 })
				{
					Assert::IsTrue(dv10Src.SampleLumaRow(0, y, k4kW, dv10RowSimd.data()));
					for (int x = 0; x < k4kW; ++x)
					{
						AnalysisLumaSample s{};
						Assert::IsTrue(dv10Src.Sample(x, y, s));
						dv10RowScalar[size_t(x)] = s.luma;
					}
					Assert::AreEqual(0, std::memcmp(dv10RowSimd.data(), dv10RowScalar.data(), dv10RowSimd.size() * 2u), L"4K DV10 full SampleLumaRow == scalar");
				}
			}

			// F80 measurement (CaptureImpl.inl:372-397): VpvDolbyVisionTunnelFormatter::UnpackPicture at 4K
			VpvDolbyVisionTunnelFormatter dvFmt;
			std::vector<BYTE> f80Out(size_t(k4kW) * k4kH * 4u);
			const auto tF80 = Clock::now();
			const bool f80Ok = dvFmt.UnpackPicture(dvBuf.data(), f80Out.data(), VideoFrameEncoding::R210, dvRowBytes, k4kW, k4kH, true, true);
			const double f80Ms = elapsedMs(tF80);
			Assert::IsTrue(f80Ok, L"F80 UnpackPicture 4K");

			// 4c. P1 Half + Quarter + Engine8 4K
			std::vector<uint16_t> p1HalfSimd(size_t(kHw) * kHh), p1HalfOld(size_t(kHw) * kHh);
			std::vector<uint16_t> p1QSimd(size_t(kQw) * kQh), p1QOld(size_t(kQw) * kQh);
			std::vector<uint8_t> p1E8hSimd(size_t(kHw) * kHh), p1E8hOld(size_t(kHw) * kHh);
			std::vector<uint8_t> p1E8qSimd(size_t(kQw) * kQh), p1E8qOld(size_t(kQw) * kQh);
			const auto tP1Old = Clock::now();
			for (uint32_t hy = 0; hy < kHh; ++hy)
				VpUnit::HalfLuma::HalfRowScalar(v210Simd.data() + size_t(2u * hy) * k4kW, v210Simd.data() + size_t(2u * hy + 1u) * k4kW,
					k4kW, 6u, p1HalfOld.data() + size_t(hy) * kHw, p1E8hOld.data() + size_t(hy) * kHw);
			for (uint32_t qy = 0; qy < kQh; ++qy)
			{
				VpUnit::HalfLuma::QuarterRowScalar(p1HalfOld.data() + size_t(2u * qy) * kHw, p1HalfOld.data() + size_t(2u * qy + 1u) * kHw,
					kHw, p1QOld.data() + size_t(qy) * kQw);
				VpUnit::HalfLuma::Engine8QuarterRowScalar(p1E8hOld.data() + size_t(2u * qy) * kHw, p1E8hOld.data() + size_t(2u * qy + 1u) * kHw,
					kHw, p1E8qOld.data() + size_t(qy) * kQw);
			}
			const double p1OldMs = elapsedMs(tP1Old);
			const auto tP1New = Clock::now();
			for (uint32_t hy = 0; hy < kHh; ++hy)
				VpUnit::HalfLuma::HalfRow(v210Simd.data() + size_t(2u * hy) * k4kW, v210Simd.data() + size_t(2u * hy + 1u) * k4kW,
					k4kW, 6u, p1HalfSimd.data() + size_t(hy) * kHw, p1E8hSimd.data() + size_t(hy) * kHw);
			for (uint32_t qy = 0; qy < kQh; ++qy)
			{
				VpUnit::HalfLuma::QuarterRow(p1HalfSimd.data() + size_t(2u * qy) * kHw, p1HalfSimd.data() + size_t(2u * qy + 1u) * kHw,
					kHw, p1QSimd.data() + size_t(qy) * kQw);
				VpUnit::HalfLuma::Engine8QuarterRow(p1E8hSimd.data() + size_t(2u * qy) * kHw, p1E8hSimd.data() + size_t(2u * qy + 1u) * kHw,
					kHw, p1E8qSimd.data() + size_t(qy) * kQw);
			}
			const double p1NewMs = elapsedMs(tP1New);
			Assert::AreEqual(0, std::memcmp(p1HalfSimd.data(), p1HalfOld.data(), p1HalfSimd.size() * 2u), L"4K P1 half SIMD == scalar");
			Assert::AreEqual(0, std::memcmp(p1QSimd.data(), p1QOld.data(), p1QSimd.size() * 2u), L"4K P1 quarter SIMD == scalar");
			Assert::AreEqual(0, std::memcmp(p1E8hSimd.data(), p1E8hOld.data(), p1E8hSimd.size()), L"4K P1 engine8Half SIMD == scalar");
			Assert::AreEqual(0, std::memcmp(p1E8qSimd.data(), p1E8qOld.data(), p1E8qSimd.size()), L"4K P1 engine8Quarter SIMD == scalar");
			// 4K P1 shift=4 (DV tunnel 12-bit, SF-7)
			for (uint32_t hy = 0; hy < kHh; ++hy)
			{
				VpUnit::HalfLuma::HalfRowScalar(dv12Simd.data() + size_t(2u * hy) * k4kW, dv12Simd.data() + size_t(2u * hy + 1u) * k4kW,
					k4kW, 4u, p1HalfOld.data() + size_t(hy) * kHw, p1E8hOld.data() + size_t(hy) * kHw);
				VpUnit::HalfLuma::HalfRow(dv12Simd.data() + size_t(2u * hy) * k4kW, dv12Simd.data() + size_t(2u * hy + 1u) * k4kW,
					k4kW, 4u, p1HalfSimd.data() + size_t(hy) * kHw, p1E8hSimd.data() + size_t(hy) * kHw);
			}
			Assert::AreEqual(0, std::memcmp(p1HalfSimd.data(), p1HalfOld.data(), p1HalfSimd.size() * 2u), L"4K P1 shift=4 half SIMD == scalar");
			Assert::AreEqual(0, std::memcmp(p1E8hSimd.data(), p1E8hOld.data(), p1E8hSimd.size()), L"4K P1 shift=4 engine8Half SIMD == scalar");

			// 4d. P4 SourceStats 4K (T14)
			VpUnit::SourceStats::Accumulator p4Old, p4New;
			VpUnit::SourceStats::Record p4RecOld{}, p4RecNew{};
			p4Old.Reset(kHw, kHh);
			const auto tP4Old = Clock::now();
			p4Old.AddRowsScalar(p1HalfSimd.data(), 0, kHh);
			p4Old.Finish(&p4RecOld);
			const double p4OldMs = elapsedMs(tP4Old);
			p4New.Reset(kHw, kHh);
			const auto tP4New = Clock::now();
			p4New.AddRows(p1HalfSimd.data(), 0, kHh);
			p4New.Finish(&p4RecNew);
			const double p4NewMs = elapsedMs(tP4New);
			Assert::AreEqual(0, std::memcmp(&p4RecNew, &p4RecOld, sizeof(p4RecNew)), L"4K P4 SourceStats SIMD == scalar");

			char msg[512];
			std::snprintf(msg, sizeof(msg),
				"B3 4K timings (ms/frame): v210 old=%.2f new=%.2f | DV12 old=%.2f new=%.2f | P1 old=%.2f new=%.2f | P4 old=%.2f new=%.2f | F80=%.2f\n",
				v210OldMs, v210NewMs, dv12OldMs, dv12NewMs, p1OldMs, p1NewMs, p4OldMs, p4NewMs, f80Ms);
			Logger::WriteMessage(msg);
		}

		// SIMD parity edge cases: multi-chunk SourceStats::Accumulator::AddRows(rowBegin > 0),
		// unaligned-mod-16 buffer pointers & row strides with sentinel padding, and unmasked 16-bit junk bits
		// in HalfLuma::HalfRow (with negative control proving junk bits overflow/diverge if unmasked).
		TEST_METHOD(PartB3_SimdEdgeCases_MultiChunk_Unaligned_JunkBits)
		{
			std::mt19937 rng(20261230u);
			auto misalign16 = [](std::vector<uint16_t>& storage) -> uint16_t* {
				const uintptr_t addr = reinterpret_cast<uintptr_t>(storage.data());
				return storage.data() + ((addr % 16u == 0u) ? 1u : 0u);
			};
			auto misalign16u8 = [](std::vector<uint8_t>& storage) -> uint8_t* {
				const uintptr_t addr = reinterpret_cast<uintptr_t>(storage.data());
				return storage.data() + ((addr % 16u == 0u) ? 1u : 0u);
			};

			// 1. Multi-chunk SourceStats::Accumulator::AddRows(rowBegin > 0) + unaligned-mod-16 pointer.
			for (uint32_t hw : { 1u, 7u, 8u, 9u, 17u, 33u, 64u, 65u, 129u })
			{
				for (uint32_t hh : { 5u, 17u, 37u })
				{
					std::vector<uint16_t> backing(size_t(hw) * hh + 4u, 0xBEEFu);
					uint16_t* half = misalign16(backing);
					Assert::IsTrue((reinterpret_cast<uintptr_t>(half) % 16u) != 0u || (hw == 0u),
						L"test precondition: SourceStats half pointer is unaligned mod 16");
					for (size_t i = 0; i < size_t(hw) * hh; ++i)
						half[i] = static_cast<uint16_t>(rng() & 0xFFFFu);

					VpUnit::SourceStats::Accumulator oneShotRef, chunkRef, chunkSimd;
					oneShotRef.Reset(hw, hh);
					oneShotRef.AddRowsScalar(half, 0, hh);
					VpUnit::SourceStats::Record recOneShot{};
					oneShotRef.Finish(&recOneShot);

					// Exercise rowBegin > 0 across grain-block and cell boundaries.
					const std::vector<std::vector<uint32_t>> schedules = {
						{ 0u, 1u, (std::min)(5u, hh), (std::min)(13u, hh), hh },
						{ 0u, (std::min)(3u, hh), (std::min)(6u, hh), (std::min)(9u, hh), (std::min)(12u, hh), hh }
					};
					for (const auto& cuts : schedules)
					{
						chunkRef.Reset(hw, hh);
						chunkSimd.Reset(hw, hh);
						uint32_t prev = cuts[0];
						for (size_t ci = 1; ci < cuts.size(); ++ci)
						{
							const uint32_t cur = cuts[ci];
							if (cur > prev)
							{
								chunkRef.AddRowsScalar(half, prev, cur);
								chunkSimd.AddRows(half, prev, cur);
								prev = cur;
							}
						}
						VpUnit::SourceStats::Record recChunkRef{}, recChunkSimd{};
						chunkRef.Finish(&recChunkRef);
						chunkSimd.Finish(&recChunkSimd);
						Assert::AreEqual(0, std::memcmp(&recChunkSimd, &recChunkRef, sizeof(recChunkSimd)),
							L"multi-chunk unaligned SourceStats AddRows SIMD == AddRowsScalar");
						Assert::AreEqual(0, std::memcmp(&recChunkSimd, &recOneShot, sizeof(recChunkSimd)),
							L"multi-chunk SourceStats AddRows SIMD == single-shot scalar");
					}
				}
			}

			// 2. Unaligned row pointers & non-multiple-of-16 row strides in HalfLuma SIMD + sentinel guard.
			for (uint32_t w : { 1u, 2u, 3u, 5u, 7u, 8u, 15u, 16u, 17u, 31u, 33u, 38u, 64u, 65u })
			{
				const uint32_t hw = VpUnit::HalfLuma::HalfDim(w);
				const uint32_t qw = VpUnit::HalfLuma::QuarterDim(w);
				for (uint32_t pad : { 3u, 5u, 7u })
				{
					const uint32_t stride = w + pad;
					for (uint8_t shift : { uint8_t(0), uint8_t(2), uint8_t(4), uint8_t(6) })
					{
						const uint32_t mask = shift == 0u ? 0xFFFFu : (shift == 2u ? 0x3FFFu : (shift == 4u ? 0x0FFFu : 0x03FFu));
						std::vector<uint16_t> srcStore(size_t(stride) * 2u + 4u, 0xBEEFu);
						uint16_t* r0 = misalign16(srcStore);
						uint16_t* r1 = r0 + stride;
						for (uint32_t x = 0; x < w; ++x)
						{
							r0[x] = static_cast<uint16_t>(rng() & mask);
							r1[x] = static_cast<uint16_t>(rng() & mask);
						}
						std::vector<uint16_t> hsStore(size_t(hw) + 4u, 0xDEADu), hrStore(size_t(hw) + 4u, 0xDEADu);
						std::vector<uint8_t> esStore(size_t(hw) + 4u, 0xCCu), erStore(size_t(hw) + 4u, 0xCCu);
						uint16_t* hs = misalign16(hsStore);
						uint16_t* hr = misalign16(hrStore);
						uint8_t* es = misalign16u8(esStore);
						uint8_t* er = misalign16u8(erStore);
						VpUnit::HalfLuma::HalfRow(r0, r1, w, shift, hs, es);
						VpUnit::HalfLuma::HalfRowScalar(r0, r1, w, shift, hr, er);
						Assert::AreEqual(0, std::memcmp(hs, hr, size_t(hw) * 2u), L"unaligned HalfRow SIMD == scalar");
						Assert::AreEqual(0, std::memcmp(es, er, size_t(hw)), L"unaligned HalfRow engine8 SIMD == scalar");
						Assert::AreEqual(uint16_t(0xDEADu), hs[hw], L"HalfRow must not write past hw");
						Assert::AreEqual(uint8_t(0xCCu), es[hw], L"HalfRow engine8 must not write past hw");

						std::vector<uint16_t> qsStore(size_t(qw) + 4u, 0xDEADu), qrStore(size_t(qw) + 4u, 0xDEADu);
						std::vector<uint8_t> eqsStore(size_t(qw) + 4u, 0xCCu), eqrStore(size_t(qw) + 4u, 0xCCu);
						uint16_t* qs = misalign16(qsStore);
						uint16_t* qr = misalign16(qrStore);
						uint8_t* eqs = misalign16u8(eqsStore);
						uint8_t* eqr = misalign16u8(eqrStore);
						VpUnit::HalfLuma::QuarterRow(hs, hs, hw, qs);
						VpUnit::HalfLuma::QuarterRowScalar(hr, hr, hw, qr);
						VpUnit::HalfLuma::Engine8QuarterRow(es, es, hw, eqs);
						VpUnit::HalfLuma::Engine8QuarterRowScalar(er, er, hw, eqr);
						Assert::AreEqual(0, std::memcmp(qs, qr, size_t(qw) * 2u), L"unaligned QuarterRow SIMD == scalar");
						Assert::AreEqual(0, std::memcmp(eqs, eqr, size_t(qw)), L"unaligned Engine8QuarterRow SIMD == scalar");
						Assert::AreEqual(uint16_t(0xDEADu), qs[qw], L"QuarterRow must not write past qw");
						Assert::AreEqual(uint8_t(0xCCu), eqs[qw], L"Engine8QuarterRow must not write past qw");
					}
				}
			}

			// 3. Unaligned-mod-16 rowBytes with sentinel padding in SampleLumaRow / TapRow12.
			for (VideoFrameEncoding enc : { VideoFrameEncoding::R210, VideoFrameEncoding::R10b, VideoFrameEncoding::R10l })
			{
				const int w = 38, h = 5;
				for (size_t extraBytes : { size_t(4), size_t(12) })
				{
					const size_t rowBytes = static_cast<size_t>(w) * 4u + extraBytes;
					std::vector<uint8_t> buf(rowBytes * static_cast<size_t>(h), 0xA5u);
					for (int y = 0; y < h; ++y)
						for (size_t x = 0; x < static_cast<size_t>(w) * 4u; ++x)
							buf[static_cast<size_t>(y) * rowBytes + x] = static_cast<uint8_t>(rng() & 0xFFu);
					for (uint8_t align : { uint8_t(1), uint8_t(2) })
					{
						for (bool full : { false, true })
						{
							std::vector<uint16_t> s12(static_cast<size_t>(w)), r12(static_cast<size_t>(w));
							VpvAnalysisLumaSource src{};
							src.data = buf.data();
							src.dataBytes = buf.size();
							src.rowBytes = rowBytes;
							src.width = w;
							src.height = h;
							src.encoding = enc;
							src.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
							src.rgbBitAlignment = align;
							src.limitedDomain = true;
							src.fullRangeYuv = full;
							std::vector<uint16_t> s10(static_cast<size_t>(w));
							for (int y = 0; y < h; ++y)
							{
								const uint8_t* rp = buf.data() + static_cast<size_t>(y) * rowBytes;
								DvTunnelTapLaw::TapRow12(rp, w, enc, align, full, s12.data());
								DvTunnelTapLaw::TapRow12Scalar(rp, w, enc, align, full, r12.data());
								Assert::AreEqual(0, std::memcmp(s12.data(), r12.data(), s12.size() * 2u),
									L"DV unaligned-stride TapRow12 SIMD == scalar");
								Assert::IsTrue(src.SampleLumaRow(0, y, w, s10.data()));
								for (int x = 0; x < w; ++x)
								{
									AnalysisLumaSample s{};
									Assert::IsTrue(src.Sample(x, y, s));
									Assert::AreEqual(s.luma, s10[size_t(x)], L"DV unaligned-stride SampleLumaRow == scalar");
								}
							}
						}
					}
				}
			}

			// 4. Unmasked 16-bit junk upper bits in HalfLuma::HalfRow (shift 6: bits 10..15; shift 4: bits 12..15)
			//    + mandatory same-input negative control proving unmasked raw addition diverges/overflows.
			for (uint8_t shift : { uint8_t(6), uint8_t(4) })
			{
				const uint16_t junkMask = (shift == 6u) ? 0xFC00u : 0xF000u;
				const uint16_t codeMask = (shift == 6u) ? 0x03FFu : 0x0FFFu;
				const uint16_t lowJunkBit = (shift == 6u) ? 0x0400u : 0x1000u;
				const uint16_t highJunkMask = static_cast<uint16_t>(junkMask & ~uint16_t((shift == 6u) ? 0x0C00u : 0x3000u));
				for (uint32_t w : { 1u, 2u, 3u, 7u, 8u, 15u, 16u, 17u, 33u, 64u, 65u })
				{
					const uint32_t hw = VpUnit::HalfLuma::HalfDim(w);
					std::vector<uint16_t> r0(w), r1(w);
					for (uint32_t x = 0; x < w; ++x)
					{
						// Guarantee non-cancelling low junk bit at (0, 0) while packing upper junk bits on all pixels.
						const uint16_t j0 = (x == 0u) ? static_cast<uint16_t>(highJunkMask | lowJunkBit)
							: static_cast<uint16_t>((rng() & highJunkMask) | highJunkMask);
						const uint16_t j1 = static_cast<uint16_t>((rng() & highJunkMask) | highJunkMask);
						r0[x] = static_cast<uint16_t>((rng() & codeMask) | j0);
						r1[x] = static_cast<uint16_t>((rng() & codeMask) | j1);
					}
					std::vector<uint16_t> simdH(hw), refH(hw);
					std::vector<uint8_t> simdE(hw), refE(hw);
					VpUnit::HalfLuma::HalfRow(r0.data(), r1.data(), w, shift, simdH.data(), simdE.data());
					VpUnit::HalfLuma::HalfRowScalar(r0.data(), r1.data(), w, shift, refH.data(), refE.data());
					Assert::AreEqual(0, std::memcmp(simdH.data(), refH.data(), simdH.size() * 2u),
						L"HalfRow SIMD must mask upper junk bits identically to HalfRowScalar");
					Assert::AreEqual(0, std::memcmp(simdE.data(), refE.data(), simdE.size()),
						L"HalfRow engine8 SIMD must mask upper junk bits identically to HalfRowScalar");

					// Negative control: unmasked 16-bit addition before shift preserves lowJunkBit into the output
					// (bit 14 = 0x4000), whereas masked HalfRow discards all upper junk bits.
					const int outShift = (shift == 6u) ? 4 : 2;
					size_t unmaskedDiffs = 0;
					for (uint32_t x = 0; x < hw; ++x)
					{
						const uint32_t x0 = VpUnit::HalfLuma::Tap0(x, w);
						const uint32_t x1 = VpUnit::HalfLuma::Tap1(x, w);
						const uint16_t unmasked = static_cast<uint16_t>((uint32_t(r0[x0]) + r0[x1] + r1[x0] + r1[x1]) << outShift);
						if (unmasked != refH[x])
							++unmaskedDiffs;
					}
					Assert::IsTrue(unmaskedDiffs > 0u,
						L"negative control: unmasked junk bits must diverge from masked HalfRowScalar");
				}
			}
		}

		// Part A13 + A4 + A7 + A10 + A11: unified 12-bit DV tunnel P1 (lane == no-lane fill, limited & full),
		// SystemRam residency audit, DriftDrop preserves ahead pairs, P1 preempts P4, plannedAhead ring sizing + WaitingSlot reason.
		TEST_METHOD(PartA_UnifiedDvP1_DriftDrop_Priority_And_PlannedRing)
		{
			// A4: verify every Backend::Cpu product in FirstProducts has Residency::SystemRam.
			const Registry reg = FirstProducts();
			for (const ProductDecl& d : reg.All())
			{
				if (d.id != kNoProduct && d.backend == Backend::Cpu)
					Assert::IsTrue(d.residency == Residency::SystemRam, L"A4: every Backend::Cpu product must be Residency::SystemRam");
			}

			// A7: DriftDrop preserves ahead pairs in PairEpochCurrent while OnlyGapMovedSince stays Gap-only.
			{
				MotionValidity::State mv;
				const uint64_t e0 = mv.Epoch();
				mv.Invalidate(MotionValidity::Cause::DriftDrop);
				Assert::IsTrue(mv.PairEpochCurrent(e0), L"A7: DriftDrop keeps ahead pairs valid");
				Assert::IsFalse(mv.OnlyGapMovedSince(e0), L"A7: OnlyGapMovedSince remains strict Gap-only");
				Assert::IsFalse(MotionValidity::Adjacent(10, 12), L"A7: pair across hole stays refused by frame numbers");
				mv.Invalidate(MotionValidity::Cause::SettingsChange);
				Assert::IsFalse(mv.PairEpochCurrent(e0), L"A7 negative control: SettingsChange refuses prior pairs");
			}

			// A11: plannedAhead sizes SystemRam rings from delay setting without inflating Vram rings,
			// and RebuildReasons triggers 0 extra kRebuildQueue rebuilds when plannedAhead + 1 <= laneLead (SF-2).
			{
				GraphSettings gs;
				gs.dims = Dims{ 3840, 2160 };
				gs.renderAhead = 0;
				gs.laneLead = 1;
				gs.plannedAhead = 4;
				gs.queueDepth = 8;
				ConsumerDecl c;
				c.id = 1;
				c.name = "test";
				AddConsume(c, kP4SourceStats);
				AddConsume(c, kP6EntranceAhead);
				const Graph g = BuildGraph(reg, { c }, gs);
				Assert::IsTrue(g.valid, L"graph valid");
				// P1 (SystemRam, history=1): ring = 1 + 1 + 0 + max(1, 4+1) + 1 = 8
				Assert::AreEqual(uint8_t(8), g.Find(kP1HalfLuma)->ring, L"A11: P1 SystemRam ring uses plannedAhead + 1");
				// P4 (SystemRam, history=1): ring = 1 + 1 + 0 + max(1, 4+1) + 1 = 8
				Assert::AreEqual(uint8_t(8), g.Find(kP4SourceStats)->ring, L"A11: P4 SystemRam ring uses plannedAhead + 1");
				// P6 (Vram, history=1): ring = 1 + 1 + 0 + 1 + 1 = 4 (unchanged by plannedAhead)
				Assert::AreEqual(uint8_t(4), g.Find(kP6EntranceAhead)->ring, L"A11: GPU Vram ring ignores plannedAhead");

				GraphKey kA, kB;
				kA.set = true; kB.set = true;
				kA.gs = gs; kA.gs.laneLead = 5; kA.gs.plannedAhead = 2;
				kB.gs = gs; kB.gs.laneLead = 5; kB.gs.plannedAhead = 4;
				Assert::AreEqual(uint32_t(0), RebuildReasons(kA, kB, true) & kRebuildQueue,
					L"A11 SF-2: plannedAhead + 1 <= laneLead must not cause extra kRebuildQueue rebuild");
				kB.gs.plannedAhead = 5;   // 5 + 1 = 6 > laneLead 5 -> genuine ring growth
				Assert::IsTrue((RebuildReasons(kA, kB, true) & kRebuildQueue) != 0u,
					L"A11 SF-2 negative control: plannedAhead + 1 > laneLead triggers kRebuildQueue");
			}

			// A10 + A11 WaitingSlot reason: verify real AnalysisLane::StepWorker(Cpu) runs P1 before P4 after each slice
			// AND real WaitSlotSink reports WaitSlotReason::TooEarly when ring fills ahead of seal.
			// (Note: A13 lane == no-lane P1CpuFill parity with negative control is tested in P1AcquireSourceTests::PartA13_UnifiedDv12BitP1_LaneMatchesNoLaneFill.)
			{
				VpIndicator::Indicator ind(VpIndicator::NextEra(), 256);
				std::atomic<uint64_t> clk{ 0 };
				auto nowUs = [&]() { return clk.fetch_add(3) + 3; };
				AnalysisLane lane(&ind, nowUs);
				VpLaneProducts::HalfLumaProducer p1Prod(nowUs);
				VpLaneProducts::SourceStatsProducer p4Prod(Dims{ 64, 48 }, nowUs);
				lane.RegisterProducer(&p1Prod);
				lane.RegisterProducer(&p4Prod);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				lane.RegisterCpuLiveCompute(kP4SourceStats,
					[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
						return VpLaneProducts::ComputeSourceStats(in[0], Dims{ 64, 48 }, dst, n);
					});

				std::vector<std::pair<ProductId, uint64_t>> pubOrder;
				lane.SetPublishedSink([&](ProductId id, uint64_t seq) { pubOrder.emplace_back(id, seq); });
				int waitTooEarlyHits = 0;
				lane.SetWaitSlotSink([&](ProductId id, uint64_t, WaitSlotReason r, uint8_t, uint64_t) {
					if (id == kP1HalfLuma && r == WaitSlotReason::TooEarly)
						++waitTooEarlyHits;
				});

				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ 64, 48 };
				gs.renderAhead = 0;
				gs.laneLead = 2;
				gs.plannedAhead = 0;
				gs.queueDepth = 4;
				CardProfile card;
				card.vramBudgetBytes = 4ull << 30;
				card.systemRamFreeBytes = 4ull << 30;
				card.uploadGBps = 10.0;
				card.computeScale = 1.0;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				ConsumerDecl c; c.id = 1; c.name = "a10"; AddConsume(c, kP4SourceStats);
				lane.Configure(ls, reg, { c }, gs, card, tier, 1, false);

				std::vector<uint16_t> pixels(64u * 48u, 512u);
				auto makeView = [&](uint64_t seq) {
					SourceFrameView v;
					v.seq = seq; v.luma = pixels.data(); v.width = 64; v.height = 48; v.strideSamples = 64; v.msbShift = 6;
					return v;
				};
				lane.OnSourceFrame(makeView(1));
				(void)lane.OnRenderStart(1, 4000);
				lane.OnFrameRetired(1, 0);
				pubOrder.clear();
				// Deliver frames 2 and 3 ahead: A10 requires BOTH P1(2) AND P1(3) to publish BEFORE P4(2) on StepWorker
				// (non-tautological: without A10 preemption, P4(2) would run right after P1(2) before P1(3)).
				lane.OnSourceFrame(makeView(2));
				lane.OnSourceFrame(makeView(3));
				for (int step = 0; step < 64 && lane.StepWorker(Backend::Cpu, 10000); ++step) {}
				Assert::IsTrue(pubOrder.size() >= 3u, L"A10: lane published P1(2), P1(3), and P4");
				Assert::IsTrue(pubOrder[0].first == kP1HalfLuma && pubOrder[0].second == 2u, L"A10: P1(2) runs first");
				Assert::IsTrue(pubOrder[1].first == kP1HalfLuma && pubOrder[1].second == 3u,
					L"A10: P1(3) must preempt P4(2) on the CPU lane thread");
				// Deliver far ahead (seq 4..12) without retiring -> P1 ring fills and WaitSlotSink reports TooEarly (A11).
				for (uint64_t seq = 4; seq <= 12; ++seq)
					lane.OnSourceFrame(makeView(seq));
				for (int step = 0; step < 128 && lane.StepWorker(Backend::Cpu, 10000); ++step) {}
				Assert::IsTrue(waitTooEarlyHits > 0, L"A11: WaitSlotSink must report WaitSlotReason::TooEarly when ring fills");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(PartD1_SkippedFramesUnwedgeP1RingAndExposeNextExpectedRetire)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PartD1_SkippedFramesUnwedgeP1RingAndExposeNextExpectedRetire)
		{
			using namespace VpSkeleton;
			auto runSkippedSequence = [](bool discardSkippedGap, int& outTooEarly, uint64_t& outPublishedP1) {
				outTooEarly = 0;
				outPublishedP1 = 0;
				const Registry reg = FirstProducts();
				VpIndicator::Indicator ind(VpIndicator::NextEra(), 256);
				std::atomic<uint64_t> clk{ 0 };
				auto nowUs = [&]() { return clk.fetch_add(3) + 3; };
				AnalysisLane lane(&ind, nowUs);
				VpLaneProducts::HalfLumaProducer p1Prod(nowUs);
				lane.RegisterProducer(&p1Prod);
				lane.SetWorkersRunning(true);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				lane.SetPublishedSink([&](ProductId id, uint64_t) {
					if (id == kP1HalfLuma)
						++outPublishedP1;
				});
				lane.SetWaitSlotSink([&](ProductId id, uint64_t, WaitSlotReason r, uint8_t, uint64_t) {
					if (id == kP1HalfLuma && r == WaitSlotReason::TooEarly)
						++outTooEarly;
				});
				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ 64, 48 };
				gs.renderAhead = 0;
				gs.laneLead = 2;
				gs.plannedAhead = 0;
				gs.queueDepth = 4;
				CardProfile card;
				card.vramBudgetBytes = 4ull << 30;
				card.systemRamFreeBytes = 4ull << 30;
				card.uploadGBps = 10.0;
				card.computeScale = 1.0;
				TierInput tier;
				tier.framePeriodMs = 16.67;
				ConsumerDecl c; c.id = 1; c.name = "p1only"; AddConsume(c, kP1HalfLuma);
				lane.Configure(ls, reg, { c }, gs, card, tier, 1, false);
				Assert::AreEqual<uint64_t>(1ull, lane.NextExpectedRetire());

				std::vector<uint16_t> pixels(64u * 48u, 512u);
				auto makeView = [&](uint64_t seq) {
					SourceFrameView v;
					v.seq = seq; v.luma = pixels.data(); v.width = 64; v.height = 48; v.strideSamples = 64; v.msbShift = 6;
					return v;
				};

				// Simulate 60p backlog recovery: 2 of every 3 frames are dropped after P1 runs ahead, rendering 1, 4, 7, ..., 37.
				uint64_t deliveredUpTo = 0;
				for (uint64_t renderSeq = 1; renderSeq <= 37; renderSeq += 3)
				{
					while (deliveredUpTo < renderSeq + 2u)
					{
						++deliveredUpTo;
						lane.OnSourceFrame(makeView(deliveredUpTo));
					}
					for (int step = 0; step < 32 && lane.StepWorker(Backend::Cpu, 10000); ++step) {}
					if (discardSkippedGap)
					{
						const uint64_t nextExp = lane.NextExpectedRetire();
						for (uint64_t d = nextExp; d < renderSeq; ++d)
							lane.OnFrameDropped(d);
					}
					(void)lane.OnRenderStart(renderSeq, 4000);
					lane.OnFrameRetired(renderSeq, 0);
					Assert::AreEqual(renderSeq + 1u, lane.NextExpectedRetire());
				}
			};

			int fixedTooEarly = 0;
			uint64_t fixedPublished = 0;
			runSkippedSequence(true, fixedTooEarly, fixedPublished);
			Assert::AreEqual(0, fixedTooEarly,
				L"Discarding un-notified skipped frames [NextExpectedRetire, seq) must prevent P1 ring TooEarly wedges");
			Assert::IsTrue(fixedPublished >= 30ull,
				L"P1 worker must continue publishing across ring wraparound after skipped frames");

			// Mandatory in-test negative control: without discarding skipped frames before OnRenderStart,
			// ahead-published P1 slots stay Published past ReleaseThrough and wedge Claim on TooEarly.
			int unguardedTooEarly = 0;
			uint64_t unguardedPublished = 0;
			runSkippedSequence(false, unguardedTooEarly, unguardedPublished);
			Assert::IsTrue(unguardedTooEarly > 0,
				L"Negative control: skipping OnFrameDropped on ahead-published slots must trigger WaitSlotReason::TooEarly");
			Assert::IsTrue(unguardedPublished < fixedPublished,
				L"Negative control: wedged ring stalls P1 publications compared to the unwedged path");
		}
	};
}
