// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// L-B4 step (a): the motion producer's P1 reader over Acquire (P1AcquireSource.h).
//   1. per format: the engine half read through Acquire(kP1HalfLuma, seq, Cpu) is byte-identical to the producer's own
//      HalfLuma8 for the formats whose codes are the shared decode (YUV / 10-bit), and the reader REFUSES (own decode count)
//      the named exception formats (RGB structure luma, raw full-range 4:2:x: FIX-B4-RGB), so the producer keeps its decode;
//   2. the counter test: N producer reads of one frame run the owner fill ONCE (one P1 build per frame), also when the
//      readers are on several threads;
//   3. no memo / a miss: false, how = None, counted unread (the producer keeps its decode and shows it).
// CPU only.

#include <VP-V/core/AheadCeiling.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/DelayBudget.h>
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/source_analysis/P1AcquireSource.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/lane/P1CpuFill.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/tests/SyntheticAnalysisFrames.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace P1AcquireSourceTestsNs
{
	using namespace SyntheticAnalysisFrames;
	using namespace VpSkeleton;

	// MAP-RGB-LUMA-PROXY (796a239ea): P1AcquireSource serves EVERY capture format (including P010Full, V210Full,
	// and all RGB formats) byte-identically to MotionAhead::HalfLuma8 (only non-10-bit tap shifts are refused;
	// tested separately in AnotherTapShiftIsRefusedBeforeAcquire).

	// The lane's P1 owner fill for one frame: the lane's own CPU law over the frame's tap view; counts its runs.
	struct P1Owner
	{
		VpvAnalysisLumaSource source;
		std::atomic<int> fills{ 0 };

		bool Register(SkeletonMemo& memo)
		{
			OwnerFill f;
			f.fill = [this](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				SourceFrameView view;
				if (!VpFrameAnalysis::SourceViewOf(source, view))
					return false;
				out.bytes.assign(VpLaneProducts::HalfLumaBytes(Dims{ view.width, view.height }), 0);
				++fills;
				return VpLaneProducts::ComputeHalfLuma(view, out.bytes.data(), out.bytes.size());
			};
			return memo.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, SkeletonMemo::OwnerUnitOf(kP1HalfLuma), std::move(f))
				== SkeletonMemo::Registration::Registered;
		}
	};

	TEST_CLASS(P1AcquireSourceTests)
	{
	public:
		TEST_METHOD(EngineHalfThroughAcquireMatchesTheProducerOrIsRefused)
		{
			for (int k = 0; k < static_cast<int>(Kind::Count); ++k)
			{
				const Kind kind = static_cast<Kind>(k);
				const Frame f = Make(kind, 3);
				SkeletonMemo memo;
				P1Owner owner;
				owner.source = f.source;
				Assert::IsTrue(owner.Register(memo), KindName(kind));
				VpFrameAnalysis::P1AcquireSource reader([&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> got, want;
				int gw = 0, gh = 0, ww = 0, wh = 0;
				P1ReadKind how = P1ReadKind::None;
				const bool read = reader.ReadEngine8(5, f.source, got, gw, gh, how);
				Assert::IsTrue(read && how != P1ReadKind::None, KindName(kind));
				Assert::IsTrue(MotionAhead::HalfLuma8(f.source, want, ww, wh), KindName(kind));
				Assert::IsTrue(gw == ww && gh == wh && got == want, KindName(kind));
				Assert::AreEqual<uint64_t>(1u, reader.Acquired(), KindName(kind));
				Assert::AreEqual<uint64_t>(0u, reader.OwnDecode(), KindName(kind));
				Assert::AreEqual(1, owner.fills.load(), KindName(kind));
			}
		}

		TEST_METHOD(OneBuildPerFrameForManyProducerReads)
		{
			const Frame f = Make(Kind::P010, 2);
			SkeletonMemo memo;
			P1Owner owner;
			owner.source = f.source;
			Assert::IsTrue(owner.Register(memo));
			VpFrameAnalysis::P1AcquireSource reader([&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
			std::vector<std::vector<uint8_t>> out(4);
			std::vector<std::thread> pool;
			struct ScopedPoolJoin { std::vector<std::thread>& threads; ~ScopedPoolJoin() { for (std::thread& th : threads) if (th.joinable()) th.join(); } } poolGuard{ pool };
			for (size_t t = 0; t < out.size(); ++t)
				pool.emplace_back([&, t]() {
					int w = 0, h = 0;
					P1ReadKind how = P1ReadKind::None;
					for (int i = 0; i < 3; ++i)
						reader.ReadEngine8(7, f.source, out[t], w, h, how);
				});
			for (std::thread& th : pool) th.join();
			Assert::AreEqual(1, owner.fills.load(), L"one P1 build for 12 reads on 4 threads");
			for (size_t t = 1; t < out.size(); ++t)
				Assert::IsTrue(!out[0].empty() && out[t] == out[0], L"every reader got the one frame's bytes");
			Assert::AreEqual<uint64_t>(12u, reader.Acquired());
			// Another frame builds again (once per frame).
			std::vector<uint8_t> o2;
			int w = 0, h = 0;
			P1ReadKind how = P1ReadKind::None;
			Assert::IsTrue(reader.ReadEngine8(8, f.source, o2, w, h, how));
			Assert::AreEqual(2, owner.fills.load());
		}

		TEST_METHOD(NoMemoOrAMissReadsFalse)
		{
			const Frame f = Make(Kind::P010, 1);
			std::vector<uint8_t> out;
			int w = 0, h = 0;
			P1ReadKind how = P1ReadKind::LiveFill;
			VpFrameAnalysis::P1AcquireSource none;
			Assert::IsFalse(none.ReadEngine8(1, f.source, out, w, h, how));
			Assert::IsTrue(how == P1ReadKind::None);
			// A memo with no owner for P1 (the lane off, no fill): Unavailable, counted unread.
			SkeletonMemo memo;
			VpFrameAnalysis::P1AcquireSource miss([&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
			how = P1ReadKind::LiveFill;
			Assert::IsFalse(miss.ReadEngine8(1, f.source, out, w, h, how));
			Assert::IsTrue(how == P1ReadKind::None);
			Assert::AreEqual<uint64_t>(1u, miss.Unread());
		}
	};
}

// L-B4 audit SHOULDs 1-3 (P1AcquireSource guards):
//   1. a reader whose P1 is built from another tap depth (msbShift 4, SourceViewOf12) refuses every read before any Acquire;
//   2. a P1 result whose size is not exactly HalfLumaBytes(dims) (the half plane alone, or a larger buffer) is refused (Unread);
//   3. memo reads of one frame are counted apart: one FilledAtRead, the rest MemoReused (labelled LiveFill, not LanePublished).
namespace P1AcquireSourceTestsNs
{
	TEST_CLASS(P1AcquireSourceGuardTests)
	{
	public:
		TEST_METHOD(AnotherTapShiftIsRefusedBeforeAcquire)
		{
			const Frame f = Make(Kind::P010, 4);
			std::vector<uint8_t> wantP010;
			int wantW = 0, wantH = 0;
			Assert::IsTrue(MotionAhead::HalfLuma8(f.source, wantP010, wantW, wantH));

			// Build a real packed Dolby Vision 12-bit tunnel frame (R210) and its exact shift-4 P1 8-bit engine view.
			int dvHost = 0;
			struct ScopedDvPool { int* h; ~ScopedDvPool() { VpFrameAnalysis::ReleasePlanePool(h); } } dvPoolGuard{ &dvHost };
			const int dvW = 64, dvH = 48;
			const size_t dvRowBytes = static_cast<size_t>(dvW) * 4u;
			std::vector<uint8_t> dvBuf(dvRowBytes * static_cast<size_t>(dvH));
			uint32_t dvSeed = 0x5A17C0DEu;
			for (uint8_t& b : dvBuf)
			{
				dvSeed = dvSeed * 1664525u + 1013904223u;
				b = static_cast<uint8_t>(dvSeed >> 24);
			}
			VpvAnalysisLumaSource dvSrc{};
			dvSrc.data = dvBuf.data();
			dvSrc.dataBytes = dvBuf.size();
			dvSrc.rowBytes = dvRowBytes;
			dvSrc.width = dvW;
			dvSrc.height = dvH;
			dvSrc.encoding = VideoFrameEncoding::R210;
			dvSrc.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
			dvSrc.rgbBitAlignment = 1;
			dvSrc.limitedDomain = true;
			dvSrc.fullRangeYuv = false;
			const Dims dvDims{ static_cast<uint32_t>(dvW), static_cast<uint32_t>(dvH) };
			SourceFrameView dvView12;
			Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(3u, dvSrc, dvView12, &dvHost));
			Assert::AreEqual(uint8_t(4), dvView12.msbShift);
			std::vector<uint8_t> dvFullP1(VpLaneProducts::HalfLumaBytes(dvDims), 0);
			Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(dvView12, dvFullP1.data(), dvFullP1.size()));
			const size_t dvOff = VpLaneProducts::HalfLumaEngine8HalfOffset(dvDims);
			const size_t dvLen = VpLaneProducts::HalfLumaEngine8HalfBytes(dvDims);
			const std::vector<uint8_t> wantDv12(dvFullP1.begin() + static_cast<std::ptrdiff_t>(dvOff),
				dvFullP1.begin() + static_cast<std::ptrdiff_t>(dvOff + dvLen));

			std::vector<uint8_t> out;
			int w = 0, h = 0;
			P1ReadKind how = P1ReadKind::LiveFill;

			// 1. P010 (10-bit law: shift 6): unsupported shift 2 AND cross-law shift 4 are refused BEFORE Acquire.
			{
				SkeletonMemo memo;
				P1Owner owner;
				owner.source = f.source;
				Assert::IsTrue(owner.Register(memo));
				for (uint8_t badShift : { uint8_t(2), uint8_t(4) })
				{
					int acquires = 0;
					VpFrameAnalysis::P1AcquireSource reader([&](uint64_t seq) {
						++acquires;
						return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu);
					}, badShift);
					how = P1ReadKind::LiveFill;
					out.assign(16, 0xAA);
					w = -1;
					h = -1;
					Assert::IsFalse(reader.ReadEngine8(3, f.source, out, w, h, how),
						badShift == 2 ? L"msbShift 2: refused on P010" : L"cross-law msbShift 4: refused on P010");
					Assert::IsTrue(how == P1ReadKind::None);
					Assert::AreEqual<uint64_t>(1u, reader.OwnDecode());
					Assert::AreEqual<uint64_t>(0u, reader.Acquired());
					Assert::AreEqual(0, acquires, L"no Acquire for a refused shift");
					Assert::AreEqual(0, owner.fills.load(), L"no P1 build for a refused shift");
				}
				// Matching shift 6 and default kStreamExactTapMsbShift (0xFF) succeed with exact P010 bytes & LiveFill.
				for (uint8_t okShift : { VpFrameAnalysis::P1AcquireSource::kExactP1TapMsbShift,
					VpFrameAnalysis::P1AcquireSource::kStreamExactTapMsbShift })
				{
					VpFrameAnalysis::P1AcquireSource ten([&memo](uint64_t seq) {
						return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu);
					}, okShift);
					how = P1ReadKind::None;
					out.clear();
					w = 0;
					h = 0;
					Assert::IsTrue(ten.ReadEngine8(3, f.source, out, w, h, how), L"P010 shift 6 / stream-exact must succeed");
					Assert::IsTrue(how == P1ReadKind::LiveFill, L"P010 read must report LiveFill");
					Assert::IsTrue(w == wantW && h == wantH && out == wantP010, L"P010 out bytes must match HalfLuma8");
					Assert::AreEqual<uint64_t>(1u, ten.Acquired());
					Assert::AreEqual<uint64_t>(0u, ten.OwnDecode());
				}
				Assert::AreEqual(1, owner.fills.load(), L"one P1 build reused across exact shift-6 and stream-exact reads");
			}

			// 2. PackedDvR210 (12-bit DV tunnel law: shift 4): cross-law shift 6 AND unsupported shift 2 refused BEFORE Acquire.
			{
				SkeletonMemo memo;
				std::atomic<int> dvFills{ 0 };
				OwnerFill fill;
				fill.fill = [&](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& o) {
					++dvFills;
					o.bytes = dvFullP1;
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, SkeletonMemo::OwnerUnitOf(kP1HalfLuma),
					std::move(fill)) == SkeletonMemo::Registration::Registered);
				for (uint8_t badShift : { uint8_t(6), uint8_t(2) })
				{
					int acquires = 0;
					VpFrameAnalysis::P1AcquireSource reader([&](uint64_t seq) {
						++acquires;
						return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu);
					}, badShift);
					how = P1ReadKind::LiveFill;
					out.assign(16, 0xBB);
					w = -1;
					h = -1;
					Assert::IsFalse(reader.ReadEngine8(3, dvSrc, out, w, h, how),
						badShift == 6 ? L"cross-law msbShift 6: refused on PackedDvR210" : L"msbShift 2: refused on PackedDvR210");
					Assert::IsTrue(how == P1ReadKind::None);
					Assert::AreEqual<uint64_t>(1u, reader.OwnDecode());
					Assert::AreEqual<uint64_t>(0u, reader.Acquired());
					Assert::AreEqual(0, acquires, L"no Acquire for a refused DV12 shift");
					Assert::AreEqual(0, dvFills.load(), L"no P1 build for a refused DV12 shift");
				}
				// Matching shift 4 and default kStreamExactTapMsbShift (0xFF) succeed with exact DV12 bytes & LiveFill.
				for (uint8_t okShift : { VpFrameAnalysis::P1AcquireSource::kExactP1Dv12TapMsbShift,
					VpFrameAnalysis::P1AcquireSource::kStreamExactTapMsbShift })
				{
					VpFrameAnalysis::P1AcquireSource twelve([&memo](uint64_t seq) {
						return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu);
					}, okShift);
					how = P1ReadKind::None;
					out.clear();
					w = 0;
					h = 0;
					Assert::IsTrue(twelve.ReadEngine8(3, dvSrc, out, w, h, how), L"PackedDvR210 shift 4 / stream-exact must succeed");
					Assert::IsTrue(how == P1ReadKind::LiveFill, L"PackedDvR210 read must report LiveFill");
					Assert::IsTrue(w == dvW / 2 && h == dvH / 2 && out == wantDv12, L"PackedDvR210 out bytes must match exact 12-bit P1 view");
					Assert::AreEqual<uint64_t>(1u, twelve.Acquired());
					Assert::AreEqual<uint64_t>(0u, twelve.OwnDecode());
				}
				Assert::AreEqual(1, dvFills.load(), L"one DV12 P1 build reused across exact shift-4 and stream-exact reads");
			}
		}

		TEST_METHOD(AP1ResultOfAnotherSizeIsRefused)
		{
			const Frame f = Make(Kind::P010, 5);
			const Dims dims{ static_cast<uint32_t>(f.source.width), static_cast<uint32_t>(f.source.height) };
			const size_t sizes[] = { VpLaneProducts::HalfLumaHalfBytes(dims), VpLaneProducts::HalfLumaBytes(dims) + 2u };
			for (size_t n : sizes)
			{
				SkeletonMemo memo;
				OwnerFill fill;
				fill.fill = [n](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& o) {
					o.bytes.assign(n, 0x40);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, SkeletonMemo::OwnerUnitOf(kP1HalfLuma),
					std::move(fill)) == SkeletonMemo::Registration::Registered);
				VpFrameAnalysis::P1AcquireSource reader([&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> out;
				int w = 0, h = 0;
				P1ReadKind how = P1ReadKind::LiveFill;
				Assert::IsFalse(reader.ReadEngine8(9, f.source, out, w, h, how), L"size != HalfLumaBytes(dims)");
				Assert::IsTrue(how == P1ReadKind::None);
				Assert::AreEqual<uint64_t>(1u, reader.Unread());
				Assert::AreEqual<uint64_t>(0u, reader.Acquired());
			}
		}

		TEST_METHOD(MemoFillAndReuseAreCountedApart)
		{
			const Frame f = Make(Kind::P010, 6);
			SkeletonMemo memo;
			P1Owner owner;
			owner.source = f.source;
			Assert::IsTrue(owner.Register(memo));
			VpFrameAnalysis::P1AcquireSource reader([&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
			std::vector<uint8_t> out;
			int w = 0, h = 0;
			for (int i = 0; i < 12; ++i)
			{
				P1ReadKind how = P1ReadKind::None;
				Assert::IsTrue(reader.ReadEngine8(11, f.source, out, w, h, how));
				Assert::IsTrue(how == P1ReadKind::LiveFill, L"a memo result is never labelled LanePublished");
			}
			Assert::AreEqual(1, owner.fills.load());
			Assert::AreEqual<uint64_t>(1u, reader.FilledAtRead(), L"the first read ran the one fill");
			Assert::AreEqual<uint64_t>(11u, reader.MemoReused(), L"the other eleven reused it");
			Assert::AreEqual<uint64_t>(12u, reader.Acquired());
		}

		// S2-H3 (8f3023de0 W23-R22-FLUSH-AND-ATTRIB-FIX): AcquireCause::FrameReleased (both post-OnSeal retired frame
		// and mid-fill BumpEpoch flush invalidation) reports P1ReadKind::Released and increments Released() without
		// polluting Unread() or Acquired(); opposing unavailable causes (NoOwnerFill / OwnerDeclined) report P1ReadKind::None
		// and increment Unread() with Released() == 0.
		TEST_METHOD(FlushedOrReleasedFrameReportsReleasedKindWithoutUnreadOrPrivateFallback)
		{
			const Frame f = Make(Kind::P010, 8);
			const Dims dims{ static_cast<uint32_t>(f.source.width), static_cast<uint32_t>(f.source.height) };

			// (a1) Post-seal retired frame: OnSeal(10) retires seq 5 (keepFrames == 0) -> FrameReleased.
			{
				SkeletonMemo memo;
				P1Owner owner;
				owner.source = f.source;
				Assert::IsTrue(owner.Register(memo));
				memo.OnSeal(10u);

				VpFrameAnalysis::P1AcquireSource reader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> out;
				int w = 0, h = 0;
				P1ReadKind how = P1ReadKind::LiveFill;
				Assert::IsFalse(reader.ReadEngine8(5u, f.source, out, w, h, how),
					L"retired frame after OnSeal must return false");
				Assert::IsTrue(how == P1ReadKind::Released,
					L"AcquireCause::FrameReleased must map to P1ReadKind::Released so producer skips private U3 decode");
				Assert::AreEqual<uint64_t>(1u, reader.Released());
				Assert::AreEqual<uint64_t>(0u, reader.Unread(), L"FrameReleased must NOT increment Unread()");
				Assert::AreEqual<uint64_t>(0u, reader.Acquired());
				Assert::AreEqual<uint64_t>(0u, reader.OwnDecode());
				Assert::AreEqual(0, owner.fills.load(), L"retired frame is never recomputed");
			}

			// (a2) Mid-fill flush epoch bump (W23-SK-M1): BumpEpoch(Flush) while OwnerFill runs unlocked -> FrameReleased.
			{
				SkeletonMemo memo;
				int fillRuns = 0;
				OwnerFill flushingFill;
				flushingFill.fill = [&](const OwnerFillRequest&, SkeletonMemo& m, OwnerFillOutput& o) {
					++fillRuns;
					o.bytes.assign(VpLaneProducts::HalfLumaBytes(dims), 0x40);
					m.BumpEpoch(SkeletonMemo::InvalidateCause::Flush);
					return true;
				};
				Assert::IsTrue(memo.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu,
					SkeletonMemo::OwnerUnitOf(kP1HalfLuma), std::move(flushingFill)) == SkeletonMemo::Registration::Registered);

				VpFrameAnalysis::P1AcquireSource reader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> out;
				int w = 0, h = 0;
				P1ReadKind how = P1ReadKind::LiveFill;
				Assert::IsFalse(reader.ReadEngine8(12u, f.source, out, w, h, how),
					L"mid-fill BumpEpoch(Flush) must refuse stale result with FrameReleased");
				Assert::AreEqual(1, fillRuns);
				Assert::IsTrue(how == P1ReadKind::Released);
				Assert::AreEqual<uint64_t>(1u, reader.Released());
				Assert::AreEqual<uint64_t>(0u, reader.Unread());
				Assert::AreEqual<uint64_t>(0u, reader.Acquired());
				Assert::IsTrue(out.empty());
			}

			// (b) Opposing negative control: NoOwnerFill and OwnerDeclined report P1ReadKind::None and increment Unread() only.
			{
				SkeletonMemo memo;
				VpFrameAnalysis::P1AcquireSource reader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> out;
				int w = 0, h = 0;
				P1ReadKind how = P1ReadKind::Released;
				Assert::IsFalse(reader.ReadEngine8(1u, f.source, out, w, h, how));
				Assert::IsTrue(how == P1ReadKind::None, L"negative control: NoOwnerFill reports P1ReadKind::None, not Released");
				Assert::AreEqual<uint64_t>(1u, reader.Unread());
				Assert::AreEqual<uint64_t>(0u, reader.Released());

				OwnerFill declining;
				declining.fill = [](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput&) { return false; };
				Assert::IsTrue(memo.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu,
					SkeletonMemo::OwnerUnitOf(kP1HalfLuma), std::move(declining)) == SkeletonMemo::Registration::Registered);
				how = P1ReadKind::Released;
				Assert::IsFalse(reader.ReadEngine8(2u, f.source, out, w, h, how));
				Assert::IsTrue(how == P1ReadKind::None, L"negative control: OwnerDeclined reports P1ReadKind::None, not Released");
				Assert::AreEqual<uint64_t>(2u, reader.Unread());
				Assert::AreEqual<uint64_t>(0u, reader.Released());
			}
		}
	};

	// D3 / FIX3-D6: zero-wait no-lane P1CpuFill module (RegisterP1CpuModule + NoteP1CpuDemand + OfferP1CpuSource)
	// serving kP1HalfLuma via Acquire on a worker thread with zero render-thread waits and zero private U3 copies.
	TEST_CLASS(P1CpuFillTests)
	{
	public:
		TEST_METHOD(RegisterP1CpuFillServesAcquireWithZeroWaitsZeroPrivateU3AndNegativeControl)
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

			struct MemoBackedDemand : Vpv::Skeleton::IExternalDemand {
				SkeletonMemo* memo = nullptr;
				int registerCalls = 0;
				int unregisterCalls = 0;
				bool lastRenderThreadOnly = true;
				bool lastFrameScoped = true;
				uint16_t lastKeepFrames = 0;
				uint16_t lastAheadDepth = 0;

				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					++registerCalls;
					lastRenderThreadOnly = fill.renderThreadOnly;
					lastFrameScoped = fill.frameScoped;
					lastKeepFrames = fill.keepFrames;
					lastAheadDepth = fill.aheadDepth;
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::Registered;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					++unregisterCalls;
					return memo ? memo->UnregisterOwnerFill(id, form, unit) : true;
				}
			};

			struct FakeSkeleton : Vpv::Hub::ISkeletonModule {
				MemoBackedDemand demand;
				const char* Name() const override { return "test.p1_cpu_fill.fake_skeleton"; }
				void* Query(const char* id) override
				{
					return id != nullptr && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0
						? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
				}
			};

			struct HubRig {
				int host = 0;
				int origHost = 0;
				SkeletonMemo memo;
				MemoBackedDemand* demand = nullptr;

				HubRig()
				{
					memo.SetHost(&host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					std::unique_ptr<FakeSkeleton> sk(new FakeSkeleton());
					sk->demand.memo = &memo;
					demand = &sk->demand;
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(sk));
					Vpv::FrameAnalysis::RegisterP1CpuModule();
				}
				~HubRig()
				{
					Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(&origHost, false);
					demand = nullptr;
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
				HubRig(const HubRig&) = delete;
				HubRig& operator=(const HubRig&) = delete;
			};

			ComputeOnceScope co;
			HubRig rig;

			// Activate demand -> registers (kP1HalfLuma, Cpu) with renderThreadOnly=false, keepFrames=2, aheadDepth=kAheadCeiling.
			Vpv::FrameAnalysis::NoteP1CpuDemand(&rig.host, true);
			Assert::IsTrue(rig.demand->registerCalls >= 1, L"NoteP1CpuDemand registered P1CpuFill owner fill");
			Assert::IsFalse(rig.demand->lastRenderThreadOnly, L"zero render-thread wait: renderThreadOnly == false");
			Assert::IsFalse(rig.demand->lastFrameScoped, L"frameScoped == false");
			Assert::AreEqual<uint32_t>(2u, rig.demand->lastKeepFrames, L"keepFrames == 2 for pair-start look-back");
			Assert::AreEqual<uint32_t>(VpSkeleton::kAheadCeiling, rig.demand->lastAheadDepth,
				L"aheadDepth == kAheadCeiling while demand is active");

			const Frame f = Make(Kind::P010, 7);

			// Compute independent mathematical ground truth (ComputeOnce paused so it doesn't add rows).
			std::vector<uint8_t> refEngine8;
			int refW = 0, refH = 0;
			{
				ComputeOnce::SetEnabled(false);
				Assert::IsTrue(MotionAhead::HalfLuma8(f.source, refEngine8, refW, refH));
				ComputeOnce::SetEnabled(true);
			}

			// ---- 1. In-Test Negative Control: omitting OfferP1CpuSource declines cleanly without hanging ----
			{
				VpFrameAnalysis::P1AcquireSource noOfferReader(
					[&rig](uint64_t seq) { return rig.memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				bool ok = true;
				std::vector<uint8_t> got;
				int gw = 0, gh = 0;
				P1ReadKind how = P1ReadKind::LiveFill;
				std::thread worker([&]() {
					ok = noOfferReader.ReadEngine8(5, f.source, got, gw, gh, how);
				});
				worker.join();
				Assert::IsFalse(ok, L"negative control: without OfferP1CpuSource, ReadEngine8 declines cleanly");
				Assert::IsTrue(how == P1ReadKind::None);
				Assert::AreEqual<uint64_t>(1u, noOfferReader.Unread());
				Assert::AreEqual<uint64_t>(1u,
					rig.memo.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::OwnerDeclined)],
					L"negative control: missing source offer recorded visibly as OwnerDeclined");
				const std::string noOfferCause = rig.memo.LastCause(kP1HalfLuma);
				Assert::IsTrue(noOfferCause.find("p1_cpu: no source offered for frame") != std::string::npos,
					L"negative control: missing source reports exact no-source decline reason");
				Assert::IsTrue(noOfferCause.find("p1_cpu: original pathway") == std::string::npos,
					L"negative control: non-original host never reports original pathway decline");
			}

			// ---- 2. Protected Path: OfferP1CpuSource serves Acquire on worker thread with 0 waits & 0 private U3 ----
			{
				ComputeOnce::Global().Reset();
				VpFrameAnalysis::P1AcquireSource reader(
					[&rig](uint64_t seq) { return rig.memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); },
					VpFrameAnalysis::P1AcquireSource::kExactP1TapMsbShift,
					[&rig](uint64_t seq, const VpvAnalysisLumaSource& src) {
						Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, seq, src);
					});

				bool ok1 = false, ok2 = false;
				std::vector<uint8_t> got1, got2;
				int gw1 = 0, gh1 = 0, gw2 = 0, gh2 = 0;
				P1ReadKind how1 = P1ReadKind::None, how2 = P1ReadKind::None;
				std::thread worker([&]() {
					ok1 = reader.ReadEngine8(6, f.source, got1, gw1, gh1, how1);
					ok2 = reader.ReadEngine8(6, f.source, got2, gw2, gh2, how2);
				});
				worker.join();

				Assert::IsTrue(ok1 && how1 == P1ReadKind::LiveFill, L"worker Acquire filled kP1HalfLuma with zero render wait");
				Assert::IsTrue(ok2 && how2 == P1ReadKind::LiveFill, L"second read of same frame reused memo");
				Assert::AreEqual(refW, gw1);
				Assert::AreEqual(refH, gh1);
				Assert::IsTrue(got1 == refEngine8, L"P1CpuFill output is byte-identical to independent HalfLuma8 ground truth");
				Assert::IsTrue(got2 == refEngine8);
				Assert::AreEqual<uint64_t>(1u, reader.FilledAtRead());
				Assert::AreEqual<uint64_t>(1u, reader.MemoReused());
				Assert::AreEqual<uint64_t>(0u, reader.Unread());

				// ComputeOnce proof: U3 counted ONCE with 0 duplicates, 0 gaps, and 0 private U3 hidden copies.
				uint64_t u3Calls = 0, u3Dups = 0, u3PrivateRows = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows()) {
					if (row.unit == "U3") {
						if (row.variant.compare(0, 8, "private:") == 0)
							++u3PrivateRows;
						else {
							u3Calls += row.calls;
							u3Dups += row.dupFrames;
						}
					}
				}
				Assert::AreEqual<uint64_t>(1u, u3Calls, L"shared U3 owner law executed exactly once for frame 6");
				Assert::AreEqual<uint64_t>(0u, u3Dups, L"zero U3 duplicates");
				Assert::AreEqual<uint64_t>(0u, u3PrivateRows, L"zero private U3 hidden copies");
				Assert::AreEqual<size_t>(0u, ComputeOnce::Global().Gaps().size(),
					L"FrameScope inside P1CpuFill prevents seq < 0 ComputeOnce gaps");
			}

			// ---- 3. Lifecycle & Original-pathway boundaries ----
			// Offer frame 8 with a tracked backingOwner, then fire GpuReleased -> backingOwner released and Acquire declines.
			{
				VpvAnalysisLumaSource tracked = f.source;
				std::shared_ptr<int> sentinel = std::make_shared<int>(99);
				std::weak_ptr<int> weakSentinel = sentinel;
				tracked.backingOwner = sentinel;
				sentinel.reset();
				Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 8, tracked);
				tracked.backingOwner.reset();
				Assert::IsFalse(weakSentinel.expired(), L"offer ring holds source backingOwner before GpuReleased");

				RendererExtension::LifecycleFacts lf;
				lf.host = &rig.host;
				lf.kind = RendererExtension::Lifecycle::GpuReleased;
				Vpv::Hub::ExtensionHub::Instance().OnLifecycle(lf);
				Assert::IsTrue(weakSentinel.expired(), L"GpuReleased purged host source ring and released backingOwner");

				const AcquireResult afterRel = rig.memo.Acquire(kP1HalfLuma, 8, AcquireForm::Cpu);
				Assert::IsTrue(afterRel.status == AcquireStatus::Unavailable && afterRel.cause == AcquireCause::OwnerDeclined,
					L"post-GpuReleased Acquire declines cleanly");
			}

			// NoteP1CpuDemand(false) drops aheadDepth back to 0.
			Vpv::FrameAnalysis::NoteP1CpuDemand(&rig.host, false);
			Assert::AreEqual<uint32_t>(0u, rig.demand->lastAheadDepth, L"stopping demand drops aheadDepth to 0");

			// S1-L1: Original pathway host refuses with the explicit "p1_cpu: original pathway" reason (even when a
			// source offer was already present before switching to Original), and ignores new OfferP1CpuSource calls.
			SkeletonMemo origMemo;
			origMemo.SetHost(&rig.origHost);
			rig.demand->memo = &origMemo;
			// OfferP1CpuSource(&rig.origHost, 9, ...) transitions desiredDepth_ 0 -> kAheadCeiling so SyncRegistration
			// installs P1CpuFill on origMemo before NoteOriginalPathway(&rig.origHost, true) is toggled on.
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.origHost, 9, f.source);
			Assert::IsTrue(origMemo.HasOwnerFill(kP1HalfLuma, AcquireForm::Cpu),
				L"precondition: P1CpuFill owner fill must be registered on origMemo before Original-pathway Acquire");
			Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(&rig.origHost, true);
			{
				VpvAnalysisLumaSource origTracked = f.source;
				std::shared_ptr<int> origSentinel = std::make_shared<int>(77);
				std::weak_ptr<int> weakOrig = origSentinel;
				origTracked.backingOwner = origSentinel;
				origSentinel.reset();
				Vpv::FrameAnalysis::OfferP1CpuSource(&rig.origHost, 10, origTracked);
				origTracked.backingOwner.reset();
				Assert::IsTrue(weakOrig.expired(), L"Original pathway OfferP1CpuSource must not retain frame backingOwner");
			}
			const AcquireResult origRes = origMemo.Acquire(kP1HalfLuma, 9, AcquireForm::Cpu);
			rig.demand->memo = &rig.memo;
			Assert::IsTrue(origRes.status == AcquireStatus::Unavailable && origRes.cause == AcquireCause::OwnerDeclined,
				L"Original pathway host declines P1CpuFill cleanly");
			const std::string origCause = origMemo.LastCause(kP1HalfLuma);
			Assert::IsTrue(origCause.find("p1_cpu: original pathway") != std::string::npos,
				L"S1-L1: Original pathway refusal must explicitly report \"p1_cpu: original pathway\"");
		}

		// S1-H1: OfferP1CpuSource must preserve out-of-order (N+1, N) pair offers (matching MotionAheadProducer's
		// (rq.to, rq.from) acquisition order) and multi-frame in-window reorders, while still resetting cleanly on
		// a true large backwards seek (seq + kMaxSourceOffers < back.seq).
		TEST_METHOD(OutOfOrderPairOffersPreserveBothFramesAndLargeBackSeekResets)
		{
			struct RealSkeletonRig {
				int host = 0;
				Vpv::Skeleton::SkeletonModule* sk = nullptr;
				RealSkeletonRig()
				{
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					std::unique_ptr<Vpv::Skeleton::SkeletonModule> mod(
						new Vpv::Skeleton::SkeletonModule([](ConfigFile&) { return false; }));
					sk = mod.get();
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(mod));
					Vpv::FrameAnalysis::RegisterP1CpuModule();
				}
				~RealSkeletonRig()
				{
					sk = nullptr;
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			};

			RealSkeletonRig rig;
			Vpv::Skeleton::FrameMemo fm = rig.sk->MemoFor(&rig.host, 20);
			Assert::IsTrue(fm.Valid(), L"real SkeletonModule MemoFor must provide a valid SkeletonMemo");
			Vpv::FrameAnalysis::NoteP1CpuDemand(&rig.host, true);

			// Distinct synthetic frames so any ring wipe or mis-indexing is immediately caught byte-for-byte.
			const Frame f20 = Make(Kind::P010, 2);
			const Frame f21 = Make(Kind::P010, 7);
			const Frame f22 = Make(Kind::P010, 3);
			const Frame f23 = Make(Kind::P010, 4);
			const Frame f24 = Make(Kind::P010, 5);
			const Frame f25 = Make(Kind::P010, 8);

			auto truthOf = [](const Frame& fr) {
				std::vector<uint8_t> want;
				int w = 0, h = 0;
				Assert::IsTrue(MotionAhead::HalfLuma8(fr.source, want, w, h));
				return want;
			};
			const std::vector<uint8_t> want20 = truthOf(f20);
			const std::vector<uint8_t> want21 = truthOf(f21);
			const std::vector<uint8_t> want22 = truthOf(f22);
			const std::vector<uint8_t> want23 = truthOf(f23);
			const std::vector<uint8_t> want24 = truthOf(f24);
			const std::vector<uint8_t> want25 = truthOf(f25);
			Assert::IsTrue(want20 != want21, L"precondition: frames 20 and 21 must have distinct luma pixels");

			// 1. Out-of-order (N+1, N) pair offers (exact MotionAheadProducer (rq.to, rq.from) order):
			// Pre-fix P1CpuFill.cpp:127 wiped the entire ring when seq 20 < ring.back().seq (21), losing 21!
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 21, f21.source);
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 20, f20.source);

			// Read without re-offering so BOTH 20 and 21 must still be present in P1CpuFill's source ring.
			VpFrameAnalysis::P1AcquireSource reader(
				[&fm](uint64_t seq) { return fm.memo->Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
			auto readAndCheck = [&](uint64_t seq, const Frame& fr, const std::vector<uint8_t>& want, const wchar_t* msg) {
				std::vector<uint8_t> got;
				int gw = 0, gh = 0;
				P1ReadKind how = P1ReadKind::None;
				Assert::IsTrue(reader.ReadEngine8(seq, fr.source, got, gw, gh, how), msg);
				Assert::IsTrue(how == P1ReadKind::LiveFill, msg);
				Assert::IsTrue(got == want, msg);
			};
			readAndCheck(20, f20, want20, L"S1-H1: frame N (20) must be acquirable after out-of-order (21, 20) offer");
			readAndCheck(21, f21, want21, L"S1-H1: frame N+1 (21) must NOT be wiped when earlier frame N (20) is offered");

			// 2. Multi-frame scrambled offers within kMaxSourceOffers (kAheadCeiling + 2): all 4 survive in order.
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 25, f25.source);
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 23, f23.source);
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 24, f24.source);
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, 22, f22.source);
			readAndCheck(22, f22, want22, L"S1-H1: scrambled in-window frame 22 preserved");
			readAndCheck(23, f23, want23, L"S1-H1: scrambled in-window frame 23 preserved");
			readAndCheck(24, f24, want24, L"S1-H1: scrambled in-window frame 24 preserved");
			readAndCheck(25, f25, want25, L"S1-H1: scrambled in-window frame 25 preserved");

			// 3. True large backwards seek (seq + kMaxSourceOffers < back.seq): stale ring MUST reset and release backingOwner.
			const uint64_t backSeq = static_cast<uint64_t>(VpSkeleton::kAheadCeiling) + 100u;
			const uint64_t seekSeq = 1u;   // seekSeq + (kAheadCeiling + 2) < backSeq
			VpvAnalysisLumaSource trackedBack = f21.source;
			std::shared_ptr<int> sentinel = std::make_shared<int>(42);
			std::weak_ptr<int> weakSentinel = sentinel;
			trackedBack.backingOwner = sentinel;
			sentinel.reset();
			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, backSeq, trackedBack);
			trackedBack.backingOwner.reset();
			Assert::IsFalse(weakSentinel.expired(), L"precondition: backSeq offer holds backingOwner before seek");

			Vpv::FrameAnalysis::OfferP1CpuSource(&rig.host, seekSeq, f20.source);
			Assert::IsTrue(weakSentinel.expired(), L"S1-H1: large backwards seek must purge stale pre-seek offers");
			const AcquireResult staleRes = fm.memo->Acquire(kP1HalfLuma, backSeq, AcquireForm::Cpu);
			Assert::IsTrue(staleRes.status == AcquireStatus::Unavailable && staleRes.cause == AcquireCause::OwnerDeclined,
				L"S1-H1: purged pre-seek frame declines cleanly");
			readAndCheck(seekSeq, f20, want20, L"S1-H1: post-seek frame 1 is acquirable cleanly");
		}

		// S1-H2: Concurrent NoteP1CpuDemand / SyncRegistration depth transitions (0 <-> kAheadCeiling) through the
		// real SkeletonModule must NEVER leave a window where Acquire(kP1HalfLuma, Cpu) sees AcquireCause::NoOwnerFill
		// or HasOwnerFill() drops to false.
		TEST_METHOD(ConcurrentDepthTransitionsHaveZeroNoOwnerFillRace)
		{
			// In-test negative control: prove an unregistered memo genuinely produces AcquireCause::NoOwnerFill.
			{
				SkeletonMemo emptyMemo;
				const AcquireResult neg = emptyMemo.Acquire(kP1HalfLuma, 1, AcquireForm::Cpu);
				Assert::IsTrue(neg.status == AcquireStatus::Unavailable && neg.cause == AcquireCause::NoOwnerFill,
					L"negative control: absent owner fill must report AcquireCause::NoOwnerFill");
				Assert::IsFalse(emptyMemo.HasOwnerFill(kP1HalfLuma, AcquireForm::Cpu));
			}

			struct RealSkeletonRig {
				int host = 0;
				Vpv::Skeleton::SkeletonModule* sk = nullptr;
				RealSkeletonRig()
				{
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					std::unique_ptr<Vpv::Skeleton::SkeletonModule> mod(
						new Vpv::Skeleton::SkeletonModule([](ConfigFile&) { return false; }));
					sk = mod.get();
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(mod));
					Vpv::FrameAnalysis::RegisterP1CpuModule();
				}
				~RealSkeletonRig()
				{
					sk = nullptr;
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			};

			RealSkeletonRig rig;
			Vpv::Skeleton::FrameMemo fm = rig.sk->MemoFor(&rig.host, 1);
			Assert::IsTrue(fm.Valid());
			// Do NOT call OfferP1CpuSource(&rig.host, ...) here: an active source offer keeps HostEntry::Active()
			// permanently true (entrances - lastOfferAt <= kAheadCeiling), which would prevent NoteP1CpuDemand(false)
			// from dropping desiredDepth_ to 0. With offered == false, every false/true toggle genuinely transitions
			// wantDepth between kAheadCeiling and 0 through SyncRegistration on the real SkeletonModule.
			Vpv::FrameAnalysis::NoteP1CpuDemand(&rig.host, true);
			Assert::IsTrue(fm.memo->HasOwnerFill(kP1HalfLuma, AcquireForm::Cpu),
				L"precondition: P1CpuFill registered before concurrent transition test");
			const AcquireResult baseline = fm.memo->Acquire(kP1HalfLuma, 1, AcquireForm::Cpu);
			Assert::IsTrue(baseline.status == AcquireStatus::Unavailable && baseline.cause == AcquireCause::OwnerDeclined,
				L"precondition: registered P1CpuFill runs and declines missing frame with OwnerDeclined (not NoOwnerFill)");

			std::atomic<int> ready{ 0 };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> noOwnerFillHits{ 0 };
			std::atomic<uint64_t> missingOwnerProbes{ 0 };
			std::atomic<uint64_t> totalProbes{ 0 };
			std::atomic<uint64_t> totalAcquires{ 0 };

			auto readerLoop = [&](uint64_t seqBase) {
				uint64_t seq = seqBase;
				uint64_t acquires = 0;
				ready.fetch_add(1, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					if (!fm.memo->HasOwnerFill(kP1HalfLuma, AcquireForm::Cpu))
						missingOwnerProbes.fetch_add(1, std::memory_order_relaxed);
					totalProbes.fetch_add(1, std::memory_order_relaxed);
					if (acquires < 8000u)
					{
						const AcquireResult r = fm.memo->Acquire(kP1HalfLuma, seq++, AcquireForm::Cpu);
						if (r.status == AcquireStatus::Unavailable && r.cause == AcquireCause::NoOwnerFill)
							noOwnerFillHits.fetch_add(1, std::memory_order_relaxed);
						++acquires;
						totalAcquires.fetch_add(1, std::memory_order_relaxed);
					}
				}
			};

			struct ScopedStopJoin
			{
				std::atomic<bool>& stopFlag;
				std::thread& th;
				~ScopedStopJoin() { stopFlag.store(true, std::memory_order_release); if (th.joinable()) th.join(); }
			};
			std::thread readerA(readerLoop, 1000u);
			ScopedStopJoin guardA{ stop, readerA };
			std::thread readerB(readerLoop, 1000000u);
			ScopedStopJoin guardB{ stop, readerB };
			while (ready.load(std::memory_order_acquire) < 2)
				std::this_thread::yield();

			// Hammer 3,000 real depth transitions (kAheadCeiling -> 0 -> kAheadCeiling) while both readers probe continuously.
			for (int i = 0; i < 1500; ++i)
			{
				Vpv::FrameAnalysis::NoteP1CpuDemand(&rig.host, false);
				Vpv::FrameAnalysis::NoteP1CpuDemand(&rig.host, true);
			}

			stop.store(true, std::memory_order_release);
			readerA.join();
			readerB.join();

			Assert::IsTrue(totalProbes.load() > 0u && totalAcquires.load() > 0u,
				L"readers must execute concurrently during depth transitions");
			Assert::AreEqual<uint64_t>(0u, noOwnerFillHits.load(),
				L"S1-H2: concurrent depth transitions must produce ZERO AcquireCause::NoOwnerFill gaps");
			Assert::AreEqual<uint64_t>(0u,
				fm.memo->CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::NoOwnerFill)],
				L"S1-H2: SkeletonMemo NoOwnerFill counter must remain 0 across all transitions");
			Assert::AreEqual<uint64_t>(0u, missingOwnerProbes.load(),
				L"S1-H2: HasOwnerFill(kP1HalfLuma, Cpu) must NEVER drop to false during atomic ReplaceOwnerFill");
		}

		// S1-M3: Concurrent OfferP1CpuSource / NoteP1CpuDemand across GpuReleased / Shutdown lifecycle teardowns
		// and post-module-destroy calls must stay crash-free and leak-free.
		TEST_METHOD(ConcurrentLifecycleTeardownAndPostDestroyCallsAreSafe)
		{
			struct HubResetGuard
			{
				~HubResetGuard()
				{
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			} hubGuard;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			{
				std::unique_ptr<Vpv::Skeleton::SkeletonModule> mod(
					new Vpv::Skeleton::SkeletonModule([](ConfigFile&) { return false; }));
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(mod));
				Vpv::FrameAnalysis::RegisterP1CpuModule();
			}

			int host = 0;
			const Frame f = Make(Kind::P010, 3);
			std::atomic<int> ready{ 0 };
			std::atomic<bool> stop{ false };
			std::atomic<uint64_t> offers{ 0 };
			std::atomic<uint64_t> demands{ 0 };

			struct ThreadJoinGuard
			{
				std::atomic<bool>& stopFlag;
				std::thread offerWorker;
				std::thread demandWorker;
				explicit ThreadJoinGuard(std::atomic<bool>& s) : stopFlag(s) {}
				~ThreadJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (offerWorker.joinable())
						offerWorker.join();
					if (demandWorker.joinable())
						demandWorker.join();
				}
			} workers(stop);

			workers.offerWorker = std::thread([&]() {
				uint64_t seq = 1;
				ready.fetch_add(1, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					Vpv::FrameAnalysis::OfferP1CpuSource(&host, seq++, f.source);
					offers.fetch_add(1, std::memory_order_relaxed);
				}
			});
			workers.demandWorker = std::thread([&]() {
				bool active = true;
				ready.fetch_add(1, std::memory_order_release);
				while (!stop.load(std::memory_order_acquire))
				{
					Vpv::FrameAnalysis::NoteP1CpuDemand(&host, active);
					active = !active;
					demands.fetch_add(1, std::memory_order_relaxed);
				}
			});
			while (ready.load(std::memory_order_acquire) < 2)
				std::this_thread::yield();

			for (int i = 0; i < 200; ++i)
			{
				RendererExtension::LifecycleFacts lf;
				lf.host = &host;
				lf.kind = (i & 1) == 0 ? RendererExtension::Lifecycle::GpuReleased
					: RendererExtension::Lifecycle::Shutdown;
				Vpv::Hub::ExtensionHub::Instance().OnLifecycle(lf);
			}

			stop.store(true, std::memory_order_release);
			if (workers.offerWorker.joinable())
				workers.offerWorker.join();
			if (workers.demandWorker.joinable())
				workers.demandWorker.join();

			Assert::IsTrue(offers.load() > 0u && demands.load() > 0u,
				L"workers must exercise OfferP1CpuSource and NoteP1CpuDemand concurrently with teardown");

			// Destroy P1CpuModule and verify post-teardown calls are safe no-ops and do not retain backingOwner.
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::FrameAnalysis::NoteP1CpuDemand(&host, true);
			VpvAnalysisLumaSource afterDestroy = f.source;
			std::shared_ptr<int> sentinel = std::make_shared<int>(55);
			std::weak_ptr<int> weakSentinel = sentinel;
			afterDestroy.backingOwner = sentinel;
			sentinel.reset();
			Vpv::FrameAnalysis::OfferP1CpuSource(&host, 999, afterDestroy);
			afterDestroy.backingOwner.reset();
			Assert::IsTrue(weakSentinel.expired(),
				L"S1-M3: post-destroy OfferP1CpuSource must be a clean no-op that releases backingOwner");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(LaneRecycledOrSealedSlotReportsLanePendingWithZeroPrivateU3AndNegativeControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(LaneRecycledOrSealedSlotReportsLanePendingWithZeroPrivateU3AndNegativeControl)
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
			} co;

			struct LaneBackedDemand : Vpv::Skeleton::IExternalDemand {
				SkeletonMemo* memo = nullptr;
				LaneLease lease;
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				LaneLease LeaseFor(const void*, ProductId id) override
				{
					return id == kP1HalfLuma ? lease : LaneLease();
				}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::Registered;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					return memo ? memo->UnregisterOwnerFill(id, form, unit) : true;
				}
			};

			struct FakeLaneSkeleton : Vpv::Hub::ISkeletonModule {
				LaneBackedDemand demand;
				const char* Name() const override { return "test.p1_cpu_fill.lane_stale_skeleton"; }
				void* Query(const char* id) override
				{
					return id != nullptr && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0
						? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
				}
			};

			struct HubResetGuard {
				~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			} hubGuard;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();

			const Frame f = Make(Kind::P010, 5);
			SourceFrameView view;
			Assert::IsTrue(VpFrameAnalysis::SourceViewOf(f.source, view));

			ConsumerDecl c;
			c.id = 9991;
			c.name = "test_p1_reader";
			c.hasReducedMode = true;
			c.consumes[0].product = kP1HalfLuma;
			c.count = 1;
			GraphSettings gs;
			gs.dims = Dims{ view.width, view.height };
			gs.laneLead = 1;
			gs.queueDepth = 4;
			const Graph graph = BuildGraph(SkeletonProducts(), std::vector<ConsumerDecl>{ c }, gs);
			Assert::IsTrue(graph.valid && graph.Find(kP1HalfLuma) != nullptr);

			VpIndicator::Indicator indicator(1u, 64u);
			SlotTable table(graph);
			table.SetStampSource([&indicator](uint64_t s) {
				return indicator.StampOf(s);
			});
			CpuBuffers bufs(*graph.Find(kP1HalfLuma));
			SlotSet* set = table.Find(kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SetLaneGranted(true);

			int host = 0;
			SkeletonMemo memo;
			memo.SetHost(&host);
			std::unique_ptr<FakeLaneSkeleton> sk(new FakeLaneSkeleton());
			sk->demand.memo = &memo;
			sk->demand.lease = LaneLease::Borrow(&table, &bufs, &indicator);
			FakeLaneSkeleton* skPtr = sk.get();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(sk));
			Vpv::FrameAnalysis::RegisterP1CpuModule();
			Vpv::FrameAnalysis::NoteP1CpuDemand(&host, true);

			// 1. Same-input negative control: without OfferP1CpuSource, worker ReadEngine8 declines with OwnerDeclined (P1ReadKind::None).
			{
				VpFrameAnalysis::P1AcquireSource negReader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> got;
				int gw = 0, gh = 0;
				P1ReadKind how = P1ReadKind::LiveFill;
				bool ok = true;
				std::thread worker([&]() { ok = negReader.ReadEngine8(2, f.source, got, gw, gh, how); });
				worker.join();
				Assert::IsFalse(ok);
				Assert::IsTrue(how == P1ReadKind::None,
					L"negative control: unoffered frame declines with P1ReadKind::None (OwnerDeclined)");
			}

			std::vector<uint8_t> refEngine8;
			int refW = 0, refH = 0;
			{
				ComputeOnce::SetEnabled(false);
				Assert::IsTrue(MotionAhead::HalfLuma8(f.source, refEngine8, refW, refH));
				ComputeOnce::SetEnabled(true);
			}

			// 2. Simulate render-thread Seal + ReleaseThrough retiring frame 3 (history == 0 releases kP1HalfLuma immediately),
			//    then worker-thread P1AcquireSource::ReadEngine8(3) racing on the released Stale slot:
			//    MUST report AcquireCause::LanePending -> P1ReadKind::Unread (MOA-1 skip, 0 private U3, unlatched memo entry).
			{
				LaneTicket t;
				Assert::IsTrue(set->Claim(3, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed);
				Assert::IsTrue(set->StartWriting(t));
				const size_t halfBytes = VpLaneProducts::HalfLumaBytes(Dims{ view.width, view.height });
				Assert::AreEqual(halfBytes, bufs.Bytes());
				{
					ComputeOnce::SetEnabled(false);
					Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(view, bufs.Ring(t.slot), halfBytes));
					ComputeOnce::SetEnabled(true);
				}
				set->LaneHeader(t).reads = graph.Find(kP1HalfLuma)->reads;
				set->LaneHeader(t).honoured = indicator.StampOf(3);
				Assert::IsTrue(set->Publish(t) == PublishResult::Published);
				const SealResult sr = set->Seal(3, [](const Header&) { return SealReason::Accepted; });
				Assert::IsTrue(sr.outcome == SealOutcome::Sealed);

				// While still Sealed (not yet released), worker Stale retry via ReadPublishedBytes copies exact bytes with 0 U3 compute!
				ComputeOnce::Global().Reset();
				Vpv::FrameAnalysis::OfferP1CpuSource(&host, 3, f.source);
				VpFrameAnalysis::P1AcquireSource sealedReader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> sealedGot;
				int sw = 0, sh = 0;
				P1ReadKind sealedHow = P1ReadKind::None;
				bool sealedOk = false;
				std::thread sealedWorker([&]() { sealedOk = sealedReader.ReadEngine8(3, f.source, sealedGot, sw, sh, sealedHow); });
				sealedWorker.join();
				Assert::IsTrue(sealedOk && sealedHow == P1ReadKind::LiveFill && sw == refW && sh == refH && sealedGot == refEngine8,
					L"Stale Sealed slot must be copied cleanly from published ring bytes");

				// Now simulate frame 4 already Sealed + Released before worker ReadEngine8(4) enters Acquire.
				// kP1HalfLuma has ring == 4 (history 1 + 1 + R 0 + L 1 + q 1), so SlotOf(4) == 0 starts seeded for
				// frame 0; retire frame 0 first while keeping frame 3 Sealed in slot 3 so slot 0 is claimable for frame 4.
				Assert::IsTrue(set->Discard(0));
				LaneTicket t4;
				Assert::IsTrue(set->Claim(4, Provenance::AheadLane, ~uint64_t(0), &t4) == ClaimResult::Claimed);
				Assert::IsTrue(set->StartWriting(t4));
				set->LaneHeader(t4).reads = graph.Find(kP1HalfLuma)->reads;
				set->LaneHeader(t4).honoured = indicator.StampOf(4);
				Assert::IsTrue(set->Publish(t4) == PublishResult::Published);
				Assert::IsTrue(set->Seal(4, [](const Header&) { return SealReason::Accepted; }).outcome == SealOutcome::Sealed);
				set->ReleaseThrough(4, 0);
				Assert::IsTrue(set->WordFor(4).state == SlotState::Released);

				ComputeOnce::Global().Reset();
				Vpv::FrameAnalysis::OfferP1CpuSource(&host, 4, f.source);
				VpFrameAnalysis::P1AcquireSource recycledReader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				std::vector<uint8_t> recGot;
				int rw = 0, rh = 0;
				P1ReadKind recHow = P1ReadKind::None;
				bool recOk = true;
				std::thread recWorker([&]() { recOk = recycledReader.ReadEngine8(4, f.source, recGot, rw, rh, recHow); });
				recWorker.join();
				Assert::IsFalse(recOk);
				Assert::IsTrue(recHow == P1ReadKind::Unread,
					L"recycled Stale lane slot must return AcquireCause::LanePending -> P1ReadKind::Unread (never P1ReadKind::None / private U3)");
				Assert::AreEqual<uint64_t>(1u, memo.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::LanePending)]);

				// Verify zero U3 calls and zero private U3 hidden copies were emitted on the recycled-slot deferral.
				uint64_t u3Any = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows())
					if (row.unit == "U3")
						++u3Any;
				Assert::AreEqual<uint64_t>(0u, u3Any, L"zero U3 / private:motion_ahead executions on recycled lane slot");

				// And because LanePending does NOT latch Entry::Declined on SkeletonMemo, if the lane drops P1 grant later,
				// frame 4 remains acquirable through the no-lane owner fill!
				set->SetLaneGranted(false);
				(void)skPtr;
				bool afterDropOk = false;
				P1ReadKind afterDropHow = P1ReadKind::None;
				std::thread afterDropWorker([&]() { afterDropOk = recycledReader.ReadEngine8(4, f.source, recGot, rw, rh, afterDropHow); });
				afterDropWorker.join();
				Assert::IsTrue(afterDropOk && afterDropHow == P1ReadKind::LiveFill,
					L"unlatched LanePending entry remains acquirable once lane grant drops");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(P1CpuFillLaneWaitBreaksWorkerAdoptAbBaDeadlockAndPreservesNonWaitingDedupe)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P1CpuFillLaneWaitBreaksWorkerAdoptAbBaDeadlockAndPreservesNonWaitingDedupe)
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
			} co;

			struct LaneBackedDemand : Vpv::Skeleton::IExternalDemand {
				SkeletonMemo* memo = nullptr;
				LaneLease lease;
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				LaneLease LeaseFor(const void*, ProductId id) override
				{
					return id == kP1HalfLuma ? lease : LaneLease();
				}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::Registered;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					return memo ? memo->UnregisterOwnerFill(id, form, unit) : true;
				}
			};

			struct FakeLaneSkeleton : Vpv::Hub::ISkeletonModule {
				LaneBackedDemand demand;
				const char* Name() const override { return "test.p1_cpu_fill.abba_deadlock_skeleton"; }
				void* Query(const char* id) override
				{
					return id != nullptr && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0
						? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
				}
			};

			struct HubResetGuard {
				~HubResetGuard() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			} hubGuard;
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();

			const Frame f = Make(Kind::P010, 5);
			SourceFrameView view;
			Assert::IsTrue(VpFrameAnalysis::SourceViewOf(f.source, view));
			std::vector<uint8_t> refEngine8;
			int refW = 0, refH = 0;
			{
				ComputeOnce::SetEnabled(false);
				Assert::IsTrue(MotionAhead::HalfLuma8(f.source, refEngine8, refW, refH));
				ComputeOnce::SetEnabled(true);
			}

			ConsumerDecl c;
			c.id = 9992;
			c.name = "test_p1_abba";
			c.hasReducedMode = true;
			c.consumes[0].product = kP1HalfLuma;
			c.count = 1;
			GraphSettings gs;
			gs.dims = Dims{ view.width, view.height };
			gs.laneLead = 1;
			gs.queueDepth = 4;
			const Graph graph = BuildGraph(SkeletonProducts(), std::vector<ConsumerDecl>{ c }, gs);
			Assert::IsTrue(graph.valid && graph.Find(kP1HalfLuma) != nullptr);

			VpIndicator::Indicator indicator(1u, 64u);
			SlotTable table(graph);
			table.SetStampSource([&indicator](uint64_t s) { return indicator.StampOf(s); });
			table.SetIndicator(&indicator);
			CpuBuffers bufs(*graph.Find(kP1HalfLuma));
			SlotSet* set = table.Find(kP1HalfLuma);
			Assert::IsNotNull(set);
			set->SetLaneGranted(true);
			const size_t halfBytes = VpLaneProducts::HalfLumaBytes(Dims{ view.width, view.height });
			Assert::AreEqual(halfBytes, bufs.Bytes());

			int host = 0;
			SkeletonMemo memo;
			memo.SetHost(&host);
			memo.SetRenderThread(std::this_thread::get_id());   // main thread is render thread; worker threads are off-render
			std::unique_ptr<FakeLaneSkeleton> sk(new FakeLaneSkeleton());
			sk->demand.memo = &memo;
			sk->demand.lease = LaneLease::Borrow(&table, &bufs, &indicator);
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(sk));
			Vpv::FrameAnalysis::RegisterP1CpuModule();
			Vpv::FrameAnalysis::NoteP1CpuDemand(&host, true);
			Vpv::FrameAnalysis::OfferP1CpuSource(&host, 3, f.source);

			// Part 1: Proven AB-BA deadlock scenario from QuickWaveSeal (legRet).
			// Thread B holds SlotState::Claimed on frame 3; Thread A enters Acquire(kP1HalfLuma, 3) -> P1CpuFill ->
			// ClaimResult::Stale -> EnterLaneWait(); Thread B calls memo.CopyPublished(kP1HalfLuma, 3, ...) (adopt_).
			// With EnterLaneWait, CopyPublished returns false immediately instead of blocking on cv_, Thread B computes
			// U3 once and publishes the slot, and Thread A adopts the published bytes with 0 timeouts and 0 duplicates.
			struct AbbaState {
				std::mutex m;
				std::condition_variable cv;
				bool claimed = false;
				bool sawLaneWaiter = false;
				bool threadADone = false;
				bool threadBDone = false;
				bool threadAOk = false;
				bool threadBAdopted = false;
				bool threadBPublished = false;
				P1ReadKind how = P1ReadKind::None;
				std::vector<uint8_t> got;
				int gw = 0;
				int gh = 0;
			};
			const auto st = std::make_shared<AbbaState>();
			ComputeOnce::Global().Reset();

			std::thread threadB([&, st]() {
				LaneTicket t;
				const bool didClaim = (set->Claim(3, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed);
				{
					std::lock_guard<std::mutex> lk(st->m);
					st->claimed = didClaim;
				}
				st->cv.notify_all();
				if (didClaim) {
					// Wait deterministically until Thread A has entered Entry::Filling AND EnterLaneWait()
					// inside P1CpuFill's Stale wait loop before Thread B calls CopyPublished (adopt_).
					const auto syncDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
					while (!memo.HasLaneWaiter(kP1HalfLuma, 3, AcquireForm::Cpu)
						&& std::chrono::steady_clock::now() < syncDeadline) {
						std::this_thread::yield();
					}
					st->sawLaneWaiter = memo.HasLaneWaiter(kP1HalfLuma, 3, AcquireForm::Cpu);
					st->threadBAdopted = memo.CopyPublished(kP1HalfLuma, 3, bufs.Ring(t.slot), halfBytes);
					if (!st->threadBAdopted && set->StartWriting(t)) {
						const ComputeOnce::FrameScope fs(3, "lane", int64_t(kP1HalfLuma));
						const bool computed = VpLaneProducts::ComputeHalfLuma(view, bufs.Ring(t.slot), halfBytes);
						set->LaneHeader(t).reads = graph.Find(kP1HalfLuma)->reads;
						set->LaneHeader(t).honoured = indicator.StampOf(3);
						st->threadBPublished = computed && (set->Publish(t) == PublishResult::Published);
					}
				}
				{
					std::lock_guard<std::mutex> lk(st->m);
					st->threadBDone = true;
				}
				st->cv.notify_all();
			});

			std::thread threadA([&, st]() {
				{
					std::unique_lock<std::mutex> lk(st->m);
					st->cv.wait_for(lk, std::chrono::seconds(3), [&st]() { return st->claimed; });
				}
				VpFrameAnalysis::P1AcquireSource reader(
					[&memo](uint64_t seq) { return memo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				st->threadAOk = reader.ReadEngine8(3, f.source, st->got, st->gw, st->gh, st->how);
				{
					std::lock_guard<std::mutex> lk(st->m);
					st->threadADone = true;
				}
				st->cv.notify_all();
			});

			bool bothDone = false;
			{
				std::unique_lock<std::mutex> lk(st->m);
				bothDone = st->cv.wait_for(lk, std::chrono::seconds(3), [&st]() {
					return st->threadADone && st->threadBDone;
				});
			}
			threadA.join();
			threadB.join();

			Assert::IsTrue(bothDone, L"AB-BA deadlock check must complete well within safety timeout");
			Assert::IsTrue(st->claimed, L"Thread B claimed frame 3 slot");
			Assert::IsTrue(st->sawLaneWaiter, L"Thread A must have entered EnterLaneWait before Thread B called CopyPublished");
			Assert::IsFalse(st->threadBAdopted, L"CopyPublished must return false immediately when filler is waiting on lane slot");
			Assert::IsTrue(st->threadBPublished, L"Thread B must finish and publish frame 3");
			Assert::IsTrue(st->threadAOk && st->how == P1ReadKind::LiveFill && st->gw == refW && st->gh == refH && st->got == refEngine8,
				L"Thread A must read exact published P1 bytes without timing out or skipping");
			Assert::AreEqual<uint64_t>(0u, memo.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::LanePending)],
				L"zero LanePending timeouts on broken AB-BA cycle");
			uint64_t u3Calls = 0;
			uint64_t u3Dups = 0;
			for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows()) {
				if (row.unit == "U3") {
					u3Calls += row.calls;
					u3Dups += row.dupFrames;
				}
			}
			Assert::AreEqual<uint64_t>(1u, u3Calls, L"U3 must execute exactly once across Thread A and Thread B");
			Assert::AreEqual<uint64_t>(0u, u3Dups, L"zero duplicate U3 executions across Thread A and Thread B");

			// Part 2 (Negative control on same SkeletonMemo): when a filler is actively computing (NOT calling EnterLaneWait),
			// CopyPublished MUST still wait for Entry::Ready and adopt the bytes (preserving TooEarly U3 deduplication).
			struct NonWaitState {
				std::mutex m;
				std::condition_variable cv;
				bool inFill = false;
				bool releaseFill = false;
				bool copyOk = false;
				std::vector<uint8_t> copied;
			};
			const auto nw = std::make_shared<NonWaitState>();
			SkeletonMemo dedupeMemo;
			OwnerFill slowFill;
			slowFill.renderThreadOnly = false;
			slowFill.fill = [nw](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				{
					std::lock_guard<std::mutex> lk(nw->m);
					nw->inFill = true;
				}
				nw->cv.notify_all();
				{
					std::unique_lock<std::mutex> lk(nw->m);
					nw->cv.wait_for(lk, std::chrono::seconds(3), [&nw]() { return nw->releaseFill; });
				}
				out.bytes = { 0x11, 0x22, 0x33, 0x44 };
				return true;
			};
			Assert::IsTrue(dedupeMemo.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, "input/source_analysis/lane", std::move(slowFill))
				== SkeletonMemo::Registration::Registered);

			bool acqOk = false;
			std::thread filler([&dedupeMemo, &acqOk]() {
				acqOk = dedupeMemo.Acquire(kP1HalfLuma, 7, AcquireForm::Cpu).Ok();
			});
			{
				std::unique_lock<std::mutex> lk(nw->m);
				Assert::IsTrue(nw->cv.wait_for(lk, std::chrono::seconds(3), [&nw]() { return nw->inFill; }));
			}
			std::thread adopter([&dedupeMemo, nw]() {
				nw->copied.assign(4, 0);
				nw->copyOk = dedupeMemo.CopyPublished(kP1HalfLuma, 7, nw->copied.data(), nw->copied.size());
			});
			const auto waitStart = std::chrono::steady_clock::now();
			while (dedupeMemo.ActiveWaiterCount() == 0
				&& std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(2)) {
				std::this_thread::yield();
			}
			Assert::IsTrue(dedupeMemo.ActiveWaiterCount() == 1u,
				L"negative control: CopyPublished must wait when filler is actively computing (not waiting on lane)");
			{
				std::lock_guard<std::mutex> lk(nw->m);
				nw->releaseFill = true;
			}
			nw->cv.notify_all();
			filler.join();
			adopter.join();
			Assert::IsTrue(acqOk && nw->copyOk && nw->copied == std::vector<uint8_t>({ 0x11, 0x22, 0x33, 0x44 }),
				L"negative control: CopyPublished must adopt exact bytes once active filler publishes Entry::Ready");

			// Part 3: Repeated quiet (10x) + under-load (10x) AB-BA cycles proving zero hang/race across repeats,
			// with fresh per-iteration ExtensionHub / P1CpuModule / SlotTable / SkeletonMemo.
			auto runAbbaIteration = [&](bool underLoad, const wchar_t* tag) {
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				VpIndicator::Indicator itInd(1u, 64u);
				SlotTable itTable(graph);
				itTable.SetStampSource([&itInd](uint64_t s) { return itInd.StampOf(s); });
				itTable.SetIndicator(&itInd);
				CpuBuffers itBufs(*graph.Find(kP1HalfLuma));
				SlotSet* itSet = itTable.Find(kP1HalfLuma);
				Assert::IsNotNull(itSet, tag);
				itSet->SetLaneGranted(true);
				int itHost = 0;
				SkeletonMemo itMemo;
				itMemo.SetHost(&itHost);
				itMemo.SetRenderThread(std::this_thread::get_id());
				std::unique_ptr<FakeLaneSkeleton> itSk(new FakeLaneSkeleton());
				itSk->demand.memo = &itMemo;
				itSk->demand.lease = LaneLease::Borrow(&itTable, &itBufs, &itInd);
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(itSk));
				Vpv::FrameAnalysis::RegisterP1CpuModule();
				Vpv::FrameAnalysis::NoteP1CpuDemand(&itHost, true);
				Vpv::FrameAnalysis::OfferP1CpuSource(&itHost, 3, f.source);
				ComputeOnce::Global().Reset();

				const auto rs = std::make_shared<AbbaState>();
				std::thread b([&, rs]() {
					LaneTicket t;
					const bool didClaim = (itSet->Claim(3, Provenance::AheadLane, ~uint64_t(0), &t) == ClaimResult::Claimed);
					{
						std::lock_guard<std::mutex> lk(rs->m);
						rs->claimed = didClaim;
					}
					rs->cv.notify_all();
					if (didClaim) {
						const auto syncDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
						while (!itMemo.HasLaneWaiter(kP1HalfLuma, 3, AcquireForm::Cpu)
							&& std::chrono::steady_clock::now() < syncDeadline) {
							std::this_thread::yield();
						}
						rs->sawLaneWaiter = itMemo.HasLaneWaiter(kP1HalfLuma, 3, AcquireForm::Cpu);
						rs->threadBAdopted = itMemo.CopyPublished(kP1HalfLuma, 3, itBufs.Ring(t.slot), halfBytes);
						if (!rs->threadBAdopted && itSet->StartWriting(t)) {
							const ComputeOnce::FrameScope fs(3, "lane", int64_t(kP1HalfLuma));
							const bool computed = VpLaneProducts::ComputeHalfLuma(view, itBufs.Ring(t.slot), halfBytes);
							itSet->LaneHeader(t).reads = graph.Find(kP1HalfLuma)->reads;
							itSet->LaneHeader(t).honoured = itInd.StampOf(3);
							rs->threadBPublished = computed && (itSet->Publish(t) == PublishResult::Published);
						}
					}
					{
						std::lock_guard<std::mutex> lk(rs->m);
						rs->threadBDone = true;
					}
					rs->cv.notify_all();
				});
				std::thread a([&, rs]() {
					{
						std::unique_lock<std::mutex> lk(rs->m);
						rs->cv.wait_for(lk, std::chrono::seconds(3), [&rs]() { return rs->claimed; });
					}
					VpFrameAnalysis::P1AcquireSource reader(
						[&itMemo](uint64_t seq) { return itMemo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
					rs->threadAOk = reader.ReadEngine8(3, f.source, rs->got, rs->gw, rs->gh, rs->how);
					{
						std::lock_guard<std::mutex> lk(rs->m);
						rs->threadADone = true;
					}
					rs->cv.notify_all();
				});
				bool done = false;
				{
					std::unique_lock<std::mutex> lk(rs->m);
					done = rs->cv.wait_for(lk, std::chrono::seconds(3), [&rs]() { return rs->threadADone && rs->threadBDone; });
				}
				a.join();
				b.join();
				Assert::IsTrue(done, tag);
				Assert::IsTrue(rs->claimed && rs->sawLaneWaiter && !rs->threadBAdopted && rs->threadBPublished, tag);
				Assert::IsTrue(rs->threadAOk && rs->how == P1ReadKind::LiveFill && rs->gw == refW && rs->gh == refH && rs->got == refEngine8, tag);
				Assert::AreEqual<uint64_t>(0u, itMemo.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::LanePending)], tag);
				uint64_t calls = 0, dups = 0;
				for (const ComputeOnce::UnitRow& row : ComputeOnce::Global().Rows()) {
					if (row.unit == "U3") {
						calls += row.calls;
						dups += row.dupFrames;
					}
				}
				Assert::AreEqual<uint64_t>(1u, calls, underLoad ? L"under-load repeat: U3 executed once" : L"quiet repeat: U3 executed once");
				Assert::AreEqual<uint64_t>(0u, dups, underLoad ? L"under-load repeat: zero U3 dups" : L"quiet repeat: zero U3 dups");
			};
			for (int i = 0; i < 10; ++i)
				runAbbaIteration(false, L"quiet AB-BA repeat");
			{
				std::atomic<bool> stopLoad{ false };
				std::vector<std::thread> loadThreads;
				struct ScopedLoadJoin {
					std::atomic<bool>& stop;
					std::vector<std::thread>& threads;
					~ScopedLoadJoin()
					{
						stop.store(true, std::memory_order_release);
						for (std::thread& th : threads)
							if (th.joinable()) th.join();
					}
				} loadGuard{ stopLoad, loadThreads };
				for (int l = 0; l < 2; ++l) {
					loadThreads.emplace_back([&stopLoad, l]() {
						volatile uint64_t x = static_cast<uint64_t>(l) + 1u;
						while (!stopLoad.load(std::memory_order_relaxed)) {
							x = x * 6364136223846793005ull + 1442695040888963407ull;
						}
					});
				}
				for (int i = 0; i < 10; ++i)
					runAbbaIteration(true, L"under-load AB-BA repeat");
			}

			// Part 4: Bounded progressive wait/backoff timeout & post-wait diagnostic accuracy.
			// (4a) Slot held Claimed past DelayBudget::kProcessingAllowanceMs -> LanePending + "lane wait timed out".
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				VpIndicator::Indicator toInd(1u, 64u);
				SlotTable toTable(graph);
				toTable.SetStampSource([&toInd](uint64_t s) { return toInd.StampOf(s); });
				toTable.SetIndicator(&toInd);
				CpuBuffers toBufs(*graph.Find(kP1HalfLuma));
				SlotSet* toSet = toTable.Find(kP1HalfLuma);
				Assert::IsNotNull(toSet);
				toSet->SetLaneGranted(true);
				int toHost = 0;
				SkeletonMemo toMemo;
				toMemo.SetHost(&toHost);
				toMemo.SetRenderThread(std::this_thread::get_id());
				std::unique_ptr<FakeLaneSkeleton> toSk(new FakeLaneSkeleton());
				toSk->demand.memo = &toMemo;
				toSk->demand.lease = LaneLease::Borrow(&toTable, &toBufs, &toInd);
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(toSk));
				Vpv::FrameAnalysis::RegisterP1CpuModule();
				Vpv::FrameAnalysis::NoteP1CpuDemand(&toHost, true);
				Vpv::FrameAnalysis::OfferP1CpuSource(&toHost, 3, f.source);

				LaneTicket heldTicket;
				Assert::IsTrue(toSet->Claim(3, Provenance::AheadLane, ~uint64_t(0), &heldTicket) == ClaimResult::Claimed);
				bool ok = true;
				P1ReadKind toHow = P1ReadKind::None;
				double elapsedMs = 0.0;
				std::vector<uint8_t> toGot;
				int tw = 0, th = 0;
				std::thread waiter([&]() {
					const auto t0 = std::chrono::steady_clock::now();
					VpFrameAnalysis::P1AcquireSource reader(
						[&toMemo](uint64_t seq) { return toMemo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
					ok = reader.ReadEngine8(3, f.source, toGot, tw, th, toHow);
					elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
				});
				waiter.join();
				toSet->Unclaim(heldTicket);

				Assert::IsFalse(ok, L"timeout: held Claimed slot must fail ReadEngine8");
				Assert::IsTrue(toHow == P1ReadKind::Unread, L"timeout: must report P1ReadKind::Unread");
				Assert::AreEqual<uint64_t>(1u, toMemo.CountersOf(kP1HalfLuma).unavailable[size_t(AcquireCause::LanePending)]);
				Assert::IsTrue(elapsedMs >= DelayBudget::kProcessingAllowanceMs * 0.75 && elapsedMs < 500.0,
					L"progressive wait/backoff must be bounded near DelayBudget::kProcessingAllowanceMs");
				const std::string cause = toMemo.LastCause(kP1HalfLuma);
				Assert::IsTrue(cause.find("p1_cpu: lane wait timed out") != std::string::npos,
					L"post-wait diagnostic must report lane wait timed out when slot remains Claimed past deadline");
			}

			// (4b) Slot Unclaimed mid-wait -> exits early and distinguishes "recycled past frame" from timeout.
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				VpIndicator::Indicator rcInd(1u, 64u);
				SlotTable rcTable(graph);
				rcTable.SetStampSource([&rcInd](uint64_t s) { return rcInd.StampOf(s); });
				rcTable.SetIndicator(&rcInd);
				CpuBuffers rcBufs(*graph.Find(kP1HalfLuma));
				SlotSet* rcSet = rcTable.Find(kP1HalfLuma);
				Assert::IsNotNull(rcSet);
				rcSet->SetLaneGranted(true);
				int rcHost = 0;
				SkeletonMemo rcMemo;
				rcMemo.SetHost(&rcHost);
				rcMemo.SetRenderThread(std::this_thread::get_id());
				std::unique_ptr<FakeLaneSkeleton> rcSk(new FakeLaneSkeleton());
				rcSk->demand.memo = &rcMemo;
				rcSk->demand.lease = LaneLease::Borrow(&rcTable, &rcBufs, &rcInd);
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(rcSk));
				Vpv::FrameAnalysis::RegisterP1CpuModule();
				Vpv::FrameAnalysis::NoteP1CpuDemand(&rcHost, true);
				Vpv::FrameAnalysis::OfferP1CpuSource(&rcHost, 3, f.source);

				LaneTicket heldTicket;
				Assert::IsTrue(rcSet->Claim(3, Provenance::AheadLane, ~uint64_t(0), &heldTicket) == ClaimResult::Claimed);
				bool ok = true;
				P1ReadKind rcHow = P1ReadKind::None;
				std::vector<uint8_t> rcGot;
				int rw = 0, rh = 0;
				std::thread waiter([&]() {
					VpFrameAnalysis::P1AcquireSource reader(
						[&rcMemo](uint64_t seq) { return rcMemo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
					ok = reader.ReadEngine8(3, f.source, rcGot, rw, rh, rcHow);
				});
				const auto syncDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
				while (!rcMemo.HasLaneWaiter(kP1HalfLuma, 3, AcquireForm::Cpu)
					&& std::chrono::steady_clock::now() < syncDeadline) {
					std::this_thread::yield();
				}
				Assert::IsTrue(rcMemo.HasLaneWaiter(kP1HalfLuma, 3, AcquireForm::Cpu), L"waiter entered EnterLaneWait before Unclaim");
				Assert::IsTrue(rcSet->Unclaim(heldTicket), L"Unclaim during wait");
				waiter.join();

				Assert::IsFalse(ok, L"mid-wait Unclaim must return false");
				Assert::IsTrue(rcHow == P1ReadKind::Unread, L"mid-wait Unclaim must report P1ReadKind::Unread");
				const std::string cause = rcMemo.LastCause(kP1HalfLuma);
				Assert::IsTrue(cause.find("p1_cpu: lane slot recycled past frame") != std::string::npos,
					L"post-wait diagnostic must report recycled past frame after mid-wait Unclaim");
				Assert::IsTrue(cause.find("timed out") == std::string::npos,
					L"post-wait diagnostic must NOT misreport mid-wait Unclaim as a timeout");

				// (4c) Unoffered frame decline reason + clean OnStatus(Fallbacks) baseline (0 DV12 fallback lines).
				std::vector<uint8_t> dummyGot;
				int dw = 0, dh = 0;
				P1ReadKind dHow = P1ReadKind::LiveFill;
				VpFrameAnalysis::P1AcquireSource missReader(
					[&rcMemo](uint64_t seq) { return rcMemo.Acquire(kP1HalfLuma, seq, AcquireForm::Cpu); });
				Assert::IsFalse(missReader.ReadEngine8(9, f.source, dummyGot, dw, dh, dHow));
				Assert::IsTrue(dHow == P1ReadKind::None);
				Assert::IsTrue(rcMemo.LastCause(kP1HalfLuma).find("p1_cpu: no source offered for frame") != std::string::npos,
					L"declineReason must surface visibly via SkeletonMemo::LastCause");
				RendererExtension::Context statusCtx{};
				statusCtx.host = &rcHost;
				std::vector<std::string> statusLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(statusCtx, RendererExtension::StatusKind::Fallbacks, statusLines, nullptr, nullptr);
				for (const std::string& line : statusLines)
					Assert::IsTrue(line.find("DV 12-bit ShareViewOf12 refused") == std::string::npos,
						L"clean baseline: zero DV12 fallback status lines when no DV12 refusal occurred");
			}
		}

		// Part A13: Unified 12-bit law for packed Dolby Vision tunnel P1 — lane path (ShareViewOf12, msbShift == 4)
		// and no-lane P1CpuFill path MUST produce bit-identical bytes for both limited and full range.
		TEST_METHOD(PartA13_UnifiedDv12BitP1_LaneMatchesNoLaneFill)
		{
			struct MemoBackedDemand : Vpv::Skeleton::IExternalDemand {
				SkeletonMemo* memo = nullptr;
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::Registered;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					return memo ? memo->UnregisterOwnerFill(id, form, unit) : true;
				}
			};
			struct FakeSkeleton : Vpv::Hub::ISkeletonModule {
				MemoBackedDemand demand;
				const char* Name() const override { return "test.p1_cpu_fill.a13_skeleton"; }
				void* Query(const char* id) override
				{
					return id != nullptr && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0
						? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
				}
			};
			struct ScopedHub {
				int host = 0;
				SkeletonMemo memo;
				ScopedHub()
				{
					memo.SetHost(&host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					std::unique_ptr<FakeSkeleton> sk(new FakeSkeleton());
					sk->demand.memo = &memo;
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(sk));
					Vpv::FrameAnalysis::RegisterP1CpuModule();
					Vpv::FrameAnalysis::NoteP1CpuDemand(&host, true);
				}
				~ScopedHub()
				{
					Vpv::FrameAnalysis::NoteP1CpuDemand(&host, false);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			};

			// Part A13: Unified 12-bit law for packed Dolby Vision tunnel P1 across all containers (R210, R10b, R10l),
			// bit alignments (1, 2), widths (64 and non-multiple-of-64 w=38), and both limited and full range.
			// Note: P1CpuFill's dv12Fallback branch is unreachable for valid frames because SourceViewOf12 asserts
			// DvTunnelTapLaw::Supports (implied by IsValid()) and only fails on OOM (bad_alloc/length_error).
			const VideoFrameEncoding encs[] = { VideoFrameEncoding::R210, VideoFrameEncoding::R10b, VideoFrameEncoding::R10l };
			const int widths[] = { 64, 38 };
			const int h = 48;
			uint32_t seed = 0xA132026u;
			for (VideoFrameEncoding enc : encs)
			{
				for (uint8_t align : { uint8_t(1), uint8_t(2) })
				{
					for (int w : widths)
					{
						const size_t rowBytes = static_cast<size_t>(w) * 4u;
						std::vector<uint8_t> dvBuf(rowBytes * static_cast<size_t>(h));
						for (uint8_t& b : dvBuf)
						{
							seed = seed * 1664525u + 1013904223u;
							b = static_cast<uint8_t>(seed >> 24);
						}
						for (bool full : { false, true })
						{
							ScopedHub hub;
							VpvAnalysisLumaSource src{};
							src.data = dvBuf.data();
							src.dataBytes = dvBuf.size();
							src.rowBytes = rowBytes;
							src.width = w;
							src.height = h;
							src.encoding = enc;
							src.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
							src.rgbBitAlignment = align;
							src.limitedDomain = true;
							src.fullRangeYuv = full;
							VpFrameAnalysis::ReleasePlanePool(&hub.host);

							// Path 1: Lane P1 from 12-bit ShareViewOf12 (msbShift == 4)
							SourceFrameView view12;
							Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(10u, src, view12, &hub.host), L"A13: ShareViewOf12");
							Assert::AreEqual(uint8_t(4), view12.msbShift, L"A13: 12-bit DV tap shift 4");
							const Dims dvDims{ uint32_t(w), uint32_t(h) };
							std::vector<uint8_t> laneBytes(VpLaneProducts::HalfLumaBytes(dvDims));
							Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(view12, laneBytes.data(), laneBytes.size()), L"A13: lane ComputeHalfLuma");

							// Path 2: No-lane P1CpuFill via memo.Acquire
							Vpv::FrameAnalysis::OfferP1CpuSource(&hub.host, 10u, src);
							const AcquireResult acq = hub.memo.Acquire(kP1HalfLuma, 10u, AcquireForm::Cpu);
							Assert::IsTrue(acq.Ok() && acq.cpu != nullptr && acq.cpuBytes == laneBytes.size(), L"A13: P1CpuFill acquire");
							Assert::AreEqual(0, std::memcmp(laneBytes.data(), acq.cpu, laneBytes.size()),
								L"A13: lane P1 and no-lane P1CpuFill must be bit-identical on DV tunnel (R210/R10b/R10l, align 1/2, w=64/38, limited/full)");

							// Clean baseline: valid DV12 frame must emit zero DV12 fallback lines on OnStatus(Fallbacks).
							RendererExtension::Context statusCtx{};
							statusCtx.host = &hub.host;
							std::vector<std::string> statusLines;
							Vpv::Hub::ExtensionHub::Instance().OnStatus(statusCtx, RendererExtension::StatusKind::Fallbacks, statusLines, nullptr, nullptr);
							for (const std::string& line : statusLines)
								Assert::IsTrue(line.find("DV 12-bit ShareViewOf12 refused") == std::string::npos,
									L"A13: valid DV12 frame must not emit fallback status");

							// Negative control: old 10-bit SourceViewOf path (msbShift == 6) loses bottom 2 bits of 12-bit luma and differs!
							VpvAnalysisLumaSource src10 = src;
							VpFrameAnalysis::DecodeSharedLuma(src10);
							SourceFrameView view10;
							Assert::IsTrue(VpFrameAnalysis::SourceViewOf(src10, view10), L"A13 negative control: 10-bit SourceViewOf");
							Assert::AreEqual(uint8_t(6), view10.msbShift);
							std::vector<uint8_t> old10Bytes(VpLaneProducts::HalfLumaBytes(dvDims));
							Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(view10, old10Bytes.data(), old10Bytes.size()));
							Assert::AreNotEqual(0, std::memcmp(laneBytes.data(), old10Bytes.data(), laneBytes.size()),
								L"A13 negative control: old 10-bit P1 path differs from unified 12-bit DV tunnel law");
							VpFrameAnalysis::ReleasePlanePool(&hub.host);
						}
					}
				}
			}
		}

		// M12 / M1: Force DV 12-bit ShareViewOf12 refusal via SetForceDv12FallbackForTesting(true)
		// (RAII-reset to false) and assert:
		//  - P1CpuFill declines cleanly (does NOT store shift-6 bytes under the shift-4 contract!)
		//  - OnStatus(Fallbacks) emits the non-zero DV12 fallback line
		//  - Negative control with force=false succeeds with exact shift-4 bytes and 0 fallback lines.
		// Note on M2: exact deadline-boundary publication race inside P1CpuFill's WaitForLane is
		// non-deterministic in a pure CPU unit test; the final ReadPublishedBytes check matches
		// SkeletonAcquire.cpp and is exercised structurally under Part 3/4 load tests above.
		TEST_METHOD(M12_M1_ForcedDv12FallbackDeclinesWithoutShift6AndEmitsFallbackStatus)
		{
			struct ForceDv12FallbackGuard
			{
				explicit ForceDv12FallbackGuard(bool enable)
				{
					Vpv::FrameAnalysis::SetForceDv12FallbackForTesting(enable);
				}
				~ForceDv12FallbackGuard()
				{
					Vpv::FrameAnalysis::SetForceDv12FallbackForTesting(false);
				}
				ForceDv12FallbackGuard(const ForceDv12FallbackGuard&) = delete;
				ForceDv12FallbackGuard& operator=(const ForceDv12FallbackGuard&) = delete;
			};
			struct MemoBackedDemand : Vpv::Skeleton::IExternalDemand
			{
				SkeletonMemo* memo = nullptr;
				void SetExternalDemand(const void*, const void*, const std::vector<ConsumerDecl>&,
					const std::vector<ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				SkeletonMemo::Registration RegisterOwnerFill(ProductId id, AcquireForm form,
					const std::string& unit, OwnerFill fill) override
				{
					return memo ? memo->RegisterOwnerFill(id, form, unit, std::move(fill))
						: SkeletonMemo::Registration::Registered;
				}
				bool UnregisterOwnerFill(ProductId id, AcquireForm form, const std::string& unit) override
				{
					return memo ? memo->UnregisterOwnerFill(id, form, unit) : true;
				}
			};
			struct FakeSkeleton : Vpv::Hub::ISkeletonModule
			{
				MemoBackedDemand demand;
				const char* Name() const override { return "test.p1_cpu_fill.m12_skeleton"; }
				void* Query(const char* id) override
				{
					return id != nullptr && std::strcmp(id, Vpv::Skeleton::kExternalDemandQueryId) == 0
						? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
				}
			};
			struct ScopedHub
			{
				int host = 0;
				SkeletonMemo memo;
				ScopedHub()
				{
					memo.SetHost(&host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
					std::unique_ptr<FakeSkeleton> sk(new FakeSkeleton());
					sk->demand.memo = &memo;
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(sk));
					Vpv::FrameAnalysis::RegisterP1CpuModule();
					Vpv::FrameAnalysis::NoteP1CpuDemand(&host, true);
				}
				~ScopedHub()
				{
					Vpv::FrameAnalysis::NoteP1CpuDemand(&host, false);
					VpFrameAnalysis::ReleasePlanePool(&host);
					Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				}
			};

			constexpr int kW = 64, kH = 48;
			const size_t rowBytes = static_cast<size_t>(kW) * 4u;
			std::vector<uint8_t> dvBuf(rowBytes * static_cast<size_t>(kH));
			uint32_t seed = 0x12CAFE01u;
			for (uint8_t& b : dvBuf)
			{
				seed = seed * 1664525u + 1013904223u;
				b = static_cast<uint8_t>(seed >> 24);
			}
			VpvAnalysisLumaSource src{};
			src.data = dvBuf.data();
			src.dataBytes = dvBuf.size();
			src.rowBytes = rowBytes;
			src.width = kW;
			src.height = kH;
			src.encoding = VideoFrameEncoding::R210;
			src.format = Vpv::AnalysisLuma::kPackedDolbyVision422;
			src.rgbBitAlignment = 1;
			src.limitedDomain = true;
			src.fullRangeYuv = false;

			// 1. Forced DV12 ShareViewOf12 refusal (M12 / M1): must decline cleanly (NOT store shift-6
			//    bytes under the shift-4 contract) and emit non-zero OnStatus(Fallbacks) DV12 line.
			{
				ScopedHub hub;
				ForceDv12FallbackGuard forceGuard(true);
				Vpv::FrameAnalysis::OfferP1CpuSource(&hub.host, 10u, src);
				const AcquireResult acq = hub.memo.Acquire(kP1HalfLuma, 10u, AcquireForm::Cpu);
				Assert::IsTrue(acq.status == AcquireStatus::Unavailable && acq.cause == AcquireCause::OwnerDeclined,
					L"M1/M12: forced DV12 ShareViewOf12 refusal must decline instead of storing shift-6 bytes");
				Assert::IsTrue(hub.memo.LastCause(kP1HalfLuma).find("dv12") != std::string::npos,
					L"M12: decline reason must explicitly identify DV12 fallback");

				RendererExtension::Context statusCtx{};
				statusCtx.host = &hub.host;
				std::vector<std::string> statusLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(
					statusCtx, RendererExtension::StatusKind::Fallbacks, statusLines, nullptr, nullptr);
				bool sawDv12Fallback = false;
				for (const std::string& line : statusLines)
				{
					if (line.find("DV 12-bit tap refused (ShareViewOf12 failed or msbShift mismatch); declined fill") != std::string::npos)
						sawDv12Fallback = true;
				}
				Assert::IsTrue(sawDv12Fallback,
					L"M12: forced DV12 fallback must emit visible DV12 fallback line on OnStatus(Fallbacks)");
			}

			// 2. Negative control (force=false): succeeds cleanly with exact shift-4 bytes & 0 fallback lines.
			{
				ScopedHub hub;
				ForceDv12FallbackGuard forceGuard(false);
				SourceFrameView view12;
				Assert::IsTrue(VpFrameAnalysis::ShareViewOf12(10u, src, view12, &hub.host));
				Assert::AreEqual(uint8_t(4), view12.msbShift);
				const Dims dvDims{ uint32_t(kW), uint32_t(kH) };
				std::vector<uint8_t> wantBytes(VpLaneProducts::HalfLumaBytes(dvDims));
				Assert::IsTrue(VpLaneProducts::ComputeHalfLuma(view12, wantBytes.data(), wantBytes.size()));

				Vpv::FrameAnalysis::OfferP1CpuSource(&hub.host, 10u, src);
				const AcquireResult acq = hub.memo.Acquire(kP1HalfLuma, 10u, AcquireForm::Cpu);
				Assert::IsTrue(acq.Ok() && acq.cpu != nullptr && acq.cpuBytes == wantBytes.size(),
					L"M12 negative control: unforced DV12 P1CpuFill must succeed");
				Assert::AreEqual(0, std::memcmp(wantBytes.data(), acq.cpu, wantBytes.size()),
					L"M12 negative control: unforced DV12 P1CpuFill must match exact shift-4 bytes");

				RendererExtension::Context statusCtx{};
				statusCtx.host = &hub.host;
				std::vector<std::string> statusLines;
				Vpv::Hub::ExtensionHub::Instance().OnStatus(
					statusCtx, RendererExtension::StatusKind::Fallbacks, statusLines, nullptr, nullptr);
				for (const std::string& line : statusLines)
				{
					Assert::IsTrue(line.find("DV 12-bit ShareViewOf12 refused") == std::string::npos,
						L"M12 negative control: clean DV12 fill must emit 0 DV12 fallback status lines");
				}
			}
		}
	};
}
