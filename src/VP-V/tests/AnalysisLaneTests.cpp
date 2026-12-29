// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Skeleton S3-S7 (src/VP-V/core/AnalysisLane.h): the analysis lane facade on the real SlotTable,
// Indicator, LaneRunner, Regulator, GapScheduler and tier plan, with the real CPU producers P1 + P4 and
// a fake optical-flow P2. Off is inert; shadow flags; 300 frames single-threaded (accepted and
// bit-identical to the live form); regulator drop; FULL floor and recovery; the N1 bounded wait; a
// graph rebuild under running worker threads; worker start/stop; the gap work adapter. CPU only, every
// test bounded.

#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/SkeletonAcquireLane.h>
#include <VP-V/core/FrameSeal.h>
#include <VP-V/core/FramesInFlight.h>
#include <VP-V/modules/drive/led_compensation/LedResyncPolicy.h>
#include <VP-V/modules/input/queue_timing/PulldownResync.h>
#include <VP-V/modules/input/signal/DvResyncReader.h>
#include <VP-V/modules/input/signal/ResyncEventMetrics.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/motion/estimation/MotionResyncReaders.h>
#include <VP-V/modules/input/signal/ResyncDrive.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/signal/ResyncShadow.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuJobs.h>
#include <VP-V/core/FallbackStatus.h>
#include <DebugLog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace AnalysisLaneTestsNs
{
	using namespace VpSkeleton;
	using VpIndicator::Indicator;
	using VpResync::Cause;

	constexpr uint32_t kW = 64;
	constexpr uint32_t kH = 48;

	bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

	bool AnyLine(const std::vector<std::string>& lines, const char* part)
	{
		for (const std::string& l : lines)
			if (Has(l, part))
				return true;
		return false;
	}

	// Fake optical-flow producer: two chunks, then its (immediately passed) fence. No bytes.
	class FakeOfa : public ILaneProducer {
	public:
		explicit FakeOfa(ProductId id = kP2VectorPair) : id_(id) {}
		ProductId Product() const override { return id_; }
		bool Begin(const LaneJobContext&) override
		{
			chunks_ = 0;
			signal_ = ++counter_;
			completed_ = 0;
			return true;
		}
		ChunkResult RunChunk(const LaneJobContext&, uint32_t) override
		{
			if (hold)
				return ChunkResult::More;   // B3 X1 tests: the job stays Writing until released
			if (++chunks_ < 2)
				return ChunkResult::More;
			completed_ = signal_;
			return ChunkResult::Done;
		}
		uint64_t ProducerSignal() const override { return signal_; }
		uint64_t ProducerCompleted() const override { return completed_; }
		void Cancel(const LaneJobContext&) override { completed_ = signal_; }
		bool hold = false;

	private:
		ProductId id_;
		uint32_t chunks_ = 0;
		uint64_t signal_ = 0;
		uint64_t completed_ = 0;
		uint64_t counter_ = 0;
	};

	// Counts the GPU-compute work the lane records on the render thread.
	class FakeDispatcher : public IGpuDispatcher {
	public:
		bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override { ++dispatched; return true; }
		bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { ++live; return true; }
		int dispatched = 0;
		int live = 0;
	};

	ConsumerDecl Consumer(uint16_t id, std::initializer_list<ProductId> products, bool reduced = false)
	{
		ConsumerDecl c;
		c.id = id;
		c.hasReducedMode = reduced;
		for (ProductId p : products)
			AddConsume(c, p);
		return c;
	}

	// REG-1: the regulator sheds optional fill only (P5, P6, P9, P10c, P12). The lane tests that exercise shedding use P5
	// declared like P2 (fake optical-flow engine, reduced variants, inputs P1 lag 0/1) at P5's own tier T1, so the
	// regulator has one optional-fill step above the T0 floor while the core products P1/P2/P4 are never sheddable.
	inline Registry FillRegistry()
	{
		std::vector<ProductDecl> d = FirstProducts().All();
		ProductDecl f = d[kP2VectorPair];
		f.id = kP5MonitorTiles;
		f.tier = Tier::T1;
		d[kP5MonitorTiles] = f;
		return Registry(d);
	}

	struct Rig {
		Registry reg = FirstProducts();
		std::vector<ConsumerDecl> consumers;
		GraphSettings gs;
		CardProfile card;
		TierInput tier;
		std::atomic<uint64_t> clock{ 0 };
		Indicator ind;
		AnalysisLane lane;
		VpLaneProducts::HalfLumaProducer p1;
		VpLaneProducts::SourceStatsProducer p4;
		FakeOfa p2;
		FakeOfa p5{ kP5MonitorTiles };   // REG-1: the optional-fill product (registered always; ignored when not in the graph)
		std::vector<uint16_t> store;
		std::atomic<int> p2Live{ 0 };
		std::atomic<int> p5Live{ 0 };
		size_t frames;
		bool registered = false;

		explicit Rig(size_t frameCount = 320)
			: ind(VpIndicator::NextEra(), 256)
			, lane(&ind, [this]() { return clock.fetch_add(3) + 3; })
			, p1([this]() { return clock.fetch_add(3) + 3; })
			, p4(Dims{ kW, kH }, [this]() { return clock.fetch_add(3) + 3; })
			, frames(frameCount)
		{
			consumers.push_back(Consumer(1, { kP4SourceStats, kP2VectorPair }));
			gs.dims.width = kW;
			gs.dims.height = kH;
			gs.renderAhead = 0;
			gs.laneLead = 1;
			gs.queueDepth = 4;
			gs.lookAheadWalk = 0;
			gs.ofaPresent = true;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			card.uploadGBps = 10.0;
			card.computeScale = 1.0;
			card.ofaPresent = true;
			card.ofaMsPerPairRef = 2.0;
			tier.framePeriodMs = 40.0;
			store.resize(frames * kW * kH);
			uint32_t x = 12345u;
			for (size_t i = 0; i < store.size(); ++i) {
				x = x * 1664525u + 1013904223u;
				store[i] = uint16_t((x >> 12) & 0xFFFFu);
			}
		}

		SourceFrameView View(uint64_t seq) const
		{
			SourceFrameView v;
			v.seq = seq;
			v.luma = store.data() + size_t(seq % frames) * kW * kH;
			v.width = kW;
			v.height = kH;
			v.strideSamples = kW;
			return v;
		}

		void Register()
		{
			if (registered)
				return;
			registered = true;
			lane.RegisterProducer(&p1);
			lane.RegisterProducer(&p2);
			lane.RegisterProducer(&p4);
			lane.RegisterProducer(&p5);
			lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			lane.RegisterCpuLiveCompute(kP4SourceStats,
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					return VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});
			lane.SetLiveFill([this](const Node& n, uint64_t, int, Header&, uint32_t) {
				p2Live.fetch_add(1);
				if (n.id == kP5MonitorTiles)
					p5Live.fetch_add(1);
				return true;
			});
		}

		// REG-1: add the optional-fill product P5 (FillRegistry) with one consumer; call before Configure.
		void AddFill(bool reduced = true)
		{
			reg = FillRegistry();
			consumers.push_back(Consumer(9, { kP5MonitorTiles }, reduced));
		}

		LaneSettings Settings(LaneSettings::Mode mode) const
		{
			LaneSettings s;
			s.mode = mode;
			return s;
		}

		uint32_t Configure(LaneSettings::Mode mode, bool hostDet = false, uint64_t fromSeq = 0)
		{
			Register();
			return lane.Configure(Settings(mode), reg, consumers, gs, card, tier, fromSeq, hostDet);
		}
		uint32_t Configure(const LaneSettings& s, bool hostDet = false, uint64_t fromSeq = 0)
		{
			Register();
			return lane.Configure(s, reg, consumers, gs, card, tier, fromSeq, hostDet);
		}

		// Single-threaded: both worker backends until neither makes progress (bounded).
		void Pump()
		{
			for (int i = 0; i < 20000; ++i) {
				const bool a = lane.StepWorker(Backend::Ofa, 1000);
				const bool b = lane.StepWorker(Backend::Cpu, 1000);
				if (!a && !b)
					return;
			}
			Assert::Fail(L"pump did not settle");
		}

		// Frame s: arrive s + 1 (lead 1), run the lane, seal at the render start. A copy of the results.
		std::vector<ProductFrameResult> Begin(uint64_t s)
		{
			lane.OnSourceFrame(View(s + 1));
			Pump();
			return lane.OnRenderStart(s, 4000);
		}
		void End(uint64_t s)
		{
			lane.OnFrameRetired(s, 0);
			lane.OnFrameTiming(s, 10.0, 1.0, false);
		}

		static const ProductFrameResult& Res(const std::vector<ProductFrameResult>& r, ProductId id)
		{
			for (const ProductFrameResult& x : r)
				if (x.id == id)
					return x;
			Assert::Fail(L"product not in the results");
			return r[0];
		}

		std::vector<uint8_t> Bytes(ProductId id, uint64_t s)
		{
			const std::shared_ptr<LaneState> st = lane.State();
			std::vector<uint8_t> v;
			const int idx = st->IndexOf(id);
			if (idx < 0 || !st->bufs[size_t(idx)])
				return v;
			const ReadInfo ri = st->table->At(size_t(idx)).Read(s);
			CpuBuffers& b = *st->bufs[size_t(idx)];
			if (ri.kind == ReadInfo::Ring)
				v.assign(b.Ring(size_t(ri.index)), b.Ring(size_t(ri.index)) + b.Bytes());
			else if (ri.kind == ReadInfo::Live)
				v.assign(b.Live(size_t(ri.index)), b.Live(size_t(ri.index)) + b.Bytes());
			return v;
		}

		std::vector<uint8_t> ExpectedHalf(uint64_t s) const
		{
			const SourceFrameView v = View(s);
			std::vector<uint8_t> out(VpLaneProducts::HalfLumaBytes(Dims{ kW, kH }));
			Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(v, out.data(), out.size()), L"reference half luma");
			return out;
		}
		std::vector<uint8_t> ExpectedStats(const std::vector<uint8_t>& half) const
		{
			std::vector<uint8_t> out(kStatsBytesLocal(), 0);
			Assert::IsTrue(VpLaneProducts::ComputeSourceStats(half.data(), Dims{ kW, kH }, out.data(), out.size()),
				L"reference stats");
			return out;
		}
		static size_t kStatsBytesLocal() { return size_t(VpLaneProducts::kStatsBytes); }
	};

	uint64_t Digest(LaneState& st)
	{
		uint64_t d = 0;
		for (size_t i = 0; i < st.table->Count(); ++i) {
			const SlotCounters& c = st.table->At(i).Counters();
			d += c.claims.load() + c.published.load() + c.lateDiscards.load() + c.abandoned.load() + c.sealed.load()
			     + c.live.load() + c.late.load() + c.missing.load() + c.orderErrors.load();
			const LaneProductCounters& r = st.runner->Counters(st.table->NodeAt(i).id);
			d += r.published.load() + r.abandoned.load() + r.cancelled.load() + r.laneUs.load() + r.staleSkips.load();
		}
		return d;
	}

	// CF-C REGULATOR (p3-audit\cf-c-spec.md, "Job REGULATOR"): Regulator::SummaryLine() and RegLedgerLine(const RegTrace&)
	// through SFINAE probes, so this file compiles on the base, where the two tests below fail on the missing name.
	struct RegStr
	{
		bool present = false;
		std::string s;
	};
	template <class R>
	auto ProbeRegSummary(const R& r, int) -> decltype(void(std::string(r.SummaryLine())), RegStr())
	{
		RegStr s;
		s.present = true;
		s.s = r.SummaryLine();
		return s;
	}
	template <class R>
	RegStr ProbeRegSummary(const R&, long) { return RegStr(); }
	template <class T>
	auto ProbeRegLedger(const T& t, int) -> decltype(void(std::string(RegLedgerLine(t))), RegStr())
	{
		RegStr s;
		s.present = true;
		s.s = RegLedgerLine(t);
		return s;
	}
	template <class T>
	RegStr ProbeRegLedger(const T&, long) { return RegStr(); }

	std::vector<RegTrace> AllRegTraces(const AnalysisLane& lane)
	{
		std::vector<RegTrace> t(Regulator::kTraceCapacity);
		t.resize(lane.RegulatorTraces(t.data(), t.size()));
		return t;
	}

	// Captures DebugLog messages through the external sink while alive (as ResyncExtensionTests.cpp).
	struct RegLogCapture
	{
		static std::mutex& Mutex()
		{
			static std::mutex m;
			return m;
		}
		static std::vector<std::string>& Lines()
		{
			static std::vector<std::string> v;
			return v;
		}
		static void __cdecl Sink(const char* msg)
		{
			if (!msg)
				return;
			std::lock_guard<std::mutex> lock(Mutex());
			Lines().emplace_back(msg);
		}
		RegLogCapture()
		{
			{
				std::lock_guard<std::mutex> lock(Mutex());
				Lines().clear();
			}
			DebugLog::SetExternalSink(&Sink);
		}
		~RegLogCapture() { DebugLog::SetExternalSink(nullptr); }
		// Captured messages containing `part`, trailing line breaks and spaces removed.
		std::vector<std::string> With(const char* part) const
		{
			std::lock_guard<std::mutex> lock(Mutex());
			std::vector<std::string> out;
			for (std::string l : Lines()) {
				if (l.find(part) == std::string::npos)
					continue;
				while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' '))
					l.pop_back();
				out.push_back(l);
			}
			return out;
		}
	};

	// Rig for the two CF-C REGULATOR tests: the fill P5 (reduced mode, not deterministic) and three calm frames; the tests
	// then feed two windows of missed deadlines (as RegulatorDropDeclinesAndEngagesFallback): back-offs and the fill dropped.
	void ConfigureWithTheFill(Rig& r)
	{
		r.AddFill(true);
		r.Configure(LaneSettings::Mode::On, false);
		r.lane.OnSourceFrame(r.View(0));
		for (uint64_t s = 0; s < 3; ++s) {
			r.Begin(s);
			r.End(s);
		}
	}

	TEST_CLASS(AnalysisLaneTests)
	{
	public:
		// 0. A graph with a look-ahead input is built (W1-SKG: the K1 seal rule exists); a short queue still resolves to the
		//    causal form, visibly. The lead graph seals through the stamp source: nothing is refused any more.
		TEST_METHOD(LookAheadGraphBuildsAndSealsWithTheK1Rule)
		{
			Rig r;
			r.reg = SkeletonProducts();
			r.consumers.clear();
			ConsumerDecl c;
			c.id = 9;
			c.name = "smoothed camera reader";
			AddConsume(c, kP9CameraSmoothed);
			r.consumers.push_back(c);
			r.gs.laneLead = 3;
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(r.lane.Active(), L"the look-ahead graph builds");
			for (const FallbackCatalog::Decision& d : r.lane.Fallbacks())
				Assert::IsFalse(d.id == "analysis_lane" && d.engaged && d.reason.find("look-ahead") != std::string::npos,
					L"no look-ahead refusal any more");
			Assert::IsTrue(r.lane.State()->table->Valid());
			Assert::IsFalse(r.lane.OnRenderStart(0, 4000).empty(), L"the frame is sealed and indexed");
			// A short queue (lane lead 1) resolves P9 to the causal P7: the lane builds.
			r.gs.laneLead = 1;
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(r.lane.Active(), L"causal form runs");
		}

		// 1. Off is inert: nothing built, no hook acts, no thread.
		TEST_METHOD(OffIsInert)
		{
			Rig r;
			Assert::IsTrue(r.Configure(LaneSettings::Mode::Off) == 0, L"Configure returns 0");
			Assert::IsTrue(!r.lane.Active() && r.lane.State() == nullptr, L"no state allocated");
			Assert::IsTrue(r.lane.Rebuilds() == 0, L"no graph built");
			const uint64_t wake = r.lane.WakeCount();
			r.lane.OnSourceFrame(r.View(0));
			Assert::IsTrue(r.lane.WakeCount() == wake, L"no wake");
			Assert::IsTrue(!r.lane.StepWorker(Backend::Cpu, 100) && !r.lane.StepWorker(Backend::Ofa, 100), L"no step");
			Assert::IsTrue(r.lane.OnRenderStart(0, 4000).empty(), L"no results");
			Assert::IsTrue(!r.ind.HasSealed(), L"the indicator is untouched (nothing sealed)");
			Assert::IsTrue(r.ind.Total(VpIndicator::kGraph) == 0, L"no graph event");
			Assert::IsTrue(r.lane.DeterministicWaitUs(0, 4000) == 0, L"no wait");
			Assert::IsTrue(r.lane.OnPostSubmitGap(100000).chunks == 0, L"no gap work");
			r.lane.OnFrameRetired(0, 0);
			r.lane.OnFrameDropped(1);
			r.lane.OnFrameTiming(0, 10.0, 1.0, false);
			r.lane.OnCut();
			Assert::IsTrue(r.lane.GetRegulator().MaxLevel() == 0, L"regulator empty");
			const std::vector<std::string> lines = r.lane.StatusLines();
			Assert::IsTrue(lines.size() == 1 && Has(lines[0], "off"), L"one status line: off");
			const std::vector<FallbackCatalog::Decision> fb = r.lane.Fallbacks();
			Assert::IsTrue(fb.size() == 3, L"three decisions");
			for (const FallbackCatalog::Decision& d : fb)
				Assert::IsTrue(!d.engaged, L"nothing engaged");
			LaneWorkerThreads t(r.lane);
			Assert::IsTrue(!t.Start() && !t.Running(), L"no thread in Off mode");
			t.Stop();
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Original, L"Bill's walk");
		}

		// 2. The five config keys.
		TEST_METHOD(ParseKeys)
		{
			LaneSettings s;
			Assert::IsTrue(s.mode == LaneSettings::Mode::Off && s.chunkUs == 0 && s.testWaitUs == 0, L"defaults (OD 11-29 (1): analysis_lane default off)");
			Assert::IsTrue(s.deterministic == LaneSettings::Det::Auto && s.walk == VpLaneProducts::WalkSource::Original, L"defaults 2");
			Assert::IsTrue(s.Parse("analysis_lane", "shadow") && s.mode == LaneSettings::Mode::Shadow, L"shadow");
			Assert::IsTrue(s.Parse("analysis_lane", "ON") && s.mode == LaneSettings::Mode::On, L"on, case-insensitive");
			Assert::IsTrue(s.Parse("analysis_lane", "off") && s.mode == LaneSettings::Mode::Off, L"off");
			Assert::IsTrue(!s.Parse("analysis_lane", "maybe") && s.mode == LaneSettings::Mode::Off, L"bad value leaves it");
			Assert::IsTrue(s.Parse("analysis_lane_chunk_us", "250") && s.chunkUs == 250u, L"chunk");
			Assert::IsTrue(!s.Parse("analysis_lane_chunk_us", "-1") && !s.Parse("analysis_lane_chunk_us", "") && s.chunkUs == 250u, L"bad chunk");
			Assert::IsTrue(s.Parse("analysis_lane_deterministic", "on") && s.deterministic == LaneSettings::Det::On, L"det on");
			Assert::IsTrue(s.Parse("analysis_lane_deterministic", "Off") && s.deterministic == LaneSettings::Det::Off, L"det off");
			Assert::IsTrue(s.Parse("analysis_lane_deterministic", "auto") && s.deterministic == LaneSettings::Det::Auto, L"det auto");
			Assert::IsTrue(s.Parse("analysis_lane_test_wait_ms", "3") && s.testWaitUs == 3000u, L"test wait ms -> us");
			Assert::IsTrue(s.Parse("source_stats_walk", "lane") && s.walk == VpLaneProducts::WalkSource::Lane, L"walk lane");
			Assert::IsTrue(s.Parse("source_stats_walk", "original") && s.walk == VpLaneProducts::WalkSource::Original, L"walk original");
			Assert::IsTrue(!s.Parse("source_stats_walk", "both"), L"bad walk");
			Assert::IsTrue(!s.Parse("analysis_lane_unknown", "1") && !s.Parse(nullptr, "1"), L"unknown key");
		}

		// 3. Shadow computes the same results and flags them; On does not.
		TEST_METHOD(ShadowFlagsResults)
		{
			Rig sh;
			Assert::IsTrue(sh.Configure(LaneSettings::Mode::Shadow) != 0, L"first build reports reasons");
			Assert::IsTrue(sh.lane.Active() && sh.lane.ShadowOnly(), L"shadow flagged");
			sh.lane.OnSourceFrame(sh.View(0));
			for (uint64_t s = 0; s < 6; ++s) {
				const std::vector<ProductFrameResult> res = sh.Begin(s);
				Assert::IsTrue(Rig::Res(res, kP1HalfLuma).seal.reason == SealReason::Accepted, L"results computed in shadow");
				sh.End(s);
			}
			Assert::IsTrue(AnyLine(sh.lane.StatusLines(), "shadow"), L"status says shadow");

			Rig on;
			on.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(on.lane.Active() && !on.lane.ShadowOnly(), L"on is not shadow");
			Assert::IsTrue(AnyLine(on.lane.StatusLines(), "Analysis lane: on"), L"status says on");
		}

		// 4. 300 frames, single threaded: everything accepted on time, bit-identical to the live form.
		TEST_METHOD(EndToEnd300FramesAcceptedAndBitIdentical)
		{
			Rig r;
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On) != 0, L"built");
			r.lane.OnSourceFrame(r.View(0));
			uint64_t p2Accepted = 0;
			for (uint64_t s = 0; s < 300; ++s) {
				const std::vector<ProductFrameResult> res = r.Begin(s);
				const ProductFrameResult& a = Rig::Res(res, kP1HalfLuma);
				const ProductFrameResult& b = Rig::Res(res, kP4SourceStats);
				const ProductFrameResult& o = Rig::Res(res, kP2VectorPair);
				Assert::IsTrue(a.seal.reason == SealReason::Accepted && !a.liveFilled, L"P1 accepted");
				Assert::IsTrue(b.seal.reason == SealReason::Accepted && !b.liveFilled, L"P4 accepted");
				if (s >= 1) {
					Assert::IsTrue(o.seal.reason == SealReason::Accepted && !o.liveFilled, L"P2 accepted");
					++p2Accepted;
				} else {
					Assert::IsTrue(o.final == SealOutcome::Unavailable, L"P2(0) has no previous frame");
				}
				const std::vector<uint8_t> half = r.ExpectedHalf(s);
				Assert::IsTrue(r.Bytes(kP1HalfLuma, s) == half, L"P1 bytes = the one-shot form");
				Assert::IsTrue(r.Bytes(kP4SourceStats, s) == r.ExpectedStats(half), L"P4 bytes = the one-shot form");
				r.End(s);
			}
			const std::shared_ptr<LaneState> st = r.lane.State();
			Assert::IsTrue(p2Accepted == 299, L"299 P2 results from the lane");
			Assert::IsTrue(st->table->LiveFills() == 0, L"no live fill was needed");
			Assert::IsTrue(r.p2Live.load() == 0, L"the fake P2 live fill never ran");
			Assert::IsTrue(st->runner->Counters(kP1HalfLuma).published.load() >= 300, L"P1 published for every frame");
			Assert::IsTrue(st->runner->Counters(kP4SourceStats).latePublishes.load() == 0, L"nothing late");
			Assert::IsTrue(r.lane.TotalAhead() >= 300u + 300u + 299u, L"all counted ahead");
			Assert::IsTrue(r.lane.GetRegulator().Level() == r.lane.GetRegulator().MaxLevel(), L"regulator untouched");
			Assert::IsTrue(!r.lane.Fallbacks()[0].engaged, L"no analysis_lane fallback");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "lane on time"), L"lead state on the status");
			Assert::IsTrue(r.lane.Lead() == LeadState::Ok, L"lead ok");
		}

		// 5. A regulator drop: the product declines (FillDeclined) and analysis_lane is engaged.
		// REG-1: only optional fill is dropped (here P5); the core P2 (reduced mode) and P4 (none) stay laned, never
		// dropped or forced live (before REG-1: P2 dropped, P4 forced live).
		TEST_METHOD(RegulatorDropDeclinesAndEngagesFallback)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP2VectorPair }, true));    // may run reduced
			r.consumers.push_back(Consumer(2, { kP4SourceStats }, false));  // may not
			r.AddFill(true);                                                // P5 fill, may run reduced
			r.Configure(LaneSettings::Mode::On, false);
			r.lane.OnSourceFrame(r.View(0));
			for (uint64_t s = 0; s < 3; ++s) {
				const std::vector<ProductFrameResult> res = r.Begin(s);
				Assert::IsTrue(Rig::Res(res, kP5MonitorTiles).seal.reason == SealReason::Accepted || s == 0, L"the fill runs at first");
				Assert::IsTrue(Rig::Res(res, kP2VectorPair).seal.reason == SealReason::Accepted || s == 0, L"P2 runs at first");
				r.End(s);
			}
			// Two windows of missed deadlines: the level halves twice.
			for (uint64_t i = 0; i < 100; ++i)
				r.lane.OnFrameTiming(1000 + i, -5.0, 1.0, true);
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.StateOf(kP5MonitorTiles) == ProductState::Dropped, L"the fill dropped (reduced mode, not deterministic)");
			Assert::IsTrue(reg.StateOf(kP2VectorPair) == ProductState::Laned, L"core P2 never dropped");
			Assert::IsTrue(reg.StateOf(kP4SourceStats) == ProductState::Laned, L"core P4 never forced live");
			Assert::IsTrue(reg.ForcedLiveIds().empty(), L"nothing forced live");
			for (uint64_t s = 3; s < 9; ++s) {
				const std::vector<ProductFrameResult> res = r.Begin(s);
				const ProductFrameResult& o = Rig::Res(res, kP5MonitorTiles);
				// Frame 3 was published ahead before the drop and may still be accepted; later ones decline.
				Assert::IsTrue(s == 3 || (o.final == SealOutcome::Unavailable && o.finalReason == SealReason::FillDeclined),
					L"dropped product declines, visibly");
				Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::Accepted, L"core P4 stays laned");
				Assert::IsTrue(Rig::Res(res, kP2VectorPair).seal.reason == SealReason::Accepted, L"core P2 stays laned");
				r.End(s);
			}
			Assert::IsTrue(r.lane.State()->table->FillDeclines() >= 5, L"declines counted");
			Assert::IsTrue(r.p5Live.load() == 0, L"the dropped product never reached the live fill");
			const std::vector<FallbackCatalog::Decision> fb = r.lane.Fallbacks();
			Assert::IsTrue(fb[0].id == "analysis_lane" && fb[0].engaged, L"analysis_lane engaged");
			Assert::IsTrue(Has(fb[0].reason, "dropped") && !Has(fb[0].reason, "forced live"), L"reason names the drop, no forced live");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "dropped"), L"status shows it");
			RegTrace tr[32];
			Assert::IsTrue(r.lane.RegulatorTraces(tr, 32) > 0, L"regulator traces for the diagnostics");
		}

		// 6. A FULL Advance: the regulator floors, in-flight lane work is rejected at the seal, then it recovers.
		TEST_METHOD(FullAdvanceFloorsRegulatorAndRecovers)
		{
			Rig r;
			r.AddFill();   // REG-1: a T1 fill step above the T0 floor (the core products have no ladder step)
			r.Configure(LaneSettings::Mode::On, false);
			r.lane.OnSourceFrame(r.View(0));
			for (uint64_t s = 0; s < 10; ++s) {
				r.Begin(s);
				r.End(s);
			}
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.Level() == reg.MaxLevel() && reg.MaxLevel() > reg.T0StepCount(), L"full level before");
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 10);
			const std::vector<ProductFrameResult> f10 = r.Begin(10);
			Assert::IsTrue(Rig::Res(f10, kP1HalfLuma).seal.reason == SealReason::StampMismatch, L"lane work from before the event is rejected");
			Assert::IsTrue(Rig::Res(f10, kP1HalfLuma).liveFilled && Rig::Res(f10, kP1HalfLuma).final == SealOutcome::Sealed, L"filled live");
			Assert::IsTrue(Rig::Res(f10, kP4SourceStats).liveFilled, L"P4 live too");
			Assert::IsTrue(reg.LaneLevel() == reg.T0StepCount(), L"the regulator floored");
			Assert::IsTrue(reg.StateOf(kP2VectorPair) == ProductState::Laned && reg.StateOf(kP4SourceStats) == ProductState::Laned,
				L"REG-1: the floor never touches core products");
			r.End(10);
			const std::vector<ProductFrameResult> f11 = r.Begin(11);
			Assert::IsTrue(Rig::Res(f11, kP1HalfLuma).seal.reason == SealReason::Accepted, L"P1 started after the event is accepted");
			r.End(11);
			for (uint64_t s = 12; s < 20; ++s) {
				const std::vector<ProductFrameResult> res = r.Begin(s);
				Assert::IsTrue(Rig::Res(res, kP1HalfLuma).seal.reason == SealReason::Accepted, L"P1 recovered");
				Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::Accepted, L"P4 recovered");
				Assert::IsTrue(Rig::Res(res, kP2VectorPair).seal.reason == SealReason::Accepted, L"P2 recovered");
				r.End(s);
			}
		}

		// 7. N1: a deterministic run waits (bounded) for the OFA product, counts a missed bound once.
		TEST_METHOD(DeterministicWaitBoundedAndCounted)
		{
			// The OFA worker runs while the host waits: the wait ends early, nothing missed.
			{
				Rig r;
				r.Configure(LaneSettings::Mode::On, true);
				Assert::IsTrue(r.lane.Deterministic(), L"auto follows the host");
				r.lane.OnSourceFrame(r.View(0));
				r.lane.OnSourceFrame(r.View(1));
				for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
				r.lane.OnRenderStart(0, 4000);   // frame 0 sealed without a wait
				uint32_t w = 0;
				int calls = 0;
				while ((w = r.lane.DeterministicWaitUs(1, 4000)) > 0) {
					Assert::IsTrue(w <= 500u, L"each wait is short");
					Assert::IsTrue(++calls < 20, L"bounded");
					if (calls > 1)
						r.lane.StepWorker(Backend::Ofa, 1000);
				}
				Assert::IsTrue(calls >= 2 && calls <= 6, L"waited for the OFA job");
				Assert::IsTrue(r.lane.State()->table->At(size_t(r.lane.State()->IndexOf(kP2VectorPair))).StateOf(1) == SlotState::Published, L"P2(1) published");
				Assert::IsTrue(r.lane.MissedBounds() == 0, L"no bound missed");
				const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(1, 4000);
				Assert::IsTrue(Rig::Res(res, kP2VectorPair).seal.reason == SealReason::Accepted, L"P2(1) from the lane");
				Assert::IsTrue(!r.lane.Fallbacks()[1].engaged, L"no determinism fallback");
			}
			// The OFA worker never runs: the bound runs out once, counted once.
			{
				Rig r;
				r.Configure(LaneSettings::Mode::On, true);
				r.lane.OnSourceFrame(r.View(0));
				r.lane.OnSourceFrame(r.View(1));
				for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
				r.lane.OnRenderStart(0, 4000);
				uint32_t total = 0;
				int calls = 0;
				uint32_t w = 0;
				while ((w = r.lane.DeterministicWaitUs(1, 4000)) > 0) {
					total += w;
					Assert::IsTrue(++calls < 50, L"bounded");
				}
				Assert::IsTrue(calls == 7 && total == 3200u, L"slack 4000 us minus the guard (the regulator margin, 800 us)");
				Assert::IsTrue(r.lane.MissedBounds() == 1, L"one missed bound");
				Assert::IsTrue(r.lane.DeterministicWaitUs(1, 4000) == 0 && r.lane.MissedBounds() == 1, L"counted once per frame");
				const std::vector<FallbackCatalog::Decision> fb = r.lane.Fallbacks();
				Assert::IsTrue(fb[1].id == "analysis_lane_determinism" && fb[1].engaged, L"determinism decision engaged");
				Assert::IsTrue(AnyLine(r.lane.StatusLines(), "missed the wait bound"), L"status shows it");
				// Not a deterministic run: no wait at all.
				Rig n;
				n.Configure(LaneSettings::Mode::On, false);
				n.lane.OnSourceFrame(n.View(0));
				Assert::IsTrue(n.lane.DeterministicWaitUs(0, 4000) == 0, L"non-deterministic: seal now");
			}
		}

		// B3 X1 (audit MUST 1): the first products with P2 declaring seal lag 2.
		static Registry LaggedP2(uint8_t lag)
		{
			std::vector<ProductDecl> d = FirstProducts().All();
			d[kP2VectorPair].sealLag = lag;
			return Registry(std::move(d));
		}

		// Frames 0..2 of a deterministic run over a lagged P2 with its OFA job held (Writing): P2 is pending at every N; render
		// start 2 finalises P2(0) (no previous frame: absent). Then the held job of P2(1) starts; frame 4 arrives.
		static void LaggedRunToFrameThree(Rig& r)
		{
			r.reg = LaggedP2(2);
			r.p2.hold = true;
			r.Configure(LaneSettings::Mode::On, true);
			Assert::IsTrue(r.lane.Active() && r.lane.Deterministic());
			const Node* n = r.lane.State()->table->NodeOf(kP2VectorPair);
			Assert::IsTrue(n != nullptr && n->sealLag == 2u, L"P2 runs at seal lag 2");
			r.lane.OnSourceFrame(r.View(0));
			for (uint64_t s = 0; s < 3; ++s) {
				r.lane.OnSourceFrame(r.View(s + 1));
				for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
				if (s < 2)
					Assert::IsTrue(r.lane.DeterministicWaitUs(s, 4000) == 0, L"no wait at N for a lagged product");
				Assert::IsTrue(Rig::Res(r.lane.OnRenderStart(s, 4000), kP2VectorPair).pending, L"P2 pending at N");
				r.End(s);
				for (int i = 0; i < 4; ++i)
					r.lane.StepWorker(Backend::Ofa, 1000);
			}
			r.lane.OnSourceFrame(r.View(4));
			for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			const SlotSet& set = r.lane.State()->table->At(size_t(r.lane.State()->IndexOf(kP2VectorPair)));
			Assert::IsTrue(set.StateOf(1) == SlotState::Writing, L"the held lane job of P2(1) runs past its frame's seal");
		}

		// B3 X1 (audit MUST 1): a deterministic run waits (bounded, counted) for a lagged product's frame N at its FINAL seal
		// N + sealLag, so whether the frame is late (lane result) or live-filled never depends on the wall clock.
		TEST_METHOD(DeterministicRunWaitsForALaggedProductAtItsFinalSeal)
		{
			// The OFA job finishes while the host waits at render start 3: P2(1) is accepted at its final seal (LATE).
			{
				Rig r;
				LaggedRunToFrameThree(r);
				uint32_t w = 0;
				int calls = 0;
				while ((w = r.lane.DeterministicWaitUs(3, 4000)) > 0) {
					Assert::IsTrue(w <= 500u, L"each wait is short");
					Assert::IsTrue(++calls < 20, L"bounded");
					r.p2.hold = false;
					r.lane.StepWorker(Backend::Ofa, 1000);
				}
				Assert::IsTrue(calls >= 1, L"waited for P2(1) at its final seal");
				Assert::IsTrue(r.lane.MissedBounds() == 0, L"no bound missed");
				const SlotSet& set = r.lane.State()->table->At(size_t(r.lane.State()->IndexOf(kP2VectorPair)));
				Assert::IsTrue(set.StateOf(1) == SlotState::Published, L"P2(1) published after its frame was sealed (pending)");
				const int live = r.p2Live.load();
				r.lane.OnRenderStart(3, 4000);
				Assert::AreEqual(uint64_t(1), set.Counters().sealLate.load(), L"P2(1) late: the lane result");
				Assert::AreEqual(uint64_t(0), set.Counters().sealLiveFilled.load());
				Assert::AreEqual(live, r.p2Live.load(), L"not live-filled");
				Assert::IsTrue(!r.lane.Fallbacks()[1].engaged, L"no determinism fallback");
			}
			// The OFA job never finishes: the bound runs out once (counted, visible) and P2(1) is live-filled at its final seal.
			{
				Rig r;
				LaggedRunToFrameThree(r);
				uint32_t total = 0;
				int calls = 0;
				uint32_t w = 0;
				while ((w = r.lane.DeterministicWaitUs(3, 4000)) > 0) {
					total += w;
					Assert::IsTrue(++calls < 50, L"bounded");
				}
				Assert::IsTrue(total == 3200u, L"the same bound as an on-time product: slack minus the guard");
				Assert::IsTrue(r.lane.MissedBounds() == 1, L"one missed bound");
				const SlotSet& set = r.lane.State()->table->At(size_t(r.lane.State()->IndexOf(kP2VectorPair)));
				const int live = r.p2Live.load();
				r.lane.OnRenderStart(3, 4000);
				Assert::AreEqual(uint64_t(1), set.Counters().sealLiveFilled.load(), L"P2(1) live-filled at its final seal");
				Assert::AreEqual(live + 1, r.p2Live.load());
				Assert::AreEqual(uint64_t(0), set.Counters().sealLate.load());
				Assert::IsTrue(r.lane.Fallbacks()[1].id == "analysis_lane_determinism" && r.lane.Fallbacks()[1].engaged);
			}
		}

		// B3 X1 (audit SHOULD 3): a declared seal lag forced to 0 by the mode is a Fallbacks entry (Ctrl+I / Config / Ctrl+Alt+D),
		// appended only while engaged.
		TEST_METHOD(ASealLagForcedToZeroIsAFallbacksEntry)
		{
			Rig r;
			r.reg = LaggedP2(2);
			r.gs.queueMode = QueueMode::Competitive;
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(r.lane.Active());
			Assert::IsTrue(r.lane.State()->graph.sealLagForcedZero);
			bool entry = false;
			for (const FallbackCatalog::Decision& d : r.lane.Fallbacks())
				entry = entry || (d.id == "analysis_seal_lag_zero" && d.engaged && Has(d.reason, "vector"));
			Assert::IsTrue(entry, L"engaged, naming the product");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "run at seal lag 0"), L"status line too");
			Rig plain;
			plain.Configure(LaneSettings::Mode::On);
			for (const FallbackCatalog::Decision& d : plain.lane.Fallbacks())
				Assert::IsFalse(d.id == "analysis_seal_lag_zero", L"no entry without a declared lag: the list keeps its shape");
		}

		// 8. The explicit test wait works without a deterministic run and replaces the slack bound.
		TEST_METHOD(ExplicitTestWait)
		{
			Rig r;
			LaneSettings s = r.Settings(LaneSettings::Mode::On);
			Assert::IsTrue(s.Parse("analysis_lane_deterministic", "off") && s.Parse("analysis_lane_test_wait_ms", "1"), L"keys");
			r.Configure(s, true);
			Assert::IsTrue(!r.lane.Deterministic(), L"explicitly not deterministic");
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			r.lane.OnRenderStart(0, 4000);
			uint32_t total = 0;
			int calls = 0;
			uint32_t w = 0;
			while ((w = r.lane.DeterministicWaitUs(1, 4000)) > 0) {
				total += w;
				Assert::IsTrue(++calls < 20, L"bounded");
			}
			Assert::IsTrue(total == 1000u && calls == 2, L"the bound is the explicit 1 ms");
			Assert::IsTrue(r.lane.MissedBounds() == 1, L"counted");
			Assert::IsTrue(!r.lane.Fallbacks()[1].engaged, L"the determinism decision is for deterministic runs only");
		}

		// 9. A graph rebuild under running worker threads: the shared_ptr swap, no crash, the old table untouched.
		TEST_METHOD(RebuildUnderRunningWorkers)
		{
			Rig r(420);
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On) != 0, L"built");
			LaneWorkerThreads workers(r.lane);
			Assert::IsTrue(workers.Start() && workers.Running(), L"workers running");
			std::atomic<uint64_t> arrived{ 0 };
			std::atomic<uint64_t> rendered{ 0 };
			std::atomic<bool> stopCapture{ false };
			std::thread capture([&]() {
				for (uint64_t s = 0; s < 400 && !stopCapture.load(); ++s) {
					// The source never runs further ahead than the queue holds.
					while (s > rendered.load() + 4 && !stopCapture.load())
						std::this_thread::yield();
					r.lane.OnSourceFrame(r.View(s));
					arrived.store(s + 1);
				}
			});
			struct StopGuard {
				std::atomic<bool>& stopCapture;
				std::thread& capture;
				LaneWorkerThreads& workers;
				void Shutdown() {
					stopCapture.store(true);
					if (capture.joinable())
						capture.join();
					workers.Stop();
				}
				~StopGuard() { Shutdown(); }
			} stopGuard{ stopCapture, capture, workers };
			// Progress, not wall time, decides when the run ends; the generous bound below only turns a hang
			// into a failure and never makes the test pass.
			const auto failAt = std::chrono::steady_clock::now() + std::chrono::seconds(120);
			bool timedOut = false;
			auto expired = [&]() {
				if (std::chrono::steady_clock::now() > failAt)
					timedOut = true;
				return timedOut;
			};
			uint64_t s = 0;
			int rebuilds = 0;
			std::shared_ptr<LaneState> old;
			uint64_t oldDigest = 0;
			bool oldQuiet = false;   // every worker let go of `old` (its use count fell to ours): the digest is then fixed
			bool oldReleased = true;
			// Quiescence of the old state: a worker lets go of it at the end of its current step.
			auto settleOld = [&](bool wait) {
				if (!old || oldQuiet)
					return;
				while (wait && old.use_count() > 1 && !expired())
					std::this_thread::yield();
				if (old.use_count() == 1) {
					oldQuiet = true;
					oldDigest = Digest(*old);
				} else if (wait) {
					oldReleased = false;
				}
			};
			while (s < 380 && !timedOut) {
				if (arrived.load() < s + 2) {
					if (expired())
						break;
					std::this_thread::yield();
					continue;
				}
				r.lane.OnRenderStart(s, 4000);
				r.lane.OnFrameRetired(s, 0);
				r.lane.OnFrameTiming(s, 10.0, 1.0, false);
				settleOld(false);
				if (s % 40 == 39 && rebuilds < 4) {
					settleOld(true);
					if (old && oldQuiet)
						Assert::IsTrue(Digest(*old) == oldDigest, L"the previous table was not touched after its swap");
					old = r.lane.State();
					oldQuiet = false;
					++r.gs.queueDepth;
					Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false, s + 1) != 0, L"rebuild");
					++rebuilds;
					Assert::IsTrue(old != r.lane.State(), L"the state was swapped");
				}
				++s;
				rendered.store(s);
			}
			settleOld(true);
			stopGuard.Shutdown();
			Assert::IsTrue(!workers.Running(), L"workers joined");
				Assert::IsTrue(!timedOut, L"the run finished (the bound only reports a hang)");
			if (old && oldQuiet)
				Assert::IsTrue(Digest(*old) == oldDigest, L"the last old table was not touched");
			Assert::IsTrue(oldReleased, L"no holder of an old state remained");
			Assert::IsTrue(rebuilds == 4 && s == 380, L"the run went through every planned rebuild");
			Assert::IsTrue(r.lane.Rebuilds() == uint32_t(1 + rebuilds), L"one first build plus the rebuilds");
			Assert::IsTrue(r.ind.Total(VpIndicator::kGraph) == uint32_t(1 + rebuilds), L"each rebuild advanced graph");
		}

		// 10. Real worker threads start and stop, and publish on arrival.
		TEST_METHOD(WorkerThreadsStartStop)
		{
			Rig r;
			LaneWorkerThreads workers(r.lane);
			Assert::IsTrue(!workers.Start(), L"not before the lane is configured on");
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(workers.Start() && workers.Running(), L"started");
			Assert::IsTrue(!workers.Start(), L"not twice");
			for (uint64_t s = 0; s < 4; ++s)   // the ring holds 4 frames until the render releases some
				r.lane.OnSourceFrame(r.View(s));
			const std::shared_ptr<LaneState> st = r.lane.State();
				// Waits for the event (4 publications); the bound only turns a hang into a failure.
			const auto failAt = std::chrono::steady_clock::now() + std::chrono::seconds(120);
			while (st->runner->Counters(kP4SourceStats).published.load() < 4
			       && std::chrono::steady_clock::now() < failAt)
				std::this_thread::yield();
			Assert::IsTrue(st->runner->Counters(kP1HalfLuma).published.load() >= 4, L"P1 published by the CPU worker");
			Assert::IsTrue(st->runner->Counters(kP4SourceStats).published.load() >= 4, L"P4 published by the CPU worker");
			workers.Stop();
			Assert::IsTrue(!workers.Running(), L"stopped");
			workers.Stop();
			Assert::IsTrue(workers.Start(), L"restartable");
			workers.Stop();
			// Switching the lane off: no thread can start any more.
			r.Configure(LaneSettings::Mode::Off);
			Assert::IsTrue(!workers.Start() && !r.lane.Active(), L"off: nothing starts");
		}

		// 11. Lane GPU-compute products run in the render thread's idle gap through the adapter.
		TEST_METHOD(GapRunsLaneComputeProducts)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP3AnalysisField }));
			FakeDispatcher disp;
			r.lane.SetGpuDispatcher(&disp);
			VpLaneProducts::GpuComputeLaneJob p3(
				kP3AnalysisField, &disp, []() { return 0.1; }, [&r]() { return r.lane.ChunkCapUs(); }, 6u);
			r.lane.RegisterProducer(&p3);
			r.Configure(LaneSettings::Mode::On);
			const std::shared_ptr<LaneState> st = r.lane.State();
			Assert::IsTrue(st->graph.Has(kP3AnalysisField) && st->gapWorks.size() == 1, L"one gap work for the compute product");
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnSourceFrame(r.View(2));
			r.Pump();
			r.lane.OnRenderStart(0, 4000);   // frame 0 has no previous frame: sealed, then the lane moves on
			r.Pump();
			const GapReport rep = r.lane.OnPostSubmitGap(r.clock.load() + 100000);
			Assert::IsTrue(rep.chunks > 0 && disp.dispatched > 0, L"the lane compute ran in the gap");
			Assert::IsTrue(rep.usedUs[size_t(GapClass::LaneCompute)] > 0, L"time charged to lane compute");
			Assert::IsTrue(st->runner->Counters(kP3AnalysisField).published.load() >= 1, L"P3 published on the render thread");
			r.Pump();
			const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(1, 4000);
			Assert::IsTrue(Rig::Res(res, kP3AnalysisField).seal.reason == SealReason::Accepted, L"P3(1) accepted");
			Assert::IsTrue(disp.live == 0, L"no live dispatch needed");
		}

		// 12. Reconfigure keeps or rebuilds the graph; an invalid graph is visible, never silent.
		TEST_METHOD(ConfigureKeepsGraphAndInvalidGraphIsVisible)
		{
			Rig r;
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On) == kRebuildFirst, L"first build");
			const std::shared_ptr<LaneState> a = r.lane.State();
			Assert::IsTrue(r.Configure(LaneSettings::Mode::Shadow) == 0 && r.lane.State() == a, L"same graph kept (mode only)");
			Assert::IsTrue(r.lane.ShadowOnly(), L"mode applied");
			LaneSettings s = r.Settings(LaneSettings::Mode::On);
			s.chunkUs = 321;
			Assert::IsTrue(r.Configure(s) == 0 && r.lane.ChunkCapUs() == 321u, L"chunk cap applied without a rebuild");
			Assert::IsTrue(r.lane.State()->gap.ChunkCapUs() == 321u, L"gap scheduler cap");
			r.gs.renderAhead = 2;
			Assert::IsTrue((r.Configure(LaneSettings::Mode::On) & kRebuildQueue) != 0 && r.lane.State() != a, L"queue change rebuilds");
			Assert::IsTrue(r.lane.ChunkCapUs() == 1000u, L"derived cap: period 40 ms / 8 = 5000 us, clamped to 1000 us");
		}

		// 13. An unknown product: lane unavailable, shown and in the fallbacks.
		TEST_METHOD(InvalidGraphIsVisible)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { ProductId(99) }));
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(!r.lane.Active(), L"no state");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "unavailable"), L"status says so");
			const std::vector<FallbackCatalog::Decision> fb = r.lane.Fallbacks();
			Assert::IsTrue(fb[0].id == "analysis_lane" && fb[0].engaged && Has(fb[0].reason, "unavailable"), L"engaged");
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP4SourceStats }));
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On) != 0 && r.lane.Active(), L"recovers with a valid consumer set");
			Assert::IsTrue(!r.lane.Fallbacks()[0].engaged, L"released");
		}

		// 14. The active-picture walk either/or and its decision.
		TEST_METHOD(WalkEitherOr)
		{
			Rig r;
			LaneSettings s = r.Settings(LaneSettings::Mode::On);
			r.Configure(s);
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Original, L"default: Bill's walk");
			Assert::IsTrue(!r.lane.Fallbacks()[2].engaged, L"nothing to report");
			s.walk = VpLaneProducts::WalkSource::Lane;
			r.Configure(s);
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Lane, L"lane walk with P4 present");
			Assert::IsTrue(!r.lane.Fallbacks()[2].engaged, L"honoured");
			// Lane requested but the lane is off: Bill's walk, visibly.
			s.mode = LaneSettings::Mode::Off;
			r.Configure(s);
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Original, L"off: Bill's walk");
			const std::vector<FallbackCatalog::Decision> fb = r.lane.Fallbacks();
			Assert::IsTrue(fb[2].id == "source_stats_walk" && fb[2].engaged, L"decision engaged");
			// Without P4 in the graph.
			s.mode = LaneSettings::Mode::On;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP1HalfLuma }));
			r.Configure(s);
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Original && r.lane.Fallbacks()[2].engaged, L"no P4: original, decision");
		}

		// 15. The source ring: held frames, lock-free copy, carry-over.
		TEST_METHOD(SourceRingBasics)
		{
			Rig r(16);
			LaneSourceRing ring(4);
			SourceFrameView f;
			Assert::IsTrue(!ring.Find(0, &f) && !ring.Newest(nullptr), L"empty");
			for (uint64_t s = 0; s < 6; ++s)
				ring.Store(r.View(s));
			uint64_t n = 0;
			Assert::IsTrue(ring.Newest(&n) && n == 5, L"newest");
			Assert::IsTrue(!ring.Find(1, &f) && ring.Find(2, &f) && ring.Find(5, &f) && f.seq == 5, L"oldest frames are overwritten");
			SourceFrameView v;
			Assert::IsTrue(ring.TryGet(4, &v) && v.seq == 4 && v.width == kW && v.luma == r.View(4).luma, L"lock-free copy");
			Assert::IsTrue(!ring.TryGet(1, &v) && !ring.TryGet(9, &v), L"not held");
			LaneSourceRing next(8);
			next.CopyFrom(ring);
			Assert::IsTrue(next.Find(2, &f) && next.Find(5, &f) && !next.Find(1, &f), L"carried over");
			Assert::IsTrue(next.Newest(&n) && n == 5, L"newest carried");
		}

		// 16. M1: the lane job owns its view of the source frame: a ring overwrite or a drop never frees
		// the planes under a running job; they are released when the job ends.
		TEST_METHOD(SourceViewKeepsPlanesAliveForTheJob)
		{
			// A: the ring overwrites the frame while the P1 job is mid-chunk.
			{
				Rig r;
				r.Configure(LaneSettings::Mode::On);
				const std::shared_ptr<LaneState> st = r.lane.State();
				const std::shared_ptr<int> token = std::make_shared<int>(7);
				SourceFrameView v0 = r.View(0);
				v0.keepAlive = token;
				r.lane.OnSourceFrame(v0);
				v0.keepAlive.reset();   // the test keeps only `token`
				Assert::IsTrue(token.use_count() == 2, L"the ring holds a copy");
				StepOutcome o = st->runner->Step(kP1HalfLuma, 1);
				Assert::IsTrue(o == StepOutcome::Ran, L"the job is mid-chunk");
				Assert::IsTrue(st->runner->Counters(kP1HalfLuma).published.load() == 0, L"not finished");
				Assert::IsTrue(token.use_count() == 3, L"ring + the job's own copy");
				const uint64_t overwrite = st->ring->Capacity();
				r.lane.OnSourceFrame(r.View(overwrite));   // takes frame 0's ring slot
				SourceFrameView probe;
				Assert::IsTrue(!st->ring->Find(0, &probe), L"the ring let go of frame 0");
				Assert::IsTrue(token.use_count() == 2, L"the job's copy keeps the planes alive");
				int guard = 0;
				while (o != StepOutcome::Published && ++guard < 100000) {
					o = st->runner->Step(kP1HalfLuma, 1);
					if (o != StepOutcome::Published)
						Assert::IsTrue(token.use_count() == 2, L"alive for the whole job");
				}
				Assert::IsTrue(o == StepOutcome::Published, L"the job finished");
				Assert::IsTrue(token.use_count() == 1, L"released when the job ended");
				const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(0, 4000);
				Assert::IsTrue(Rig::Res(res, kP1HalfLuma).seal.reason == SealReason::Accepted, L"accepted from the lane");
				Assert::IsTrue(r.Bytes(kP1HalfLuma, 0) == r.ExpectedHalf(0), L"the job's view was unchanged");
			}
			// B: the host drops the frame mid-job: the job is cancelled and the planes are released.
			{
				Rig r;
				r.Configure(LaneSettings::Mode::On);
				const std::shared_ptr<LaneState> st = r.lane.State();
				const std::shared_ptr<int> token = std::make_shared<int>(8);
				SourceFrameView v0 = r.View(0);
				v0.keepAlive = token;
				r.lane.OnSourceFrame(v0);
				v0.keepAlive.reset();   // the test keeps only `token`
				StepOutcome o = st->runner->Step(kP1HalfLuma, 1);
				Assert::IsTrue(o == StepOutcome::Ran && token.use_count() == 3, L"mid-job: ring + job");
				r.lane.OnFrameDropped(0);
				SourceFrameView probe;
				Assert::IsTrue(!st->ring->Find(0, &probe) && token.use_count() == 2, L"the ring let go on the drop");
				int guard = 0;
				while (o != StepOutcome::Abandoned && o != StepOutcome::Late && ++guard < 1000)
					o = st->runner->Step(kP1HalfLuma, 1);
				Assert::IsTrue(guard < 1000, L"the job ended");
				Assert::IsTrue(token.use_count() == 1, L"released when the job ended");
			}
		}

		// 17. M2: a lane too far behind to claim (missing, not late) still reaches the regulator.
		TEST_METHOD(MissingFramesReachTheRegulator)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On);
			const std::shared_ptr<LaneState> st = r.lane.State();
			const size_t window = r.lane.GetRegulator().WindowFrames();
			for (uint64_t s = 0; s < window + 2; ++s) {   // the lane never runs
				r.lane.OnRenderStart(s, 4000);
				r.lane.OnFrameRetired(s, 0);
				r.lane.OnFrameTiming(s, 10.0, 1.0, false);
			}
			bool missingOnly = false;
			for (size_t i = 0; i < st->table->Count(); ++i) {
				const SlotCounters& c = st->table->At(i).Counters();
				missingOnly = missingOnly || (c.missing.load() > 0 && c.late.load() == 0);
			}
			Assert::IsTrue(missingOnly, L"the plant: missing without late");
			std::vector<RegTrace> tr(Regulator::kTraceCapacity);
			tr.resize(r.lane.RegulatorTraces(tr.data(), tr.size()));
			bool skip = false;
			for (const RegTrace& t : tr)
				skip = skip || t.action == RegAction::SkipToNext;
			Assert::IsTrue(skip, L"the regulator saw the lane behind (skip to next)");
		}

		// 18. M3: a GPU-compute job's chunk is predicted by its device cost: a 3 ms job at a 1 ms cap is
		// split, each chunk predicted <= the cap, and a 0.5 ms gap runs none of it.
		TEST_METHOD(DeviceChunkPredictionKeepsSmallGapsEmpty)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP3AnalysisField }));
			FakeDispatcher disp;
			r.lane.SetGpuDispatcher(&disp);
			VpLaneProducts::GpuComputeLaneJob p3(
				kP3AnalysisField, &disp, []() { return 3.0; }, [&r]() { return r.lane.ChunkCapUs(); }, 6u);
			r.lane.RegisterProducer(&p3);
			r.Configure(LaneSettings::Mode::On);
			const std::shared_ptr<LaneState> st = r.lane.State();
			Assert::IsTrue(r.lane.ChunkCapUs() == 1000u, L"1 ms cap");
			Assert::IsTrue(st->gapWorks.size() == 1, L"one gap work");
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnSourceFrame(r.View(2));
			r.Pump();
			r.lane.OnRenderStart(0, 4000);
			r.Pump();
			const uint32_t predicted = st->gapWorks[0]->PredictUs();
			Assert::IsTrue(predicted >= 1000u - 1u && predicted <= r.lane.ChunkCapUs(), L"predicted by the device cost, within the cap");
			const GapReport smallGap = r.lane.OnPostSubmitGap(r.clock.load() + 500);
			Assert::IsTrue(smallGap.chunks == 0 && disp.dispatched == 0, L"a 0.5 ms gap runs none of it");
			const GapReport big = r.lane.OnPostSubmitGap(r.clock.load() + 100000);
			Assert::IsTrue(big.chunks > 0 && disp.dispatched > 0, L"a big gap runs it");
			Assert::IsTrue(p3.Plan().chunkCount == 3u, L"split into 3 chunks of 1 ms");
		}

		// 19. S3: a product without a producer is not waited for.
		TEST_METHOD(NoProducerNoDeterministicWait)
		{
			Rig r;
			r.registered = true;   // register P1 + P4 only: P2 has no producer
			r.lane.RegisterProducer(&r.p1);
			r.lane.RegisterProducer(&r.p4);
			r.Configure(LaneSettings::Mode::On, true);
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			r.lane.OnRenderStart(0, 4000);
			Assert::IsTrue(!r.lane.State()->runner->HasProducer(kP2VectorPair), L"no producer");
			Assert::IsTrue(r.lane.DeterministicWaitUs(1, 4000) == 0, L"nothing to wait for");
			Assert::IsTrue(r.lane.MissedBounds() == 0, L"no bound burnt");
		}

		// 20. S4 / REG-1: P4 is core and never sheddable, so overload never drops it and the lane walk stays (before
		// REG-1 the overload dropped P4 and the walk fell back to Bill's; the fallback decision itself is unchanged and
		// still covered by FallbackCatalog's source_stats_walk test).
		TEST_METHOD(OverloadNeverDropsP4SoTheLaneWalkStays)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP4SourceStats, kP2VectorPair }, true));
			r.AddFill(true);
			LaneSettings s = r.Settings(LaneSettings::Mode::On);
			s.walk = VpLaneProducts::WalkSource::Lane;
			r.Configure(s);
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Lane, L"lane walk while P4 runs");
			for (uint64_t f = 0; f < 1000; ++f)
				r.lane.OnFrameTiming(f, 0.0, 1.0, false);
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.PinnedAtMinimum() && reg.StateOf(kP5MonitorTiles) == ProductState::Dropped, L"overload shed the fill");
			Assert::IsTrue(reg.StateOf(kP4SourceStats) == ProductState::Laned, L"P4 never dropped");
			Assert::IsTrue(r.lane.EffectiveWalk() == VpLaneProducts::WalkSource::Lane, L"the lane walk stays");
			Assert::IsTrue(!r.lane.Fallbacks()[2].engaged, L"no walk fallback");
		}

		// 21. S6: frames skipped because their source is gone are shown.
		TEST_METHOD(SkippedFramesAreShown)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(!AnyLine(r.lane.StatusLines(), "source gone"), L"nothing skipped yet");
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnFrameDropped(0);
			for (int i = 0; i < 100 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "frames skipped (source gone)"), L"shown in plain language");
		}

		// 22. Audit-2 MUST 1: a keepAlive deleter (host pool release) never runs under the ring's mutex:
		// it may re-enter the ring from any thread without deadlock.
		TEST_METHOD(RingKeepAliveDeleterMayReenterTheRing)
		{
			struct Shared {
				LaneSourceRing ring{ 2 };
				std::atomic<int> deleted{ 0 };
				std::atomic<bool> done{ false };
			};
			const std::shared_ptr<Shared> sh = std::make_shared<Shared>();
			std::thread t([sh]() {
				auto make = [&sh](uint64_t seq) {
					SourceFrameView v;
					v.seq = seq;
					v.keepAlive = std::shared_ptr<const void>(new int(1), [sh](int* p) {
						SourceFrameView probe;
						sh->ring.Find(900, &probe);   // takes the ring mutex: a deadlock if it is held
						sh->ring.Drop(900);
						uint64_t n = 0;
						sh->ring.Newest(&n);
						++sh->deleted;
						delete p;
					});
					return v;
				};
				sh->ring.Store(make(0));
				sh->ring.Store(make(1));
				sh->ring.Store(make(2));   // overwrites frame 0's slot
				SourceFrameView out = make(7);
				sh->ring.Find(2, &out);    // replaces out: frame 7's last copy dies in the caller, outside the lock
				sh->ring.Drop(1);
				sh->ring.Clear();          // the ring's copy of frame 2; `out` still holds one
				out = SourceFrameView();
				sh->done.store(true);
			});
			const auto failAt = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			while (!sh->done.load() && std::chrono::steady_clock::now() < failAt)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			if (!sh->done.load()) {
				t.detach();   // deadlocked: the shared state outlives the thread
				Assert::Fail(L"a keepAlive deleter that re-enters the ring deadlocked");
			}
			t.join();
			Assert::IsTrue(sh->deleted.load() == 4, L"every deleter ran once (frames 0, 7, 1, 2)");
		}

		// 23. The ring's copy ends with the frame (retire) and with a swapped-out graph: the host pool is
		// not held longer or twice.
		TEST_METHOD(RingCopiesAreReleasedOnRetireAndOnSwap)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On);
			const std::shared_ptr<int> token = std::make_shared<int>(3);
			SourceFrameView v0 = r.View(0);
			v0.keepAlive = token;
			r.lane.OnSourceFrame(v0);
			v0.keepAlive.reset();
			Assert::IsTrue(token.use_count() == 2, L"the ring holds a copy");
			r.lane.OnFrameRetired(0, 0);
			Assert::IsTrue(token.use_count() == 1, L"retired: the ring let go");
			SourceFrameView v1 = r.View(1);
			v1.keepAlive = token;
			r.lane.OnSourceFrame(v1);
			v1.keepAlive.reset();
			Assert::IsTrue(token.use_count() == 2, L"held again");
			const std::shared_ptr<LaneState> old = r.lane.State();
			++r.gs.queueDepth;
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false, 1) != 0 && r.lane.State() != old, L"rebuilt");
			SourceFrameView probe;
			Assert::IsTrue(r.lane.State()->ring->Find(1, &probe), L"the new ring carries the frame");
			probe = SourceFrameView();
			Assert::IsTrue(!old->ring->Find(1, &probe), L"the swapped-out ring let go");
			Assert::IsTrue(token.use_count() == 2, L"one copy only (new ring), not doubled");
		}

		// 24. Audit-2 MUST 2: the REAL gap adapter recovers from one jittery over-cap Step within a few gaps.
		TEST_METHOD(GapWorkRecoversAfterOneOverCapStep)
		{
			struct SlowDispatcher : IGpuDispatcher {
				std::atomic<uint64_t>* clock = nullptr;
				uint64_t slowUs = 0;
				int dispatched = 0;
				bool first = true;
				bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override
				{
					++dispatched;
					if (first) {
						first = false;
						clock->fetch_add(slowUs);   // one outlier: this Step took far longer than the cap
					}
					return true;
				}
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
			};
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP3AnalysisField }));
			SlowDispatcher disp;
			disp.clock = &r.clock;
			disp.slowUs = 50000;
			r.lane.SetGpuDispatcher(&disp);
			// No device-cost prediction (0): the adapter only has its measured Step time to go on.
			VpLaneProducts::GpuComputeLaneJob p3(
				kP3AnalysisField, &disp, []() { return 0.0; }, [&r]() { return r.lane.ChunkCapUs(); }, 6u);
			r.lane.RegisterProducer(&p3);
			r.Configure(LaneSettings::Mode::On);
			const std::shared_ptr<LaneState> st = r.lane.State();
			Assert::IsTrue(st->gapWorks.size() == 1, L"one gap work");
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnSourceFrame(r.View(2));
			r.Pump();
			r.lane.OnRenderStart(0, 4000);
			r.Pump();
			const GapReport first = r.lane.OnPostSubmitGap(r.clock.load() + 1000000);
			Assert::IsTrue(first.chunks >= 1 && disp.dispatched == 1, L"the outlier Step ran");
			Assert::IsTrue(st->gapWorks[0]->PredictUs() > r.lane.ChunkCapUs() || first.capNoFit > 0, L"the outlier is remembered");
			uint32_t gaps = 0;
			bool ran = false;
			while (!ran && gaps < 16) {
				const GapReport g = r.lane.OnPostSubmitGap(r.clock.load() + 1000000);
				ran = g.chunks > 0;
				++gaps;
			}
			Assert::IsTrue(ran, L"the product is scheduled again within a few gaps (it starved before)");
			Assert::IsTrue(r.lane.State()->gap.Totals().capNoFit >= 1, L"the cap misses were counted");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "too big for the chunk cap"), L"and shown in plain language");
		}

		// 25. Audit-2 MUST 3: a product without a producer has no lane: in-render-only, never counted
		// missing, never skipping the healthy products or shedding them.
		TEST_METHOD(ProducerlessProductGetsNoLaneAndNeverCountsMissing)
		{
			Rig r;
			r.registered = true;   // P1 + P4 only: P2 has no producer
			r.lane.RegisterProducer(&r.p1);
			r.lane.RegisterProducer(&r.p4);
			r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			r.lane.RegisterCpuLiveCompute(kP4SourceStats,
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					return VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});
			r.lane.SetLiveFill([&r](const Node&, uint64_t, int, Header&, uint32_t) {
				r.p2Live.fetch_add(1);
				return true;
			});
			r.Configure(LaneSettings::Mode::On, false);
			const std::shared_ptr<LaneState> st = r.lane.State();
			const int i2 = st->IndexOf(kP2VectorPair);
			Assert::IsTrue(i2 >= 0 && !st->runner->HasProducer(kP2VectorPair), L"P2 has no producer");
			Assert::IsTrue(!st->table->At(size_t(i2)).LaneGranted() && !st->runner->Laned(kP2VectorPair), L"no lane granted to it");
			Assert::IsTrue(st->table->At(size_t(st->IndexOf(kP1HalfLuma))).LaneGranted()
			               && st->table->At(size_t(st->IndexOf(kP4SourceStats))).LaneGranted(), L"the others keep theirs");
			const Regulator& reg = r.lane.GetRegulator();
			const size_t frames = reg.WindowFrames() * 3u;
			r.lane.OnSourceFrame(r.View(0));
			for (uint64_t s = 0; s < frames; ++s) {
				const std::vector<ProductFrameResult> res = r.Begin(s);
				Assert::IsTrue(Rig::Res(res, kP1HalfLuma).seal.reason == SealReason::Accepted, L"P1 stays accepted");
				Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::Accepted, L"P4 stays accepted");
				if (s >= 2)
					Assert::IsTrue(Rig::Res(res, kP2VectorPair).seal.reason == SealReason::InRenderOnly, L"P2 is in-render-only");
				r.End(s);
			}
			Assert::IsTrue(st->table->At(size_t(i2)).Counters().missing.load() == 0, L"never counted missing");
			std::vector<RegTrace> tr(Regulator::kTraceCapacity);
			tr.resize(r.lane.RegulatorTraces(tr.data(), tr.size()));
			for (const RegTrace& t : tr)
				Assert::IsTrue(t.action != RegAction::SkipToNext, L"no healthy product was told to skip");
			Assert::IsTrue(reg.Dropped().empty() && reg.Level() == reg.MaxLevel(), L"nothing shed");
			Assert::IsTrue(!r.lane.Fallbacks()[0].engaged, L"no fallback engaged");
			Assert::IsTrue(r.p2Live.load() > 0, L"P2 was filled live");
		}

		// 26. REG-1 (replaces OfaStepDownEngagesTheFallback): there is no optical-flow input step-down any more; sustained
		// overload pins the regulator with the core vector pair laned and no "vector engine input reduced" reason.
		TEST_METHOD(OverloadNeverReducesTheVectorEngineInput)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false);
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.MaxLevel() == 0, L"core only: no ladder step");
			for (uint64_t f = 0; f < 2000; ++f)
				r.lane.OnFrameTiming(f, -5.0, 1.0, true);
			Assert::IsTrue(reg.PinnedAtMinimum(), L"overload pinned");
			Assert::IsTrue(reg.StateOf(kP2VectorPair) == ProductState::Laned, L"the vector pair stays laned");
			const FallbackCatalog::Decision d = r.lane.Fallbacks()[0];
			Assert::IsTrue(!Has(d.reason, "vector engine input reduced"), L"no input reduction");
		}

		// 27. Audit-2 SHOULD: capNoFit / starved gaps / suppressed step-downs are shown only when nonzero.
		TEST_METHOD(StatusShowsSuppressedStepDowns)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On);
			Assert::IsTrue(!AnyLine(r.lane.StatusLines(), "ignored") && !AnyLine(r.lane.StatusLines(), "chunk cap")
			               && !AnyLine(r.lane.StatusLines(), "no time"), L"nothing to show yet");
			r.lane.OnCut();
			r.lane.OnCut();   // the second one in the same window is ignored
			Assert::IsTrue(r.lane.GetRegulator().SuppressedStepDowns() == 1, L"one suppressed");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "1 source changes ignored"), L"shown in plain language");
		}

		// 28. Audit-2 SHOULD: a determinism change on a kept graph re-applies the regulator to the runner.
		TEST_METHOD(DeterminismChangeReappliesRegulator)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP2VectorPair }, true));
			r.consumers.push_back(Consumer(2, { kP4SourceStats }, false));
			r.AddFill(true);   // REG-1: the fill (P5) is the sheddable product; before REG-1 this test dropped core P2
			r.Configure(LaneSettings::Mode::On, false);
			const std::shared_ptr<LaneState> st = r.lane.State();
			for (uint64_t i = 0; i < 100; ++i)
				r.lane.OnFrameTiming(1000 + i, -5.0, 1.0, true);
			Assert::IsTrue(r.lane.GetRegulator().StateOf(kP5MonitorTiles) == ProductState::Dropped, L"the fill dropped");
			Assert::IsTrue(!st->runner->Laned(kP5MonitorTiles), L"and not laned");
			Assert::IsTrue(r.lane.GetRegulator().StateOf(kP2VectorPair) == ProductState::Laned && st->runner->Laned(kP2VectorPair), L"core P2 laned");
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On, true) == 0 && r.lane.State() == st, L"the graph is kept");
			Assert::IsTrue(r.lane.Deterministic(), L"now deterministic");
			Assert::IsTrue(r.lane.GetRegulator().StateOf(kP5MonitorTiles) == ProductState::Laned, L"the regulator restarted");
			Assert::IsTrue(st->runner->Laned(kP5MonitorTiles)
			               && st->table->At(size_t(st->IndexOf(kP5MonitorTiles))).LaneGranted(), L"the runner and the slots follow at once");
		}

		// 29. R22 Fix 1b (Rule 8 Red-Team adversarial test): consecutive backlog-flush drops release aged history so P1/P4
		//     and downstream GPU-compute work (P10) never wedge, while an out-of-order future drop MUST NOT prematurely
		//     release active history still needed by an unretired earlier frame.
		TEST_METHOD(BacklogFlushDropsReleaseHistoryWithoutPrematurelyReleasingOutOfOrderDrops)
		{
			auto makeHistory8Reg = []() {
				std::vector<ProductDecl> d = VpLaneProducts::TapFormProducts(SkeletonProducts()).All();
				d[kP4SourceStats].history = 8;
				return Registry(std::move(d));
			};

			// ---- Part 1: 8-frame consecutive backlog flush (OnFrameDropped(11..18)) unwinds P4 history=8 cleanly ----
			{
				Rig r(64);
				r.reg = makeHistory8Reg();
				r.consumers.clear();
				r.consumers.push_back(Consumer(1, { kP10GrainSplit }));   // P1 -> P4 (history=8) -> P10 (GpuCompute)
				FakeDispatcher disp;
				r.lane.SetGpuDispatcher(&disp);
				VpLaneProducts::GpuComputeLaneJob p10(
					VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP10GrainSplit, &disp, []() { return 0.2; }, 2u);
				r.Register();
				r.lane.RegisterProducer(&p10);
				r.gs.renderAhead = 0;
				r.gs.laneLead = 1;
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false, 0) != 0, L"graph built");
				const std::shared_ptr<LaneState> st = r.lane.State();
				Assert::IsTrue(st != nullptr && st->graph.Has(kP1HalfLuma) && st->graph.Has(kP4SourceStats) && st->graph.Has(kP10GrainSplit));
				Assert::AreEqual(8, int(st->graph.Find(kP4SourceStats)->history), L"P4 history=8");
				Assert::AreEqual(11, int(st->graph.Find(kP4SourceStats)->ring), L"P4 ring = 8 + 1 + R(0) + L(1) + q(1)");

				auto pumpCpuAndGap = [&]() {
					for (int i = 0; i < 2000 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
					r.lane.OnPostSubmitGap(r.clock.load() + 100000);
				};

				r.lane.OnSourceFrame(r.View(0));
				for (uint64_t s = 0; s <= 10; ++s) {
					r.lane.OnSourceFrame(r.View(s + 1));
					pumpCpuAndGap();
					const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(s, 4000);
					Assert::IsTrue(Rig::Res(res, kP1HalfLuma).seal.reason == SealReason::Accepted, L"pre-flush P1 ahead");
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::Accepted, L"pre-flush P4 ahead");
					Assert::IsTrue(Rig::Res(res, kP10GrainSplit).seal.reason == SealReason::Accepted, L"pre-flush P10 ahead");
					r.lane.OnFrameRetired(s, 0);
				}

				const SlotSet& p4Set = st->table->At(size_t(st->IndexOf(kP4SourceStats)));
				for (uint64_t s = 3; s <= 10; ++s)
					Assert::IsTrue(p4Set.StateOf(s) == SlotState::Sealed, L"P4 holds 8-frame active history 3..10 before flush");

				// 8-frame consecutive backlog drop: frames 11..18 never render.
				for (uint64_t d = 12; d <= 18; ++d)
					r.lane.OnSourceFrame(r.View(d));
				for (uint64_t d = 11; d <= 18; ++d)
					r.lane.OnFrameDropped(d);

				// Resume rendering frames 19..40: P1, P4, and downstream P10 gap work must publish ahead with 0 errors.
				r.lane.OnSourceFrame(r.View(19));
				for (uint64_t s = 19; s <= 40; ++s) {
					r.lane.OnSourceFrame(r.View(s + 1));
					pumpCpuAndGap();
					const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(s, 4000);
					Assert::IsTrue(Rig::Res(res, kP1HalfLuma).seal.reason == SealReason::Accepted, L"post-flush P1 publishes ahead");
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::Accepted, L"post-flush P4 not wedged");
					Assert::IsTrue(Rig::Res(res, kP10GrainSplit).seal.reason == SealReason::Accepted, L"post-flush P10 gap work publishes cleanly");
					r.lane.OnFrameRetired(s, 0);
				}

				for (size_t i = 0; i < st->table->Count(); ++i) {
					const SlotCounters& c = st->table->At(i).Counters();
					Assert::AreEqual(uint64_t(0), c.orderErrors.load(), L"0 orderErrors across backlog flush");
					Assert::AreEqual(uint64_t(0), c.overruns.load(), L"0 overruns across backlog flush");
				}
				Assert::IsTrue(st->runner->Counters(kP1HalfLuma).published.load() >= 33, L"P1 published pre+post flush");
				Assert::IsTrue(st->runner->Counters(kP4SourceStats).published.load() >= 33, L"P4 published pre+post flush");
				Assert::IsTrue(st->runner->Counters(kP10GrainSplit).published.load() >= 33, L"P10 published pre+post flush");
				Assert::AreEqual(0, disp.live, L"P10 never fell back to live fill");
				Assert::IsTrue(disp.dispatched >= 33 * 2, L"P10 dispatched cleanly for all post-flush frames");
			}

			// ---- Part 2: Adversarial Negative Control — out-of-order future drop MUST NOT release active history ----
			{
				// Prove the premature-release hazard on an unprotected SlotSet holding identical active history 12..20.
				SlotSet naiveP4(kP4SourceStats, 15, 15);
				const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
				for (uint64_t s = 0; s <= 20; ++s) {
					LaneTicket t;
					Assert::IsTrue(naiveP4.Claim(s, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed);
					Assert::IsTrue(naiveP4.Publish(t) == PublishResult::Published);
					Assert::IsTrue(naiveP4.Seal(s, acceptAll).outcome == SealOutcome::Sealed);
					if (s >= 8 && s <= 19)
						Assert::IsTrue(naiveP4.Release(s - 8u, 0u));
				}
				Assert::IsTrue(naiveP4.ReleaseThrough(25u - 8u, 0u) == 6u,
					L"negative control: naive unguarded ReleaseThrough(25 - 8) prematurely releases active history 12..17");
				Assert::IsTrue(naiveP4.StateOf(17) == SlotState::Released && naiveP4.Read(17).kind == ReadInfo::None,
					L"negative control: frame 17 wiped while frame 20 still needs it");

				// Protected path on real AnalysisLane: nextExpectedRetire == 20 (frame 20 sealed, NOT retired yet).
				Rig r(64);
				r.reg = makeHistory8Reg();
				r.consumers.clear();
				r.consumers.push_back(Consumer(1, { kP10GrainSplit }));
				FakeDispatcher disp;
				r.lane.SetGpuDispatcher(&disp);
				VpLaneProducts::GpuComputeLaneJob p10(
					VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP10GrainSplit, &disp, []() { return 0.2; }, 2u);
				r.Register();
				r.lane.RegisterProducer(&p10);
				r.gs.renderAhead = 0;
				r.gs.laneLead = 5;   // P4 ring = 8 + 1 + 5 + 1 = 15 so future frame 25 fits cleanly in-flight
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false, 0) != 0);
				const std::shared_ptr<LaneState> st = r.lane.State();

				auto pumpCpuAndGap = [&]() {
					for (int i = 0; i < 2000 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
					r.lane.OnPostSubmitGap(r.clock.load() + 100000);
				};

				r.lane.OnSourceFrame(r.View(0));
				for (uint64_t s = 0; s <= 19; ++s) {
					r.lane.OnSourceFrame(r.View(s + 1));
					pumpCpuAndGap();
					r.lane.OnRenderStart(s, 4000);
					r.lane.OnFrameRetired(s, 0);
				}
				// Render frame 20 WITHOUT retiring it yet: nextExpectedRetire == 20.
				r.lane.OnSourceFrame(r.View(21));
				pumpCpuAndGap();
				r.lane.OnRenderStart(20, 4000);
				Assert::AreEqual(uint64_t(20), st->nextExpectedRetire, L"frame 20 has not retired yet");

				const SlotSet& p4Set = st->table->At(size_t(st->IndexOf(kP4SourceStats)));
				for (uint64_t s = 12; s <= 20; ++s)
					Assert::IsTrue(p4Set.StateOf(s) == SlotState::Sealed, L"active history 12..20 held before future drop");

				// Future out-of-order drop of frame 25 (> nextExpectedRetire == 20): MUST NOT release 12..17!
				r.lane.OnSourceFrame(r.View(25));
				r.lane.OnFrameDropped(25);
				Assert::AreEqual(uint64_t(20), st->nextExpectedRetire, L"out-of-order drop does not advance nextExpectedRetire");
				for (uint64_t s = 12; s <= 20; ++s) {
					Assert::IsTrue(p4Set.StateOf(s) == SlotState::Sealed,
						L"active history needed by frame 20 (including 25 - 8 = 17) must NOT be prematurely released");
					Assert::IsTrue(p4Set.Read(s).kind != ReadInfo::None, L"active history remains readable");
				}
				for (size_t i = 0; i < st->table->Count(); ++i) {
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().orderErrors.load());
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().overruns.load());
				}

				// Once frames 20..24 retire and 26 renders & retires, ReleaseThrough catches up frame 17 cleanly.
				r.lane.OnFrameRetired(20, 0);
				for (uint64_t s = 21; s <= 24; ++s) {
					r.lane.OnSourceFrame(r.View(s + 1));
					pumpCpuAndGap();
					r.lane.OnRenderStart(s, 4000);
					r.lane.OnFrameRetired(s, 0);
				}
				r.lane.OnSourceFrame(r.View(26));
				r.lane.OnSourceFrame(r.View(27));
				pumpCpuAndGap();
				const std::vector<ProductFrameResult> r26 = r.lane.OnRenderStart(26, 4000);
				Assert::IsTrue(Rig::Res(r26, kP4SourceStats).seal.reason == SealReason::Accepted);
				Assert::IsTrue(Rig::Res(r26, kP10GrainSplit).seal.reason == SealReason::Accepted);
				r.lane.OnFrameRetired(26, 0);
				Assert::IsTrue(p4Set.Read(17).kind == ReadInfo::None && p4Set.Read(18).kind == ReadInfo::None,
					L"retiring 26 cleanly caught up history through 26 - 8 = 18");
				for (size_t i = 0; i < st->table->Count(); ++i) {
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().orderErrors.load());
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().overruns.load());
				}
			}
		}

		// 30. R22 Fix 2 (Rule 8 Red-Team adversarial test): LaneGapChunk::RunChunk passes completeOnDone=true so a 9-chunk
		//     GPU producer publishes on step 9 (NOT 10) and unblocks a 1-chunk downstream GPU producer in the exact same
		//     GapScheduler::RunGap (10 total dispatches). Includes in-test negative control (completeOnDone=false) and
		//     2-arg fake runner SFINAE backward-compatibility test.
		TEST_METHOD(LaneGapChunkPublishesOnFinalChunkAndUnblocksDownstreamInSameGap)
		{
			struct ClockedGpuDispatcher : IGpuDispatcher {
				std::atomic<uint64_t>* clock = nullptr;
				uint64_t chunkUs = 100;
				int p10 = 0;
				int p11 = 0;
				int live = 0;
				bool Dispatch(const LaneJobContext& job, uint32_t, uint32_t) override
				{
					if (clock)
						clock->fetch_add(chunkUs);
					if (job.node && job.node->id == kP10GrainSplit)
						++p10;
					else if (job.node && job.node->id == kP11RegionBlockStats)
						++p11;
					return true;
				}
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override
				{
					++live;
					return true;
				}
			};

			// Strictly 2-arg fake runner (no 3rd bool parameter): proves LaneGapChunk SFINAE fallback compiles & works.
			struct TwoArgFakeRunner {
				uint32_t predUs = 50;
				int calls = 0;
				StepOutcome nextOutcome = StepOutcome::Ran;
				uint32_t PredictChunkUs(ProductId) const { return predUs; }
				StepOutcome Step(ProductId, uint32_t)
				{
					++calls;
					return nextOutcome;
				}
			};

			struct GapRig {
				std::atomic<uint64_t> clock{ 1000 };
				Indicator ind{ 9, 64 };
				AnalysisLane lane;
				ClockedGpuDispatcher disp;
				VpLaneProducts::HalfLumaProducer p1;
				VpLaneProducts::SourceStatsProducer p4{ Dims{ kW, kH } };
				VpLaneProducts::GpuComputeLaneJob p10;
				VpLaneProducts::GpuComputeLaneJob p11;
				std::vector<uint16_t> luma;

				GapRig()
					: lane(&ind, [this]() { return clock.load(); })
					, p10(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP10GrainSplit, &disp, []() { return 0.9; }, 9u)
					, p11(VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP11RegionBlockStats, &disp, []() { return 0.1; }, 1u)
					, luma(kW * kH, 4096u)
				{
					disp.clock = &clock;
					lane.SetGpuDispatcher(&disp);
					lane.RegisterProducer(&p1);
					lane.RegisterProducer(&p4);
					lane.RegisterProducer(&p10);
					lane.RegisterProducer(&p11);
					lane.RegisterCpuLiveCompute(kP1HalfLuma,
						[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
							return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
						});
					lane.RegisterCpuLiveCompute(kP4SourceStats,
						[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
							return VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
						});

					const Registry reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
					const std::vector<ConsumerDecl> consumers = { Consumer(1, { kP11RegionBlockStats }) };
					GraphSettings gs;
					gs.dims = Dims{ kW, kH };
					gs.renderAhead = 0;
					gs.laneLead = 1;
					gs.queueDepth = 4;
					CardProfile card;
					card.vramBudgetBytes = 1ull << 30;
					card.systemRamFreeBytes = 1ull << 30;
					card.uploadGBps = 10.0;
					card.computeScale = 1.0;
					card.ofaPresent = true;
					card.ofaMsPerPairRef = 2.0;
					TierInput tier;
					tier.framePeriodMs = 40.0;
					LaneSettings ls;
					ls.mode = LaneSettings::Mode::On;
					Assert::IsTrue(lane.Configure(ls, reg, consumers, gs, card, tier, 0, false) != 0);

					SourceFrameView v;
					v.seq = 0;
					v.luma = luma.data();
					v.width = kW;
					v.height = kH;
					v.strideSamples = kW;
					lane.OnSourceFrame(v);
					for (int i = 0; i < 2000 && lane.StepWorker(Backend::Cpu, 1000); ++i) {}
				}
			};

			// ---- 1. In-Test Negative Control: completeOnDone = false takes 9 steps to Done WITHOUT publishing ----
			{
				GapRig neg;
				const std::shared_ptr<LaneState> st = neg.lane.State();
				const SlotSet& p10Set = st->table->At(size_t(st->IndexOf(kP10GrainSplit)));
				for (int step = 1; step <= 9; ++step) {
					const StepOutcome o = st->runner->Step(kP10GrainSplit, 1000, /*completeOnDone*/ false);
					Assert::IsTrue(o == StepOutcome::Ran, L"negative control: all 9 steps return Ran, NOT Published");
					Assert::AreEqual(step, neg.disp.p10);
					Assert::IsTrue(p10Set.StateOf(0) == SlotState::Writing, L"negative control: still Writing after step 9");
				}
				Assert::AreEqual(uint64_t(0), st->runner->Counters(kP10GrainSplit).published.load(),
					L"negative control: 0 publications after 9 steps with completeOnDone=false");
				Assert::IsTrue(st->runner->Step(kP11RegionBlockStats, 1000, false) == StepOutcome::WaitingInputs,
					L"negative control: downstream P11 is blocked on WaitingInputs because P10 did not publish on step 9");
				Assert::IsTrue(st->runner->Step(kP10GrainSplit, 1000, false) == StepOutcome::Published,
					L"negative control: requires an extra 10th step solely to publish");
				Assert::AreEqual(9, neg.disp.p10, L"10th step did no GPU dispatch");
			}

			// ---- 2. Protected path A: LaneGapChunk::RunChunk publishes on step 9 and unblocks P11 on step 10 ----
			{
				GapRig direct;
				const std::shared_ptr<LaneState> st = direct.lane.State();
				const SlotSet& p10Set = st->table->At(size_t(st->IndexOf(kP10GrainSplit)));
				const SlotSet& p11Set = st->table->At(size_t(st->IndexOf(kP11RegionBlockStats)));
				LaneGapChunk gc10, gc11;
				const auto nowFn = [&direct]() { return direct.clock.load(); };
				for (int step = 1; step <= 8; ++step) {
					gc10.RunChunk(st->runner.get(), kP10GrainSplit, 1000, nowFn);
					Assert::IsTrue(p10Set.StateOf(0) == SlotState::Writing);
				}
				// Step 9: publishes immediately!
				gc10.RunChunk(st->runner.get(), kP10GrainSplit, 1000, nowFn);
				Assert::AreEqual(9, direct.disp.p10);
				Assert::IsTrue(p10Set.StateOf(0) == SlotState::Published, L"P10 published on step 9 (NOT 10)");
				Assert::AreEqual(uint64_t(1), st->runner->Counters(kP10GrainSplit).published.load());
				// Step 10 (10th total chunk): downstream P11 completes and publishes immediately!
				gc11.RunChunk(st->runner.get(), kP11RegionBlockStats, 1000, nowFn);
				Assert::AreEqual(1, direct.disp.p11);
				Assert::IsTrue(p11Set.StateOf(0) == SlotState::Published, L"P11 published on 10th total chunk");
				Assert::AreEqual(uint64_t(1), st->runner->Counters(kP11RegionBlockStats).published.load());
			}

			// ---- 3. Protected path B: full GapScheduler + LaneComputeGapWork completes P10 + P11 in ONE RunGap ----
			{
				GapRig full;
				const std::shared_ptr<LaneState> st = full.lane.State();
				Assert::AreEqual(size_t(2), st->gapWorks.size(), L"P10 and P11 gap works");
				const uint64_t gapStart = full.clock.load();
				const GapReport rep = full.lane.OnPostSubmitGap(gapStart + 1000u);   // exact 10 x 100 us dispatch budget
				Assert::AreEqual(9, full.disp.p10, L"P10 ran all 9 chunks in one RunGap");
				Assert::AreEqual(1, full.disp.p11, L"P11 ran its 1 chunk in the exact same RunGap");
				Assert::AreEqual(uint64_t(1000), rep.usedUs[size_t(GapClass::LaneCompute)], L"10 x 100 us = 1000 us total");
				Assert::AreEqual(uint64_t(1), st->runner->Counters(kP10GrainSplit).published.load());
				Assert::AreEqual(uint64_t(1), st->runner->Counters(kP11RegionBlockStats).published.load());
				const std::vector<ProductFrameResult> res = full.lane.OnRenderStart(0, 4000);
				Assert::IsTrue(Rig::Res(res, kP10GrainSplit).seal.reason == SealReason::Accepted, L"P10 sealed ahead");
				Assert::IsTrue(Rig::Res(res, kP11RegionBlockStats).seal.reason == SealReason::Accepted, L"P11 sealed ahead");
				Assert::AreEqual(0, full.disp.live, L"zero live dispatches needed");
			}

			// ---- 4. Backward-compatibility SFINAE compile + runtime test on a strictly 2-arg fake runner ----
			{
				TwoArgFakeRunner fake;
				LaneGapChunk gc;
				uint64_t t = 500;
				const auto nowFn = [&t]() { t += 7; return t; };
				Assert::AreEqual(50u, gc.PredictUs(&fake, kP10GrainSplit));
				fake.nextOutcome = StepOutcome::Ran;
				gc.RunChunk(&fake, kP10GrainSplit, 250, nowFn);
				Assert::AreEqual(1, fake.calls);
				Assert::IsFalse(gc.idle, L"progressing 2-arg Step keeps gap chunk active");
				fake.nextOutcome = StepOutcome::WaitingSource;
				gc.RunChunk(&fake, kP10GrainSplit, 250, nowFn);
				Assert::AreEqual(2, fake.calls);
				Assert::IsTrue(gc.idle, L"non-progressing 2-arg Step marks gap chunk idle");
			}
		}

		// 31. R22 Fix 3 (Rule 8 Red-Team adversarial test): async CPU worker keeps asyncMargin=1 lead ahead of LastSealed
		//     and re-checks LastSealed/LaneContinue right before Begin so ComputeOnce records 0 duplicates across U6 & lane:*.
		//     Includes in-test negative control (asyncCpuWorkers=false) proving the Writing -> RejectedLaneOwned -> RunCpuLive
		//     duplicate hazard is real, deterministic race test, and 60-frame live-worker slim-queue stress run.
		TEST_METHOD(AsyncCpuWorkerNeverDuplicatesRenderThreadComputeOnceOnSlimQueue)
		{
			struct ComputeOnceScope {
				bool prevEnabled = false;
				ComputeOnce::ThreadFrame prevFrame;
				ComputeOnceScope()
					: prevEnabled(ComputeOnce::Enabled())
					, prevFrame(ComputeOnce::Current())
				{
					ComputeOnce::SetEnabled(true);
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = ComputeOnce::ThreadFrame();
				}
				~ComputeOnceScope()
				{
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = prevFrame;
					ComputeOnce::SetEnabled(prevEnabled);
				}
			};

			auto dupCountFor = [](const char* exactUnit, const char* prefix) {
				uint64_t dups = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows()) {
					const bool matchExact = exactUnit != nullptr && row.unit == exactUnit;
					const bool matchPrefix = prefix != nullptr && row.unit.compare(0, std::strlen(prefix), prefix) == 0;
					if (matchExact || matchPrefix)
						dups += row.dupFrames;
				}
				return dups;
			};
			auto callCountFor = [](const char* exactUnit) {
				uint64_t calls = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows())
					if (row.unit == exactUnit)
						calls += row.calls;
				return calls;
			};

			ComputeOnceScope co;
			const std::string laneP4Unit = "lane:" + std::to_string(int(kP4SourceStats));

			// ---- 1. In-Test Negative Control: prove unprotected Seal (without onCpuWriting / TakeOverCpuInFlight)
			//         against a mid-chunk Writing CPU worker causes real U6 and lane:* ComputeOnce duplicates ----
			{
				Rig neg(32);
				neg.consumers.clear();
				neg.consumers.push_back(Consumer(1, { kP4SourceStats }));
				neg.gs.renderAhead = 0;
				neg.gs.laneLead = 1;
				neg.gs.queueDepth = 2;
				neg.Configure(LaneSettings::Mode::On, false, 1);
				const std::shared_ptr<LaneState> st = neg.lane.State();

				// Seal & retire frame 1 so LastSealed() == 1.
				neg.lane.OnSourceFrame(neg.View(1));
				{
					ComputeOnce::FrameScope rs(1, "render", 0);
					neg.lane.OnRenderStart(1, 4000);
				}
				neg.lane.OnFrameRetired(1, 0);
				ComputeOnce::Global().Reset();

				// Frame 2 arrives (= LastSealed() + 1): worker finishes P1(2), then runs 1 chunk of P4(2) -> Writing.
				neg.lane.OnSourceFrame(neg.View(2));
				const size_t p1Idx = size_t(st->IndexOf(kP1HalfLuma));
				const size_t p4Idx = size_t(st->IndexOf(kP4SourceStats));
				for (int i = 0; i < 2000 && st->table->At(p1Idx).StateOf(2) != SlotState::Published; ++i)
					st->runner->Step(kP1HalfLuma, 1000, true);
				Assert::IsTrue(st->table->At(p1Idx).StateOf(2) == SlotState::Published);
				const StepOutcome mid = st->runner->Step(kP4SourceStats, 1, false);   // 1 row -> StartWriting + Begin + Writing
				Assert::IsTrue(mid == StepOutcome::Ran, L"negative control: worker entered Writing on LastSealed()+1");
				Assert::IsTrue(st->table->At(p4Idx).StateOf(2) == SlotState::Writing);

				// Unprotected baseline: call 3-arg SlotTable::Resolve WITHOUT onCpuWriting handoff.
				// Seal preempts Writing -> RejectedLaneOwned (LaneLate) and runs live CPU compute -> duplicate!
				neg.ind.SealAndObserve(2);
				const VpIndicator::Stamp stamp2 = neg.ind.StampOf(2);
				auto unprotectedLiveFill = [&](const Node& n, uint64_t s, int live, Header&, uint32_t) -> bool {
					if (n.id != kP4SourceStats)
						return false;
					const ReadInfo p1Read = st->table->At(p1Idx).Read(s);
					if (p1Read.kind == ReadInfo::None)
						return false;
					const uint8_t* p1Ptr = p1Read.kind == ReadInfo::Ring
						? st->bufs[p1Idx]->Ring(size_t(p1Read.index))
						: st->bufs[p1Idx]->Live(size_t(p1Read.index));
					uint8_t* dst = st->bufs[p4Idx]->Live(size_t(live));
					const bool ok = VpLaneProducts::ComputeSourceStats(p1Ptr, Dims{ kW, kH }, dst, st->bufs[p4Idx]->Bytes());
					if (ok)
						VPV_COMPUTE_ONCE_AT(laneP4Unit.c_str(), s, ::ComputeOnce::Variant(0));
					return ok;
				};
				{
					ComputeOnce::FrameScope rs(2, "render", 0);
					const std::vector<ProductFrameResult>& res = st->table->Resolve(2, stamp2, unprotectedLiveFill);
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::LaneLate);
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).liveFilled);
				}
				Assert::IsTrue(dupCountFor("U6", nullptr) > 0,
					L"negative control: without onCpuWriting handoff, mid-chunk Writing Seal causes U6 duplicates > 0");
				Assert::IsTrue(dupCountFor(laneP4Unit.c_str(), nullptr) > 0,
					L"negative control: without onCpuWriting handoff, lane:<P4> also records duplicates > 0");
			}

			// ---- 2. Protected path (i): asyncMargin == 0, cooperative TakeOverCpuInFlight (renderAssisted > 0),
			//         two-phase Claimed -> Writing, pre-Begin Seal preemption, and PrepareJob LastSealed re-check ----
			{
				ComputeOnce::Global().Reset();
				Rig det(32);
				det.consumers.clear();
				det.consumers.push_back(Consumer(1, { kP4SourceStats }));
				det.gs.renderAhead = 0;
				det.gs.laneLead = 2;
				det.gs.queueDepth = 3;
				det.Configure(LaneSettings::Mode::On, false, 1);
				det.lane.SetWorkersRunning(true);
				const std::shared_ptr<LaneState> st = det.lane.State();
				const size_t p1Idx = size_t(st->IndexOf(kP1HalfLuma));
				const size_t p4Idx = size_t(st->IndexOf(kP4SourceStats));
				Assert::IsTrue(st->runner->AsyncCpuWorkers(), L"SetWorkersRunning(true) enables asyncCpuWorkers");

				// Seal & retire frame 1 -> LastSealed() == 1.
				det.lane.OnSourceFrame(det.View(1));
				{
					ComputeOnce::FrameScope rs(1, "render", 0);
					det.lane.OnRenderStart(1, 4000);
				}
				det.lane.OnFrameRetired(1, 0);

				// (A) asyncMargin == 0 + cooperative TakeOverCpuInFlight on mid-chunk Writing:
				//     LastSealed()+1 (= 2) IS claimed and run immediately (no depth 1-2 starvation).
				det.lane.OnSourceFrame(det.View(2));
				for (int i = 0; i < 2000 && st->table->At(p1Idx).StateOf(2) != SlotState::Published; ++i) {
					const StepOutcome o = st->runner->Step(kP1HalfLuma, 1000, true);
					Assert::IsTrue(LaneStepProgressed(o), L"asyncMargin==0 allows P1 to claim LastSealed()+1");
				}
				Assert::IsTrue(st->table->At(p1Idx).StateOf(2) == SlotState::Published);
				const StepOutcome mid2 = st->runner->Step(kP4SourceStats, 1, false);   // 1 row -> Claimed -> Writing (mid-chunk)
				Assert::IsTrue(mid2 == StepOutcome::Ran, L"asyncMargin==0 allows P4 to claim and begin LastSealed()+1");
				Assert::IsTrue(st->table->At(p4Idx).StateOf(2) == SlotState::Writing);

				// Render thread seals frame 2 while P4(2) is Writing -> TakeOverCpuInFlight completes remaining
				// chunks cooperatively and publishes -> Seal accepts Published with 0 duplicates and renderAssisted == 1.
				{
					ComputeOnce::FrameScope rs(2, "render", 0);
					const std::vector<ProductFrameResult> res = det.lane.OnRenderStart(2, 4000);
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::Accepted,
						L"TakeOverCpuInFlight publishes in-flight CPU job so Seal accepts Published");
					Assert::IsFalse(Rig::Res(res, kP4SourceStats).liveFilled,
						L"no duplicate live fill after cooperative handoff");
				}
				Assert::AreEqual(uint64_t(1), st->runner->Counters(kP4SourceStats).renderAssisted.load(),
					L"cooperative handoff increments visible renderAssisted counter");
				Assert::IsTrue(AnyLine(det.lane.StatusLines(), "cooperatively on the render thread"),
					L"renderAssisted is visibly reported in AnalysisLane::StatusLines()");
				Assert::AreEqual(uint64_t(0), dupCountFor("U6", nullptr), L"0 U6 duplicates after TakeOverCpuInFlight");
				Assert::AreEqual(uint64_t(0), dupCountFor(nullptr, "lane:"), L"0 lane:* duplicates after TakeOverCpuInFlight");

				// Verify cooperative output bytes against independent ground truth (ComputeOnce paused for reference).
				{
					ComputeOnce::SetEnabled(false);
					std::vector<uint8_t> refP1(VpLaneProducts::HalfLumaBytes(Dims{ kW, kH }), 0);
					std::vector<uint8_t> refP4(st->bufs[p4Idx]->Bytes(), 0);
					Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(det.View(2), refP1.data(), refP1.size()));
					Assert::IsTrue(VpLaneProducts::ComputeSourceStats(refP1.data(), Dims{ kW, kH }, refP4.data(), refP4.size()));
					ComputeOnce::SetEnabled(true);
					const AnalysisLane::ProductRead got = det.lane.ReadOf(kP4SourceStats, 2);
					Assert::IsTrue(got.state == AnalysisLane::ProductRead::Ring && got.cpu != nullptr);
					Assert::AreEqual(refP4.size(), got.cpuBytes);
					Assert::AreEqual(0, std::memcmp(refP4.data(), got.cpu, refP4.size()),
						L"cooperatively completed P4 bytes match independent ground truth bit-for-bit");
				}
				det.lane.OnFrameRetired(2, 0);

				// (B) Two-phase Claimed -> Writing: Seal preempts Claimed before StartWriting/Begin -> 0 duplicates.
				det.lane.OnSourceFrame(det.View(3));
				Assert::IsTrue(st->runner->Step(kP4SourceStats, 1000, true) == StepOutcome::WaitingInputs,
					L"P4 claimed frame 3 and paused in PrepareJob before StartWriting");
				Assert::IsTrue(st->table->At(p4Idx).StateOf(3) == SlotState::Claimed,
					L"before StartWriting, slot state is phase-1 Claimed (NOT Writing)");
				{
					ComputeOnce::FrameScope rs(3, "render", 0);
					const std::vector<ProductFrameResult> res = det.lane.OnRenderStart(3, 4000);
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).seal.reason == SealReason::LaneLate);
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).liveFilled);
				}
				Assert::AreEqual(uint64_t(1), st->runner->Counters(kP4SourceStats).renderAssisted.load(),
					L"preempted Claimed slot does NOT increment renderAssisted");
				const uint64_t u6Before3 = callCountFor("U6");
				const uint64_t lane4Before3 = callCountFor(laneP4Unit.c_str());
				Assert::IsTrue(st->runner->Step(kP4SourceStats, 1000, true) == StepOutcome::Abandoned,
					L"preempted Claimed job abandons cleanly without entering Begin");
				Assert::AreEqual(u6Before3, callCountFor("U6"), L"0 extra U6 calls for preempted Claimed frame 3");
				Assert::AreEqual(lane4Before3, callCountFor(laneP4Unit.c_str()), L"0 extra lane:<P4> calls for frame 3");
				det.lane.OnFrameRetired(3, 0);

				// (C) PrepareJob LastSealed re-check before StartWriting/Begin:
				det.lane.OnSourceFrame(det.View(4));
				Assert::IsTrue(st->runner->Step(kP4SourceStats, 1000, true) == StepOutcome::WaitingInputs);
				Assert::IsTrue(st->table->At(p4Idx).StateOf(4) == SlotState::Claimed,
					L"frame 4 pauses in phase-1 Claimed before StartWriting");
				while (st->table->At(p1Idx).StateOf(4) != SlotState::Published) {
					const StepOutcome o = st->runner->Step(kP1HalfLuma, 1000, true);
					Assert::IsTrue(LaneStepProgressed(o));
				}
				const uint64_t u6Before4 = callCountFor("U6");
				const uint64_t lane4Before4 = callCountFor(laneP4Unit.c_str());
				det.ind.Seal(4);
				Assert::AreEqual(uint64_t(4), det.ind.LastSealed());
				Assert::IsTrue(st->runner->Step(kP4SourceStats, 1000, true) == StepOutcome::Abandoned,
					L"PrepareJob abandons frame 4 when st.seq <= LastSealed before StartWriting/Begin");
				Assert::AreEqual(u6Before4, callCountFor("U6"), L"0 U6 calls for abandoned frame 4");
				Assert::AreEqual(lane4Before4, callCountFor(laneP4Unit.c_str()), L"0 lane:<P4> calls for abandoned frame 4");
				det.lane.SetExternalSeal(true);
				det.lane.OnSealed(4, 0);
				{
					ComputeOnce::FrameScope rs(4, "render", 0);
					const std::vector<ProductFrameResult> res = det.lane.OnRenderStart(4, 4000);
					Assert::IsTrue(Rig::Res(res, kP4SourceStats).liveFilled);
				}
				Assert::AreEqual(uint64_t(0), dupCountFor("U6", nullptr), L"0 U6 duplicates on deterministic race");
				Assert::AreEqual(uint64_t(0), dupCountFor(nullptr, "lane:"), L"0 lane:* duplicates on deterministic race");
				det.lane.SetWorkersRunning(false);
			}

			// ---- 3. Protected path (ii): 80-frame two-thread concurrent stress with live LaneWorkerThreads ----
			// Small chunk cap + varied pre-Begin and mid-RunChunk jitter + backlog drops: assert published > 0
			// and 0 duplicates across U6, U3, and lane:*, plus 0 slot/exact-order errors.
			{
				ComputeOnce::Global().Reset();
				Rig stress(200);
				stress.consumers.clear();
				stress.consumers.push_back(Consumer(1, { kP4SourceStats }));
				stress.gs.renderAhead = 0;
				stress.gs.laneLead = 1;
				stress.gs.queueDepth = 2;
				LaneSettings ls = stress.Settings(LaneSettings::Mode::On);
				ls.chunkUs = 1;   // force multi-chunk CPU steps so render thread races both pre-Begin AND mid-RunChunk
				stress.Configure(ls, false, 1);

				// Establish initial sealed frame 1 before opening the slim-queue stream with live background workers.
				stress.lane.OnSourceFrame(stress.View(1));
				{
					ComputeOnce::FrameScope rs(1, "render", 0);
					stress.lane.OnRenderStart(1, 4000);
				}
				stress.lane.OnFrameRetired(1, 0);

				LaneWorkerThreads workers(stress.lane);
				Assert::IsTrue(workers.Start() && workers.Running(), L"live LaneWorkerThreads started");

				std::mt19937 rng(0x523232u);
				uint64_t rendered = 0;
				uint64_t dropped = 0;
				for (uint64_t seq = 2; rendered < 80 && seq < 180; ) {
					const uint32_t roll = rng() % 10u;
					if (roll == 0 && seq + 3 < 180) {
						stress.lane.OnSourceFrame(stress.View(seq));
						stress.lane.OnSourceFrame(stress.View(seq + 1));
						stress.lane.OnFrameDropped(seq);
						stress.lane.OnFrameDropped(seq + 1);
						dropped += 2;
						seq += 2;
						continue;
					}
					stress.lane.OnSourceFrame(stress.View(seq));
					if (roll <= 3u)
						std::this_thread::yield();   // pre-Begin / mid-RunChunk jitter
					else if (roll >= 8u)
						std::this_thread::sleep_for(std::chrono::microseconds(250));   // let worker advance into mid-chunk / publish
					{
						ComputeOnce::FrameScope rs(static_cast<int64_t>(seq), "render", 0);
						const std::vector<ProductFrameResult> res = stress.lane.OnRenderStart(seq, 4000);
						Assert::IsTrue(Rig::Res(res, kP1HalfLuma).final == SealOutcome::Sealed);
						Assert::IsTrue(Rig::Res(res, kP4SourceStats).final == SealOutcome::Sealed);
					}
					stress.lane.OnFrameRetired(seq, 0);
					++rendered;
					++seq;
				}
				workers.Stop();

				Assert::AreEqual(uint64_t(80), rendered, L"rendered all 80 post-bootstrap frames");
				Assert::IsTrue(dropped > 0, L"backlog drops exercised during concurrent stress");
				Assert::IsTrue(callCountFor("U6") >= 80, L"U6 actually executed across the 80-frame stress run");
				const std::shared_ptr<LaneState> st = stress.lane.State();
				const uint64_t workerPublished =
					st->runner->Counters(kP1HalfLuma).published.load()
					+ st->runner->Counters(kP4SourceStats).published.load();
				Assert::IsTrue(workerPublished > 0,
					L"asyncMargin==0 allows CPU worker to actually publish frames on slim queue (published > 0)");
				Assert::AreEqual(uint64_t(0), dupCountFor("U6", nullptr),
					L"0 U6 ComputeOnce duplicates across live-worker slim-queue stress");
				Assert::AreEqual(uint64_t(0), dupCountFor("U3", nullptr),
					L"0 U3 ComputeOnce duplicates across live-worker slim-queue stress");
				Assert::AreEqual(uint64_t(0), dupCountFor(nullptr, "lane:"),
					L"0 lane:* ComputeOnce duplicates across live-worker slim-queue stress");
				for (size_t i = 0; i < st->table->Count(); ++i) {
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().orderErrors.load());
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().overruns.load());
					Assert::AreEqual(uint64_t(0), st->table->At(i).Counters().releaseThroughExactOrderErrors.load());
				}
			}
		}

		// FIX3-D3: Backend::Cpu orderedChain = true (P15-like) publishes consecutive frames under asyncCpuWorkers
		// (asyncMargin == 0) with 0 AncestryIncomplete and 0 chainCarryForward; negative control proves skipping
		// LastSealed()+1 (the old asyncMargin == 1 behavior) forces chainCarryForward > 0.
		TEST_METHOD(OrderedChainCpuPublishesConsecutivelyWithZeroCarryForward)
		{
			class ChainCpuProducer : public ILaneProducer {
			public:
				ProductId Product() const override { return kP5MonitorTiles; }
				bool Begin(const LaneJobContext& job) override
				{
					if (job.out == nullptr || job.outBytes < 16 || job.inputData[0] == nullptr)
						return false;
					uint64_t prevSum = 0;
					if (!job.chainReduced && job.inputData[1] != nullptr)
						std::memcpy(&prevSum, job.inputData[1], sizeof(prevSum));
					const uint64_t nextSum = prevSum + uint64_t(job.inputData[0][0]) + 1u;
					const uint64_t reducedFlag = job.chainReduced ? 1ull : 0ull;
					std::memcpy(job.out, &nextSum, sizeof(nextSum));
					std::memcpy(job.out + 8, &reducedFlag, sizeof(reducedFlag));
					return true;
				}
				ChunkResult RunChunk(const LaneJobContext&, uint32_t) override { return ChunkResult::Done; }
			};

			auto makeChainRegistry = []() {
				std::vector<ProductDecl> d = FirstProducts().All();
				ProductDecl ch = detail::Make(
					kP5MonitorTiles, "p15_chain", "ordered chain cpu", Backend::Cpu, 1, Tier::T0,
					VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity), 0);
				detail::AddInput(ch, kP1HalfLuma, 0);
				detail::AddInput(ch, kP5MonitorTiles, 1);
				ch.orderedChain = true;
				ch.missingInputForm = true;
				ch.size.fixedBytes = 16;
				d[kP5MonitorTiles] = ch;
				return Registry(std::move(d));
			};

			auto chainLiveCompute = [](const Node&, const SourceFrameView*,
				const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) -> bool {
				if (dst == nullptr || n < 16 || in[0] == nullptr)
					return false;
				uint64_t prevSum = 0;
				const bool reduced = (in[1] == nullptr);
				if (!reduced)
					std::memcpy(&prevSum, in[1], sizeof(prevSum));
				const uint64_t nextSum = prevSum + uint64_t(in[0][0]) + 1u;
				const uint64_t reducedFlag = reduced ? 1ull : 0ull;
				std::memcpy(dst, &nextSum, sizeof(nextSum));
				std::memcpy(dst + 8, &reducedFlag, sizeof(reducedFlag));
				return true;
			};

			// ---- 1. In-Test Negative Control: skipping LastSealed()+1 (old asyncMargin == 1) forces chainCarryForward > 0 ----
			{
				Rig neg(32);
				ChainCpuProducer chainProd;
				neg.reg = makeChainRegistry();
				neg.consumers.clear();
				neg.consumers.push_back(Consumer(1, { kP5MonitorTiles }));
				neg.gs.renderAhead = 0;
				neg.gs.laneLead = 1;
				neg.gs.queueDepth = 2;
				neg.lane.RegisterProducer(&neg.p1);
				neg.lane.RegisterProducer(&chainProd);
				neg.lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				neg.lane.RegisterCpuLiveCompute(kP5MonitorTiles, chainLiveCompute);
				neg.registered = true;
				neg.Configure(LaneSettings::Mode::On, false, 0);
				neg.lane.SetWorkersRunning(true);
				const std::shared_ptr<LaneState> st = neg.lane.State();

				// Frame 0 live-sealed as chain start.
				neg.lane.OnSourceFrame(neg.View(0));
				neg.lane.OnRenderStart(0, 4000);
				neg.lane.OnFrameRetired(0, 0);

				// Simulate old asyncMargin == 1: force runner to skip frame 1 (LastSealed()+1) and start at frame 2.
				st->runner->SetSkipBefore(2);
				neg.lane.OnSourceFrame(neg.View(1));
				neg.lane.OnSourceFrame(neg.View(2));
				for (int i = 0; i < 2000 && neg.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
				Assert::IsTrue(st->runner->Counters(kP5MonitorTiles).chainCarryForward.load() > 0,
					L"negative control: skipping LastSealed()+1 breaks orderedChain and forces chainCarryForward > 0");
				neg.lane.SetWorkersRunning(false);
			}

			// ---- 2. Protected Path: asyncMargin == 0 publishes consecutive frames 1..20 with 0 AncestryIncomplete & 0 chainCarryForward ----
			{
				Rig prot(32);
				ChainCpuProducer chainProd;
				prot.reg = makeChainRegistry();
				prot.consumers.clear();
				prot.consumers.push_back(Consumer(1, { kP5MonitorTiles }));
				prot.gs.renderAhead = 0;
				prot.gs.laneLead = 1;
				prot.gs.queueDepth = 2;
				prot.lane.RegisterProducer(&prot.p1);
				prot.lane.RegisterProducer(&chainProd);
				prot.lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				prot.lane.RegisterCpuLiveCompute(kP5MonitorTiles, chainLiveCompute);
				prot.registered = true;
				prot.Configure(LaneSettings::Mode::On, false, 0);
				prot.lane.SetWorkersRunning(true);
				const std::shared_ptr<LaneState> st = prot.lane.State();
				const size_t chIdx = size_t(st->IndexOf(kP5MonitorTiles));
				Assert::IsTrue(st->table->NodeAt(chIdx).orderedChain, L"product node is orderedChain");

				// Independent ground-truth accumulator across frames 0..20.
				uint64_t expectedSum = 0;
				std::vector<uint8_t> refP1(VpLaneProducts::HalfLumaBytes(Dims{ kW, kH }), 0);
				auto accumulateRef = [&](uint64_t seq) {
					Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(prot.View(seq), refP1.data(), refP1.size()));
					expectedSum += uint64_t(refP1[0]) + 1u;
				};

				// Bootstrap frame 0 via render live fill (no predecessor -1).
				prot.lane.OnSourceFrame(prot.View(0));
				prot.lane.OnRenderStart(0, 4000);
				prot.lane.OnFrameRetired(0, 0);
				accumulateRef(0);

				// Consecutive frames 1..20: worker publishes every frame with render-valid lag-1 predecessor.
				for (uint64_t s = 1; s <= 20; ++s) {
					prot.lane.OnSourceFrame(prot.View(s));
					for (int i = 0; i < 2000 && prot.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
					const std::vector<ProductFrameResult>& res = prot.lane.OnRenderStart(s, 4000);
					const ProductFrameResult& cr = Rig::Res(res, kP5MonitorTiles);
					Assert::IsTrue(cr.seal.outcome == SealOutcome::Sealed && cr.seal.reason == SealReason::Accepted,
						L"consecutive orderedChain frame accepted without AncestryIncomplete or live fallback");
					Assert::IsFalse(cr.liveFilled);
					accumulateRef(s);
					const AnalysisLane::ProductRead got = prot.lane.ReadOf(kP5MonitorTiles, s);
					Assert::IsTrue(got.state == AnalysisLane::ProductRead::Ring && got.cpu != nullptr);
					uint64_t gotSum = 0, gotReduced = 1;
					std::memcpy(&gotSum, got.cpu, sizeof(gotSum));
					std::memcpy(&gotReduced, got.cpu + 8, sizeof(gotReduced));
					Assert::AreEqual(expectedSum, gotSum, L"chain accumulator matches independent ground truth");
					Assert::AreEqual(uint64_t(0), gotReduced, L"no reduced carry-forward on consecutive frame");
					prot.lane.OnFrameRetired(s, 0);
				}

				const SlotCounters& sc = st->table->At(chIdx).Counters();
				Assert::AreEqual(uint64_t(20), st->runner->Counters(kP5MonitorTiles).published.load());
				Assert::AreEqual(uint64_t(20), sc.sealed.load());
				Assert::AreEqual(uint64_t(0), sc.invalid.load(), L"0 AncestryIncomplete / validation rejections");
				Assert::AreEqual(uint64_t(0), sc.chainCarryForward.load(), L"0 SlotSet chainCarryForward");
				Assert::AreEqual(uint64_t(0), st->runner->Counters(kP5MonitorTiles).chainCarryForward.load(),
					L"0 LaneRunner chainCarryForward");
				Assert::AreEqual(uint64_t(0), st->runner->Counters(kP5MonitorTiles).chainRefused.load());
				prot.lane.SetWorkersRunning(false);
			}
		}

		// FIX3-D2: OnFrameRetired(seq, fence) updates monotonic lastReleaseFence, and subsequent OnFrameDropped
		// passes lastReleaseFence (never 0) into ReleaseThrough; negative control proves passing 0 leaks reuse
		// before the GPU release fence completes.
		TEST_METHOD(OnFrameDroppedPassesMonotonicLastReleaseFence)
		{
			Rig r(32);
			r.consumers.clear();
			ConsumerDecl lag1;
			lag1.id = 1;
			AddConsume(lag1, kP1HalfLuma, 1);   // history == 1: dropping frame N releases render-held frame N - 1
			r.consumers.push_back(lag1);
			r.gs.renderAhead = 0;
			r.gs.laneLead = 1;
			r.gs.queueDepth = 4;
			r.Configure(LaneSettings::Mode::On, false, 1);
			const std::shared_ptr<LaneState> st = r.lane.State();
			const size_t p1Idx = size_t(st->IndexOf(kP1HalfLuma));
			Assert::AreEqual(1u, static_cast<unsigned>(st->table->NodeAt(p1Idx).history), L"lag-1 consumer gives P1 history == 1");
			SlotSet& p1Set = st->table->At(p1Idx);
			const uint64_t ring = p1Set.Ring();

			// Render & retire frames 1 and 2 with releaseFenceValue = 77 -> lastReleaseFence = 77, frame 2 held.
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnRenderStart(1, 4000);
			r.lane.OnFrameRetired(1, 77u);
			r.lane.OnSourceFrame(r.View(2));
			r.lane.OnRenderStart(2, 4000);
			r.lane.OnFrameRetired(2, 77u);
			Assert::IsTrue(ValidForRender(p1Set.StateOf(2)), L"frame 2 stays render-held for lag-1 history");

			// Drop frame 3 (= nextExpectedRetire): releases frame 2 with lastReleaseFence (77, NOT 0).
			r.lane.OnSourceFrame(r.View(3));
			r.lane.OnFrameDropped(3);
			Assert::IsTrue(p1Set.StateOf(2) == SlotState::Released, L"drop of frame 3 released history frame 2");
			Assert::IsTrue(p1Set.Claim(2 + ring, Provenance::AheadLane, 76u, nullptr) == ClaimResult::ReleasePending,
				L"frame 2 slot is gated by lastReleaseFence 77 (completed 76 -> ReleasePending)");

			// Render & retire frame 4 with a LOWER fence (50 < 77) -> monotonic lastReleaseFence MUST stay 77.
			r.lane.OnSourceFrame(r.View(4));
			r.lane.OnRenderStart(4, 4000);
			r.lane.OnFrameRetired(4, 50u);
			r.lane.OnSourceFrame(r.View(5));
			r.lane.OnFrameDropped(5);
			Assert::IsTrue(p1Set.StateOf(4) == SlotState::Released, L"drop of frame 5 released history frame 4");
			Assert::IsTrue(p1Set.Claim(4 + ring, Provenance::AheadLane, 76u, nullptr) == ClaimResult::ReleasePending,
				L"monotonic lastReleaseFence stays 77 despite lower retire fence 50");
			LaneTicket t2, t4;
			Assert::IsTrue(p1Set.Claim(2 + ring, Provenance::AheadLane, 77u, &t2) == ClaimResult::Claimed,
				L"once fence 77 completes, slot 2 is claimable");
			Assert::IsTrue(p1Set.Claim(4 + ring, Provenance::AheadLane, 77u, &t4) == ClaimResult::Claimed,
				L"once fence 77 completes, slot 4 is claimable");
			Assert::IsTrue(p1Set.Abandon(t2) && p1Set.Abandon(t4));
			Assert::AreEqual(uint64_t(0), p1Set.Counters().releaseThroughExactOrderErrors.load());
			Assert::AreEqual(uint64_t(0), p1Set.Counters().orderErrors.load());

			// In-test Negative Control: passing 0 instead of lastReleaseFence to ReleaseThrough allows immediate
			// reuse BEFORE fence 77 completes (proving a 0-fence drop breaks release-fence safety).
			{
				SlotSet neg(kP1HalfLuma, uint16_t(ring), 4);
				const auto acceptAll = [](const Header&) { return SealReason::Accepted; };
				LaneTicket nt;
				Assert::IsTrue(neg.Claim(2, Provenance::AheadLane, ~uint64_t(0), &nt) == ClaimResult::Claimed);
				Assert::IsTrue(neg.StartWriting(nt));
				Assert::IsTrue(neg.Publish(nt) == PublishResult::Published);
				Assert::IsTrue(neg.Seal(2, acceptAll).outcome == SealOutcome::Sealed);
				Assert::AreEqual(1u, neg.ReleaseThrough(2, 0u));   // unprotected naive 0-fence drop
				LaneTicket premature;
				Assert::IsTrue(neg.Claim(2 + ring, Provenance::AheadLane, 0u, &premature) == ClaimResult::Claimed,
					L"negative control: naive 0-fence ReleaseThrough permits reuse at fence 0 before GPU fence 77 completes");
				Assert::IsTrue(neg.Abandon(premature));
			}
		}

		// K#3 (167): NotifyWake locks wakeMutex_ around wake_.fetch_add(1) before wakeCv_.notify_all() so rapid
		// WaitWake / NotifyWake cycles never drop a wakeup and stall on the timeout.
		TEST_METHOD(NotifyWakeNeverDropsWakeupUnderRapidWaitCycles)
		{
			Rig r(4);
			// In-test negative control: WaitWake with no NotifyWake MUST time out and return false (not vacuously true).
			const uint64_t idleSeen = r.lane.WakeCount();
			Assert::IsFalse(r.lane.WaitWake(idleSeen, 5000u),
				L"negative control: WaitWake without NotifyWake must return false after timeout");

			constexpr int kCycles = 200;
			constexpr uint32_t kTimeoutUs = 500000u;   // 500 ms per cycle; even 1 lost wakeup breaches the elapsed bound
			std::atomic<int> ready{ 0 };
			std::atomic<bool> stop{ false };
			std::atomic<int> cycleRequested{ 0 };
			std::atomic<int> cycleDone{ 0 };
			std::atomic<uint64_t> timeouts{ 0 };
			std::atomic<int> completedCycles{ 0 };

			struct ThreadJoinGuard {
				std::atomic<bool>& stopFlag;
				AnalysisLane& lane;
				std::thread producer;
				std::thread consumer;
				ThreadJoinGuard(std::atomic<bool>& s, AnalysisLane& l) : stopFlag(s), lane(l) {}
				~ThreadJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					lane.NotifyWake();
					if (producer.joinable())
						producer.join();
					if (consumer.joinable())
						consumer.join();
				}
			} threads(stop, r.lane);

			threads.consumer = std::thread([&]() {
				ready.fetch_add(1, std::memory_order_release);
				while (ready.load(std::memory_order_acquire) < 2 && !stop.load(std::memory_order_acquire))
					std::this_thread::yield();
				for (int i = 0; i < kCycles && !stop.load(std::memory_order_acquire); ++i) {
					const uint64_t seen = r.lane.WakeCount();
					cycleRequested.store(i + 1, std::memory_order_release);
					if (!r.lane.WaitWake(seen, kTimeoutUs))
						timeouts.fetch_add(1, std::memory_order_relaxed);
					completedCycles.fetch_add(1, std::memory_order_relaxed);
					cycleDone.store(i + 1, std::memory_order_release);
				}
			});

			threads.producer = std::thread([&]() {
				ready.fetch_add(1, std::memory_order_release);
				while (ready.load(std::memory_order_acquire) < 2 && !stop.load(std::memory_order_acquire))
					std::this_thread::yield();
				for (int i = 0; i < kCycles && !stop.load(std::memory_order_acquire); ++i) {
					while (cycleRequested.load(std::memory_order_acquire) < i + 1
						&& !stop.load(std::memory_order_acquire))
						std::this_thread::yield();
					r.lane.NotifyWake();
					while (cycleDone.load(std::memory_order_acquire) < i + 1
						&& !stop.load(std::memory_order_acquire))
						std::this_thread::yield();
				}
			});

			while (ready.load(std::memory_order_acquire) < 2)
				std::this_thread::yield();
			const auto t0 = std::chrono::steady_clock::now();

			if (threads.consumer.joinable())
				threads.consumer.join();
			if (threads.producer.joinable())
				threads.producer.join();
			const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - t0).count();

			Assert::AreEqual(uint64_t(0), timeouts.load(),
				L"K#3 (167): ZERO WaitWake timeouts across 200 rapid NotifyWake/WaitWake cycles");
			Assert::AreEqual(kCycles, completedCycles.load(), L"all 200 rapid wake cycles completed");
			Assert::IsTrue(elapsedMs < 500,
				L"200 rapid wake cycles completed well below a single 500 ms timeout (zero lost wakeups)");
		}

		// Red-Team (Rule 3 + Rule 8): when SetDeferAheadOnDiscontinuity(true) is active, frames < discSeq still compute
		// ahead normally while frames >= discSeq defer on the doomed pre-discontinuity graph (counting distinct frames in
		// discontinuityDeferred, handling post-Claim PrepareJob TOCTOU unclaim, and declining RunAheadNow with
		// ownerMayFill == false) so Configure(..., discSeq) produces 0 duplicate computes. Same-input negative control
		// (SetDeferAheadOnDiscontinuity(false)) proves the duplicate-compute hazard is real.
		TEST_METHOD(DeferAheadOnDiscontinuityPreventsDuplicateComputesAndNegativeControlProvesHazard)
		{
			struct ComputeOnceScope {
				bool prev = false;
				ComputeOnce::ThreadFrame prevFrame;
				ComputeOnceScope() : prev(ComputeOnce::Enabled()), prevFrame(ComputeOnce::Current()) {
					ComputeOnce::SetEnabled(true);
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = ComputeOnce::ThreadFrame();
				}
				~ComputeOnceScope() {
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = prevFrame;
					ComputeOnce::SetEnabled(prev);
				}
			} coScope;

			class CountingGpuDispatcher : public IGpuDispatcher {
			public:
				bool Dispatch(const LaneJobContext& job, uint32_t chunk, uint32_t chunkCount) override {
					if (chunk + 1u == chunkCount && job.node != nullptr) {
						++aheadFrames;
						VPV_COMPUTE_ONCE_AT(("redteam.disc.gpu:" + std::to_string(int(job.node->id))).c_str(),
							job.seq, ::ComputeOnce::Variant(0));
					}
					return true;
				}
				bool DispatchLive(const Node& n, uint64_t seq, int, const Header&, uint32_t) override {
					++liveFrames;
					VPV_COMPUTE_ONCE_AT(("redteam.disc.gpu:" + std::to_string(int(n.id))).c_str(),
						seq, ::ComputeOnce::Variant(0));
					return true;
				}
				int aheadFrames = 0;
				int liveFrames = 0;
			};

			auto runScenario = [](bool deferDiscontinuity, uint64_t* outTotalDupFrames, uint32_t* outMaxPerFrame) {
				ComputeOnce::Global().Reset();
				ComputeOnce::Current() = ComputeOnce::ThreadFrame();

				Rig r(32);
				r.reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
				r.consumers.clear();
				r.consumers.push_back(Consumer(1, { kP10GrainSplit, kP11RegionBlockStats }));
				CountingGpuDispatcher disp;
				r.lane.SetGpuDispatcher(&disp);
				r.lane.SetDeferAheadOnDiscontinuity(deferDiscontinuity);
				VpLaneProducts::GpuComputeLaneJob p10(
					VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP10GrainSplit, &disp, []() { return 0.3; }, 2u);
				VpLaneProducts::GpuComputeLaneJob p11(
					VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP11RegionBlockStats, &disp, []() { return 0.2; }, 1u);
				r.Register();
				r.lane.SetLiveFill(AnalysisLane::LiveFill());
				r.lane.RegisterProducer(&p10);
				r.lane.RegisterProducer(&p11);
				r.gs.renderAhead = 0;
				r.gs.laneLead = 3;
				r.gs.queueDepth = 8;
				Assert::AreEqual(uint32_t(kRebuildFirst),
					r.lane.Configure(r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 1));
				Assert::IsFalse(r.lane.NeedsDiscontinuityRebuild(1));

				auto pumpAll = [&]() {
					for (int i = 0; i < 2000 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
					r.lane.OnPostSubmitGap(r.clock.load() + 100000);
				};

				// Frame 1: ahead-published and sealed cleanly before any discontinuity.
				r.lane.OnSourceFrame(r.View(1));
				pumpAll();
				const std::vector<ProductFrameResult> res1 = r.lane.OnRenderStart(1, 4000);
				Assert::IsTrue(Rig::Res(res1, kP1HalfLuma).seal.reason == SealReason::Accepted);
				Assert::IsTrue(Rig::Res(res1, kP10GrainSplit).seal.reason == SealReason::Accepted);
				r.lane.OnFrameRetired(1, 0);

				// Enqueue frame 2 (pre-discontinuity) and frames 3..4 (post-kSettingsAnalysis discontinuity at discSeq = 3).
				// (9a4f99434: pure kFull is omitted from discontinuityMask; topology/settings counters trigger rebuild deferral.)
				r.lane.OnSourceFrame(r.View(2));
				r.lane.OnSourceFrame(r.View(3));
				r.lane.OnSourceFrame(r.View(4));
				r.ind.Advance(VpIndicator::kSettingsAnalysis, Cause::SettingsApply, 3);
				Assert::IsFalse(r.lane.NeedsDiscontinuityRebuild(2), L"frame 2 < discSeq does not need rebuild");
				Assert::IsTrue(r.lane.NeedsDiscontinuityRebuild(3), L"frame 3 >= discSeq needs discontinuity rebuild");

				// Poll workers + gap 5 times while still on the pre-discontinuity graph.
				for (int poll = 0; poll < 5; ++poll)
					pumpAll();

				const std::shared_ptr<LaneState> preSt = r.lane.State();
				Assert::IsNotNull(preSt.get());
				const SlotSet* p1Pre = preSt->table->Find(kP1HalfLuma);
				const SlotSet* p4Pre = preSt->table->Find(kP4SourceStats);
				const SlotSet* p10Pre = preSt->table->Find(kP10GrainSplit);
				const SlotSet* p11Pre = preSt->table->Find(kP11RegionBlockStats);
				Assert::IsTrue(p1Pre && p4Pre && p10Pre && p11Pre);

				// Frame 2 (< discSeq = 3) must ALWAYS still run ahead on the active pre-discontinuity graph.
				Assert::IsTrue(p1Pre->StateOf(2) == SlotState::Published, L"frame 2 < discSeq published ahead for P1");
				Assert::IsTrue(p4Pre->StateOf(2) == SlotState::Published, L"frame 2 < discSeq published ahead for P4");
				Assert::IsTrue(p10Pre->StateOf(2) == SlotState::Published, L"frame 2 < discSeq published ahead for P10");
				Assert::IsTrue(p11Pre->StateOf(2) == SlotState::Published, L"frame 2 < discSeq published ahead for P11");

				if (deferDiscontinuity) {
					Assert::IsTrue(p1Pre->StateOf(3) == SlotState::Empty && p1Pre->StateOf(4) == SlotState::Empty,
						L"deferral ON: CPU P1 leaves >= discSeq slots unclaimed on doomed graph");
					Assert::IsTrue(p10Pre->StateOf(3) == SlotState::Empty && p10Pre->StateOf(4) == SlotState::Empty,
						L"deferral ON: GPU P10 leaves >= discSeq slots unclaimed on doomed graph");
					Assert::AreEqual(uint64_t(1), preSt->runner->Counters(kP1HalfLuma).discontinuityDeferred.load(),
						L"LOW-1: discontinuityDeferred counts distinct frame seq=3 (1), not 5 worker polls");
					Assert::AreEqual(uint64_t(1), preSt->runner->Counters(kP10GrainSplit).discontinuityDeferred.load(),
						L"LOW-1: GPU P10 discontinuityDeferred counts distinct frame seq=3 (1), not 5 gap polls");

					const AnalysisLane::AheadRunResult aheadRes = r.lane.RunAheadNow(kP1HalfLuma, 3);
					Assert::IsTrue(aheadRes.kind == AnalysisLane::AheadRun::Declined && !aheadRes.ownerMayFill
						&& Has(aheadRes.why, "awaiting discontinuity graph rebuild"),
						L"RunAheadNow declines >= discSeq with ownerMayFill == false before Configure");
				} else {
					Assert::IsTrue(p1Pre->StateOf(3) == SlotState::Published && p1Pre->StateOf(4) == SlotState::Published,
						L"negative control (deferral OFF): doomed graph computed P1(3..4) ahead");
					Assert::IsTrue(p10Pre->StateOf(3) == SlotState::Published && p10Pre->StateOf(4) == SlotState::Published,
						L"negative control (deferral OFF): doomed graph computed P10(3..4) ahead");
				}

				// Frame 2 seals Accepted with 0 live fills.
				const std::vector<ProductFrameResult> res2 = r.lane.OnRenderStart(2, 4000);
				Assert::IsTrue(Rig::Res(res2, kP1HalfLuma).seal.reason == SealReason::Accepted);
				Assert::IsTrue(Rig::Res(res2, kP10GrainSplit).seal.reason == SealReason::Accepted);
				Assert::AreEqual(0, disp.liveFrames);
				r.lane.OnFrameRetired(2, 0);

				// Frame 3 (discSeq): SkeletonModule::Begin triggers Configure(fromSeq = 3, workerSkipBefore = 4),
				// OnRenderStart(3) live-fills frame 3 once, and ahead workers compute frame 4 once on the fresh graph.
				const uint32_t reasons = r.lane.Configure(
					r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 3, false, 4);
				Assert::AreEqual(uint32_t(kRebuildSettings), reasons);
				Assert::IsFalse(r.lane.NeedsDiscontinuityRebuild(3), L"rebuilt graph matches post-settings stamp");

				const std::vector<ProductFrameResult> res3 = r.lane.OnRenderStart(3, 4000);
				Assert::IsTrue(Rig::Res(res3, kP1HalfLuma).liveFilled, L"discSeq frame 3 filled live once");
				Assert::IsTrue(Rig::Res(res3, kP10GrainSplit).liveFilled, L"discSeq GPU P10(3) filled live once");
				Assert::IsTrue(r.Bytes(kP1HalfLuma, 3) == r.ExpectedHalf(3));
				Assert::IsTrue(r.Bytes(kP4SourceStats, 3) == r.ExpectedStats(r.ExpectedHalf(3)));
				r.lane.OnFrameRetired(3, 0);

				pumpAll();
				const std::vector<ProductFrameResult> res4 = r.lane.OnRenderStart(4, 4000);
				Assert::IsTrue(Rig::Res(res4, kP1HalfLuma).seal.reason == SealReason::Accepted && !Rig::Res(res4, kP1HalfLuma).liveFilled,
					L"post-Configure frame 4 computed ahead on fresh graph with 0 live fills");
				Assert::IsTrue(Rig::Res(res4, kP10GrainSplit).seal.reason == SealReason::Accepted && !Rig::Res(res4, kP10GrainSplit).liveFilled,
					L"post-Configure GPU P10(4) computed ahead on fresh graph with 0 live fills");
				Assert::IsTrue(r.Bytes(kP1HalfLuma, 4) == r.ExpectedHalf(4));
				Assert::IsTrue(r.Bytes(kP4SourceStats, 4) == r.ExpectedStats(r.ExpectedHalf(4)));
				r.lane.OnFrameRetired(4, 0);

				uint64_t totalDups = 0;
				uint32_t maxPer = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows()) {
					totalDups += row.dupFrames;
					if (row.maxPerFrame > maxPer)
						maxPer = row.maxPerFrame;
				}
				*outTotalDupFrames = totalDups;
				*outMaxPerFrame = maxPer;
			};

			// 1. In-test negative control (deferral OFF on identical inputs) MUST violate compute-once on frames 3 & 4.
			uint64_t negDups = 0;
			uint32_t negMaxPer = 0;
			runScenario(false, &negDups, &negMaxPer);
			Assert::IsTrue(negDups >= 8u && negMaxPer == 2u,
				L"negative control: without discontinuity deferral, frames 3..4 suffer real duplicate computes across P1/P4/P10/P11");

			// 2. Protected path (deferral ON on identical inputs) achieves 0 duplicates across all CPU & GPU units.
			uint64_t protDups = 0;
			uint32_t protMaxPer = 0;
			runScenario(true, &protDups, &protMaxPer);
			Assert::AreEqual(uint64_t(0), protDups, L"deferral ON eliminates all duplicate computes across kFull rebuild");
			Assert::AreEqual(uint32_t(1), protMaxPer, L"maxPerFrame == 1 for every CPU and GPU unit");

			// 3. Direct post-Claim TOCTOU test on LaneRunner::PrepareJob: slot claimed while input is missing, then
			//    discontinuity advances BEFORE PrepareJob reads StampOf(seq) -> unclaims cleanly back to Empty/Idle.
			{
				Indicator ind(VpIndicator::NextEra(), 128);
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.laneLead = 2;
				gs.queueDepth = 6;
				const Graph g = BuildGraph(FirstProducts(), { Consumer(1, { kP4SourceStats }) }, gs);
				SlotTable table(g);
				table.SeedFrom(1);
				LaneRunner runner(table, &ind, []() { return uint64_t(100); });
				CpuBuffers p1Buf(*g.Find(kP1HalfLuma));
				CpuBuffers p4Buf(*g.Find(kP4SourceStats));
				VpLaneProducts::HalfLumaProducer prod1;
				VpLaneProducts::SourceStatsProducer prod4(Dims{ kW, kH });
				runner.Register(&prod1);
				runner.Register(&prod4);
				runner.SetBuffers(
					[&](ProductId p, int slot) -> uint8_t* {
						return p == kP1HalfLuma ? p1Buf.Ring(size_t(slot)) : (p == kP4SourceStats ? p4Buf.Ring(size_t(slot)) : nullptr);
					},
					[&](ProductId p, uint64_t s, int) -> const uint8_t* {
						return p == kP1HalfLuma ? p1Buf.Ring(size_t(table.Find(kP1HalfLuma)->SlotOf(s))) : nullptr;
					},
					[&](ProductId p) -> size_t {
						return p == kP1HalfLuma ? p1Buf.Bytes() : (p == kP4SourceStats ? p4Buf.Bytes() : 0u);
					});
				Rig viewHelper(8);
				runner.SetSources([&](uint64_t s, SourceFrameView* out) {
					if (out) *out = viewHelper.View(s);
					return true;
				});
				runner.SetReadsSource(kP1HalfLuma, true);
				runner.SetSkipBefore(1);
				runner.SetDiscontinuityGuard(ind.StampOf(1), VpIndicator::Bit(VpIndicator::kSettingsAnalysis));
				runner.OnSourceFrame(1);

				// Step P4(1) BEFORE P1(1) is published: P4 claims slot(1) and parks in Phase::Claimed (WaitingInputs).
				Assert::IsTrue(runner.Step(kP4SourceStats, 1000, true) == StepOutcome::WaitingInputs);
				Assert::IsTrue(table.Find(kP4SourceStats)->StateOf(1) == SlotState::Claimed);

				// Publish P1(1) (2 chunks: half rows then quarter rows), then advance kSettingsAnalysis at seq=1 BEFORE P4's PrepareJob runs!
				Assert::IsTrue(runner.Step(kP1HalfLuma, 100000, true) == StepOutcome::Ran);
				Assert::IsTrue(runner.Step(kP1HalfLuma, 100000, true) == StepOutcome::Published);
				ind.Advance(VpIndicator::kSettingsAnalysis, Cause::SettingsApply, 1);

				// P4's PrepareJob sees DiscontinuityMoved on StampOf(1): unpins P1(1), unclaims slot back to Empty, returns WaitingDiscontinuity.
				Assert::IsTrue(runner.Step(kP4SourceStats, 1000, true) == StepOutcome::WaitingDiscontinuity);
				Assert::IsTrue(table.Find(kP4SourceStats)->StateOf(1) == SlotState::Empty,
					L"TOCTOU PrepareJob unclaimed slot back to Empty without running Begin");
				Assert::AreEqual(uint64_t(1), runner.Counters(kP4SourceStats).discontinuityDeferred.load());
			}
		}

		// Red-Team (HIGH-1 regression): in external-seal mode (SkeletonModule::Begin call order: FrameSeal::Seal runs
		// BindIndicator + OnSealed FIRST, then NeedsDiscontinuityRebuild triggers Configure BEFORE OnRenderStart),
		// Configure must preserve OnSealed's kFull ConservativeFloor step-down, preserve stormHold_ at T0, and increment
		// RebindRebuilds() exactly once without double-counting in OnRenderStart.
		TEST_METHOD(DiscontinuityConfigurePreservesRebindCountConservativeFloorAndStormHold)
		{
			Rig r(64);
			r.AddFill(true);   // adds T1 sheddable kP5MonitorTiles so MaxLevel() > T0StepCount()
			r.lane.SetExternalSeal(true);
			r.lane.SetDeferAheadOnDiscontinuity(true);

			std::shared_ptr<Indicator> h1 = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			VpSeal::FrameSeal fs;
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) {
				r.lane.OnSealed(seq, c);
			});

			r.lane.BindIndicator(h1);
			r.Configure(LaneSettings::Mode::On, false, 1);
			Assert::IsTrue(r.lane.GetRegulator().MaxLevel() > r.lane.GetRegulator().T0StepCount(),
				L"fixture has sheddable T1 product above T0 floor");

			// Negative control baseline: normal frames 1..3 keep the regulator unshed at MaxLevel().
			for (uint64_t s = 1; s <= 3; ++s) {
				r.lane.OnSourceFrame(r.View(s));
				r.Pump();
				fs.Seal(h1, s);
				r.lane.OnRenderStart(s, 4000);
				r.End(s);
			}
			Assert::AreEqual(r.lane.GetRegulator().MaxLevel(), r.lane.GetRegulator().LaneLevel(),
				L"negative control: regulator stays at MaxLevel before kFull discontinuity");

			// 1. kFull at seq = 4: FrameSeal::Seal runs OnSealed(4, kFull) BEFORE Configure(4) runs in Begin(4).
			//    (9a4f99434: pure kFull omits topology rebuild deferral, while Configure on kFull still preserves T0 floor.)
			r.lane.OnSourceFrame(r.View(4));
			h1->Advance(VpIndicator::kFull, Cause::LiveQueueReset, 4);
			fs.Seal(h1, 4);
			Assert::IsFalse(r.lane.NeedsDiscontinuityRebuild(4),
				L"9a4f99434: pure kFull is omitted from discontinuityMask");
			Assert::AreEqual(uint32_t(kRebuildFull), r.Configure(LaneSettings::Mode::On, false, 4));
			r.lane.OnRenderStart(4, 4000);
			Assert::AreEqual(uint16_t(r.lane.GetRegulator().T0StepCount()), r.lane.GetRegulator().LaneLevel(),
				L"HIGH-1: Configure on kRebuildFull preserves ConservativeFloor T0 step-down");
			r.End(4);

			// 2. Era rebind (h1 -> h2) + stormHold_ active: FrameSeal::Seal runs BindIndicator(h2) + OnSealed(5),
			//    then Begin(5) calls Configure(5) BEFORE OnRenderStart(5).
			r.lane.SetStormHold(true);
			std::shared_ptr<Indicator> h2 = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			h1->HandOverTo(h2);
			r.lane.OnSourceFrame(r.View(5));

			// Before BindIndicator runs, h1->HandedOver() is already true: RunAheadNow must defer on handed-over era.
			const AnalysisLane::AheadRunResult hoAhead = r.lane.RunAheadNow(kP1HalfLuma, 5);
			Assert::IsTrue(hoAhead.kind == AnalysisLane::AheadRun::Declined && !hoAhead.ownerMayFill,
				L"RunAheadNow defers immediately once previous Indicator era handed over");

			fs.Seal(h2, 5);
			Assert::IsTrue(r.lane.RebuildPending(), L"BindIndicator marked rebuildPending_");
			Assert::AreEqual(uint64_t(2), r.lane.IndicatorRebinds());
			Assert::IsTrue(r.lane.NeedsDiscontinuityRebuild(5), L"era change triggers NeedsDiscontinuityRebuild");

			Assert::IsTrue((r.Configure(LaneSettings::Mode::On, false, 5) & kRebuildEra) != 0u);
			Assert::IsFalse(r.lane.RebuildPending(), L"Configure cleared rebuildPending_");
			Assert::AreEqual(uint64_t(1), r.lane.RebindRebuilds(),
				L"HIGH-1: Configure ahead of OnRenderStart incremented RebindRebuilds() once");

			r.lane.OnRenderStart(5, 4000);
			Assert::AreEqual(uint64_t(1), r.lane.RebindRebuilds(),
				L"HIGH-1: OnRenderStart did not double-increment RebindRebuilds()");
			Assert::AreEqual(uint16_t(r.lane.GetRegulator().T0StepCount()), r.lane.GetRegulator().LaneLevel(),
				L"HIGH-1: Configure preserved stormHold_ T0 floor in external-seal mode");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "Indicator rebound x2, graph rebuilt x1"),
				L"StatusLines reports consistent Indicator rebound and graph rebuilt counts");
		}

		// Red-Team (HIGH-2 regression): ancient Indicator stamps (from folded non-GraphKey ring events or Configure at
		// fromSeq < AncientBelow()) must NEVER spuriously trigger NeedsDiscontinuityRebuild or paralyze ahead workers,
		// whereas SameFor(ancient) returns false (in-test negative control proving SameFor would fail here).
		TEST_METHOD(AncientStampsDoNotParalyzeAheadWorkersOrTriggerSpuriousDiscontinuityRebuilds)
		{
			Rig r(32);
			Indicator smallInd(VpIndicator::NextEra(), Indicator::kMinCapacity);   // 64-entry ring
			AnalysisLane lane(&smallInd, [&r]() { return r.clock.fetch_add(3) + 3; });
			VpLaneProducts::HalfLumaProducer p1([&r]() { return r.clock.fetch_add(3) + 3; });
			VpLaneProducts::SourceStatsProducer p4(Dims{ kW, kH }, [&r]() { return r.clock.fetch_add(3) + 3; });
			lane.SetDeferAheadOnDiscontinuity(true);
			lane.RegisterProducer(&p1);
			lane.RegisterProducer(&p4);
			lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			lane.RegisterCpuLiveCompute(kP4SourceStats,
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					return VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});

			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP4SourceStats }));
			r.gs.laneLead = 2;
			r.gs.queueDepth = 8;
			Assert::AreEqual(uint32_t(kRebuildFirst),
				lane.Configure(r.Settings(LaneSettings::Mode::On), FirstProducts(), r.consumers, r.gs, r.card, r.tier, 1, false, 1));

			// Fold the 64-entry Indicator ring with 65 non-GraphKey kTiming events at fromSeq = 10 -> AncientBelow() == 10.
			for (size_t i = 0; i < Indicator::kMinCapacity + 1u; ++i)
				smallInd.Advance(VpIndicator::kTiming, Cause::RateStep, 10);
			Assert::AreEqual(uint64_t(10), smallInd.AncientBelow());
			const VpIndicator::Stamp stamp5 = smallInd.StampOf(5);
			Assert::IsTrue(stamp5.ancient, L"seq=5 is below AncientBelow()=10");

			// In-test negative control: VpIndicator::SameFor returns false on ancient stamps even for identical stamps!
			const VpIndicator::CounterMask mask = VpIndicator::Bit(VpIndicator::kFull);
			Assert::IsFalse(VpIndicator::SameFor(stamp5, stamp5, mask),
				L"negative control: VpIndicator::SameFor rejects ancient stamps even when identical");
			Assert::IsTrue(SameDiscontinuityStamp(stamp5, stamp5, mask),
				L"SameDiscontinuityStamp ignores ancient when era and discontinuity counters match");

			// Case A: builtStamp is non-ancient, StampOf(5) is ancient (GraphKey unchanged) -> 0 spurious rebuild, ahead runs.
			Assert::IsFalse(lane.NeedsDiscontinuityRebuild(5),
				L"HIGH-2: ancient StampOf(seq) with unchanged discontinuity counters must not trigger NeedsDiscontinuityRebuild");
			lane.OnSourceFrame(r.View(5));
			for (int i = 0; i < 500 && lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			Assert::IsTrue(lane.State()->table->Find(kP1HalfLuma)->StateOf(5) == SlotState::Published,
				L"HIGH-2: ahead CPU worker publishes P1(5) without paralysis on ancient StampOf(5)");
			Assert::AreEqual(uint64_t(0), lane.State()->runner->Counters(kP1HalfLuma).discontinuityDeferred.load());

			// Case B: Configure rebuilds at fromSeq = 9 (< AncientBelow() = 10), so st->builtStamp.ancient == true,
			// with workerSkipBefore = 11 so workers start at non-ancient seq = 11 (>= AncientBelow() = 10)!
			r.gs.laneLead = 3;
			Assert::AreEqual(uint32_t(kRebuildQueue),
				lane.Configure(r.Settings(LaneSettings::Mode::On), FirstProducts(), r.consumers, r.gs, r.card, r.tier, 9, false, 11));
			Assert::IsTrue(lane.State()->builtStamp.ancient, L"builtStamp itself has ancient == true");

			// Non-ancient future frames 11 & 12 (>= AncientBelow() = 10) must NOT be paralyzed by builtStamp.ancient!
			Assert::IsFalse(smallInd.StampOf(11).ancient);
			Assert::IsFalse(lane.NeedsDiscontinuityRebuild(11),
				L"HIGH-2: builtStamp.ancient must not trigger NeedsDiscontinuityRebuild on non-ancient future frames");
			lane.OnSourceFrame(r.View(11));
			lane.OnSourceFrame(r.View(12));
			for (int i = 0; i < 500 && lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			Assert::IsTrue(lane.State()->table->Find(kP1HalfLuma)->StateOf(11) == SlotState::Published,
				L"HIGH-2: ahead CPU worker publishes P1(11) when builtStamp.ancient == true");
			Assert::IsTrue(lane.State()->table->Find(kP4SourceStats)->StateOf(11) == SlotState::Published,
				L"HIGH-2: ahead CPU worker publishes P4(11) when builtStamp.ancient == true");
			Assert::AreEqual(uint64_t(0), lane.State()->runner->Counters(kP1HalfLuma).discontinuityDeferred.load());

			// Verify pure kFull stays omitted (9a4f99434) while a real discontinuity counter move (kSettingsAnalysis)
			// STILL triggers deferral even when builtStamp.ancient == true!
			smallInd.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 12);
			Assert::IsFalse(lane.NeedsDiscontinuityRebuild(12),
				L"9a4f99434: pure kFull does not trigger NeedsDiscontinuityRebuild");
			smallInd.Advance(VpIndicator::kSettingsAnalysis, Cause::SettingsApply, 12);
			Assert::IsTrue(lane.NeedsDiscontinuityRebuild(12),
				L"real settings discontinuity counter move still triggers NeedsDiscontinuityRebuild when builtStamp.ancient == true");
		}
	};

	// Resync Q0-B: FrameSeal owns the one seal; the lane holds the Indicator by shared handle.
	TEST_CLASS(AnalysisLaneFrameSealTests)
	{
	public:
		static std::shared_ptr<Indicator> Alias(Indicator& i) { return std::shared_ptr<Indicator>(&i, [](Indicator*) {}); }

		// A frame in external-seal mode: arrive, pump, FrameSeal seals + fans out, lane render start.
		static void Frame(Rig& r, VpSeal::FrameSeal& fs, const std::shared_ptr<Indicator>& h, uint64_t s)
		{
			r.lane.OnSourceFrame(r.View(s + 1));
			r.Pump();
			fs.Seal(h, s);
			r.lane.OnRenderStart(s, 4000);
			r.End(s);
		}

		// One seal per frame with the lane and the Drive both subscribed; the lane never seals itself.
		TEST_METHOD(OneSealPerFrameWithLaneAndDrive)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);
			const std::shared_ptr<Indicator> h = Alias(r.ind);
			VpResync::Drive drive;
			VpSeal::FrameSeal fs;
			fs.AddProvider("resync-drive", [&drive](const std::shared_ptr<Indicator>& i) { drive.RegisterOn(i); });
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
			fs.Subscribe("resync-drive", [&drive](const std::shared_ptr<Indicator>& i, uint64_t seq, VpIndicator::CounterMask c) { drive.OnObserved(i, seq, c); });
			r.lane.OnSourceFrame(r.View(1));
			for (uint64_t s = 1; s <= 20; ++s)
				Frame(r, fs, h, s);
			Assert::IsTrue(fs.Seals() == 20 && fs.Eras() == 1, L"one seal per frame, one era");
			Assert::IsTrue(r.ind.LastSealed() == 20 && r.ind.UnsealedObserves() == 0 && r.ind.OutOfOrderObserves() == 0, L"in order");
			Assert::IsTrue(r.lane.ExternalSealMisses() == 0, L"the lane never needed to seal");
			Assert::IsTrue(r.ind.RejectedReaders() == 0 && drive.Registered() == h, L"every reader registered before the first observe");
			Assert::IsTrue(drive.LastSealed() == 20, L"the drive saw each frame");
		}

		// The standalone drive and the FrameSeal path see identical pending masks.
		TEST_METHOD(DriveProviderPathMatchesStandalone)
		{
			std::vector<VpIndicator::CounterMask> a, b;
			for (int mode = 0; mode < 2; ++mode) {
				Indicator ind(5, 256);
				const std::shared_ptr<Indicator> h = Alias(ind);
				VpResync::Drive drive;
				VpSeal::FrameSeal fs;
				fs.AddProvider("drive", [&drive](const std::shared_ptr<Indicator>& i) { drive.RegisterOn(i); });
				fs.Subscribe("drive", [&drive](const std::shared_ptr<Indicator>& i, uint64_t seq, VpIndicator::CounterMask c) { drive.OnObserved(i, seq, c); });
				std::vector<VpIndicator::CounterMask>& out = mode == 0 ? a : b;
				for (uint64_t s = 1; s <= 12; ++s) {
					if (s == 5)
						ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 5);
					if (s == 8)
						ind.Advance(VpIndicator::kContinuity, Cause::DriftDrop, 8, 1);
					if (mode == 0)
						drive.SealAndObserve(h, s);
					else
						fs.Seal(h, s);
					out.push_back(drive.Take(VpResync::Reader::RenderAhead) | (drive.Take(VpResync::Reader::SigmaDelta) << 16));
				}
			}
			Assert::IsTrue(a == b, L"identical masks per frame");
			Assert::IsTrue(a[4] != 0 && a[7] != 0, L"the FULL and the MINOR were seen");
		}

		// A new era re-registers every provider, and the lane holds no stale Indicator after the swap.
		TEST_METHOD(NewEraReRegistersProvidersAndLaneHoldsNoStaleIndicator)
		{
			VpResync::Shadow shadow;
			shadow.Configure(VpResync::Shadow::Mode::On, 8);
			std::shared_ptr<Indicator> first = shadow.GetIndicator();
			AnalysisLane lane(first, []() { return uint64_t(0); });
			VpResync::Drive drive;
			VpSeal::FrameSeal fs;
			int calls = 0;
			fs.AddProvider("count", [&calls](const std::shared_ptr<Indicator>&) { ++calls; });
			fs.AddProvider("drive", [&drive](const std::shared_ptr<Indicator>& i) { drive.RegisterOn(i); });
			fs.AddProvider("lane", [&lane](const std::shared_ptr<Indicator>& i) { lane.BindIndicator(i); });
			fs.Seal(shadow.GetIndicator(), 1);
			fs.Seal(shadow.GetIndicator(), 2);
			Assert::IsTrue(calls == 1 && fs.Eras() == 1, L"registered once on the first era");
			const uint32_t era1 = first->Era();
			shadow.Configure(VpResync::Shadow::Mode::Off, 8);
			shadow.Configure(VpResync::Shadow::Mode::Shadow, 8);   // a fresh Indicator
			const std::shared_ptr<Indicator> second = shadow.GetIndicator();
			Assert::IsTrue(second && second->Era() != era1, L"a new era");
			fs.Seal(second, 3);
			Assert::IsTrue(calls == 2 && fs.Eras() == 2, L"every provider registered again");
			Assert::IsTrue(drive.Registered() == second && drive.ReaderIndex(VpResync::Reader::RenderAhead) >= 0, L"drive readers on the new era");
			Assert::IsTrue(second->RejectedReaders() == 0, L"before the first observe");
			Assert::IsTrue(lane.IndicatorRebinds() == 1, L"lane rebound once");
			std::weak_ptr<Indicator> old = first;
			first.reset();
			Assert::IsTrue(old.expired(), L"nothing (lane, seal, shadow) keeps the old Indicator alive");
		}

		// The storm hold reaches the lane's regulator as T0 and is counted.
		TEST_METHOD(StormHoldFloorsTheLaneRegulatorToT0)
		{
			Rig r;
			r.AddFill();   // REG-1: a fill step above T0 (core products have no ladder step)
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);
			const std::shared_ptr<Indicator> h = Alias(r.ind);
			VpSeal::FrameSeal fs;
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
			r.lane.OnSourceFrame(r.View(1));
			for (uint64_t s = 1; s <= 10; ++s)
				Frame(r, fs, h, s);
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.LaneLevel() >= reg.T0StepCount(), L"at or above T0 before the storm");
			RegTrace before[64];
			const size_t nBefore = r.lane.RegulatorTraces(before, 64);
			r.lane.SetStormHold(true);
			Frame(r, fs, h, 11);
			Assert::IsTrue(reg.LaneLevel() == reg.T0StepCount(), L"held at T0");
			RegTrace after[64];
			const size_t nAfter = r.lane.RegulatorTraces(after, 64);
			// REG-1: the fixture's step above T0 is now a real fill product (P5), so the floor also traces P5's shed; was
			// nAfter == nBefore + 1 with the floor as the last trace (the old step above T0 left no product trace).
			size_t floors = 0, fillSheds = 0, others = 0;
			for (size_t i = nBefore; i < nAfter; ++i)
			{
				if (after[i].action == RegAction::ConservativeFloor)
					++floors;
				else if (after[i].id == kP5MonitorTiles && (after[i].action == RegAction::Drop || after[i].action == RegAction::MoveToRender))
					++fillSheds;
				else
					++others;
			}
			Assert::IsTrue(floors == 1 && fillSheds == 1 && others == 0, L"the engagement is traced once as a conservative floor, plus the fill's shed");
			Assert::IsTrue(r.lane.StormHoldEngagements() == 1 && r.lane.StormHold(), L"counted");
			r.lane.SetStormHold(false);
			Assert::IsTrue(!r.lane.StormHold(), L"released");
		}

		// Audit 2 SHOULD: a storm hold in force floors the regulator again after the rebind rebuild of a
		// new era (the rebuild re-derives the regulator in the same frame).
		TEST_METHOD(StormHoldFloorSurvivesARebindRebuild)
		{
			Rig r;
			r.AddFill();   // REG-1: a fill step above T0
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);
			const std::shared_ptr<Indicator> h = Alias(r.ind);
			const std::shared_ptr<Indicator> h2 = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			VpSeal::FrameSeal fs;
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
			r.lane.OnSourceFrame(r.View(1));
			for (uint64_t s = 1; s <= 10; ++s)
				Frame(r, fs, h, s);
			r.lane.SetStormHold(true);
			Frame(r, fs, h, 11);
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.LaneLevel() == reg.T0StepCount(), L"held at T0");
			for (uint64_t s = 12; s <= 14; ++s) {
				Frame(r, fs, h2, s);
				Assert::IsTrue(r.lane.GetRegulator().LaneLevel() == r.lane.GetRegulator().T0StepCount(), L"still at T0 after the rebind rebuild");
			}
			Assert::IsTrue(r.lane.RebindRebuilds() == 1 && !r.lane.RebuildPending(), L"rebuilt once on the new era");
			Assert::IsTrue(r.lane.IndicatorRebinds() == 1);
			// The same Indicator again is recognised by its era: no second rebind.
			r.lane.BindIndicator(h2);
			Assert::IsTrue(r.lane.IndicatorRebinds() == 1 && !r.lane.RebuildPending());
		}

		// In external-seal mode a frame nobody sealed is counted, never sealed twice or silently.
		TEST_METHOD(UnsealedFrameInExternalModeIsCounted)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);
			r.lane.OnSourceFrame(r.View(1));
			r.Pump();
			r.lane.OnRenderStart(1, 4000);
			Assert::IsTrue(r.lane.ExternalSealMisses() == 1, L"counted");
			Assert::IsTrue(!r.ind.HasSealed(), L"the lane did not seal");
		}

		// SW-SKEL item 5 (SK-10): the ConservativeFloor traces of the regulator in the frame whose OnRenderStart runs the rebind
		// rebuild (RebuildOnRebind -> Configure). The rebuild re-derives the regulator (Regulator::Configure restarts its trace),
		// so every trace read after OnRenderStart belongs to that rebuild. `hold` = a storm hold in force across the rebind.
		static size_t FloorsAtRebindRebuild(bool hold)
		{
			Rig r;
			r.AddFill();   // REG-1: a fill step above T0, so a floor is a real step and not a no-op
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);
			const std::shared_ptr<Indicator> h = Alias(r.ind);
			const std::shared_ptr<Indicator> h2 = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			VpSeal::FrameSeal fs;
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
			r.lane.OnSourceFrame(r.View(1));
			for (uint64_t s = 1; s <= 10; ++s)
				Frame(r, fs, h, s);
			r.lane.SetStormHold(hold);
			Frame(r, fs, h, 11);
			// Frame 12 on the new era, step by step: the seal binds h2 (rebuild pending), OnRenderStart runs the rebuild.
			r.lane.OnSourceFrame(r.View(13));
			r.Pump();
			fs.Seal(h2, 12);
			Assert::IsTrue(r.lane.RebuildPending(), L"the new era marked the rebuild");
			const uint64_t rebuildsBefore = r.lane.RebindRebuilds();
			r.lane.OnRenderStart(12, 4000);
			Assert::AreEqual(rebuildsBefore + 1u, r.lane.RebindRebuilds(), L"the rebind rebuild ran in this OnRenderStart");
			Assert::IsFalse(r.lane.RebuildPending());
			std::vector<RegTrace> t(Regulator::kTraceCapacity);
			const size_t n = r.lane.RegulatorTraces(t.data(), t.size());
			size_t floors = 0;
			for (size_t i = 0; i < n; ++i)
				if (t[i].action == RegAction::ConservativeFloor)
					++floors;
			const Regulator& reg = r.lane.GetRegulator();
			if (hold)
				Assert::IsTrue(reg.LaneLevel() == reg.T0StepCount(), L"the hold still floors the rebuilt regulator at T0");
			r.End(12);
			return floors;
		}

		// SW-SKEL item 5 (SK-10, audit-skeleton-soak): with a storm hold in force, one rebind rebuild applies the hold ONCE. Before the
		// fix both Configure (stormHold_ block after ConfigureRegulatorFor) and RebuildOnRebind (its own stormHold_ block) set the edge
		// and called ApplyStorm, so the rebuilt regulator traced two ConservativeFloor entries for one engagement.
		// Bar (derived, not fitted): the rebuild may itself floor the regulator for its rebuild reasons (Configure's kRebuildFull
		// branch); that part is measured by the same sequence WITHOUT the hold (negative control), so the hold adds exactly one floor.
		TEST_METHOD(AStormHoldIsAppliedOnceByARebindRebuild)
		{
			const size_t withoutHold = FloorsAtRebindRebuild(false);
			const size_t withHold = FloorsAtRebindRebuild(true);
			Assert::AreEqual(withoutHold + 1u, withHold,
				L"SK-10: one rebind rebuild under a storm hold traces exactly one more ConservativeFloor than without the hold");
		}

		// SW-SKEL item 1 (CB-C-3) contract: FrameSeal::RemoveProvider / Unsubscribe by name (ProviderCount / SubscriberCount).
		// Added, removed and added again under the same name = one entry each, and the removed ones are never called again.
		// Fails on the base: RemoveProvider and Unsubscribe do not exist there (compile error; the contract adds them).
		TEST_METHOD(FrameSealRemovesAProviderAndASubscriberByName)
		{
			VpSeal::FrameSeal fs;
			int providerCalls = 0, otherProviderCalls = 0, subscriberCalls = 0, otherSubscriberCalls = 0;
			fs.AddProvider("other", [&otherProviderCalls](const std::shared_ptr<Indicator>&) { ++otherProviderCalls; });
			fs.Subscribe("other", [&otherSubscriberCalls](const std::shared_ptr<Indicator>&, uint64_t, VpIndicator::CounterMask) {
				++otherSubscriberCalls;
			});
			const size_t baseProviders = fs.ProviderCount();
			const size_t baseSubscribers = fs.SubscriberCount();

			fs.AddProvider("x", [&providerCalls](const std::shared_ptr<Indicator>&) { ++providerCalls; });
			fs.Subscribe("x", [&subscriberCalls](const std::shared_ptr<Indicator>&, uint64_t, VpIndicator::CounterMask) { ++subscriberCalls; });
			fs.RemoveProvider("x");
			fs.Unsubscribe("x");
			Assert::AreEqual(baseProviders, fs.ProviderCount(), L"removed by name");
			Assert::AreEqual(baseSubscribers, fs.SubscriberCount(), L"unsubscribed by name");
			Assert::IsFalse(fs.HasProvider("x"));
			Assert::IsTrue(fs.HasProvider("other"), L"negative control: another name is untouched");

			// Negative control: an unknown name removes nothing.
			fs.RemoveProvider("never added");
			fs.Unsubscribe("never added");
			Assert::AreEqual(baseProviders, fs.ProviderCount());
			Assert::AreEqual(baseSubscribers, fs.SubscriberCount());

			// The removed entries are not called at the next era or seal.
			const std::shared_ptr<Indicator> h = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			fs.Seal(h, 1);
			Assert::AreEqual(0, providerCalls, L"a removed provider is not called at a new era");
			Assert::AreEqual(0, subscriberCalls, L"an unsubscribed subscriber is not told about a seal");
			Assert::AreEqual(1, otherProviderCalls, L"negative control: the kept provider is called at the new era");
			Assert::AreEqual(1, otherSubscriberCalls, L"negative control: the kept subscriber is told");

			// Re-added under the same name: one entry each (the GpuReleased / GpuCreated cycle of a module), and it is live again.
			fs.AddProvider("x", [&providerCalls](const std::shared_ptr<Indicator>&) { ++providerCalls; });
			fs.Subscribe("x", [&subscriberCalls](const std::shared_ptr<Indicator>&, uint64_t, VpIndicator::CounterMask) { ++subscriberCalls; });
			Assert::AreEqual(baseProviders + 1u, fs.ProviderCount(), L"add / remove / re-add = one provider named x");
			Assert::AreEqual(baseSubscribers + 1u, fs.SubscriberCount(), L"subscribe / unsubscribe / re-subscribe = one subscriber named x");
			const std::shared_ptr<Indicator> h2 = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			fs.Seal(h2, 2);
			Assert::AreEqual(1, providerCalls, L"the re-added provider registers on the next era");
			Assert::AreEqual(1, subscriberCalls, L"the re-added subscriber is told");
		}
	};

	// Audit 1: the Indicator rebind rebuild (item 5), the status of the seal wiring (item 6), the
	// frame-bound readiness wait (item 12) and the owner's fill rule at the shared seal (item 13).
	TEST_CLASS(AnalysisLaneAuditTests)
	{
	public:
		using Handle = std::shared_ptr<Indicator>;
		static Handle Alias(Indicator& i) { return Handle(&i, [](Indicator*) {}); }
		static uint64_t LiveFillsOf(Rig& r) { return r.lane.State()->table->LiveFills(); }

		static std::vector<ProductFrameResult> SealedFrame(Rig& r, VpSeal::FrameSeal& fs, const Handle& h, uint64_t s, bool pump)
		{
			r.lane.OnSourceFrame(r.View(s + 1));
			if (pump)
				r.Pump();
			fs.Seal(h, s);
			return r.lane.OnRenderStart(s, 4000);
		}

		static void Wire(Rig& r, VpSeal::FrameSeal& fs)
		{
			r.lane.SetExternalSeal(true);
			fs.AddProvider("lane", [&r](const Handle& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const Handle&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
		}

		// A new era under a configured lane: rebuilt on the new Indicator at the next frame (visible),
		// products accepted again from the lane, the old Indicator released after its last holder.
		TEST_METHOD(AnEraSwapRebuildsTheGraphAndReleasesTheOldIndicator)
		{
			Rig r;
			Handle a = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			r.lane.BindIndicator(a);
			r.Configure(LaneSettings::Mode::On, false, 1);
			VpSeal::FrameSeal fs;
			Wire(r, fs);
			r.lane.OnSourceFrame(r.View(1));
			for (uint64_t s = 1; s <= 6; ++s) {
				SealedFrame(r, fs, a, s, true);
				r.End(s);
			}
			Assert::IsTrue(r.lane.IndicatorRebinds() == 1 && !r.lane.RebuildPending(), L"the first bind is the initial one");
			const std::weak_ptr<Indicator> old = a;

			const Handle b = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			fs.Seal(b, 7);   // the provider rebinds the lane
			Assert::IsTrue(r.lane.RebuildPending(), L"rebind marks a pending rebuild");
			bool shown = false;
			for (const std::string& l : r.lane.StatusLines())
				shown = shown || Has(l, "rebuilt at the next frame");
			Assert::IsTrue(shown, L"and says so");
			r.lane.OnSourceFrame(r.View(8));
			r.Pump();
			r.lane.OnRenderStart(7, 4000);
			Assert::IsTrue(!r.lane.RebuildPending() && r.lane.RebindRebuilds() == 1, L"rebuilt at that frame");
			Assert::IsTrue(r.lane.ExternalSealMisses() == 0);
			a.reset();
			// Frames on the new Indicator: the lane's products are accepted again (stamps match).
			std::vector<ProductFrameResult> last;
			for (uint64_t s = 8; s <= 16; ++s) {
				last = SealedFrame(r, fs, b, s, true);
				r.End(s);
			}
			Assert::IsTrue(Rig::Res(last, kP1HalfLuma).seal.reason == SealReason::Accepted, L"P1 from the lane on the new era");
			Assert::IsTrue(Rig::Res(last, kP4SourceStats).seal.reason == SealReason::Accepted, L"P4 from the lane on the new era");
			Assert::IsTrue(old.expired(), L"the old Indicator is released after its last holder");
			bool counted = false;
			for (const std::string& l : r.lane.StatusLines())
				counted = counted || Has(l, "Indicator rebound x2, graph rebuilt x1");
			Assert::IsTrue(counted, L"the rebind is in the status");
		}

		TEST_METHOD(AnUnsealedFrameShowsInTheStatusAndTheFallbackCatalog)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);
			r.lane.OnSourceFrame(r.View(1));
			r.Pump();
			r.lane.OnRenderStart(1, 4000);
			bool status = false;
			for (const std::string& l : r.lane.StatusLines())
				status = status || Has(l, "without the shared seal");
			Assert::IsTrue(status, L"status line");
			bool engaged = false;
			for (const FallbackCatalog::Decision& d : r.lane.Fallbacks())
				engaged = engaged || (d.id == "resync_seal" && d.engaged);
			Assert::IsTrue(engaged, L"resync_seal fallback");
			VpSeal::FrameSeal fs;
			Assert::IsFalse(fs.Fallback().engaged);
			fs.AddProvider("a", [](const Handle&) {});
			const Handle h = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
			fs.Seal(h, 1);
			fs.AddProvider("late", [](const Handle&) {});
			Assert::IsTrue(fs.Fallback().engaged && Has(fs.Fallback().reason, "after the first frame"), L"a late provider is visible");
			Assert::IsTrue(Has(fs.Describe(), "added after the first frame"));
		}

		// The bounded wait for the frame-bound monitor's readiness (N1): deterministic runs only, counted.
		TEST_METHOD(TheReadinessProbeJoinsTheBoundedDeterministicWait)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, true, 1);
			Assert::IsTrue(r.lane.Deterministic());
			for (uint64_t s = 1; s <= 5; ++s)
				r.lane.OnSourceFrame(r.View(s));
			r.Pump();
			bool ready = true;
			int missed = 0;
			r.lane.SetReadyProbe([&ready](uint64_t) { return ready; }, [&missed]() { ++missed; });
			auto drain = [&r](uint64_t seq) {
				uint32_t total = 0;
				for (int i = 0; i < 200; ++i) {
					const uint32_t w = r.lane.DeterministicWaitUs(seq, 4000);
					if (w == 0)
						return total;
					total += w;
				}
				Assert::Fail(L"the wait is not bounded");
				return total;
			};
			drain(3);   // whatever the products themselves need
			Assert::IsTrue(r.lane.ReadyProbeMisses() == 0 && missed == 0, L"a ready probe never waits or misses");
			ready = false;
			const uint32_t waited = drain(4);
			Assert::IsTrue(waited > 0, L"an unready probe waits");
			Assert::IsTrue(waited <= 4000, L"inside the present slack: never a late present");
			Assert::IsTrue(r.lane.ReadyProbeMisses() == 1 && missed == 1, L"the missed bound is counted once and reported to the owner");
			bool shown = false;
			for (const std::string& l : r.lane.StatusLines())
				shown = shown || Has(l, "missed the wait bound");
			Assert::IsTrue(shown, L"shown");
		}

		TEST_METHOD(TheReadinessProbeIsIgnoredWhenNotDeterministic)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetReadyProbe([](uint64_t) { return false; }, []() {});
			Assert::IsTrue(r.lane.DeterministicWaitUs(2, 4000) == 0, L"never a wait outside deterministic runs");
			Assert::IsTrue(r.lane.ReadyProbeMisses() == 0);
		}

		// Owner fill rule (a): published before the seal -> used.
		TEST_METHOD(PublishedBeforeTheSealIsUsed)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			const Handle h = Alias(r.ind);
			VpSeal::FrameSeal fs;
			Wire(r, fs);
			r.lane.OnSourceFrame(r.View(1));
			// Steady state (the first frames of a lane may still be catching up): from frame 8 on, every
			// product the lane published before the seal is the one used, never a live fill.
			for (uint64_t s = 1; s <= 14; ++s) {
				const std::vector<ProductFrameResult> res = SealedFrame(r, fs, h, s, true);
				r.End(s);
				const ProductFrameResult& p1 = Rig::Res(res, kP1HalfLuma);
				const ProductFrameResult& p4 = Rig::Res(res, kP4SourceStats);
				Logger::WriteMessage(("frame " + std::to_string(s) + " P1 " + Token(p1.seal.reason) + (p1.liveFilled ? " live" : "") +
					" P4 " + Token(p4.seal.reason) + (p4.liveFilled ? " live" : "") + std::string(1, (char)10)).c_str());
				if (s >= 8) {
					Assert::IsTrue(p1.seal.reason == SealReason::Accepted && !p1.liveFilled, L"P1 used");
					Assert::IsTrue(p4.seal.reason == SealReason::Accepted && !p4.liveFilled, L"P4 used");
				}
			}
		}

		// (b) not published at the seal -> filled live ONCE; a second seal of the same frame never fills again.
		TEST_METHOD(UnpublishedAtTheSealIsLiveFilledOnce)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			const Handle h = Alias(r.ind);
			VpSeal::FrameSeal fs;
			Wire(r, fs);
			r.lane.OnSourceFrame(r.View(1));
			const std::vector<ProductFrameResult> res = SealedFrame(r, fs, h, 1, false);   // the lane has not run
			const ProductFrameResult p1 = Rig::Res(res, kP1HalfLuma);
			const ProductFrameResult p4 = Rig::Res(res, kP4SourceStats);
			Assert::IsTrue(p1.liveFilled && p1.final == SealOutcome::Sealed, L"P1 filled live");
			Assert::IsTrue(p4.liveFilled && p4.final == SealOutcome::Sealed, L"P4 filled live (after P1, same frame)");
			const std::vector<uint8_t> before = r.Bytes(kP1HalfLuma, 1);
			const uint64_t fills = LiveFillsOf(r);
			Assert::IsTrue(fills >= 2);
			r.Pump();   // the lane now works on later frames
			Assert::IsTrue(r.Bytes(kP1HalfLuma, 1) == before, L"the locked slot is not rewritten");
			Assert::IsTrue(LiveFillsOf(r) == fills, L"no second fill");
			r.lane.OnRenderStart(1, 4000);   // a second seal of the same frame
			Assert::IsTrue(LiveFillsOf(r) == fills, L"a second seal never fills again");
			const std::shared_ptr<LaneState> st = r.lane.State();
			uint64_t doubles = 0;
			for (size_t i = 0; i < st->table->Count(); ++i)
				doubles += st->table->At(i).Counters().doubleSeals.load();
			Assert::IsTrue(doubles > 0, L"counted as a double seal");
		}

		// (b2) the lane is part-way through a frame at the seal: the seal locks the slot (late), the
		// frame is filled live, and the lane's later publish is DISCARDED and counted.
		TEST_METHOD(APublishAfterTheSealIsDiscardedAndCounted)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP2VectorPair }));
			r.Configure(LaneSettings::Mode::On, false, 1);
			const Handle h = Alias(r.ind);
			VpSeal::FrameSeal fs;
			Wire(r, fs);
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnSourceFrame(r.View(2));
			r.lane.OnSourceFrame(r.View(3));
			r.lane.StepWorker(Backend::Ofa, 1000);   // the first chunk of the first pair only
			const std::shared_ptr<LaneState> st = r.lane.State();
			uint64_t claimed = 0;
			for (size_t i = 0; i < st->table->Count(); ++i)
				claimed += st->table->At(i).Counters().claims.load();
			Assert::IsTrue(claimed > 0, L"the lane is mid-way through a frame");
			uint64_t liveBefore = r.p2Live.load();
			for (uint64_t s = 1; s <= 3; ++s) {
				fs.Seal(h, s);
				r.lane.OnRenderStart(s, 4000);
			}
			const uint64_t fillsAtSeal = LiveFillsOf(r);
			Assert::IsTrue(fillsAtSeal > 0 && r.p2Live.load() > liveBefore, L"the unfinished frame was filled live at the seal");
			r.Pump();   // the lane finishes its chunk now: too late
			Assert::IsTrue(LiveFillsOf(r) == fillsAtSeal, L"no second fill");
			uint64_t late = 0, discarded = 0;
			for (size_t i = 0; i < st->table->Count(); ++i) {
				const SlotCounters& c = st->table->At(i).Counters();
				const LaneProductCounters& rc = st->runner->Counters(st->table->NodeAt(i).id);
				late += c.late.load();
				discarded += c.lateDiscards.load() + rc.latePublishes.load() + rc.staleSkips.load() + rc.abandoned.load() + rc.cancelled.load();
			}
			Assert::IsTrue(late > 0, L"counted late at the seal");
			Assert::IsTrue(discarded > 0, L"and the late result was discarded, not merged");
		}

		// (c) two consumers of one product: one node, one live fill per frame.
		TEST_METHOD(TwoConsumersOfOneProductShareOneLiveFill)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP4SourceStats }));
			r.consumers.push_back(Consumer(2, { kP4SourceStats }));
			r.Configure(LaneSettings::Mode::On, false, 1);
			const Handle h = Alias(r.ind);
			VpSeal::FrameSeal fs;
			Wire(r, fs);
			r.lane.OnSourceFrame(r.View(1));
			const std::vector<ProductFrameResult> res = SealedFrame(r, fs, h, 1, false);
			uint64_t liveResults = 0;
			for (const ProductFrameResult& x : res)
				liveResults += x.liveFilled ? 1u : 0u;
			Assert::IsTrue(liveResults >= 1);
			Assert::IsTrue(LiveFillsOf(r) == liveResults, L"exactly one fill per live product, not one per consumer");
		}

		// (d) neither a lane result nor a live fill: declined, counted and shown (the consumer falls back).
		TEST_METHOD(NoProducerAndNoLiveFillIsAVisibleFallback)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP2VectorPair }));
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetLiveFill([](const Node&, uint64_t, int, Header&, uint32_t) { return false; });
			const Handle h = Alias(r.ind);
			VpSeal::FrameSeal fs;
			Wire(r, fs);
			r.lane.OnSourceFrame(r.View(1));
			SealedFrame(r, fs, h, 1, false);   // P2 has no previous frame yet
			const std::vector<ProductFrameResult> res = SealedFrame(r, fs, h, 2, false);   // its inputs exist, no lane result, live fill declines
			const ProductFrameResult& o = Rig::Res(res, kP2VectorPair);
			Assert::IsTrue(o.final == SealOutcome::Unavailable, L"unavailable");
			Assert::IsTrue(r.lane.TotalDeclined() > 0);
			bool shown = false;
			for (const std::string& l : r.lane.StatusLines())
				shown = shown || Has(l, "unavailable");
			Assert::IsTrue(shown, L"visible in the status");
		}
	};

	// ---------------------------------------------------------------------------------------------
	// Resync stress (audit 1, item 17): randomised event sequences driving the Indicator, the Shadow
	// detector, FrameSeal, the resync Drive, the motion readers, the DV reader, the lane (external
	// seal, with Configure rebuilds on every era swap), the pulldown and LED policies, the frame-bound
	// SRM and the metrics tracker. Everything is checked against what the Indicator itself says
	// (stamps), never against the implementation of a reader:
	//   - every reader acts exactly once per carrying frame (and only then),
	//   - no motion pair is valid across a FULL / continuity / settings[motion] break,
	//   - the pulldown absorbs only when EVERY FULL in the interval was a LiveQueueReset,
	//   - no premature fold with the graph-derived capacity, the lane never sealed twice,
	//   - old Indicators expire (no leak), containers stay bounded,
	//   - the same seed gives the same trace hash (single-threaded variant).
	// ---------------------------------------------------------------------------------------------
	namespace ResyncStress
	{
		constexpr double kFrameStep = 0.0625;   // source seconds per frame: a test fixture, exact in binary

		struct FakeLed
		{
			unsigned restarts = 0;
			unsigned periodResets = 0;
			void OnSourceRestart(uint64_t, double) { ++restarts; }
			void ResetPeriodSmoothing(double) { ++periodResets; }
		};

		struct Result
		{
			uint64_t hash = 0;
			unsigned eras = 0;
			uint64_t fulls = 0, minors = 0, frames = 0;
			unsigned pulldownAbsorbs = 0, pulldownResets = 0, ledRestarts = 0, expectedLedRestarts = 0, dvRelatches = 0, dvHolds = 0;
			unsigned ledPeriodResets = 0, expectedLedPeriodResets = 0;   // P6-LEDRESYNC: TIMING without FULL
			unsigned stormFrames = 0, metricsLines = 0;
			uint64_t metricsTracked = 0, metricsSettled = 0, metricsUnsettled = 0;
			bool violation = false;
			std::string why;
		};

		inline void Mix(uint64_t& h, uint64_t v)
		{
			h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
		}

		inline void Fail(Result& r, const std::string& why)
		{
			if (!r.violation) {
				r.violation = true;
				r.why = why;
			}
		}

		// Newest first scan of the ring for events of `counters` with fromSeq in (from, to].
		inline bool AnyEvent(const Indicator& ind, VpIndicator::CounterMask counters, uint64_t from, uint64_t to)
		{
			std::vector<VpIndicator::Event> ev(ind.Capacity());
			const size_t n = ind.Snapshot(ev.data(), ev.size());
			for (size_t i = 0; i < n; ++i)
				if (ev[i].fromSeq > from && ev[i].fromSeq <= to && (VpIndicator::Bit(ev[i].counter) & counters) != 0)
					return true;
			return false;
		}
		inline bool AnyFullOtherThanSeek(const Indicator& ind, uint64_t from, uint64_t to)
		{
			std::vector<VpIndicator::Event> ev(ind.Capacity());
			const size_t n = ind.Snapshot(ev.data(), ev.size());
			for (size_t i = 0; i < n; ++i)
				if (ev[i].counter == VpIndicator::kFull && ev[i].fromSeq > from && ev[i].fromSeq <= to &&
					ev[i].cause != Cause::LiveQueueReset)
					return true;
			return false;
		}

		inline Result Run(uint32_t seed, uint64_t frames, bool concurrentWriter)
		{
			Result res;
			uint64_t h = 1469598103934665603ull;
			Rig r;
			VpResync::Shadow shadow;
			const size_t inFlight = ::FramesInFlight(8, 2, 4, 2, 1);
			shadow.Configure(VpResync::Shadow::Mode::On, inFlight);
			shadow.SetStormSourceTime(true);
			std::vector<std::weak_ptr<Indicator>> eras;
			eras.push_back(shadow.GetIndicator());
			r.lane.BindIndicator(shadow.GetIndicator());
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);

			VpSeal::FrameSeal fs;
			VpResync::Drive drive;
			MotionValidity::State motion;
			VpMotionResync::Readers mreaders;
			VpDvResync::Reader dv;
			VpResync::EventMetrics metrics;
			VpResync::Drive::Cursor pullCursor;
			// P6-PULLDOWN: the production pulldown step reads this Shadow through a host binding (its own Drive: the
			// harness's `drive` stays bound to the FrameSeal).
			const int pulldownHost = 0;
			VpResync::Drive pulldownHostDrive;
			Vpv::Resync::HostBinding pulldownBinding(&pulldownHost, shadow, pulldownHostDrive);
			if (!pulldownBinding.Registered())
				Fail(res, "the pulldown host binding was not registered");
			FakeLed led;
			SourceResolutionMonitor::Monitor srm;
			srm.SetFrameBound(true, 3);
			unsigned dvRelatch = 0, dvHold = 0;
			dv.SetHooks([&dvRelatch](const VpDvResync::Reader::Act&) { ++dvRelatch; },
				[&dvHold](const VpDvResync::Reader::Act&) { ++dvHold; });
			metrics.AddReader("motion-history");
			metrics.AddReader("dv-metadata");
			metrics.SetFrameRate(1.0 / kFrameStep);
			metrics.SetSink([&res](const std::string&) { ++res.metricsLines; });
			dv.SetActObserver([&metrics](const char* n, uint64_t s) { metrics.OnReaderAct(n, s); });

			fs.AddProvider("drive", [&drive](const std::shared_ptr<Indicator>& i) { drive.RegisterOn(i); });
			fs.AddProvider("motion", [&](const std::shared_ptr<Indicator>& i) { motion.Bind(i); VpMotionResync::RegisterOn(*i, motion, mreaders); });
			fs.AddProvider("dv", [&dv](const std::shared_ptr<Indicator>& i) { dv.RegisterOn(i); });
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("drive", [&drive](const std::shared_ptr<Indicator>& i, uint64_t seq, VpIndicator::CounterMask c) { drive.OnObserved(i, seq, c); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
			fs.Subscribe("metrics", [&metrics](const std::shared_ptr<Indicator>& i, uint64_t seq, VpIndicator::CounterMask c) {
				metrics.OnSealed(i, seq, c, static_cast<double>(seq) * kFrameStep * 1000.0);
			});

			std::atomic<bool> stop(false);
			std::thread writer;
			if (concurrentWriter) {
				writer = std::thread([&] {
					while (!stop.load()) {
						const std::shared_ptr<Indicator> ind = shadow.GetIndicator();
						if (ind)
							ind->Advance(VpIndicator::kContinuity, Cause::DriftDrop, 1, 1);   // clamped above the sealed frame
						std::this_thread::sleep_for(std::chrono::microseconds(200));
					}
				});
			}

			r.lane.OnSourceFrame(r.View(1));
			std::mt19937 rng(seed);
			uint64_t gen = 1, stateKey = 0x1000, counter = 100;
			unsigned burst = 0;
			uint64_t lastCursorSeq = 0;
			uint32_t lastCursorEra = 0;
			uint64_t prevEraFirst = 1;
			uint32_t eraOfFrame = 0;
			uint64_t eraFirstSeq = 1;
			unsigned hAct0 = 0, pAct0 = 0;
			for (uint64_t f = 1; f <= frames && !res.violation; ++f) {
				const double src = static_cast<double>(f) * kFrameStep;
				const double wall = 5000.0 + static_cast<double>(rng() % 1000);   // wall clock noise: must change nothing
				// ---- 1. the events of this frame ----
				uint32_t roll = rng() % 1000;
				if (burst > 0) {
					roll = 0;
					--burst;
				} else if (roll >= 985) {
					burst = 5;
				}
				if (roll < 12) {   // FULL
					if (rng() % 2) {
						++gen;
						shadow.ArmQueueGeneration(gen, "live queue reset");
					} else {
						stateKey += 0x10;
						shadow.ArmInPlaceSourceChange(stateKey);
					}
				}
				if (f > 1 && roll >= 700 && roll < 720) {   // era swap
					const std::shared_ptr<Indicator> before = shadow.GetIndicator();
					shadow.Configure(VpResync::Shadow::Mode::Off, inFlight);
					shadow.Configure(VpResync::Shadow::Mode::On, inFlight);
					if (shadow.GetIndicator() != before)
						eras.push_back(shadow.GetIndicator());
				}
				if (f > 1 && roll >= 12 && roll < 40)
					shadow.OnLateSlip(Cause::DriftDrop, f, 1, wall, src);
				const std::shared_ptr<Indicator> ind = shadow.GetIndicator();
				if (roll >= 40 && roll < 60)
					ind->Advance(VpIndicator::kTiming, Cause::RateStep, f);
				if (roll >= 60 && roll < 75)
					ind->Advance(VpIndicator::kSettingsMotion, Cause::SettingsApply, f);
				if (roll >= 75 && roll < 85)
					ind->Advance(VpIndicator::kSettingsOutput, Cause::SettingsApply, f);
				if (roll >= 85 && roll < 95)
					shadow.OnRebaseDecision((roll & 1) != 0, (roll & 1) == 0, f);

				// ---- 2. enqueue (the detector may add its own events: Start after an era swap, ...) ----
				VpResync::EnqueueFacts facts;
				facts.sequence = f;
				facts.queueGeneration = gen;
				facts.stateKey = stateKey;
				facts.formatKey = 7;
				facts.frameCounter = ++counter;
				shadow.OnEnqueue(facts, wall, src);
				shadow.NoteEnqueued(f);
				shadow.AdvanceStormClock(src);
				r.lane.SetStormHold(shadow.StormSafeSettings(src).laneT0);
				if (shadow.StormHold(src))
					++res.stormFrames;
				const std::shared_ptr<Indicator> cur = shadow.GetIndicator();

				// ---- 3. seal (once) and the lane's frame ----
				r.lane.OnSourceFrame(r.View(f + 1));
				r.Pump();
				fs.Seal(cur, f);
				const std::vector<ProductFrameResult> lane = r.lane.OnRenderStart(f, 4000);
				r.End(f);
				++res.frames;

				// ---- 4. checks against the Indicator's own stamps ----
				if (cur->Era() != eraOfFrame) {
					eraOfFrame = cur->Era();
					eraFirstSeq = f;
					prevEraFirst = f;
					++res.eras;
				}
				const VpIndicator::CounterMask expected = VpIndicator::Changed(cur->StampOf(f - 1), cur->StampOf(f));
				const bool fullHere = (expected & VpIndicator::Bit(VpIndicator::kFull)) != 0;
				if (fullHere)
					++res.fulls;
				if ((expected & VpIndicator::Bit(VpIndicator::kContinuity)) != 0 && !fullHere)
					++res.minors;
				for (size_t i = 0; i < VpResync::Drive::kReaders; ++i) {
					const VpResync::Reader rd = static_cast<VpResync::Reader>(i);
					const VpIndicator::CounterMask got = drive.Take(rd);
					const VpIndicator::CounterMask want = expected & VpResync::SpecOf(rd).reads;
					if (got != want)
						Fail(res, "drive reader " + std::string(VpResync::SpecOf(rd).name) + " mask at frame " + std::to_string(f));
					Mix(h, got);
				}
				const unsigned hActs = mreaders.HistoryActs(), pActs = mreaders.ProducerActs();
				const bool wantH = (expected & VpMotionResync::SpecOf(VpMotionResync::Reader::MotionHistory).reads) != 0;
				const bool wantP = (expected & VpMotionResync::SpecOf(VpMotionResync::Reader::VectorProducer).reads) != 0;
				if (hActs - hAct0 != (wantH ? 1u : 0u))
					Fail(res, "motion-history acts at frame " + std::to_string(f));
				if (pActs - pAct0 != (wantP ? 1u : 0u))
					Fail(res, "vector-producer acts at frame " + std::to_string(f));
				hAct0 = hActs;
				pAct0 = pActs;
				if (wantH)
					metrics.OnReaderAct("motion-history", f);
				const VpDvResync::Reader::Pending dvp = dv.Take();
				const bool wantDv = (expected & (VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity) |
					VpIndicator::Bit(VpIndicator::kSettingsOutput))) != 0;
				if ((dvp.relatches + dvp.holds) != (wantDv ? 1u : 0u))
					Fail(res, "dv-metadata acts at frame " + std::to_string(f));
				mreaders.TakeHistory();
				mreaders.TakeProducerNote();

				// No motion pair across a break: pair (f-1, f) is valid iff nothing in F / M / S(motion) at f.
				if (f > eraFirstSeq) {
					const VpIndicator::CounterMask brk = VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity) |
						VpIndicator::Bit(VpIndicator::kSettingsMotion);
					const bool shouldBeValid = !AnyEvent(*cur, brk, f - 1, f);
					if (motion.PairValidAt(f - 1, f) != shouldBeValid)
						Fail(res, "pair validity at frame " + std::to_string(f));
					Mix(h, shouldBeValid ? 1 : 0);
				}
				(void)prevEraFirst;

				// Pulldown over (last cursor seq, f]: the PRODUCTION step (P6-PULLDOWN), checked against the Indicator's
				// own events. Its first read and a new era only latch; a FULL is absorbed only when every FULL in the
				// interval was a LiveQueueReset and the interval is still in the ring; a timing event re-derives only.
				{
					const bool latchOnly = !pullCursor.Has() || lastCursorEra != cur->Era();
					const bool newEra = pullCursor.Has() && lastCursorEra != cur->Era();
					const VpIndicator::CounterMask changed = pullCursor.Advance(*cur, f);
					if (newEra && changed != VpIndicator::kAllCounters)
						Fail(res, "cursor did not report a new era as everything at frame " + std::to_string(f));
					const Vpv::Resync::PulldownStep step = Vpv::Resync::PulldownResyncStep(&pulldownHost, false);
					if (!step.driving)
						Fail(res, "the production pulldown step is not driving at frame " + std::to_string(f));
					const bool full = (changed & VpIndicator::Bit(VpIndicator::kFull)) != 0;
					const bool timing = (changed & VpIndicator::Bit(VpIndicator::kTiming)) != 0;
					if (full)
						++res.expectedLedRestarts;
					if (latchOnly) {
						if (step.reset || step.absorb || step.relatchTiming)
							Fail(res, "pulldown acted on a latch-only read at frame " + std::to_string(f));
					} else if (full) {
						const bool fullRetained = AnyEvent(*cur, VpIndicator::Bit(VpIndicator::kFull), lastCursorSeq, f);
						const bool outOfRing = cur->AncientBelow() > lastCursorSeq;
						const bool wantReset = outOfRing || AnyFullOtherThanSeek(*cur, lastCursorSeq, f) || !fullRetained;
						if (step.reset != wantReset || step.absorb == wantReset)
							Fail(res, "pulldown step at frame " + std::to_string(f));
						if (step.reset)
							++res.pulldownResets;
						else
							++res.pulldownAbsorbs;
					} else if (step.reset || step.absorb || step.relatchTiming != timing) {
						Fail(res, "pulldown step without a FULL at frame " + std::to_string(f));
					}
					Mix(h, (step.reset ? 4u : 0u) | (step.absorb ? 2u : 0u) | (step.relatchTiming ? 1u : 0u));
					const bool timingOnly = (changed & VpIndicator::Bit(VpIndicator::kFull)) == 0 &&
						(changed & VpIndicator::Bit(VpIndicator::kTiming)) != 0;
					if (timingOnly)
						++res.expectedLedPeriodResets;
					const VpResync::ResyncAction ledAct = VpResync::ApplyToLed(led, changed, f, 0.0);
					if (ledAct == VpResync::ResyncAction::Restart)
						Mix(h, 77);
					else if (ledAct == VpResync::ResyncAction::PeriodReset)
						Mix(h, 78);
					lastCursorSeq = f;
					lastCursorEra = cur->Era();
				}

				// Metrics feed: FULL events recorded at this frame.
				if (fullHere) {
					std::vector<VpIndicator::Event> ev(cur->Capacity());
					const size_t n = cur->Snapshot(ev.data(), ev.size());
					for (size_t i = 0; i < n; ++i)
						if (ev[i].counter == VpIndicator::kFull && ev[i].fromSeq == f)
							metrics.OnEvent(f, VpResync::Level::Full, ev[i].cause, ev[i].gapFrames, false);
				}
				metrics.OnVectorsValid(!fullHere);

				// SRM frame-bound: a scripted analysis every 8th frame, a Discontinuity() at a FULL, the
				// renderer's order Discontinuity -> Frame -> AutoFactors.
				if (f % 8 == 0) {
					SourceResolutionMonitor::Snapshot snap;
					snap.reading = true;
					snap.nativeWidth = 1920;
					snap.nativeHeight = 1080;
					snap.declaredRatio = snap.liveRatio = snap.frameRatio = 0.5;
					snap.confidence = 0.9;
					snap.frames = f / 8;
					srm.NoteSubmittedForTest(f);
					srm.InjectResultForTest(snap, f);
				}
				if (fullHere)
					srm.Discontinuity("resync");
				srm.FrameFrontForTest(f, src);
				std::string why;
				double fx = 1.0, fy = 1.0;
				srm.AutoFactors(1920, 1080, 0.5, why, fx, fy, src, f);
				Mix(h, static_cast<uint64_t>(fx * 1000.0));
				if (srm.HeldCount() > SourceResolutionMonitor::Monitor::kHeldCap)
					Fail(res, "SRM held queue unbounded");

				// The lane's results are part of the trace.
				for (const ProductFrameResult& x : lane)
					Mix(h, (static_cast<uint64_t>(x.seal.reason) << 8) | (x.liveFilled ? 1u : 0u));
				Mix(h, expected);
				Mix(h, static_cast<uint64_t>(lane.size()));
			}
			stop.store(true);
			if (writer.joinable())
				writer.join();

			// ---- end-of-run assertions ----
			if (r.lane.ExternalSealMisses() != 0)
				Fail(res, "the lane saw an unsealed frame");
			if (shadow.GetIndicator()->PrematureFolds() != 0)
				Fail(res, "premature folds with the graph-derived capacity");
			if (metrics.PendingCount() > VpResync::EventMetrics::kPendingMax)
				Fail(res, "metrics pending unbounded");
			if (!concurrentWriter && metrics.Tracked() != metrics.Settled() + metrics.Unsettled() + metrics.PendingCount())
				Fail(res, "metrics accounting");
			res.ledRestarts = led.restarts;
			res.ledPeriodResets = led.periodResets;
			res.dvRelatches = dvRelatch;
			res.dvHolds = dvHold;
			res.metricsTracked = metrics.Tracked();
			res.metricsSettled = metrics.Settled();
			res.metricsUnsettled = metrics.Unsettled();
			// The old Indicators expire: only the current era may still be alive.
			for (size_t i = 0; i + 1 < eras.size(); ++i)
				if (!eras[i].expired())
					Fail(res, "an old Indicator is still held (era " + std::to_string(i) + ")");
			Mix(h, res.fulls);
			res.hash = h;
			return res;
		}
	}

	TEST_CLASS(ResyncStressTests)
	{
	public:
		static void Check(const ResyncStress::Result& r)
		{
			if (r.violation)
				Logger::WriteMessage(("stress violation: " + r.why + "\n").c_str());
			Assert::IsFalse(r.violation, L"an invariant failed (see the output)");
		}

		TEST_METHOD(RandomisedEventsKeepEveryReaderConsistentAndTheRunIsDeterministic)
		{
			const ResyncStress::Result a = ResyncStress::Run(12345, 900, false);
			Check(a);
			const ResyncStress::Result b = ResyncStress::Run(12345, 900, false);
			Check(b);
			Assert::IsTrue(a.hash == b.hash, L"same seed, same trace hash");
			Assert::IsTrue(a.fulls == b.fulls && a.eras == b.eras && a.stormFrames == b.stormFrames);
			Assert::IsTrue(a.fulls > 10 && a.minors > 5, L"the script produces events");
			Assert::IsTrue(a.eras >= 2, L"and era swaps");
			Assert::IsTrue(a.pulldownAbsorbs > 0 && a.pulldownResets > 0, L"both pulldown outcomes occur");
			Assert::IsTrue(a.dvRelatches > 0 && a.dvHolds > 0, L"both DV outcomes occur");
			Assert::AreEqual(a.expectedLedRestarts, a.ledRestarts, L"LED restarts must match FULL cursor transitions");
			Assert::IsTrue(a.ledRestarts > 0, L"expected at least one LED restart");
			Assert::AreEqual(a.expectedLedPeriodResets, a.ledPeriodResets, L"LED period resets must match TIMING-without-FULL transitions");
			// The script draws a timing step on 2% of frames (rolls 40..59 of 1000): about 18 in 900.
			Assert::IsTrue(a.ledPeriodResets > 0, L"expected at least one LED period reset");
			Assert::IsTrue(a.metricsTracked > 0);
		}

		TEST_METHOD(DifferentSeedsGiveDifferentTracesAndAllHold)
		{
			const ResyncStress::Result a = ResyncStress::Run(1, 500, false);
			const ResyncStress::Result b = ResyncStress::Run(2, 500, false);
			const ResyncStress::Result c = ResyncStress::Run(99991, 500, false);
			Check(a);
			Check(b);
			Check(c);
			Assert::IsTrue(a.hash != b.hash && b.hash != c.hash, L"the seed matters");
		}

		TEST_METHOD(AStormHoldsTheLaneAndIsReproducibleOnSourceTime)
		{
			// Seeds with bursts: find one that stormed, run it twice.
			ResyncStress::Result first;
			uint32_t seed = 0;
			for (seed = 1; seed < 40; ++seed) {
				first = ResyncStress::Run(seed * 7919u, 700, false);
				Check(first);
				if (first.stormFrames > 0)
					break;
			}
			Assert::IsTrue(first.stormFrames > 0, L"some seed produces a storm");
			const ResyncStress::Result again = ResyncStress::Run(seed * 7919u, 700, false);
			Assert::IsTrue(again.stormFrames == first.stormFrames && again.hash == first.hash, L"storm hold on source time reproduces");
		}

		TEST_METHOD(AConcurrentWriterNeverBreaksTheInvariants)
		{
			const ResyncStress::Result a = ResyncStress::Run(777, 600, true);
			Check(a);
		}

		// B4 S3: a FULL Advance with the regulator unfed (no OnFrameTiming) floors it; the lane restores it after one
		// regulator window of rendered frames without a feed (before: it stayed floored until a graph rebuild).
		TEST_METHOD(AnUnfedFullAdvanceRecoversWithoutAFeed)
		{
			Rig r;
			r.AddFill();   // REG-1: a fill step above the T0 floor (core products have no ladder step)
			r.Configure(LaneSettings::Mode::On, false);
			r.lane.OnSourceFrame(r.View(0));
			for (uint64_t s = 0; s < 10; ++s) {
				r.Begin(s);
				r.lane.OnFrameRetired(s, 0);
			}
			const Regulator& reg = r.lane.GetRegulator();
			Assert::IsTrue(reg.Level() == reg.MaxLevel() && reg.MaxLevel() > reg.T0StepCount(), L"full level before");
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 10);
			r.Begin(10);
			r.lane.OnFrameRetired(10, 0);
			Assert::IsTrue(reg.LaneLevel() == reg.T0StepCount(), L"floored without the feed");
			// P6-rest audit S3: the unfed recovery ramps like the fed path, one step per dwell of 2 windows (was: 1 window).
			const uint64_t w = reg.WindowFrames();
			for (uint64_t s = 11; s < 11 + w; ++s) {
				r.Begin(s);
				r.lane.OnFrameRetired(s, 0);
			}
			Assert::IsTrue(reg.LaneLevel() == reg.T0StepCount(), L"one unfed window: dwell not reached");
			for (uint64_t s = 11 + w; s < 11 + 2 * w; ++s) {
				r.Begin(s);
				r.lane.OnFrameRetired(s, 0);
			}
			Assert::IsTrue(reg.Level() == reg.MaxLevel(), L"restored one step after two windows without the feed");
			Assert::IsTrue(reg.Notice().empty());
		}

		// W6-1 (26d6ead42 / TEST-H-02): ahead-published single-frame kP4SourceStats seals Accepted across a
		// kContinuity advance (backlog flush / drift drop) with zero live recompute, while same-input negative
		// controls prove (a) temporal kP2VectorPair still rejects with StampMismatch on the exact same kContinuity
		// advance, and (b) kP4SourceStats still rejects with StampMismatch on a kFull advance.
		TEST_METHOD(P4SourceStatsAcceptsAcrossContinuityAdvanceWhileP2AndFullReject)
		{
			Rig r;
			r.gs.laneLead = 2;
			r.Configure(LaneSettings::Mode::On, false);
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnSourceFrame(r.View(2));

			// Prime frame 0 cleanly so frame 1 has its lag-1 P1 ancestor for P2.
			for (int i = 0; i < 400; ++i) {
				const bool c = r.lane.StepWorker(Backend::Cpu, 1000);
				const bool o = r.lane.StepWorker(Backend::Ofa, 1000);
				if (!c && !o) break;
			}
			const std::vector<ProductFrameResult> res0 = r.Begin(0);
			Assert::IsTrue(Rig::Res(res0, kP4SourceStats).seal.reason == SealReason::Accepted, L"frame 0 P4 ahead");
			r.lane.OnFrameRetired(0, 0);

			// Ahead-publish frame 1 (both P4 and P2) and frame 2 (P4) BEFORE advancing the Indicator.
			for (int i = 0; i < 400; ++i) {
				const bool c = r.lane.StepWorker(Backend::Cpu, 1000);
				const bool o = r.lane.StepWorker(Backend::Ofa, 1000);
				if (!c && !o) break;
			}
			const std::shared_ptr<LaneState> st = r.lane.State();
			Assert::IsTrue(st->table->Find(kP4SourceStats)->StateOf(1) == SlotState::Published, L"frame 1 P4 published ahead");
			Assert::IsTrue(st->table->Find(kP2VectorPair)->StateOf(1) == SlotState::Published, L"frame 1 P2 published ahead");
			Assert::IsTrue(st->table->Find(kP4SourceStats)->StateOf(2) == SlotState::Published, L"frame 2 P4 published ahead");

			// 1. Advance kContinuity at seq 1: P4 (fullOnly) MUST seal Accepted with zero live recompute;
			//    same-input negative control: P2 (kFull | kContinuity) MUST reject with StampMismatch.
			r.ind.Advance(VpIndicator::kContinuity, Cause::GapOther, 1);
			const std::vector<ProductFrameResult> res1 = r.Begin(1);
			const ProductFrameResult p4At1 = Rig::Res(res1, kP4SourceStats);
			const ProductFrameResult p2At1 = Rig::Res(res1, kP2VectorPair);
			Assert::IsTrue(p4At1.seal.reason == SealReason::Accepted && !p4At1.liveFilled,
				L"P4 single-frame stats must seal Accepted across kContinuity without live recompute");
			Assert::IsTrue(p2At1.seal.reason == SealReason::StampMismatch,
				L"negative control: temporal P2 pair must reject with StampMismatch on the exact same kContinuity advance");
			r.lane.OnFrameRetired(1, 0);

			// 2. Negative control: kFull advance at seq 2 MUST still reject ahead-published P4 with StampMismatch.
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 2);
			const std::vector<ProductFrameResult> res2 = r.Begin(2);
			const ProductFrameResult p4At2 = Rig::Res(res2, kP4SourceStats);
			Assert::IsTrue(p4At2.seal.reason == SealReason::StampMismatch,
				L"negative control: kFull advance must still reject ahead-published P4 with StampMismatch");
			r.lane.OnFrameRetired(2, 0);
		}

		// W6-SEAL: non-discontinuity Configure rebuild (kRebuildQueue / kRebuildConsumers) must directly carry
		// already-published P1/P4 frames into the replacement state so:
		//   (a) an off-render-thread Acquire (MotionAhead::Producer worker) never hits State::Absent -> WrongThread
		//       (which forced a 1-frame private U3 HIDDEN-COPY across gen=1 -> gen=2 rebuilds),
		//   (b) render-thread Acquire of P4(fromSeq - 1) immediately after OnRenderStart(fromSeq) reuses carried
		//       bytes with zero duplicate P1/P4 recomputation, and
		//   (c) same-input negative control: a discontinuity rebuild (kRebuildFull) clears carried bytes and
		//       never serves stale pre-discontinuity data.
		TEST_METHOD(ReconfigureCarriesPublishedP1AndHistoryP4WithoutOffThreadMissOrRecompute)
		{
			Rig r(32);
			// Declare P4 consumer lag 4 (matching SkeletonModule's kScenePrimeFrames history retention).
			ConsumerDecl sceneConsumer;
			sceneConsumer.id = 1;
			sceneConsumer.name = "test.scene";
			AddConsume(sceneConsumer, kP1HalfLuma, uint8_t(0));
			AddConsume(sceneConsumer, kP4SourceStats, uint8_t(4));
			r.consumers = { sceneConsumer };
			r.gs.laneLead = 5;
			r.gs.queueDepth = 8;

			std::atomic<uint64_t> p1LiveCalls{ 0 };
			std::atomic<uint64_t> p4LiveCalls{ 0 };
			r.Register();
			r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[&p1LiveCalls](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					p1LiveCalls.fetch_add(1, std::memory_order_relaxed);
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			r.lane.RegisterCpuLiveCompute(kP4SourceStats,
				[&p4LiveCalls](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					p4LiveCalls.fetch_add(1, std::memory_order_relaxed);
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});

			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			BindLaneToMemo(r.lane, memo, LaneGpuHandleOf(),
				[&r](ProductId id) { return r.lane.Lease(id); });

			// Initial Configure (gen=1) from seq=1, feed frames 1..6 and pump workers so P1 & P4 publish ahead.
			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));
			for (uint64_t s = 1; s <= 6; ++s)
				r.lane.OnSourceFrame(r.View(s));
			r.Pump();

			// Seal frame 1 (now Sealed in gen=1); snapshot ground-truth bytes for P4(1), P1(3), P1(5).
			const std::vector<ProductFrameResult> res1 = r.Begin(1);
			Assert::IsTrue(Rig::Res(res1, kP1HalfLuma).seal.reason == SealReason::Accepted);
			Assert::IsTrue(Rig::Res(res1, kP4SourceStats).seal.reason == SealReason::Accepted);
			const auto copySlot = [&](ProductId id, uint64_t seq) {
				std::vector<uint8_t> bytes;
				const LaneLease lease = r.lane.Lease(id);
				Assert::IsTrue(lease.Valid() && lease.bytes != nullptr);
				const PublishedRead pr = ReadPublishedBytes(lease, id, seq, lease.bytes->Bytes(),
					[&bytes](const uint8_t* p, size_t n) { bytes.assign(p, p + n); });
				Assert::IsTrue(pr == PublishedRead::Copied && !bytes.empty());
				return bytes;
			};
			const std::vector<uint8_t> truthP4At1 = copySlot(kP4SourceStats, 1);
			const std::vector<uint8_t> truthP1At3 = copySlot(kP1HalfLuma, 3);
			const std::vector<uint8_t> truthP1At5 = copySlot(kP1HalfLuma, 5);
			const uint64_t gen1 = r.lane.Generation();

			// Trigger non-discontinuity Configure rebuild (kRebuildQueue, shrinking laneLead 5 -> 1) at fromSeq=2.
			// Do NOT pump workers yet: reproduces the exact live race window right after Configure swaps state_.
			r.gs.laneLead = 1;
			const uint32_t rebuildReasons = r.Configure(LaneSettings::Mode::On, false, 2);
			Assert::IsTrue((rebuildReasons & kRebuildQueue) != 0u, L"laneLead shrink triggers kRebuildQueue");
			Assert::IsTrue(r.lane.Generation() > gen1, L"Configure produced replacement LaneState generation");

			// (a) Off-render-thread Acquire (MotionAhead::Producer worker thread) for BOTH in-ring seq=3 and
			//     overflow seq=5 (beyond the shrunken gen=2 ring) must succeed immediately with exact bytes.
			AcquireResult workerR3, workerR5;
			std::vector<uint8_t> gotP1At3, gotP1At5;
			std::thread producerWorker([&]() {
				workerR3 = memo.Acquire(kP1HalfLuma, 3, AcquireForm::Cpu);
				if (workerR3.Ok() && workerR3.cpu != nullptr)
					gotP1At3.assign(workerR3.cpu, workerR3.cpu + workerR3.cpuBytes);
				workerR5 = memo.Acquire(kP1HalfLuma, 5, AcquireForm::Cpu);
				if (workerR5.Ok() && workerR5.cpu != nullptr)
					gotP1At5.assign(workerR5.cpu, workerR5.cpu + workerR5.cpuBytes);
			});
			producerWorker.join();

			Assert::IsTrue(workerR3.Ok() && workerR3.source == AcquireSource::LaneSlot,
				L"off-thread P1(3) across gen1->gen2 rebuild must reuse carried lane slot (not WrongThread / private U3)");
			Assert::IsTrue(gotP1At3 == truthP1At3, L"carried P1(3) bytes must be bit-identical to gen=1");
			Assert::IsTrue(workerR5.Ok() && workerR5.source == AcquireSource::LaneSlot,
				L"off-thread P1(5) beyond shrunken gen=2 ring must reuse carried bytes (not WrongThread / private U3)");
			Assert::IsTrue(gotP1At5 == truthP1At5, L"carried P1(5) bytes must be bit-identical to gen=1");

			// (b) Render-thread seal of fromSeq=2 + immediate Acquire of history P4(1) (SceneFactsFor(2) pattern)
			//     must incur ZERO duplicate live/owner recomputes of P1 or P4.
			const uint64_t p1LiveBefore = p1LiveCalls.load();
			const uint64_t p4LiveBefore = p4LiveCalls.load();
			const std::vector<ProductFrameResult> res2 = r.Begin(2);
			Assert::IsTrue(Rig::Res(res2, kP1HalfLuma).seal.reason == SealReason::Accepted && !Rig::Res(res2, kP1HalfLuma).liveFilled,
				L"carried P1(2) must seal Accepted with zero live fill");
			Assert::IsTrue(Rig::Res(res2, kP4SourceStats).seal.reason == SealReason::Accepted && !Rig::Res(res2, kP4SourceStats).liveFilled,
				L"carried P4(2) must seal Accepted with zero live fill");

			const AcquireResult prevP4 = memo.Acquire(kP4SourceStats, 1, AcquireForm::Cpu);
			Assert::IsTrue(prevP4.Ok() && prevP4.source == AcquireSource::LaneSlot,
				L"P4(1) history read after OnRenderStart(2) must reuse carried bytes without owner recompute");
			Assert::AreEqual(truthP4At1.size(), prevP4.cpuBytes);
			Assert::IsTrue(std::memcmp(prevP4.cpu, truthP4At1.data(), truthP4At1.size()) == 0,
				L"carried P4(1) bytes must be bit-identical to gen=1");
			Assert::AreEqual(p1LiveBefore, p1LiveCalls.load(), L"zero duplicate P1 recomputes across reconfigure");
			Assert::AreEqual(p4LiveBefore, p4LiveCalls.load(), L"zero duplicate P4 recomputes across reconfigure");

			// (c) Same-input negative control: discontinuity rebuild (kFull -> kRebuildFull) MUST clear carried
			//     bytes and NEVER serve pre-discontinuity P1(3) off-thread.
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 3);
			const uint32_t discReasons = r.Configure(LaneSettings::Mode::On, false, 3);
			Assert::IsTrue((discReasons & kRebuildFull) != 0u, L"kFull triggers discontinuity rebuild");
			AcquireResult staleOffThread;
			std::thread staleWorker([&]() {
				staleOffThread = memo.Acquire(kP1HalfLuma, 3, AcquireForm::Cpu);
			});
			staleWorker.join();
			Assert::IsFalse(staleOffThread.Ok(),
				L"negative control: discontinuity rebuild (kRebuildFull) must NOT serve stale pre-discontinuity P1(3)");
		}

		// W6-SEAL-FIX-8: when an earlier frame (seq - 1) was ahead-published into the lane's SlotTable
		// (SlotState::Published) and never rendered/sealed (e.g. queue skip before OnRenderStart(seq)),
		// SceneFactsFor(seq) -> Acquire(kP4SourceStats, seq - 1) falls through ReadAndPinOf (!ahead) to
		// ComputeCpuOwnerForm. ComputeCpuOwnerForm must reuse the valid stamp-matching Published slot
		// (zero duplicate U3/U6/lane:1/lane:5 compute), while rejecting any Published slot whose stamp
		// no longer matches the Indicator (same-input negative control).
		TEST_METHOD(ComputeCpuOwnerFormReusesUnsealedPublishedSkippedFrameAndRejectsStaleStamp)
		{
			Rig r(32);
			ConsumerDecl sceneConsumer;
			sceneConsumer.id = 1;
			sceneConsumer.name = "test.scene";
			AddConsume(sceneConsumer, kP1HalfLuma, uint8_t(0));
			AddConsume(sceneConsumer, kP4SourceStats, uint8_t(2));
			r.consumers = { sceneConsumer };
			r.gs.laneLead = 3;
			r.gs.queueDepth = 6;

			std::atomic<uint64_t> p1LiveCalls{ 0 };
			std::atomic<uint64_t> p4LiveCalls{ 0 };
			r.Register();
			r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[&p1LiveCalls](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					p1LiveCalls.fetch_add(1, std::memory_order_relaxed);
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			r.lane.RegisterCpuLiveCompute(kP4SourceStats,
				[&p4LiveCalls](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					p4LiveCalls.fetch_add(1, std::memory_order_relaxed);
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});

			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			BindLaneToMemo(r.lane, memo, LaneGpuHandleOf(),
				[&r](ProductId id) { return r.lane.Lease(id); });

			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));
			for (uint64_t s = 1; s <= 3; ++s)
				r.lane.OnSourceFrame(r.View(s));
			r.Pump();

			std::vector<uint8_t> truthP4At1;
			{
				const LaneLease lease = r.lane.Lease(kP4SourceStats);
				Assert::IsTrue(lease.Valid() && lease.bytes != nullptr);
				const PublishedRead pr = ReadPublishedBytes(lease, kP4SourceStats, 1, lease.bytes->Bytes(),
					[&truthP4At1](const uint8_t* p, size_t n) { truthP4At1.assign(p, p + n); });
				Assert::IsTrue(pr == PublishedRead::Copied && !truthP4At1.empty());
			}

			// Skip frame 1 (never sealed -> stays SlotState::Published) and seal frame 2 (renderSeq_ = 2).
			const std::vector<ProductFrameResult> res2 = r.Begin(2);
			Assert::IsTrue(Rig::Res(res2, kP1HalfLuma).seal.reason == SealReason::Accepted);
			Assert::IsTrue(Rig::Res(res2, kP4SourceStats).seal.reason == SealReason::Accepted);

			// Exact SceneFactsFor(2) -> Acquire(kP4SourceStats, 1) pattern: must reuse Published P4(1)
			// with ZERO duplicate P1 or P4 live recomputes.
			const uint64_t p1Before = p1LiveCalls.load();
			const uint64_t p4Before = p4LiveCalls.load();
			const AcquireResult prevP4 = memo.Acquire(kP4SourceStats, 1, AcquireForm::Cpu);
			Assert::IsTrue(prevP4.Ok() && prevP4.cpu != nullptr);
			Assert::AreEqual(truthP4At1.size(), prevP4.cpuBytes);
			Assert::IsTrue(std::memcmp(prevP4.cpu, truthP4At1.data(), truthP4At1.size()) == 0,
				L"reused Published P4(1) bytes must be bit-identical");
			Assert::AreEqual(p1Before, p1LiveCalls.load(),
				L"unsealed Published P1(1) must not be recomputed by ComputeCpuOwnerForm (duplicate U3/lane:1)");
			Assert::AreEqual(p4Before, p4LiveCalls.load(),
				L"unsealed Published P4(1) must not be recomputed by ComputeCpuOwnerForm (duplicate U6/lane:5)");

			// Negative control on an unsealed Published slot (Slice 1 HIGH-2): advance kFull at seq=3 (> LastSealed=2)
			// and deliver DISTINCT pixels for frame 3. Acquire(kP4SourceStats, 3, Cpu) through the REAL SkeletonMemo
			// seam must NOT reuse the stale Published P4(3) bytes and must reflect the new post-kFull pixels!
			std::vector<uint8_t> oldP4At3;
			{
				const LaneLease lease = r.lane.Lease(kP4SourceStats);
				Assert::IsTrue(lease.Valid() && lease.bytes != nullptr);
				Assert::IsTrue(ReadPublishedBytes(lease, kP4SourceStats, 3, lease.bytes->Bytes(),
					[&oldP4At3](const uint8_t* p, size_t n) { oldP4At3.assign(p, p + n); }) == PublishedRead::Copied);
			}
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 3);
			std::vector<uint16_t> brightLuma(size_t(kW) * size_t(kH), uint16_t(900u << 6));
			SourceFrameView brightView;
			brightView.seq = 3;
			brightView.luma = brightLuma.data();
			brightView.width = kW;
			brightView.height = kH;
			brightView.strideSamples = kW;
			brightView.msbShift = 6;
			r.lane.OnSourceFrame(brightView);

			const uint64_t p4BeforeStale = p4LiveCalls.load();
			const AcquireResult freshP4At3 = memo.Acquire(kP4SourceStats, 3, AcquireForm::Cpu);
			Assert::IsTrue(freshP4At3.Ok() && freshP4At3.cpu != nullptr && freshP4At3.cpuBytes == oldP4At3.size(),
				L"negative control: stale Published P4(3) after kFull must fall back to live compute through SkeletonMemo");
			Assert::IsTrue(p4LiveCalls.load() > p4BeforeStale,
				L"negative control: stale Published P4(3) after kFull must recompute, never reuse stale bytes");
			Assert::IsTrue(std::memcmp(freshP4At3.cpu, oldP4At3.data(), oldP4At3.size()) != 0,
				L"negative control: recomputed P4(3) must reflect the new post-kFull pixels, not stale Published bytes");
		}

		// 36. Slice 1 HIGH-1 + HIGH-3: ComputeCpuOwnerForm pins SourceFrameView::keepAlive across off-render-seq
		//     compute (surviving concurrent LaneSourceRing eviction), and SetOptionalFillsAllowed(false) suppresses
		//     optional Fill-class lane/memo work while preserving core products.
		TEST_METHOD(ComputeCpuOwnerFormPinsSourceKeepAliveAndOptionalFillGateSuppressesAheadFill)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP1HalfLuma, kP4SourceStats }));
			r.Register();
			std::atomic<bool> sawPinnedKeepAlive{ false };
			std::atomic<bool> evictedDuringCompute{ false };
			r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[&](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					if (v == nullptr || v->luma == nullptr)
						return false;
					if (v->seq == 3)
					{
						sawPinnedKeepAlive.store(v->keepAlive != nullptr, std::memory_order_release);
						// Evict seq 3 from LaneSourceRing mid-compute: keepAlive must keep backing memory valid.
						for (uint64_t evict = 40; evict < 80; ++evict)
							r.lane.OnSourceFrame(r.View(evict));
						evictedDuringCompute.store(true, std::memory_order_release);
					}
					return VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			r.lane.RegisterCpuLiveCompute(kP4SourceStats,
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});
			r.lane.SetOptionalFillProducts({ kP4SourceStats });
			r.lane.SetOptionalFillsAllowed(false);

			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));
			auto backing = std::make_shared<std::vector<uint16_t>>(size_t(kW) * size_t(kH), uint16_t(600u << 6));
			SourceFrameView pinned;
			pinned.seq = 3;
			pinned.luma = backing->data();
			pinned.width = kW;
			pinned.height = kH;
			pinned.strideSamples = kW;
			pinned.msbShift = 6;
			pinned.keepAlive = backing;
			r.lane.OnSourceFrame(r.View(1));
			r.lane.OnSourceFrame(r.View(2));
			r.lane.OnSourceFrame(pinned);
			backing.reset();   // only LaneSourceRing / keepAlive pin owns the buffer now

			// Optional Fill gate OFF: ahead pump computes core P1 but skips optional Fill-class P4.
			r.Pump();
			(void)r.Begin(1);   // seal renderSeq_ = 1 so seq 2 is genuinely ahead for RunAheadNow
			const std::shared_ptr<LaneState> st = r.lane.State();
			const SlotSet& p1Set = st->table->At(size_t(st->IndexOf(kP1HalfLuma)));
			const SlotSet& p4Set = st->table->At(size_t(st->IndexOf(kP4SourceStats)));
			Assert::IsTrue(p1Set.StateOf(2) == SlotState::Published, L"core P1 still publishes when optional fills are shed");
			Assert::IsFalse(p4Set.StateOf(2) == SlotState::Published, L"optional Fill-class P4 must be suppressed when FillAllowed == false");
			const AnalysisLane::AheadRunResult shedRes = r.lane.RunAheadNow(kP4SourceStats, 2);
			Assert::IsTrue(shedRes.kind == AnalysisLane::AheadRun::Declined, L"RunAheadNow must decline optional Fill when FillAllowed == false");
			Assert::IsFalse(shedRes.ownerMayFill, L"optional Fill gate must block owner fallback fill when shed");

			// Positive control: re-enabling optional fills restores P4 ahead publication on seq 4.
			r.lane.SetOptionalFillsAllowed(true);
			r.lane.OnSourceFrame(r.View(4));
			r.Pump();
			Assert::IsTrue(p4Set.StateOf(4) == SlotState::Published, L"positive control: restoring FillAllowed re-enables optional P4 fill");

			// HIGH-1 keepAlive pin check: renderSeq_ = 1, ComputeCpuOwnerForm on off-render seq 3 with kFull forcing live compute.
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 3);
			std::vector<uint8_t> dst(r.lane.CpuBytesOf(kP1HalfLuma), 0);
			Assert::IsTrue(r.lane.ComputeCpuOwnerForm(kP1HalfLuma, 3, dst.data(), dst.size()),
				L"ComputeCpuOwnerForm must succeed while pinning keepAlive across concurrent ring eviction");
			Assert::IsTrue(sawPinnedKeepAlive.load(std::memory_order_acquire),
				L"HIGH-1: ComputeCpuOwnerForm must pin SourceFrameView::keepAlive for seq != renderSeq_");
			Assert::IsTrue(evictedDuringCompute.load(std::memory_order_acquire));
		}

		// B6 H-1 / M-3: When OverloadArbiter enters FillOff (!optionalFillsAllowed_), the seal fill lambda MUST decline
		// optional Fill-class products instead of executing them synchronously on the render thread, and SkeletonMemo
		// MUST decline JobClass::Fill owner fills (such as P6 entrance-ahead) as RegulatorDropped.
		TEST_METHOD(FillOffDeclinesOptionalFillAtSealWithZeroRenderThreadWork)
		{
			Rig r;
			r.AddFill(true);
			r.lane.SetOptionalFillProducts({ kP5MonitorTiles });
			r.lane.SetOptionalFillsAllowed(false);
			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));

			// Prime seq = 1 so P1 (lag-1 ancestor of P5) is sealed before testing P5 at seq = 2.
			r.lane.OnSourceFrame(r.View(1));
			(void)r.Begin(1);
			Assert::AreEqual(0, r.p5Live.load(), L"B6 H-1: zero P5 live fills on prime frame 1 under FillOff");

			// Feed seq = 2 without pumping workers so P1 is sealed for seq 1 and live-filled for seq 2 (missing == 0 for P5),
			// meaning any non-declined P5 would have to live-fill synchronously on the render thread at seal.
			r.lane.OnSourceFrame(r.View(2));
			const std::vector<ProductFrameResult> resOff = r.lane.OnRenderStart(2, 4000);
			bool sawP5Declined = false;
			for (const ProductFrameResult& pf : resOff)
			{
				if (pf.id == kP5MonitorTiles)
				{
					Assert::IsFalse(pf.liveFilled, L"FillOff must NOT live-fill optional product P5 on the render thread");
					Assert::IsTrue(pf.final == SealOutcome::Unavailable && pf.finalReason == SealReason::FillDeclined,
						L"FillOff must decline optional product P5 visibly at seal");
					sawP5Declined = true;
				}
			}
			Assert::IsTrue(sawP5Declined, L"P5 must be present in the seal result");
			Assert::AreEqual(0, r.p5Live.load(), L"B6 H-1: zero render-thread live fills of P5 under FillOff");
			Assert::IsTrue(r.lane.RegulatorDropped(kP5MonitorTiles), L"RegulatorDropped reflects FillOff for optional fill");

			// Mandatory negative control: re-enable FillOn on the exact same stream without pumping workers -> P5 live-fills at seal.
			r.lane.SetOptionalFillsAllowed(true);
			r.lane.OnSourceFrame(r.View(3));
			const std::vector<ProductFrameResult> resOn = r.lane.OnRenderStart(3, 4000);
			bool sawP5Live = false;
			for (const ProductFrameResult& pf : resOn)
				if (pf.id == kP5MonitorTiles)
					sawP5Live = pf.liveFilled;
			Assert::IsTrue(sawP5Live, L"negative control: FillOn live-fills P5 at seal when not pumped ahead");
			Assert::AreEqual(1, r.p5Live.load(), L"negative control: FillOn ran P5 live fill once");

			// B6 M-3: SkeletonMemo declines JobClass::Fill owner fills (e.g., P6 entrance-ahead) under FillOff.
			SkeletonMemo memo;
			std::atomic<int> p6Calls{ 0 };
			OwnerFill p6Fill;
			p6Fill.jobClass = JobClass::Fill;
			p6Fill.fill = [&p6Calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				p6Calls.fetch_add(1);
				out.bytes.assign(16u, 0x5Au);
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(kP6EntranceAhead, AcquireForm::Cpu,
				SkeletonMemo::OwnerUnitOf(kP6EntranceAhead), p6Fill) == SkeletonMemo::Registration::Registered);

			memo.SetOptionalFillsAllowed(false);
			const AcquireResult shedP6 = memo.Acquire(kP6EntranceAhead, 10u, AcquireForm::Cpu);
			Assert::IsFalse(shedP6.Ok(), L"FillOff must shed JobClass::Fill owner fill P6");
			Assert::IsTrue(shedP6.cause == AcquireCause::RegulatorDropped, L"FillOff P6 decline reports RegulatorDropped");
			Assert::AreEqual(0, p6Calls.load(), L"FillOff must execute 0 P6 owner fills");

			// Negative control: restoring FillOn permits the exact same JobClass::Fill owner fill.
			memo.SetOptionalFillsAllowed(true);
			const AcquireResult okP6 = memo.Acquire(kP6EntranceAhead, 10u, AcquireForm::Cpu);
			Assert::IsTrue(okP6.Ok() && okP6.status == AcquireStatus::FilledAtRead, L"negative control: FillOn runs P6 fill");
			Assert::AreEqual(1, p6Calls.load(), L"negative control: FillOn executed P6 fill once");
		}

		// B6 M-1: ReadPublishedBytes / ReadPublishedEngine8 MUST verify Indicator::StampOf(seq) against the
		// tear-free honoured stamp so an unchanged-dims seek (kFull advance without geometry change) never returns
		// stale pre-seek bytes through direct reads or SkeletonAcquireLane::copyPublished.
		TEST_METHOD(ReadPublishedBytesRejectsStaleStampAfterUnchangedDimsSeek)
		{
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP1HalfLuma, kP4SourceStats }));
			r.Register();
			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));
			for (uint64_t s = 1; s <= 3; ++s)
				r.lane.OnSourceFrame(r.View(s));
			r.Pump();

			// Positive control: before any seek, ReadPublishedBytes (P1 & P4) and ReadPublishedEngine8 return Copied.
			const LaneLease p1Lease = r.lane.Lease(kP1HalfLuma);
			const LaneLease p4Lease = r.lane.Lease(kP4SourceStats);
			Assert::IsTrue(p1Lease.Valid() && p1Lease.bytes != nullptr && p1Lease.indicator != nullptr);
			Assert::IsTrue(p4Lease.Valid() && p4Lease.bytes != nullptr && p4Lease.indicator != nullptr);

			std::vector<uint8_t> p1Before, p4Before;
			Assert::IsTrue(ReadPublishedBytes(p1Lease, kP1HalfLuma, 2, p1Lease.bytes->Bytes(),
				[&p1Before](const uint8_t* p, size_t n) { p1Before.assign(p, p + n); }) == PublishedRead::Copied,
				L"positive control: pre-seek P1 ReadPublishedBytes succeeds");
			Assert::IsTrue(ReadPublishedBytes(p4Lease, kP4SourceStats, 2, p4Lease.bytes->Bytes(),
				[&p4Before](const uint8_t* p, size_t n) { p4Before.assign(p, p + n); }) == PublishedRead::Copied,
				L"positive control: pre-seek P4 ReadPublishedBytes succeeds");

			std::vector<uint8_t> engine8(size_t(VpLaneProducts::HalfDim(kW)) * size_t(VpLaneProducts::HalfDim(kH)), 0);
			Assert::IsTrue(ReadPublishedEngine8(p1Lease, 2, Dims{ kW, kH }, engine8.data()) == PublishedRead::Copied,
				L"positive control: pre-seek ReadPublishedEngine8 succeeds");

			// Unchanged-dims seek (kFull advance at seq=2): dims/bufferBytes are unchanged, slot word still says Published,
			// but Indicator::StampOf(2) moved -> ReadPublishedBytes and ReadPublishedEngine8 MUST reject as Recycled!
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 2);

			Assert::IsTrue(ReadPublishedBytes(p1Lease, kP1HalfLuma, 2, p1Lease.bytes->Bytes(),
				[](const uint8_t*, size_t) {}) == PublishedRead::Recycled,
				L"B6 M-1: post-seek ReadPublishedBytes(P1) must reject stale pre-seek stamp as Recycled");
			Assert::IsTrue(ReadPublishedBytes(p4Lease, kP4SourceStats, 2, p4Lease.bytes->Bytes(),
				[](const uint8_t*, size_t) {}) == PublishedRead::Recycled,
				L"B6 M-1: post-seek ReadPublishedBytes(P4) must reject stale pre-seek stamp as Recycled");
			Assert::IsTrue(ReadPublishedEngine8(p1Lease, 2, Dims{ kW, kH }, engine8.data()) == PublishedRead::Recycled,
				L"B6 M-1: post-seek ReadPublishedEngine8 must reject stale pre-seek stamp as Recycled");

			// Negative control: frame 1 (< seek fromSeq=2) was NOT invalidated by kFull at seq=2 and still reads Copied!
			Assert::IsTrue(ReadPublishedBytes(p1Lease, kP1HalfLuma, 1, p1Lease.bytes->Bytes(),
				[](const uint8_t*, size_t) {}) == PublishedRead::Copied,
				L"negative control: frame 1 before seek fromSeq=2 remains valid and returns Copied");
		}

		// Phase13 Red-Team: non-discontinuity Configure (same ring AND changed ring) carries published Backend::GpuCompute
		// slots with 0 ComputeOnce duplicates, whereas discontinuity rebuilds (kRebuildDims, kFull stamp advance, and
		// Indicator era rebind even while HasInFlightGpuJob() == true) NEVER carry stale GPU slots or block the discontinuity.
		TEST_METHOD(CarryComputeSlotsPreservesNonDiscontinuityAheadAndRejectsDiscontinuityControls)
		{
			struct ComputeOnceScope {
				bool prev = false;
				ComputeOnce::ThreadFrame prevFrame;
				ComputeOnceScope() : prev(ComputeOnce::Enabled()), prevFrame(ComputeOnce::Current()) {
					ComputeOnce::SetEnabled(true);
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = ComputeOnce::ThreadFrame();
				}
				~ComputeOnceScope() {
					ComputeOnce::Global().Reset();
					ComputeOnce::Current() = prevFrame;
					ComputeOnce::SetEnabled(prev);
				}
			} coScope;

			class CountingGpuDispatcher : public IGpuDispatcher {
			public:
				explicit CountingGpuDispatcher(std::atomic<uint64_t>* clk) : clock(clk) {}
				bool Dispatch(const LaneJobContext& job, uint32_t chunk, uint32_t chunkCount) override {
					++dispatchedChunks;
					if (exhaustGapAfterChunk0 && chunk == 0 && clock != nullptr)
						clock->fetch_add(100000);
					if (chunk + 1u == chunkCount && job.node != nullptr) {
						++completedFrames;
						VPV_COMPUTE_ONCE_AT(("redteam.gpu:" + std::to_string(int(job.node->id))).c_str(), job.seq, ::ComputeOnce::Variant(0));
					}
					return true;
				}
				bool DispatchLive(const Node& n, uint64_t seq, int, const Header&, uint32_t) override {
					++liveFills;
					VPV_COMPUTE_ONCE_AT(("redteam.gpu:" + std::to_string(int(n.id))).c_str(), seq, ::ComputeOnce::Variant(0));
					return true;
				}
				std::atomic<uint64_t>* clock = nullptr;
				bool exhaustGapAfterChunk0 = false;
				int dispatchedChunks = 0;
				int completedFrames = 0;
				int liveFills = 0;
			};

			Rig r(64);
			r.reg = VpLaneProducts::TapFormProducts(SkeletonProducts());
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP10GrainSplit, kP11RegionBlockStats }));
			CountingGpuDispatcher disp(&r.clock);
			r.lane.SetGpuDispatcher(&disp);
			VpLaneProducts::GpuComputeLaneJob p10(
				VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP10GrainSplit, &disp, []() { return 0.4; }, 2u);
			VpLaneProducts::GpuComputeLaneJob p11(
				VpLaneProducts::GpuComputeLaneJob::FixedStepsTag{}, kP11RegionBlockStats, &disp, []() { return 0.2; }, 1u);
			r.Register();
			r.lane.SetLiveFill(AnalysisLane::LiveFill());   // route Backend::GpuCompute live fills to disp.DispatchLive
			r.lane.RegisterProducer(&p10);
			r.lane.RegisterProducer(&p11);
			r.gs.renderAhead = 0;
			r.gs.laneLead = 2;
			r.gs.queueDepth = 8;
			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));

			auto pumpAll = [&]() {
				for (int i = 0; i < 2000 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
				r.lane.OnPostSubmitGap(r.clock.load() + 100000);
			};
			auto hasPair = [](const std::vector<std::pair<ProductId, uint64_t>>& v, ProductId id, uint64_t seq) {
				for (const auto& kv : v)
					if (kv.first == id && kv.second == seq)
						return true;
				return false;
			};

			// 1. Publish ahead frames 1..3, then trigger BOTH a same-ring consumer rebuild (kRebuildConsumers) and a
			//    ring-growth + ring-shrink rebuild (kRebuildQueue): published GPU slots carry across all 3 with 0 live fills
			//    and 0 ComputeOnce duplicates.
			for (uint64_t s = 1; s <= 3; ++s)
				r.lane.OnSourceFrame(r.View(s));
			pumpAll();
			Assert::AreEqual(6, disp.completedFrames, L"P10 + P11 completed once each for frames 1..3");

			// (a) Same-ring consumer change (add kP1HalfLuma direct consumer; ring stays identical).
			r.consumers.push_back(Consumer(2, { kP1HalfLuma }));
			const uint32_t rCons = r.Configure(LaneSettings::Mode::On, false, 1);
			Assert::AreEqual(uint32_t(kRebuildConsumers), rCons, L"same-ring consumer rebuild");
			const auto carrySameRing = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(hasPair(carrySameRing, kP10GrainSplit, 2) && hasPair(carrySameRing, kP11RegionBlockStats, 2),
				L"same-ring non-discontinuity rebuild carries P10 & P11");
			Assert::IsTrue(r.lane.TakePendingGpuCarry().empty(), L"TakePendingGpuCarry drains pending list");

			// (b) Ring-growth rebuild (laneLead 2 -> 4) + ring-shrink rebuild (laneLead 4 -> 2).
			r.gs.laneLead = 4;
			Assert::AreEqual(uint32_t(kRebuildQueue), r.Configure(LaneSettings::Mode::On, false, 1));
			const auto carryGrow = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(hasPair(carryGrow, kP10GrainSplit, 3) && hasPair(carryGrow, kP11RegionBlockStats, 3),
				L"ring-growth rebuild carries ahead P10 & P11");
			r.gs.laneLead = 2;
			Assert::AreEqual(uint32_t(kRebuildQueue), r.Configure(LaneSettings::Mode::On, false, 1));
			const auto carryShrink = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(hasPair(carryShrink, kP10GrainSplit, 2) && hasPair(carryShrink, kP11RegionBlockStats, 2),
				L"ring-shrink rebuild carries in-window ahead P10 & P11");

			// Seal frames 1..3: accepted from carried slots with 0 re-dispatch and 0 live fills!
			for (uint64_t s = 1; s <= 3; ++s) {
				const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(s, 4000);
				Assert::IsTrue(Rig::Res(res, kP10GrainSplit).seal.reason == SealReason::Accepted, L"carried P10 accepted at seal");
				Assert::IsTrue(Rig::Res(res, kP11RegionBlockStats).seal.reason == SealReason::Accepted, L"carried P11 accepted at seal");
				r.lane.RunDeferredLive(s);
				r.lane.OnFrameRetired(s, 0);
			}
			Assert::AreEqual(0, disp.liveFills, L"carried GPU slots required 0 live fills");
			for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows()) {
				Assert::AreEqual(uint64_t(0), row.dupFrames, L"0 ComputeOnce duplicate frames across non-discontinuity GPU carry");
				Assert::AreEqual(uint32_t(1), row.maxPerFrame, L"maxPerFrame == 1 across non-discontinuity GPU carry");
			}

			// 2. Negative Control (i-a): kRebuildDims (resolution change) MUST NOT carry stale GPU slots!
			r.lane.OnSourceFrame(r.View(4));
			pumpAll();
			r.gs.dims.width = kW + 16;
			const uint32_t rDims = r.Configure(LaneSettings::Mode::On, false, 4);
			Assert::IsTrue((rDims & kRebuildDims) != 0, L"dims change flagged kRebuildDims");
			Assert::IsTrue(r.lane.TakePendingGpuCarry().empty(),
				L"negative control: kRebuildDims must NOT carry GPU slots from older dimensions");
			r.gs.dims.width = kW;
			r.Configure(LaneSettings::Mode::On, false, 4);

			// 3. Negative Control (i-b): unchanged-dims seek (kFull advance at seq=6 while configuring at fromSeq=5) keeps
			//    reasons == kRebuildQueue (mayCarryCpu == true), so pre-seek seq=5 carries, while post-seek seq=6 MUST be
			//    rejected by CarryGpuFrom's carryMask stamp check!
			r.lane.OnSourceFrame(r.View(5));
			r.lane.OnSourceFrame(r.View(6));
			pumpAll();
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 6);
			r.gs.laneLead = 3;
			Assert::AreEqual(uint32_t(kRebuildQueue), r.Configure(LaneSettings::Mode::On, false, 5));
			const auto carryPartialSeek = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(hasPair(carryPartialSeek, kP10GrainSplit, 5), L"frame 5 before kFull(6) still carries cleanly");
			Assert::IsFalse(hasPair(carryPartialSeek, kP10GrainSplit, 6) || hasPair(carryPartialSeek, kP11RegionBlockStats, 6),
				L"negative control: kFull stamp advance at seq=6 must block CarryGpuFrom on seq=6 even under kRebuildQueue");

			// 4. Negative Control (ii): mid-chunk HasInFlightGpuJob() == true reports in-flight state accurately, and a real
			//    era discontinuity (FrameSeal -> BindIndicator -> RebuildOnRebind) arriving mid-job is NOT dropped or corrupted.
			for (uint64_t s = 5; s <= 6; ++s) {
				r.lane.OnRenderStart(s, 4000);
				r.lane.OnFrameRetired(s, 0);
			}
			r.lane.OnSourceFrame(r.View(7));
			for (int i = 0; i < 2000 && r.lane.StepWorker(Backend::Cpu, 1000); ++i) {}
			disp.exhaustGapAfterChunk0 = true;
			r.lane.OnPostSubmitGap(r.clock.load() + 5000);
			disp.exhaustGapAfterChunk0 = false;
			Assert::IsTrue(r.lane.HasInFlightGpuJob(), L"2-chunk P10 job stopped after chunk 0 reports HasInFlightGpuJob() == true");

			VpSeal::FrameSeal fs;
			r.lane.SetExternalSeal(true);
			fs.AddProvider("lane", [&r](const std::shared_ptr<Indicator>& i) { r.lane.BindIndicator(i); });
			fs.Subscribe("lane", [&r](const std::shared_ptr<Indicator>&, uint64_t seq, VpIndicator::CounterMask c) { r.lane.OnSealed(seq, c); });
			const std::shared_ptr<Indicator> newInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 256);
			fs.Seal(newInd, 7);
			const std::vector<ProductFrameResult> resEra = r.lane.OnRenderStart(7, 4000);
			Assert::IsFalse(r.lane.HasInFlightGpuJob(), L"era RebuildOnRebind replaces runner cleanly without hanging on in-flight GPU job");
			Assert::IsTrue(r.lane.TakePendingGpuCarry().empty(), L"era discontinuity never carries partial/old-era GPU slots");
			Assert::IsTrue(Rig::Res(resEra, kP10GrainSplit).seal.reason != SealReason::Accepted,
				L"negative control: era discontinuity does not accept pre-era GPU slot");
			Assert::IsTrue(disp.liveFills >= 1, L"post-discontinuity frame 7 filled live cleanly");
		}

		// CF-C REGULATOR: while the lane runs its status lines (Ctrl+I) carry the regulator's SummaryLine(), the current one.
		TEST_METHOD(StatusLinesCarryTheRegulatorSummary)
		{
			Rig r;
			ConfigureWithTheFill(r);
			const RegStr before = ProbeRegSummary(r.lane.GetRegulator(), 0);
			Assert::IsTrue(before.present, L"Regulator::SummaryLine() is missing");
			Assert::IsTrue(!before.s.empty() && AnyLine(r.lane.StatusLines(), before.s.c_str()), L"the summary is on the status lines");
			const size_t actionsBefore = AllRegTraces(r.lane).size();
			for (uint64_t i = 0; i < 100; ++i)
				r.lane.OnFrameTiming(1000 + i, -5.0, 1.0, true);
			Assert::IsTrue(r.lane.GetRegulator().StateOf(kP5MonitorTiles) == ProductState::Dropped, L"rig: the fill dropped");
			Assert::IsTrue(AllRegTraces(r.lane).size() > actionsBefore, L"rig: the regulator acted");
			const std::string after = ProbeRegSummary(r.lane.GetRegulator(), 0).s;
			Assert::IsTrue(after != before.s, L"rig: the summary changed with the actions");
			const std::vector<std::string> lines = r.lane.StatusLines();
			Assert::IsTrue(AnyLine(lines, after.c_str()), L"the status lines show the current summary");
			Assert::IsTrue(!AnyLine(lines, before.s.c_str()), L"negative control: not a stale summary");
		}

		// CF-C REGULATOR: every regulator action since Configure is logged once, in order, as its RegLedgerLine, by the end of
		// the rendered frame that follows it; no overflow line while the ring holds every action.
		TEST_METHOD(EveryRegulatorActionIsLoggedOnceAsItsLedgerLine)
		{
			const RegLogCapture cap;
			Rig r;
			ConfigureWithTheFill(r);
			for (uint64_t i = 0; i < 100; ++i)
				r.lane.OnFrameTiming(1000 + i, -5.0, 1.0, true);
			Assert::IsTrue(r.lane.GetRegulator().StateOf(kP5MonitorTiles) == ProductState::Dropped, L"rig: the fill dropped");
			const size_t acted = AllRegTraces(r.lane).size();
			r.Begin(3);   // one more rendered frame, calm: it takes no action of its own
			r.End(3);
			const std::vector<RegTrace> tr = AllRegTraces(r.lane);
			Assert::AreEqual(acted, tr.size(), L"rig: the extra frame took no action");
			Assert::IsTrue(!tr.empty() && tr.size() < Regulator::kTraceCapacity, L"rig: actions taken, the ring holds them all");

			const std::vector<std::string> logged = cap.With("Regulator ledger: frame ");
			Assert::AreEqual(tr.size(), logged.size(), L"one ledger line per action, each logged once");
			for (size_t k = 0; k < tr.size(); ++k) {
				const RegStr want = ProbeRegLedger(tr[k], 0);
				Assert::IsTrue(want.present, L"RegLedgerLine(const RegTrace&) is missing");
				Assert::AreEqual(want.s, logged[k], L"the ledger line of the action, oldest first");
			}
			Assert::AreEqual(size_t(0), cap.With("actions not logged").size(), L"negative control: no overflow line");
		}
	};

	TEST_CLASS(AnalysisLaneGovernorPersistAndLeadPinTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(KeptGraphConfigurePersistsGovernorHeadroomAndPinsLeadCpuInput)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(KeptGraphConfigurePersistsGovernorHeadroomAndPinsLeadCpuInput)
		{
			// Part 1: Kept-graph AnalysisLane::Configure under sustained external VRAM pressure (>95% usage)
			// must persist probe headroom_ into governor_ so budgetBytes steps down across consecutive replans.
			VpIndicator::Indicator ind(VpIndicator::NextEra(), 64);
			AnalysisLane lane(&ind, []() { return uint64_t(0); });

			std::vector<ProductDecl> decls(3);
			decls[0].id = 0;
			decls[0].token = "cpu_base";
			decls[0].name = "cpu_base";
			decls[0].backend = Backend::Cpu;
			decls[0].residency = Residency::SystemRam;
			decls[0].sourceFrame = true;
			decls[0].size.fixedBytes = 16;

			decls[1].id = 1;
			decls[1].token = "cpu_lead_reader";
			decls[1].name = "cpu_lead_reader";
			decls[1].backend = Backend::Cpu;
			decls[1].residency = Residency::SystemRam;
			detail::AddLead(decls[1], ProductId(0), 1);
			decls[1].shortQueueSubstitute = ProductId(2);
			decls[1].size.fixedBytes = 16;

			decls[2].id = 2;
			decls[2].token = "cpu_lead_reader_causal";
			decls[2].name = "cpu_lead_reader_causal";
			decls[2].backend = Backend::Cpu;
			decls[2].residency = Residency::SystemRam;
			detail::AddInput(decls[2], ProductId(0), 0);
			decls[2].size.fixedBytes = 16;

			const Registry reg(decls);

			lane.RegisterCpuLiveCompute(ProductId(0),
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					if (n < 1) return false;
					dst[0] = 0x42;
					return true;
				});
			lane.RegisterCpuLiveCompute(ProductId(1),
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					if (!in[0] || n < 1) return false;
					dst[0] = uint8_t(in[0][0] + 5u);
					return true;
				});

			const ConsumerDecl c = Consumer(1, { ProductId(1) });

			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			GraphSettings gs;
			gs.dims = { 640, 360 };
			gs.queueDepth = 4;
			gs.laneLead = 2;

			CardProfile card;
			card.vramBudgetBytes = 1000ull * 1024ull * 1024ull;
			card.vramUsageBytes = 1020ull * 1024ull * 1024ull;   // > vramBudgetBytes: triggers VramGovernor::Update OnPressure()
			card.systemRamFreeBytes = 2048ull * 1024ull * 1024ull;

			TierInput ti;
			VramUser other;
			other.id = kUserBasicChroma;
			other.name = "basic chroma";
			other.tier = Tier::T2;
			// ownUsageBytes = 500 MB => usage by others = 520 MB => available before headroom = 480 MB.
			// Under consecutive OnPressure() steps (0.80 * 0.85^k, floor 0.50), headroom steps:
			//   Call 1: 0.68  (326.4 MB) -> 260 MB fits (level 0)
			//   Call 2: 0.578 (277.4 MB) -> 260 MB still fits (level 0; kept graph persists governor_ = probe)
			//   Call 3: 0.50  (240.0 MB) -> 260 MB sheds (level 1) ONLY if Call 2 persisted headroom!
			other.levels = { 260ull * 1024ull * 1024ull, 0 };
			ti.otherUsers = { other };
			ti.ownUsageBytes = 500ull * 1024ull * 1024ull;

			const uint32_t r0 = lane.Configure(ls, reg, { c }, gs, card, ti, 1, false);
			Assert::IsTrue(r0 != 0u, L"initial Configure builds graph");
			const auto plan0 = lane.CurrentGovernorPlan();
			Assert::IsNotNull(plan0.get());
			const uint64_t b0 = plan0->budgetBytes;
			Assert::IsTrue(b0 > 0u, L"initial budget must be positive");

			// Second Configure keeps the graph (r1 == 0) and steps headroom down once.
			const uint32_t r1 = lane.Configure(ls, reg, { c }, gs, card, ti, 2, false);
			Assert::AreEqual(uint32_t(0), r1);

			// Third Configure also keeps the graph (r2 == 0): if governor_ = probe was persisted, headroom steps down AGAIN
			// so other (360 MB) sheds and CurrentGovernorPlan publishes the lower budget (b2 < b0).
			const uint32_t r2 = lane.Configure(ls, reg, { c }, gs, card, ti, 3, false);
			Assert::AreEqual(uint32_t(0), r2);
			const uint64_t b2 = lane.CurrentGovernorPlan()->budgetBytes;
			Assert::IsTrue(b2 < b0, L"persisted governor_ headroom must reduce budget across kept-graph Configure calls under pressure");

			// Part 2: RunAheadNow publishes Product 0 at seq=2 into its ring slot; ComputeCpuOwnerForm for Product 1 at seq=1
			// pins and reads Product 0(seq=2) via SlotSet::PinRef cleanly and unpins on exit.
			std::vector<uint16_t> dummyLuma(size_t(gs.dims.width) * gs.dims.height, 0);
			SourceFrameView sf1{};
			sf1.seq = 1;
			sf1.luma = dummyLuma.data();
			sf1.width = gs.dims.width;
			sf1.height = gs.dims.height;
			sf1.strideSamples = gs.dims.width;
			SourceFrameView sf2 = sf1;
			sf2.seq = 2;
			lane.OnSourceFrame(sf1);
			lane.OnSourceFrame(sf2);
			ind.SealAndObserve(1);
			lane.OnRenderStart(1, 0.0);
			const auto ahead = lane.RunAheadNow(ProductId(0), 2);
			Assert::IsTrue(ahead.kind == AnalysisLane::AheadRun::Ran);

			std::vector<uint8_t> out(16, 0);
			Assert::IsTrue(lane.ComputeCpuOwnerForm(ProductId(1), 1, out.data(), out.size()));
			Assert::AreEqual(uint8_t(0x47), out[0], L"lead=1 CPU live compute must read pinned ring payload 0x42 + 5 = 0x47");
		}

		// P0 UAF regression: LiveFillOf / RunCpuLive / SourceOf / LaneSourceRing::TryGet MUST pin keepAlive
		// via LaneSourceRing::Find so concurrent OnSourceFrame overwrites of the same seq and seq + cap_
		// cannot free unpooled source luma planes under HalfLumaRows.
		TEST_METHOD(LiveFillAndRunCpuLivePinSourceKeepAliveAgainstConcurrentRingOverwrite)
		{
			Rig r(8);
			r.Register();
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false, 0) != 0, L"graph built");
			const std::shared_ptr<LaneState> st = r.lane.State();
			Assert::IsNotNull(st.get());
			const size_t cap = st->ring->Capacity();
			Assert::IsTrue(cap >= 2u, L"ring capacity >= 2");

			const uint16_t kGoodCode = 0x4000u;
			const uint16_t kPoisonCode = 0xDEADu;
			auto makeUnpooledView = [&](uint64_t seq, uint16_t fillCode, std::atomic<uint64_t>* deletedCount) -> SourceFrameView {
				auto* raw = new std::vector<uint16_t>(size_t(kW) * kH, fillCode);
				std::shared_ptr<void> keep(raw, [kPoisonCode, deletedCount](void* ptr) {
					auto* vec = static_cast<std::vector<uint16_t>*>(ptr);
					std::fill(vec->begin(), vec->end(), kPoisonCode);
					delete vec;
					if (deletedCount)
						deletedCount->fetch_add(1, std::memory_order_relaxed);
				});
				SourceFrameView v;
				v.seq = seq;
				v.luma = raw->data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				v.keepAlive = std::move(keep);
				return v;
			};

			// Part 1: Deterministic proof that SourceOf and TryGet both pin keepAlive across same-seq and seq + cap_ overwrites.
			{
				std::atomic<uint64_t> deleted{ 0 };
				r.lane.OnSourceFrame(makeUnpooledView(1, kGoodCode, &deleted));
				SourceFrameView pinnedSource;
				SourceFrameView pinnedTryGet;
				Assert::IsTrue(r.lane.SourceOf(1, &pinnedSource), L"SourceOf must find seq=1");
				Assert::IsTrue(st->ring->TryGet(1, &pinnedTryGet), L"TryGet must find seq=1");
				Assert::IsTrue(static_cast<bool>(pinnedSource.keepAlive), L"SourceOf must pin keepAlive");
				Assert::IsTrue(static_cast<bool>(pinnedTryGet.keepAlive), L"TryGet must pin keepAlive");

				// Overwrite same seq and seq + cap_ so the ring drops every internal reference to the first plane.
				r.lane.OnSourceFrame(makeUnpooledView(1, kGoodCode, nullptr));
				r.lane.OnSourceFrame(makeUnpooledView(1 + cap, kGoodCode, nullptr));
				Assert::AreEqual(uint64_t(0), deleted.load(std::memory_order_acquire),
					L"plane must stay alive while SourceOf / TryGet callers still hold pinned views");
				Assert::AreEqual(kGoodCode, pinnedSource.luma[0], L"pinned SourceOf buffer must remain unpoisoned");
				Assert::AreEqual(kGoodCode, pinnedTryGet.luma[size_t(kW) * kH - 1u], L"pinned TryGet buffer must remain unpoisoned");

				pinnedSource = SourceFrameView();
				pinnedTryGet = SourceFrameView();
				Assert::AreEqual(uint64_t(1), deleted.load(std::memory_order_acquire),
					L"plane must free once all pinned views release");
			}

			// Part 2: Concurrent stress — writer thread continuously overwrites seq and seq + cap_ with unpooled
			// planes while render thread runs OnRenderStart (LiveFillOf -> RunCpuLive -> ComputeHalfLuma) and
			// ComputeCpuOwnerForm on kP1HalfLuma without running CPU workers ahead.
			const size_t halfBytes = st->bufs[size_t(st->IndexOf(kP1HalfLuma))]->Bytes();
			Assert::IsTrue(halfBytes > 0u);
			std::vector<uint8_t> expectedHalf(halfBytes, 0);
			{
				const SourceFrameView refView = makeUnpooledView(0, kGoodCode, nullptr);
				Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(refView, expectedHalf.data(), expectedHalf.size()));
			}

			std::atomic<uint64_t> activeSeq{ 10 };
			std::atomic<bool> stopWriter{ false };
			std::atomic<uint64_t> overwrites{ 0 };
			std::thread writer([&]() {
				while (!stopWriter.load(std::memory_order_acquire)) {
					const uint64_t s = activeSeq.load(std::memory_order_acquire);
					r.lane.OnSourceFrame(makeUnpooledView(s, kGoodCode, nullptr));
					r.lane.OnSourceFrame(makeUnpooledView(s + cap, kGoodCode, nullptr));
					r.lane.OnSourceFrame(makeUnpooledView(s, kGoodCode, nullptr));
					overwrites.fetch_add(3, std::memory_order_relaxed);
				}
			});

			uint64_t liveComputed = 0;
			uint64_t ownerComputed = 0;
			std::vector<uint8_t> ownerOut(halfBytes, 0);
			try
			{
				for (uint64_t s = 10; s < 210; ++s) {
					activeSeq.store(s, std::memory_order_release);
					r.lane.OnSourceFrame(makeUnpooledView(s, kGoodCode, nullptr));
					const std::vector<ProductFrameResult> res = r.lane.OnRenderStart(s, 0);
					const ProductFrameResult p1Res = Rig::Res(res, kP1HalfLuma);
					const AnalysisLane::ProductRead p1Read = r.lane.ReadOf(kP1HalfLuma, s);
					if (p1Res.liveFilled && p1Read.cpu != nullptr && p1Read.cpuBytes == halfBytes) {
						Assert::IsTrue(std::memcmp(p1Read.cpu, expectedHalf.data(), halfBytes) == 0,
							L"LiveFillOf -> RunCpuLive HalfLuma output must match unpoisoned source plane");
						++liveComputed;
					}
					if (r.lane.ComputeCpuOwnerForm(kP1HalfLuma, s, ownerOut.data(), ownerOut.size())) {
						Assert::IsTrue(std::memcmp(ownerOut.data(), expectedHalf.data(), halfBytes) == 0,
							L"ComputeCpuOwnerForm -> RunCpuLive HalfLuma output must match unpoisoned source plane");
						++ownerComputed;
					}
					r.lane.OnFrameRetired(s, 0);
				}
			}
			catch (...)
			{
				stopWriter.store(true, std::memory_order_release);
				if (writer.joinable())
					writer.join();
				throw;
			}
			stopWriter.store(true, std::memory_order_release);
			writer.join();

			Assert::IsTrue(overwrites.load(std::memory_order_relaxed) > 0u, L"concurrent writer performed ring overwrites");
			Assert::IsTrue(liveComputed > 0u || ownerComputed > 0u, L"live CPU HalfLuma paths executed under concurrent overwrites");
		}
	};

	// Prophylactic hardening sweep regression tests (Red-Green against pre-fix AnalysisLane).
	TEST_CLASS(AnalysisLaneHardeningSweepTests)
	{
	public:
		// 1. SlotBlocksCarried state matrix + CarriedCpuCache stamp/handover/erase gates +
		//    AnalysisLane ClearCarried / BindIndicator(nullptr) / OnFrameDropped / OnFrameRetired / regulator-drop.
		BEGIN_TEST_METHOD_ATTRIBUTE(CarriedCpuCacheAndSlotBlocksCarriedResurrectionMatrix)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CarriedCpuCacheAndSlotBlocksCarriedResurrectionMatrix)
		{
			// Part A: SlotBlocksCarried / SlotBlocksCarriedWrite state & sequence-ordering matrix on a 4-slot ring (Bug 4A-preserving contract).
			{
				constexpr uint16_t kRing = 4u;
				constexpr uint16_t kLivePool = 2u;
				SlotSet set(kP1HalfLuma, kRing, kLivePool);
				const auto acceptAll = [](const Header&) { return SealReason::Accepted; };

				Assert::IsTrue(set.StateOf(0) == SlotState::Empty, L"fresh slot 0 starts Empty");
				Assert::IsFalse(SlotBlocksCarried(set, 0), L"Empty slot must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"Empty slot must allow carried write");
				Assert::IsFalse(SlotBlocksCarried(set, 3), L"Empty slot 3 must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 3), L"Empty slot 3 must allow carried write");

				// Overflow boundary guard (seq > kSlotSeqMask - kRing): adjacent max-valid seq allows, +1 fails closed.
				const uint64_t kMaxValidSeq = kSlotSeqMask - uint64_t(kRing);
				const uint64_t kOverflowSeq = kMaxValidSeq + 1u;
				Assert::IsFalse(SlotBlocksCarried(set, kMaxValidSeq), L"max valid seq on Empty slot must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, kMaxValidSeq), L"max valid seq on Empty slot must allow carried write");
				Assert::IsTrue(SlotBlocksCarried(set, kOverflowSeq), L"overflow seq must fail closed for carried lookup");
				Assert::IsTrue(SlotBlocksCarriedWrite(set, kOverflowSeq), L"overflow seq must fail closed for carried write");

				// Slot 0: Claimed -> Writing -> Published -> Sealed -> Released.
				LaneTicket t0;
				Assert::IsTrue(set.Claim(0, Provenance::AheadLane, ~uint64_t(0), &t0) == ClaimResult::Claimed);
				Assert::IsTrue(set.StateOf(0) == SlotState::Claimed);
				Assert::IsTrue(SlotBlocksCarried(set, 0), L"Claimed slot must block carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"Claimed slot must allow carried write");

				Assert::IsTrue(set.StartWriting(t0));
				Assert::IsTrue(set.StateOf(0) == SlotState::Writing);
				Assert::IsTrue(SlotBlocksCarried(set, 0), L"Writing slot must block carried lookup");
				Assert::IsTrue(SlotBlocksCarriedWrite(set, 0), L"Writing slot must block carried write");

				Assert::IsTrue(set.Publish(t0) == PublishResult::Published);
				Assert::IsTrue(set.StateOf(0) == SlotState::Published);
				Assert::IsFalse(SlotBlocksCarried(set, 0), L"Published slot must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"Published slot must allow carried write");

				Assert::IsTrue(set.Seal(0, acceptAll).outcome == SealOutcome::Sealed);
				Assert::IsTrue(set.StateOf(0) == SlotState::Sealed);
				Assert::IsFalse(SlotBlocksCarried(set, 0), L"Sealed slot must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"Sealed slot must allow carried write");

				Assert::IsTrue(set.Release(0, 0));
				Assert::IsTrue(set.StateOf(0) == SlotState::Released);
				Assert::IsFalse(SlotBlocksCarried(set, 0), L"Released slot must allow carried lookup (Bug 4A)");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"Released slot must allow carried write");
				Assert::IsFalse(SlotBlocksCarried(set, uint64_t(kRing)), L"older-seq tenant (0 < 4) must not block newer seq 4");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, uint64_t(kRing)), L"older-seq tenant (0 < 4) must not block carried write for seq 4");

				// Reuse slot 0 with newer seq 4 -> w.seq != mine must not block seq 0 or seq 8 even while slot 0 is Writing seq 4.
				LaneTicket t4;
				Assert::IsTrue(set.Claim(uint64_t(kRing), Provenance::AheadLane, ~uint64_t(0), &t4) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t4));
				Assert::IsFalse(SlotBlocksCarried(set, 0), L"Writing seq 4 must not block carried lookup for older seq 0 (Bug 4A)");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"Writing seq 4 must not block carried write for older seq 0");
				Assert::IsFalse(SlotBlocksCarried(set, uint64_t(kRing) * 2u), L"Writing seq 4 must not block carried lookup for newer seq 8");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, uint64_t(kRing) * 2u), L"Writing seq 4 must not block carried write for newer seq 8");
				Assert::IsTrue(set.Publish(t4) == PublishResult::Published);
				Assert::IsFalse(SlotBlocksCarried(set, 0), L"newer-seq slot (4 > 0) must allow carried lookup for seq 0 (Bug 4A)");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 0), L"newer-seq slot (4 > 0) must allow carried write for seq 0");
				Assert::IsFalse(SlotBlocksCarried(set, uint64_t(kRing)), L"Published seq 4 itself must stay allowed");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, uint64_t(kRing)), L"Published seq 4 itself must stay allowed for write");
				Assert::IsFalse(SlotBlocksCarried(set, uint64_t(kRing) * 2u), L"older-seq tenant (4 < 8) must not block seq 8");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, uint64_t(kRing) * 2u), L"older-seq tenant (4 < 8) must not block carried write for seq 8");

				// Slot 1: Abandoned -> Rejected -> Live.
				LaneTicket t1;
				Assert::IsTrue(set.Claim(1, Provenance::AheadLane, ~uint64_t(0), &t1) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t1));
				Assert::IsTrue(set.Abandon(t1));
				Assert::IsTrue(set.StateOf(1) == SlotState::Abandoned);
				Assert::IsTrue(SlotBlocksCarried(set, 1), L"Abandoned slot must block carried lookup");
				Assert::IsTrue(SlotBlocksCarriedWrite(set, 1), L"Abandoned slot must block carried write");

				Assert::IsTrue(set.Seal(1, acceptAll).outcome == SealOutcome::NeedsLive);
				Assert::IsTrue(set.StateOf(1) == SlotState::Rejected);
				Assert::IsTrue(SlotBlocksCarried(set, 1), L"Rejected slot must block carried lookup");
				Assert::IsTrue(SlotBlocksCarriedWrite(set, 1), L"Rejected slot must block carried write");

				Assert::IsTrue(set.BeginLive(1) >= 0);
				Header liveHdr;
				Assert::IsTrue(set.CommitLive(1, liveHdr));
				Assert::IsTrue(set.StateOf(1) == SlotState::Live);
				Assert::IsFalse(SlotBlocksCarried(set, 1), L"Live slot must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 1), L"Live slot must allow carried write");

				// Slot 2: RejectedLaneOwned -> LiveLaneOwned -> ReleasedLaneOwned.
				LaneTicket t2;
				Assert::IsTrue(set.Claim(2, Provenance::AheadLane, ~uint64_t(0), &t2) == ClaimResult::Claimed);
				Assert::IsTrue(set.StartWriting(t2));
				Assert::IsTrue(set.Seal(2, acceptAll).outcome == SealOutcome::NeedsLive);
				Assert::IsTrue(set.StateOf(2) == SlotState::RejectedLaneOwned);
				Assert::IsTrue(SlotBlocksCarried(set, 2), L"RejectedLaneOwned slot must block carried lookup");
				Assert::IsTrue(SlotBlocksCarriedWrite(set, 2), L"RejectedLaneOwned slot must block carried write");

				Assert::IsTrue(set.BeginLive(2) >= 0);
				Header liveLaneHdr;
				Assert::IsTrue(set.CommitLive(2, liveLaneHdr));
				Assert::IsTrue(set.StateOf(2) == SlotState::LiveLaneOwned);
				Assert::IsFalse(SlotBlocksCarried(set, 2), L"LiveLaneOwned slot must allow carried lookup");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 2), L"LiveLaneOwned slot must allow carried write");

				Assert::IsTrue(set.Release(2, 0));
				Assert::IsTrue(set.StateOf(2) == SlotState::ReleasedLaneOwned);
				Assert::IsFalse(SlotBlocksCarried(set, 2), L"ReleasedLaneOwned slot must allow carried lookup (Bug 4A)");
				Assert::IsFalse(SlotBlocksCarriedWrite(set, 2), L"ReleasedLaneOwned slot must allow carried write");
			}

			// Part B: CarriedCpuCache::Put / Find stamp, null-indicator, handover, and erase methods.
			{
				const std::shared_ptr<Indicator> ind = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				const std::shared_ptr<Indicator> succ = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				const VpIndicator::CounterMask mask = VpIndicator::Bit(VpIndicator::kFull);
				const std::shared_ptr<const std::vector<uint8_t>> payload =
					std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{ 0x11, 0x22, 0x33, 0x44 });
				CarriedCpuCache cache;

				const VpIndicator::Stamp validStamp = ind->StampOf(10);
				Assert::IsTrue(validStamp.era != 0u && !validStamp.ancient);
				cache.Put(kP1HalfLuma, 10, payload, validStamp, mask);
				Assert::IsNotNull(cache.Find(kP1HalfLuma, 10, payload->size(), ind.get()).get(),
					L"positive control: valid non-ancient stamp with matching indicator must resolve");
				Assert::IsNull(cache.Find(kP1HalfLuma, 10, payload->size(), nullptr).get(),
					L"Find with ind == nullptr must reject entry carrying era != 0");

				VpIndicator::Stamp ancientStamp = validStamp;
				ancientStamp.ancient = true;
				cache.Put(kP1HalfLuma, 11, payload, ancientStamp, mask);
				Assert::IsNull(cache.Find(kP1HalfLuma, 11, payload->size(), ind.get()).get(),
					L"ancient stamp must be rejected with live indicator");
				Assert::IsNull(cache.Find(kP1HalfLuma, 11, payload->size(), nullptr).get(),
					L"ancient stamp must be rejected even with ind == nullptr");

				cache.Put(kP1HalfLuma, 12, payload, ind->StampOf(12), mask);
				Assert::IsNotNull(cache.Find(kP1HalfLuma, 12, payload->size(), ind.get()).get(),
					L"positive control: entry readable before HandOverTo");
				ind->HandOverTo(succ);
				Assert::IsTrue(ind->HandedOver());
				Assert::IsNull(cache.Find(kP1HalfLuma, 12, payload->size(), ind.get()).get(),
					L"HandedOver indicator must reject cached entry");

				// Fresh successor indicator for Erase / EraseProduct / EraseProductThrough checks.
				const VpIndicator::Stamp s20 = succ->StampOf(20);
				const VpIndicator::Stamp s21 = succ->StampOf(21);
				const VpIndicator::Stamp s22 = succ->StampOf(22);
				cache.Put(kP1HalfLuma, 20, payload, s20, mask);
				cache.Put(kP1HalfLuma, 21, payload, s21, mask);
				cache.Put(kP4SourceStats, 20, payload, s20, mask);
				cache.Put(kP4SourceStats, 21, payload, s21, mask);
				cache.Put(kP4SourceStats, 22, payload, s22, mask);

				cache.Erase(kP1HalfLuma, 20);
				Assert::IsNull(cache.Find(kP1HalfLuma, 20, payload->size(), succ.get()).get(),
					L"Erase must remove target (product, seq)");
				Assert::IsNotNull(cache.Find(kP1HalfLuma, 21, payload->size(), succ.get()).get(),
					L"Erase must preserve sibling seq");
				Assert::IsNotNull(cache.Find(kP4SourceStats, 20, payload->size(), succ.get()).get(),
					L"Erase must preserve sibling product");

				cache.EraseProduct(kP1HalfLuma);
				Assert::IsNull(cache.Find(kP1HalfLuma, 21, payload->size(), succ.get()).get(),
					L"EraseProduct must remove all entries for target product");
				Assert::IsNotNull(cache.Find(kP4SourceStats, 20, payload->size(), succ.get()).get(),
					L"EraseProduct must preserve other products");

				cache.EraseProductThrough(kP4SourceStats, 21);
				Assert::IsNull(cache.Find(kP4SourceStats, 20, payload->size(), succ.get()).get(),
					L"EraseProductThrough must remove seq < upToSeq");
				Assert::IsNull(cache.Find(kP4SourceStats, 21, payload->size(), succ.get()).get(),
					L"EraseProductThrough must remove seq == upToSeq");
				Assert::IsNotNull(cache.Find(kP4SourceStats, 22, payload->size(), succ.get()).get(),
					L"EraseProductThrough must preserve seq > upToSeq");
			}

			// Part C1: AnalysisLane::ClearCarried()
			{
				Rig r(16);
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
				const std::shared_ptr<LaneState> st = r.lane.State();
				Assert::IsNotNull(st.get());
				const size_t p1Bytes = st->bufs[size_t(st->IndexOf(kP1HalfLuma))]->Bytes();
				r.lane.OnSourceFrame(r.View(0));
				r.lane.OnRenderStart(0, 4000);
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"positive control: LiveFillOf populated carried cache for frame 0");
				r.lane.ClearCarried();
				Assert::IsNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"ClearCarried must empty carried cache");
			}

			// Part C2: AnalysisLane::BindIndicator(nullptr)
			{
				const std::shared_ptr<Indicator> indSp = std::make_shared<Indicator>(VpIndicator::NextEra(), 128);
				AnalysisLane lane(indSp, []() { return uint64_t(0); });
				VpLaneProducts::HalfLumaProducer p1([]() { return uint64_t(0); });
				lane.RegisterProducer(&p1);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				std::vector<uint16_t> luma(size_t(kW) * kH, 0x2000u);
				SourceFrameView sf{};
				sf.seq = 0;
				sf.luma = luma.data();
				sf.width = kW;
				sf.height = kH;
				sf.strideSamples = kW;

				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 1;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);
				const std::shared_ptr<LaneState> st = lane.State();
				Assert::IsNotNull(st.get());
				const size_t p1Bytes = st->bufs[size_t(st->IndexOf(kP1HalfLuma))]->Bytes();
				lane.OnSourceFrame(sf);
				lane.OnRenderStart(0, 4000);
				Assert::IsNotNull(lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, indSp.get()).get(),
					L"positive control: carried cache populated prior to BindIndicator(nullptr)");
				lane.BindIndicator(nullptr);
				Assert::IsNull(lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, indSp.get()).get(),
					L"BindIndicator(nullptr) must clear carried cache so old era bytes cannot resurrect");
			}

			// Part C3: AnalysisLane::OnFrameDropped(seq) (Bug 4A-preserving: erases seq and strictly < seq - h, preserves seq - h).
			{
				Rig r(16);
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
				const std::shared_ptr<LaneState> st = r.lane.State();
				Assert::IsNotNull(st.get());
				const int p1Idx = st->IndexOf(kP1HalfLuma);
				Assert::IsTrue(p1Idx >= 0);
				const size_t p1Bytes = st->bufs[size_t(p1Idx)]->Bytes();
				const uint64_t p1Lag = uint64_t(st->table->NodeAt(size_t(p1Idx)).history) + st->graph.maxSealLag;
				Assert::AreEqual(uint64_t(1), p1Lag, L"kP1HalfLuma history window h must be 1 in Rig");

				// Render and retire frames 0 and 1 so nextExpectedRetire == 2 while frames 0 and 1 remain in carried_.
				r.lane.OnSourceFrame(r.View(0));
				r.lane.OnRenderStart(0, 4000);
				r.lane.OnFrameRetired(0, 0);
				r.lane.OnSourceFrame(r.View(1));
				r.lane.OnRenderStart(1, 4000);
				r.lane.OnFrameRetired(1, 0);
				// Populate unrendered ahead frame 2 in carried_ without advancing PruneCarriedCpu past seq 0.
				r.lane.OnSourceFrame(r.View(2));
				Assert::IsTrue(r.lane.RunAheadNow(kP1HalfLuma, 2).kind == AnalysisLane::AheadRun::Ran,
					L"positive control: RunAheadNow populates unrendered frame 2 before drop");
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"positive control: frame 0 present in carried cache prior to OnFrameDropped(2)");
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 1, p1Bytes, &r.ind).get(),
					L"positive control: frame 1 present in carried cache prior to OnFrameDropped(2)");
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 2, p1Bytes, &r.ind).get(),
					L"positive control: frame 2 present in carried cache prior to OnFrameDropped(2)");

				r.lane.OnFrameDropped(2);
				Assert::IsNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 2, p1Bytes, &r.ind).get(),
					L"OnFrameDropped(2) must erase dropped frame 2 from carried cache");
				Assert::IsTrue(r.lane.ReadOf(kP1HalfLuma, 2).state == AnalysisLane::ProductRead::None,
					L"OnFrameDropped(2) must prevent stale carried resurrection for frame 2");
				Assert::IsNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"OnFrameDropped(2) must erase seq < 2 - h (frame 0) from carried cache");
				Assert::IsTrue(r.lane.ReadOf(kP1HalfLuma, 0).state == AnalysisLane::ProductRead::None,
					L"OnFrameDropped(2) must prevent stale carried resurrection for frame 0");
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 1, p1Bytes, &r.ind).get(),
					L"OnFrameDropped(2) must preserve seq - h (frame 1) in carried cache for Bug 4A");
				Assert::IsTrue(r.lane.ReadOf(kP1HalfLuma, 1).state == AnalysisLane::ProductRead::Live,
					L"frame 1 must remain readable from carried cache after OnFrameDropped(2)");
			}

			// Part C4: AnalysisLane::OnFrameRetired(seq, 0) preserves seq - h for Bug 4A; OnRenderStart prunes older frames.
			{
				Rig r(32);
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
				const std::shared_ptr<LaneState> st = r.lane.State();
				Assert::IsNotNull(st.get());
				const int p1Idx = st->IndexOf(kP1HalfLuma);
				Assert::IsTrue(p1Idx >= 0);
				const size_t p1Bytes = st->bufs[size_t(p1Idx)]->Bytes();
				const uint64_t p1Lag = uint64_t(st->table->NodeAt(size_t(p1Idx)).history) + st->graph.maxSealLag;
				for (uint64_t s = 0; s <= p1Lag; ++s) {
					r.lane.OnSourceFrame(r.View(s));
					r.lane.OnRenderStart(s, 4000);
				}
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"positive control: frame 0 still present in carried cache prior to retire");
				Assert::IsTrue(r.lane.ReadOf(kP1HalfLuma, 0).state == AnalysisLane::ProductRead::Live,
					L"positive control: frame 0 readable prior to retire");
				r.lane.OnFrameRetired(p1Lag, 0);
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"OnFrameRetired must preserve seq - h (frame 0) in carried cache for Bug 4A");
				Assert::IsTrue(r.lane.ReadOf(kP1HalfLuma, 0).state == AnalysisLane::ProductRead::Live,
					L"frame 0 must remain readable from carried cache after OnFrameRetired(p1Lag, 0)");

				// Advance past the history window via OnRenderStart: PruneCarriedCpu evicts frame 0 while retaining p1Lag.
				const uint64_t keep = (std::max)(p1Lag, uint64_t(1u));
				for (uint64_t s = p1Lag + 1u; s <= keep + 1u; ++s) {
					r.lane.OnSourceFrame(r.View(s));
					r.lane.OnRenderStart(s, 4000);
				}
				Assert::IsNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, 0, p1Bytes, &r.ind).get(),
					L"OnRenderStart past the history window must prune frame 0 from carried cache");
				Assert::IsTrue(r.lane.ReadOf(kP1HalfLuma, 0).state == AnalysisLane::ProductRead::None,
					L"pruned frame 0 must not resurrect via ReadOf");
				Assert::IsNotNull(r.lane.CarriedCpu()->Find(kP1HalfLuma, p1Lag, p1Bytes, &r.ind).get(),
					L"OnRenderStart must keep frame p1Lag inside the history window");
			}

			// Part C5: Regulator-drop on a sheddable T1 CPU product clears carried cache & blocks ReadOf / ReadAndPinOf.
			{
				class InstantCpuProducer : public ILaneProducer {
				public:
					explicit InstantCpuProducer(ProductId id) : id_(id) {}
					ProductId Product() const override { return id_; }
					bool Begin(const LaneJobContext& job) override
					{
						return job.out != nullptr && job.outBytes > 0u && job.inputData[0] != nullptr
							&& VpLaneProducts::ComputeSourceStats(job.inputData[0], Dims{ kW, kH }, job.out, job.outBytes);
					}
					ChunkResult RunChunk(const LaneJobContext&, uint32_t) override { return ChunkResult::Done; }
					uint64_t ProducerSignal() const override { return 0; }
					uint64_t ProducerCompleted() const override { return ~uint64_t(0); }
					void Cancel(const LaneJobContext&) override {}
				private:
					ProductId id_;
				};

				std::vector<ProductDecl> decls = FirstProducts().All();
				ProductDecl fill = decls[kP4SourceStats];
				fill.id = kP5MonitorTiles;
				fill.token = "p5_cpu_fill_test";
				fill.name = "cpu fill test";
				fill.tier = Tier::T1;
				fill.variants = Variants::NonIdentical;
				decls[kP5MonitorTiles] = fill;
				const Registry reg(decls);

				Indicator ind(VpIndicator::NextEra(), 128);
				std::atomic<uint64_t> clk{ 0 };
				AnalysisLane lane(&ind, [&clk]() { return clk.fetch_add(3) + 3; });
				VpLaneProducts::HalfLumaProducer p1([&clk]() { return clk.fetch_add(3) + 3; });
				VpLaneProducts::SourceStatsProducer p4(Dims{ kW, kH }, [&clk]() { return clk.fetch_add(3) + 3; });
				InstantCpuProducer p5(kP5MonitorTiles);
				lane.RegisterProducer(&p1);
				lane.RegisterProducer(&p4);
				lane.RegisterProducer(&p5);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				lane.RegisterCpuLiveCompute(kP4SourceStats,
					[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
						return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
					});
				lane.RegisterCpuLiveCompute(kP5MonitorTiles,
					[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
						return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
					});

				std::vector<ConsumerDecl> consumers;
				consumers.push_back(Consumer(1, { kP4SourceStats }, false));
				consumers.push_back(Consumer(9, { kP5MonitorTiles }, true));
				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 1;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, reg, consumers, gs, card, tier, 0, false) != 0u);
				const std::shared_ptr<LaneState> st = lane.State();
				Assert::IsNotNull(st.get());
				const size_t p5Bytes = st->bufs[size_t(st->IndexOf(kP5MonitorTiles))]->Bytes();

				std::vector<uint16_t> luma(size_t(kW) * kH, 0x3000u);
				SourceFrameView sf{};
				sf.seq = 0;
				sf.luma = luma.data();
				sf.width = kW;
				sf.height = kH;
				sf.strideSamples = kW;
				lane.OnSourceFrame(sf);
				lane.OnRenderStart(0, 4000);

				// Populate carried_ for UNSEALED frame 1 while slot 1 in SlotSet remains Empty so ReadOf / ReadAndPinOf serve from carried_.
				std::vector<uint16_t> luma1(size_t(kW) * kH, 0x3100u);
				SourceFrameView sf1 = sf;
				sf1.seq = 1;
				sf1.luma = luma1.data();
				lane.OnSourceFrame(sf1);
				Assert::IsTrue(lane.RunAheadNow(kP1HalfLuma, 1).kind == AnalysisLane::AheadRun::Ran,
					L"positive control: RunAheadNow publishes kP1HalfLuma for unsealed frame 1");
				const AnalysisLane::PinnedProductRead p1Pin = lane.ReadAndPinOf(kP1HalfLuma, 1);
				Assert::IsTrue(p1Pin.read.cpu != nullptr && p1Pin.read.cpuBytes > 0u,
					L"positive control: published kP1HalfLuma bytes readable for frame 1");
				std::vector<uint8_t> p5Out(p5Bytes, 0);
				const AnalysisLane::InputResolver p1InputOf = [&p1Pin](ProductId pid, uint64_t aseq, size_t needBytes) -> const uint8_t* {
					return (pid == kP1HalfLuma && aseq == 1u && needBytes == p1Pin.read.cpuBytes) ? p1Pin.read.cpu : nullptr;
				};
				Assert::IsTrue(lane.ComputeCpuOwnerForm(kP5MonitorTiles, 1, p5Out.data(), p5Out.size(), p1InputOf),
					L"positive control: ComputeCpuOwnerForm populates carried cache for unsealed frame 1");
				Assert::IsTrue(st->table->At(size_t(st->IndexOf(kP5MonitorTiles))).StateOf(1) == SlotState::Empty,
					L"positive control: kP5MonitorTiles slot 1 remains Empty so reads must resolve via carried cache");
				Assert::IsNotNull(lane.CarriedCpu()->Find(kP5MonitorTiles, 1, p5Bytes, &ind).get(),
					L"positive control: carried cache populated for kP5MonitorTiles frame 1 before regulator drop");
				Assert::IsTrue(lane.ReadOf(kP5MonitorTiles, 1).state == AnalysisLane::ProductRead::Live,
					L"positive control: ReadOf resolves unsealed carried kP5MonitorTiles frame 1 before regulator drop");
				Assert::IsTrue(lane.ReadAndPinOf(kP5MonitorTiles, 1).read.state == AnalysisLane::ProductRead::Live,
					L"positive control: ReadAndPinOf resolves unsealed carried kP5MonitorTiles frame 1 before regulator drop");

				for (uint64_t i = 0; i < 100u; ++i)
					lane.OnFrameTiming(1000u + i, -5.0, 1.0, true);
				Assert::IsTrue(lane.GetRegulator().StateOf(kP5MonitorTiles) == ProductState::Dropped
					&& lane.RegulatorDropped(kP5MonitorTiles), L"regulator must drop sheddable T1 CPU product");
				Assert::IsNull(lane.CarriedCpu()->Find(kP5MonitorTiles, 1, p5Bytes, &ind).get(),
					L"regulator drop must erase product from carried cache");
				Assert::IsTrue(lane.ReadOf(kP5MonitorTiles, 1).state == AnalysisLane::ProductRead::None,
					L"regulator drop must prevent carried resurrection in ReadOf");
				Assert::IsTrue(lane.ReadAndPinOf(kP5MonitorTiles, 1).read.state == AnalysisLane::ProductRead::None,
					L"regulator drop must prevent carried resurrection in ReadAndPinOf");
			}
		}

		// 2. PublishedSlotValid & ReadPublishedBytes fail closed once Indicator::HandOverTo() ran.
		BEGIN_TEST_METHOD_ATTRIBUTE(PublishedSlotValidAndReadPublishedBytesFailClosedOnHandOver)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PublishedSlotValidAndReadPublishedBytesFailClosedOnHandOver)
		{
			const std::shared_ptr<Indicator> oldInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
			const std::shared_ptr<Indicator> newInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
			std::atomic<uint64_t> clk{ 0 };
			AnalysisLane lane(oldInd, [&clk]() { return clk.fetch_add(3) + 3; });
			VpLaneProducts::HalfLumaProducer p1([&clk]() { return clk.fetch_add(3) + 3; });
			lane.RegisterProducer(&p1);
			lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});

			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			GraphSettings gs;
			gs.dims = Dims{ kW, kH };
			gs.queueDepth = 4;
			gs.laneLead = 1;
			CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);

			std::vector<uint16_t> luma(size_t(kW) * kH);
			uint32_t x = 9001u;
			for (size_t i = 0; i < luma.size(); ++i) {
				x = x * 1664525u + 1013904223u;
				luma[i] = uint16_t((x >> 12) & 0xFFFFu);
			}
			SourceFrameView sf{};
			sf.seq = 1;
			sf.luma = luma.data();
			sf.width = kW;
			sf.height = kH;
			sf.strideSamples = kW;
			lane.OnSourceFrame(sf);
			SourceFrameView sf0 = sf;
			sf0.seq = 0;
			lane.OnSourceFrame(sf0);
			for (int i = 0; i < 64; ++i)
				if (!lane.StepWorker(Backend::Cpu, 1000))
					break;

			const std::shared_ptr<LaneState> st = lane.State();
			Assert::IsNotNull(st.get());
			const int idx = st->IndexOf(kP1HalfLuma);
			Assert::IsTrue(idx >= 0);
			const SlotSet& set = st->table->At(size_t(idx));
			const CpuBuffers& bufs = *st->bufs[size_t(idx)];
			const VpIndicator::CounterMask mask = st->graph.nodes[size_t(idx)].reads;
			Assert::IsTrue((mask & VpIndicator::Bit(VpIndicator::kFull)) != 0u
				&& (mask & VpIndicator::Bit(VpIndicator::kSettingsAnalysis)) == 0u,
				L"kP1HalfLuma must read kFull and not kSettingsAnalysis");
			Assert::IsTrue(set.StateOf(0) == SlotState::Published && set.StateOf(1) == SlotState::Published,
				L"frames 0 and 1 must be Published by worker");

			std::vector<uint8_t> expected(bufs.Bytes(), 0);
			Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(sf, expected.data(), expected.size()));

			// Positive control before HandOverTo on frame 0 and frame 1.
			Assert::IsFalse(oldInd->HandedOver());
			Assert::IsTrue(PublishedSlotValid(set, 0, oldInd.get(), mask),
				L"positive control: PublishedSlotValid must return true before HandOverTo");
			Assert::IsTrue(PublishedSlotValid(set, 0, oldInd.get()),
				L"positive control: PublishedSlotValid with default readsMask sentinel must return true before HandOverTo");

			std::vector<uint8_t> dst(bufs.Bytes(), uint8_t(0xA5));
			const PublishedRead prBefore0 = ReadPublishedBytes(set, bufs, 0,
				[&dst](const uint8_t* p, size_t n) { std::copy_n(p, n, dst.data()); }, oldInd.get(), mask);
			Assert::IsTrue(prBefore0 == PublishedRead::Copied && dst == expected,
				L"positive control: ReadPublishedBytes with explicit mask must copy frame 0 before HandOverTo");

			// Default ~CounterMask(0) sentinel resolution vs explicit readsMask=0 on frame 1 (before HandOverTo):
			// 1) Advance a counter NOT in P1's reads mask -> default sentinel resolves to v.reads (not all-ones) and succeeds.
			oldInd->Advance(VpIndicator::kSettingsAnalysis, VpResync::Cause::SettingsApply, 1);
			Assert::IsTrue(PublishedSlotValid(set, 1, oldInd.get()),
				L"default sentinel must resolve to v.reads and ignore unrelated kSettingsAnalysis advance");
			std::fill(dst.begin(), dst.end(), uint8_t(0xA5));
			const PublishedRead prSentinelNonRead = ReadPublishedBytes(set, bufs, 1,
				[&dst](const uint8_t* p, size_t n) { std::copy_n(p, n, dst.data()); }, oldInd.get());
			Assert::IsTrue(prSentinelNonRead == PublishedRead::Copied && dst == expected,
				L"ReadPublishedBytes default sentinel must copy when only unrelated counter advanced");

			// 2) Advance a counter IN P1's reads mask (kFull) at seq 1 -> default sentinel rejects (proves v.reads checked, not 0),
			//    while explicit readsMask=0 still succeeds before HandOverTo (proves explicit 0 is honored, not replaced by v.reads).
			oldInd->Advance(VpIndicator::kFull, VpResync::Cause::SettingsApply, 1);
			Assert::IsFalse(PublishedSlotValid(set, 1, oldInd.get()),
				L"default sentinel must reject frame 1 once kFull (in v.reads) advances");
			const PublishedRead prSentinelReadMoved = ReadPublishedBytes(set, bufs, 1,
				[&dst](const uint8_t* p, size_t n) { std::copy_n(p, n, dst.data()); }, oldInd.get());
			Assert::IsTrue(prSentinelReadMoved == PublishedRead::Recycled,
				L"ReadPublishedBytes default sentinel must return Recycled when kFull advances");
			Assert::IsTrue(PublishedSlotValid(set, 1, oldInd.get(), 0),
				L"explicit readsMask=0 must be honored (ignoring kFull) before HandOverTo");
			std::fill(dst.begin(), dst.end(), uint8_t(0xA5));
			const PublishedRead prExplicitZeroBefore = ReadPublishedBytes(set, bufs, 1,
				[&dst](const uint8_t* p, size_t n) { std::copy_n(p, n, dst.data()); }, oldInd.get(), 0);
			Assert::IsTrue(prExplicitZeroBefore == PublishedRead::Copied && dst == expected,
				L"ReadPublishedBytes with explicit readsMask=0 must copy before HandOverTo");

			// Hand over indicator -> PublishedSlotValid and ReadPublishedBytes must fail closed for explicit mask,
			// default sentinel (on still-clean frame 0), and explicit readsMask=0 (on frame 1) without copying stale bytes.
			oldInd->HandOverTo(newInd);
			Assert::IsTrue(oldInd->HandedOver());
			Assert::IsFalse(PublishedSlotValid(set, 0, oldInd.get(), mask),
				L"PublishedSlotValid must return false after HandOverTo");
			Assert::IsFalse(PublishedSlotValid(set, 0, oldInd.get()),
				L"PublishedSlotValid with default readsMask sentinel must return false after HandOverTo");
			Assert::IsFalse(PublishedSlotValid(set, 1, oldInd.get(), 0),
				L"PublishedSlotValid with explicit readsMask=0 must return false after HandOverTo");

			const uint8_t kSentinel = 0x5Au;
			std::fill(dst.begin(), dst.end(), kSentinel);
			bool passCalled = false;
			const PublishedRead prAfter = ReadPublishedBytes(set, bufs, 0,
				[&dst, &passCalled](const uint8_t* p, size_t n) {
					passCalled = true;
					std::copy_n(p, n, dst.data());
				}, oldInd.get(), mask);
			Assert::IsTrue(prAfter == PublishedRead::Recycled,
				L"ReadPublishedBytes must return Recycled after HandOverTo");
			Assert::IsFalse(passCalled, L"ReadPublishedBytes must not invoke pass callback with stale bytes after HandOverTo");
			Assert::IsTrue(std::all_of(dst.begin(), dst.end(), [kSentinel](uint8_t b) { return b == kSentinel; }),
				L"destination buffer must remain untouched after HandOverTo");

			passCalled = false;
			const PublishedRead prAfterDefaultMask = ReadPublishedBytes(set, bufs, 0,
				[&dst, &passCalled](const uint8_t* p, size_t n) {
					passCalled = true;
					std::copy_n(p, n, dst.data());
				}, oldInd.get());
			Assert::IsTrue(prAfterDefaultMask == PublishedRead::Recycled && !passCalled,
				L"ReadPublishedBytes with default readsMask sentinel must fail closed after HandOverTo");

			passCalled = false;
			const PublishedRead prAfterExplicitZero = ReadPublishedBytes(set, bufs, 1,
				[&dst, &passCalled](const uint8_t* p, size_t n) {
					passCalled = true;
					std::copy_n(p, n, dst.data());
				}, oldInd.get(), 0);
			Assert::IsTrue(prAfterExplicitZero == PublishedRead::Recycled && !passCalled,
				L"ReadPublishedBytes with explicit readsMask=0 must fail closed after HandOverTo");
		}

		// 3. Concurrent ComputeCpuOwnerForm vs LaneRunner::PrepareJob across 240 consecutive frames
		//    (Idle, Claimed, Writing, Published + unthrottled race), reproducing LiveDj-05: exactly 1 compute/frame.
		BEGIN_TEST_METHOD_ATTRIBUTE(ComputeCpuOwnerFormAndLaneRunnerConcurrentZeroDuplicate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ComputeCpuOwnerFormAndLaneRunnerConcurrentZeroDuplicate)
		{
			constexpr uint64_t kFrames = 240u;
			constexpr uint64_t kPhasedFrames = 32u;
			constexpr uint64_t kNoSeq = ~uint64_t(0);

			std::vector<uint16_t> store(size_t(kFrames + 1u) * kW * kH);
			uint32_t rng = 0x51A7BEEFu;
			for (size_t i = 0; i < store.size(); ++i) {
				rng = rng * 1664525u + 1013904223u;
				store[i] = uint16_t((rng >> 12) & 0xFFFFu);
			}
			auto viewOf = [&store](uint64_t seq) -> SourceFrameView {
				SourceFrameView v;
				v.seq = seq;
				v.luma = store.data() + size_t(seq) * kW * kH;
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				return v;
			};

			std::array<std::atomic<uint32_t>, size_t(kFrames + 1u)> computeCounts;
			for (size_t i = 0; i < computeCounts.size(); ++i)
				computeCounts[i].store(0u, std::memory_order_relaxed);

			std::mutex syncMtx;
			std::condition_variable syncCv;
			bool stop = false;
			bool holdWorker = true;
			bool workerPaused = false;
			uint64_t inClaimedSeq = kNoSeq;
			uint64_t renderSawClaimedSeq = kNoSeq;
			uint64_t inWritingSeq = kNoSeq;
			uint64_t renderSawWritingSeq = kNoSeq;
			uint64_t renderComputedSeq = kNoSeq;
			std::atomic<uint64_t> claimedHits{ 0 };

			class CountingHalfLumaProducer : public ILaneProducer {
			public:
				CountingHalfLumaProducer(std::atomic<uint32_t>* counts, size_t countLen,
					std::mutex& mtx, std::condition_variable& cv,
					bool& stopFlag, uint64_t& writingSeq, uint64_t& sawWritingSeq, uint64_t phased)
					: counts_(counts), countLen_(countLen), mtx_(mtx), cv_(cv), stop_(stopFlag)
					, writingSeq_(writingSeq), sawWritingSeq_(sawWritingSeq), phased_(phased)
				{
				}
				ProductId Product() const override { return kP1HalfLuma; }
				bool Begin(const LaneJobContext& job) override
				{
					chunk_ = 0u;
					if (job.seq < countLen_)
						counts_[size_t(job.seq)].fetch_add(1u, std::memory_order_acq_rel);
					{
						std::lock_guard<std::mutex> lk(mtx_);
						writingSeq_ = job.seq;
					}
					cv_.notify_all();
					return job.source != nullptr && job.out != nullptr && job.outBytes > 0u;
				}
				ChunkResult RunChunk(const LaneJobContext& job, uint32_t) override
				{
					if (chunk_ == 0u) {
						if (job.seq <= phased_ && (job.seq % 4u) == 2u) {
							std::unique_lock<std::mutex> lk(mtx_);
							cv_.wait_for(lk, std::chrono::milliseconds(200), [&]() {
								return stop_ || (sawWritingSeq_ != ~uint64_t(0) && sawWritingSeq_ >= job.seq);
							});
						}
						chunk_ = 1u;
						return ChunkResult::More;
					}
					return VpLaneProducts::ComputeHalfLuma(*job.source, job.out, job.outBytes)
						? ChunkResult::Done : ChunkResult::Failed;
				}
				uint64_t ProducerSignal() const override { return 0; }
				uint64_t ProducerCompleted() const override { return ~uint64_t(0); }
				void Cancel(const LaneJobContext&) override {}
			private:
				std::atomic<uint32_t>* counts_;
				size_t countLen_;
				std::mutex& mtx_;
				std::condition_variable& cv_;
				bool& stop_;
				uint64_t& writingSeq_;
				uint64_t& sawWritingSeq_;
				uint64_t phased_;
				uint32_t chunk_ = 0u;
			};

			Indicator ind(VpIndicator::NextEra(), 512);
			std::atomic<uint64_t> clk{ 0 };
			AnalysisLane lane(&ind, [&clk]() { return clk.fetch_add(3) + 3; });
			CountingHalfLumaProducer producer(computeCounts.data(), computeCounts.size(), syncMtx, syncCv, stop, inWritingSeq, renderSawWritingSeq, kPhasedFrames);
			lane.RegisterProducer(&producer);
			lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[&](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					if (v == nullptr)
						return false;
					if (v->seq < computeCounts.size())
						computeCounts[size_t(v->seq)].fetch_add(1u, std::memory_order_acq_rel);
					{
						std::lock_guard<std::mutex> lk(syncMtx);
						renderComputedSeq = v->seq;
					}
					syncCv.notify_all();
					return VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			// Hold worker inside PrepareJob (Phase::Claimed) briefly on phased Claimed frames without risking deadlock.
			lane.SetWorkerAdopt([&](ProductId id, uint64_t seq, uint8_t*, size_t) -> bool {
				if (id == kP1HalfLuma && seq <= kPhasedFrames && (seq % 4u) == 1u) {
					std::unique_lock<std::mutex> lk(syncMtx);
					inClaimedSeq = seq;
					syncCv.notify_all();
					const bool wokeByRender = syncCv.wait_for(lk, std::chrono::milliseconds(200), [&]() {
						return stop || renderComputedSeq == seq;
					});
					if (wokeByRender && !stop && renderSawClaimedSeq == seq)
						claimedHits.fetch_add(1u, std::memory_order_relaxed);
				}
				return false;
			});

			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			GraphSettings gs;
			gs.dims = Dims{ kW, kH };
			gs.queueDepth = 4;
			gs.laneLead = 1;
			CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			TierInput tier;
			tier.framePeriodMs = 40.0;
			Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);
			const std::shared_ptr<LaneState> st = lane.State();
			Assert::IsNotNull(st.get());
			const int p1Idx = st->IndexOf(kP1HalfLuma);
			Assert::IsTrue(p1Idx >= 0);
			SlotSet& set = st->table->At(size_t(p1Idx));
			const size_t halfBytes = st->bufs[size_t(p1Idx)]->Bytes();

			// Prime frame 0 so haveRenderSeq_ is true before starting the worker thread and concurrent frames 1..kFrames.
			lane.OnSourceFrame(viewOf(0));
			lane.OnRenderStart(0, 4000);
			lane.OnFrameRetired(0, 0);

			uint64_t idleHits = 0;
			uint64_t writingHits = 0;
			uint64_t publishedHits = 0;
			{
				lane.SetWorkersRunning(true);
				std::thread worker([&]() {
					for (;;) {
						{
							std::unique_lock<std::mutex> lk(syncMtx);
							if (stop)
								break;
							if (holdWorker) {
								workerPaused = true;
								syncCv.notify_all();
								syncCv.wait(lk, [&]() { return stop || !holdWorker; });
								workerPaused = false;
								if (stop)
									break;
							}
						}
						if (!lane.StepWorker(Backend::Cpu, 1000))
							std::this_thread::yield();
					}
				});
				struct WorkerJoinGuard {
					std::mutex& mtx;
					std::condition_variable& cv;
					bool& stopFlag;
					std::thread& th;
					AnalysisLane& ln;
					~WorkerJoinGuard()
					{
						{
							std::lock_guard<std::mutex> lk(mtx);
							stopFlag = true;
						}
						cv.notify_all();
						if (th.joinable())
							th.join();
						ln.SetWorkersRunning(false);
					}
				} joinGuard{ syncMtx, syncCv, stop, worker, lane };

				std::vector<uint8_t> out(halfBytes, 0);
				std::vector<uint8_t> expected(halfBytes, 0);

				for (uint64_t s = 1; s <= kFrames; ++s) {
					const SourceFrameView sf = viewOf(s);
					Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(sf, expected.data(), expected.size()));

					if (s <= kPhasedFrames && (s % 4u) == 0u) {
						// Idle: keep worker paused outside StepWorker while ComputeCpuOwnerForm runs first.
						bool workerIdlePaused = false;
						{
							std::unique_lock<std::mutex> lk(syncMtx);
							holdWorker = true;
							workerIdlePaused = syncCv.wait_for(lk, std::chrono::milliseconds(200), [&]() { return workerPaused; });
						}
						lane.OnSourceFrame(sf);
						Assert::IsTrue(lane.ComputeCpuOwnerForm(kP1HalfLuma, s, out.data(), out.size()),
							L"Idle phase ComputeCpuOwnerForm must succeed");
						Assert::IsTrue(out == expected, L"Idle phase output must be bit-exact");
						if (workerIdlePaused)
							++idleHits;
						{
							std::lock_guard<std::mutex> lk(syncMtx);
							holdWorker = false;
						}
						syncCv.notify_all();
					} else if (s <= kPhasedFrames && (s % 4u) == 1u) {
						// Claimed: worker enters PrepareJob and pauses briefly inside workerAdopt_ (Phase::Claimed).
						{
							std::lock_guard<std::mutex> lk(syncMtx);
							holdWorker = false;
						}
						syncCv.notify_all();
						lane.OnSourceFrame(sf);
						{
							std::unique_lock<std::mutex> lk(syncMtx);
							if (syncCv.wait_for(lk, std::chrono::milliseconds(200), [&]() { return inClaimedSeq == s; }))
								renderSawClaimedSeq = s;
						}
						Assert::IsTrue(lane.ComputeCpuOwnerForm(kP1HalfLuma, s, out.data(), out.size()),
							L"Claimed phase ComputeCpuOwnerForm must succeed");
						Assert::IsTrue(out == expected, L"Claimed phase output must be bit-exact");
					} else if (s <= kPhasedFrames && (s % 4u) == 2u) {
						// Writing: wait until worker enters Begin, park worker after chunk 0 (holdWorker = true so SRWLOCK
						// barging cannot finish chunk 1 before render enters BeginOwnerFormOrTakeOver), then take over.
						{
							std::lock_guard<std::mutex> lk(syncMtx);
							holdWorker = false;
						}
						syncCv.notify_all();
						lane.OnSourceFrame(sf);
						const uint64_t assistedBefore = st->runner->Counters(kP1HalfLuma).renderAssisted.load(std::memory_order_relaxed);
						{
							std::unique_lock<std::mutex> lk(syncMtx);
							if (syncCv.wait_for(lk, std::chrono::milliseconds(200), [&]() { return inWritingSeq == s; })) {
								holdWorker = true;
								renderSawWritingSeq = s;
							}
						}
						syncCv.notify_all();
						Assert::IsTrue(lane.ComputeCpuOwnerForm(kP1HalfLuma, s, out.data(), out.size()),
							L"Writing phase ComputeCpuOwnerForm must succeed");
						if (st->runner->Counters(kP1HalfLuma).renderAssisted.load(std::memory_order_relaxed) > assistedBefore)
							++writingHits;
						{
							std::lock_guard<std::mutex> lk(syncMtx);
							holdWorker = false;
						}
						syncCv.notify_all();
						Assert::IsTrue(out == expected, L"Writing phase output must be bit-exact");
					} else if (s <= kPhasedFrames && (s % 4u) == 3u) {
						// Published: let worker publish before calling ComputeCpuOwnerForm.
						{
							std::lock_guard<std::mutex> lk(syncMtx);
							holdWorker = false;
						}
						syncCv.notify_all();
						lane.OnSourceFrame(sf);
						const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
						while (set.StateOf(s) != SlotState::Published && std::chrono::steady_clock::now() < deadline)
							std::this_thread::yield();
						if (set.StateOf(s) == SlotState::Published)
							++publishedHits;
						Assert::IsTrue(lane.ComputeCpuOwnerForm(kP1HalfLuma, s, out.data(), out.size()),
							L"Published phase ComputeCpuOwnerForm must succeed");
						Assert::IsTrue(out == expected, L"Published phase output must be bit-exact");
					} else {
						// Free-running concurrent stress across remaining frames.
						{
							std::lock_guard<std::mutex> lk(syncMtx);
							holdWorker = false;
						}
						syncCv.notify_all();
						lane.OnSourceFrame(sf);
						Assert::IsTrue(lane.ComputeCpuOwnerForm(kP1HalfLuma, s, out.data(), out.size()),
							L"Concurrent ComputeCpuOwnerForm must succeed");
						Assert::IsTrue(out == expected, L"Concurrent output must be bit-exact");
					}

					const auto pubDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
					while (!HasContent(set.StateOf(s)) && std::chrono::steady_clock::now() < pubDeadline)
						std::this_thread::yield();
					Assert::IsTrue(HasContent(set.StateOf(s)),
						L"worker must publish or adopt frame before render seals it");
					lane.OnRenderStart(s, 4000);
					lane.OnFrameRetired(s, 0);
				}
			}

			Assert::IsTrue(idleHits > 0u, L"Idle timing phase must be exercised");
			Assert::IsTrue(claimedHits.load(std::memory_order_relaxed) > 0u, L"Claimed timing phase must be exercised");
			Assert::IsTrue(writingHits > 0u, L"Writing timing phase (renderAssisted takeover) must be exercised");
			Assert::IsTrue(publishedHits > 0u, L"Published timing phase must be exercised");
			Assert::IsTrue(st->runner->Counters(kP1HalfLuma).workerAdopted.load(std::memory_order_relaxed) > 0u,
				L"workerAdopted must confirm cooperative carried adoption ran");

			Assert::AreEqual(uint32_t(1), computeCounts[0].load(std::memory_order_acquire),
				L"primed frame 0 must be computed exactly once");
			uint64_t duplicateFrames = 0u;
			uint64_t missingFrames = 0u;
			for (uint64_t s = 1; s <= kFrames; ++s) {
				const uint32_t c = computeCounts[size_t(s)].load(std::memory_order_acquire);
				if (c > 1u)
					++duplicateFrames;
				else if (c == 0u)
					++missingFrames;
			}
			Assert::AreEqual(uint64_t(0), duplicateFrames,
				L"ComputeCpuOwnerForm vs LaneRunner::PrepareJob must produce 0 duplicate computations across all 240 frames");
			Assert::AreEqual(uint64_t(0), missingFrames,
				L"every frame must be computed exactly once");
		}

		// Regression for worker-vs-live duplicate race (Windows B, C, E):
		// - Window B: worker ran Begin(seq), then a read stamp bumps before ComputeCpuOwnerForm -> must not re-run RunCpuLive.
		// - Window C: worker ran Begin(seq), then RunJob abandons on !LaneContinue -> ComputeCpuOwnerForm must not re-run RunCpuLive.
		// - Window E: ComputeCpuOwnerForm succeeds when !storedInCarried (e.g. before first render seq) -> PrepareJob must not re-run Begin(seq).
		BEGIN_TEST_METHOD_ATTRIBUTE(BeginOwnerFormOrTakeOverNeverDuplicatesAfterWorkerBeginOrUncachedOwnerForm)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BeginOwnerFormOrTakeOverNeverDuplicatesAfterWorkerBeginOrUncachedOwnerForm)
		{
			struct TwoChunkP1Producer : public ILaneProducer {
				std::atomic<uint32_t>& beginCount;
				bool firstChunkDone = false;
				explicit TwoChunkP1Producer(std::atomic<uint32_t>& c) : beginCount(c) {}
				ProductId Product() const override { return kP1HalfLuma; }
				bool Begin(const LaneJobContext&) override
				{
					beginCount.fetch_add(1u, std::memory_order_relaxed);
					firstChunkDone = false;
					return true;
				}
				ChunkResult RunChunk(const LaneJobContext& job, uint32_t) override
				{
					if (!firstChunkDone) {
						firstChunkDone = true;
						return ChunkResult::More;
					}
					if (job.source && job.out && job.outBytes > 0)
						(void)VpLaneProducts::ComputeHalfLuma(*job.source, job.out, job.outBytes);
					return ChunkResult::Done;
				}
				void Cancel(const LaneJobContext&) override { firstChunkDone = false; }
			};

			auto makeSource = [](uint64_t s, std::vector<uint16_t>& buf) {
				buf.assign(size_t(kW) * size_t(kH), uint16_t((s * 257u + 31u) & 0xFFFFu));
				SourceFrameView v;
				v.seq = s;
				v.luma = buf.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = kW;
				return v;
			};

			// Subcase 1 (Window A + negative control): worker runs Begin(1) and is Phase::Running when slot 1 is sealed,
			// so TakeOverLocked finishes RunChunk -> CompleteJobLocked gets PublishResult::Late -> must decline (0 duplicates);
			// then advancing kFull on seq 1 MUST allow fresh live recomputation (negative control).
			{
				const std::shared_ptr<Indicator> ind = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				std::atomic<uint64_t> clk{ 0 };
				std::atomic<uint32_t> runCount{ 0 };
				TwoChunkP1Producer prod(runCount);
				AnalysisLane lane(ind, [&clk]() { return clk.fetch_add(3) + 3; });
				lane.RegisterProducer(&prod);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[&runCount](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						runCount.fetch_add(1u, std::memory_order_relaxed);
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 1;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);
				const std::shared_ptr<LaneState> st = lane.State();
				const int p1Idx = st->IndexOf(kP1HalfLuma);
				const size_t halfBytes = st->bufs[size_t(p1Idx)]->Bytes();
				std::vector<uint16_t> src0, src1;
				std::vector<uint8_t> out(halfBytes, 0);
				lane.OnSourceFrame(makeSource(0, src0));
				lane.OnRenderStart(0, 4000);
				lane.OnFrameRetired(0, 0);
				runCount.store(0u, std::memory_order_relaxed);

				lane.OnSourceFrame(makeSource(1, src1));
				// Step 1: Claim + PrepareJob (runs Begin) + chunk 0 (returns More -> Phase::Running).
				Assert::IsTrue(lane.StepWorker(Backend::Cpu, 1000));
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Window A precondition: worker must have executed Begin(1) exactly once");
				// Seal slot 1 while worker is still Phase::Running so TakeOverLocked's Publish returns PublishResult::Late.
				(void)st->table->At(size_t(p1Idx)).Seal(1, [](const Header&) { return SealReason::StampMismatch; });
				const bool ok = lane.ComputeCpuOwnerForm(kP1HalfLuma, 1, out.data(), out.size());
				Assert::IsFalse(ok, L"Window A: ComputeCpuOwnerForm must decline rather than re-running after TakeOverLocked returned Late");
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Window A: total Begin + RunCpuLive executions for seq 1 under same stamp must remain 1 (0 duplicates)");
				// Negative control: advancing kFull invalidates the old stamp so ComputeCpuOwnerForm MUST recompute fresh bytes.
				ind->Advance(VpIndicator::kFull, VpResync::Cause::SettingsApply, 1u);
				const bool freshOk = lane.ComputeCpuOwnerForm(kP1HalfLuma, 1, out.data(), out.size());
				Assert::IsTrue(freshOk, L"Negative control: post-kFull ComputeCpuOwnerForm must recompute fresh bytes");
				Assert::AreEqual(uint32_t(2), runCount.load(std::memory_order_relaxed),
					L"Negative control: post-kFull recompute must run RunCpuLive once for the new stamp");
			}

			// Subcase 2 (Window C): worker runs Begin(1), slot is sealed so RunJob abandons to Idle, then ComputeCpuOwnerForm(1) arrives.
			{
				const std::shared_ptr<Indicator> ind = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				std::atomic<uint64_t> clk{ 0 };
				std::atomic<uint32_t> runCount{ 0 };
				TwoChunkP1Producer prod(runCount);
				AnalysisLane lane(ind, [&clk]() { return clk.fetch_add(3) + 3; });
				lane.RegisterProducer(&prod);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[&runCount](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						runCount.fetch_add(1u, std::memory_order_relaxed);
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 1;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);
				const std::shared_ptr<LaneState> st = lane.State();
				const int p1Idx = st->IndexOf(kP1HalfLuma);
				const size_t halfBytes = st->bufs[size_t(p1Idx)]->Bytes();
				std::vector<uint16_t> src0, src1;
				std::vector<uint8_t> out(halfBytes, 0);
				lane.OnSourceFrame(makeSource(0, src0));
				lane.OnRenderStart(0, 4000);
				lane.OnFrameRetired(0, 0);
				runCount.store(0u, std::memory_order_relaxed);

				lane.OnSourceFrame(makeSource(1, src1));
				// Worker enters Begin(1) + chunk 0 -> Phase::Running.
				Assert::IsTrue(lane.StepWorker(Backend::Cpu, 1000));
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Window C precondition: worker must have executed Begin(1) exactly once");
				// Seal slot 1 directly so LaneContinue returns false and worker abandons to Idle without publishing.
				(void)st->table->At(size_t(p1Idx)).Seal(1, [](const Header&) { return SealReason::StampMismatch; });
				Assert::IsTrue(lane.StepWorker(Backend::Cpu, 1000));
				const bool ok = lane.ComputeCpuOwnerForm(kP1HalfLuma, 1, out.data(), out.size());
				Assert::IsFalse(ok, L"Window C: ComputeCpuOwnerForm must not duplicate RunCpuLive after worker abandoned Begin(1)");
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Window C: total Begin + RunCpuLive executions for seq 1 must remain 1 (0 duplicates)");
			}

			// Subcase 3 (Window E): ComputeCpuOwnerForm(1) succeeds while uncached (!storedInCarried), then worker runs PrepareJob(1).
			{
				const std::shared_ptr<Indicator> ind = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				std::atomic<uint64_t> clk{ 0 };
				std::atomic<uint32_t> runCount{ 0 };
				TwoChunkP1Producer prod(runCount);
				AnalysisLane lane(ind, [&clk]() { return clk.fetch_add(3) + 3; });
				lane.RegisterProducer(&prod);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[&runCount](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						runCount.fetch_add(1u, std::memory_order_relaxed);
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 1;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);
				const std::shared_ptr<LaneState> st = lane.State();
				const size_t halfBytes = st->bufs[size_t(st->IndexOf(kP1HalfLuma))]->Bytes();
				std::vector<uint16_t> src1;
				std::vector<uint8_t> out(halfBytes, 0);
				// Note: OnRenderStart not yet called -> haveRenderSeq_ == false -> canCache == false -> storedInCarried == false!
				lane.OnSourceFrame(makeSource(1, src1));
				Assert::IsTrue(lane.ComputeCpuOwnerForm(kP1HalfLuma, 1, out.data(), out.size()),
					L"Window E: ComputeCpuOwnerForm(1) must succeed even when uncacheable");
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Window E precondition: ComputeCpuOwnerForm must have run once");
				// Advance worker over seq 1: must see ownerFormDoneSeqs and abandon without calling Begin(1).
				for (int step = 0; step < 6; ++step)
					(void)lane.StepWorker(Backend::Cpu, 1000);
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Window E: PrepareJob must not re-run Begin(1) after uncached ComputeCpuOwnerForm(1) succeeded");
			}

			// Subcase 4 (Track 2 mid-compute indicator handover + negative control):
			// If indicator hands over AFTER RunCpuLive succeeds (firing U*/lane:*), ComputeCpuOwnerForm must return false
			// (no stale bytes leaked) AND still record ownerFormDoneSeqs so PrepareJob abandons cleanly (0 duplicates).
			// Negative control: if RunCpuLive returns false (did not compute), PrepareJob is NOT blocked.
			{
				const std::shared_ptr<Indicator> ind = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				const std::shared_ptr<Indicator> nextInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				std::atomic<uint64_t> clk{ 0 };
				std::atomic<uint32_t> runCount{ 0 };
				TwoChunkP1Producer prod(runCount);
				AnalysisLane lane(ind, [&clk]() { return clk.fetch_add(3) + 3; });
				lane.RegisterProducer(&prod);
				bool triggerHandover = false;
				bool failLive = false;
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[&](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						if (failLive)
							return false;
						runCount.fetch_add(1u, std::memory_order_relaxed);
						const bool computed = (v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n));
						if (computed && triggerHandover)
							(void)ind->HandOverTo(nextInd);
						return computed;
					});
				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 1;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP1HalfLuma }) }, gs, card, tier, 0, false) != 0u);
				const std::shared_ptr<LaneState> st = lane.State();
				const size_t halfBytes = st->bufs[size_t(st->IndexOf(kP1HalfLuma))]->Bytes();
				std::vector<uint16_t> src0, src1, src2;
				std::vector<uint8_t> out(halfBytes, 0);
				lane.OnSourceFrame(makeSource(0, src0));
				lane.OnRenderStart(0, 4000);
				lane.OnFrameRetired(0, 0);
				runCount.store(0u, std::memory_order_relaxed);

				// Negative control: RunCpuLive returns false on seq 1 -> ownerFormDoneSeqs NOT recorded -> worker CAN run Begin(1).
				failLive = true;
				lane.OnSourceFrame(makeSource(1, src1));
				Assert::IsFalse(lane.ComputeCpuOwnerForm(kP1HalfLuma, 1, out.data(), out.size()),
					L"Negative control: failed RunCpuLive returns false");
				Assert::AreEqual(uint32_t(0), runCount.load(std::memory_order_relaxed));
				Assert::IsTrue(lane.StepWorker(Backend::Cpu, 1000));
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Negative control: worker must still run Begin(1) when RunCpuLive failed without computing");
				while (lane.StepWorker(Backend::Cpu, 1000)) {}

				// Track 2 fix proof: RunCpuLive succeeds on seq 2, then ind hands over mid-compute -> ComputeCpuOwnerForm
				// returns false (no stale bytes) AND records ownerFormDoneSeqs so PrepareJob never re-runs Begin(2).
				failLive = false;
				triggerHandover = true;
				runCount.store(0u, std::memory_order_relaxed);
				lane.OnSourceFrame(makeSource(2, src2));
				Assert::IsFalse(lane.ComputeCpuOwnerForm(kP1HalfLuma, 2, out.data(), out.size()),
					L"Track 2: ComputeCpuOwnerForm must return false when indicator hands over mid-compute");
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Track 2 precondition: RunCpuLive executed once on seq 2 before handover");
				for (int step = 0; step < 6; ++step)
					(void)lane.StepWorker(Backend::Cpu, 1000);
				Assert::AreEqual(uint32_t(1), runCount.load(std::memory_order_relaxed),
					L"Track 2: PrepareJob must not re-run Begin(2) after mid-compute handover");
			}
		}

		// 4. RunAheadNow declines on HandedOver indicator; LiveFillOf rejects & erases stale carried_ entry
		//    on AncestorGone / missing != 0 / StampMismatch.
		BEGIN_TEST_METHOD_ATTRIBUTE(RunAheadNowGuardsHandedOverAndLiveFillInvalidatesPreSealCacheOnMissingInput)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RunAheadNowGuardsHandedOverAndLiveFillInvalidatesPreSealCacheOnMissingInput)
		{
			// Part A: RunAheadNow must decline with "awaiting discontinuity graph rebuild" once indicator is HandedOver.
			{
				const std::shared_ptr<Indicator> oldInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				const std::shared_ptr<Indicator> newInd = std::make_shared<Indicator>(VpIndicator::NextEra(), 64);
				std::atomic<uint64_t> clk{ 0 };
				AnalysisLane lane(oldInd, [&clk]() { return clk.fetch_add(3) + 3; });
				VpLaneProducts::HalfLumaProducer p1([&clk]() { return clk.fetch_add(3) + 3; });
				VpLaneProducts::SourceStatsProducer p4(Dims{ kW, kH }, [&clk]() { return clk.fetch_add(3) + 3; });
				lane.RegisterProducer(&p1);
				lane.RegisterProducer(&p4);
				lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
					});
				lane.RegisterCpuLiveCompute(kP4SourceStats,
					[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
						return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
					});
				// Default deferAheadOnDiscontinuity_ == false exercises the unconditional RunAheadNowAt HandedOver() guard.
				Assert::IsFalse(lane.DeferAheadOnDiscontinuity(),
					L"default deferAheadOnDiscontinuity must be false to test unconditional HandedOver guard");

				LaneSettings ls;
				ls.mode = LaneSettings::Mode::On;
				GraphSettings gs;
				gs.dims = Dims{ kW, kH };
				gs.queueDepth = 4;
				gs.laneLead = 2;
				CardProfile card;
				card.vramBudgetBytes = 1ull << 30;
				card.systemRamFreeBytes = 1ull << 30;
				TierInput tier;
				tier.framePeriodMs = 40.0;
				Assert::IsTrue(lane.Configure(ls, FirstProducts(), { Consumer(1, { kP4SourceStats }) }, gs, card, tier, 0, false) != 0u);

				std::vector<uint16_t> luma(size_t(kW) * kH, 0x2400u);
				for (uint64_t s = 0; s < 3u; ++s) {
					SourceFrameView sf{};
					sf.seq = s;
					sf.luma = luma.data();
					sf.width = kW;
					sf.height = kH;
					sf.strideSamples = kW;
					lane.OnSourceFrame(sf);
				}
				lane.OnRenderStart(0, 4000);
				Assert::IsTrue(lane.RunAheadNow(kP1HalfLuma, 1).kind == AnalysisLane::AheadRun::Ran,
					L"positive control: RunAheadNow succeeds before HandOverTo");

				oldInd->HandOverTo(newInd);
				Assert::IsTrue(oldInd->HandedOver());
				const AnalysisLane::AheadRunResult declined = lane.RunAheadNow(kP1HalfLuma, 2);
				Assert::IsTrue(declined.kind == AnalysisLane::AheadRun::Declined,
					L"RunAheadNow must decline when indicator is HandedOver");
				Assert::IsFalse(declined.ownerMayFill,
					L"RunAheadNow HandedOver decline must forbid owner-fill fallback");
				Assert::IsTrue(Has(declined.why, "awaiting discontinuity graph rebuild"),
					L"RunAheadNow HandedOver decline must name discontinuity graph rebuild");
			}

			// Part B: LiveFillOf must never resurrect stale pre-seal carried_ entry and must erase it on AncestorGone / missing != 0 / StampMismatch.
			{
				Rig r(16);
				r.consumers.clear();
				r.consumers.push_back(Consumer(1, { kP4SourceStats }, false));
				r.gs.laneLead = 2;
				r.Register();
				bool failP4Live = false;
				constexpr uint8_t kFullTag = 0x55u;
				constexpr uint8_t kMissingTag = 0xAAu;
				constexpr uint8_t kLiveP1Tag = 0x77u;
				constexpr uint8_t kReplacedP4Tag = 0x33u;
				r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
					[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
						if (v == nullptr || n == 0u)
							return false;
						std::fill_n(dst, n, uint8_t(0x11u));
						return true;
					});
				r.lane.RegisterCpuLiveCompute(kP4SourceStats,
					[&failP4Live, kFullTag, kMissingTag, kLiveP1Tag, kReplacedP4Tag](const Node&, const SourceFrameView*,
						const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
						if (failP4Live || n == 0u)
							return false;
						const uint8_t tag = (in[0] == nullptr)
							? kMissingTag
							: (in[0][0] == kLiveP1Tag ? kReplacedP4Tag : kFullTag);
						std::fill_n(dst, n, tag);
						return true;
					});
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
				const std::shared_ptr<LaneState> st = r.lane.State();
				Assert::IsNotNull(st.get());
				const int p1Idx = st->IndexOf(kP1HalfLuma);
				const int p4Idx = st->IndexOf(kP4SourceStats);
				Assert::IsTrue(p1Idx >= 0 && p4Idx >= 0);
				SlotSet& p1Set = st->table->At(size_t(p1Idx));
				const size_t p1Bytes = st->bufs[size_t(p1Idx)]->Bytes();
				const size_t p4Bytes = st->bufs[size_t(p4Idx)]->Bytes();

				for (uint64_t s = 0; s < 4u; ++s)
					r.lane.OnSourceFrame(r.View(s));
				r.lane.OnRenderStart(0, 4000);
				r.lane.OnFrameRetired(0, 0);

				// Frame 1: pre-seal RunAheadNow caches kFullTag in carried_ under unchanged Indicator stamp;
				// discarding P1(1) yields SealReason::AncestorGone + missing != 0 at seal time.
				Assert::IsTrue(r.lane.RunAheadNow(kP4SourceStats, 1).kind == AnalysisLane::AheadRun::Ran,
					L"positive control: RunAheadNow populated P4(1)");
				const std::shared_ptr<const std::vector<uint8_t>> pre1 = r.lane.CarriedCpu()->Find(kP4SourceStats, 1, p4Bytes, &r.ind);
				Assert::IsTrue(pre1 && (*pre1)[0] == kFullTag,
					L"positive control: pre-seal carried cache holds kFullTag for P4(1)");
				Assert::IsTrue(p1Set.Discard(1), L"discard P1(1) to trigger AncestorGone + missing != 0");

				const std::vector<ProductFrameResult> res1 = r.lane.OnRenderStart(1, 4000);
				const ProductFrameResult& p4r1 = Rig::Res(res1, kP4SourceStats);
				Assert::IsTrue(p4r1.seal.reason == SealReason::AncestorGone,
					L"discarded P1(1) must reject P4(1) seal with AncestorGone");
				Assert::IsTrue(p4r1.missingInputs != 0u && p4r1.liveFilled,
					L"P4(1) must live-fill in missing-input form");
				const AnalysisLane::ProductRead read1 = r.lane.ReadOf(kP4SourceStats, 1);
				Assert::IsTrue(read1.cpu != nullptr && read1.cpu[0] == kMissingTag,
					L"LiveFillOf must compute missing-input form rather than resurrecting carried kFullTag");
				Assert::IsNull(r.lane.CarriedCpu()->Find(kP4SourceStats, 1, p4Bytes, &r.ind).get(),
					L"LiveFillOf must erase stale pre-seal carried_ entry when missing != 0 (even with unchanged Indicator stamp)");
				r.lane.OnFrameRetired(1, 0);

				// Frame 2: AncestorReplaced with missing == 0 and unchanged Indicator stamp must recompute P4 from new live P1 bytes.
				failP4Live = false;
				Assert::IsTrue(r.lane.RunAheadNow(kP4SourceStats, 2).kind == AnalysisLane::AheadRun::Ran,
					L"positive control: RunAheadNow populated P4(2)");
				const std::shared_ptr<const std::vector<uint8_t>> pre2 = r.lane.CarriedCpu()->Find(kP4SourceStats, 2, p4Bytes, &r.ind);
				Assert::IsTrue(pre2 && (*pre2)[0] == kFullTag,
					L"positive control: pre-seal carried cache holds kFullTag for P4(2)");
				const VpIndicator::Stamp stampBefore2 = r.ind.StampOf(2);
				Assert::IsTrue(p1Set.Seal(2, [](const Header&) { return SealReason::StampMismatch; }).outcome == SealOutcome::NeedsLive,
					L"reject published P1(2) so it can be replaced by live-filled bytes");
				const int p1Live2 = p1Set.BeginLive(2);
				Assert::IsTrue(p1Live2 >= 0, L"acquire live buffer for P1(2)");
				std::fill_n(st->bufs[size_t(p1Idx)]->Live(size_t(p1Live2)), p1Bytes, kLiveP1Tag);
				Header p1LiveHdr2;
				p1LiveHdr2.reads = st->graph.nodes[size_t(p1Idx)].reads;
				p1LiveHdr2.honoured = stampBefore2;
				p1LiveHdr2.prov = Provenance::LiveRender;
				Assert::IsTrue(p1Set.CommitLive(2, p1LiveHdr2), L"commit live-filled P1(2) with kLiveP1Tag");
				Assert::IsTrue(VpIndicator::SameFor(stampBefore2, r.ind.StampOf(2), st->graph.nodes[size_t(p4Idx)].reads),
					L"Indicator stamp must remain unchanged for AncestorReplaced subcase");

				const std::vector<ProductFrameResult> res2 = r.lane.OnRenderStart(2, 4000);
				const ProductFrameResult& p4r2 = Rig::Res(res2, kP4SourceStats);
				Assert::IsTrue(p4r2.seal.reason == SealReason::AncestorReplaced,
					L"replaced P1(2) cgen must reject P4(2) seal with AncestorReplaced");
				Assert::IsTrue(p4r2.missingInputs == 0u && p4r2.liveFilled,
					L"P4(2) must live-fill with missing == 0 from replaced P1(2)");
				const AnalysisLane::ProductRead read2 = r.lane.ReadOf(kP4SourceStats, 2);
				Assert::IsTrue(read2.cpu != nullptr && read2.cpu[0] == kReplacedP4Tag,
					L"LiveFillOf must recompute P4(2) from kLiveP1Tag rather than resurrecting carried kFullTag");
				const std::shared_ptr<const std::vector<uint8_t>> post2 = r.lane.CarriedCpu()->Find(kP4SourceStats, 2, p4Bytes, &r.ind);
				Assert::IsTrue(post2 && (*post2)[0] == kReplacedP4Tag,
					L"carried cache must hold recomputed kReplacedP4Tag rather than stale kFullTag after AncestorReplaced");
				r.lane.OnFrameRetired(2, 0);

				// Frame 3: StampMismatch (Invalid) with live fill failing must neither resurrect nor leave stale carried_ entry.
				Assert::IsTrue(r.lane.RunAheadNow(kP4SourceStats, 3).kind == AnalysisLane::AheadRun::Ran,
					L"positive control: RunAheadNow populated P4(3)");
				const std::shared_ptr<const std::vector<uint8_t>> pre3 = r.lane.CarriedCpu()->Find(kP4SourceStats, 3, p4Bytes, &r.ind);
				Assert::IsTrue(pre3 && (*pre3)[0] == kFullTag,
					L"positive control: pre-seal carried cache holds kFullTag for P4(3)");
				r.ind.Advance(VpIndicator::kSettingsAnalysis, VpResync::Cause::SettingsApply, 3);
				failP4Live = true;

				const std::vector<ProductFrameResult> res3 = r.lane.OnRenderStart(3, 4000);
				const ProductFrameResult& p4r3 = Rig::Res(res3, kP4SourceStats);
				Assert::IsTrue(p4r3.seal.reason == SealReason::StampMismatch,
					L"settings advance must reject P4(3) seal with StampMismatch");
				Assert::IsFalse(p4r3.liveFilled);
				Assert::IsNull(r.lane.CarriedCpu()->Find(kP4SourceStats, 3, p4Bytes, &r.ind).get(),
					L"stale carried_ entry must not survive StampMismatch");
				Assert::IsTrue(r.lane.ReadOf(kP4SourceStats, 3).state == AnalysisLane::ProductRead::None,
					L"ReadOf must return None rather than resurrecting stale carried_ entry on StampMismatch");
				r.lane.OnFrameRetired(3, 0);
			}
		}

		// 5. Settings/axis rebuilds (kRebuildSettings / kRebuildAxis) under discontinuity deferral carry unaffected P1/P4
		//    slots while rejecting moved-counter slots, and RunAheadNow declines stale published / stale input slots with ownerMayFill == false.
		BEGIN_TEST_METHOD_ATTRIBUTE(SettingsRebuildCarriesUnaffectedCpuProductsAndStalePublishedForbidsOwnerFill)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SettingsRebuildCarriesUnaffectedCpuProductsAndStalePublishedForbidsOwnerFill)
		{
			std::atomic<uint32_t> p1LiveCalls{ 0 };
			std::atomic<uint32_t> p4LiveCalls{ 0 };
			Rig r;
			// Include a rebasedPlane == true consumer (kP6EntranceAhead) so kRebaseH triggers exact kRebuildAxis.
			r.consumers.push_back(Consumer(2, { kP6EntranceAhead }));
			r.Register();   // register Rig defaults FIRST so our counting lambdas below are not overwritten
			r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[&](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					p1LiveCalls.fetch_add(1u, std::memory_order_relaxed);
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			r.lane.RegisterCpuLiveCompute(kP4SourceStats,
				[&](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					p4LiveCalls.fetch_add(1u, std::memory_order_relaxed);
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});
			r.lane.SetDeferAheadOnDiscontinuity(true);
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
			const std::shared_ptr<LaneState> stInit = r.lane.State();
			Assert::IsNotNull(stInit.get());
			Assert::IsTrue(stInit->graph.hasRebasedPlane,
				L"graph must have hasRebasedPlane == true so kRebaseH triggers kRebuildAxis");

			for (uint64_t s = 0; s < 4u; ++s)
				r.lane.OnSourceFrame(r.View(s));
			// Publish ahead frames 0, 1, 2 via worker (0 live calls).
			for (int i = 0; i < 64; ++i)
				if (!r.lane.StepWorker(Backend::Cpu, 1000))
					break;
			r.lane.OnRenderStart(0, 4000);
			const std::vector<uint8_t> expectedP40 = r.Bytes(kP4SourceStats, 0);
			Assert::IsFalse(expectedP40.empty(), L"frame 0 P4 bytes must be present before rebuild");
			const uint32_t p1Before = p1LiveCalls.load(std::memory_order_relaxed);
			const uint32_t p4Before = p4LiveCalls.load(std::memory_order_relaxed);

			// 1) Pure kRebuildSettings (kSettingsMotion, read by neither P1 nor P4) at fromSeq = 1 with matching Rig params & workerSkipBefore = 0.
			r.ind.Advance(VpIndicator::kSettingsMotion, VpResync::Cause::SettingsApply, 1);
			const uint32_t settingsReasons = r.lane.Configure(
				r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildSettings), settingsReasons,
				L"isolated kSettingsMotion advance must trigger exact kRebuildSettings");

			const std::shared_ptr<LaneState> st1 = r.lane.State();
			Assert::IsNotNull(st1.get());
			const int p1Idx = st1->IndexOf(kP1HalfLuma);
			const int p4Idx = st1->IndexOf(kP4SourceStats);
			Assert::IsTrue(p1Idx >= 0 && p4Idx >= 0);
			Assert::IsTrue(r.lane.ReadOf(kP4SourceStats, 0).state == AnalysisLane::ProductRead::Live,
				L"unaffected P4(0) (< fromSeq) must survive kRebuildSettings via carried_");
			Assert::IsTrue(st1->table->At(size_t(p1Idx)).StateOf(1) == SlotState::Published,
				L"unaffected P1(1) (>= fromSeq) must carry into new table across kRebuildSettings");
			Assert::IsTrue(st1->table->At(size_t(p4Idx)).StateOf(1) == SlotState::Published,
				L"unaffected P4(1) (>= fromSeq) must carry into new table across kRebuildSettings");
			std::vector<uint8_t> p4Out(expectedP40.size(), 0);
			Assert::IsTrue(r.lane.ComputeCpuOwnerForm(kP4SourceStats, 0, p4Out.data(), p4Out.size()),
				L"ComputeCpuOwnerForm(P4, 0) must reuse carried bytes after kRebuildSettings");
			Assert::IsTrue(p4Out == expectedP40, L"carried P4(0) bytes must match pre-rebuild reference");
			Assert::AreEqual(p1Before, p1LiveCalls.load(std::memory_order_relaxed), L"P1 must not recompute across unrelated kRebuildSettings");
			Assert::AreEqual(p4Before, p4LiveCalls.load(std::memory_order_relaxed), L"P4 must not recompute across unrelated kRebuildSettings");

			// 2) Pure kRebuildAxis (kRebaseH, read by neither P1 nor P4) at fromSeq = 1 must also carry P1(1) and P4(1).
			r.ind.Advance(VpIndicator::kRebaseH, VpResync::Cause::SettingsApply, 1);
			const uint32_t axisReasons = r.lane.Configure(
				r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildAxis), axisReasons,
				L"isolated kRebaseH advance must trigger exact kRebuildAxis");
			const std::shared_ptr<LaneState> stAxis = r.lane.State();
			Assert::IsNotNull(stAxis.get());
			const int p1AxisIdx = stAxis->IndexOf(kP1HalfLuma);
			const int p4AxisIdx = stAxis->IndexOf(kP4SourceStats);
			Assert::IsTrue(p1AxisIdx >= 0 && p4AxisIdx >= 0);
			Assert::IsTrue(stAxis->table->At(size_t(p1AxisIdx)).StateOf(1) == SlotState::Published,
				L"unaffected P1(1) must carry across kRebuildAxis");
			Assert::IsTrue(stAxis->table->At(size_t(p4AxisIdx)).StateOf(1) == SlotState::Published,
				L"unaffected P4(1) must carry across kRebuildAxis");

			// 3) Negative controls for RunAheadNowAt stale Published AND stale pinned input:
			//    temporarily disable discontinuity deferral so kFull (which also moves kRebaseH/kRebaseV in
			//    stAxis->discontinuityMask) does not short-circuit at the discontinuity gate; then
			//    P1(1) is Published stale (inputCount == 0, hits stale-published check directly), while
			//    P4(2) is Released (after Discard(2)) with stale Published P1(2) input (hits stale-input check directly).
			Assert::IsTrue(stAxis->table->At(size_t(p1AxisIdx)).StateOf(2) == SlotState::Published
				|| r.lane.RunAheadNow(kP1HalfLuma, 2).kind == AnalysisLane::AheadRun::Ran,
				L"ensure P1(2) is Published before kFull advance");
			Assert::IsTrue(stAxis->table->At(size_t(p4AxisIdx)).Discard(2),
				L"Discard(2) must transition P4(2) to Released");
			r.lane.SetDeferAheadOnDiscontinuity(false);
			r.ind.Advance(VpIndicator::kFull, VpResync::Cause::SettingsApply, 1);

			const AnalysisLane::AheadRunResult stalePub = r.lane.RunAheadNow(kP1HalfLuma, 1);
			Assert::IsTrue(stalePub.kind == AnalysisLane::AheadRun::Declined && !stalePub.ownerMayFill
				&& Has(stalePub.why, "published slot stamp is stale"),
				L"stale Published P1(1) must decline with ownerMayFill == false and exact reason");

			const AnalysisLane::AheadRunResult staleIn = r.lane.RunAheadNow(kP4SourceStats, 2);
			Assert::IsTrue(staleIn.kind == AnalysisLane::AheadRun::Declined && !staleIn.ownerMayFill
				&& Has(staleIn.why, "an input stamp is stale"),
				L"stale pinned P1(2) input must decline P4(2) with ownerMayFill == false and exact reason");
			r.lane.SetDeferAheadOnDiscontinuity(true);

			// 4) Negative control for kRebuildSettings rejection + p4LiveCalls liveness proof:
			//    rebuild after kFull (cleanly seeds), publish P1(1)+P4(1), then advance kSettingsAnalysis (read by P4, NOT P1).
			Assert::IsTrue(r.lane.Configure(
				r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0) != 0u);
			Assert::IsTrue(r.lane.RunAheadNow(kP4SourceStats, 1).kind == AnalysisLane::AheadRun::Ran,
				L"publish fresh P1(1)+P4(1) before kSettingsAnalysis advance");
			r.ind.Advance(VpIndicator::kSettingsAnalysis, VpResync::Cause::SettingsApply, 1);
			const uint32_t analysisReasons = r.lane.Configure(
				r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildSettings), analysisReasons,
				L"kSettingsAnalysis advance must trigger exact kRebuildSettings");
			const std::shared_ptr<LaneState> st2 = r.lane.State();
			Assert::IsNotNull(st2.get());
			const int p1St2Idx = st2->IndexOf(kP1HalfLuma);
			const int p4St2Idx = st2->IndexOf(kP4SourceStats);
			Assert::IsTrue(p1St2Idx >= 0 && p4St2Idx >= 0);
			Assert::IsTrue(st2->table->At(size_t(p1St2Idx)).StateOf(1) == SlotState::Published,
				L"P1(1) does not read kSettingsAnalysis and must still carry");
			Assert::IsTrue(st2->table->At(size_t(p4St2Idx)).StateOf(1) == SlotState::Empty,
				L"negative control: stale P4(1) must be rejected on kRebuildSettings carry");
			// Render frame 1: P4(1) is Empty so OnRenderStart must invoke our counting live compute (proving p4LiveCalls is live).
			const uint32_t p4BeforeLive = p4LiveCalls.load(std::memory_order_relaxed);
			r.lane.OnRenderStart(1, 4000);
			Assert::IsTrue(p4LiveCalls.load(std::memory_order_relaxed) == p4BeforeLive + 1u,
				L"live-counter liveness proof: uncarried P4(1) must invoke counting live compute exactly once");

			// 5) Negative control for deferAheadOnDiscontinuity == false + p1LiveCalls liveness proof:
			//    when deferral is off, kRebuildSettings must NOT carry P1(2), and OnRenderStart(2) must invoke p1LiveCalls once.
			Assert::IsTrue(r.lane.RunAheadNow(kP1HalfLuma, 2).kind == AnalysisLane::AheadRun::Ran,
				L"publish P1(2) before testing deferAheadOnDiscontinuity == false");
			r.lane.SetDeferAheadOnDiscontinuity(false);
			r.ind.Advance(VpIndicator::kSettingsMotion, VpResync::Cause::SettingsApply, 2);
			const uint32_t noDeferReasons = r.lane.Configure(
				r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 2, false, 0);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildSettings), noDeferReasons,
				L"kSettingsMotion advance with deferral off must trigger exact kRebuildSettings");
			const std::shared_ptr<LaneState> st3 = r.lane.State();
			Assert::IsNotNull(st3.get());
			const int p1St3Idx = st3->IndexOf(kP1HalfLuma);
			Assert::IsTrue(p1St3Idx >= 0);
			Assert::IsTrue(st3->table->At(size_t(p1St3Idx)).StateOf(2) == SlotState::Empty,
				L"negative control: kRebuildSettings must not carry P1(2) when deferAheadOnDiscontinuity is false");
			const uint32_t p1BeforeLive = p1LiveCalls.load(std::memory_order_relaxed);
			r.lane.OnRenderStart(2, 4000);
			Assert::IsTrue(p1LiveCalls.load(std::memory_order_relaxed) == p1BeforeLive + 1u,
				L"live-counter liveness proof: uncarried P1(2) must invoke counting P1 live compute exactly once");
		}

		// 6. Stale-epoch Entry::Filling in SkeletonMemo does not bypass off-thread LanePending/FrameReleased,
		//    and SkeletonAcquireLane copyPublished serves SlotState::Live and closes the Writing->Published TOCTOU.
		BEGIN_TEST_METHOD_ATTRIBUTE(StaleEpochFillingHonoursLanePendingAndCopyPublishedServesLiveSlot)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(StaleEpochFillingHonoursLanePendingAndCopyPublishedServesLiveSlot)
		{
			// Part A: Off-thread Acquire with a stale-epoch Entry::Filling in memo_ must return LanePending / FrameReleased (not WrongThread / G3).
			{
				std::mutex mtx;
				std::condition_variable cv;
				bool entered = false;
				bool releaseFill = false;
				std::atomic<int> fillCalls{ 0 };
				std::atomic<bool> fillExited{ false };
				std::atomic<LaneSlotSource::State> laneState{ LaneSlotSource::State::Absent };
				SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());

				LaneSlotSource src;
				src.token = &memo;
				src.copyPublished = [&](ProductId, uint64_t, std::vector<uint8_t>*) {
					return laneState.load(std::memory_order_acquire);
				};
				OwnerFill ow;
				ow.renderThreadOnly = false;
				ow.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					const int callNum = fillCalls.fetch_add(1, std::memory_order_acq_rel) + 1;
					if (callNum == 1) {
						{
							std::lock_guard<std::mutex> lk(mtx);
							entered = true;
						}
						cv.notify_all();
						{
							std::unique_lock<std::mutex> lk(mtx);
							cv.wait_for(lk, std::chrono::seconds(2), [&]() { return releaseFill; });
						}
						fillExited.store(true, std::memory_order_release);
					}
					out.bytes.assign(4, uint8_t(0x42));
					return true;
				};
				std::map<std::pair<ProductId, AcquireForm>, OwnerFill> fills;
				fills[std::make_pair(kP4SourceStats, AcquireForm::Cpu)] = ow;
				memo.BindLane(std::move(src), std::move(fills));

				std::thread filler([&]() {
					(void)memo.Acquire(kP4SourceStats, 10, AcquireForm::Cpu);
				});
				struct Joiner {
					std::mutex& m;
					std::condition_variable& c;
					bool& rel;
					std::thread& t;
					~Joiner() {
						{ std::lock_guard<std::mutex> lk(m); rel = true; }
						c.notify_all();
						if (t.joinable()) t.join();
					}
				} joiner{ mtx, cv, releaseFill, filler };

				{
					std::unique_lock<std::mutex> lk(mtx);
					Assert::IsTrue(cv.wait_for(lk, std::chrono::seconds(2), [&]() { return entered; }),
						L"epoch-0 fill must enter before BumpEpoch");
				}
				memo.BumpEpoch(SkeletonMemo::InvalidateCause::Gap);

				// 1) LaneSlotSource::Pending -> off-thread Acquire must return LanePending while epoch-0 Entry::Filling is still active.
				laneState.store(LaneSlotSource::State::Pending, std::memory_order_release);
				AcquireResult pendingRes;
				std::thread pendingReader([&]() {
					pendingRes = memo.Acquire(kP4SourceStats, 10, AcquireForm::Cpu);
				});
				pendingReader.join();
				Assert::IsFalse(pendingRes.Ok(), L"off-thread Acquire must fail closed when lane is Pending");
				Assert::IsTrue(pendingRes.cause == AcquireCause::LanePending,
					L"stale-epoch Filling must not bypass LanePending into cv_.wait / G3");

				// 2) LaneSlotSource::Released -> off-thread Acquire must return FrameReleased while epoch-0 Entry::Filling is still active.
				laneState.store(LaneSlotSource::State::Released, std::memory_order_release);
				AcquireResult releasedRes;
				std::thread releasedReader([&]() {
					releasedRes = memo.Acquire(kP4SourceStats, 10, AcquireForm::Cpu);
				});
				releasedReader.join();
				Assert::IsFalse(releasedRes.Ok(), L"off-thread Acquire must fail closed when lane is Released");
				Assert::IsTrue(releasedRes.cause == AcquireCause::FrameReleased,
					L"stale-epoch Filling must not bypass FrameReleased into cv_.wait / G3");

				Assert::IsFalse(fillExited.load(std::memory_order_acquire),
					L"epoch-0 Entry::Filling must still be blocked when both off-thread reads complete");
				Assert::AreEqual(1, fillCalls.load(std::memory_order_acquire),
					L"no second owner fill may run while lane is Pending/Released");
			}

			// Part B: BindLaneToMemo copyPublished serves SlotState::Live AND closes the concurrent Writing->Published TOCTOU.
			{
				Rig r;
				Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
				SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());
				BindLaneToMemo(r.lane, memo, LaneGpuHandleOf(), LaneLeaseOf(), r.consumers);
				struct UnbindGuard {
					AnalysisLane& lane;
					SkeletonMemo& m;
					~UnbindGuard() { UnbindLaneFromMemo(lane, m); }
				} unbind{ r.lane, memo };

				// B1) Synchronous SlotState::Live read after ClearCarried().
				r.lane.OnSourceFrame(r.View(0));
				r.lane.OnRenderStart(0, 4000);
				const std::shared_ptr<LaneState> st = r.lane.State();
				Assert::IsNotNull(st.get());
				const int p1Idx = st->IndexOf(kP1HalfLuma);
				Assert::IsTrue(p1Idx >= 0);
				SlotSet& p1Set = st->table->At(size_t(p1Idx));
				Assert::IsTrue(p1Set.StateOf(0) == SlotState::Live,
					L"frame 0 P1 must be in SlotState::Live");
				r.lane.ClearCarried();
				AcquireResult liveRes;
				std::thread liveReader([&]() {
					liveRes = memo.Acquire(kP1HalfLuma, 0, AcquireForm::Cpu);
				});
				liveReader.join();
				Assert::IsTrue(liveRes.Ok() && liveRes.source == AcquireSource::LaneSlot,
					L"off-thread Acquire must read SlotState::Live from lane slot (not FrameReleased)");
				Assert::IsTrue(liveRes.cpuBytes == r.ExpectedHalf(0).size()
					&& std::memcmp(liveRes.cpu, r.ExpectedHalf(0).data(), liveRes.cpuBytes) == 0,
					L"off-thread Live slot bytes must match expected P1");
				Assert::IsTrue(p1Set.Release(0, 0), L"release frame 0 Live slot before TOCTOU stress loop");

				// B2) Concurrent Writing->Published TOCTOU stress over 512 frames with phase-swept Publish delay:
				//     while the slot transitions Writing -> Published, off-thread copyPublished must NEVER return
				//     WrongThread (Absent) or FrameReleased — only LanePending (before publish) or Present (with exact bytes).
				constexpr uint64_t kFrames = 512u;
				const VpIndicator::CounterMask p1Reads = st->graph.nodes[size_t(p1Idx)].reads;
				std::atomic<uint64_t> activeSeq{ 0 };
				std::atomic<bool> sawPending{ false };
				std::atomic<bool> frameDone{ false };
				std::atomic<bool> stop{ false };
				std::atomic<uint32_t> wrongThreadCount{ 0 };
				std::atomic<uint32_t> frameReleasedCount{ 0 };
				std::atomic<uint32_t> badBytesCount{ 0 };
				std::atomic<uint32_t> otherErrCount{ 0 };
				std::atomic<uint64_t> presentCount{ 0 };
				std::atomic<uint64_t> pendingCount{ 0 };
				std::vector<uint8_t> expectedBuf;

				std::thread reader([&]() {
					uint64_t lastDone = 0;
					while (!stop.load(std::memory_order_acquire)) {
						const uint64_t seq = activeSeq.load(std::memory_order_acquire);
						if (seq == 0 || seq == lastDone) {
							std::this_thread::yield();
							continue;
						}
						while (!stop.load(std::memory_order_acquire)) {
							const AcquireResult res = memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu);
							if (res.Ok()) {
								if (res.source != AcquireSource::LaneSlot
									|| res.cpuBytes != expectedBuf.size()
									|| std::memcmp(res.cpu, expectedBuf.data(), res.cpuBytes) != 0)
									badBytesCount.fetch_add(1u, std::memory_order_relaxed);
								presentCount.fetch_add(1u, std::memory_order_relaxed);
								lastDone = seq;
								frameDone.store(true, std::memory_order_release);
								break;
							}
							if (res.cause == AcquireCause::LanePending) {
								pendingCount.fetch_add(1u, std::memory_order_relaxed);
								sawPending.store(true, std::memory_order_release);
								continue;
							}
							if (res.cause == AcquireCause::WrongThread)
								wrongThreadCount.fetch_add(1u, std::memory_order_relaxed);
							else if (res.cause == AcquireCause::FrameReleased)
								frameReleasedCount.fetch_add(1u, std::memory_order_relaxed);
							else
								otherErrCount.fetch_add(1u, std::memory_order_relaxed);
							lastDone = seq;
							frameDone.store(true, std::memory_order_release);
							break;
						}
					}
				});
				struct ReaderJoiner {
					std::atomic<bool>& s;
					std::thread& t;
					~ReaderJoiner() {
						s.store(true, std::memory_order_release);
						if (t.joinable()) t.join();
					}
				} readerJoiner{ stop, reader };

				for (uint64_t s = 1u; s <= kFrames; ++s) {
					LaneTicket t;
					Assert::IsTrue(p1Set.Claim(s, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed,
						L"P1 slot claim must succeed in Writing->Published TOCTOU loop");
					Assert::IsTrue(p1Set.StartWriting(t), L"P1 StartWriting must succeed");
					expectedBuf = r.ExpectedHalf(s);
					Assert::AreEqual(st->bufs[size_t(p1Idx)]->Bytes(), expectedBuf.size(),
						L"P1 ring buffer size must match expected HalfLuma byte count");
					std::memcpy(st->bufs[size_t(p1Idx)]->Ring(size_t(t.slot)), expectedBuf.data(), expectedBuf.size());
					Header& hdr = p1Set.LaneHeader(t);
					hdr.honoured = r.ind.StampOf(s);
					hdr.reads = p1Reads;
					sawPending.store(false, std::memory_order_release);
					frameDone.store(false, std::memory_order_release);
					activeSeq.store(s, std::memory_order_release);

					// Wait until off-thread reader has entered copyPublished and observed LanePending on Writing.
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					while (!sawPending.load(std::memory_order_acquire) && !frameDone.load(std::memory_order_acquire)) {
						if (std::chrono::steady_clock::now() > deadline)
							Assert::Fail(L"timed out waiting for off-thread reader to observe LanePending");
						std::this_thread::yield();
					}
					// Sweep Publish timing across the Acquire loop to break phase-locking and hit ReadPublishedBytes -> WordFor.
					volatile uint32_t phaseSink = 0;
					const uint32_t spinIters = uint32_t((s & 63u) * 16u);
					for (uint32_t j = 0; j < spinIters; ++j)
						phaseSink = phaseSink + j;
					Assert::IsTrue(p1Set.Publish(t) == PublishResult::Published,
						L"P1 Publish must succeed concurrently with off-thread reader");
					while (!frameDone.load(std::memory_order_acquire)) {
						if (std::chrono::steady_clock::now() > deadline)
							Assert::Fail(L"timed out waiting for off-thread reader to observe Published");
						std::this_thread::yield();
					}
					Assert::IsTrue(p1Set.Discard(s), L"discard published P1 slot before next wrap");
				}
				stop.store(true, std::memory_order_release);
				reader.join();

				Assert::AreEqual(0u, wrongThreadCount.load(std::memory_order_relaxed),
					L"Writing->Published TOCTOU must never return WrongThread (Absent)");
				Assert::AreEqual(0u, frameReleasedCount.load(std::memory_order_relaxed),
					L"Writing->Published TOCTOU must never return FrameReleased");
				Assert::AreEqual(0u, otherErrCount.load(std::memory_order_relaxed),
					L"Writing->Published TOCTOU must never return unexpected error causes");
				Assert::AreEqual(0u, badBytesCount.load(std::memory_order_relaxed),
					L"Writing->Published TOCTOU must always return exact P1 bytes from LaneSlot");
				Assert::AreEqual(kFrames, presentCount.load(std::memory_order_relaxed),
					L"all 512 Writing->Published transitions must resolve cleanly to Present");
				Assert::IsTrue(pendingCount.load(std::memory_order_relaxed) >= kFrames,
					L"off-thread reader must have observed LanePending before Publish on every frame");
			}
		}

		// 7. CarryGpuFrom skips RenderOnly && laneVisible views (kP13SourceRing, kRebasedPlanes) in TransitiveReadsMask
		//    so P10/P11/P12 carry across kContinuity, kRebuildAxis, and kSettingsRebase; still rejects P11+P12 when P11's
		//    kSettingsMotion moves; rejects P11 when kCodingEvidence is newly added; and skips unsupported GPU products.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCarryTransitiveReadsSkipsRenderOnlyViewsAndRejectsMovedAncestor)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCarryTransitiveReadsSkipsRenderOnlyViewsAndRejectsMovedAncestor)
		{
			class SelectiveGpuDispatcher : public IGpuDispatcher {
			public:
				bool SupportsProduct(ProductId id) const override
				{
					return id == kP10GrainSplit || id == kP11RegionBlockStats || id == kP12LightLevel;
				}
				bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override { return true; }
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
			};

			SelectiveGpuDispatcher disp;
			Rig r;
			r.reg = SkeletonProducts();
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP1HalfLuma, kP4SourceStats, kP10GrainSplit, kP11RegionBlockStats, kP12LightLevel, kP5MonitorTiles, kP6EntranceAhead }));
			r.Register();
			r.lane.SetGpuDispatcher(&disp);
			r.lane.SetDeferAheadOnDiscontinuity(true);
			Assert::IsTrue(r.Configure(LaneSettings::Mode::On, false) != 0u);
			const std::shared_ptr<LaneState> st0 = r.lane.State();
			Assert::IsNotNull(st0.get());
			Assert::IsTrue(st0->graph.hasRebasedPlane, L"graph must have hasRebasedPlane == true");

			for (uint64_t s = 0; s < 4u; ++s)
				r.lane.OnSourceFrame(r.View(s));
			r.lane.OnRenderStart(0, 4000);
			r.lane.OnFrameRetired(0, 0);
			Assert::IsTrue(r.lane.RunAheadNow(kP4SourceStats, 1).kind == AnalysisLane::AheadRun::Ran,
				L"publish P1(1)+P4(1) before GPU carry");

			auto publishGpu = [&](const std::shared_ptr<LaneState>& st, ProductId pid, uint64_t seq) {
				const int idx = st->IndexOf(pid);
				Assert::IsTrue(idx >= 0, L"GPU product must be in graph");
				SlotSet& set = st->table->At(size_t(idx));
				if (HasContent(set.StateOf(seq)))
					return;
				const Node& n = st->table->NodeAt(size_t(idx));
				Header scratch;
				LaneInputs pins;
				Assert::IsTrue(n.inputCount == 0 || st->table->LaneAncestors(pid, seq, scratch, pins, false),
					L"GPU product ancestors must be present before publish");
				LaneTicket t;
				Assert::IsTrue(set.Claim(seq, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed,
					L"GPU slot claim must succeed");
				Assert::IsTrue(set.StartWriting(t), L"GPU slot StartWriting must succeed");
				Header& hdr = set.LaneHeader(t);
				hdr.ancestors = scratch.ancestors;
				hdr.ancestorCount = scratch.ancestorCount;
				hdr.chainReduced = scratch.chainReduced;
				hdr.reads = n.reads;
				hdr.honoured = r.ind.StampOf(seq);
				hdr.costUs = 0;
				Assert::IsTrue(set.Publish(t) == PublishResult::Published, L"GPU slot Publish must succeed");
				pins.Unpin();
			};
			auto hasCarry = [](const std::vector<std::pair<ProductId, uint64_t>>& list, ProductId pid, uint64_t seq) {
				for (const auto& item : list)
					if (item.first == pid && item.second == seq)
						return true;
				return false;
			};

			publishGpu(st0, kP10GrainSplit, 1);
			publishGpu(st0, kP11RegionBlockStats, 1);
			publishGpu(st0, kP12LightLevel, 1);
			publishGpu(st0, kP5MonitorTiles, 1);

			// 1) kContinuity slip + kRebuildQueue: P10/P11/P12 must ALL carry (RenderOnly views kP13/kRebasedPlanes must NOT pollute masks),
			//    while unsupported GPU product kP5MonitorTiles must NOT be carried.
			r.ind.Advance(VpIndicator::kContinuity, VpResync::Cause::OverflowDrop, 1);
			r.gs.queueDepth = 6;
			const uint32_t qReasons = r.lane.Configure(
				r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildQueue), qReasons, L"queueDepth change must trigger exact kRebuildQueue");
			const std::shared_ptr<LaneState> st1 = r.lane.State();
			Assert::IsNotNull(st1.get());
			const auto carried1 = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(st1->table->At(size_t(st1->IndexOf(kP10GrainSplit))).StateOf(1) == SlotState::Published
				&& hasCarry(carried1, kP10GrainSplit, 1), L"P10(1) must carry across kContinuity + kRebuildQueue");
			Assert::IsTrue(st1->table->At(size_t(st1->IndexOf(kP11RegionBlockStats))).StateOf(1) == SlotState::Published
				&& hasCarry(carried1, kP11RegionBlockStats, 1), L"P11(1) must carry across kContinuity + kRebuildQueue");
			Assert::IsTrue(st1->table->At(size_t(st1->IndexOf(kP12LightLevel))).StateOf(1) == SlotState::Published
				&& hasCarry(carried1, kP12LightLevel, 1), L"P12(1) must carry across kContinuity + kRebuildQueue");
			Assert::IsTrue(st1->table->At(size_t(st1->IndexOf(kP5MonitorTiles))).StateOf(1) == SlotState::Empty
				&& !hasCarry(carried1, kP5MonitorTiles, 1), L"unsupported GPU product P5 must not carry");

			// 2) kRebuildAxis (kRebaseH) + kSettingsRebase (kRebuildSettings): P10/P11/P12 must still ALL carry.
			r.ind.Advance(VpIndicator::kRebaseH, VpResync::Cause::SettingsApply, 1);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildAxis),
				r.lane.Configure(r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0),
				L"kRebaseH advance must trigger exact kRebuildAxis");
			const std::shared_ptr<LaneState> stAxis = r.lane.State();
			Assert::IsNotNull(stAxis.get());
			(void)r.lane.TakePendingGpuCarry();
			Assert::IsTrue(stAxis->table->At(size_t(stAxis->IndexOf(kP10GrainSplit))).StateOf(1) == SlotState::Published, L"P10(1) must carry across kRebuildAxis");
			Assert::IsTrue(stAxis->table->At(size_t(stAxis->IndexOf(kP11RegionBlockStats))).StateOf(1) == SlotState::Published, L"P11(1) must carry across kRebuildAxis");
			Assert::IsTrue(stAxis->table->At(size_t(stAxis->IndexOf(kP12LightLevel))).StateOf(1) == SlotState::Published, L"P12(1) must carry across kRebuildAxis");

			r.ind.Advance(VpIndicator::kSettingsRebase, VpResync::Cause::SettingsApply, 1);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildSettings),
				r.lane.Configure(r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0),
				L"kSettingsRebase advance must trigger exact kRebuildSettings");
			const std::shared_ptr<LaneState> stReb = r.lane.State();
			Assert::IsNotNull(stReb.get());
			(void)r.lane.TakePendingGpuCarry();
			Assert::IsTrue(stReb->table->At(size_t(stReb->IndexOf(kP10GrainSplit))).StateOf(1) == SlotState::Published, L"P10(1) must carry across kSettingsRebase");
			Assert::IsTrue(stReb->table->At(size_t(stReb->IndexOf(kP11RegionBlockStats))).StateOf(1) == SlotState::Published, L"P11(1) must carry across kSettingsRebase");
			Assert::IsTrue(stReb->table->At(size_t(stReb->IndexOf(kP12LightLevel))).StateOf(1) == SlotState::Published, L"P12(1) must carry across kSettingsRebase");

			// 3) Negative control: kSettingsMotion (read by P11, NOT P10 or P12) must keep P10(1) carried while rejecting BOTH P11(1) AND P12(1).
			r.ind.Advance(VpIndicator::kSettingsMotion, VpResync::Cause::SettingsApply, 1);
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildSettings),
				r.lane.Configure(r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0),
				L"kSettingsMotion advance must trigger exact kRebuildSettings");
			const std::shared_ptr<LaneState> stMot = r.lane.State();
			Assert::IsNotNull(stMot.get());
			const auto carriedMot = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(stMot->table->At(size_t(stMot->IndexOf(kP10GrainSplit))).StateOf(1) == SlotState::Published
				&& hasCarry(carriedMot, kP10GrainSplit, 1), L"P10(1) does not read kSettingsMotion and must carry");
			Assert::IsTrue(stMot->table->At(size_t(stMot->IndexOf(kP11RegionBlockStats))).StateOf(1) == SlotState::Empty
				&& !hasCarry(carriedMot, kP11RegionBlockStats, 1), L"negative control: P11(1) reads kSettingsMotion and must NOT carry");
			Assert::IsTrue(stMot->table->At(size_t(stMot->IndexOf(kP12LightLevel))).StateOf(1) == SlotState::Empty
				&& !hasCarry(carriedMot, kP12LightLevel, 1), L"negative control: P12(1) depends on P11 and must NOT carry when kSettingsMotion moved");

			// 4) Negative control (BUG-6): adding kCodingEvidence consumer must reject carrying P11(1) (which lacked fused P16 passes).
			publishGpu(stMot, kP11RegionBlockStats, 1);
			publishGpu(stMot, kP12LightLevel, 1);
			r.consumers.push_back(Consumer(3, { kCodingEvidence }));
			Assert::AreEqual(uint32_t(VpSkeleton::kRebuildConsumers),
				r.lane.Configure(r.Settings(LaneSettings::Mode::On), r.reg, r.consumers, r.gs, r.card, r.tier, 1, false, 0),
				L"adding kCodingEvidence must trigger exact kRebuildConsumers");
			const std::shared_ptr<LaneState> stP16 = r.lane.State();
			Assert::IsNotNull(stP16.get());
			const auto carriedP16 = r.lane.TakePendingGpuCarry();
			Assert::IsTrue(stP16->table->At(size_t(stP16->IndexOf(kP10GrainSplit))).StateOf(1) == SlotState::Published
				&& hasCarry(carriedP16, kP10GrainSplit, 1), L"P10(1) must still carry when kCodingEvidence is added");
			Assert::IsTrue(stP16->table->At(size_t(stP16->IndexOf(kP11RegionBlockStats))).StateOf(1) == SlotState::Empty
				&& !hasCarry(carriedP16, kP11RegionBlockStats, 1), L"negative control: P11(1) must NOT carry when kCodingEvidence is newly added");
			Assert::IsTrue(stP16->table->At(size_t(stP16->IndexOf(kP12LightLevel))).StateOf(1) == SlotState::Empty
				&& !hasCarry(carriedP16, kP12LightLevel, 1), L"negative control: P12(1) must NOT carry when P11(1) was rejected");
		}

		// Team 4 Item 8: resync_seal releases explicitly on the next sealed frame with zero orphan IDs
		// and without shifting Fallbacks()[1] == analysis_lane_determinism, while preserving cumulative count/status.
		BEGIN_TEST_METHOD_ATTRIBUTE(ResyncSealReleasesOnNextSealedFrameWithoutOrphanIdOrIndexShift)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ResyncSealReleasesOnNextSealedFrameWithoutOrphanIdOrIndexShift)
		{
			Rig r;
			r.Configure(LaneSettings::Mode::On, false, 1);
			r.lane.SetExternalSeal(true);

			FallbackStatus::Registry reg;
			auto syncAll = [&]() {
				const std::vector<FallbackCatalog::Decision> fbs = r.lane.Fallbacks();
				for (const FallbackCatalog::Decision& d : fbs)
					FallbackCatalog::Sync(reg, d);
				return fbs;
			};

			// Negative control: a properly sealed frame 1 never engages resync_seal.
			r.lane.OnSourceFrame(r.View(1));
			r.Pump();
			r.lane.OnSealed(1, 0);
			r.lane.OnRenderStart(1, 4000);
			syncAll();
			Assert::IsFalse(reg.Engaged("resync_seal"), L"negative control: sealed frame must not engage resync_seal");
			Assert::AreEqual(uint64_t(0), r.lane.ExternalSealMisses());

			// Unsealed frame 2: engages resync_seal while preserving [1] == analysis_lane_determinism.
			r.lane.OnSourceFrame(r.View(2));
			r.Pump();
			r.lane.OnRenderStart(2, 4000);
			const auto fbUnsealed = syncAll();
			Assert::IsTrue(fbUnsealed.size() >= 2 && fbUnsealed[1].id == "analysis_lane_determinism",
				L"Fallbacks()[1] must remain analysis_lane_determinism");
			Assert::IsTrue(reg.Engaged("resync_seal"), L"unsealed frame must engage resync_seal");
			Assert::AreEqual(uint64_t(1), r.lane.ExternalSealMisses());

			// Restore external seal on frame 3: emits explicit Released("resync_seal") with cumulative history kept.
			r.lane.OnSourceFrame(r.View(3));
			r.Pump();
			r.lane.OnSealed(3, 0);
			r.lane.OnRenderStart(3, 4000);
			const auto fbSealed = syncAll();
			bool sawReleased = false;
			for (const FallbackCatalog::Decision& d : fbSealed)
				if (d.id == "resync_seal" && !d.engaged)
					sawReleased = true;
			Assert::IsTrue(sawReleased, L"resync_seal must emit explicit Released decision after recovery");
			Assert::IsTrue(fbSealed.size() >= 2 && fbSealed[1].id == "analysis_lane_determinism",
				L"Fallbacks()[1] index must stay analysis_lane_determinism after recovery");
			Assert::IsFalse(reg.Engaged("resync_seal"), L"FallbackStatus::Registry must release resync_seal (zero orphan ID)");
			Assert::AreEqual(uint64_t(1), r.lane.ExternalSealMisses(), L"cumulative ExternalSealMisses must be preserved");
			Assert::IsTrue(AnyLine(r.lane.StatusLines(), "without the shared seal"),
				L"cumulative resync_seal history must remain visible in StatusLines()");
		}

		// Team 8 SW3-01: when TakeOverGpuDeferred hits WaitingDevice on AbandonJobLocked, the runner keeps the
		// job in Abandoning (HasActiveJobFor becomes false once Abandoning starts, slot stays Writing until
		// Abandon completes, and polls return WaitingDevice). Passed-fence negative control abandons immediately.
		BEGIN_TEST_METHOD_ATTRIBUTE(TakeOverGpuDeferred_WaitingDevice_KeepsActiveSeqUntilAbandonCompletes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TakeOverGpuDeferred_WaitingDevice_KeepsActiveSeqUntilAbandonCompletes)
		{
			struct FenceProd : public ILaneProducer {
				uint64_t sig = 0, done = 0;
				int chunks = 0, cancels = 0;
				ProductId Product() const override { return kP10GrainSplit; }
				bool Begin(const LaneJobContext&) override { chunks = 0; ++sig; return true; }
				ChunkResult RunChunk(const LaneJobContext&, uint32_t) override { return (++chunks == 1) ? ChunkResult::More : ChunkResult::Failed; }
				uint64_t ProducerSignal() const override { return sig; }
				uint64_t ProducerCompleted() const override { return done; }
				void Cancel(const LaneJobContext&) override { ++cancels; }
			};
			struct BlitDisp : public IGpuDispatcher {
				bool Dispatch(const LaneJobContext&, uint32_t, uint32_t) override { return true; }
				bool DispatchLive(const Node&, uint64_t, int, const Header&, uint32_t) override { return true; }
				bool SupportsBlitRingToLive() const override { return true; }
				bool BlitRingToLive(ProductId, int, int) override { return false; }
			};

			std::vector<ProductDecl> decls = VpLaneProducts::TapFormProducts(SkeletonProducts()).All();
			decls[kP10GrainSplit].inputCount = 0;
			for (uint8_t k = 0; k < kMaxInputs; ++k)
				decls[kP10GrainSplit].inputs[k] = InputRef();
			Registry reg(std::move(decls));
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kP10GrainSplit);
			GraphSettings gs;
			gs.dims = Dims{ kW, kH };
			gs.renderAhead = 0;
			gs.laneLead = 1;
			gs.queueDepth = 4;
			Graph g = BuildGraph(reg, { c }, gs);
			SlotTable table(g);
			table.SeedFrom(7);
			Indicator ind(VpIndicator::NextEra(), 64);
			LaneRunner runner(table, &ind, []() { return uint64_t(100); });
			FenceProd prod;
			BlitDisp disp;
			runner.Register(&prod);
			runner.SetSources([](uint64_t, SourceFrameView*) { return true; });
			runner.SetSkipBefore(7);
			runner.OnSourceFrame(7);
			Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
			Assert::IsTrue(runner.HasActiveJobFor(kP10GrainSplit, 7),
				L"job 7 must report active while Phase::Running");
			prod.done = 0;   // fence incomplete -> AbandonJobLocked returns WaitingDevice

			Assert::IsTrue(runner.TakeOverGpuDeferred(kP10GrainSplit, 7, &disp, 0) == LaneRunner::GpuTakeOver::Failed);
			Assert::IsFalse(runner.HasActiveJobFor(kP10GrainSplit, 7),
				L"once Abandoning starts, HasActiveJobFor(7) must be false");
			Assert::IsTrue(table.Find(kP10GrainSplit)->StateOf(7) == SlotState::Writing,
				L"slot must remain held until Abandon succeeds");
			Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).abandoned.load());
			// Poll while incomplete: still WaitingDevice (Abandoning has not completed).
			Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::WaitingDevice);
			Assert::AreEqual(uint64_t(0), runner.Counters(kP10GrainSplit).abandoned.load());
			Assert::IsFalse(runner.HasActiveJobFor(kP10GrainSplit, 7));

			// Complete fence -> AbandonJobLocked finishes teardown, clears slot, transitions to Idle.
			prod.done = prod.sig;
			Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Abandoned);
			Assert::AreEqual(uint64_t(1), runner.Counters(kP10GrainSplit).abandoned.load());
			Assert::IsTrue(table.Find(kP10GrainSplit)->StateOf(7) == SlotState::Abandoned);
			Assert::IsFalse(runner.HasActiveJobFor(kP10GrainSplit, 7));
			Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::WaitingSource,
				L"after Abandon completes, runner is Idle");

			// Negative control (passed fence): TakeOverGpuDeferred finishes Abandon immediately without WaitingDevice.
			runner.OnSourceFrame(8);
			Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::Ran);
			Assert::IsTrue(runner.HasActiveJobFor(kP10GrainSplit, 8),
				L"job 8 must report active while Phase::Running");
			prod.done = prod.sig;
			Assert::IsTrue(runner.TakeOverGpuDeferred(kP10GrainSplit, 8, &disp, 0) == LaneRunner::GpuTakeOver::Failed);
			Assert::IsFalse(runner.HasActiveJobFor(kP10GrainSplit, 8));
			Assert::IsTrue(table.Find(kP10GrainSplit)->StateOf(8) == SlotState::Abandoned);
			Assert::AreEqual(uint64_t(2), runner.Counters(kP10GrainSplit).abandoned.load());
			Assert::IsTrue(runner.Step(kP10GrainSplit, 0) == StepOutcome::WaitingSource,
				L"passed fence abandons immediately with no WaitingDevice poll");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ConfigureCarryHistoryAndStartupCauseStartPreventDuplicateCpuCompute)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ConfigureCarryHistoryAndStartupCauseStartPreventDuplicateCpuCompute)
		{
			// Proves both fixes for LiveTd-Off's 1-frame U6 + lane:5 duplicate:
			//  1. Startup Cause::Start kFull (0 -> 1) occurring after PrepareJob(1) computed frame 1 under kFull=0
			//     carries across Configure() (oldBuildMoved + SameOrStartupFullOnly + CarryHistoryFrom) and serves
			//     frame 1 via Acquire(kP4SourceStats, 1) with ZERO duplicate live compute.
			//  2. Negative control on the same lane/inputs: a mid-stream non-Start kFull (Cause::LiveQueueReset)
			//     at seq=2 with distinct pixels MUST invalidate and recompute, reflecting the new pixels.
			Rig r;
			r.consumers.clear();
			r.consumers.push_back(Consumer(1, { kP1HalfLuma, kP4SourceStats }));
			r.Register();
			std::atomic<uint64_t> p4LiveCalls{ 0 };
			r.lane.RegisterCpuLiveCompute(kP1HalfLuma,
				[](const Node&, const SourceFrameView* v, const std::array<const uint8_t*, kMaxInputs>&, uint8_t* dst, size_t n) {
					return v != nullptr && VpLaneProducts::ComputeHalfLuma(*v, dst, n);
				});
			r.lane.RegisterCpuLiveCompute(kP4SourceStats,
				[&](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					p4LiveCalls.fetch_add(1u, std::memory_order_relaxed);
					return in[0] != nullptr && VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n);
				});
			r.lane.SetDeferAheadOnDiscontinuity(true);
			Assert::AreEqual(uint32_t(kRebuildFirst), r.Configure(LaneSettings::Mode::On, false, 1));

			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			BindLaneToMemo(r.lane, memo, LaneGpuHandleOf(),
				[&r](ProductId id) { return r.lane.Lease(id); }, r.consumers);

			// Worker publishes frame 1 (P1 + P4) under startup kFull == 0 BEFORE Cause::Start arrives.
			r.lane.OnSourceFrame(r.View(1));
			r.Pump();
			const std::shared_ptr<LaneState> stBefore = r.lane.State();
			Assert::IsNotNull(stBefore.get());
			const int p4IdxBefore = stBefore->IndexOf(kP4SourceStats);
			Assert::IsTrue(p4IdxBefore >= 0);
			Assert::IsTrue(stBefore->table->At(size_t(p4IdxBefore)).StateOf(1) == SlotState::Published,
				L"premise: worker published P4(1) under kFull == 0 before Cause::Start");
			Assert::AreEqual(uint64_t(0), p4LiveCalls.load(),
				L"premise: worker compute must not have called RunCpuLive");

			// Startup Cause::Start advances kFull 0 -> 1 at seq=1, triggering a carrying Configure() rebuild.
			r.ind.Advance(VpIndicator::kFull, Cause::Start, 1);
			const uint32_t reasons = r.Configure(LaneSettings::Mode::On, false, 1);
			Assert::IsTrue((reasons & kRebuildFull) != 0u,
				L"premise: Cause::Start kFull bump triggers kRebuildFull Configure()");

			const AcquireResult p4At1 = memo.Acquire(kP4SourceStats, 1, AcquireForm::Cpu);
			Assert::IsTrue(p4At1.Ok() && p4At1.cpu != nullptr && p4At1.cpuBytes == r.lane.CpuBytesOf(kP4SourceStats),
				L"Cause::Start-only kFull (0 -> 1) across Configure() must serve carried P4(1)");
			Assert::AreEqual(uint64_t(0), p4LiveCalls.load(),
				L"Cause::Start-only kFull (0 -> 1) across Configure() must NOT re-run RunCpuLive (0 duplicate U6/lane:5)");

			// Negative control: worker publishes frame 2 under kFull == 1, then a genuine mid-stream
			// Cause::LiveQueueReset advances kFull 1 -> 2 with distinct bright pixels -> MUST recompute!
			r.lane.OnSourceFrame(r.View(2));
			r.Pump();
			std::vector<uint8_t> oldP4At2;
			{
				const LaneLease lease = r.lane.Lease(kP4SourceStats);
				Assert::IsTrue(lease.Valid() && lease.bytes != nullptr);
				Assert::IsTrue(ReadPublishedBytes(lease, kP4SourceStats, 2, lease.bytes->Bytes(),
					[&oldP4At2](const uint8_t* p, size_t n) { oldP4At2.assign(p, p + n); }) == PublishedRead::Copied);
			}
			r.ind.Advance(VpIndicator::kFull, Cause::LiveQueueReset, 2);
			std::vector<uint16_t> brightLuma(size_t(kW) * size_t(kH), uint16_t(920u << 6));
			SourceFrameView brightView;
			brightView.seq = 2;
			brightView.luma = brightLuma.data();
			brightView.width = kW;
			brightView.height = kH;
			brightView.strideSamples = kW;
			brightView.msbShift = 6;
			r.lane.OnSourceFrame(brightView);

			const AcquireResult freshP4At2 = memo.Acquire(kP4SourceStats, 2, AcquireForm::Cpu);
			Assert::IsTrue(freshP4At2.Ok() && freshP4At2.cpu != nullptr && freshP4At2.cpuBytes == oldP4At2.size(),
				L"negative control: non-Start mid-stream kFull must still produce fresh P4(2)");
			Assert::AreEqual(uint64_t(1), p4LiveCalls.load(),
				L"negative control: non-Start mid-stream kFull MUST recompute via RunCpuLive");
			Assert::IsTrue(std::memcmp(freshP4At2.cpu, oldP4At2.data(), oldP4At2.size()) != 0,
				L"negative control: recomputed P4(2) must reflect the new bright pixels");
		}

		// S5: Exceptions thrown inside a worker producer (IProducer::Begin & IProducer::RunChunk — both std::exception
		// and unknown non-std types) AND inside AnalysisLane::SetPublishedSink on live LaneWorkerThreads must be caught,
		// counted atomically, surfaced in AnalysisLane::StatusLines(), and MUST allow subsequent frames to publish normally
		// without terminating the process or wedging the slot ring.
		BEGIN_TEST_METHOD_ATTRIBUTE(S5_WorkerProducerAndPublishedSinkExceptionsIsolatedAndSurfacedInStatusLines)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(S5_WorkerProducerAndPublishedSinkExceptionsIsolatedAndSurfacedInStatusLines)
		{
			class FaultingCpuProducer final : public ILaneProducer
			{
			public:
				std::atomic<uint64_t> cancelCalls{ 0u };
				std::atomic<uint64_t> completedPublishes{ 0u };
				ProductId Product() const override { return kP1HalfLuma; }
				bool Begin(const LaneJobContext& job) override
				{
					if (job.seq == 2u)
						throw std::runtime_error("s5 injected producer Begin oom");
					return true;
				}
				ChunkResult RunChunk(const LaneJobContext& job, uint32_t) override
				{
					if (job.seq == 3u)
						throw std::runtime_error("s5 injected producer RunChunk oom");
					if (job.seq == 4u)
						throw 777;   // non-std unknown exception
					if (job.out != nullptr && job.outBytes > 0u)
						std::memset(job.out, static_cast<int>(job.seq & 0xFFu), job.outBytes);
					completedPublishes.fetch_add(1u, std::memory_order_release);
					return ChunkResult::Done;
				}
				void Cancel(const LaneJobContext&) override
				{
					cancelCalls.fetch_add(1u, std::memory_order_relaxed);
				}
			};

			// Mandatory negative control: prove the producer genuinely throws when invoked directly.
			{
				FaultingCpuProducer probe;
				LaneJobContext j2; j2.seq = 2u;
				Assert::ExpectException<std::runtime_error>([&]() { (void)probe.Begin(j2); },
					L"S5 negative control: Begin(2) must actually throw");
				LaneJobContext j3; j3.seq = 3u;
				Assert::ExpectException<std::runtime_error>([&]() { (void)probe.RunChunk(j3, 1000u); },
					L"S5 negative control: RunChunk(3) must actually throw");
			}

			const Registry reg = FirstProducts();
			Indicator ind(VpIndicator::NextEra(), 256);
			std::atomic<uint64_t> clk{ 0 };
			auto nowUs = [&]() { return clk.fetch_add(5) + 5; };
			AnalysisLane lane(&ind, nowUs);
			FaultingCpuProducer prod;
			lane.RegisterProducer(&prod);

			std::atomic<uint64_t> sinkPublishedMask{ 0u };
			lane.SetPublishedSink([&](ProductId id, uint64_t seq) {
				if (id != kP1HalfLuma)
					return;
				if (seq < 64u)
					sinkPublishedMask.fetch_or(1ull << seq, std::memory_order_release);
				if (seq == 5u)
					throw std::runtime_error("s5 injected published sink throw");
			});

			LaneSettings ls;
			ls.mode = LaneSettings::Mode::On;
			GraphSettings gs;
			gs.dims = Dims{ kW, kH };
			gs.renderAhead = 0;
			gs.laneLead = 4;
			gs.queueDepth = 8;
			CardProfile card;
			card.vramBudgetBytes = 4ull << 30;
			card.systemRamFreeBytes = 4ull << 30;
			card.uploadGBps = 10.0;
			card.computeScale = 1.0;
			TierInput tier;
			tier.framePeriodMs = 16.67;
			const ConsumerDecl c = Consumer(1, { kP1HalfLuma });
			Assert::AreEqual(uint32_t(kRebuildFirst), lane.Configure(ls, reg, { c }, gs, card, tier, 1, false));

			LaneWorkerThreads workers(lane);
			struct WorkerStopGuard { LaneWorkerThreads& w; ~WorkerStopGuard() { w.Stop(); } } stopGuard{ workers };
			Assert::IsTrue(workers.Start());

			std::vector<uint16_t> pixels(size_t(kW) * kH, 512u);
			auto deliver = [&](uint64_t seq) {
				SourceFrameView v;
				v.seq = seq; v.luma = pixels.data(); v.width = kW; v.height = kH; v.strideSamples = kW; v.msbShift = 6;
				lane.OnSourceFrame(v);
			};

			// Deliver seq 1 (good), 2 (Begin throw), 3 (RunChunk std::exception), 4 (RunChunk unknown throw),
			// 5 (publishes, sink throws), 6 & 7 (clean subsequent recovery!).
			for (uint64_t s = 1u; s <= 7u; ++s)
				deliver(s);

			const uint64_t wantGoodMask = (1ull << 1u) | (1ull << 5u) | (1ull << 6u) | (1ull << 7u);
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
			while (((sinkPublishedMask.load(std::memory_order_acquire) & wantGoodMask) != wantGoodMask ||
				lane.PublishedSinkExceptions() < 1u) &&
				std::chrono::steady_clock::now() < deadline)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}

			Assert::AreEqual(wantGoodMask, sinkPublishedMask.load(std::memory_order_acquire) & wantGoodMask,
				L"S5: live worker must survive Begin/RunChunk/sink exceptions and keep publishing seq 5, 6, 7");
			Assert::AreEqual<uint64_t>(3ull, lane.WorkerLoopExceptions(),
				L"S5: WorkerLoopExceptions must count Begin(2), RunChunk(3), and RunChunk(4) throws");
			Assert::AreEqual<uint64_t>(1ull, lane.PublishedSinkExceptions(),
				L"S5: PublishedSinkExceptions must count sink throw on seq 5");
			Assert::AreEqual<uint64_t>(4ull, lane.TotalWorkerExceptions(),
				L"S5: TotalWorkerExceptions must equal loop + publish callback exceptions");
			Assert::IsTrue(prod.cancelCalls.load(std::memory_order_acquire) >= 2u,
				L"S5: RunChunk exceptions must invoke producer Cancel() and abandon slot cleanly");

			const std::shared_ptr<LaneState> st = lane.State();
			Assert::IsTrue(st != nullptr);
			const auto& ctr = st->runner->Counters(kP1HalfLuma);
			Assert::AreEqual<uint64_t>(1ull, ctr.beginFailures.load(), L"S5: Begin exception counted in beginFailures");
			Assert::AreEqual<uint64_t>(2ull, ctr.chunkFailures.load(), L"S5: RunChunk exceptions counted in chunkFailures");

			const std::vector<std::string> lines = lane.StatusLines();
			Assert::IsTrue(AnyLine(lines, "Analysis: worker exceptions caught 4 (loop 3, publish callbacks 1"),
				L"S5: AnalysisLane::StatusLines() must surface loop and publish-callback exception counts");
		}
	};
}
