// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "CppUnitTest.h"

// B1 (refs/126 s1.2): GET-OR-COMPUTE-AND-PUBLISH (src/VP-V/core/SkeletonAcquire.h, SkeletonAcquireLane.h).
//   1. computed once with two readers (sequential and concurrent): the owner fill runs once, the second reader reuses it;
//   2. a variant published by the owner and reused, canonical keys; an undeclared variant axis is refused (no private copy);
//   3. lifetime: memo spots released at the next seal, a released frame is refused (never recomputed), pins outlive the
//      release, GPU spots under a read fence are retired only when it completes, budget reserved before the fill, new epoch;
//   4. no GPU dispatcher / no ledger grant: the GPU form is Unavailable, counted, on the status and the Fallbacks decisions;
//      ownership from the catalog (wrong unit, not in the catalog, double registration refused, explicit replace);
//   5. a throwing fill is a decline (waiters woken, no stuck entry); re-entrancy is refused; lane Pending / Failed / NoHandle;
//   6. identity: lane products read through Acquire are the lane's own bytes (bit-identical, same buffer); a frame an Acquire
//      reader published before the seal is reused by the seal; a missing-input seal is NOT served from the publication.
// CPU only, single process, every test bounded.

#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SkeletonAcquireLane.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/log.h>
#ifdef small
#undef small
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SkeletonAcquireTestsNs
{
	using namespace VpSkeleton;

	constexpr uint32_t kW = 64;
	constexpr uint32_t kH = 48;
	const char* const kGrainUnit = "repair/grain_split";              // ProductRows: P10's owner
	const char* const kRegionUnit = "input/source_analysis/regions";  // P11
	const char* const kLaneUnit = "input/source_analysis/lane";       // P1 / P4

	struct LaneOffCfg
	{
		std::string path;
		LaneOffCfg()
		{
			path = VpvTestSupport::UniqueTempPath("vp-acq-lane-off", ".cfg");
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			out << "[vpv.skeleton]\nanalysis_lane=off\n";
		}
		~LaneOffCfg() { std::remove(path.c_str()); }
		Vpv::Skeleton::ConfigLoader Loader() const
		{
			const std::string p = path;
			return [p](ConfigFile& c) { return c.Load(p, ConfigFile::ReadPolicy::Fresh); };
		}
	};

	bool Has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }
	bool AnyLine(const std::vector<std::string>& lines, const char* part)
	{
		for (const std::string& l : lines)
			if (Has(l, part))
				return true;
		return false;
	}
	bool AnyDecision(const std::vector<FallbackCatalog::Decision>& ds, const char* id, const char* reason)
	{
		for (const FallbackCatalog::Decision& d : ds)
			if (d.engaged && d.id == id && Has(d.reason, reason))
				return true;
		return false;
	}

	// An owner CPU fill that counts its calls and writes a pattern of (seq, variant scale).
	OwnerFill CountingFill(std::atomic<int>* calls, uint32_t axes = 0, int sleepMs = 0, bool decline = false, bool throws = false)
	{
		OwnerFill f;
		f.variantAxes = axes;
		f.fill = [calls, sleepMs, decline, throws](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
			calls->fetch_add(1);
			if (sleepMs > 0)
				std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
			if (throws)
				throw std::runtime_error("owner fill failure");
			if (decline)
				return false;
			out.bytes.assign(256, 0);
			for (size_t i = 0; i < out.bytes.size(); ++i)
				out.bytes[i] = uint8_t(i + r.seq * 7u + r.variant.scale * 31u);
			return true;
		};
		return f;
	}

	OwnerFill GpuFill(int* calls, uint64_t bytes, uint64_t reserve = 0)
	{
		OwnerFill f;
		f.reserveBytes = reserve;
		f.fill = [calls, bytes](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
			++*calls;
			static int texture = 0;
			out.gpu.resource = &texture;
			out.gpu.bytes = bytes;
			out.gpu.keepAlive = std::make_shared<int>(7);
			return true;
		};
		return f;
	}

	// A minimal lane rig on the real lane (FirstProducts, CPU producers P1 + P4, one consumer of P4).
	struct LaneRig {
		Registry reg = FirstProducts();
		std::vector<ConsumerDecl> consumers;
		GraphSettings gs;
		CardProfile card;
		TierInput tier;
		std::atomic<uint64_t> clock{ 0 };
		VpIndicator::Indicator ind;
		AnalysisLane lane;
		VpLaneProducts::HalfLumaProducer p1;
		VpLaneProducts::SourceStatsProducer p4;
		std::vector<uint16_t> store;
		size_t frames = 64;

		LaneRig()
			: ind(7, 256)
			, lane(&ind, [this]() { return clock.fetch_add(3) + 3; })
			, p1([this]() { return clock.fetch_add(3) + 3; })
			, p4(Dims{ kW, kH }, [this]() { return clock.fetch_add(3) + 3; })
		{
			ConsumerDecl c;
			c.id = 1;
			AddConsume(c, kP4SourceStats);
			consumers.push_back(c);
			gs.dims.width = kW;
			gs.dims.height = kH;
			gs.renderAhead = 0;
			gs.laneLead = 1;
			gs.queueDepth = 4;
			gs.lookAheadWalk = 0;
			card.vramBudgetBytes = 1ull << 30;
			card.systemRamFreeBytes = 1ull << 30;
			card.uploadGBps = 10.0;
			card.computeScale = 1.0;
			tier.framePeriodMs = 40.0;
			store.resize(frames * kW * kH);
			uint32_t x = 4242u;
			for (size_t i = 0; i < store.size(); ++i) {
				x = x * 1664525u + 1013904223u;
				store[i] = uint16_t((x >> 12) & 0xFFFFu);
			}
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
		}
		// A CPU product with a lag-1 input (P5 id, declared like P4 plus P1 lag 1, missing-input form): frame 0 seals with input 1
		// missing. Its law marks byte 0 with whether the previous half luma was present.
		void AddLaggedCpuProduct()
		{
			std::vector<ProductDecl> d = FirstProducts().All();
			ProductDecl p = d[kP4SourceStats];
			p.id = kP5MonitorTiles;
			p.token = "p5_test_lagged";
			p.name = "test lagged stats";
			detail::AddInput(p, kP1HalfLuma, 1);
			p.missingInputForm = true;
			d[kP5MonitorTiles] = p;
			reg = Registry(d);
			consumers.clear();
			ConsumerDecl c;
			c.id = 2;
			AddConsume(c, kP5MonitorTiles);
			consumers.push_back(c);
			lane.RegisterCpuLiveCompute(kP5MonitorTiles,
				[](const Node&, const SourceFrameView*, const std::array<const uint8_t*, kMaxInputs>& in, uint8_t* dst, size_t n) {
					if (in[0] == nullptr || !VpLaneProducts::ComputeSourceStats(in[0], Dims{ kW, kH }, dst, n))
						return false;
					dst[0] = in[1] != nullptr ? uint8_t(0x55) : uint8_t(0xAA);
					return true;
				});
		}
		bool Configure()
		{
			LaneSettings s;
			s.mode = LaneSettings::Mode::On;
			lane.Configure(s, reg, consumers, gs, card, tier, 0, false);
			return lane.Active();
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
		void Pump()
		{
			for (int i = 0; i < 20000; ++i)
				if (!lane.StepWorker(Backend::Cpu, 1000))
					return;
			Assert::Fail(L"pump did not settle");
		}
		std::vector<uint8_t> SlotBytes(ProductId id, uint64_t s) const
		{
			const AnalysisLane::ProductRead r = lane.ReadOf(id, s);
			return r.cpu ? std::vector<uint8_t>(r.cpu, r.cpu + r.cpuBytes) : std::vector<uint8_t>();
		}
		std::vector<uint8_t> ExpectedHalf(uint64_t s) const
		{
			std::vector<uint8_t> out(VpLaneProducts::HalfLumaBytes(Dims{ kW, kH }));
			Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(View(s), out.data(), out.size()), L"reference half luma");
			return out;
		}
		std::vector<uint8_t> ExpectedStats(uint64_t s) const
		{
			const std::vector<uint8_t> half = ExpectedHalf(s);
			std::vector<uint8_t> out(size_t(VpLaneProducts::kStatsBytes), 0);
			Assert::IsTrue(VpLaneProducts::ComputeSourceStats(half.data(), Dims{ kW, kH }, out.data(), out.size()), L"reference stats");
			return out;
		}
	};

	// Bug #6 (p3-audit/bug6-diagnosis.md): compute-once accounting of zero-work frame-scoped VIEWS. A scope that turns the
	// detector on (or off) for one test, from an empty registry, and restores the previous state.
	struct ComputeOnceScope
	{
		bool prevEnabled = false;
		ComputeOnce::ThreadFrame prevFrame;
		explicit ComputeOnceScope(bool on)
			: prevEnabled(ComputeOnce::Enabled())
			, prevFrame(ComputeOnce::Current())
		{
			ComputeOnce::SetEnabled(on);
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

	// The registry rows of the memo's own once-accounting ("acquire:<product name>"). Names are read, never hard-coded.
	std::vector<ComputeOnce::UnitRow> AcquireRows()
	{
		std::vector<ComputeOnce::UnitRow> out;
		for (const ComputeOnce::UnitRow& r : ComputeOnce::Global().Rows())
			if (r.unit.compare(0, 8, "acquire:") == 0)
				out.push_back(r);
		return out;
	}
	// The unit of the only acquire row so far (taken right after a product's first fill).
	std::string OnlyAcquireUnit()
	{
		const std::vector<ComputeOnce::UnitRow> rows = AcquireRows();
		Assert::AreEqual<size_t>(1u, rows.size(), L"exactly one acquire row after the first fill");
		return rows[0].unit;
	}
	// The one row of `unit`. Exactly one: a fix that re-keys the variant by caller or render frame would split it in two.
	ComputeOnce::UnitRow AcquireRowOf(const std::string& unit)
	{
		ComputeOnce::UnitRow found;
		size_t n = 0;
		for (const ComputeOnce::UnitRow& r : AcquireRows())
			if (r.unit == unit) {
				found = r;
				++n;
			}
		Assert::AreEqual<size_t>(1u, n, L"exactly one compute-once row for the product (one variant, one key)");
		return found;
	}
	void ExpectRow(const std::string& unit, uint64_t calls, uint64_t frames, uint64_t dupFrames, uint64_t maxPerFrame, const wchar_t* what)
	{
		const ComputeOnce::UnitRow r = AcquireRowOf(unit);
		Assert::AreEqual<uint64_t>(calls, r.calls, what);
		Assert::AreEqual<uint64_t>(frames, r.frames, what);
		Assert::AreEqual<uint64_t>(dupFrames, r.dupFrames, what);
		Assert::AreEqual<uint64_t>(maxPerFrame, uint64_t(r.maxPerFrame), what);
	}

	// The real P13 owner fill (SourcePlanes::MakeOwnerFill, Case (i): a 0-byte Scope::Frame view of an offered texture, no
	// allocation) on a memo with no dispatcher and no grant, like the soak. Textures are plain structs (no device).
	struct P13Rig
	{
		int host = 0;
		std::array<pl_tex_t, 3> tex{};
		SkeletonMemo m;
		P13Rig()
		{
			for (pl_tex_t& t : tex) {
				t.params.w = int(kW);
				t.params.h = int(kH);
			}
			m.SetHost(&host);
			m.SetRenderThread(std::this_thread::get_id());
			const SkeletonMemo::Registration r = m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill());
			Assert::IsTrue(r == SkeletonMemo::Registration::Registered, L"P13 owner registered");
		}
		~P13Rig() { Vpv::Capture::SourcePlanes::Forget(&host); }
		// Begin of render frame n: the previous render frame's offers are dropped (SourcePlanesModule) and the memo seals n.
		void Begin(uint64_t n)
		{
			Vpv::Capture::SourcePlanes::BeginFrame(&host);
			m.OnSeal(n);
		}
		// The matcher's B upload of frame n offered as a P13 view (VectorEngineEstimate OfferMatcherPlanes, generation -1).
		void OfferMatcher(uint64_t n, size_t t)
		{
			Vpv::Capture::SourcePlaneSet s;
			s.seq = n;
			s.generation = -1;
			s.planes = 1;
			s.tex[0] = &tex[t];
			s.components[0] = 1;
			s.origin = "matcher";
			Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&host, s), L"matcher planes offered");
		}
		// The Entrance image of frame n (SourcePlanesModule OfferFrame, generation 1).
		void OfferEntrance(uint64_t n, size_t t)
		{
			pl_frame image{};
			image.num_planes = 1;
			image.planes[0].texture = &tex[t];
			image.planes[0].components = 1;
			Assert::IsTrue(Vpv::Capture::SourcePlanes::OfferFrame(&host, n, 1, image), L"Entrance image offered");
		}
		AcquireResult Acquire(uint64_t n) { return m.Acquire(kP13SourceRing, n, AcquireForm::Gpu); }
		AcquireCounters Counters() const { return m.CountersOf(kP13SourceRing); }
	};

	// One fill ran now and published a 0-byte view of `resource`.
	void ExpectFilledView(const AcquireResult& r, const void* resource, const wchar_t* what)
	{
		Assert::IsTrue(r.status == AcquireStatus::FilledAtRead, what);
		Assert::IsTrue(r.gpu.resource == resource && r.gpu.bytes == 0u, what);
	}

	TEST_CLASS(SkeletonAcquireTests)
	{
	public:
		// 1a. Two readers of one frame: the owner computes once and publishes; the second reader reuses the same spot.
		TEST_METHOD(ComputedOnceWithTwoReaders)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CountingFill(&calls))
				== SkeletonMemo::Registration::Registered, L"owner registered");
			const AcquireResult a = m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
			const AcquireResult b = m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.source == AcquireSource::Memo, L"first reader: filled at read");
			Assert::IsTrue(b.status == AcquireStatus::Reused && b.source == AcquireSource::Memo, L"second reader: reused");
			Assert::IsTrue(a.cpu == b.cpu && a.cpuBytes == 256u && a.pin && b.pin, L"the same published, pinned spot");
			Assert::AreEqual(1, calls.load(), L"owner fill ran once");
			const AcquireCounters c = m.CountersOf(kP10GrainSplit);
			Assert::IsTrue(c.ownerFillCalls == 1 && c.filledAtRead == 1 && c.reusedMemo == 1 && c.Unavailable() == 0, L"counted");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"another frame fills");
			Assert::AreEqual(2, calls.load(), L"once per frame");
			Assert::IsTrue(AnyLine(m.StatusLines(), "2 filled at read"), L"on the status");
		}

		// 1b. Concurrent readers: the second waits for the fill in flight instead of computing a copy.
		TEST_METHOD(ConcurrentReadersWaitForTheOneFill)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CountingFill(&calls, 0, 40));
			AcquireResult ra, rb;
			std::thread ta([&]() { ra = m.Acquire(kP10GrainSplit, 9, AcquireForm::Cpu); });
			std::thread tb([&]() { rb = m.Acquire(kP10GrainSplit, 9, AcquireForm::Cpu); });
			ta.join();
			tb.join();
			Assert::AreEqual(1, calls.load(), L"one fill for two concurrent readers");
			Assert::IsTrue(ra.Ok() && rb.Ok() && ra.cpu == rb.cpu, L"both read the one spot");
			Assert::IsTrue((ra.status == AcquireStatus::FilledAtRead) != (rb.status == AcquireStatus::FilledAtRead), L"exactly one filled");
		}

		// 2. G4: the owner publishes a variant under its canonical key; readers reuse it; an undeclared axis is refused.
		TEST_METHOD(VariantPublishedByTheOwnerAndReused)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			OwnerFill f = CountingFill(&calls, VariantKey::kAxisScale | VariantKey::kAxisSize);
			f.defaults.width = kW;   // the owner's own size: a key naming it is the default variant
			f.defaults.height = kH;
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f);
			VariantKey half;
			half.scale = 2;
			half.width = kW / 2;
			half.height = kH / 2;
			const AcquireResult d = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu);
			const AcquireResult v1 = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, half);
			const AcquireResult v2 = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, half);
			Assert::IsTrue(d.status == AcquireStatus::FilledAtRead && v1.status == AcquireStatus::FilledAtRead, L"default and variant are two spots");
			Assert::IsTrue(v2.status == AcquireStatus::Reused && v2.cpu == v1.cpu, L"the variant is reused");
			Assert::IsTrue(d.cpu != v1.cpu && d.cpu[1] != v1.cpu[1], L"the variant is the owner's variant, not the default");
			// Canonical keys: the owner's own size, or a one-sided size, is the default spot (no second computation).
			VariantKey own;
			own.width = kW;
			own.height = kH;
			VariantKey oneSided;
			oneSided.width = 17;
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, own).cpu == d.cpu, L"own size = default spot");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, oneSided).cpu == d.cpu, L"one-sided size = default spot");
			Assert::AreEqual(2, calls.load(), L"one fill per (frame, canonical variant)");
			VariantKey sigma;
			sigma.sigmaMilli = 1500;
			const AcquireResult u = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, sigma);
			Assert::IsTrue(u.status == AcquireStatus::Unavailable && u.cause == AcquireCause::VariantUndeclared, L"undeclared axis refused");
			Assert::AreEqual(2, calls.load(), L"the owner is not asked for an axis it does not serve");
			Assert::IsTrue(Has(m.LastCause(kP10GrainSplit), "variant not served"), L"visible cause");
			Assert::IsTrue(Has(half.Text(), "scale=2") && VariantKey().Text() == "default", L"variant text");
		}

		// 3a. Lifetime: per-frame memo, released at the next seal; a released frame is refused, never recomputed; pins outlive it.
		TEST_METHOD(LifetimeEvictionPinsAndEpoch)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CountingFill(&calls));
			m.OnSeal(5);
			const AcquireResult held = m.Acquire(kP10GrainSplit, 5, AcquireForm::Cpu);
			Assert::IsTrue(held.status == AcquireStatus::FilledAtRead, L"frame 5 filled");
			const std::vector<uint8_t> copy(held.cpu, held.cpu + held.cpuBytes);
			Assert::IsTrue(m.MemoCount() == 1 && m.CpuBytes() == 256u, L"one spot, its bytes counted");
			m.OnSeal(6);
			Assert::IsTrue(m.MemoCount() == 0 && m.CpuBytes() == 0u, L"released at the next seal");
			Assert::IsTrue(m.CountersOf(kP10GrainSplit).released == 1, L"release counted");
			Assert::IsTrue(std::vector<uint8_t>(held.cpu, held.cpu + held.cpuBytes) == copy, L"the pinned result is still valid");
			const AcquireResult late = m.Acquire(kP10GrainSplit, 5, AcquireForm::Cpu);
			Assert::IsTrue(late.status == AcquireStatus::Unavailable && late.cause == AcquireCause::FrameReleased, L"released frame refused");
			Assert::AreEqual(1, calls.load(), L"never recomputed");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 6, AcquireForm::Cpu).Ok(), L"the current frame fills");

			// keepFrames 1: the previous frame stays readable for one more seal.
			m.SetKeepFrames(1);
			m.OnSeal(7);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 6, AcquireForm::Cpu).status == AcquireStatus::Reused, L"kept one frame");
			m.OnSeal(8);
			Assert::IsTrue(m.MemoCount() == 0, L"then released");
			m.SetKeepFrames(0);

			// A new epoch (frame numbers go back): the old numbering is forgotten, frames fill again.
			const int before = calls.load();
			m.Acquire(kP10GrainSplit, 8, AcquireForm::Cpu);
			m.OnSeal(2);
			Assert::IsTrue(m.MemoCount() == 0, L"the old epoch's spots released");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 2, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"new epoch fills");
			Assert::AreEqual(before + 2, calls.load());
			m.Clear();
			Assert::IsTrue(m.MemoCount() == 0 && m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu).Ok(), L"Clear forgets the numbering");
		}

		// 3b. GPU budget (reserved before the fill), ledger grant, and the fence-aware retire of a GPU spot under a read.
		TEST_METHOD(DeviceBudgetGrantAndFenceRetire)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			m.SetNames(nullptr);
			m.SetGpuDispatcherPresent(true);
			int calls = 0;
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, GpuFill(&calls, 1000, 1000));
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu).cause == AcquireCause::NoLedgerGrant, L"no ledger grant");
			Assert::AreEqual(0, calls, L"nothing allocated outside the ledger");
			m.SetGpuBudget(true, 1500);
			const AcquireResult a = m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.gpu.Valid() && m.GpuBytes() == 1000u, L"budgeted");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu).gpu.resource == a.gpu.resource, L"GPU form reused");
			VariantKey other;
			other.scale = 1;
			// A second spot does not fit (1000 + 1000 > 1500): refused BEFORE the fill runs.
			OwnerFill f2 = GpuFill(&calls, 1000, 1000);
			f2.variantAxes = VariantKey::kAxisScale;
			m.ReplaceOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, f2);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu, other).cause == AcquireCause::OverBudget, L"over budget");
			Assert::AreEqual(1, calls, L"the fill did not run");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu, other).cause == AcquireCause::OverBudget, L"the frame's decline is kept");
			Assert::AreEqual(1, calls, L"the kept decline did not ask the owner again");
			Assert::IsTrue(AnyDecision(m.Decisions(), ("skeleton acquire product " + std::to_string(kP10GrainSplit)).c_str(), "VRAM ledger grant exceeded"), L"Fallbacks decision");

			// A reader recorded a GPU read up to fence 50: the released spot is held until the fence completes.
			uint64_t completed = 10;
			m.SetFenceCompleted([&completed]() { return completed; });
			m.NoteGpuRead(a, 50);
			std::weak_ptr<void> alive = a.gpu.keepAlive;
			m.OnSeal(2);
			Assert::IsTrue(m.MemoCount() == 0 && m.RetiredPending() == 1 && m.GpuBytes() == 0u, L"retired, not dropped");
			Assert::IsTrue(AnyLine(m.StatusLines(), "held for a pending read fence"), L"visible");
			completed = 60;
			m.OnSeal(3);
			Assert::IsTrue(m.RetiredPending() == 0, L"dropped once the read fence completed");
			Assert::IsFalse(alive.expired(), L"the reader's own pin still holds it");
		}

		// 4. No GPU dispatcher (the SkeletonModule wiring that declines every GPU live fill): visible, counted, on the Fallbacks
		//    decisions; recovers when the dispatcher exists. Ownership is the catalog's.
		TEST_METHOD(NoDispatcherOwnershipAndCausesAreVisible)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			m.SetNames(nullptr);
			int gpuCalls = 0;
			Assert::IsTrue(SkeletonMemo::OwnerUnitOf(kP1HalfLuma) == kLaneUnit, L"P1 is owned by the lane unit (catalog)");
			m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 64));
			m.SetGpuBudget(true, 1u << 20);
			const AcquireResult a = m.Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
			Assert::IsTrue(a.status == AcquireStatus::Unavailable && a.cause == AcquireCause::NoGpuDispatcher, L"no dispatcher");
			Assert::AreEqual(0, gpuCalls, L"no GPU work without a dispatcher");
			Assert::IsTrue(m.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::NoGpuDispatcher)] == 1, L"counted");
			Assert::IsTrue(AnyLine(m.StatusLines(), "no GPU dispatcher 1"), L"on the status lines");
			Assert::IsTrue(AnyDecision(m.Decisions(), "skeleton acquire product 1", "no GPU dispatcher"), L"Fallbacks decision");
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 1, AcquireForm::Cpu).cause == AcquireCause::NoOwnerFill, L"(id, form): no CPU owner");

			m.SetGpuDispatcherPresent(true);
			const AcquireResult b = m.Acquire(kP1HalfLuma, 2, AcquireForm::Gpu);
			Assert::IsTrue(b.status == AcquireStatus::FilledAtRead && b.gpu.Valid() && b.gpu.bytes == 64u, L"GPU form published");
			Assert::AreEqual(1, gpuCalls, L"one GPU fill");
			Assert::IsTrue(m.Decisions().empty(), L"released after the recovery");

			std::atomic<int> calls{ 0 };
			Assert::IsTrue(m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, "control/skeleton", CountingFill(&calls))
				== SkeletonMemo::Registration::NotOwner, L"a unit that does not own P1 is refused");
			Assert::IsTrue(m.RegisterOwnerFill(kSkeletonProductEnd, AcquireForm::Cpu, kLaneUnit, CountingFill(&calls))
				== SkeletonMemo::Registration::NotInCatalog, L"not in the catalog");
			Assert::IsTrue(m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 64))
				== SkeletonMemo::Registration::AlreadyRegistered, L"no silent replace");
			Assert::IsTrue(m.ReplaceOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 64))
				== SkeletonMemo::Registration::Replaced, L"explicit replace");
			Assert::IsTrue(m.Refusals() == 3 && AnyLine(m.StatusLines(), "owner registrations refused 3"), L"refusals shown");

			// An owner decline is a visible cause, asked once per frame.
			std::atomic<int> declines{ 0 };
			m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, CountingFill(&declines, 0, 0, true));
			Assert::IsTrue(m.Acquire(kP11RegionBlockStats, 3, AcquireForm::Cpu).cause == AcquireCause::OwnerDeclined, L"declined");
			Assert::IsTrue(m.Acquire(kP11RegionBlockStats, 3, AcquireForm::Cpu).cause == AcquireCause::OwnerDeclined, L"again");
			Assert::AreEqual(1, declines.load(), L"the owner is asked once per frame");
		}

		// 5a. A throwing fill is a decline: the entry is not left Filling, a waiting reader is woken, the next frame fills again.
		TEST_METHOD(ThrowingFillIsADeclineAndWakesWaiters)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CountingFill(&calls, 0, 40, false, true));
			AcquireResult ra, rb;
			std::thread ta([&]() { ra = m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu); });
			std::thread tb([&]() { rb = m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu); });
			ta.join();
			tb.join();
			Assert::AreEqual(1, calls.load(), L"one (throwing) fill");
			Assert::IsTrue(ra.cause == AcquireCause::OwnerDeclined && rb.cause == AcquireCause::OwnerDeclined, L"both see the decline");
			Assert::IsTrue(m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::OwnerDeclined)] == 2, L"counted");
		}

		// 5b. Re-entrancy, and the lane causes Pending / Failed / NoHandle through a lane source.
		TEST_METHOD(ReentrancyAndLaneCauses)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			AcquireCause inner = AcquireCause::None;
			OwnerFill f;
			f.fill = [&inner](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				inner = memo.Acquire(r.id, r.seq, r.form).cause;   // its own key: would wait for itself
				out.bytes.assign(8, 1);
				return true;
			};
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu).Ok(), L"the outer fill completes");
			Assert::IsTrue(inner == AcquireCause::Reentrant, L"the inner request is refused, not a deadlock");

			LaneSlotSource src;
			src.read = [](ProductId id, uint64_t seq, AcquireForm, LaneSlotSource::Read*) {
				if (id != kP12LightLevel)
					return LaneSlotSource::State::NotLaneProduct;
				return seq == 1 ? LaneSlotSource::State::Pending : seq == 2 ? LaneSlotSource::State::Failed : LaneSlotSource::State::NoHandle;
			};
			m.SetLaneSource(src);
			Assert::IsTrue(m.Acquire(kP12LightLevel, 1, AcquireForm::Gpu).cause == AcquireCause::LanePending, L"pending");
			Assert::IsTrue(m.Acquire(kP12LightLevel, 2, AcquireForm::Gpu).cause == AcquireCause::LaneFailed, L"failed");
			Assert::IsTrue(m.Acquire(kP12LightLevel, 3, AcquireForm::Gpu).cause == AcquireCause::NoGpuHandle, L"no handle");
			Assert::IsTrue(AnyLine(m.StatusLines(), "lane live fill pending 1") && AnyLine(m.StatusLines(), "lane live fill failed 1"), L"shown");
		}

		// 6a. Identity: lane products read through Acquire are the lane's own buffers (bit-identical by construction).
		TEST_METHOD(LaneProductsViaAcquireAreBitIdentical)
		{
			LaneRig r;
			Assert::IsTrue(r.Configure(), L"built");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			m.SetNames(&r.reg);
			BindLaneToMemo(r.lane, m);
			Assert::IsTrue(m.HasOwnerFill(kP1HalfLuma, AcquireForm::Cpu) && m.HasOwnerFill(kP4SourceStats, AcquireForm::Cpu) && m.Refusals() == 0,
				L"the lane computes are the owner fills, under the catalog unit");
			r.lane.OnSourceFrame(r.View(0));
			for (uint64_t s = 0; s < 40; ++s) {
				r.lane.OnSourceFrame(r.View(s + 1));
				r.Pump();
				r.lane.OnRenderStart(s, 4000);
				m.OnSeal(s);
				for (ProductId id : { kP1HalfLuma, kP4SourceStats }) {
					const AcquireResult a = m.Acquire(id, s, AcquireForm::Cpu);
					const AnalysisLane::ProductRead lr = r.lane.ReadOf(id, s);
					Assert::IsTrue(a.status == AcquireStatus::Reused && a.source == AcquireSource::LaneSlot && a.pin, L"reused from the lane slot");
					Assert::IsTrue(a.cpu == lr.cpu && a.cpuBytes == lr.cpuBytes, L"the lane's own buffer");
				}
				const AcquireResult h = m.Acquire(kP1HalfLuma, s, AcquireForm::Cpu);
				const AcquireResult st = m.Acquire(kP4SourceStats, s, AcquireForm::Cpu);
				Assert::IsTrue(std::vector<uint8_t>(h.cpu, h.cpu + h.cpuBytes) == r.ExpectedHalf(s), L"P1 = the one-shot law");
				Assert::IsTrue(std::vector<uint8_t>(st.cpu, st.cpu + st.cpuBytes) == r.ExpectedStats(s), L"P4 = the one-shot law");
				r.lane.OnFrameRetired(s, 0);
				r.lane.OnFrameTiming(s, 10.0, 1.0, false);
			}
			const AcquireCounters c = m.CountersOf(kP4SourceStats);
			Assert::IsTrue(c.ownerFillCalls == 0 && c.reusedLane == 80u, L"nothing recomputed: 2 reads x 40 frames from the lane");
			Assert::IsTrue(m.MemoCount() == 0, L"no memo spot for products the lane made");
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 39, AcquireForm::Gpu).cause == AcquireCause::NoOwnerFill, L"GPU form of P1 not served yet");
		}

		// 6b. Get-or-compute before the seal: an Acquire of a frame the lane has not made runs the lane's own law (P4 through P1 via the
		//     same chain), publishes it, and the seal then REUSES the publication: bit-identical and never computed twice.
		TEST_METHOD(PublishedBeforeTheSealIsReusedByTheSeal)
		{
			LaneRig r;
			Assert::IsTrue(r.Configure(), L"built");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			BindLaneToMemo(r.lane, m);
			r.lane.OnSourceFrame(r.View(0));   // the lane has not run (no pump)
			const AcquireResult a = m.Acquire(kP4SourceStats, 0, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.source == AcquireSource::Memo, L"filled at read by the owner");
			Assert::IsTrue(std::vector<uint8_t>(a.cpu, a.cpu + a.cpuBytes) == r.ExpectedStats(0), L"the lane's law");
			Assert::IsTrue(m.CountersOf(kP1HalfLuma).filledAtRead == 1, L"its input P1 got-or-computed through the same path");
			const std::vector<ProductFrameResult>& res = r.lane.OnRenderStart(0, 4000);
			bool p1Live = false, p4Live = false;
			for (const ProductFrameResult& x : res) {
				p1Live = p1Live || (x.id == kP1HalfLuma && x.liveFilled);
				p4Live = p4Live || (x.id == kP4SourceStats && x.liveFilled);
			}
			Assert::IsTrue(p1Live && p4Live, L"the seal live-filled both");
			Assert::IsTrue(r.lane.SealReusedPublished() == 2u, L"from the publication, not recomputed");
			Assert::IsTrue(r.SlotBytes(kP4SourceStats, 0) == r.ExpectedStats(0) && r.SlotBytes(kP1HalfLuma, 0) == r.ExpectedHalf(0),
				L"slot bytes bit-identical to the law");
			const AcquireResult after = m.Acquire(kP4SourceStats, 0, AcquireForm::Cpu);
			Assert::IsTrue(after.status == AcquireStatus::Reused && after.source == AcquireSource::LaneSlot, L"now read from the slot");
			Assert::IsTrue(m.CountersOf(kP4SourceStats).ownerFillCalls == 1, L"computed once in all");
		}

		// 6c. A seal with a MISSING input (lag-1 input at the first frame) computes its missing-input form by the law and is not
		//     served from an Acquire publication.
		TEST_METHOD(MissingInputSealIsNotServedFromThePublication)
		{
			LaneRig r;
			r.AddLaggedCpuProduct();
			Assert::IsTrue(r.Configure(), L"built");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			BindLaneToMemo(r.lane, m);
			r.lane.OnSourceFrame(r.View(0));
			const AcquireResult a = m.Acquire(kP5MonitorTiles, 0, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead, L"published before the seal");
			const std::vector<ProductFrameResult>& res = r.lane.OnRenderStart(0, 4000);
			bool p5Live = false;
			uint32_t p5Missing = 0;
			for (const ProductFrameResult& x : res)
				if (x.id == kP5MonitorTiles) {
					p5Live = x.liveFilled;
					p5Missing = x.missingInputs;
				}
			Assert::IsTrue(p5Live && p5Missing != 0, L"sealed live with its lag-1 input missing");
			Assert::IsTrue(r.lane.SealReusedPublished() == 1u, L"only P1 (no missing input) came from the publication");
			const std::vector<uint8_t> slot = r.SlotBytes(kP5MonitorTiles, 0);
			Assert::IsTrue(!slot.empty() && slot[0] == 0xAA, L"the missing-input form, computed by the law");
		}

		// WAIVER-C5-GF-T5 (GF-P1 MUST-3, GV AMEND, binder side): a lane with NO GPU dispatcher (a shadow or raised lane) bound to a memo
		// that has an owner GPU device attached keeps GPU presence: the non-view GPU owner fill is served, not refused
		// NoGpuDispatcher. The memo's device is attached BEFORE the bind (the attach-after-bind order is the SkeletonModule's: P2b).
		// Category Cpu: hardware-free (a fake IOwnerGpuDevice; no device).
		TEST_METHOD(BindKeepsPresenceWithAnOwnerDevice)
		{
			struct FakeDevice : IOwnerGpuDevice
			{
				int gpu = 0, dispatch = 0, texture = 0;
				void* OwnerGpu() const override { return const_cast<int*>(&gpu); }
				void* OwnerDispatch() const override { return const_cast<int*>(&dispatch); }
				bool CreateOwnerTexture(const TexShape& shape, GpuMemoHandle& out, std::string&) override
				{
					out.resource = &texture;
					out.width = shape.w;
					out.height = shape.h;
					out.keepAlive = std::make_shared<int>(1);
					return true;
				}
			} device;
			LaneRig r;
			Assert::IsTrue(r.Configure(), L"built");
			Assert::IsFalse(r.lane.HasGpuDispatcher(), L"the lane has no GPU dispatcher");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			m.SetGpuDevice(&device);
			Assert::IsTrue(m.HasGpuDevice(), L"the owner device is attached");
			m.SetGpuBudget(true, 1u << 20);
			int gpuCalls = 0;
			m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 64, 64));
			BindLaneToMemo(r.lane, m);
			const AcquireResult a = m.Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
			Assert::IsTrue(a.cause != AcquireCause::NoGpuDispatcher, L"presence is kept: not refused for want of a dispatcher");
			Assert::IsTrue(a.Ok() && a.status == AcquireStatus::FilledAtRead && a.gpu.Valid(), L"the non-view GPU fill is served");
			Assert::AreEqual(1, gpuCalls, L"the owner's GPU fill ran");
			m.SetGpuDevice(nullptr);
		}

		// WAIVER-C5-GF-T5: and without an owner device the bind does not invent presence: the same fill is refused NoGpuDispatcher.
		TEST_METHOD(BindWithoutDeviceStaysAbsent)
		{
			LaneRig r;
			Assert::IsTrue(r.Configure(), L"built");
			Assert::IsFalse(r.lane.HasGpuDispatcher(), L"the lane has no GPU dispatcher");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			Assert::IsFalse(m.HasGpuDevice(), L"no owner device");
			m.SetGpuBudget(true, 1u << 20);
			int gpuCalls = 0;
			m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 64));
			BindLaneToMemo(r.lane, m);
			const AcquireResult a = m.Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
			Assert::IsTrue(a.status == AcquireStatus::Unavailable && a.cause == AcquireCause::NoGpuDispatcher, L"no device, no dispatcher: NoGpuDispatcher");
			Assert::AreEqual(0, gpuCalls, L"no GPU work");
		}

		// FIX3-D7 (adversarial + in-test negative controls): after GpuCreated records renderTid_,
		// render-thread MemoFor(host, 1) plans GPU on frame 1 (AttachMemoGpu before SetGpuDispatcherPresent(true),
		// zero "no GPU dispatcher" fallback), while an off-thread MemoFor(host, 1) STILL MUST NOT run
		// PlanNoLaneGpu / QueryCard.
		// Category Cpu: hardware-free (fake pl_gpu pointer used for presence only, SetCardForTesting
		// avoids DXGI QueryCard).
		TEST_METHOD(MemoForKeepsNoLaneDevicePlanningOnRenderThreadBegin)
		{
			namespace RE = RendererExtension;

			LaneOffCfg offCfg;
			Vpv::Skeleton::SkeletonModule sk(offCfg.Loader());   // explicit analysis_lane=off (no-lane memo path)
			CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.vramUsageBytes = 0;
			sk.SetCardForTesting(card);

			int gpuCalls = 0;
			Assert::IsTrue(
				sk.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 1u << 20, 1u << 20))
					== SkeletonMemo::Registration::Registered,
				L"P1 GPU owner fill registered");

			auto sendLifecycle = [&sk](const void* host, RE::Lifecycle kind, pl_gpu gpu = nullptr) {
				RE::LifecycleFacts f;
				f.host = host;
				f.kind = kind;
				f.gpu = gpu;
				sk.OnLifecycle(f);
			};

			auto sendBegin = [&sk](const void* host, int64_t seq) {
				RE::FrameContext ctx;
				ctx.host = host;
				ctx.phase = RE::FramePhase::Begin;
				ctx.seq = seq;
				sk.OnFrame(ctx);
			};

			int gpuHost = 0;
			int offThreadHost = 0;
			int fakeGpu = 0;
			int cpuOnlyHost = 0;

			// ---- 1. In-Test Negative Control (Off-Thread MemoFor): MUST NOT run PlanNoLaneGpu / QueryCard ----
			sendLifecycle(&offThreadHost, RE::Lifecycle::GpuCreated, reinterpret_cast<pl_gpu>(&fakeGpu));   // records renderTid_
			Assert::IsNull(sk.MemoOf(&offThreadHost), L"memo is lazily created on MemoFor");
			{
				Vpv::Skeleton::FrameMemo fmOff;
				AcquireResult rOff;
				std::thread worker([&]() {
					fmOff = sk.MemoFor(&offThreadHost, 1);
					if (fmOff.Valid())
						rOff = fmOff.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
				});
				worker.join();

				Assert::IsTrue(fmOff.Valid() && fmOff.gpu == &fakeGpu, L"off-thread lazy memo carries pl_gpu");
				Assert::IsFalse(fmOff.memo->LaneBound(), L"no-lane memo");
				Assert::IsTrue(fmOff.memo->HasGpuDevice(), L"owner GPU device attached on lazy create");
				Assert::AreEqual<uint64_t>(0, fmOff.memo->Seals(), L"no Begin seal yet");
				Assert::IsFalse(fmOff.memo->GpuGranted(),
					L"negative control: off-thread MemoFor MUST NOT run PlanNoLaneGpu / QueryCard");
				// CORE-7: the worker is not the recorded render tid, so MemoFor leaves the memo undeclared and the GPU form is refused
				// as WrongThread (checked before the dispatcher); the no-grant / no-fill checks above and below are unchanged.
				Assert::IsTrue(rOff.status == AcquireStatus::Unavailable && rOff.cause == AcquireCause::WrongThread,
					L"negative control: a GPU Acquire on the off-thread MemoFor is WrongThread");
				Assert::AreEqual(0, gpuCalls, L"off-thread MemoFor must not run GPU owner fill");
				Assert::AreEqual<uint64_t>(1, fmOff.memo->CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::WrongThread)]);
				Assert::IsTrue(AnyLine(fmOff.memo->StatusLines(), "asked off the render thread 1"));
			}

			// ---- 2. Protected Path: Render-thread MemoFor(host, 1) plans GPU on frame 1 with ZERO NoGpuDispatcher fallback ----
			sendLifecycle(&gpuHost, RE::Lifecycle::GpuCreated, reinterpret_cast<pl_gpu>(&fakeGpu));
			Assert::IsNull(sk.MemoOf(&gpuHost), L"gpuHost memo lazily created on first MemoFor");

			const Vpv::Skeleton::FrameMemo fmGpu = sk.MemoFor(&gpuHost, 1);
			Assert::IsTrue(fmGpu.Valid() && fmGpu.gpu == &fakeGpu, L"render-thread lazy memo carries pl_gpu");
			Assert::IsFalse(fmGpu.memo->LaneBound(), L"no-lane memo");
			Assert::IsTrue(fmGpu.memo->HasGpuDevice(), L"AttachMemoGpu ran before SetGpuDispatcherPresent(true)");
			Assert::IsTrue(fmGpu.memo->GpuGranted(), L"render-thread MemoFor(1) planned no-lane GPU grant on frame 1");

			const AcquireResult rFrame1 = fmGpu.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
			Assert::IsTrue(rFrame1.status == AcquireStatus::FilledAtRead && rFrame1.gpu.Valid(),
				L"render-thread frame-1 Acquire(Gpu) succeeds immediately before OnFrame(Begin)");
			Assert::AreEqual(1, gpuCalls, L"GPU owner fill ran once on frame 1");
			Assert::AreEqual<uint64_t>(1u << 20, fmGpu.memo->GpuBytes(), L"GPU spot bytes accounted against grant");
			Assert::AreEqual<uint64_t>(0, fmGpu.memo->CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::NoGpuDispatcher)],
				L"ZERO NoGpuDispatcher fallbacks on render-thread frame 1");
			Assert::IsFalse(AnyLine(fmGpu.memo->StatusLines(), "no GPU dispatcher"),
				L"status lines carry zero 'no GPU dispatcher' fallback on render-thread frame 1");

			// Render thread subsequently calling MemoFor(&offThreadHost, 1) plans it cleanly as well.
			const Vpv::Skeleton::FrameMemo fmOffOnRender = sk.MemoFor(&offThreadHost, 1);
			Assert::IsTrue(fmOffOnRender.Valid() && fmOffOnRender.memo->GpuGranted());
			const AcquireResult rOffAfterRender = fmOffOnRender.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
			Assert::IsTrue(rOffAfterRender.status == AcquireStatus::FilledAtRead && rOffAfterRender.gpu.Valid());
			Assert::AreEqual(2, gpuCalls);

			// ---- 3. Negative Control: CPU-only host (NO GpuCreated, WITH render-thread Begin) ----
			Assert::IsNull(sk.MemoOf(&cpuOnlyHost), L"no memo before lazy MemoFor on CPU-only host");
			const Vpv::Skeleton::FrameMemo fmCpu = sk.MemoFor(&cpuOnlyHost, 2);
			Assert::IsTrue(fmCpu.Valid() && fmCpu.gpu == nullptr, L"CPU-only lazy memo created without pl_gpu");
			Assert::IsFalse(fmCpu.memo->LaneBound(), L"CPU-only no-lane memo");
			Assert::IsFalse(fmCpu.memo->HasGpuDevice(), L"CPU-only host has no owner GPU device");

			sendBegin(&cpuOnlyHost, 2);
			Assert::AreEqual<uint64_t>(1, fmCpu.memo->Seals(), L"Begin sealed the CPU-only memo");

			const AcquireResult rCpu = fmCpu.memo->Acquire(kP1HalfLuma, 2, AcquireForm::Gpu);
			Assert::IsTrue(rCpu.status == AcquireStatus::Unavailable && rCpu.cause == AcquireCause::NoGpuDispatcher,
				L"negative control: CPU-only host MUST still fail with NoGpuDispatcher even after Begin");
			Assert::AreEqual(2, gpuCalls, L"negative control: GPU owner fill must not run on CPU-only host");
			Assert::AreEqual<uint64_t>(1, fmCpu.memo->CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::NoGpuDispatcher)]);
			Assert::IsTrue(AnyLine(fmCpu.memo->StatusLines(), "no GPU dispatcher 1"));

			// ---- 4. Teardown: GpuReleased drops the memo; fresh MemoFor + Begin without new GpuCreated returns NoGpuDispatcher ----
			sendLifecycle(&gpuHost, RE::Lifecycle::GpuReleased);
			Assert::IsNull(sk.MemoOf(&gpuHost), L"GpuReleased dropped the memo");

			const Vpv::Skeleton::FrameMemo fmAfterRel = sk.MemoFor(&gpuHost, 3);
			Assert::IsTrue(fmAfterRel.Valid() && fmAfterRel.gpu == nullptr && !fmAfterRel.memo->HasGpuDevice(),
				L"post-GpuReleased memo has no pl_gpu");
			sendBegin(&gpuHost, 3);
			const AcquireResult rAfterRel = fmAfterRel.memo->Acquire(kP1HalfLuma, 3, AcquireForm::Gpu);
			Assert::IsTrue(rAfterRel.status == AcquireStatus::Unavailable && rAfterRel.cause == AcquireCause::NoGpuDispatcher,
				L"post-GpuReleased MemoFor + Begin without new GpuCreated MUST return NoGpuDispatcher");
			Assert::AreEqual(2, gpuCalls, L"no GPU work after GpuReleased");

			sendLifecycle(&gpuHost, RE::Lifecycle::Shutdown);
			sendLifecycle(&offThreadHost, RE::Lifecycle::Shutdown);
			sendLifecycle(&cpuOnlyHost, RE::Lifecycle::Shutdown);
			Assert::IsNull(sk.MemoOf(&gpuHost), L"Shutdown cleaned up gpuHost");
			Assert::IsNull(sk.MemoOf(&offThreadHost), L"Shutdown cleaned up offThreadHost");
			Assert::IsNull(sk.MemoOf(&cpuOnlyHost), L"Shutdown cleaned up cpuOnlyHost");
		}

		// FIX3-D7: two-thread WARP stress test (real WARP D3D11 + libplacebo pl_gpu, real QueryCard without
		// SetCardForTesting). Thread 1 (render) loops GpuCreated -> MemoFor(1) -> Acquire -> GpuReleased while
		// Thread 2 (worker) concurrently hammers MemoFor(host, 1): zero off-thread QueryCard, zero UAF, and
		// frame-1 GPU presence on render thread every cycle, with negative control proving off-thread caller
		// never acquires GPU dispatcher before render thread.
		BEGIN_TEST_METHOD_ATTRIBUTE(MemoForNoLaneGpuTwoThreadWarpStress)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(MemoForNoLaneGpuTwoThreadWarpStress)
		{
			namespace RE = RendererExtension;

			struct WarpDevice {
				pl_log log = nullptr;
				pl_d3d11 d3d = nullptr;
				~WarpDevice()
				{
					if (d3d)
						pl_d3d11_destroy(&d3d);
					if (log)
						pl_log_destroy(&log);
				}
				bool Create()
				{
					pl_log_params lp{};
					lp.log_level = PL_LOG_NONE;
					log = pl_log_create(PL_API_VER, &lp);
					if (!log)
						return false;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams();
					d3d = pl_d3d11_create(log, &dp);
					return d3d != nullptr && d3d->gpu != nullptr && d3d->device != nullptr;
				}
			} warp;
			Assert::IsTrue(warp.Create(), L"failed to create WARP D3D11 / libplacebo device");

			LaneOffCfg offCfg;
			Vpv::Skeleton::SkeletonModule sk(offCfg.Loader());   // explicit analysis_lane=off (no-lane memo, real QueryCard path)
			int gpuCalls = 0;
			Assert::IsTrue(
				sk.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(&gpuCalls, 1u << 16, 1u << 16))
					== SkeletonMemo::Registration::Registered,
				L"P1 GPU owner fill registered");

			auto sendLifecycle = [&](const void* host, RE::Lifecycle kind, bool withGpu) {
				RE::LifecycleFacts f;
				f.host = host;
				f.kind = kind;
				if (withGpu) {
					f.gpu = warp.d3d->gpu;
					f.device = warp.d3d->device;
				}
				sk.OnLifecycle(f);
			};

			// ---- 1. In-Test Negative Control on WARP: off-thread MemoFor never acquires GPU dispatcher before render thread ----
			int negHost = 0;
			sendLifecycle(&negHost, RE::Lifecycle::GpuCreated, true);
			{
				AcquireResult offRes;
				bool offHadDevice = false;
				std::thread offThread([&]() {
					const Vpv::Skeleton::FrameMemo fm = sk.MemoFor(&negHost, 1);
					if (fm.Valid()) {
						offHadDevice = fm.memo->HasGpuDevice();
						offRes = fm.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
					}
				});
				offThread.join();
				Assert::IsTrue(offHadDevice, L"owner GPU device attached on lazy create");
				// SkeletonAcquire.cpp checks the form/render-thread gate (Gpu form without a declared render thread -> WrongThread)
				// BEFORE gpuPresent_ (NoGpuDispatcher), and an off-thread MemoFor never declares a render thread
				// (SkeletonModule.cpp), so the off-thread acquire is refused with exactly WrongThread and the GPU fill never runs.
				Assert::IsTrue(offRes.status == AcquireStatus::Unavailable && offRes.cause == AcquireCause::WrongThread && gpuCalls == 0,
					L"negative control: off-thread worker MUST NOT acquire GPU dispatcher before render thread (WrongThread, 0 GPU fills)");

				// Now render thread calls MemoFor(1) -> PlanNoLaneGpu runs real QueryCard + SetGpuDispatcherPresent(true).
				const Vpv::Skeleton::FrameMemo fmRender = sk.MemoFor(&negHost, 1);
				Assert::IsTrue(fmRender.Valid() && fmRender.gpu == warp.d3d->gpu && fmRender.memo->HasGpuDevice());
				const AcquireResult renderRes = fmRender.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
				Assert::IsTrue(renderRes.cause != AcquireCause::NoGpuDispatcher,
					L"render-thread frame-1 MemoFor sets GPU dispatcher present on real WARP device");
			}
			sendLifecycle(&negHost, RE::Lifecycle::GpuReleased, false);

			// ---- 2. Two-thread WARP stress: Thread 1 loops GpuCreated -> MemoFor(1) -> GpuReleased;
			//         Thread 2 concurrently hammers MemoFor(host, 1) ----
			int stressHost = 0;
			std::atomic<bool> stop{ false };
			std::atomic<bool> workerReady{ false };
			std::atomic<uint64_t> workerCalls{ 0 };
			std::atomic<uint64_t> workerOffThreadNoDispatcher{ 0 };
			struct ThreadJoinGuard {
				std::atomic<bool>& stopFlag;
				std::thread t;
				~ThreadJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (t.joinable())
						t.join();
				}
			} worker{ stop, std::thread([&]() {
				// Run at least one pre-GpuCreated MemoFor iteration before releasing the startup barrier
				// so concurrency is guaranteed from iter 0 and workerOffThreadNoDispatcher is deterministic.
				do {
					const Vpv::Skeleton::FrameMemo fm = sk.MemoFor(&stressHost, 1);
					workerCalls.fetch_add(1, std::memory_order_relaxed);
					if (fm.Valid()) {
						// Safe concurrent read on shared_ptr<SkeletonMemo> across GpuCreated/GpuReleased teardown.
						const auto& c = fm.memo->CountersOf(kP1HalfLuma);
						(void)c.unavailable[size_t(AcquireCause::NoGpuDispatcher)];
						if (!fm.memo->GpuGranted())
							workerOffThreadNoDispatcher.fetch_add(1, std::memory_order_relaxed);
					}
					if (!workerReady.load(std::memory_order_relaxed))
						workerReady.store(true, std::memory_order_release);
					std::this_thread::yield();
				} while (!stop.load(std::memory_order_acquire));
			}) };
			while (!workerReady.load(std::memory_order_acquire))
				std::this_thread::yield();

			for (int iter = 0; iter < 24; ++iter) {
				sendLifecycle(&stressHost, RE::Lifecycle::GpuCreated, true);
				const Vpv::Skeleton::FrameMemo fm = sk.MemoFor(&stressHost, 1);
				Assert::IsTrue(fm.Valid() && fm.gpu == warp.d3d->gpu,
					L"render-thread MemoFor(1) sees live WARP pl_gpu");
				Assert::IsTrue(fm.memo->HasGpuDevice(),
					L"AttachMemoGpu attached real WARP pl_dispatch before SetGpuDispatcherPresent(true)");
				const AcquireResult r = fm.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
				Assert::IsTrue(r.cause != AcquireCause::NoGpuDispatcher,
					L"render-thread frame-1 Acquire(Gpu) must never hit NoGpuDispatcher under concurrent worker stress");
				sendLifecycle(&stressHost, RE::Lifecycle::GpuReleased, false);
			}

			stop.store(true, std::memory_order_release);
			if (worker.t.joinable())
				worker.t.join();

			Assert::IsTrue(workerCalls.load() > 0, L"concurrent worker thread actively hammered MemoFor during stress");
			Assert::IsTrue(workerOffThreadNoDispatcher.load(std::memory_order_relaxed) > 0u,
				L"off-thread worker observed ungranted/no-dispatcher memo without triggering render-thread PlanNoLaneGpu");
			sendLifecycle(&stressHost, RE::Lifecycle::Shutdown, false);
			sendLifecycle(&negHost, RE::Lifecycle::Shutdown, false);
			Assert::IsNull(sk.MemoOf(&stressHost), L"Shutdown cleaned up stressHost");
			Assert::IsNull(sk.MemoOf(&negHost), L"Shutdown cleaned up negHost");
		}

		// K#1 Test 1: CopyPublished MUST reject stale-epoch entries immediately after BumpEpoch (before OnSeal)
		// and resume serving once re-filled in the new epoch.
		TEST_METHOD(CopyPublishedRejectsStaleEpochEntryAfterBumpEpoch)
		{
			SkeletonMemo m;
			std::atomic<uint8_t> fillByte{ 0xA1u };
			OwnerFill f;
			f.fill = [&fillByte](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				out.bytes.assign(64, fillByte.load(std::memory_order_acquire));
				return true;
			};
			Assert::IsTrue(m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, kLaneUnit, f)
				== SkeletonMemo::Registration::Registered);

			const AcquireResult r1 = m.Acquire(kP1HalfLuma, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r1.Ok() && r1.status == AcquireStatus::FilledAtRead && r1.cpuBytes == 64u && r1.cpu[0] == 0xA1u,
				L"initial fill published 0xA1 for seq 10");

			// In-test negative control: before BumpEpoch, CopyPublished succeeds and copies 0xA1.
			std::vector<uint8_t> beforeBuf(64, 0x00u);
			Assert::IsTrue(m.CopyPublished(kP1HalfLuma, 10u, beforeBuf.data(), beforeBuf.size()),
				L"negative control: CopyPublished succeeds before BumpEpoch");
			for (uint8_t b : beforeBuf)
				Assert::AreEqual<uint8_t>(0xA1u, b);

			// BumpEpoch WITHOUT OnSeal: stale-epoch entry stays in memo_ until OnSeal, but CopyPublished must refuse it.
			m.BumpEpoch(SkeletonMemo::InvalidateCause::Flush);
			std::vector<uint8_t> staleBuf(64, 0x5Au);
			Assert::IsFalse(m.CopyPublished(kP1HalfLuma, 10u, staleBuf.data(), staleBuf.size()),
				L"K#1: CopyPublished MUST reject stale-epoch entry after BumpEpoch before OnSeal");
			for (uint8_t b : staleBuf)
				Assert::AreEqual<uint8_t>(0x5Au, b, L"rejected CopyPublished must leave caller buffer untouched");

			// Re-acquire in new epoch produces 0xB2 and CopyPublished serves 0xB2.
			fillByte.store(0xB2u, std::memory_order_release);
			const AcquireResult r2 = m.Acquire(kP1HalfLuma, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r2.Ok() && r2.status == AcquireStatus::FilledAtRead && r2.cpuBytes == 64u && r2.cpu[0] == 0xB2u,
				L"re-acquire in new epoch produces 0xB2");

			std::vector<uint8_t> freshBuf(64, 0x00u);
			Assert::IsTrue(m.CopyPublished(kP1HalfLuma, 10u, freshBuf.data(), freshBuf.size()),
				L"CopyPublished succeeds in new epoch");
			for (uint8_t b : freshBuf)
				Assert::AreEqual<uint8_t>(0xB2u, b);

			Assert::AreEqual<uint64_t>(2u, m.CountersOf(kP1HalfLuma).ownerFillCalls);
			Assert::AreEqual<uint64_t>(1u, m.CountersOf(kP1HalfLuma).invalidatedRecompute);
		}

		// K#1 Test 2: a waiter blocked in cv_.wait on an in-flight Filling entry from an older epoch MUST NOT receive
		// the stale payload once BumpEpoch advances the epoch; it moves the stale entry to stale_, retries in the new
		// epoch, and leaves CpuBytes/GpuBytes accounting exact (zero underflow or double-subtract).
		TEST_METHOD(WaiterOnInFlightFillRetriesInNewEpochAfterBumpEpoch)
		{
			SkeletonMemo m;
			std::atomic<int> fillCalls{ 0 };
			std::atomic<bool> inFill1{ false };
			std::atomic<bool> releaseFill1{ false };
			std::atomic<bool> t2Ready{ false };

			OwnerFill f;
			f.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				const int call = fillCalls.fetch_add(1, std::memory_order_acq_rel) + 1;
				if (call == 1) {
					inFill1.store(true, std::memory_order_release);
					while (!releaseFill1.load(std::memory_order_acquire))
						std::this_thread::yield();
					out.bytes.assign(64, 0x11u);
					return true;
				}
				out.bytes.assign(64, 0x22u);
				return true;
			};
			Assert::IsTrue(m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, kLaneUnit, f)
				== SkeletonMemo::Registration::Registered);

			AcquireResult r1;
			AcquireResult r2;

			struct ThreadJoinGuard {
				std::atomic<bool>& releaseFlag;
				std::thread t1;
				std::thread t2;
				explicit ThreadJoinGuard(std::atomic<bool>& rf) : releaseFlag(rf) {}
				~ThreadJoinGuard()
				{
					releaseFlag.store(true, std::memory_order_release);
					if (t1.joinable())
						t1.join();
					if (t2.joinable())
						t2.join();
				}
			} threads(releaseFill1);

			threads.t1 = std::thread([&]() {
				r1 = m.Acquire(kP1HalfLuma, 7u, AcquireForm::Cpu);
			});
			while (!inFill1.load(std::memory_order_acquire))
				std::this_thread::yield();

			threads.t2 = std::thread([&]() {
				t2Ready.store(true, std::memory_order_release);
				r2 = m.Acquire(kP1HalfLuma, 7u, AcquireForm::Cpu);
			});
			while (!t2Ready.load(std::memory_order_acquire))
				std::this_thread::yield();
			// S6-H4: deterministically wait until Thread 2 is parked inside cv_.wait (ActiveWaiterCount() == 1).
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
				while (m.ActiveWaiterCount() < 1u && std::chrono::steady_clock::now() < deadline)
					std::this_thread::yield();
			}
			Assert::AreEqual<size_t>(1u, m.ActiveWaiterCount(),
				L"Thread 2 must be parked in cv_.wait on fill #1 before BumpEpoch");

			m.BumpEpoch(SkeletonMemo::InvalidateCause::Reset);
			releaseFill1.store(true, std::memory_order_release);

			if (threads.t1.joinable())
				threads.t1.join();
			if (threads.t2.joinable())
				threads.t2.join();

			// W23-SK-M1 (0fd081fdb): when BumpEpoch runs mid-fill, Thread 1's own Acquire must fail closed with FrameReleased
			// instead of returning stale-epoch payload 0x11, while fillCalls proves fill #1 genuinely ran.
			Assert::IsTrue(!r1.Ok() && r1.status == AcquireStatus::Unavailable && r1.cause == AcquireCause::FrameReleased,
				L"W23-SK-M1: Thread 1 in-flight fill invalidated by BumpEpoch fails closed with FrameReleased");

			// K#1 protection: Thread 2 woke from cv_.wait, rejected stale 0x11, and filled 0x22 in the new epoch.
			Assert::IsTrue(r2.Ok() && r2.status == AcquireStatus::FilledAtRead && r2.cpuBytes == 64u,
				L"K#1: waiter retried and filled in new epoch instead of reusing stale 0x11");
			for (size_t i = 0; i < r2.cpuBytes; ++i)
				Assert::AreEqual<uint8_t>(0x22u, r2.cpu[i], L"K#1: waiter received fresh new-epoch 0x22 payload");

			Assert::AreEqual(2, fillCalls.load(), L"owner fill ran twice (once in old epoch, once in new epoch)");
			Assert::AreEqual<uint64_t>(2u, m.CountersOf(kP1HalfLuma).ownerFillCalls);
			Assert::AreEqual<size_t>(1u, m.MemoCount(), L"memo holds only the single new-epoch entry");
			Assert::AreEqual<uint64_t>(64u, m.CpuBytes(),
				L"CpuBytes accounts ONLY for the new-epoch 64-byte entry (no stale leak or double-subtract)");
			Assert::AreEqual<uint64_t>(0u, m.GpuBytes());

			std::vector<uint8_t> pub(64, 0x00u);
			Assert::IsTrue(m.CopyPublished(kP1HalfLuma, 7u, pub.data(), pub.size()));
			Assert::AreEqual<uint8_t>(0x22u, pub[0]);

			// OnSeal drains stale_ and releases the new-epoch entry cleanly without byte underflow.
			m.OnSeal(8u);
			Assert::AreEqual<size_t>(0u, m.MemoCount());
			Assert::AreEqual<uint64_t>(0u, m.CpuBytes());
			Assert::AreEqual<uint64_t>(0u, m.GpuBytes());
		}

		// K#2 parity test: single-pass OnSeal(10) matches all three predicates (frameScoped, epoch != ep,
		// seq < EdgeLocked(seq, e.keep)), retires fence-guarded GPU entries, and preserves exact bytes/counters.
		TEST_METHOD(OnSealSinglePassMatchesAllThreePredicates)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			m.SetKeepFrames(2u);   // back = 2 -> EdgeLocked(10, 0) = 8; EdgeLocked(10, 6) = 4
			m.SetGpuDispatcherPresent(true);
			m.SetGpuBudget(true, 1u << 20);
			std::atomic<uint64_t> completedFence{ 10u };
			m.SetFenceCompleted([&completedFence]() { return completedFence.load(std::memory_order_acquire); });

			auto makeCpuFill = [](size_t bytes, uint8_t pat, bool frameScoped, uint8_t keepFrames) {
				OwnerFill f;
				f.frameScoped = frameScoped;
				f.keepFrames = keepFrames;
				f.fill = [bytes, pat](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					out.bytes.assign(bytes, pat);
					return true;
				};
				return f;
			};

			// Entry 2: stale-epoch CPU entry at seq = 10 (32 bytes, 0xE2) — filled BEFORE BumpEpoch.
			Assert::IsTrue(m.RegisterOwnerFill(kP4SourceStats, AcquireForm::Cpu, kLaneUnit,
				makeCpuFill(32u, 0xE2u, false, 0u)) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(m.Acquire(kP4SourceStats, 10u, AcquireForm::Cpu).Ok());
			m.BumpEpoch(SkeletonMemo::InvalidateCause::Flush);

			// Entry 1: frameScoped CPU entry at seq = 10 (16 bytes, 0xF1) — current epoch.
			Assert::IsTrue(m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, kLaneUnit,
				makeCpuFill(16u, 0xF1u, true, 0u)) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 10u, AcquireForm::Cpu).Ok());

			// Entry 3 (seq = 5, below edge 8 -> released) and Entry 6 (seq = 9, >= edge 8 -> survives): 64 bytes, 0xA3.
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit,
				makeCpuFill(64u, 0xA3u, false, 0u)) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 5u, AcquireForm::Cpu).Ok());
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 9u, AcquireForm::Cpu).Ok());

			// Entry 4: current-epoch CPU entry at seq = 5 with keep = 6 (EdgeLocked(10, 6) = 4, 5 >= 4 -> survives): 48 bytes, 0xB4.
			Assert::IsTrue(m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit,
				makeCpuFill(48u, 0xB4u, false, 6u)) == SkeletonMemo::Registration::Registered);
			Assert::IsTrue(m.Acquire(kP11RegionBlockStats, 5u, AcquireForm::Cpu).Ok());

			// Entry 5: current-epoch GPU entry at seq = 5 with keep = 0 and incomplete read fence 99 > 10 -> moves to retired_.
			int gpuCalls = 0;
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit,
				GpuFill(&gpuCalls, 4096u, 4096u)) == SkeletonMemo::Registration::Registered);
			const AcquireResult rGpu5 = m.Acquire(kP10GrainSplit, 5u, AcquireForm::Gpu);
			Assert::IsTrue(rGpu5.Ok() && rGpu5.gpu.Valid());
			m.NoteGpuRead(rGpu5, 99u);

			// Pre-seal inventory check.
			Assert::AreEqual<size_t>(6u, m.MemoCount());
			Assert::AreEqual<uint64_t>(32u + 16u + 64u + 64u + 48u, m.CpuBytes());
			Assert::AreEqual<uint64_t>(4096u, m.GpuBytes());
			Assert::AreEqual<size_t>(0u, m.RetiredPending());

			// Single-pass OnSeal(10).
			m.OnSeal(10u);

			// Exact surviving set: ONLY Entry 4 (kP11 seq 5, 48B) and Entry 6 (kP10 seq 9, 64B).
			Assert::AreEqual<size_t>(2u, m.MemoCount(), L"only keep=6 seq=5 and keep=0 seq=9 survive OnSeal(10)");
			Assert::AreEqual<uint64_t>(48u + 64u, m.CpuBytes(), L"exact surviving CpuBytes == 112");
			Assert::AreEqual<uint64_t>(0u, m.GpuBytes(), L"released GPU entry subtracted from GpuBytes");
			Assert::AreEqual<size_t>(1u, m.RetiredPending(), L"GPU entry with incomplete fence 99 > 10 queued in retired_");

			// Per-key CopyPublished verification.
			std::vector<uint8_t> b16(16, 0u), b32(32, 0u), b48(48, 0u), b64(64, 0u);
			Assert::IsFalse(m.CopyPublished(kP1HalfLuma, 10u, b16.data(), b16.size()),
				L"frameScoped entry at seq 10 released");
			Assert::IsFalse(m.CopyPublished(kP4SourceStats, 10u, b32.data(), b32.size()),
				L"stale-epoch entry at seq 10 released");
			Assert::IsFalse(m.CopyPublished(kP10GrainSplit, 5u, b64.data(), b64.size()),
				L"keep=0 seq=5 below edge 8 released");
			Assert::IsTrue(m.CopyPublished(kP11RegionBlockStats, 5u, b48.data(), b48.size()) && b48[0] == 0xB4u,
				L"keep=6 seq=5 >= EdgeLocked(10, 6)=4 survived");
			Assert::IsTrue(m.CopyPublished(kP10GrainSplit, 9u, b64.data(), b64.size()) && b64[0] == 0xA3u,
				L"keep=0 seq=9 >= edge 8 survived");

			// Exact released counters per product.
			Assert::AreEqual<uint64_t>(1u, m.CountersOf(kP1HalfLuma).released);
			Assert::AreEqual<uint64_t>(1u, m.CountersOf(kP4SourceStats).released);
			Assert::AreEqual<uint64_t>(2u, m.CountersOf(kP10GrainSplit).released);   // seq 5 CPU + seq 5 GPU
			Assert::AreEqual<uint64_t>(0u, m.CountersOf(kP11RegionBlockStats).released);

			// Once fence completes (100 >= 99), OnSeal(11) retires the pending GPU spot while keeping both survivors.
			completedFence.store(100u, std::memory_order_release);
			m.OnSeal(11u);
			Assert::AreEqual<size_t>(0u, m.RetiredPending(), L"retired GPU spot drains once fence 100 completes");
			Assert::AreEqual<size_t>(2u, m.MemoCount());
			Assert::AreEqual<uint64_t>(112u, m.CpuBytes());
		}

		// ---- Bug #6 (p3-audit/bug6-diagnosis.md s6): compute-once of zero-work frame-scoped views (red team) ----
		// The once-accounting is read from the ComputeOnce registry (calls / frames / dupFrames per row), never from log text.

		// Bug #6 shape: the matcher's P13(N) view (frame N-1), released at OnSeal(N), re-acquired at Entrance of N on the SAME
		// texture (the upload was shared). The second fill is a re-publication, not a computation: not a duplicate. In the same
		// memo and registry an OWNED frame-scoped CPU refill of another product across the same seal stays a duplicate.
		TEST_METHOD(ComputeOnceViewRepublishedAcrossSealIsNotADuplicate)
		{
			ComputeOnceScope co(true);
			P13Rig rig;
			std::atomic<int> cpuCalls{ 0 };
			OwnerFill owned = CountingFill(&cpuCalls);
			owned.frameScoped = true;
			rig.m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, owned);
			const uint64_t n = 41;
			rig.Begin(n - 1);
			rig.OfferEntrance(n - 1, 0);
			rig.OfferMatcher(n, 1);
			const AcquireResult matcher = rig.Acquire(n);
			ExpectFilledView(matcher, &rig.tex[1], L"frame N-1: the matcher's P13(N) view filled");
			const std::string p13 = OnlyAcquireUnit();
			Assert::IsTrue(rig.m.Acquire(kP10GrainSplit, n, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"owned CPU(N)");

			rig.Begin(n);
			Assert::AreEqual<size_t>(0u, rig.m.MemoCount(), L"OnSeal(N) still releases every frame-scoped spot (s2.3)");
			rig.OfferEntrance(n, 1);
			const AcquireResult entrance = rig.Acquire(n);
			ExpectFilledView(entrance, matcher.gpu.resource, L"Entrance N: the fill ran again, on the matcher's texture");
			Assert::IsTrue(rig.m.Acquire(kP10GrainSplit, n, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"owned refill");
			Assert::AreEqual(2, cpuCalls.load(), L"the owned CPU fill really ran twice");

			const AcquireCounters c = rig.Counters();
			Assert::IsTrue(c.filledAtRead == 2 && c.ownerFillCalls == 2 && c.reusedMemo == 0, L"counters unchanged by the fix");
			std::string p10;
			for (const ComputeOnce::UnitRow& r : AcquireRows())
				if (r.unit != p13)
					p10 = r.unit;
			Assert::IsFalse(p10.empty(), L"the owned product has its own acquire row");
			ExpectRow(p10, 2, 1, 1, 2, L"control: an owned refill across the seal is still a duplicate");
			ExpectRow(p13, 1, 1, 0, 1, L"Bug #6: the same zero-work view re-published across the seal is noted once");
		}

		// The rule is generic: a plain VIEW owner of another product (view = true, per-result Scope::Frame, caller-controlled
		// resource) gets the same treatment, and a different resource for the same key is still flagged.
		TEST_METHOD(ComputeOnceViewOfAnyOwnerRepublishedAcrossSealIsNotADuplicate)
		{
			ComputeOnceScope co(true);
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			int texA = 0;
			int texB = 0;
			void* current = &texA;
			int calls = 0;
			OwnerFill view;
			view.view = true;
			view.fill = [&current, &calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				++calls;
				out.scope = OwnerFillOutput::Scope::Frame;
				out.gpu.resource = current;
				out.gpu.bytes = 0;
				return true;
			};
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, view)
				== SkeletonMemo::Registration::Registered, L"view owner registered");
			const uint64_t n = 12;
			m.OnSeal(n - 1);
			ExpectFilledView(m.Acquire(kP10GrainSplit, n, AcquireForm::Gpu), &texA, L"view of N in frame N-1");
			const std::string unit = OnlyAcquireUnit();
			m.OnSeal(n);
			Assert::AreEqual<size_t>(0u, m.MemoCount(), L"the view went with its render frame");
			ExpectFilledView(m.Acquire(kP10GrainSplit, n, AcquireForm::Gpu), &texA, L"view of N again in frame N, same texture");
			ExpectRow(unit, 1, 1, 0, 1, L"same resource re-published: noted once");

			ExpectFilledView(m.Acquire(kP10GrainSplit, n + 1, AcquireForm::Gpu), &texA, L"view of N+1 in frame N");
			m.OnSeal(n + 1);
			current = &texB;
			ExpectFilledView(m.Acquire(kP10GrainSplit, n + 1, AcquireForm::Gpu), &texB, L"N+1 again, a DIFFERENT texture");
			Assert::AreEqual(4, calls, L"every fill ran");
			Assert::AreEqual<uint64_t>(4u, m.CountersOf(kP10GrainSplit).filledAtRead, L"filledAtRead unchanged");
			ExpectRow(unit, 3, 2, 1, 2, L"only the different-resource refill of N+1 is a duplicate");
		}

		// A steady run (two upload textures reused alternately, as a double buffer) with one reuse miss: frame kMiss is uploaded
		// again into a third texture. Only that frame is a duplicate.
		TEST_METHOD(ComputeOnceViewSteadyRunFlagsOnlyTheReuseMiss)
		{
			ComputeOnceScope co(true);
			P13Rig rig;
			const uint64_t frames = 400;
			const uint64_t kMiss = 200;
			std::string unit;
			uint64_t filled = 0;
			for (uint64_t n = 1; n <= frames; ++n) {
				rig.Begin(n);
				rig.OfferEntrance(n, n == kMiss ? 2u : size_t(n % 2u));
				filled += rig.Acquire(n).status == AcquireStatus::FilledAtRead ? 1u : 0u;
				if (n == 1)
					unit = OnlyAcquireUnit();
				rig.OfferMatcher(n + 1, size_t((n + 1) % 2u));
				filled += rig.Acquire(n + 1).status == AcquireStatus::FilledAtRead ? 1u : 0u;
			}
			Assert::AreEqual<uint64_t>(2u * frames, filled, L"every acquire ran its fill (the views are frame-scoped)");
			Assert::AreEqual<uint64_t>(2u * frames, rig.Counters().filledAtRead, L"filledAtRead unchanged");
			ExpectRow(unit, frames + 2u, frames + 1u, 1, 2, L"one note per frame, plus the one real reuse miss");
		}

		// NEGATIVE CONTROL (a): the Bug #6 sequence, but the Entrance view is a DIFFERENT texture (a second upload of frame N).
		// It must stay a duplicate, whatever the callers.
		TEST_METHOD(ComputeOnceViewOfADifferentResourceStaysADuplicate)
		{
			ComputeOnceScope co(true);
			P13Rig rig;
			const uint64_t n = 9;
			rig.Begin(n - 1);
			rig.OfferMatcher(n, 0);
			const AcquireResult matcher = rig.Acquire(n);
			ExpectFilledView(matcher, &rig.tex[0], L"matcher view of N");
			const std::string unit = OnlyAcquireUnit();
			rig.Begin(n);
			rig.OfferEntrance(n, 2);
			const AcquireResult entrance = rig.Acquire(n);
			ExpectFilledView(entrance, &rig.tex[2], L"Entrance view of N on another texture");
			Assert::IsTrue(entrance.gpu.resource != matcher.gpu.resource, L"two different resources for one key");
			Assert::AreEqual<uint64_t>(2u, rig.Counters().filledAtRead, L"both fills ran");
			ExpectRow(unit, 2, 1, 1, 2, L"a real second upload of frame N is still flagged");
		}

		// NEGATIVE CONTROL: OWNED fills refilled for the same key after the seal stay duplicates even on the same resource:
		// (a) a fill with bytes (an owned texture, Scope::Frame); (b) a 0-byte result whose fill ALLOCATED through its context.
		TEST_METHOD(ComputeOnceViewOwnedRefillStaysADuplicate)
		{
			ComputeOnceScope co(true);
			const uint64_t n = 21;
			{
				SkeletonMemo m;
				m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
				m.SetGpuDispatcherPresent(true);
				m.SetGpuBudget(true, 1u << 20);
				static int ownedTex = 0;
				int calls = 0;
				OwnerFill f;
				f.reserveBytes = 4096;
				f.fill = [&calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					++calls;
					out.scope = OwnerFillOutput::Scope::Frame;
					out.gpu.resource = &ownedTex;
					out.gpu.bytes = 4096;
					out.gpu.keepAlive = std::make_shared<int>(calls);
					return true;
				};
				m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, f);
				m.OnSeal(n - 1);
				const AcquireResult a = m.Acquire(kP10GrainSplit, n, AcquireForm::Gpu);
				Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.gpu.bytes == 4096u, L"owned fill of N (ahead)");
				const std::string unit = OnlyAcquireUnit();
				m.OnSeal(n);
				const AcquireResult b = m.Acquire(kP10GrainSplit, n, AcquireForm::Gpu);
				Assert::IsTrue(b.status == AcquireStatus::FilledAtRead && b.gpu.resource == a.gpu.resource, L"refilled, same resource");
				Assert::AreEqual(2, calls, L"the owned fill ran twice");
				ExpectRow(unit, 2, 1, 1, 2, L"(a) owned bytes refilled: a duplicate");
			}
			ComputeOnce::Global().Reset();
			{
				struct FakeDevice : IOwnerGpuDevice
				{
					int gpu = 0, dispatch = 0, texture = 0;
					void* OwnerGpu() const override { return const_cast<int*>(&gpu); }
					void* OwnerDispatch() const override { return const_cast<int*>(&dispatch); }
					bool CreateOwnerTexture(const TexShape& shape, GpuMemoHandle& out, std::string&) override
					{
						out.resource = &texture;
						out.width = shape.w;
						out.height = shape.h;
						out.keepAlive = std::make_shared<int>(1);
						return true;
					}
				} device;
				SkeletonMemo m;
				m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
				m.SetGpuDispatcherPresent(true);
				m.SetGpuBudget(true, 1u << 20);
				m.SetGpuDevice(&device);
				static int published = 0;
				OwnerFill f;
				f.hybridViewOrOwned = true;
				f.frameScoped = true;
				f.fill = [](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
					GpuMemoHandle scratch;
					std::string why;
					if (r.gpu == nullptr || !r.gpu->Allocate(TexShape{ 16, 8, TexFormat::R16 }, scratch, why))
						return false;
					out.scope = OwnerFillOutput::Scope::Frame;
					out.gpu.resource = &published;
					out.gpu.bytes = 0;
					out.gpu.keepAlive = scratch.keepAlive;
					return true;
				};
				m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, f);
				m.OnSeal(n - 1);
				ExpectFilledView(m.Acquire(kP10GrainSplit, n, AcquireForm::Gpu), &published, L"0-byte result of an allocating fill");
				const std::string unit = OnlyAcquireUnit();
				m.OnSeal(n);
				ExpectFilledView(m.Acquire(kP10GrainSplit, n, AcquireForm::Gpu), &published, L"refilled, same resource");
				Assert::AreEqual<uint64_t>(2u, m.CountersOf(kP10GrainSplit).gpuAllocMade, L"each fill allocated a texture");
				ExpectRow(unit, 2, 1, 1, 2, L"(b) a fill that allocated is work: a duplicate");
				m.SetGpuDevice(nullptr);
			}
		}

		// NEGATIVE CONTROL (b): the same zero-work view on the same texture after a discontinuity (BumpEpoch) is a new view and
		// is noted again (fail closed): across the seal, and within one render frame.
		TEST_METHOD(ComputeOnceViewAfterEpochBumpIsNotedAgain)
		{
			ComputeOnceScope co(true);
			P13Rig rig;
			const uint64_t n = 30;
			rig.Begin(n - 1);
			rig.OfferMatcher(n, 1);
			ExpectFilledView(rig.Acquire(n), &rig.tex[1], L"matcher view of N");
			const std::string unit = OnlyAcquireUnit();
			rig.m.BumpEpoch(SkeletonMemo::InvalidateCause::Discontinuity);
			rig.Begin(n);
			rig.OfferEntrance(n, 1);
			ExpectFilledView(rig.Acquire(n), &rig.tex[1], L"Entrance view of N in the new epoch, same texture");
			Assert::AreEqual<uint64_t>(1u, rig.Counters().invalidatedRecompute, L"the refill is after the invalidation");
			ExpectRow(unit, 2, 1, 1, 2, L"across the seal: a new epoch is a new view");

			ComputeOnce::Global().Reset();
			const uint64_t k = n + 5;
			rig.Begin(k);
			rig.OfferEntrance(k, 0);
			ExpectFilledView(rig.Acquire(k), &rig.tex[0], L"view of K");
			rig.m.BumpEpoch(SkeletonMemo::InvalidateCause::Discontinuity);
			ExpectFilledView(rig.Acquire(k), &rig.tex[0], L"view of K after the bump, same frame, same texture");
			ExpectRow(unit, 2, 1, 1, 2, L"within the frame: a new epoch is a new view");
		}

		// Pruning: the record of a view of N goes at OnSeal(N+1); a later view of N on the same texture (kept frames) is noted again.
		TEST_METHOD(ComputeOnceViewRecordIsPrunedBySeal)
		{
			ComputeOnceScope co(true);
			P13Rig rig;
			rig.m.SetKeepFrames(1);
			const uint64_t n = 50;
			rig.Begin(n);
			rig.OfferEntrance(n, 0);
			ExpectFilledView(rig.Acquire(n), &rig.tex[0], L"Entrance view of N");
			const std::string unit = OnlyAcquireUnit();
			rig.Begin(n + 1);
			Assert::AreEqual<size_t>(0u, rig.m.MemoCount(), L"the frame-scoped view released at OnSeal(N+1)");
			rig.OfferMatcher(n, 0);
			ExpectFilledView(rig.Acquire(n), &rig.tex[0], L"N (a kept frame) viewed again in frame N+1, same texture");
			ExpectRow(unit, 2, 1, 1, 2, L"the record was pruned by OnSeal(N+1): noted again");
		}

		// NEGATIVE CONTROL (c): a real duplicate compute of ANOTHER product (an owned frame-scoped CPU fill refilled after the seal)
		// stays flagged: the detector is not weakened globally.
		TEST_METHOD(ComputeOnceViewRealDuplicateOfAnotherProductStaysFlagged)
		{
			ComputeOnceScope co(true);
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			OwnerFill f = CountingFill(&calls);
			f.frameScoped = true;
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f);
			const uint64_t n = 7;
			m.OnSeal(n - 1);
			const AcquireResult a = m.Acquire(kP10GrainSplit, n, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead, L"CPU fill of N");
			const std::string unit = OnlyAcquireUnit();
			m.OnSeal(n);
			const AcquireResult b = m.Acquire(kP10GrainSplit, n, AcquireForm::Cpu);
			Assert::IsTrue(b.status == AcquireStatus::FilledAtRead, L"CPU refill of N");
			Assert::AreEqual(2, calls.load(), L"computed twice");
			Assert::AreEqual<uint64_t>(2u, m.CountersOf(kP10GrainSplit).filledAtRead);
			ExpectRow(unit, 2, 1, 1, 2, L"a real duplicate compute is flagged");
		}

		// Off path: with the detector off nothing is recorded, and the Bug #6 sequence gives the same results and counters as
		// with it on (the fix changes only whether a diagnostic Note is emitted).
		TEST_METHOD(ComputeOnceViewOffPathIsUnchanged)
		{
			const uint64_t n = 17;
			AcquireCounters off;
			AcquireCounters on;
			for (int pass = 0; pass < 2; ++pass) {
				ComputeOnceScope co(pass == 1);
				P13Rig rig;
				rig.Begin(n - 1);
				rig.OfferMatcher(n, 1);
				ExpectFilledView(rig.Acquire(n), &rig.tex[1], L"matcher view of N");
				rig.Begin(n);
				rig.OfferEntrance(n, 1);
				ExpectFilledView(rig.Acquire(n), &rig.tex[1], L"Entrance view of N");
				if (pass == 0) {
					Assert::IsTrue(ComputeOnce::Global().Rows().empty() && ComputeOnce::Global().Gaps().empty(), L"off: nothing recorded");
					off = rig.Counters();
				} else {
					Assert::IsFalse(AcquireRows().empty(), L"on: the detector saw the fills (not vacuous)");
					on = rig.Counters();
				}
			}
			Assert::IsTrue(off.filledAtRead == 2 && off.ownerFillCalls == 2, L"off: both fills ran");
			Assert::IsTrue(off.filledAtRead == on.filledAtRead && off.ownerFillCalls == on.ownerFillCalls, L"same fills");
			Assert::IsTrue(off.reusedMemo == on.reusedMemo && off.released == on.released, L"same reuse / release");
			Assert::IsTrue(off.aheadFilled == on.aheadFilled && off.Unavailable() == on.Unavailable(), L"same ahead / causes");
		}

		// Within one render frame: the second acquire is Reused, one fill and one note, as before.
		TEST_METHOD(ComputeOnceViewWithinFrameIsReusedAndNotedOnce)
		{
			ComputeOnceScope co(true);
			P13Rig rig;
			const uint64_t n = 5;
			rig.Begin(n);
			rig.OfferEntrance(n, 0);
			const AcquireResult a = rig.Acquire(n);
			ExpectFilledView(a, &rig.tex[0], L"first acquire fills");
			const std::string unit = OnlyAcquireUnit();
			const AcquireResult b = rig.Acquire(n);
			Assert::IsTrue(b.status == AcquireStatus::Reused && b.gpu.resource == a.gpu.resource, L"second acquire reused");
			const AcquireCounters c = rig.Counters();
			Assert::IsTrue(c.ownerFillCalls == 1 && c.filledAtRead == 1 && c.reusedMemo == 1, L"one fill, one reuse");
			ExpectRow(unit, 1, 1, 0, 1, L"one note");
		}
	};

	// G0 gate (owner rule 2026-11-13, refs/129 COMMON RULE): RECURSIVE get-or-compute-and-publish. A fill that needs a
	// prerequisite asks for it through Acquire; the prerequisite's OWNER computes it once and PUBLISHES it; later readers reuse
	// it. The re-entrancy guard is per key, cycles are detected by key (same thread and across threads), no lock is held across
	// a nested fill. Every scenario runs bounded on its own thread: a deadlock fails the test instead of hanging the run.
	template <class F>
	bool RunsWithin(F f, int ms)
	{
		auto done = std::make_shared<std::promise<void>>();
		std::future<void> fut = done->get_future();
		std::thread t([f, done]() mutable {
			try {
				f();
				done->set_value();
			} catch (...) {
				done->set_exception(std::current_exception());
			}
		});
		if (fut.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready) {
			t.join();
			fut.get();
			return true;
		}
		t.detach();   // deadlocked: the state is shared_ptr-owned by the thread; the test fails
		return false;
	}

	void Fill8(OwnerFillOutput& out, uint8_t v) { out.bytes.assign(8, v); }

	bool WaitFlag(const std::atomic<bool>& f)
	{
		for (int i = 0; i < 5000 && !f.load(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		return f.load();
	}

	TEST_CLASS(SkeletonAcquireNestedTests)
	{
	public:
		// B's owner fill needs A: it calls Acquire(A); A is computed by A's owner and PUBLISHED; a second reader of A gets
		// Reused (the same spot); A computed exactly once for the frame. While A's fill runs (nested inside B's), another
		// thread's Acquire of a different key completes: no lock is held across the nested fill.
		TEST_METHOD(NestedFillPublishesThePrerequisite)
		{
			struct S {
				SkeletonMemo m;
				std::atomic<int> aCalls{ 0 }, aOther{ 0 }, bCalls{ 0 };
				AcquireStatus inner = AcquireStatus::Unavailable;
				const uint8_t* innerCpu = nullptr;
				bool otherKeyProceeded = false;
				AcquireResult a2, b1, b2;
			};
			auto st = std::make_shared<S>();
			S* p = st.get();
			OwnerFill fa;
			fa.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				if (r.seq != 5) {
					p->aOther.fetch_add(1);
					Fill8(out, 0x22);
					return true;
				}
				p->aCalls.fetch_add(1);
				// A different key (A, frame 6) from another thread while this nested fill runs: must not block.
				SkeletonMemo* mm = &memo;
				std::future<AcquireResult> other = std::async(std::launch::async, [mm]() { return mm->Acquire(kP10GrainSplit, 6, AcquireForm::Cpu); });
				p->otherKeyProceeded = other.wait_for(std::chrono::seconds(3)) == std::future_status::ready && other.get().Ok();
				Fill8(out, 0xA5);
				return true;
			};
			OwnerFill fb;
			fb.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->bCalls.fetch_add(1);
				const AcquireResult a = memo.Acquire(kP10GrainSplit, r.seq, AcquireForm::Cpu);   // the prerequisite, via Acquire
				p->inner = a.status;
				p->innerCpu = a.cpu;
				if (!a.Ok() || a.cpuBytes != 8u)
					return false;
				out.bytes.assign(a.cpu, a.cpu + a.cpuBytes);
				out.bytes[0] ^= 0xFF;   // B derived from A
				return true;
			};
			Assert::IsTrue(st->m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fa) == SkeletonMemo::Registration::Registered, L"A owner");
			Assert::IsTrue(st->m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, fb) == SkeletonMemo::Registration::Registered, L"B owner");
			const bool ran = RunsWithin([st]() {
				st->b1 = st->m.Acquire(kP11RegionBlockStats, 5, AcquireForm::Cpu);
				st->a2 = st->m.Acquire(kP10GrainSplit, 5, AcquireForm::Cpu);   // a later reader of the prerequisite
				st->b2 = st->m.Acquire(kP11RegionBlockStats, 5, AcquireForm::Cpu);
			}, 10000);
			Assert::IsTrue(ran, L"nested Acquire completes (no lock across the nested fill, no global guard)");
			Assert::IsTrue(st->b1.status == AcquireStatus::FilledAtRead && st->b1.cpuBytes == 8u && st->b1.cpu[0] == uint8_t(0xA5 ^ 0xFF), L"B filled from A");
			Assert::IsTrue(st->inner == AcquireStatus::FilledAtRead, L"inside B's fill, A was computed by ITS owner (filled at read)");
			Assert::IsTrue(st->a2.status == AcquireStatus::Reused && st->a2.source == AcquireSource::Memo, L"the second reader of A reuses the publication");
			Assert::IsTrue(st->a2.cpu == st->innerCpu && st->a2.cpu[0] == 0xA5, L"the same published spot");
			Assert::IsTrue(st->b2.status == AcquireStatus::Reused, L"B reused");
			Assert::AreEqual(1, st->aCalls.load(), L"A computed exactly once for the frame");
			Assert::AreEqual(1, st->bCalls.load(), L"B computed exactly once for the frame");
			Assert::IsTrue(st->otherKeyProceeded && st->aOther.load() == 1, L"another key proceeded during the nested fill");
			const AcquireCounters ca = st->m.CountersOf(kP10GrainSplit);
			Assert::IsTrue(ca.ownerFillCalls == 2 && ca.filledAtRead == 2 && ca.reusedMemo == 1 && ca.Unavailable() == 0, L"A counted: frames 5 and 6 once each, one reuse");
		}

		// A -> B -> A on one thread: the inner A is refused (Reentrant, by key), visible; nothing deadlocks; each fill ran once.
		TEST_METHOD(CycleOnOneThreadIsDetectedByKey)
		{
			struct S {
				SkeletonMemo m;
				std::atomic<int> aCalls{ 0 }, bCalls{ 0 };
				AcquireCause innerA = AcquireCause::None;
				AcquireStatus innerB = AcquireStatus::Unavailable;
				AcquireResult outer;
			};
			auto st = std::make_shared<S>();
			S* p = st.get();
			OwnerFill fa;
			fa.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->aCalls.fetch_add(1);
				p->innerB = memo.Acquire(kP11RegionBlockStats, r.seq, AcquireForm::Cpu).status;
				Fill8(out, 0x11);
				return true;
			};
			OwnerFill fb;
			fb.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->bCalls.fetch_add(1);
				p->innerA = memo.Acquire(kP10GrainSplit, r.seq, AcquireForm::Cpu).cause;   // closes the cycle
				Fill8(out, 0x33);
				return true;
			};
			st->m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fa);
			st->m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, fb);
			const bool ran = RunsWithin([st]() { st->outer = st->m.Acquire(kP10GrainSplit, 2, AcquireForm::Cpu); }, 10000);
			Assert::IsTrue(ran, L"A -> B -> A does not deadlock");
			Assert::IsTrue(st->innerA == AcquireCause::Reentrant, L"the cycle is refused by key");
			Assert::IsTrue(st->innerB == AcquireStatus::FilledAtRead && st->outer.status == AcquireStatus::FilledAtRead, L"B and A complete");
			Assert::IsTrue(st->aCalls.load() == 1 && st->bCalls.load() == 1, L"each fill once");
			Assert::IsTrue(st->m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::Reentrant)] == 1, L"counted");
			Assert::IsTrue(AnyLine(st->m.StatusLines(), "owner fill asked for its own product 1"), L"shown");
		}

		// A -> B on thread 1 while B -> A on thread 2 (both fills in flight): the second waiter sees the cycle by key and is refused
		// (Reentrant); the first waiter reuses the other's publication. Without by-key cycle detection this deadlocks.
		TEST_METHOD(CycleAcrossThreadsIsDetectedNotDeadlocked)
		{
			struct S {
				SkeletonMemo m;
				std::atomic<bool> aStarted{ false }, bStarted{ false };
				std::atomic<int> aCalls{ 0 }, bCalls{ 0 };
				AcquireResult innerB, innerA, outerA, outerB;
			};
			auto st = std::make_shared<S>();
			S* p = st.get();
			OwnerFill fa;
			fa.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->aCalls.fetch_add(1);
				p->aStarted = true;
				WaitFlag(p->bStarted);
				p->innerB = memo.Acquire(kP11RegionBlockStats, r.seq, AcquireForm::Cpu);
				Fill8(out, 0x44);
				return true;
			};
			OwnerFill fb;
			fb.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->bCalls.fetch_add(1);
				p->bStarted = true;
				WaitFlag(p->aStarted);
				p->innerA = memo.Acquire(kP10GrainSplit, r.seq, AcquireForm::Cpu);
				Fill8(out, 0x55);
				return true;
			};
			st->m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fa);
			st->m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, fb);
			const bool ran = RunsWithin([st]() {
				std::thread t1([st]() { st->outerA = st->m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu); });
				std::thread t2([st]() { st->outerB = st->m.Acquire(kP11RegionBlockStats, 3, AcquireForm::Cpu); });
				t1.join();
				t2.join();
			}, 15000);
			Assert::IsTrue(ran, L"a cross-thread cycle of fills does not deadlock");
			const bool aRefused = st->innerA.cause == AcquireCause::Reentrant;
			const bool bRefused = st->innerB.cause == AcquireCause::Reentrant;
			Assert::IsTrue(aRefused != bRefused, L"exactly one inner request closes the cycle and is refused by key");
			const AcquireResult& waited = aRefused ? st->innerB : st->innerA;
			Assert::IsTrue(waited.status == AcquireStatus::Reused && waited.source == AcquireSource::Memo, L"the other waited for the one fill and reused it");
			Assert::IsTrue(st->outerA.status == AcquireStatus::FilledAtRead && st->outerB.status == AcquireStatus::FilledAtRead, L"both outer fills complete");
			Assert::IsTrue(st->aCalls.load() == 1 && st->bCalls.load() == 1, L"each computed once");
		}

		// Three threads: T0's fill of A is in flight (held open); T1 and T2 both wait on that one in-flight key. Two waiters on one
		// key is not a cycle: neither is refused (no false Reentrant), both reuse the single fill.
		TEST_METHOD(TwoWaitersOnOneInFlightKeyAreNotACycle)
		{
			struct S {
				SkeletonMemo m;
				std::atomic<bool> aStarted{ false }, release{ false };
				std::atomic<int> aCalls{ 0 };
				size_t parked = 0;
				AcquireResult r0, r1, r2;
			};
			auto st = std::make_shared<S>();
			S* p = st.get();
			OwnerFill fa;
			fa.fill = [p](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				p->aCalls.fetch_add(1);
				p->aStarted = true;
				WaitFlag(p->release);
				Fill8(out, 0x66);
				return true;
			};
			st->m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fa);
			const bool ran = RunsWithin([st]() {
				std::thread t0, t1, t2;
				struct ReleaseJoinGuard {
					std::shared_ptr<S> s;
					std::thread& a;
					std::thread& b;
					std::thread& c;
					~ReleaseJoinGuard() {
						s->release.store(true);
						if (a.joinable()) a.join();
						if (b.joinable()) b.join();
						if (c.joinable()) c.join();
					}
				} guard{ st, t0, t1, t2 };
				t0 = std::thread([st]() { st->r0 = st->m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu); });
				WaitFlag(st->aStarted);
				t1 = std::thread([st]() { st->r1 = st->m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu); });
				t2 = std::thread([st]() { st->r2 = st->m.Acquire(kP10GrainSplit, 4, AcquireForm::Cpu); });
				{
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
					while (st->m.ActiveWaiterCount() < 2u && std::chrono::steady_clock::now() < deadline)
						std::this_thread::yield();
				}
				st->parked = st->m.ActiveWaiterCount();
				st->release = true;
			}, 15000);
			Assert::IsTrue(ran, L"two waiters on one in-flight key complete");
			Assert::AreEqual<size_t>(2u, st->parked,
				L"both waiter threads must be parked in cv_.wait before release");
			Assert::IsTrue(st->r0.status == AcquireStatus::FilledAtRead, L"the filler filled");
			Assert::IsTrue(st->r1.status == AcquireStatus::Reused && st->r2.status == AcquireStatus::Reused, L"both waiters reuse the one fill");
			Assert::IsTrue(st->r1.cause != AcquireCause::Reentrant && st->r2.cause != AcquireCause::Reentrant, L"no false Reentrant");
			Assert::AreEqual(1, st->aCalls.load(), L"computed once");
			Assert::AreEqual(size_t(0), size_t(st->m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::Reentrant)]), L"no Reentrant counted");
		}

		// The cycle of CycleAcrossThreads, but the filler whose inner request is refused DECLINES (returns false): the other waiter
		// (blocked on that filler's key) is woken with the cause (OwnerDeclined) and does not hang.
		TEST_METHOD(CycleWhereTheRefusedFillerDeclinesWakesTheOtherWaiter)
		{
			struct S {
				SkeletonMemo m;
				std::atomic<bool> aStarted{ false }, bStarted{ false };
				AcquireResult innerB, innerA, outerA, outerB;
			};
			auto st = std::make_shared<S>();
			S* p = st.get();
			OwnerFill fa;
			fa.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->aStarted = true;
				WaitFlag(p->bStarted);
				p->innerB = memo.Acquire(kP11RegionBlockStats, r.seq, AcquireForm::Cpu);
				if (!p->innerB.Ok())
					return false;   // the refused filler declines
				Fill8(out, 0x77);
				return true;
			};
			OwnerFill fb;
			fb.fill = [p](const OwnerFillRequest& r, SkeletonMemo& memo, OwnerFillOutput& out) {
				p->bStarted = true;
				WaitFlag(p->aStarted);
				p->innerA = memo.Acquire(kP10GrainSplit, r.seq, AcquireForm::Cpu);
				if (!p->innerA.Ok())
					return false;   // the refused filler declines
				Fill8(out, 0x88);
				return true;
			};
			st->m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fa);
			st->m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, fb);
			const bool ran = RunsWithin([st]() {
				std::thread t1([st]() { st->outerA = st->m.Acquire(kP10GrainSplit, 7, AcquireForm::Cpu); });
				std::thread t2([st]() { st->outerB = st->m.Acquire(kP11RegionBlockStats, 7, AcquireForm::Cpu); });
				t1.join();
				t2.join();
			}, 15000);
			Assert::IsTrue(ran, L"the cycle with a declining refused filler does not deadlock");
			const bool aRefused = st->innerA.cause == AcquireCause::Reentrant;
			const bool bRefused = st->innerB.cause == AcquireCause::Reentrant;
			Assert::IsTrue(aRefused != bRefused, L"exactly one inner request closes the cycle");
			const AcquireResult& woken = aRefused ? st->innerB : st->innerA;
			Assert::IsTrue(woken.status == AcquireStatus::Unavailable && woken.cause == AcquireCause::OwnerDeclined, L"the other waiter wakes with the cause (OwnerDeclined)");
			Assert::IsTrue(st->outerA.cause == AcquireCause::OwnerDeclined && st->outerB.cause == AcquireCause::OwnerDeclined, L"both outer requests see the decline");
		}

		// R2 (lead 12): THE sanctioned GPU context. A non-view GPU fill gets it (and only it: no pl_gpu of its own), CPU and view fills
		// get none; its textures are accounted against the fill's reserve (refused above it, counted, worded with the decline); it is
		// worded; without a device it allocates nothing and says so.
		// Category Cpu: the name says GPU, the body is hardware-free (a fake IOwnerGpuDevice; no device).
		TEST_METHOD(OwnerDeviceContextIsSanctionedAndAccounted)
		{
			struct FakeDevice : IOwnerGpuDevice
			{
				int gpu = 0, dispatch = 0, texture = 0;
				int created = 0;
				std::vector<TexShape> shapes;
				void* OwnerGpu() const override { return const_cast<int*>(&gpu); }
				void* OwnerDispatch() const override { return const_cast<int*>(&dispatch); }
				bool CreateOwnerTexture(const TexShape& shape, GpuMemoHandle& out, std::string&) override
				{
					++created;
					shapes.push_back(shape);
					out.resource = &texture;
					out.width = shape.w;
					out.height = shape.h;
					out.keepAlive = std::make_shared<int>(created);
					return true;
				}
			} device;
			const TexShape plane{ 16, 8, TexFormat::R16 };   // 256 bytes
			const uint64_t planeBytes = ShapeBytes(plane);
			Assert::AreEqual<uint64_t>(256, planeBytes);

			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			m.SetNames(nullptr);
			m.SetGpuDispatcherPresent(true);
			m.SetGpuBudget(true, 1u << 20);
			m.SetGpuDevice(&device);

			// A non-view GPU fill: the context is there, names the device's handles, allocates within the reserve.
			int ran = 0;
			OwnerFill made;
			made.reserveBytes = planeBytes;
			made.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
				++ran;
				Assert::IsNotNull(r.gpu, L"a non-view GPU fill gets the sanctioned context");
				Assert::IsTrue(r.gpu->Gpu() == &device.gpu && r.gpu->Dispatch() == &device.dispatch, L"the device's pl_gpu and pl_dispatch");
				Assert::AreEqual<uint64_t>(planeBytes, r.gpu->Granted(), L"granted exactly the fill's reserve");
				std::string why;
				if (!r.gpu->Allocate(plane, out.gpu, why))
					return false;
				GpuMemoHandle second;
				Assert::IsFalse(r.gpu->Allocate(plane, second, why), L"a second texture would pass the reserve: refused");
				Assert::IsTrue(why.find("reserve") != std::string::npos, L"and worded");
				Assert::IsFalse(second.Valid(), L"nothing handed out");
				return true;
			};
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, made);
			const AcquireResult a = m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.gpu.Valid(), L"published");
			Assert::AreEqual<uint64_t>(planeBytes, a.gpu.bytes, L"the texture's bytes are the ledger's ShapeBytes");
			Assert::AreEqual(1, device.created, L"one texture made through the device");
			Assert::AreEqual<uint64_t>(planeBytes, m.GpuBytes(), L"budgeted against the grant");
			const AcquireCounters c = m.CountersOf(kP10GrainSplit);
			Assert::IsTrue(c.gpuAllocMade == 1 && c.gpuAllocBytes == planeBytes && c.gpuAllocRefused == 1, L"made / refused counted");
			Assert::IsTrue(AnyLine(m.StatusLines(), "gpu textures made 1"), L"on the status lines");
			Assert::AreEqual(1, ran);

			// A fill whose texture is above its reserve declines with the context's reason (closing: OwnerGpuContextClosesAndAccumulates).
			OwnerFill greedy;
			greedy.reserveBytes = planeBytes - 1u;
			greedy.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
				std::string why;
				return r.gpu != nullptr && r.gpu->Allocate(plane, out.gpu, why);
			};
			m.ReplaceOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, greedy);
			const AcquireResult g = m.Acquire(kP10GrainSplit, 2, AcquireForm::Gpu);
			Assert::IsTrue(g.cause == AcquireCause::OwnerDeclined, L"a texture above the reserve: the fill declines");
			Assert::AreEqual(1, device.created, L"the device was never asked");
			Assert::IsTrue(m.LastCause(kP10GrainSplit).find("reserve") != std::string::npos, L"the decline names the reserve");

			// A view fill and a CPU fill get no context.
			int viewSeen = -1, cpuSeen = -1;
			OwnerFill view;
			view.view = true;
			view.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
				viewSeen = r.gpu != nullptr ? 1 : 0;
				static int other = 0;
				out.gpu.view = &other;
				return true;
			};
			m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, view);
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 3, AcquireForm::Gpu).Ok());
			Assert::AreEqual(0, viewSeen, L"a view allocates nothing: no context");
			OwnerFill cpu;
			cpu.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
				cpuSeen = r.gpu != nullptr ? 1 : 0;
				out.bytes.assign(4, 1);
				return true;
			};
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, cpu);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu).Ok());
			Assert::AreEqual(0, cpuSeen, L"a CPU fill: no context");

			// No device: the context exists (the fill is non-view) but hands out nothing and says why.
			m.SetGpuDevice(nullptr);
			std::string noDeviceWhy;
			bool sawNullGpu = false;
			OwnerFill orphan;
			orphan.reserveBytes = planeBytes;
			orphan.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
				sawNullGpu = r.gpu != nullptr && r.gpu->Gpu() == nullptr && r.gpu->Dispatch() == nullptr;
				return r.gpu != nullptr && r.gpu->Allocate(plane, out.gpu, noDeviceWhy);
			};
			m.ReplaceOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, orphan);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 4, AcquireForm::Gpu).cause == AcquireCause::OwnerDeclined, L"declined");
			Assert::IsTrue(sawNullGpu && noDeviceWhy.find("no skeleton GPU device") != std::string::npos, L"no device: nothing, worded");
			Assert::AreEqual(1, device.created);
		}

		// R2: the context on its own: closed = nothing; an empty shape is refused; the grant is cumulative.
		// Category Cpu: the name says GPU, the body is hardware-free (a counting fake IOwnerGpuDevice; no device).
		TEST_METHOD(OwnerDeviceContextClosesAndAccumulates)
		{
			struct CountingDevice : IOwnerGpuDevice
			{
				int handle = 0, created = 0;
				void* OwnerGpu() const override { return const_cast<int*>(&handle); }
				void* OwnerDispatch() const override { return const_cast<int*>(&handle); }
				bool CreateOwnerTexture(const TexShape&, GpuMemoHandle& out, std::string&) override
				{
					++created;
					out.resource = &handle;
					return true;
				}
			} device;
			const TexShape small{ 4, 4, TexFormat::R8 };   // 16 bytes
			OwnerGpuContext c(&device, 3u * ShapeBytes(small));
			GpuMemoHandle h;
			std::string why;
			for (int i = 0; i < 3; ++i)
				Assert::IsTrue(c.Allocate(small, h, why), L"three fit the grant");
			Assert::IsFalse(c.Allocate(small, h, why), L"the fourth does not: the grant is cumulative");
			Assert::IsFalse(c.Allocate(TexShape{ 0, 4, TexFormat::R8 }, h, why), L"an empty shape is refused");
			Assert::IsTrue(c.Used() == 3u * ShapeBytes(small) && c.Made() == 3u && c.Refused() == 2u);
			c.Close();
			Assert::IsTrue(c.Gpu() == nullptr && c.Dispatch() == nullptr, L"closed: no device handles");
			OwnerGpuContext wide(&device, 1u << 20);
			wide.Close();
			Assert::IsFalse(wide.Allocate(small, h, why), L"closed: nothing allocated");
			Assert::IsTrue(why.find("after its fill returned") != std::string::npos, L"worded");
			Assert::AreEqual(3, device.created, L"the device was asked only within the grant and while open");
		}

		// R19-27 (C5 MUST-2): the context carries the device's compute shared-memory limit, so a fill's kernels check their need
		// without naming the device. Open: the device's figure; closed or no device: 0; a device that does not say: 0 (the default).
		// Category Cpu: hardware-free (fake IOwnerGpuDevice implementations; no device).
		TEST_METHOD(OwnerDeviceContextCarriesTheSharedMemoryLimit)
		{
			struct SayingDevice : IOwnerGpuDevice
			{
				int handle = 0;
				void* OwnerGpu() const override { return const_cast<int*>(&handle); }
				void* OwnerDispatch() const override { return const_cast<int*>(&handle); }
				bool CreateOwnerTexture(const TexShape&, GpuMemoHandle&, std::string&) override { return false; }
				uint64_t OwnerMaxSharedMemory() const override { return 49152u; }
			} saying;
			struct SilentDevice : IOwnerGpuDevice
			{
				int handle = 0;
				void* OwnerGpu() const override { return const_cast<int*>(&handle); }
				void* OwnerDispatch() const override { return const_cast<int*>(&handle); }
				bool CreateOwnerTexture(const TexShape&, GpuMemoHandle&, std::string&) override { return false; }
			} silent;
			OwnerGpuContext live(&saying, 0);
			Assert::AreEqual(uint64_t(49152), live.MaxSharedMemory(), L"open: the device's limit");
			live.Close();
			Assert::AreEqual(uint64_t(0), live.MaxSharedMemory(), L"closed: 0, like Gpu() / Dispatch()");
			OwnerGpuContext none(nullptr, 0);
			Assert::AreEqual(uint64_t(0), none.MaxSharedMemory(), L"no device: 0");
			OwnerGpuContext quiet(&silent, 0);
			Assert::AreEqual(uint64_t(0), quiet.MaxSharedMemory(), L"a device that does not say: 0 (not known)");
		}

		// S#1 (R1): AcquireCause::ReadbackPending is counted, visible in LastCause and Decisions, NEVER latched
		// in memo_ (retries on the exact same key until ready), wakes concurrent waiters promptly without deadlock,
		// and contrasts against same-product latched OwnerDeclined / throwing / empty-bytes negative controls.
		TEST_METHOD(ReadbackPendingIsCountedVisibleNeverLatchedAndWakesWaiters)
		{
			Assert::AreEqual(std::string("readback pending"), std::string(Token(AcquireCause::ReadbackPending)),
				L"Token(AcquireCause::ReadbackPending) == 'readback pending'");

			SkeletonMemo m;
			m.SetNames(nullptr);
			const std::string decId = "skeleton acquire product " + std::to_string(kP10GrainSplit);

			std::atomic<int> seq10Calls{ 0 };
			std::atomic<int> seq11Calls{ 0 };
			std::atomic<int> seq12Calls{ 0 };
			std::atomic<int> seq13Calls{ 0 };
			OwnerFill fill;
			fill.fill = [&](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) -> bool {
				if (r.seq == 10u) {
					const int n = seq10Calls.fetch_add(1) + 1;
					if (n == 1) {
						out.pending = true;
						out.declineReason = "in flight";
						return false;
					}
					out.bytes.resize(16u);
					for (size_t i = 0; i < out.bytes.size(); ++i)
						out.bytes[i] = uint8_t(0x50u + i);
					return true;
				}
				if (r.seq == 11u) {
					// Negative control: ordinary decline (out.pending == false) MUST latch OwnerDeclined even though call 2 would succeed.
					const int n = seq11Calls.fetch_add(1) + 1;
					if (n == 1) {
						out.pending = false;
						out.declineReason = "hard decline";
						return false;
					}
					out.bytes.assign(16u, 0xAAu);
					return true;
				}
				if (r.seq == 12u) {
					// Negative control: throwing fill MUST NOT produce ReadbackPending even if out.pending was set before throw.
					seq12Calls.fetch_add(1);
					out.pending = true;
					out.declineReason = "throwing after pending";
					throw std::runtime_error("fill threw after setting pending");
				}
				if (r.seq == 13u) {
					// Negative control: returning true with empty CPU bytes MUST NOT produce ReadbackPending even if out.pending was set.
					seq13Calls.fetch_add(1);
					out.pending = true;
					out.bytes.clear();
					return true;
				}
				return false;
			};
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fill) == SkeletonMemo::Registration::Registered);

			// Call 1 on seq 10: ReadbackPending, counted, visible in LastCause and Decisions.
			const AcquireResult r1 = m.Acquire(kP10GrainSplit, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r1.status == AcquireStatus::Unavailable && r1.cause == AcquireCause::ReadbackPending,
				L"call 1 returns Unavailable / ReadbackPending");
			Assert::AreEqual(uint64_t(1), m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::ReadbackPending)],
				L"ReadbackPending counted once");
			Assert::AreEqual(uint64_t(1), m.CountersOf(kP10GrainSplit).ownerFillCalls, L"ownerFillCalls == 1 after call 1");
			const std::string last1 = m.LastCause(kP10GrainSplit);
			Assert::IsTrue(Has(last1, "readback pending") && Has(last1, "in flight"),
				L"LastCause surfaces 'readback pending' and declineReason 'in flight'");
			Assert::IsTrue(AnyDecision(m.Decisions(), decId.c_str(), "readback pending")
				&& AnyDecision(m.Decisions(), decId.c_str(), "in flight"),
				L"Decisions surfaces 'readback pending' and 'in flight'");

			// Call 2 on the EXACT same key (kP10GrainSplit, 10, Cpu): NOT latched -> re-invokes fill, publishes bytes, releases decision.
			const AcquireResult r2 = m.Acquire(kP10GrainSplit, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r2.status == AcquireStatus::FilledAtRead && r2.Ok(), L"call 2 retries and returns FilledAtRead");
			Assert::AreEqual(uint64_t(2), m.CountersOf(kP10GrainSplit).ownerFillCalls, L"ownerFillCalls == 2 (re-invoked)");
			Assert::AreEqual(2, seq10Calls.load(), L"fill body ran twice for seq 10");
			Assert::IsNotNull(r2.cpu, L"published CPU payload non-null");
			Assert::AreEqual(size_t(16), r2.cpuBytes, L"published CPU payload size == 16");
			for (size_t i = 0; i < 16u; ++i)
				Assert::AreEqual(uint8_t(0x50u + i), r2.cpu[i], L"exact published payload byte");
			Assert::IsTrue(m.LastCause(kP10GrainSplit).empty(), L"LastCause cleared once served");
			Assert::IsFalse(AnyDecision(m.Decisions(), decId.c_str(), "readback pending"),
				L"fallback decision released once served");

			// Call 3 on the exact same key: Reused, fill NOT re-invoked.
			const AcquireResult r3 = m.Acquire(kP10GrainSplit, 10u, AcquireForm::Cpu);
			Assert::IsTrue(r3.status == AcquireStatus::Reused && r3.cpu == r2.cpu && r3.cpuBytes == 16u,
				L"call 3 reuses published memo spot");
			Assert::AreEqual(uint64_t(2), m.CountersOf(kP10GrainSplit).ownerFillCalls, L"ownerFillCalls stays 2 on Reuse");

			// Mandatory same-input negative control #1: ordinary decline (out.pending == false) latches OwnerDeclined.
			const AcquireResult d1 = m.Acquire(kP10GrainSplit, 11u, AcquireForm::Cpu);
			Assert::IsTrue(d1.status == AcquireStatus::Unavailable && d1.cause == AcquireCause::OwnerDeclined,
				L"negative control: ordinary decline returns OwnerDeclined");
			Assert::AreEqual(1, seq11Calls.load(), L"negative control: ordinary decline invokes fill once");
			const AcquireResult d2 = m.Acquire(kP10GrainSplit, 11u, AcquireForm::Cpu);
			Assert::IsTrue(d2.status == AcquireStatus::Unavailable && d2.cause == AcquireCause::OwnerDeclined,
				L"negative control: retry on latched OwnerDeclined still returns OwnerDeclined");
			Assert::AreEqual(1, seq11Calls.load(),
				L"negative control: latched OwnerDeclined MUST NOT re-invoke fill (contrast with non-latched ReadbackPending)");

			// Mandatory same-input negative control #2: throwing fill & true-with-empty-bytes MUST NOT report ReadbackPending.
			const uint64_t pendingBeforeNeg = m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::ReadbackPending)];
			const AcquireResult th1 = m.Acquire(kP10GrainSplit, 12u, AcquireForm::Cpu);
			const AcquireResult th2 = m.Acquire(kP10GrainSplit, 12u, AcquireForm::Cpu);
			Assert::IsTrue(th1.cause == AcquireCause::OwnerDeclined && th2.cause == AcquireCause::OwnerDeclined,
				L"negative control: throwing fill with out.pending=true degrades to latched OwnerDeclined, never ReadbackPending");
			Assert::AreEqual(1, seq12Calls.load(), L"negative control: throwing fill latched (called once)");

			const AcquireResult em1 = m.Acquire(kP10GrainSplit, 13u, AcquireForm::Cpu);
			const AcquireResult em2 = m.Acquire(kP10GrainSplit, 13u, AcquireForm::Cpu);
			Assert::IsTrue(em1.cause == AcquireCause::OwnerDeclined && em2.cause == AcquireCause::OwnerDeclined,
				L"negative control: returning true with empty bytes and out.pending=true degrades to latched OwnerDeclined, never ReadbackPending");
			Assert::AreEqual(1, seq13Calls.load(), L"negative control: empty-bytes fill latched (called once)");
			Assert::AreEqual(pendingBeforeNeg, m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::ReadbackPending)],
				L"negative control: neither throw nor empty-bytes increments ReadbackPending counter");

			// Concurrent waiter test: thread 2 blocks on the same key while call 1 is in flight; call 1 returns
			// ReadbackPending -> both threads wake promptly with ReadbackPending (no deadlock), and call 3 succeeds.
			struct WaitState {
				SkeletonMemo memo;
				std::atomic<bool> inFill{ false };
				std::atomic<bool> t2Started{ false };
				std::atomic<bool> releaseFill{ false };
				std::atomic<bool> allowSuccess{ false };
				std::atomic<int> calls{ 0 };
				size_t parked = 0;
				AcquireResult t1Res, t2Res;
			};
			auto st = std::make_shared<WaitState>();
			WaitState* wp = st.get();
			OwnerFill cf;
			cf.fill = [wp](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) -> bool {
				wp->calls.fetch_add(1);
				if (!wp->allowSuccess.load()) {
					wp->inFill.store(true);
					WaitFlag(wp->releaseFill);
					out.pending = true;
					out.declineReason = "in flight";
					return false;
				}
				out.bytes.assign(12u, 0x7Bu);
				return true;
			};
			Assert::IsTrue(st->memo.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, cf) == SkeletonMemo::Registration::Registered);

			const bool ran = RunsWithin([st]() {
				std::thread t1, t2;
				struct ReleaseJoinGuard {
					std::shared_ptr<WaitState> s;
					std::thread& a;
					std::thread& b;
					~ReleaseJoinGuard() {
						s->releaseFill.store(true);
						if (a.joinable()) a.join();
						if (b.joinable()) b.join();
					}
				} guard{ st, t1, t2 };
				t1 = std::thread([st]() { st->t1Res = st->memo.Acquire(kP10GrainSplit, 20u, AcquireForm::Cpu); });
				WaitFlag(st->inFill);
				t2 = std::thread([st]() {
					st->t2Started.store(true);
					st->t2Res = st->memo.Acquire(kP10GrainSplit, 20u, AcquireForm::Cpu);
				});
				WaitFlag(st->t2Started);
				{
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
					while (st->memo.ActiveWaiterCount() < 1u && std::chrono::steady_clock::now() < deadline)
						std::this_thread::yield();
				}
				st->parked = st->memo.ActiveWaiterCount();
				st->releaseFill.store(true);
			}, 10000);
			Assert::IsTrue(ran, L"concurrent ReadbackPending waiters wake promptly without deadlock");
			Assert::AreEqual<size_t>(1u, st->parked,
				L"Thread 2 must be parked in cv_.wait before t1 returns ReadbackPending");
			Assert::AreEqual(1, st->calls.load(), L"concurrent waiter woke from t1's fill rather than running a second fill");
			Assert::IsTrue(st->t1Res.status == AcquireStatus::Unavailable && st->t1Res.cause == AcquireCause::ReadbackPending,
				L"caller thread finishes with ReadbackPending");
			Assert::IsTrue(st->t2Res.status == AcquireStatus::Unavailable && st->t2Res.cause == AcquireCause::ReadbackPending,
				L"concurrent waiter wakes with ReadbackPending");

			st->allowSuccess.store(true);
			const AcquireResult rRetry = st->memo.Acquire(kP10GrainSplit, 20u, AcquireForm::Cpu);
			Assert::IsTrue(rRetry.status == AcquireStatus::FilledAtRead && rRetry.Ok(),
				L"subsequent Acquire on the same key succeeds with FilledAtRead after waiters woke");
			Assert::AreEqual(2, st->calls.load(), L"retry invokes fill once");
			Assert::AreEqual(size_t(12), rRetry.cpuBytes);
			Assert::AreEqual(uint8_t(0x7B), rRetry.cpu[0]);
		}

		// W23-Audit-Fix1 POD1-H3/H6/M2/M7:
		//  - POD1-H3: BumpEpoch / Clear / backward sequence restart reset presented_ so QueueWindow never collapses.
		//  - POD1-H6: G2(b) Entry::Ready cache hit calls Served(id) so stale LastCause clears cleanly.
		//  - POD1-M2: stale GPU entries evicted across BumpEpoch defer destruction via retired_ while readFence > completed.
		TEST_METHOD(SkeletonMemoRestartResetCacheHitServedAndStaleDeviceFenceRetire)
		{
			// 1. POD1-H6: G2(b) cache hit clears stale LastCause (negative control: before hit, LastCause is non-empty).
			{
				SkeletonMemo memo;
				OwnerFill fill;
				fill.fill = [](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
					if (r.seq == 5) { out.declineReason = "transient miss"; return false; }
					out.bytes.assign(4u, 0x2Au);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fill) == SkeletonMemo::Registration::Registered);
				Assert::IsTrue(memo.Acquire(kP10GrainSplit, 4u, AcquireForm::Cpu).Ok(), L"populate seq 4 in memo");
				Assert::IsFalse(memo.Acquire(kP10GrainSplit, 5u, AcquireForm::Cpu).Ok(), L"seq 5 declines, setting LastCause");
				Assert::IsFalse(memo.LastCause(kP10GrainSplit).empty(), L"negative control: LastCause populated after failure");
				const AcquireResult hit = memo.Acquire(kP10GrainSplit, 4u, AcquireForm::Cpu);
				Assert::IsTrue(hit.Ok() && hit.status == AcquireStatus::Reused, L"G2(b) Entry::Ready cache hit");
				Assert::IsTrue(memo.LastCause(kP10GrainSplit).empty(), L"POD1-H6: G2(b) cache hit calls Served(id) and clears LastCause");
			}

			// 2. POD1-H3: BumpEpoch, Clear, and backward OnSeal reset presented_ so restarted low sequences are never evicted prematurely.
			{
				SkeletonMemo memo;
				OwnerFill fill;
				fill.fill = [](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					out.bytes.assign(4u, 0x33u);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fill) == SkeletonMemo::Registration::Registered);
				QueueWindow w;
				w.wired = QueueWindowTerms::kRenderAhead | QueueWindowTerms::kPresentLag;
				w.current = 100;
				w.ahead = 4;
				w.aheadCompute = 4;
				w.back = 2;
				w.presentKnown = true;
				w.presented = 99;
				memo.SetWindow(w);
				memo.NotePresented(100);
				memo.OnSeal(100);
				memo.BumpEpoch(SkeletonMemo::InvalidateCause::Flush);
				memo.OnSeal(1);
				Assert::IsTrue(memo.Acquire(kP10GrainSplit, 1u, AcquireForm::Cpu).Ok(), L"frame 1 after BumpEpoch restart fills");
				memo.OnSeal(2);
				// If stale presented_=100 had survived BumpEpoch, EdgeLocked would collapse and evict frame 1 immediately!
				Assert::IsTrue(memo.HasReadyCpu(kP10GrainSplit, 1u), L"POD1-H3: frame 1 kept after restart (stale presented_=100 cleared)");

				// Backward OnSeal without BumpEpoch (seek restart) also resets presented_.
				memo.NotePresented(50);
				memo.OnSeal(50);
				memo.OnSeal(2);
				Assert::IsTrue(memo.Acquire(kP10GrainSplit, 2u, AcquireForm::Cpu).Ok());
				memo.OnSeal(3);
				Assert::IsTrue(memo.HasReadyCpu(kP10GrainSplit, 2u), L"POD1-H3: backward OnSeal resets presented_ cleanly");

				// Clear() resets presented_ cleanly.
				memo.NotePresented(80);
				memo.Clear();
				memo.OnSeal(1);
				Assert::IsTrue(memo.Acquire(kP10GrainSplit, 1u, AcquireForm::Cpu).Ok());
				memo.OnSeal(2);
				Assert::IsTrue(memo.HasReadyCpu(kP10GrainSplit, 1u), L"POD1-H3: Clear() resets presented_ cleanly");
			}

			// 3. POD1-M2: stale GPU spot with readFence > completed defers destruction via retired_ at OnSeal().
			{
				SkeletonMemo memo;
				memo.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, 1024);
				uint64_t completedFence = 0;
				memo.SetFenceCompleted([&completedFence]() { return completedFence; });
				bool firstDestroyed = false;
				int fillSeq = 0;
				int dummyTex = 1;
				OwnerFill gpuFill;
				gpuFill.reserveBytes = 64;
				gpuFill.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					const int myFill = fillSeq++;
					out.gpu.resource = &dummyTex;
					out.gpu.width = 4;
					out.gpu.height = 4;
					out.gpu.bytes = 64;
					out.gpu.keepAlive = std::shared_ptr<void>(&dummyTex, [&firstDestroyed, myFill](void*) {
						if (myFill == 0) firstDestroyed = true;
					});
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, gpuFill) == SkeletonMemo::Registration::Registered);
				memo.OnSeal(10);
				{
					AcquireResult r = memo.Acquire(kP10GrainSplit, 10u, AcquireForm::Gpu);
					Assert::IsTrue(r.Ok());
					memo.NoteGpuRead(r, 5u);
				}
				// BumpEpoch + Acquire moves entry into stale_ (EvictStaleLocked).
				memo.BumpEpoch(SkeletonMemo::InvalidateCause::Flush);
				Assert::IsTrue(memo.Acquire(kP10GrainSplit, 10u, AcquireForm::Gpu).Ok());
				// Seal while fence 5 is still in flight (completed == 4): stale GPU entry MUST move to retired_, NOT destroy!
				completedFence = 4;
				memo.OnSeal(11);
				Assert::IsFalse(firstDestroyed, L"POD1-M2: stale GPU spot with incomplete readFence must NOT be destroyed at OnSeal");
				Assert::IsTrue(memo.RetiredPending() >= 1u, L"POD1-M2: stale GPU spot deferred into retired_");
				// Once fence completes (completed == 5), next OnSeal releases it cleanly.
				completedFence = 5;
				memo.OnSeal(12);
				Assert::IsTrue(firstDestroyed, L"POD1-M2: retired stale GPU spot destroyed once readFence completes");
			}
		}

		// B6 L-1: Discard(seq) while a fill is in flight marks that key released so a concurrent Acquire
		// receives FrameReleased instead of spawning a second redundant producer.
		TEST_METHOD(DiscardInFlightFillBlocksRedundantSecondProducer)
		{
			SkeletonMemo memo;
			std::mutex m;
			std::condition_variable cv;
			bool entered = false;
			bool release = false;
			std::atomic<int> starts{ 0 };

			OwnerFill fill;
			fill.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				starts.fetch_add(1);
				{
					std::unique_lock<std::mutex> lk(m);
					entered = true;
					cv.notify_all();
					cv.wait_for(lk, std::chrono::seconds(2), [&]() { return release; });
				}
				out.bytes.assign(8u, 0x7Eu);
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fill) == SkeletonMemo::Registration::Registered);

			// Start fill #1 on a worker thread and wait until it is actively in flight.
			AcquireResult r1;
			std::thread t1([&]() { r1 = memo.Acquire(kP10GrainSplit, 42u, AcquireForm::Cpu); });
			struct JoinGuard {
				std::mutex& mtx;
				std::condition_variable& cond;
				bool& rel;
				std::thread& th;
				~JoinGuard() {
					{
						std::lock_guard<std::mutex> lk(mtx);
						rel = true;
					}
					cond.notify_all();
					if (th.joinable())
						th.join();
				}
			} joinGuard{ m, cv, release, t1 };
			{
				std::unique_lock<std::mutex> lk(m);
				Assert::IsTrue(cv.wait_for(lk, std::chrono::seconds(2), [&]() { return entered; }), L"fill entered");
			}

			// Discard seq 42 while fill #1 is in flight, then issue a concurrent Acquire for seq 42.
			memo.Discard(42u);
			const AcquireResult r2 = memo.Acquire(kP10GrainSplit, 42u, AcquireForm::Cpu);
			Assert::IsFalse(r2.Ok(), L"concurrent Acquire after in-flight Discard must not run a second producer");
			Assert::IsTrue(r2.cause == AcquireCause::FrameReleased, L"in-flight Discard reports FrameReleased");
			Assert::AreEqual(1, starts.load(), L"producer must have started only once");

			// Release fill #1 so t1 finishes cleanly.
			{
				std::lock_guard<std::mutex> lk(m);
				release = true;
			}
			cv.notify_all();
			if (t1.joinable())
				t1.join();
			Assert::AreEqual(1, starts.load(), L"no second producer ran after join");

			// Negative control: an unaffected frame (seq 43) still fills normally.
			const AcquireResult r3 = memo.Acquire(kP10GrainSplit, 43u, AcquireForm::Cpu);
			Assert::IsTrue(r3.Ok() && r3.status == AcquireStatus::FilledAtRead, L"negative control: non-discarded seq fills");
			Assert::AreEqual(2, starts.load());
		}
	};
	// SW-HOSTCORE item 3 (CORE-7): before the skeleton declares the render thread (SetRenderThread, every Begin), NO thread is the
	// render thread: a GPU form and a renderThreadOnly fill are Unavailable(WrongThread) on every thread, visible and counted.
	// After the declaration only the declared thread is served; CPU forms stay Acquire-able from any thread throughout.
	namespace UndeclaredRenderThread
	{
		// A memo whose GPU form of P1 (the lane unit's product) would be served on the render thread: an owner fill, a
		// dispatcher and a ledger grant large enough for the fill (64 bytes of 1 MiB), so WrongThread is the only refusal left.
		void ArmGpu(SkeletonMemo& m, int* gpuCalls)
		{
			Assert::IsTrue(m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Gpu, kLaneUnit, GpuFill(gpuCalls, 64))
				== SkeletonMemo::Registration::Registered, L"GPU owner registered");
			m.SetGpuDispatcherPresent(true);
			m.SetGpuBudget(true, 1u << 20);
		}

		// A render-thread-bound CPU fill (OwnerFill::renderThreadOnly, the lane's CPU live computes).
		OwnerFill RenderThreadOnlyFill(std::atomic<int>* calls)
		{
			OwnerFill f = CountingFill(calls);
			f.renderThreadOnly = true;
			return f;
		}

		AcquireResult OnWorker(SkeletonMemo& m, ProductId id, uint64_t seq, AcquireForm form)
		{
			AcquireResult r;
			std::thread worker([&]() { r = m.Acquire(id, seq, form); });
			worker.join();
			return r;
		}

		bool OnRenderThreadOnWorker(const SkeletonMemo& m)
		{
			bool on = true;
			std::thread worker([&]() { on = m.OnRenderThread(); });
			worker.join();
			return on;
		}

		bool IsWrongThread(const AcquireResult& r)
		{
			return r.status == AcquireStatus::Unavailable && r.cause == AcquireCause::WrongThread;
		}
	}

	TEST_CLASS(SkeletonAcquireUndeclaredRenderThreadTests)
	{
	public:
		// RED on e25669215: "none declared = every thread counts as the render thread", so both GPU Acquires are FilledAtRead.
		// (OnRenderThread() of an undeclared memo is not pinned: the contract is the Acquire refusal, R10-B1.)
		// CPU only: "Gpu" is AcquireForm::Gpu in the name; uses a fake counter callback and no GPU device.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuFormBeforeSetRenderThreadIsWrongThreadOnEveryThread)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuFormBeforeSetRenderThreadIsWrongThreadOnEveryThread)
		{
			using namespace UndeclaredRenderThread;
			SkeletonMemo m;
			int gpuCalls = 0;
			ArmGpu(m, &gpuCalls);
			Assert::IsTrue(IsWrongThread(OnWorker(m, kP1HalfLuma, 1, AcquireForm::Gpu)), L"worker GPU Acquire: WrongThread");
			Assert::IsTrue(IsWrongThread(m.Acquire(kP1HalfLuma, 2, AcquireForm::Gpu)), L"this thread, undeclared: WrongThread");
			Assert::AreEqual(0, gpuCalls, L"no GPU fill ran off a declared render thread");
			Assert::IsTrue(m.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::WrongThread)] == 2, L"both refusals counted");
		}

		// RED on e25669215: the renderThreadOnly fill runs (FilledAtRead) on a worker and on this thread while undeclared.
		TEST_METHOD(RenderThreadOnlyFillBeforeSetRenderThreadIsWrongThreadOnEveryThread)
		{
			using namespace UndeclaredRenderThread;
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, RenderThreadOnlyFill(&calls))
				== SkeletonMemo::Registration::Registered, L"render-thread-bound owner registered");
			Assert::IsTrue(IsWrongThread(OnWorker(m, kP10GrainSplit, 1, AcquireForm::Cpu)), L"worker: WrongThread");
			Assert::IsTrue(IsWrongThread(m.Acquire(kP10GrainSplit, 2, AcquireForm::Cpu)), L"this thread, undeclared: WrongThread");
			Assert::AreEqual(0, calls.load(), L"the render-thread-bound fill never ran undeclared");
		}

		// Guard (passes on e25669215): after SetRenderThread the declared thread is served and a worker is still WrongThread.
		TEST_METHOD(DeclaredRenderThreadIsServedAndAWorkerStaysWrongThread)
		{
			using namespace UndeclaredRenderThread;
			SkeletonMemo m;
			int gpuCalls = 0;
			ArmGpu(m, &gpuCalls);
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, RenderThreadOnlyFill(&calls));
			m.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(m.OnRenderThread(), L"declared: this thread is the render thread");
			Assert::IsFalse(OnRenderThreadOnWorker(m), L"declared: a worker is not");
			const AcquireResult g = m.Acquire(kP1HalfLuma, 1, AcquireForm::Gpu);
			Assert::IsTrue(g.status == AcquireStatus::FilledAtRead && g.gpu.Valid(), L"render thread: GPU form served");
			Assert::IsTrue(IsWrongThread(OnWorker(m, kP1HalfLuma, 2, AcquireForm::Gpu)), L"worker GPU Acquire: WrongThread");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"render thread fill");
			Assert::IsTrue(IsWrongThread(OnWorker(m, kP10GrainSplit, 2, AcquireForm::Cpu)), L"worker: WrongThread");
			Assert::AreEqual(1, gpuCalls);
			Assert::AreEqual(1, calls.load());
		}

		// Negative control (passes on e25669215): a plain CPU form is served on any thread, declared or not.
		TEST_METHOD(CpuFormsAreServedOnAnyThreadBeforeAndAfterTheDeclaration)
		{
			using namespace UndeclaredRenderThread;
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CountingFill(&calls));
			Assert::IsTrue(OnWorker(m, kP10GrainSplit, 1, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"worker, undeclared");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 2, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"this thread, undeclared");
			m.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(OnWorker(m, kP10GrainSplit, 3, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead, L"worker, declared");
			Assert::AreEqual(3, calls.load());
			Assert::IsTrue(m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::WrongThread)] == 0, L"no WrongThread");
		}
	};

	TEST_CLASS(SkeletonMemoClearAndBumpEpochCauseResetTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(ClearAndBumpEpochDropLatchedFallbackDecisions)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ClearAndBumpEpochDropLatchedFallbackDecisions)
		{
			SkeletonMemo m;
			// Unregistered CPU product -> Unavailable (NoOwnerFill), engaging "skeleton acquire ..." in Decisions().
			const AcquireResult miss1 = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu);
			Assert::IsTrue(miss1.status == AcquireStatus::Unavailable);
			Assert::IsFalse(m.Decisions().empty(), L"precondition: unavailable Acquire latches a fallback decision");

			m.BumpEpoch(SkeletonMemo::InvalidateCause::Discontinuity);
			Assert::IsTrue(m.Decisions().empty(), L"BumpEpoch must clear stale lastCause_ fallback decisions");

			const AcquireResult miss2 = m.Acquire(kP10GrainSplit, 2, AcquireForm::Cpu);
			Assert::IsTrue(miss2.status == AcquireStatus::Unavailable);
			Assert::IsFalse(m.Decisions().empty(), L"precondition: unavailable Acquire in new epoch latches again");

			m.Clear();
			Assert::IsTrue(m.Decisions().empty(), L"Clear() must clear stale lastCause_ fallback decisions");
		}
	};
	TEST_CLASS(SkeletonAcquireBatch3Param0AndReadOnlyApiTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(DualParam0OwnerFillRoutingCanonicalizationAndUnregister)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DualParam0OwnerFillRoutingCanonicalizationAndUnregister)
		{
			SkeletonMemo m;
			const std::string p7Unit = SkeletonMemo::OwnerUnitOf(kP7CameraFit);
			Assert::IsFalse(p7Unit.empty(), L"kP7CameraFit must have a catalog owner unit");

			std::atomic<int> defaultCalls{ 0 };
			std::atomic<int> param1Calls{ 0 };

			OwnerFill defaultFill;
			defaultFill.fill = [&defaultCalls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				++defaultCalls;
				out.bytes = { 0xA0, 0xA1, 0xA2, 0xA3 };
				return true;
			};

			OwnerFill param1Fill;
			param1Fill.variantAxes = VariantKey::kAxisParam0;
			param1Fill.defaults.width = 1920;
			param1Fill.defaults.height = 1080;
			param1Fill.hasRequiredParam0 = true;
			param1Fill.requiredParam0 = 1;
			param1Fill.fill = [&param1Calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				++param1Calls;
				out.bytes = { 0xB1, 0xB2, 0xB3, 0xB4, 0xB5 };
				return true;
			};

			Assert::IsTrue(m.RegisterOwnerFill(kP7CameraFit, AcquireForm::Cpu, p7Unit, defaultFill)
				== SkeletonMemo::Registration::Registered, L"default param0==0 CPU fill registered");
			Assert::IsTrue(m.RegisterOwnerFill(kP7CameraFit, AcquireForm::Cpu, p7Unit, param1Fill)
				== SkeletonMemo::Registration::Registered, L"param0==1 variant CPU fill registered alongside default");

			VariantKey v0;
			VariantKey v1;
			v1.param0 = 1;
			VariantKey v2;
			v2.param0 = 2;

			Assert::IsTrue(m.HasOwnerFill(kP7CameraFit, AcquireForm::Cpu, v0), L"default owner present");
			Assert::IsTrue(m.HasOwnerFill(kP7CameraFit, AcquireForm::Cpu, v1), L"param0==1 owner present");

			const uint64_t seq = 12;
			const AcquireResult r0 = m.Acquire(kP7CameraFit, seq, AcquireForm::Cpu, v0);
			Assert::IsTrue(r0.status == AcquireStatus::FilledAtRead && r0.cpu != nullptr && r0.cpuBytes == 4,
				L"param0==0 must route to default fill");
			Assert::AreEqual(uint8_t(0xA0), r0.cpu[0]);

			const AcquireResult r1 = m.Acquire(kP7CameraFit, seq, AcquireForm::Cpu, v1);
			Assert::IsTrue(r1.status == AcquireStatus::FilledAtRead && r1.cpu != nullptr && r1.cpuBytes == 5,
				L"param0==1 must route to variantOwners_ fill");
			Assert::AreEqual(uint8_t(0xB1), r1.cpu[0]);

			// Negative control: undeclared param0==2 must fail with VariantUndeclared.
			const AcquireResult r2 = m.Acquire(kP7CameraFit, seq, AcquireForm::Cpu, v2);
			Assert::IsTrue(r2.status == AcquireStatus::Unavailable && r2.cause == AcquireCause::VariantUndeclared,
				L"negative control: param0==2 must be refused as VariantUndeclared");

			// Crop canonicalization for param0==1: full-frame crop matching defaults {1920, 1080} must hit HasReadyCpu.
			VariantKey v1FullCrop;
			v1FullCrop.param0 = 1;
			v1FullCrop.cropX = 0;
			v1FullCrop.cropY = 0;
			v1FullCrop.cropW = 1920;
			v1FullCrop.cropH = 1080;
			size_t readyBytes = 0;
			Assert::IsTrue(m.HasReadyCpu(kP7CameraFit, seq, v1FullCrop, &readyBytes),
				L"GAP-01: HasReadyCpu must resolve param0==1 OwnerLocked defaults to canonicalize full-frame crop");
			Assert::AreEqual<size_t>(5, readyBytes);

			// Patch 1 v2 [MAJ-03]: CopyPublished(id, seq, dst, n, v) forwards VariantKey & canonicalizes against variant owner defaults.
			std::array<uint8_t, 4> cp0{};
			Assert::IsTrue(m.CopyPublished(kP7CameraFit, seq, cp0.data(), cp0.size(), v0),
				L"GAP-01: CopyPublished default param0==0 must succeed");
			Assert::AreEqual(uint8_t(0xA0), cp0[0]);
			Assert::AreEqual(uint8_t(0xA3), cp0[3]);

			std::array<uint8_t, 5> cp1{};
			Assert::IsTrue(m.CopyPublished(kP7CameraFit, seq, cp1.data(), cp1.size(), v1),
				L"GAP-01: CopyPublished must forward VariantKey param0==1");
			Assert::AreEqual(uint8_t(0xB1), cp1[0]);
			Assert::AreEqual(uint8_t(0xB5), cp1[4]);

			std::array<uint8_t, 5> cp1Full{};
			Assert::IsTrue(m.CopyPublished(kP7CameraFit, seq, cp1Full.data(), cp1Full.size(), v1FullCrop),
				L"GAP-01: CopyPublished must canonicalize full-frame crop via param0==1 OwnerLocked defaults");
			Assert::AreEqual(uint8_t(0xB1), cp1Full[0]);
			Assert::AreEqual(uint8_t(0xB5), cp1Full[4]);
			Assert::IsFalse(m.CopyPublished(kP7CameraFit, seq, cp1.data(), 4, v1),
				L"GAP-01 negative control: CopyPublished with mismatched byte length must return false");
			Assert::IsFalse(m.CopyPublished(kP7CameraFit, seq, cp1.data(), cp1.size(), v2),
				L"GAP-01 negative control: CopyPublished with undeclared param0==2 must return false");

			// Patch 1 v2 [MAJ-03]: WouldAdmitAhead(id, seq, v) and CheckAheadAdmitted(id, seq, cause, v) forward VariantKey
			// into OwnerLocked(..., v) so param0==1 full-frame crop canonicalizes against param1Fill.defaults (1920x1080).
			QueueWindow win;
			win.current = seq;
			win.back = 2;
			win.ahead = 4;
			win.aheadCompute = 4;
			win.aheadBinding = AheadBinding::Consumer;
			m.SetWindow(win);
			m.OnSeal(seq);

			AheadPlan aheadPlan;
			aheadPlan.depth.push_back(AheadPlan::Entry{ uint16_t(kP7CameraFit), v1.Canonical().Hash(), 1 });
			aheadPlan.depth.push_back(AheadPlan::Entry{ uint16_t(kP7CameraFit), 0, 3 });
			m.SetAheadPlan(aheadPlan);

			Assert::IsTrue(m.WouldAdmitAhead(kP7CameraFit, seq + 2, v0),
				L"GAP-01: default param0==0 uses depth 3 and admits seq+2");
			Assert::IsTrue(m.WouldAdmitAhead(kP7CameraFit, seq + 1, v1FullCrop),
				L"GAP-01: param0==1 full-frame crop admits seq+1 within planned depth 1");
			Assert::IsFalse(m.WouldAdmitAhead(kP7CameraFit, seq + 2, v1),
				L"GAP-01: param0==1 planned depth 1 refuses seq+2");
			Assert::IsFalse(m.WouldAdmitAhead(kP7CameraFit, seq + 2, v1FullCrop),
				L"GAP-01: WouldAdmitAhead must canonicalize full-frame crop via param0==1 OwnerLocked defaults");
			AcquireCause aheadCause = AcquireCause::None;
			Assert::IsFalse(m.CheckAheadAdmitted(kP7CameraFit, seq + 2, aheadCause, v1FullCrop),
				L"GAP-01: CheckAheadAdmitted must forward VariantKey into OwnerLocked");
			Assert::IsTrue(aheadCause == AcquireCause::NotPlannedAhead);

			// UnregisterOwnerFill must erase BOTH owners_ and variantOwners_.
			Assert::IsTrue(m.UnregisterOwnerFill(kP7CameraFit, AcquireForm::Cpu, p7Unit),
				L"UnregisterOwnerFill must succeed for owning unit");
			Assert::IsFalse(m.HasOwnerFill(kP7CameraFit, AcquireForm::Cpu, v0),
				L"GAP-01: default owner must be erased after UnregisterOwnerFill");
			Assert::IsFalse(m.HasOwnerFill(kP7CameraFit, AcquireForm::Cpu, v1),
				L"GAP-01: param0==1 variantOwner must also be erased after UnregisterOwnerFill");
			Assert::AreEqual(1, defaultCalls.load());
			Assert::AreEqual(1, param1Calls.load());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(TryReadPublishedCpuAndCopyPublishedPrefixAreNonMutatingNonBlockingAndEpochSafe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(TryReadPublishedCpuAndCopyPublishedPrefixAreNonMutatingNonBlockingAndEpochSafe)
		{
			struct ScopedThreadJoin
			{
				std::thread t;
				~ScopedThreadJoin() { if (t.joinable()) t.join(); }
			};

			// (a) Miss: non-mutating vs Acquire mutating counters/LastCause.
			{
				SkeletonMemo m;
				const AcquireResult miss = m.TryReadPublishedCpu(kP10GrainSplit, 1);
				Assert::IsFalse(miss.Ok(), L"TryReadPublishedCpu miss must return !Ok()");
				uint8_t buf[16] = {};
				size_t total = 999;
				Assert::AreEqual<size_t>(0, m.CopyPublishedPrefix(kP10GrainSplit, 1, buf, sizeof(buf), VariantKey(), &total));
				Assert::AreEqual<uint64_t>(0, m.CountersOf(kP10GrainSplit).Unavailable(),
					L"TryReadPublishedCpu/CopyPublishedPrefix miss must not increment Unavailable()");
				Assert::IsTrue(m.Decisions().empty(), L"miss must not latch fallback decisions");
				Assert::IsTrue(m.LastCause(kP10GrainSplit).empty(), L"miss must not set LastCause");

				// Negative control: Acquire on same missing product increments NoOwnerFill and sets LastCause.
				const AcquireResult acqMiss = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu);
				Assert::IsTrue(acqMiss.status == AcquireStatus::Unavailable && acqMiss.cause == AcquireCause::NoOwnerFill);
				Assert::AreEqual<uint64_t>(1, m.CountersOf(kP10GrainSplit).unavailable[size_t(AcquireCause::NoOwnerFill)]);
				Assert::IsFalse(m.LastCause(kP10GrainSplit).empty());
			}

			// (b) Entry::Filling held on worker -> non-blocking immediate return, then (c) 512-byte prefix copy & (d) BumpEpoch.
			{
				SkeletonMemo m;
				std::mutex gateMu;
				std::condition_variable gateCv;
				bool entered = false;
				bool release = false;

				OwnerFill f;
				f.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					{
						std::lock_guard<std::mutex> lk(gateMu);
						entered = true;
					}
					gateCv.notify_all();
					{
						std::unique_lock<std::mutex> lk(gateMu);
						gateCv.wait(lk, [&] { return release; });
					}
					out.bytes.resize(512);
					for (size_t i = 0; i < out.bytes.size(); ++i)
						out.bytes[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFF);
					return true;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f)
					== SkeletonMemo::Registration::Registered);

				AcquireResult workerRes;
				{
					ScopedThreadJoin worker;
					worker.t = std::thread([&] {
						workerRes = m.Acquire(kP10GrainSplit, 7, AcquireForm::Cpu);
					});
					{
						std::unique_lock<std::mutex> lk(gateMu);
						Assert::IsTrue(gateCv.wait_for(lk, std::chrono::seconds(5), [&] { return entered; }),
							L"worker must enter owner fill");
					}

					// While Entry::Filling is in flight, both read-only APIs must return immediately without blocking.
					const AcquireResult whileFilling = m.TryReadPublishedCpu(kP10GrainSplit, 7);
					Assert::IsFalse(whileFilling.Ok(), L"TryReadPublishedCpu must not block on Entry::Filling");
					uint8_t tmp[16] = {};
					Assert::AreEqual<size_t>(0, m.CopyPublishedPrefix(kP10GrainSplit, 7, tmp, sizeof(tmp)),
						L"CopyPublishedPrefix must return 0 on Entry::Filling without blocking");

					{
						std::lock_guard<std::mutex> lk(gateMu);
						release = true;
					}
					gateCv.notify_all();
				}
				Assert::IsTrue(workerRes.status == AcquireStatus::FilledAtRead && workerRes.cpuBytes == 512);

				// (c) Prefix truncation: 64 of 512 bytes copied, sentinel bytes [64..79] untouched.
				std::array<uint8_t, 80> dst{};
				dst.fill(0xEE);
				size_t total = 0;
				const size_t copied = m.CopyPublishedPrefix(kP10GrainSplit, 7, dst.data(), 64, VariantKey(), &total);
				Assert::AreEqual<size_t>(64, copied);
				Assert::AreEqual<size_t>(512, total);
				for (size_t i = 0; i < 64; ++i)
					Assert::AreEqual(static_cast<uint8_t>((i * 7 + 3) & 0xFF), dst[i]);
				for (size_t i = 64; i < 80; ++i)
					Assert::AreEqual(uint8_t(0xEE), dst[i], L"sentinel bytes beyond maxBytes must remain untouched");

				const AcquireResult readyRead = m.TryReadPublishedCpu(kP10GrainSplit, 7);
				Assert::IsTrue(readyRead.Ok() && readyRead.status == AcquireStatus::Reused && readyRead.cpuBytes == 512);

				// (d) Post-BumpEpoch(Flush) refusal.
				m.BumpEpoch(SkeletonMemo::InvalidateCause::Flush);
				Assert::IsFalse(m.TryReadPublishedCpu(kP10GrainSplit, 7).Ok(), L"post-BumpEpoch TryReadPublishedCpu must miss");
				Assert::AreEqual<size_t>(0, m.CopyPublishedPrefix(kP10GrainSplit, 7, dst.data(), 64),
					L"post-BumpEpoch CopyPublishedPrefix must return 0");
				Assert::IsFalse(m.HasReadyCpu(kP10GrainSplit, 7), L"post-BumpEpoch HasReadyCpu must return false");
			}

			// (e) Render-thread lane_.read vs off-render-thread lane_.copyPublished.
			{
				SkeletonMemo m;
				m.SetRenderThread(std::this_thread::get_id());
				static const std::vector<uint8_t> kRenderLaneBytes = { 0x11, 0x22, 0x33 };
				static const std::vector<uint8_t> kCopyLaneBytes = { 0x44, 0x55, 0x66, 0x77 };
				std::atomic<int> readCalls{ 0 };
				std::atomic<int> copyCalls{ 0 };

				LaneSlotSource src;
				src.token = &m;
				src.read = [&](ProductId id, uint64_t seq, AcquireForm form, LaneSlotSource::Read* rd) {
					if (id == kP4SourceStats && seq == 9 && form == AcquireForm::Cpu && rd) {
						++readCalls;
						rd->cpu = kRenderLaneBytes.data();
						rd->cpuBytes = kRenderLaneBytes.size();
						return LaneSlotSource::State::Present;
					}
					return LaneSlotSource::State::Absent;
				};
				src.copyPublished = [&](ProductId id, uint64_t seq, std::vector<uint8_t>* copy) {
					if (id == kP4SourceStats && seq == 9 && copy) {
						++copyCalls;
						*copy = kCopyLaneBytes;
						return LaneSlotSource::State::Present;
					}
					return LaneSlotSource::State::Absent;
				};
				m.BindLane(src, {});

				const AcquireResult onRender = m.TryReadPublishedCpu(kP4SourceStats, 9);
				Assert::IsTrue(onRender.Ok() && onRender.source == AcquireSource::LaneSlot && onRender.cpuBytes == 3);
				Assert::AreEqual(uint8_t(0x11), onRender.cpu[0]);
				Assert::AreEqual(1, readCalls.load());
				Assert::AreEqual(0, copyCalls.load());

				AcquireResult offRender;
				{
					ScopedThreadJoin worker;
					worker.t = std::thread([&] {
						offRender = m.TryReadPublishedCpu(kP4SourceStats, 9);
					});
				}
				Assert::IsTrue(offRender.Ok() && offRender.source == AcquireSource::LaneSlot && offRender.cpuBytes == 4);
				Assert::AreEqual(uint8_t(0x44), offRender.cpu[0]);
				Assert::AreEqual(1, readCalls.load());
				Assert::AreEqual(1, copyCalls.load());
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RetryableDeclineReportsOwnerDeclinedWakesWaitersAndDoesNotLatch)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RetryableDeclineReportsOwnerDeclinedWakesWaitersAndDoesNotLatch)
		{
			struct ScopedThreadJoin
			{
				std::thread t;
				~ScopedThreadJoin() { if (t.joinable()) t.join(); }
			};

			// Positive case: retryableDecline wakes concurrent waiter with OwnerDeclined and retries on call 2.
			{
				SkeletonMemo m;
				std::mutex mu;
				std::condition_variable cv;
				bool inFill1 = false;
				bool releaseFill1 = false;
				std::atomic<int> calls{ 0 };

				OwnerFill f;
				f.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					const int n = ++calls;
					if (n == 1) {
						{
							std::lock_guard<std::mutex> lk(mu);
							inFill1 = true;
						}
						cv.notify_all();
						{
							std::unique_lock<std::mutex> lk(mu);
							cv.wait(lk, [&] { return releaseFill1; });
						}
						out.retryableDecline = true;
						out.declineReason = "early upload in flight";
						return false;
					}
					out.bytes = { 0x5A, 0xA5 };
					return true;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f)
					== SkeletonMemo::Registration::Registered);

				AcquireResult caller1;
				AcquireResult waiter1;
				{
					ScopedThreadJoin tCaller;
					ScopedThreadJoin tWaiter;
					tCaller.t = std::thread([&] {
						caller1 = m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
					});
					{
						std::unique_lock<std::mutex> lk(mu);
						Assert::IsTrue(cv.wait_for(lk, std::chrono::seconds(5), [&] { return inFill1; }));
					}
					tWaiter.t = std::thread([&] {
						waiter1 = m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
					});
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
					while (m.ActiveWaiterCount() == 0 && std::chrono::steady_clock::now() < deadline)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					Assert::IsTrue(m.ActiveWaiterCount() >= 1, L"waiter must block on in-flight fill before release");
					{
						std::lock_guard<std::mutex> lk(mu);
						releaseFill1 = true;
					}
					cv.notify_all();
				}

				Assert::IsTrue(caller1.status == AcquireStatus::Unavailable && caller1.cause == AcquireCause::OwnerDeclined,
					L"caller must receive OwnerDeclined (not ReadbackPending)");
				Assert::IsTrue(waiter1.status == AcquireStatus::Unavailable && waiter1.cause == AcquireCause::OwnerDeclined,
					L"concurrent waiter must wake and receive OwnerDeclined");
				Assert::IsTrue(Has(m.LastCause(kP10GrainSplit), "early upload in flight"),
					L"LastCause must carry the retryable decline reason");
				Assert::AreEqual(1, calls.load());

				// Call 2 on the identical key must re-invoke the owner fill, succeed, and clear LastCause.
				const AcquireResult caller2 = m.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
				Assert::IsTrue(caller2.status == AcquireStatus::FilledAtRead && caller2.cpuBytes == 2);
				Assert::AreEqual(2, calls.load());
				Assert::IsTrue(m.LastCause(kP10GrainSplit).empty(), L"successful retry must clear LastCause");
			}

			// 3 negative controls: non-retryable decline, throwing fill (even with retryableDecline=true),
			// and return-true with empty bytes (even with retryableDecline=true) MUST latch Entry::Declined.
			for (int mode = 0; mode < 3; ++mode)
			{
				SkeletonMemo m;
				std::atomic<int> calls{ 0 };
				OwnerFill f;
				f.fill = [mode, &calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) -> bool {
					++calls;
					if (mode == 0) {
						out.retryableDecline = false;
						out.declineReason = "permanent decline";
						return false;
					}
					if (mode == 1) {
						out.retryableDecline = true;
						throw std::runtime_error("boom");
					}
					out.retryableDecline = true;
					out.bytes.clear();
					return true;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f)
					== SkeletonMemo::Registration::Registered);

				const AcquireResult first = m.Acquire(kP10GrainSplit, 10 + static_cast<uint64_t>(mode), AcquireForm::Cpu);
				const AcquireResult second = m.Acquire(kP10GrainSplit, 10 + static_cast<uint64_t>(mode), AcquireForm::Cpu);
				Assert::IsTrue(first.status == AcquireStatus::Unavailable && first.cause == AcquireCause::OwnerDeclined);
				Assert::IsTrue(second.status == AcquireStatus::Unavailable && second.cause == AcquireCause::OwnerDeclined);
				Assert::AreEqual(1, calls.load(),
					L"negative control: permanent decline, throwing fill, and empty-bytes fill must latch Entry::Declined");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RetryableAheadDeclineClearsOnLiveServeOrSealWhilePermanentAndLiveDeclinesStayLatched)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RetryableAheadDeclineClearsOnLiveServeOrSealWhilePermanentAndLiveDeclinesStayLatched)
		{
			// 1. Ahead retryable decline (seq > lastSeal_, e.g. p13: seq not offered this frame):
			//    surfaces visibly immediately, then clears on a live render-frame serve OR when OnSeal(aheadSeq) runs.
			{
				SkeletonMemo m;
				m.SetRenderThread(std::this_thread::get_id());
				m.OnSeal(10);

				OwnerFill f;
				f.fill = [](const OwnerFillRequest& req, SkeletonMemo&, OwnerFillOutput& out) -> bool {
					if (req.seq > 10u) {
						out.retryableDecline = true;
						out.declineReason = "p13: seq not offered this frame";
						return false;
					}
					out.bytes = { 0x11, 0x22 };
					return true;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f)
					== SkeletonMemo::Registration::Registered);

				const AcquireResult aheadMiss = m.Acquire(kP10GrainSplit, 14, AcquireForm::Cpu);
				Assert::IsTrue(aheadMiss.status == AcquireStatus::Unavailable && aheadMiss.cause == AcquireCause::OwnerDeclined);
				Assert::IsTrue(Has(m.LastCause(kP10GrainSplit), "p13: seq not offered this frame"),
					L"ahead retryable decline must surface visibly immediately");
				Assert::IsFalse(m.Decisions().empty(), L"ahead retryable decline must appear in Decisions() while active");

				// Serving live render frame seq 10 (< 14) must clear the transient ahead-probe LastCause.
				const AcquireResult liveOk = m.Acquire(kP10GrainSplit, 10, AcquireForm::Cpu);
				Assert::IsTrue(liveOk.Ok(), L"live frame 10 succeeds");
				Assert::IsTrue(m.LastCause(kP10GrainSplit).empty(),
					L"live frame serve must clear stale retryable ahead-probe LastCause");
				Assert::IsTrue(m.Decisions().empty(), L"live frame serve must clear retryable ahead-probe Decisions()");

				// Re-trigger ahead retryable decline on seq 14; sealing earlier frames keeps it visible,
				// sealing seq 14 retires the expired ahead probe cleanly.
				const AcquireResult aheadMiss2 = m.Acquire(kP10GrainSplit, 14, AcquireForm::Cpu);
				Assert::IsTrue(aheadMiss2.status == AcquireStatus::Unavailable);
				Assert::IsFalse(m.Decisions().empty());
				m.OnSeal(13);
				Assert::IsFalse(m.Decisions().empty(), L"sealing seq 13 (< 14) must keep seq 14 ahead probe visible");
				m.OnSeal(14);
				Assert::IsTrue(m.LastCause(kP10GrainSplit).empty() && m.Decisions().empty(),
					L"sealing seq 14 must expire the transient ahead retryable probe");
			}

			// 2. Sibling parity: TryReadPublishedGpu hit must clear stale LastCause / Decisions() (matching TryReadPublishedCpu).
			{
				SkeletonMemo m;
				m.SetRenderThread(std::this_thread::get_id());
				int dummyTex = 42;
				OwnerFill gpuFill;
				gpuFill.view = true;
				gpuFill.fill = [&](const OwnerFillRequest& req, SkeletonMemo&, OwnerFillOutput& out) -> bool {
					if (req.seq == 20u) {
						out.retryableDecline = true;
						out.declineReason = "p13: seq not offered this frame";
						return false;
					}
					out.gpu.resource = &dummyTex;
					out.gpu.bytes = 0;
					return true;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, gpuFill)
					== SkeletonMemo::Registration::Registered);

				Assert::IsTrue(m.Acquire(kP10GrainSplit, 21, AcquireForm::Gpu).Ok());
				Assert::IsFalse(m.Acquire(kP10GrainSplit, 20, AcquireForm::Gpu).Ok());
				Assert::IsFalse(m.Decisions().empty(), L"precondition: seq 20 failure engaged Decisions()");

				const AcquireResult gpuHit = m.TryReadPublishedGpu(kP10GrainSplit, 21);
				Assert::IsTrue(gpuHit.Ok(), L"TryReadPublishedGpu must hit cached seq 21");
				Assert::IsTrue(m.LastCause(kP10GrainSplit).empty() && m.Decisions().empty(),
					L"TryReadPublishedGpu hit at seq >= failedSeq must clear stale LastCause and Decisions()");
			}

			// 3. Negative controls (Rule 4): permanent ahead decline AND live-frame retryable decline MUST NOT be cleared by OnSeal or older-seq serve.
			{
				SkeletonMemo m;
				m.SetRenderThread(std::this_thread::get_id());
				m.OnSeal(10);
				OwnerFill permFill;
				permFill.fill = [](const OwnerFillRequest& req, SkeletonMemo&, OwnerFillOutput& out) -> bool {
					if (req.seq == 14u) {
						out.retryableDecline = false;
						out.declineReason = "permanent hardware refusal";
						return false;
					}
					out.bytes = { 0x33 };
					return true;
				};
				Assert::IsTrue(m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, permFill)
					== SkeletonMemo::Registration::Registered);

				Assert::IsFalse(m.Acquire(kP10GrainSplit, 14, AcquireForm::Cpu).Ok());
				Assert::IsTrue(m.Acquire(kP10GrainSplit, 10, AcquireForm::Cpu).Ok());
				m.OnSeal(14);
				Assert::IsTrue(Has(m.LastCause(kP10GrainSplit), "permanent hardware refusal") && !m.Decisions().empty(),
					L"negative control: permanent ahead decline must NOT clear on older-seq serve or OnSeal");
			}
		}
	};

}
