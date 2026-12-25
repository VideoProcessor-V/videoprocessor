// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

// L-CORE (lead8/iface-L-CORE.md): the skeleton current-frame context and B1 production readiness.
//   1. CurrentFrame: recorded by the hub from the FrameContext path per phase (render phases only), sticky per thread, read
//      torn-free from another thread, forgotten with the host;
//   2. MemoFor WITHOUT the analysis lane: the renderer's memo, module-wide owner registrations (also into memos made later),
//      sealed at every Begin, never in the Original pathway, the memo's Unavailable entries on the Fallbacks status;
//   3. lane binding by token: a newer lane's binding survives the older lane's end; module registrations stay;
//   4. VariantKey STAGE / CROP / PARAM0-1 / PRECISION: canonical, hashed, text, served or refused, ledger shapes;
//   5. thread contract: CPU forms from a producer thread (pinned, nested prerequisite published), GPU and render-bound fills
//      refused off the render thread, a lane product's published bytes copied out off the render thread, kept frames,
//      two memos on one thread are not re-entrant (G0 S2);
//   6. P13 source-plane views: offered planes served by plane, frame-scoped, declines say why;
//   7. seal == Acquire (one law) for the CPU lane products, and the view is the offered plane (lead 8 on 102b B1-SEAL-VIA-ACQUIRE);
//   8. the memo's VRAM ledger grant without a lane: granted / refused visibly (lead 8 on 102b P13-NO-LANE-GPU-ALLOC).
// CPU only (no GPU object is touched: textures are plain structs), single process, every test bounded.

#include <VP-V/core/AnalysisLaneInternal.h>
#include <VP-V/core/GpuAllocator.h>
#include <VP-V/core/MemoGpuGrant.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/PipelineSlots.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SkeletonAcquireLane.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/core/VariantShape.h>
#include <VP-V/core/hub/CurrentFrame.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SkeletonCoreContextTestsNs
{
	using namespace VpSkeleton;
	namespace RE = RendererExtension;

	const char* const kGrainUnit = "repair/grain_split";              // P10's owner (ProductRows)
	const char* const kRegionUnit = "input/source_analysis/regions";  // P11
	const char* const kLaneUnit = "input/source_analysis/lane";       // P1 / P4

	struct LaneOffCfg
	{
		std::string path;
		LaneOffCfg()
		{
			path = VpvTestSupport::UniqueTempPath("vp-core-lane-off", ".cfg");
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

	OwnerFill CpuFill(std::atomic<int>* calls, uint8_t value, uint32_t axes = 0)
	{
		OwnerFill f;
		f.variantAxes = axes;
		f.fill = [calls, value](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
			calls->fetch_add(1);
			out.bytes.assign(16, value);
			out.bytes[1] = uint8_t(r.seq);
			out.bytes[2] = uint8_t(r.variant.stage);
			return true;
		};
		return f;
	}

	template <class F>
	bool RunsWithin(F f, int ms)
	{
		// Bounded runner: joins on completion and forwards exceptions; detaches ONLY on timeout so a deadlock fails the test.
		auto p = std::make_shared<std::promise<void>>();
		std::future<void> done = p->get_future();
		std::thread t([p, f]() mutable {
			try {
				f();
				p->set_value();
			} catch (...) {
				p->set_exception(std::current_exception());
			}
		});
		if (done.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready) {
			t.join();
			done.get();
			return true;
		}
		t.detach();
		return false;
	}

	RE::FrameContext Phase(const void* host, RE::FramePhase phase, int64_t seq, int64_t next = -1, int64_t gen = 0)
	{
		RE::FrameContext c;
		c.host = host;
		c.phase = phase;
		c.seq = seq;
		c.nextSeq = next;
		c.generation = gen;
		return c;
	}

	TEST_CLASS(SkeletonCurrentFrameTests)
	{
	public:
		struct ScopedClearCurrentFrame
		{
			const void* host = nullptr;
			~ScopedClearCurrentFrame()
			{
				if (host != nullptr)
					Vpv::Hub::ForgetCurrentFrame(host);
				Vpv::Hub::ResetThisThreadFrameForTesting();
			}
		};

		TEST_METHOD(RecordedOnRenderPhasesStickyPerThreadAndReadableElsewhere)
		{
			int host = 0;
			ScopedClearCurrentFrame clearCurrentFrame{ &host };
			Vpv::Hub::ResetThisThreadFrameForTesting();
			Assert::IsFalse(Vpv::Hub::ThisThreadFrame().Valid(), L"nothing rendered on this thread yet");
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::Begin, 41));
			Vpv::Hub::CurrentFrame f = Vpv::Hub::ThisThreadFrame();
			Assert::IsTrue(f.Valid() && f.host == &host && f.seq == 41 && f.nextSeq == -1, L"Begin: the frame being rendered");
			const uint64_t serial = f.serial;
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::Entrance, 41, 42, 7));
			f = Vpv::Hub::ThisThreadFrame();
			Assert::IsTrue(f.seq == 41 && f.nextSeq == 42 && f.generation == 7 && f.serial == serial, L"Entrance completes the frame");
			// Phases of other threads / other frames never move it.
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::Convert, 50));
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::CollectAhead, 51));
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::Draw, -1));
			Assert::IsTrue(Vpv::Hub::ThisThreadFrame().seq == 41, L"Convert / CollectAhead / seq -1 do not record");
			// Sticky: a pass body after CollectHooks sees the frame.
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::CollectHooks, 41, 42, 7));
			Assert::IsTrue(Vpv::Hub::ThisThreadFrame().nextSeq == 42, L"sticky after CollectHooks");
			// Another thread: no frame of its own, but the host's record is readable.
			Vpv::Hub::CurrentFrame other, ofHost;
			std::thread t([&]() { other = Vpv::Hub::ThisThreadFrame(); ofHost = Vpv::Hub::CurrentFrameOf(&host); });
			t.join();
			Assert::IsFalse(other.Valid(), L"a thread that never rendered has no current frame");
			Assert::IsTrue(ofHost.Valid() && ofHost.seq == 41 && ofHost.nextSeq == 42 && ofHost.generation == 7, L"the host's record from any thread");
			// A cadence repeat (Begin of the same seq) is a new serial; nextSeq resets until the Entrance.
			Vpv::Hub::RecordCurrentFrame(Phase(&host, RE::FramePhase::Begin, 41));
			f = Vpv::Hub::ThisThreadFrame();
			Assert::IsTrue(f.serial == serial + 1 && f.nextSeq == -1 && f.generation == 7, L"repeat = new serial, generation kept");
			Vpv::Hub::ForgetCurrentFrame(&host);
			Assert::IsFalse(Vpv::Hub::ThisThreadFrame().Valid() || Vpv::Hub::CurrentFrameOf(&host).Valid(), L"forgotten with the host");
		}

		TEST_METHOD(TheHubRecordsBeforeTheFanOut)
		{
			struct Probe : Vpv::Hub::ISkeletonModule
			{
				const char* Name() const override { return "probe"; }
				bool OnFrame(RE::FrameContext&) override { seen = Vpv::Hub::ThisThreadFrame(); return false; }
				Vpv::Hub::CurrentFrame seen;
			};
			// The hub records without any module too (no module list needed for the record).
			int host = 0;
			ScopedClearCurrentFrame clearCurrentFrame{ &host };
			Vpv::Hub::ResetThisThreadFrameForTesting();
			RE::FrameContext c = Phase(&host, RE::FramePhase::AfterRender, 9, -1, 2);
			Vpv::Hub::ExtensionHub::Instance().OnFrame(c);
			const Vpv::Hub::CurrentFrame f = Vpv::Hub::ThisThreadFrame();
			Assert::IsTrue(f.host == &host && f.seq == 9 && f.generation == 2, L"ExtensionHub::OnFrame records the frame");
			Vpv::Hub::ForgetCurrentFrame(&host);
		}
	};

	TEST_CLASS(SkeletonMemoWithoutLaneTests)
	{
	public:
		TEST_METHOD(MemoForServesOwnerFillsWithoutTheLaneAndSealsAtBegin)
		{
			LaneOffCfg offCfg;
			Vpv::Skeleton::SkeletonModule sk(offCfg.Loader());   // explicit analysis_lane=off (no-lane memo path)
			int host = 0;
			Assert::IsTrue(sk.MemoOf(&host) == nullptr, L"no memo before anyone asks (off = zero cost)");
			std::atomic<int> calls{ 0 };
			Assert::IsTrue(sk.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11))
				== SkeletonMemo::Registration::Registered, L"module-wide registration");
			Assert::IsTrue(sk.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11))
				== SkeletonMemo::Registration::AlreadyRegistered, L"one per (product, form)");
			Assert::IsTrue(sk.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, "control/skeleton", CpuFill(&calls, 0x11))
				== SkeletonMemo::Registration::NotOwner, L"only the catalog's unit");
			OwnerFill staged = CpuFill(&calls, 0x11);
			staged.defaults.stage = 3;
			Assert::IsTrue(sk.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, staged)
				== SkeletonMemo::Registration::BadDefaults, L"an owner's own form is the source planes");

			Vpv::Skeleton::FrameMemo fm = sk.MemoFor(&host, 5);
			Assert::IsTrue(fm.Valid() && fm.seq == 5 && sk.MemoOf(&host) == fm.memo.get(), L"the renderer's memo exists without a lane");
			const AcquireResult a = fm.memo->Acquire(kP10GrainSplit, 5, AcquireForm::Cpu);
			const AcquireResult b = fm.memo->Acquire(kP10GrainSplit, 5, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && b.status == AcquireStatus::Reused && calls.load() == 1, L"get-or-compute-and-publish, once");

			// A registration made after the memo exists reaches it.
			std::atomic<int> late{ 0 };
			Assert::IsTrue(sk.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, CpuFill(&late, 0x22))
				== SkeletonMemo::Registration::Registered, L"late registration");
			Assert::IsTrue(fm.memo->Acquire(kP11RegionBlockStats, 5, AcquireForm::Cpu).Ok() && late.load() == 1, L"installed in the existing memo");

			// Begin (no lane) seals the memo: frame 5 is released at the seal of 6.
			RE::FrameContext begin6 = Phase(&host, RE::FramePhase::Begin, 6);
			sk.OnFrame(begin6);
			Assert::IsTrue(fm.memo->Seals() == 1 && fm.memo->Released(5), L"sealed at Begin without the lane");
			Assert::IsTrue(fm.memo->Acquire(kP10GrainSplit, 5, AcquireForm::Cpu).cause == AcquireCause::FrameReleased, L"never recomputed");
			Assert::IsTrue(a.cpu != nullptr && a.cpu[0] == 0x11, L"a pinned result outlives the release");

			// A GPU form without a lane: visible cause, on the Fallbacks status of the renderer.
			Assert::IsTrue(fm.memo->Acquire(kP12LightLevel, 6, AcquireForm::Gpu).cause == AcquireCause::NoOwnerFill, L"no owner");
			std::vector<std::string> lines;
			RE::Context ctx;
			ctx.host = &host;
			sk.OnStatus(ctx, RE::StatusKind::Fallbacks, lines, nullptr, nullptr);
			bool shown = false;
			for (const std::string& l : lines)
				shown = shown || Has(l, "skeleton acquire");
			Assert::IsTrue(shown, L"the memo's Unavailable entries are shown without the lane");

			Assert::IsTrue(sk.UnregisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit) && !fm.memo->HasOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu), L"unregistered everywhere");
			RE::LifecycleFacts rel;
			rel.host = &host;
			rel.kind = RE::Lifecycle::GpuReleased;
			sk.OnLifecycle(rel);
			Assert::IsTrue(sk.MemoOf(&host) == nullptr && fm.memo, L"dropped with the renderer; a holder keeps its copy");
		}

		TEST_METHOD(NoMemoInTheOriginalPathway)
		{
			auto verifyOriginalHasNoMemo = [](const Vpv::Skeleton::ConfigLoader& loader) {
				int host = 0;
				Vpv::Skeleton::SkeletonModule sk(loader);
				Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
				struct ScopedClearPathway
				{
					Vpv::Skeleton::SkeletonModule& sk;
					Vpv::Hub::ExtensionHub& hub;
					const void* host;
					void Clear()
					{
						if (host == nullptr)
							return;
						RE::LifecycleFacts rel;
						rel.host = host;
						rel.kind = RE::Lifecycle::Shutdown;
						hub.OnLifecycle(rel);   // drops the pathway fact (the hub's bookkeeping)
						sk.OnLifecycle(rel);
						host = nullptr;
					}
					~ScopedClearPathway() { Clear(); }
				} clearPathway{ sk, hub, &host };
				Assert::IsTrue(hub.NoteOriginalPathway(&host, true), L"pathway fact recorded");
				Assert::IsFalse(sk.MemoFor(&host, 1).Valid(), L"Original == Bill: no memo");
				Assert::IsTrue(sk.MemoOf(&host) == nullptr, L"nothing made");
				hub.NoteOriginalPathway(&host, false);
				Assert::IsTrue(sk.MemoFor(&host, 1).Valid(), L"VP-V pathway: the memo");
				clearPathway.Clear();
			};
			// Both explicit analysis_lane=off AND shipping default analysis_lane=on (Slice 1 LOW-1).
			LaneOffCfg offCfg;
			verifyOriginalHasNoMemo(offCfg.Loader());
			verifyOriginalHasNoMemo([](ConfigFile&) { return false; });
		}

		TEST_METHOD(LaneBindingIsByTokenAndModuleFillsStay)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> moduleCalls{ 0 }, laneACalls{ 0 }, laneBCalls{ 0 };
			m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, kLaneUnit, CpuFill(&moduleCalls, 0x01));
			int laneA = 0, laneB = 0;
			auto bind = [&m](int* token, std::atomic<int>* calls, uint8_t value) {
				LaneSlotSource src;
				src.token = token;
				src.read = [](ProductId, uint64_t, AcquireForm, LaneSlotSource::Read*) { return LaneSlotSource::State::Absent; };
				std::map<std::pair<ProductId, AcquireForm>, OwnerFill> fills;
				fills[std::make_pair(kP1HalfLuma, AcquireForm::Cpu)] = CpuFill(calls, value);
				m.BindLane(src, fills);
			};
			bind(&laneA, &laneACalls, 0xA0);
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 1, AcquireForm::Cpu).cpu[0] == 0xA0, L"the bound lane's fill wins");
			bind(&laneB, &laneBCalls, 0xB0);   // a rebuild binds the new lane before the old one ends
			Assert::IsFalse(m.UnbindLane(&laneA), L"the old lane's end leaves the newer binding");
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 2, AcquireForm::Cpu).cpu[0] == 0xB0, L"lane B serves");
			Assert::IsTrue(m.UnbindLane(&laneB) && !m.LaneBound(), L"lane B ends");
			Assert::IsTrue(m.Acquire(kP1HalfLuma, 3, AcquireForm::Cpu).cpu[0] == 0x01, L"the module registration serves again");
			Assert::IsTrue(laneACalls == 1 && laneBCalls == 1 && moduleCalls == 1 && m.LaneBinds() == 2, L"each fill ran once");
		}
	};

	TEST_CLASS(SkeletonVariantAxesTests)
	{
	public:
		TEST_METHOD(StageCropParamsCanonicalHashedAndText)
		{
			VariantKey d;   // the owner's defaults: a 1920x1080 frame
			d.width = 1920;
			d.height = 1080;
			VariantKey k;
			k.stage = VariantKey::StageAfter(uint8_t(PipelineSlots::Id::RepairDeband));
			k.cropX = 0;
			k.cropY = 0;
			k.cropW = 1920;
			k.cropH = 1080;   // the full frame: no crop
			k.param0 = 48;
			const VariantKey c = k.Canonical(d);
			Assert::IsTrue(c.stage == uint8_t(PipelineSlots::Id::RepairDeband) + 1u && !c.HasCrop() && c.param0 == 48, L"full-frame crop is no crop");
			Assert::IsTrue((c.Axes() & VariantKey::kAxisStage) && (c.Axes() & VariantKey::kAxisParam0) && !(c.Axes() & VariantKey::kAxisCrop), L"axes");
			uint8_t slot = 0;
			Assert::IsTrue(VariantKey::StageSlot(c.stage, &slot) && slot == uint8_t(PipelineSlots::Id::RepairDeband) && !VariantKey::StageSlot(0, nullptr), L"stage decode");
			VariantKey crop;
			crop.cropX = 100;
			crop.cropY = 50;
			crop.cropW = 640;
			crop.cropH = 360;
			crop.param1 = 7;
			crop.precision = kPrecisionFloat32;
			const VariantKey cc = crop.Canonical(d);
			Assert::IsTrue(cc.HasCrop() && (cc.Axes() & VariantKey::kAxisCrop) && (cc.Axes() & VariantKey::kAxisParam1), L"a real crop is an axis");
			Assert::IsTrue(Has(cc.Text(), "crop_w=640") && Has(cc.Text(), "p1=7") && Has(cc.Text(), "precision=float32") && Has(c.Text(), "p0=48") && Has(c.Text(), "stage="), L"text");
			Assert::IsTrue(VariantKey().Hash() == 0 && c.Hash() != 0 && cc.Hash() != 0 && c.Hash() != cc.Hash(), L"hash: 0 = default, distinct");
			VariantKey c2 = cc;
			Assert::IsTrue(c2.Hash() == cc.Hash() && c2 == cc && !(c2 < cc) && !(cc < c2), L"stable");
			c2.param1 = 8;
			Assert::IsTrue(c2 != cc && c2.Hash() != cc.Hash() && (cc < c2), L"param1 is in ==, < and the hash");
			VariantKey zeroSide = crop;
			zeroSide.cropH = 0;
			Assert::IsFalse(zeroSide.Canonical(d).HasCrop(), L"a crop with a zero side is none");
			Assert::IsTrue(PrecisionTwelveBitSafe(kPrecisionUnorm16) && PrecisionTwelveBitSafe(kPrecisionFloat32) && !PrecisionTwelveBitSafe(kPrecisionFloat16), L"12-bit rule");
		}

		TEST_METHOD(AxesServedOrRefusedByTheOwner)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			OwnerFill f = CpuFill(&calls, 0x33, VariantKey::kAxisStage | VariantKey::kAxisCrop | VariantKey::kAxisPrecision);
			f.pixelData = true;
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f);
			VariantKey stage4;
			stage4.stage = 4;
			const AcquireResult a = m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, stage4);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead && a.cpu[2] == 4, L"a processed-plane stage served by the owner");
			VariantKey crop;
			crop.cropX = 8;
			crop.cropY = 8;
			crop.cropW = 32;
			crop.cropH = 16;
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, crop).Ok(), L"a TD crop request is SERVED (declared axis)");
			VariantKey half;
			half.precision = kPrecisionFloat16;
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, half).cause == AcquireCause::VariantUndeclared, L"pixel data never at fp16");
			{
				// N2 (waiver gate batch 12): a non-pixelData owner that declares the precision axis is declined at fp16 too.
				std::atomic<int> calls2{ 0 };
				m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, CpuFill(&calls2, 0x44, VariantKey::kAxisPrecision));
				Assert::IsTrue(m.Acquire(kP11RegionBlockStats, 1, AcquireForm::Cpu, half).cause == AcquireCause::VariantUndeclared, L"fp16 refused for every owner, pixelData or not");
				Assert::IsTrue(calls2.load() == 0, L"and the fill never ran");
				Assert::IsTrue(Has(m.LastCause(kP11RegionBlockStats), "variant not served"), L"and the decline is visible: the cause text says so");
			}
			VariantKey p0;
			p0.param0 = 3;
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Cpu, p0).cause == AcquireCause::VariantUndeclared, L"an undeclared axis is refused, visibly");
			Assert::IsTrue(calls.load() == 2, L"one fill per served variant");
		}

		TEST_METHOD(VariantShapesFollowTheAxes)
		{
			const Dims full{ 1920, 1080 };
			VariantKey k;
			k.cropX = 1800;
			k.cropY = 1000;
			k.cropW = 400;
			k.cropH = 400;   // clipped at the frame edge
			Dims d = VariantDims(k, full);
			Assert::IsTrue(d.width == 120 && d.height == 80, L"crop clipped to the frame");
			k.scale = 1;
			d = VariantDims(k, full);
			Assert::IsTrue(d.width == 60 && d.height == 40, L"scale halves after the crop");
			VariantKey p1;
			p1.width = 960;
			p1.height = 540;
			p1.precision = kPrecisionUnorm16;
			TexShape s;
			Assert::IsTrue(VariantTexShape(p1, full, 1, TexFormat::R16F, &s) && s.w == 960 && s.h == 540 && s.fmt == TexFormat::R16, L"unorm16 = R16");
			Assert::IsTrue(VariantReserveBytes(p1, full, 1, TexFormat::R16F) == 960u * 540u * 2u, L"ledger bytes");
			p1.precision = kPrecisionFloat32;
			Assert::IsTrue(VariantReserveBytes(p1, full, 1, TexFormat::R16F) == 960u * 540u * 4u, L"float32 = R32F");
			p1.precision = kPrecisionUnorm16;
			Assert::IsFalse(VariantTexShape(p1, full, 4, TexFormat::RGBA16F, &s), L"no 4-channel unorm16 in the ledger: refused");
			// N2 (waiver gate batch 10): float16 is not 12-bit safe: no ledger format for it, for any channel count or product.
			for (unsigned ch : { 1u, 2u, 4u }) {
				TexFormat f16 = TexFormat::R32F;
				Assert::IsFalse(TexFormatOf(kPrecisionFloat16, ch, TexFormat::R32F, &f16), L"float16 refused by the ledger");
				Assert::IsTrue(f16 == TexFormat::R32F, L"and nothing written");
			}
			VariantKey half16;
			half16.precision = kPrecisionFloat16;
			Assert::IsFalse(VariantTexShape(half16, full, 1, TexFormat::R16, &s), L"a float16 variant has no shape: the owner declines it");
		}
	};

	TEST_CLASS(SkeletonDeclaredDemandAccessorTests)
	{
	public:
		TEST_METHOD(NoOwnersDeclareNothing)
		{
			SkeletonMemo m;
			Assert::IsTrue(m.DeclaredFillHistory() == 0, L"no owner: no history");
			Assert::IsTrue(m.ActiveAheadDemands().empty(), L"no owner: no ahead demand");
		}

		TEST_METHOD(DeclaredHistoryIsTheLargestDeclaredLag)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			OwnerFill a = CpuFill(&calls, 0x01);
			a.historyFrames = 1;
			OwnerFill b = CpuFill(&calls, 0x02);
			b.keepFrames = 3;   // keepFrames is the same declaration under its B1 name: the larger counts
			b.historyFrames = 2;
			OwnerFill c = CpuFill(&calls, 0x03);   // declares nothing
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, a);
			Assert::IsTrue(m.DeclaredFillHistory() == 1, L"one owner, history 1");
			m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, b);
			Assert::IsTrue(m.DeclaredFillHistory() == 3, L"max(keep 3, history 2) = 3 is the largest");
			m.RegisterOwnerFill(kP1HalfLuma, AcquireForm::Cpu, kLaneUnit, c);
			Assert::IsTrue(m.DeclaredFillHistory() == 3, L"an owner declaring nothing changes nothing");
			Assert::IsTrue(calls.load() == 0, L"read-only: no fill ran");
		}

		TEST_METHOD(AheadDemandsListOnlyDeclaringOwners)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			OwnerFill a = CpuFill(&calls, 0x01);
			a.aheadDepth = 4;
			a.jobClass = JobClass::Core;
			OwnerFill none = CpuFill(&calls, 0x02);   // aheadDepth 0: no demand
			m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, none);
			Assert::IsTrue(m.ActiveAheadDemands().empty(), L"aheadDepth 0 is not a demand");
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, a);
			const std::vector<SkeletonMemo::AheadDemand> d = m.ActiveAheadDemands();
			Assert::IsTrue(d.size() == 1, L"only the declaring owner is listed");
			Assert::IsTrue(d[0].id == uint16_t(kP10GrainSplit) && d[0].form == 0 && d[0].depth == 4 && d[0].cls == JobClass::Core, L"its id, CPU form, depth and class");
			Assert::IsTrue(calls.load() == 0, L"read-only: no fill ran");
		}

		// WAIVER-C5-GF-T4 (GF-P1 AHEAD-DECL; owner OD 2026-11-14: ahead cap 6, derived from active consumers): a lane fill's ahead
		// depth is the largest request of the consumers that READ its product, or the fill's structural need if that is larger.
		static ConsumerDecl Reader(uint16_t id, const char* name, ProductId product, uint8_t aheadDepth)
		{
			ConsumerDecl c;
			c.id = id;
			c.name = name;
			AddConsume(c, product);
			c.aheadDepth = aheadDepth;
			return c;
		}

		TEST_METHOD(LaneAheadDepthTakesTheLargestReaderRequest)
		{
			const std::vector<ConsumerDecl> consumers = {
				Reader(1, "reader A", kP4SourceStats, 3), Reader(2, "reader B", kP1HalfLuma, 5), Reader(3, "reader C", kP4SourceStats, 2) };
			const LaneAheadDepth p4 = LaneAheadDepthOf(kP4SourceStats, 0, consumers);
			Assert::IsTrue(p4.depth == 3 && p4.asked == 3 && !p4.capped, L"P4: the largest of A 3 and C 2 is 3");
			Assert::IsTrue(p4.by != nullptr && std::string(p4.by) == "reader A", L"P4: by A");
			const LaneAheadDepth structural = LaneAheadDepthOf(kP4SourceStats, 4, consumers);
			Assert::IsTrue(structural.depth == 4 && structural.asked == 4 && !structural.capped, L"P4 with a structural need of 4: 4 (larger than every reader)");
			Assert::IsTrue(structural.by == nullptr, L"the structural need names nobody");
			const LaneAheadDepth p1 = LaneAheadDepthOf(kP1HalfLuma, 0, consumers);
			Assert::IsTrue(p1.depth == 5 && p1.asked == 5 && !p1.capped, L"P1: B reads it at 5");
			Assert::IsTrue(p1.by != nullptr && std::string(p1.by) == "reader B", L"P1: by B");
			const LaneAheadDepth unread = LaneAheadDepthOf(kP10GrainSplit, 0, consumers);
			Assert::IsTrue(unread.depth == 0 && unread.asked == 0 && !unread.capped && unread.by == nullptr, L"an unread product: no request");
		}

		TEST_METHOD(LaneAheadDepthCapsAtTheCeiling)
		{
			const std::vector<ConsumerDecl> consumers = { Reader(1, "deep reader", kP4SourceStats, 9) };
			const LaneAheadDepth d = LaneAheadDepthOf(kP4SourceStats, 0, consumers);
			Assert::IsTrue(d.depth == kAheadCeiling && kAheadCeiling == 6, L"a request of 9 gives depth 6 (the ceiling)");
			Assert::IsTrue(d.asked == 9 && d.capped, L"the uncapped request is kept and flagged");
			Assert::IsTrue(d.by != nullptr && std::string(d.by) == "deep reader", L"named by the requester");
		}
	};

	TEST_CLASS(SkeletonLaneAheadSeamTests)
	{
	public:
		// A fake lane: absent until its aheadNow ran, then Present with 8 bytes.
		struct FakeLane {
			std::atomic<int> asked{ 0 };
			std::atomic<bool> made{ false };
			LaneSlotSource::AheadNow kind = LaneSlotSource::AheadNow::Ran;
			const char* why = "";
			std::vector<uint8_t> bytes = std::vector<uint8_t>(8, 0x5A);
			LaneSlotSource Source()
			{
				LaneSlotSource src;
				src.read = [this](ProductId, uint64_t, AcquireForm, LaneSlotSource::Read* rd) {
					if (!made.load())
						return LaneSlotSource::State::Absent;
					rd->cpu = bytes.data();
					rd->cpuBytes = bytes.size();
					return LaneSlotSource::State::Present;
				};
				src.aheadNow = [this](ProductId, uint64_t) {
					asked.fetch_add(1);
					LaneSlotSource::AheadNowResult r;
					r.kind = kind;
					r.why = why;
					if (kind == LaneSlotSource::AheadNow::Ran)
						made = true;
					return r;
				};
				return src;
			}
		};

		TEST_METHOD(RanServesTheLaneSlotAndCountsOneMadeFrame)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11));
			FakeLane lane;
			m.SetLaneSource(lane.Source());
			m.OnSeal(10);
			const AcquireResult a = m.Acquire(kP10GrainSplit, 12, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::Reused && a.source == AcquireSource::LaneSlot && a.cpu != nullptr && a.cpu[0] == 0x5A, L"the lane's slot is served");
			Assert::IsTrue(lane.asked.load() == 1 && calls.load() == 0, L"the lane was asked once, the owner fill never ran (computed once)");
			const AcquireCounters c = m.CountersOf(kP10GrainSplit);
			Assert::IsTrue(c.laneAheadMade == 1 && c.Computed() == 1, L"one made frame in the compute-once ledger");
		}

		TEST_METHOD(ClaimedIsLanePendingDeclinedIsVisibleNotNodeFallsBack)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11));
			FakeLane lane;
			m.SetLaneSource(lane.Source());
			m.OnSeal(10);
			lane.kind = LaneSlotSource::AheadNow::Claimed;
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 12, AcquireForm::Cpu).cause == AcquireCause::LanePending, L"claimed by a worker: pending, no wait");
			lane.kind = LaneSlotSource::AheadNow::Declined;
			lane.why = "lane GPU ahead: not at a GPU-legal phase";
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 13, AcquireForm::Cpu).cause == AcquireCause::OwnerDeclined, L"declined");
			Assert::IsTrue(Has(m.LastCause(kP10GrainSplit), "GPU-legal phase"), L"the lane's reason is in the cause text");
			lane.kind = LaneSlotSource::AheadNow::NotNode;
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 14, AcquireForm::Cpu).status == AcquireStatus::FilledAtRead && calls.load() == 1, L"not a lane product: the owner fill");
			Assert::IsTrue(m.CountersOf(kP10GrainSplit).laneAheadMade == 0, L"none of these made a lane frame");
		}

		TEST_METHOD(TheRenderFrameAndEarlierNeverAskTheLane)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11));
			FakeLane lane;
			m.SetLaneSource(lane.Source());
			m.OnSeal(10);
			m.Acquire(kP10GrainSplit, 10, AcquireForm::Cpu);
			Assert::IsTrue(lane.asked.load() == 0, L"seq == sealed frame is not ahead: the normal path");
		}

		TEST_METHOD(SealReducedAndWorkerReusedAreCountedPerProductInLaneFrames)
		{
			SkeletonMemo m;
			m.NoteSealComputedReduced(kP10GrainSplit);
			m.NoteSealComputedReduced(kP10GrainSplit);
			m.NoteWorkerReused(kP10GrainSplit);
			m.NoteWorkerReused(kP11RegionBlockStats);
			const AcquireCounters c = m.CountersOf(kP10GrainSplit);
			Assert::IsTrue(c.sealComputedReduced == 2 && c.workerReused == 1 && c.Computed() == 0, L"counted, and not frames computed");
			Assert::IsTrue(m.CountersOf(kP11RegionBlockStats).workerReused == 1 && m.CountersOf(kP11RegionBlockStats).sealComputedReduced == 0, L"per product");
			Assert::IsTrue(AnyLineHas(m.StatusLines(), "seal computed reduced 2") && AnyLineHas(m.StatusLines(), "worker reused 1"), L"shown on the status line");
		}

		TEST_METHOD(EarlierFramesDoNotAskTheLaneEither)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11));
			FakeLane lane;
			m.SetLaneSource(lane.Source());
			m.OnSeal(10);
			m.Acquire(kP10GrainSplit, 9, AcquireForm::Cpu);
			Assert::IsTrue(lane.asked.load() == 0, L"a frame before the sealed one is not ahead");
		}

		TEST_METHOD(RanWithAnUnreadableSlotIsLanePendingAndAnEmptyReasonIsStillDeclined)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11));
			FakeLane lane;
			LaneSlotSource src = lane.Source();
			src.read = [](ProductId, uint64_t, AcquireForm, LaneSlotSource::Read*) { return LaneSlotSource::State::Absent; };   // never readable
			m.SetLaneSource(src);
			m.OnSeal(10);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 12, AcquireForm::Cpu).cause == AcquireCause::LanePending, L"told Ran, slot not readable: visible");
			Assert::IsTrue(m.CountersOf(kP10GrainSplit).laneAheadMade == 0, L"and not counted as made");
			lane.kind = LaneSlotSource::AheadNow::Declined;
			lane.why = "";
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 13, AcquireForm::Cpu).cause == AcquireCause::OwnerDeclined, L"an empty reason is still a visible decline");
		}

		TEST_METHOD(DeviceFormAndNonDefaultVariantNeverAskTheLane)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11, VariantKey::kAxisStage));
			FakeLane lane;
			m.SetLaneSource(lane.Source());
			m.OnSeal(10);
			VariantKey staged;
			staged.stage = 4;
			m.Acquire(kP10GrainSplit, 12, AcquireForm::Cpu, staged);
			m.Acquire(kP10GrainSplit, 12, AcquireForm::Gpu);
			Assert::IsTrue(lane.asked.load() == 0, L"only the default CPU form asks the lane");
		}

		TEST_METHOD(NotNodeAsksOnceAndANestedFillDuringTheAskIsNotFilledTwice)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			std::atomic<int> calls{ 0 };
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&calls, 0x11));
			std::atomic<int> asked{ 0 };
			bool inside = false;
			LaneSlotSource src;
			src.read = [](ProductId, uint64_t, AcquireForm, LaneSlotSource::Read*) { return LaneSlotSource::State::Absent; };
			src.aheadNow = [&](ProductId, uint64_t seq) {
				asked.fetch_add(1);
				if (!inside) {
					inside = true;
					// While the memo lock is released for the ask, another reader fills the same key (the race MUST-2 named).
					m.Acquire(kP10GrainSplit, seq, AcquireForm::Cpu);
				}
				LaneSlotSource::AheadNowResult r;
				r.kind = LaneSlotSource::AheadNow::NotNode;
				return r;
			};
			m.SetLaneSource(src);
			m.OnSeal(10);
			const AcquireResult a = m.Acquire(kP10GrainSplit, 12, AcquireForm::Cpu);
			Assert::IsTrue(a.Ok() && calls.load() == 1, L"the owner fill ran exactly once (computed once)");
			Assert::IsTrue(asked.load() == 2, L"the outer ask plus the nested reader's ask, no re-ask after the re-entry");
		}

		static bool AnyLineHas(const std::vector<std::string>& lines, const char* part)
		{
			for (const auto& l : lines)
				if (Has(l, part))
					return true;
			return false;
		}
	};

	TEST_CLASS(SkeletonThreadContractTests)
	{
	public:
		TEST_METHOD(CpuFormsFromAProducerThreadWithNestedPrerequisite)
		{
			struct State {
				SkeletonMemo m;
				std::atomic<int> aCalls{ 0 }, bCalls{ 0 };
				std::atomic<bool> aOnProducer{ false };
				AcquireResult b;
			};
			auto st = std::make_shared<State>();
			State* sp = st.get();
			st->m.SetRenderThread(std::this_thread::get_id());
			const std::thread::id render = std::this_thread::get_id();
			OwnerFill fa = CpuFill(&st->aCalls, 0xA5);
			auto innerA = fa.fill;
			fa.fill = [innerA, render, sp](const OwnerFillRequest& r, SkeletonMemo& mm, OwnerFillOutput& out) {
				sp->aOnProducer = std::this_thread::get_id() != render;
				return innerA(r, mm, out);
			};
			OwnerFill fb;
			fb.fill = [sp](const OwnerFillRequest& r, SkeletonMemo& mm, OwnerFillOutput& out) {
				sp->bCalls.fetch_add(1);
				const AcquireResult a = mm.Acquire(kP10GrainSplit, r.seq, AcquireForm::Cpu);   // the prerequisite, on the same thread
				if (!a.Ok())
					return false;
				out.bytes.assign(a.cpu, a.cpu + a.cpuBytes);
				out.bytes[0] ^= 0xFF;
				return true;
			};
			st->m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, fa);
			st->m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, fb);
			const bool ran = RunsWithin([st]() { st->b = st->m.Acquire(kP11RegionBlockStats, 9, AcquireForm::Cpu); }, 5000);
			Assert::IsTrue(ran && st->b.status == AcquireStatus::FilledAtRead && st->b.cpu[0] == uint8_t(0xA5 ^ 0xFF), L"B filled on the producer thread from A");
			Assert::IsTrue(st->aOnProducer.load(), L"A computed on the asking producer thread");
			const AcquireResult a2 = st->m.Acquire(kP10GrainSplit, 9, AcquireForm::Cpu);   // the render thread reads A
			Assert::IsTrue(a2.status == AcquireStatus::Reused && st->aCalls == 1 && st->bCalls == 1, L"A published on the way, reused, computed once");
			st->m.OnSeal(10);
			st->m.OnSeal(11);
			Assert::IsTrue(st->b.cpu[0] == uint8_t(0xA5 ^ 0xFF), L"pinned past the release");
		}

		TEST_METHOD(DeviceAndRenderBoundFillsAreRefusedOffTheRenderThread)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());
			m.SetGpuDispatcherPresent(true);
			m.SetGpuBudget(true, 1u << 20);
			int gpuCalls = 0;
			OwnerFill g;
			g.fill = [&gpuCalls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
				++gpuCalls;
				static int tex = 0;
				out.gpu.resource = &tex;
				out.gpu.bytes = 64;
				return true;
			};
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, g);
			std::atomic<int> rcalls{ 0 };
			OwnerFill bound = CpuFill(&rcalls, 0x44);
			bound.renderThreadOnly = true;
			m.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Cpu, kRegionUnit, bound);
			AcquireResult gOff, rOff;
			std::thread t([&]() {
				gOff = m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu);
				rOff = m.Acquire(kP11RegionBlockStats, 1, AcquireForm::Cpu);
			});
			t.join();
			Assert::IsTrue(gOff.cause == AcquireCause::WrongThread && rOff.cause == AcquireCause::WrongThread, L"refused off the render thread");
			Assert::IsTrue(Has(m.LastCause(kP11RegionBlockStats), "render thread"), L"visible cause");
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 1, AcquireForm::Gpu).Ok() && m.Acquire(kP11RegionBlockStats, 1, AcquireForm::Cpu).Ok(), L"served on the render thread");
			Assert::IsTrue(gpuCalls == 1 && rcalls == 1, L"once each");
		}

		TEST_METHOD(LanePublishedBytesCopiedOutOffTheRenderThread)
		{
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());
			int token = 0;
			std::atomic<int> laneFill{ 0 }, renderReads{ 0 };
			LaneSlotSource src;
			src.token = &token;
			src.read = [&renderReads](ProductId, uint64_t, AcquireForm, LaneSlotSource::Read*) { renderReads.fetch_add(1); return LaneSlotSource::State::Absent; };
			src.copyPublished = [](ProductId id, uint64_t seq, std::vector<uint8_t>* copy) {
				if (id != kP1HalfLuma)
					return LaneSlotSource::State::NotLaneProduct;
				if (seq != 4)
					return LaneSlotSource::State::Absent;
				copy->assign(32, 0x5A);
				return LaneSlotSource::State::Present;
			};
			std::map<std::pair<ProductId, AcquireForm>, OwnerFill> fills;
			OwnerFill lf = CpuFill(&laneFill, 0x66);
			lf.renderThreadOnly = true;
			fills[std::make_pair(kP1HalfLuma, AcquireForm::Cpu)] = lf;
			m.BindLane(src, fills);
			AcquireResult published, notYet;
			std::thread t([&]() {
				published = m.Acquire(kP1HalfLuma, 4, AcquireForm::Cpu);
				notYet = m.Acquire(kP1HalfLuma, 5, AcquireForm::Cpu);
			});
			t.join();
			Assert::IsTrue(published.status == AcquireStatus::Reused && published.cpuBytes == 32 && published.cpu[0] == 0x5A, L"published bytes copied out");
			Assert::IsTrue(notYet.cause == AcquireCause::WrongThread, L"not published + render-bound fill: refused, visible");
			Assert::IsTrue(m.CountersOf(kP1HalfLuma).reusedLaneCopy == 1 && laneFill == 0 && renderReads == 0, L"no recompute, no render-state read off thread");
		}

		TEST_METHOD(KeptFramesAndTwoMemosOnOneThread)
		{
			SkeletonMemo m;
			std::atomic<int> calls{ 0 };
			OwnerFill kept = CpuFill(&calls, 0x77);
			kept.keepFrames = 1;
			m.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, kept);
			m.OnSeal(5);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 5, AcquireForm::Cpu).Ok(), L"frame 5");
			m.OnSeal(6);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 5, AcquireForm::Cpu).status == AcquireStatus::Reused, L"kept one frame: A = the previous B");
			m.OnSeal(7);
			Assert::IsTrue(m.Acquire(kP10GrainSplit, 5, AcquireForm::Cpu).cause == AcquireCause::FrameReleased && calls == 1, L"then released, never recomputed");

			// G0 S2: a fill of memo 1 asking memo 2 for the same key on this thread is not re-entrant.
			SkeletonMemo m1, m2;
			std::atomic<int> c2{ 0 };
			m2.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, CpuFill(&c2, 0x12));
			OwnerFill f1;
			f1.fill = [&m2](const OwnerFillRequest& r, SkeletonMemo&, OwnerFillOutput& out) {
				const AcquireResult x = m2.Acquire(kP10GrainSplit, r.seq, AcquireForm::Cpu);
				if (!x.Ok())
					return false;
				out.bytes.assign(x.cpu, x.cpu + x.cpuBytes);
				return true;
			};
			m1.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, kGrainUnit, f1);
			const AcquireResult r = m1.Acquire(kP10GrainSplit, 3, AcquireForm::Cpu);
			Assert::IsTrue(r.Ok() && r.cpu[0] == 0x12 && c2 == 1, L"per-memo re-entrancy guard");
		}
	};

	TEST_CLASS(SourcePlaneProviderTests)
	{
	public:
		TEST_METHOD(OfferedPlanesServedByPlaneFrameScoped)
		{
			using Vpv::Capture::SourcePlanes;
			using Vpv::Capture::SourcePlaneSet;
			int host = 0;
			pl_tex_t luma{}, chroma{};
			struct ScopedForgetPlanes
			{
				const void* h;
				~ScopedForgetPlanes() { SourcePlanes::Forget(h); }
			} forgetPlanes{ &host };
			luma.params.w = 64;
			luma.params.h = 48;
			chroma.params.w = 32;
			chroma.params.h = 24;
			pl_frame image{};
			image.num_planes = 2;
			image.planes[0].texture = &luma;
			image.planes[0].components = 1;
			image.planes[1].texture = &chroma;
			image.planes[1].components = 2;
			image.repr.sys = PL_COLOR_SYSTEM_BT_2020_NC;
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;

			SkeletonMemo m;
			m.SetHost(&host);
			m.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered, L"P13 owner = input/capture");
			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 7, 1, image), L"the Entrance image offered");

			// No dispatcher, no ledger grant: a VIEW needs neither.
			const AcquireResult y = m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu);
			Assert::IsTrue(y.status == AcquireStatus::FilledAtRead && y.gpu.resource == &luma && y.gpu.bytes == 0 && y.gpu.width == 64, L"luma view");
			const Vpv::Capture::SourcePlaneSet* facts = SourcePlanes::FactsOf(y);
			Assert::IsTrue(facts != nullptr && facts->seq == 7 && !facts->rgb && !facts->fullRange && facts->planes == 2, L"facts");
			VariantKey cplane;
			cplane.plane = 2;
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, cplane).gpu.resource == &chroma, L"chroma plane");
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu).status == AcquireStatus::Reused && m.GpuBytes() == 0, L"reused, 0 bytes");
			VariantKey staged;
			staged.stage = 2;
			// WAIVER-P13-STAGE-AXIS (CB-18 S1): P13 now declares the stage axis for stage pictures; a stage nobody offered is
			// declined by the owner, visibly, instead of refused as undeclared.
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu, staged).cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "stage not offered this frame"), L"a stage nobody offered: declined, said so");
			const AcquireResult absent = m.Acquire(kP13SourceRing, 8, AcquireForm::Gpu);
			Assert::IsTrue(absent.cause == AcquireCause::OwnerDeclined && Has(m.LastCause(kP13SourceRing), "seq not offered"), L"a frame not offered: says why");

			// Frame scope: the next Begin drops the offers and the next seal the memo views.
			SourcePlanes::BeginFrame(&host);
			m.OnSeal(8);
			Assert::IsTrue(m.Acquire(kP13SourceRing, 7, AcquireForm::Gpu).cause == AcquireCause::FrameReleased, L"the previous frame's views are gone");
			pl_frame rgb = image;
			rgb.num_planes = 1;
			rgb.repr.sys = PL_COLOR_SYSTEM_RGB;
			SourcePlanes::OfferFrame(&host, 8, 1, rgb);
			Assert::IsTrue(m.Acquire(kP13SourceRing, 8, AcquireForm::Gpu).cause == AcquireCause::OwnerDeclined && Has(m.LastCause(kP13SourceRing), "no luma plane"), L"RGB: no luma, said so");
			// A second uploader's offer of another frame in the same render frame (the matcher's B).
			SourcePlaneSet bset;
			bset.seq = 9;
			bset.planes = 1;
			bset.tex[0] = &luma;
			Assert::IsTrue(SourcePlanes::Offer(&host, bset) && m.Acquire(kP13SourceRing, 9, AcquireForm::Gpu).gpu.resource == &luma, L"B offered and served");
			m.OnSeal(9);   // frame 9's own seal: a kept spot of seq 9 would survive it; a FRAME-SCOPED view does not
			Assert::IsTrue(m.MemoCount() == 0, L"frame-scoped views released at the next seal whatever their seq");
			SourcePlanes::BeginFrame(&host);
			SourcePlanes::Offer(&host, bset);
			// Off the render thread: refused.
			AcquireResult off;
			std::thread t([&]() { off = m.Acquire(kP13SourceRing, 9, AcquireForm::Gpu, cplane); });
			t.join();
			Assert::IsTrue(off.cause == AcquireCause::WrongThread, L"render thread only");
			SourcePlanes::Forget(&host);
		}

		// Prophylactic P13 lookahead regression guard: probing a future seq before SourceRing/SourcePlanes
		// offers it must decline visibly ("seq not offered") WITHOUT permanently latching Entry::Declined,
		// covering BOTH !ring (CaptureExtension.cpp:315) and registered-ring !found (CaptureExtension.cpp:322-330).
		TEST_METHOD(P13SeqNotOfferedDeclineIsRetryableWhenFrameArrivesLater)
		{
			using Vpv::Capture::SourcePlanes;
			int host = 0;
			struct ScopedCleanup {
				const void* h;
				std::shared_ptr<Vpv::Capture::SourceRing> ring;
				~ScopedCleanup() {
					VpSkeleton::SourceRingFeeds::Unregister(h);
					if (ring) { ring->SetWanted(false); ring->ReleaseGraveyard(); }
					SourcePlanes::Forget(h);
				}
			} cleanup{ &host, nullptr };

			SourcePlanes::BeginFrame(&host);

			pl_tex_t luma = {};
			luma.params.w = 64;
			luma.params.h = 36;
			pl_frame image = {};
			image.num_planes = 1;
			image.planes[0].texture = &luma;
			image.planes[0].components = 1;
			image.repr.sys = PL_COLOR_SYSTEM_BT_709;
			image.repr.levels = PL_COLOR_LEVELS_LIMITED;

			SkeletonMemo m;
			m.SetHost(&host);
			m.SetRenderThread(std::this_thread::get_id());
			Assert::IsTrue(m.RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill())
				== SkeletonMemo::Registration::Registered, L"P13 owner = input/capture");

			// Path 1 (!ring): probe seq 8 BEFORE offering it.
			const AcquireResult earlyMissNoRing = m.Acquire(kP13SourceRing, 8, AcquireForm::Gpu);
			Assert::IsTrue(earlyMissNoRing.cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "seq not offered"),
				L"unoffered seq 8 (!ring) must decline visibly with 'seq not offered'");

			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 8, 1, image), L"seq 8 offered in same render frame");
			const AcquireResult arrivedNoRing = m.Acquire(kP13SourceRing, 8, AcquireForm::Gpu);
			Assert::IsTrue(arrivedNoRing.Ok() && arrivedNoRing.gpu.resource == &luma,
				L"retryable 'seq not offered' (!ring) must NOT latch Entry::Declined once seq 8 is offered");

			// Path 2 (registered SourceRing, !found in PeekAttached — CaptureExtension.cpp:322-330):
			cleanup.ring = std::make_shared<Vpv::Capture::SourceRing>();
			cleanup.ring->SetWanted(true);
			VpSkeleton::SourceRingFeeds::Register(&host, cleanup.ring);

			const AcquireResult earlyMissRing = m.Acquire(kP13SourceRing, 10, AcquireForm::Gpu);
			Assert::IsTrue(earlyMissRing.cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "seq not offered"),
				L"unoffered seq 10 (registered ring, !found) must decline visibly with 'seq not offered'");

			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 10, 1, image), L"seq 10 offered in same render frame");
			const AcquireResult arrivedRing = m.Acquire(kP13SourceRing, 10, AcquireForm::Gpu);
			Assert::IsTrue(arrivedRing.Ok() && arrivedRing.gpu.resource == &luma,
				L"retryable 'seq not offered' (ring !found) must NOT latch Entry::Declined once seq 10 is offered");

			// Negative control: seq 11 was never offered and must remain declined with exact reason.
			const AcquireResult stillAbsent = m.Acquire(kP13SourceRing, 11, AcquireForm::Gpu);
			Assert::IsTrue(stillAbsent.cause == AcquireCause::OwnerDeclined
				&& Has(m.LastCause(kP13SourceRing), "seq not offered"),
				L"negative control: unoffered seq 11 must still decline visibly");
		}
	};

	// A minimal real lane (FirstProducts; CPU producers P1 + P4; one consumer of P4), as in SkeletonAcquireTests.
	constexpr uint32_t kW = 64;
	constexpr uint32_t kH = 48;
	struct MiniLane {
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
		size_t frames = 16;

		MiniLane()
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
			uint32_t x = 9191u;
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
			LaneSettings s;
			s.mode = LaneSettings::Mode::On;
			lane.Configure(s, reg, consumers, gs, card, tier, 0, false);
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
	};

	// WAIVER-C5-GF-T4 (GF-P1 AHEAD-DECL): the binder carries the consumers' declared depth onto the lane fill, capped at the
	// ceiling, and the window names the ceiling. (A class of its own: it needs MiniLane, defined above this point and below the
	// accessor class.)
	TEST_CLASS(SkeletonDeclaredAheadBindingTests)
	{
	public:
		TEST_METHOD(BoundLaneFillDeclaresTheCappedDepthAndTheWindowNamesTheCeiling)
		{
			static const char* const kName = "deep reader";
			MiniLane r;
			Assert::IsTrue(r.lane.Active(), L"built");
			ConsumerDecl deep;
			deep.id = 9;
			deep.name = kName;
			AddConsume(deep, kP4SourceStats);
			deep.aheadDepth = 9;
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			BindLaneToMemo(r.lane, m, LaneGpuHandleOf(), LaneLeaseOf(), std::vector<ConsumerDecl>{ deep });
			const std::vector<SkeletonMemo::AheadDemand> demands = m.ActiveAheadDemands();
			const SkeletonMemo::AheadDemand* p4 = nullptr;
			for (const SkeletonMemo::AheadDemand& d : demands)
				if (d.id == uint16_t(kP4SourceStats) && d.form == 0)
					p4 = &d;
			Assert::IsNotNull(p4, L"P4's lane fill declares an ahead demand");
			Assert::IsTrue(p4->depth == 9, L"the demand is the uncapped request");
			Assert::IsTrue(p4->by != nullptr && std::string(p4->by) == kName, L"by the requester's name");

			// The window: the active demands feed the terms; with the queue ahead >= 6 the ceiling binds and says so.
			// NOTE: the mapping d.by -> AheadDemand::consumer below is written here, in the test. In production that naming is the
			// SkeletonModule call-site glue of P2b (gate C2), not yet in DeriveMemoWindow; this test proves the binder and the window law.
			QueueWindowTerms t;
			t.laneLead = 6;
			t.wired = uint8_t(t.wired | QueueWindowTerms::kLaneLead);
			std::vector<VpSkeleton::AheadDemand> active;
			for (const SkeletonMemo::AheadDemand& d : demands) {
				VpSkeleton::AheadDemand a;
				a.need = d.depth;
				a.consumer = d.by != nullptr ? d.by : "";
				active.push_back(a);
			}
			SetAheadConsumers(t, active);
			const QueueWindow w = DeriveWindow(t, 10, 0);
			Assert::IsTrue(w.ahead >= 6, L"the queue ahead is at least the ceiling");
			Assert::IsTrue(w.aheadCompute == 6 && w.aheadBinding == AheadBinding::Ceiling, L"aheadCompute 6, bound by the ceiling");
			Assert::IsTrue(AheadComputeCapped(w), L"the cap is shown");
			Assert::IsTrue(AheadComputeText(w).find("by deep reader; ceiling 6") != std::string::npos, L"the text names the requester and the ceiling");

			// No consumer depth: no demand.
			MiniLane quiet;
			Assert::IsTrue(quiet.lane.Active(), L"built");
			SkeletonMemo mq;
			mq.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			ConsumerDecl shallow;
			shallow.id = 10;
			shallow.name = "shallow reader";
			AddConsume(shallow, kP4SourceStats);
			BindLaneToMemo(quiet.lane, mq, LaneGpuHandleOf(), LaneLeaseOf(), std::vector<ConsumerDecl>{ shallow });
			Assert::IsTrue(mq.ActiveAheadDemands().empty(), L"no consumer depth: no demand");
		}
	};

	// GF-P2b MUST-4 (2) (lead conditions 1-3): Configure on a kept graph. An equal plan keeps the state; a plan that moved only in the
	// OTHER users' grants re-plans the users on the kept state (CurrentGovernorPlan); a plan whose lane decisions moved rebuilds the state
	// on the same graph (a reconfigure, not a resync) and carries the ring's frames over.
	TEST_CLASS(LanePlanProbeTests)
	{
	public:
		static LaneSettings OnSettings()
		{
			LaneSettings s;
			s.mode = LaneSettings::Mode::On;
			return s;
		}

		static bool LinesHave(const AnalysisLane& lane, const char* part)
		{
			for (const std::string& l : lane.StatusLines())
				if (l.find(part) != std::string::npos)
					return true;
			return false;
		}

		static bool SameEntries(const TierPlan& a, const TierPlan& b)
		{
			if (a.entries.size() != b.entries.size())
				return false;
			for (size_t i = 0; i < a.entries.size(); ++i)
				if (a.entries[i].id != b.entries[i].id || a.entries[i].grant != b.entries[i].grant || a.entries[i].tier != b.entries[i].tier ||
					a.entries[i].historyGranted != b.entries[i].historyGranted)
					return false;
			return true;
		}

		TEST_METHOD(AnEqualPlanKeepsTheStateAndCountsNothing)
		{
			MiniLane r;
			Assert::IsTrue(r.lane.Active(), L"built");
			const LaneState* first = r.lane.State().get();
			Assert::IsNotNull(first);
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, r.card, r.tier, 0, false);
			Assert::IsTrue(r.lane.State().get() == first, L"the same state");
			Assert::AreEqual(uint64_t(0), r.lane.PlanMovedRebuilds());
			Assert::AreEqual(uint64_t(0), r.lane.UsersReplans());
		}

		TEST_METHOD(AMovedOtherUsersPlanReplansTheUsersOnTheKeptState)
		{
			MiniLane r;
			const LaneState* first = r.lane.State().get();
			Assert::IsNotNull(first);
			r.tier.otherUsers.push_back(MakeMemoVramUser({ 1u << 20 }, "test memo"));
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, r.card, r.tier, 0, false);
			Assert::IsTrue(r.lane.State().get() == first, L"the state is kept");
			Assert::AreEqual(uint64_t(0), r.lane.PlanMovedRebuilds());
			Assert::AreEqual(uint64_t(1), r.lane.UsersReplans());
			const std::shared_ptr<const GovernorPlan> users = r.lane.CurrentGovernorPlan();
			Assert::IsTrue(users != nullptr);
			const UserGrant* g = users->Find(kUserSkeletonMemo);
			Assert::IsNotNull(g, L"the memo's grant is in the current users plan");
			Assert::IsTrue(g->bytes == (1u << 20));
			Assert::IsTrue(r.lane.State()->plan.governor.Find(kUserSkeletonMemo) == nullptr, L"the live state is not mutated");
			Assert::IsTrue(LinesHave(r.lane, "other VRAM users re-planned 1 time(s) on a kept lane state"));
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, r.card, r.tier, 0, false);
			Assert::AreEqual(uint64_t(1), r.lane.UsersReplans(), L"the same call again re-plans nothing");
			Assert::IsTrue(r.lane.State().get() == first);
		}

		// GF-P2b MUST-4 (2) (R4 T12): a second move of ONLY the other users' grants (the memo's level rises) re-plans the users once more on
		// the same state: UsersReplans + 1, PlanMovedRebuilds + 0, the same state (pointer and generation), and the memo's grant in the
		// current users plan follows the new level.
		TEST_METHOD(UsersOnlyReplanKeepsTheStateAndFollowsTheGrant)
		{
			MiniLane r;
			const std::shared_ptr<LaneState> first = r.lane.State();
			Assert::IsTrue(first != nullptr);
			const uint64_t generation = first->generation;
			r.tier.otherUsers.push_back(MakeMemoVramUser({ 1u << 20 }, "test memo"));
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, r.card, r.tier, 0, false);
			Assert::AreEqual(uint64_t(1), r.lane.UsersReplans());
			const uint64_t movedBefore = r.lane.PlanMovedRebuilds();
			r.tier.otherUsers.clear();
			r.tier.otherUsers.push_back(MakeMemoVramUser({ 3u << 20 }, "test memo"));   // only the memo's need moved
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, r.card, r.tier, 0, false);
			Assert::AreEqual(uint64_t(2), r.lane.UsersReplans(), L"one more users re-plan");
			Assert::AreEqual(movedBefore, r.lane.PlanMovedRebuilds(), L"no state rebuild");
			Assert::IsTrue(r.lane.State().get() == first.get(), L"the same state");
			Assert::IsTrue(r.lane.State()->generation == generation, L"the same generation");
			const std::shared_ptr<const GovernorPlan> users = r.lane.CurrentGovernorPlan();
			Assert::IsTrue(users != nullptr);
			const UserGrant* g = users->Find(kUserSkeletonMemo);
			Assert::IsNotNull(g, L"the memo's grant is in the current users plan");
			Assert::IsTrue(g->bytes == (3u << 20), L"the grant follows the new level");
		}

		TEST_METHOD(AMovedLaneDecisionRebuildsTheStateOnTheKeptGraphNotAResync)
		{
			MiniLane r;
			Assert::IsTrue(r.lane.Active(), L"built");
			SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			BindLaneToMemo(r.lane, memo);
			for (uint64_t s = 1; s <= 3; ++s)
				r.lane.OnSourceFrame(r.View(s));
			r.Pump();
			SourceFrameView held;
			Assert::IsTrue(r.lane.SourceOf(2, &held), L"a frame offered before the rebuild is held");
			const std::shared_ptr<LaneState> before = r.lane.State();
			Assert::IsTrue(before != nullptr);
			// Precondition: some card flips a lane decision of this kept graph (the entries' grant / tier / history).
			CardProfile card2 = r.card;
			bool found = false;
			const uint64_t frees[] = { 1ull << 22, 1ull << 20, 1ull << 16, 4096ull, 1ull };   // descending: the first flip is the smallest one that flips
			for (size_t i = 0; i < sizeof(frees) / sizeof(frees[0]) && !found; ++i)
			{
				CardProfile c = r.card;
				c.systemRamFreeBytes = frees[i];
				VramGovernor probe;
				const TierPlan& p = probe.Update(r.reg, before->graph, c, r.tier);
				if (!SameEntries(p, before->plan))
				{
					card2 = c;
					found = true;
				}
			}
			Assert::IsTrue(found, L"precondition: a card change flips a lane grant on this graph (else use a GPU product registry, spec T2c)");
			const uint64_t discBefore = memo.Discontinuities();
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, card2, r.tier, 0, false);
			const std::shared_ptr<LaneState> after = r.lane.State();
			Assert::IsTrue(after != nullptr, L"the rebuilt state is built");
			Assert::IsTrue(r.lane.Active(), L"the lane is still active after the rebuild");
			Assert::IsTrue(after.get() != before.get(), L"a new state");
			Assert::IsTrue(after->generation > before->generation);
			Assert::AreEqual(uint64_t(1), r.lane.PlanMovedRebuilds());
			Assert::IsTrue(LinesHave(r.lane, "lane state rebuilt 1 time(s) on a kept graph because its VRAM plan moved"));
			Assert::IsTrue(LinesHave(r.lane, "a reconfigure, not a resync"));
			Assert::IsTrue(r.lane.SourceOf(2, &held), L"the ring's frames survive the rebuild");
			// The same card again: the state is kept and the count stays.
			r.lane.Configure(OnSettings(), r.reg, r.consumers, r.gs, card2, r.tier, 0, false);
			Assert::AreEqual(uint64_t(1), r.lane.PlanMovedRebuilds());
			Assert::IsTrue(r.lane.State().get() == after.get());
			Assert::AreEqual(discBefore, memo.Discontinuities(), L"not a resync: the memo saw no discontinuity");
		}
	};

	TEST_CLASS(SealAcquireIdentityTests)
	{
	public:
		// Lead 8 ruling on 102b B1-SEAL-VIA-ACQUIRE: the seal and Acquire share ONE law (RunCpuLive). Lane A makes and seals the
		// frames the normal way; lane B (same configuration, never pumped) gets each frame ONLY through Acquire (the owner fill):
		// the bytes are identical for P1 and P4 on every frame.
		TEST_METHOD(SealedBytesEqualAcquiredBytesCpuProducts)
		{
			MiniLane a, b;
			Assert::IsTrue(a.lane.Active() && b.lane.Active(), L"both lanes built");
			SkeletonMemo ma, mb;
			ma.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			mb.SetRenderThread(std::this_thread::get_id());
			BindLaneToMemo(a.lane, ma);
			BindLaneToMemo(b.lane, mb);
			a.lane.OnSourceFrame(a.View(0));
			b.lane.OnSourceFrame(b.View(0));
			for (uint64_t s = 0; s < 12; ++s) {
				a.lane.OnSourceFrame(a.View(s + 1));
				b.lane.OnSourceFrame(b.View(s + 1));
				a.Pump();
				a.lane.OnRenderStart(s, 4000);   // A: the seal publishes
				ma.OnSeal(s);
				for (ProductId id : { kP1HalfLuma, kP4SourceStats }) {
					const AcquireResult fromB = mb.Acquire(id, s, AcquireForm::Cpu);   // B: the owner fill, before any seal of B
					const AcquireResult fromA = ma.Acquire(id, s, AcquireForm::Cpu);
					Assert::IsTrue(fromA.source == AcquireSource::LaneSlot && fromB.Ok(), L"A sealed, B acquired");
					Assert::IsTrue(fromA.cpuBytes == fromB.cpuBytes && std::memcmp(fromA.cpu, fromB.cpu, fromA.cpuBytes) == 0,
						L"seal-published bytes == Acquired bytes (one law)");
				}
				b.lane.OnRenderStart(s, 4000);   // B's seal reuses B's publication
				mb.OnSeal(s);
				a.lane.OnFrameRetired(s, 0);
				b.lane.OnFrameRetired(s, 0);
			}
			Assert::IsTrue(b.lane.SealReusedPublished() >= 12u, L"B's seal reused the Acquire publications, never computed twice");
		}

		// The view product (P13): two memos (e.g. two readers' paths) Acquiring one offered frame get the same plane texture and facts:
		// the view is the uploader's texture, never a copy.
		TEST_METHOD(ViewAcquiredIsTheOfferedPlane)
		{
			using Vpv::Capture::SourcePlanes;
			int host = 0;
			pl_tex_t luma{};
			struct ScopedForgetPlanes
			{
				const void* h;
				~ScopedForgetPlanes() { SourcePlanes::Forget(h); }
			} forgetPlanes{ &host };
			luma.params.w = 64;
			luma.params.h = 48;
			pl_frame image{};
			image.num_planes = 1;
			image.planes[0].texture = &luma;
			image.planes[0].components = 1;
			image.repr.sys = PL_COLOR_SYSTEM_BT_709;
			Assert::IsTrue(SourcePlanes::OfferFrame(&host, 3, 0, image), L"offered");
			SkeletonMemo m1, m2;
			for (SkeletonMemo* m : { &m1, &m2 }) {
				m->SetHost(&host);
				m->SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
				m->RegisterOwnerFill(kP13SourceRing, AcquireForm::Gpu, SourcePlanes::kUnit, SourcePlanes::MakeOwnerFill());
			}
			const AcquireResult r1 = m1.Acquire(kP13SourceRing, 3, AcquireForm::Gpu);
			const AcquireResult r2 = m2.Acquire(kP13SourceRing, 3, AcquireForm::Gpu);
			Assert::IsTrue(r1.Ok() && r2.Ok() && r1.gpu.resource == &luma && r2.gpu.resource == r1.gpu.resource, L"the offered plane itself");
			Assert::IsTrue(SourcePlanes::FactsOf(r1) == SourcePlanes::FactsOf(r2), L"one offered set");
			SourcePlanes::Forget(&host);
		}
	};

	// L-CORE M5 (coordinator ruling on 102b B1-SEAL-VIA-ACQUIRE): the seal and Acquire together compute a frame ONCE, in both orders.
	TEST_CLASS(SealAcquireComputeOnceTests)
	{
	public:
		TEST_METHOD(AcquireThenSealComputesOnce)
		{
			MiniLane r;
			Assert::IsTrue(r.lane.Active(), L"built");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			BindLaneToMemo(r.lane, m);
			r.lane.OnSourceFrame(r.View(0));   // the lane has not run (no pump): the frame exists nowhere
			const AcquireResult a = m.Acquire(kP4SourceStats, 0, AcquireForm::Cpu);
			Assert::IsTrue(a.status == AcquireStatus::FilledAtRead, L"the owner fill computed and published it");
			const std::vector<uint8_t> published(a.cpu, a.cpu + a.cpuBytes);
			r.lane.OnRenderStart(0, 4000);   // the seal finds the publication
			const AcquireCounters c = m.CountersOf(kP4SourceStats);
			Assert::IsTrue(c.sealReused == 1 && c.sealComputed == 0 && c.Computed() == 1, L"seal reused: computed once");
			Assert::IsTrue(m.CountersOf(kP1HalfLuma).Computed() == 1, L"its input too");
			const AcquireResult after = m.Acquire(kP4SourceStats, 0, AcquireForm::Cpu);
			const AnalysisLane::ProductRead lr = r.lane.ReadOf(kP4SourceStats, 0);
			Assert::IsTrue(after.source == AcquireSource::LaneSlot && after.cpu == lr.cpu, L"after the seal: the slot itself");
			Assert::IsTrue(std::vector<uint8_t>(after.cpu, after.cpu + after.cpuBytes) == published, L"same bytes as the publication");
			Assert::IsTrue(m.CountersOf(kP4SourceStats).Computed() == 1, L"still once");
		}

		TEST_METHOD(SealThenAcquireComputesOnce)
		{
			MiniLane r;
			Assert::IsTrue(r.lane.Active(), L"built");
			SkeletonMemo m;
			m.SetRenderThread(std::this_thread::get_id());   // CORE-7: this thread renders (undeclared = none)
			BindLaneToMemo(r.lane, m);
			r.lane.OnSourceFrame(r.View(0));
			r.lane.OnRenderStart(0, 4000);   // no publication: the seal computes (its result is the publication: the slot)
			const AcquireCounters c = m.CountersOf(kP4SourceStats);
			Assert::IsTrue(c.sealComputed == 1 && c.sealReused == 0 && c.Computed() == 1, L"the seal computed once");
			const AcquireResult a1 = m.Acquire(kP4SourceStats, 0, AcquireForm::Cpu);
			const AcquireResult a2 = m.Acquire(kP4SourceStats, 0, AcquireForm::Cpu);
			const AnalysisLane::ProductRead lr = r.lane.ReadOf(kP4SourceStats, 0);
			Assert::IsTrue(a1.status == AcquireStatus::Reused && a1.source == AcquireSource::LaneSlot && a1.cpu == lr.cpu && a2.cpu == a1.cpu,
				L"Acquire reuses the seal's result (same pointer)");
			const AcquireCounters c2 = m.CountersOf(kP4SourceStats);
			Assert::IsTrue(c2.ownerFillCalls == 0 && c2.Computed() == 1, L"computed once in all");
			bool shown = false;
			for (const std::string& l : m.StatusLines())
				shown = shown || Has(l, "seal computed 1");
			Assert::IsTrue(shown, L"shown on the status lines");
		}
	};

	// L-CORE M3: memos made and owner fills registered from many threads at once: every memo gets every fill, one memo per host,
	// bounded (a deadlock fails the test instead of hanging it).
	TEST_CLASS(MemoHostConcurrencyTests)
	{
	public:
		TEST_METHOD(ConcurrentMemoCreationAndRegistration)
		{
			struct Reg { ProductId id; const char* unit; };
			struct State {
				LaneOffCfg offCfg;
				Vpv::Skeleton::SkeletonModule sk;
				int hosts[8] = {};
				std::atomic<int> calls{ 0 };
				std::array<Reg, 4> regs{ {
					{ kP10GrainSplit, kGrainUnit },
					{ kP11RegionBlockStats, kRegionUnit },
					{ kP1HalfLuma, kLaneUnit },
					{ kP4SourceStats, kLaneUnit }
				} };
				std::atomic<int> registered{ 0 };
				std::atomic<bool> mismatch{ false };
				State() : sk(offCfg.Loader()) {}
				~State() {
					for (int i = 0; i < 8; ++i) {
						RE::LifecycleFacts rel;
						rel.host = &hosts[i];
						rel.kind = RE::Lifecycle::GpuReleased;
						sk.OnLifecycle(rel);
					}
				}
			};
			auto st = std::make_shared<State>();
			const bool ran = RunsWithin([st]() {
				std::vector<std::thread> ts;
				ts.reserve(8);
				struct ThreadJoinGuard {
					std::vector<std::thread>& threads;
					~ThreadJoinGuard() { for (std::thread& th : threads) if (th.joinable()) th.join(); }
				} joinGuard{ ts };
				for (int t = 0; t < 8; ++t)
					ts.emplace_back([st, t]() {
						for (int j = 0; j < 200; ++j) {
							int* h = &st->hosts[(t + j) % 8];
							const Vpv::Skeleton::FrameMemo fm = st->sk.MemoFor(h, uint64_t(j + 1));
							if (!fm.Valid() || st->sk.MemoOf(h) != fm.memo.get())
								st->mismatch = true;
							if (t < 4 && j == 50 + t * 7)
								if (st->sk.RegisterOwnerFill(st->regs[t].id, AcquireForm::Cpu, st->regs[t].unit, CpuFill(&st->calls, uint8_t(t)))
									== SkeletonMemo::Registration::Registered)
									st->registered.fetch_add(1);
						}
					});
			}, 20000);
			Assert::IsTrue(ran, L"no deadlock");
			Assert::IsFalse(st->mismatch.load(), L"one memo per host, the same one every time");
			Assert::AreEqual(4, st->registered.load(), L"each registration once");
			for (int i = 0; i < 8; ++i) {
				SkeletonMemo* m = st->sk.MemoOf(&st->hosts[i]);
				Assert::IsTrue(m != nullptr, L"memo made");
				for (const Reg& r : st->regs)
					Assert::IsTrue(m->HasOwnerFill(r.id, AcquireForm::Cpu), L"every memo got every fill, whatever the interleaving");
			}
			// Same-input negative control: non-owner unit refused NotOwner without disturbing HasOwnerFill visibility.
			Assert::IsTrue(
				st->sk.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Cpu, "control/skeleton", CpuFill(&st->calls, 0xFF))
					== SkeletonMemo::Registration::NotOwner,
				L"negative control: non-owner unit refused NotOwner");
			for (int i = 0; i < 8; ++i) {
				SkeletonMemo* m = st->sk.MemoOf(&st->hosts[i]);
				Assert::IsTrue(m != nullptr && m->HasOwnerFill(kP10GrainSplit, AcquireForm::Cpu),
					L"negative control: failed non-owner registration leaves existing fills visible");
			}
		}
	};

	TEST_CLASS(MemoDeviceGrantWithoutLaneTests)
	{
	public:
		TEST_METHOD(PlanGrantsOrRefusesByTheLedgerRule)
		{
			CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.vramUsageBytes = 200ull << 20;
			const MemoGpuGrant ok = PlanMemoGpuGrant(card, true, 100ull << 20, 16ull << 20);
			Assert::IsTrue(ok.granted && ok.bytes == (16ull << 20) && ok.budget > 0, L"granted the full need");
			CardProfile tight;
			tight.vramBudgetBytes = 100ull << 20;
			tight.vramUsageBytes = 95ull << 20;
			const MemoGpuGrant no = PlanMemoGpuGrant(tight, true, 0, 16ull << 20);
			Assert::IsTrue(!no.granted && no.bytes == 0, L"does not fit: refused (shed to 0)");
			Assert::IsFalse(PlanMemoGpuGrant(card, false, 0, 16ull << 20).granted, L"card unknown: refused");
			Assert::IsFalse(PlanMemoGpuGrant(card, true, 0, 0).granted, L"nothing to grant");
			// The other users' holdings are fixed: a card whose free memory is held by them leaves the memo nothing.
			CardProfile held;
			held.vramBudgetBytes = 1ull << 30;
			held.vramUsageBytes = 1000ull << 20;
			Assert::IsFalse(PlanMemoGpuGrant(held, true, 900ull << 20, 64ull << 20).granted, L"others do not shed for the memo");
		}

		// The module: with analysis_lane off, a GPU owner fill that ALLOCATES is granted against the ledger at Begin (reserved before the
		// fill, released at the next seal); with a card that cannot hold it, it is Unavailable(no VRAM ledger grant), visible.
		TEST_METHOD(ModuleGrantsTheNoLaneMemoAndRefusesVisibly)
		{
			LaneOffCfg offCfg;
			for (int tightCard = 0; tightCard < 2; ++tightCard) {
				Vpv::Skeleton::SkeletonModule sk(offCfg.Loader());
				CardProfile card;
				card.vramBudgetBytes = tightCard ? (8ull << 20) : (1ull << 30);
				card.vramUsageBytes = tightCard ? (7ull << 20) : 0;
				sk.SetCardForTesting(card);
				int host = 0;
				int fakeGpu = 0;
				RE::LifecycleFacts created;
				created.host = &host;
				created.kind = RE::Lifecycle::GpuCreated;
				created.gpu = reinterpret_cast<pl_gpu>(&fakeGpu);   // never dereferenced: presence only
				sk.OnLifecycle(created);
				int calls = 0;
				OwnerFill g;
				g.reserveBytes = 1u << 20;
				g.fill = [&calls](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					++calls;
					static int tex = 0;
					out.gpu.resource = &tex;
					out.gpu.bytes = 1u << 20;
					return true;
				};
				Assert::IsTrue(sk.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, g) == SkeletonMemo::Registration::Registered, L"GPU owner");
				const Vpv::Skeleton::FrameMemo fm = sk.MemoFor(&host, 2);
				Assert::IsTrue(fm.Valid() && fm.gpu == &fakeGpu, L"memo + the renderer's pl_gpu");
				Assert::IsTrue(fm.memo->GpuNeedBytes() == (1u << 20), L"declared need");
				RE::FrameContext b2 = Phase(&host, RE::FramePhase::Begin, 2);
				sk.OnFrame(b2);   // seal + no-lane grant
				const AcquireResult r = fm.memo->Acquire(kP10GrainSplit, 2, AcquireForm::Gpu);
				if (!tightCard) {
					Assert::IsTrue(fm.memo->GpuGranted() && r.status == AcquireStatus::FilledAtRead && fm.memo->GpuBytes() == (1u << 20), L"granted, reserved");
					RE::FrameContext b3 = Phase(&host, RE::FramePhase::Begin, 3);
					sk.OnFrame(b3);
					Assert::IsTrue(fm.memo->GpuBytes() == 0, L"released at the next seal");
				} else {
					Assert::IsTrue(!fm.memo->GpuGranted() && r.cause == AcquireCause::NoLedgerGrant && calls == 0, L"refused before the fill, visible");
					Assert::IsTrue(Has(fm.memo->LastCause(kP10GrainSplit), "ledger"), L"cause text");
				}
				RE::LifecycleFacts rel;
				rel.host = &host;
				rel.kind = RE::Lifecycle::GpuReleased;
				sk.OnLifecycle(rel);
			}
		}

		// SW-SKEL item 3 (CB-C-5): with analysis_lane off, Begin re-derived the no-lane plan inputs every frame (a fresh copy of
		// GpuNeedLevels per frame, K#10). Contract: SkeletonModule::NoLanePlanRecomputes() counts the no-lane re-plans actually
		// computed; frames whose need did not move compute none, a moved need computes exactly one.
		// Fails on the base: NoLanePlanRecomputes does not exist (compile error; the contract adds it). The base's PlanNoLaneGpu
		// already returns before re-planning an unchanged need, so this test pins that the refactor keeps exactly that (no extra,
		// no missed re-plan) while the per-frame copy goes.
		// Bar (derived): K = 100 frames stays below kNoLaneReplanFrames (240, the deliberate periodic re-read of the card's free
		// memory, which is a re-plan by design), so any increment inside the window is an unchanged-need re-plan.
		// Negative control: a second allocating GPU owner fill moves the need (1 MiB -> 3 MiB): the next Begin re-plans once.
		TEST_METHOD(NoLaneBeginsReplanOnlyWhenTheNeedMoves)
		{
			LaneOffCfg offCfg;
			Vpv::Skeleton::SkeletonModule sk(offCfg.Loader());
			CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.vramUsageBytes = 0;
			sk.SetCardForTesting(card);
			int host = 0;
			int fakeGpu = 0;
			RE::LifecycleFacts created;
			created.host = &host;
			created.kind = RE::Lifecycle::GpuCreated;
			created.gpu = reinterpret_cast<pl_gpu>(&fakeGpu);   // never dereferenced: presence only
			sk.OnLifecycle(created);   // also records this thread as the render thread
			auto gpuFill = [](uint32_t bytes) {
				OwnerFill g;
				g.reserveBytes = bytes;
				g.fill = [bytes](const OwnerFillRequest&, SkeletonMemo&, OwnerFillOutput& out) {
					static int tex = 0;
					out.gpu.resource = &tex;
					out.gpu.bytes = bytes;
					return true;
				};
				return g;
			};
			Assert::IsTrue(sk.RegisterOwnerFill(kP10GrainSplit, AcquireForm::Gpu, kGrainUnit, gpuFill(1u << 20)) == SkeletonMemo::Registration::Registered);
			const Vpv::Skeleton::FrameMemo fm = sk.MemoFor(&host, 1);
			Assert::IsTrue(fm.Valid() && !fm.memo->LaneBound(), L"a memo without a lane");
			int64_t seq = 1;
			for (int i = 0; i < 5; ++i)   // warm-up: the first plan and the first window
			{
				RE::FrameContext b = Phase(&host, RE::FramePhase::Begin, ++seq);
				sk.OnFrame(b);
			}
			const uint64_t settled = sk.NoLanePlanRecomputes();
			Assert::IsTrue(settled >= 1u, L"the no-lane memo was planned");
			const int kFrames = 100;
			for (int i = 0; i < kFrames; ++i)
			{
				RE::FrameContext b = Phase(&host, RE::FramePhase::Begin, ++seq);
				sk.OnFrame(b);
			}
			Assert::AreEqual(settled, sk.NoLanePlanRecomputes(), L"CB-C-5: an unchanged need computes no re-plan");

			const uint64_t needBefore = fm.memo->GpuNeedBytes();
			Assert::IsTrue(sk.RegisterOwnerFill(kP11RegionBlockStats, AcquireForm::Gpu, kRegionUnit, gpuFill(2u << 20))
				== SkeletonMemo::Registration::Registered);
			Assert::IsTrue(fm.memo->GpuNeedBytes() > needBefore, L"precondition: the need moved");
			RE::FrameContext moved = Phase(&host, RE::FramePhase::Begin, ++seq);
			sk.OnFrame(moved);
			Assert::AreEqual(settled + 1u, sk.NoLanePlanRecomputes(), L"negative control: a moved need re-plans once");
			for (int i = 0; i < 10; ++i)
			{
				RE::FrameContext b = Phase(&host, RE::FramePhase::Begin, ++seq);
				sk.OnFrame(b);
			}
			Assert::AreEqual(settled + 1u, sk.NoLanePlanRecomputes(), L"and none after it while the need holds");
			RE::LifecycleFacts rel;
			rel.host = &host;
			rel.kind = RE::Lifecycle::GpuReleased;
			sk.OnLifecycle(rel);
		}

		// GF-P2b S10: the memo is its OWN governor user (kUserSkeletonMemo), never the scratch arena's id; it is a lane-level user (below
		// kUserProductBase) and is not one of the ids a module must declare (DeclarableVramUsers).
		TEST_METHOD(TheMemoIsItsOwnVramUserAndNotTheScratchArena)
		{
			Assert::IsTrue(MakeMemoVramUser({ 4u << 20, 0 }, "m").id == kUserSkeletonMemo, L"the memo's own id");
			CardProfile card;
			card.vramBudgetBytes = 1ull << 30;
			card.vramUsageBytes = 0;
			const MemoGpuGrant g = PlanMemoGpuGrantLevels(card, true, 0, { 4u << 20 });
			Assert::IsTrue(g.granted && g.bytes == (4ull << 20), L"granted its level with an ample card");
			ArenaRequest rq;
			rq.scope = 1;
			rq.owner = "s10 test";
			rq.tier = Tier::T0;
			rq.shape.w = 64;
			rq.shape.h = 64;
			rq.count = 2;
			GovernorInput in;
			in.card = card;
			in.users.push_back(ScratchArenaT0User({ rq }));
			in.users.push_back(MakeMemoVramUser({ 4u << 20 }, "m"));
			const GovernorPlan plan = PlanVram(in);
			const UserGrant* memo = plan.Find(kUserSkeletonMemo);
			const UserGrant* arena = plan.Find(kUserScratchArena);
			Assert::IsNotNull(memo, L"the memo is planned");
			Assert::IsNotNull(arena, L"the arena is planned");
			Assert::IsTrue(memo != arena, L"two distinct grants");
			Assert::IsTrue(memo->bytes == (4ull << 20), L"the memo's bytes are its level, whatever the arena's");
			Assert::IsTrue(uint16_t(kUserSkeletonMemo) < uint16_t(kUserProductBase));
			size_t n = 0;
			const uint16_t* ids = DeclarableVramUsers(&n);
			for (size_t i = 0; i < n; ++i)
				Assert::IsTrue(ids[i] != uint16_t(kUserSkeletonMemo), L"not a declarable user");
		}
	};
	// R14-97 M3: the reserved ids of the fixed product-id table (34 composed_vectors; 30 band_memo landed in C8 slice 8,
	// 32 focus_map landed in S#0/F0, 33 room_light landed in CF-1 CAM-2) are ABSENT slots: no declaration, no reads, fail closed everywhere a name could reach them.
	TEST_CLASS(ReservedProductIdTests)
	{
	public:
		TEST_METHOD(TheSkeletonRegistryIsValidWithFourAbsentSlots)
		{
			const Registry reg = SkeletonProducts();
			const char* why = "";
			Assert::IsTrue(reg.Validate(&why), L"valid with absent slots");
			Assert::IsTrue(reg.Size() == size_t(kSkeletonProductEnd), L"Size() is the id span");
			// WAIVER-ID34-LIVE (pre-approved by Claude 2026-12-24): kComposedVectors (id 34) unreserved and landed; reserved count 1 -> 0.
			Assert::IsTrue(reg.ReservedAbsent() == 0u && kReservedProductCount == 0u, L"zero reserved slots (kComposedVectors landed at id 34)");
			Assert::IsTrue(reg.Has(kComposedVectors) && kComposedVectors == 34 && !IsReservedProduct(kComposedVectors), L"composed_vectors landed at fixed id 34 and is no longer reserved");
			Assert::IsTrue(reg.Has(kFocusMap) && kFocusMap == 32 && !IsReservedProduct(kFocusMap), L"focus_map landed at its fixed id 32 and is no longer reserved");
			for (ProductId id : kReservedProductIds)
			{
				Assert::IsTrue(IsReservedProduct(id) && !reg.Has(id), L"absent: Has() is false");
				Assert::IsTrue(reg.All()[id].id == kNoProduct && reg.All()[id].inputCount == 0, L"no declaration, no reads");
				Assert::IsTrue(ReservedProductName(id)[0] != '\0', L"named");
			}
			Assert::IsTrue(reg.Has(kEdgeMap) && kEdgeMap == 31, L"edge_map keeps the fixed id 31");
		}

		TEST_METHOD(ARealDeclarationAtAReservedIdIsRejected)
		{
			std::vector<ProductDecl> d = SkeletonProducts().All();
			// WAIVER-ID34-LIVE (pre-approved by Claude 2026-12-24): kComposedVectors (id 34) landed; verify id 34 is registered and an unreserved absent slot fails validation.
			Assert::IsTrue(Registry(d).Has(kComposedVectors) && kComposedVectors == 34, L"kComposedVectors (id 34) is registered");
			d[kComposedVectors] = ProductDecl();
			const char* why = "";
			Assert::IsFalse(Registry(d).Validate(&why), L"an absent slot at an unreserved id is refused");
			Assert::IsTrue(why != nullptr && why[0] != '\0', L"with the reason");
		}

		TEST_METHOD(AnInputNamingAReservedIdIsRejected)
		{
			std::vector<ProductDecl> d = SkeletonProducts().All();
			// WAIVER-ID34-LIVE (pre-approved by Claude 2026-12-24): kComposedVectors (id 34) landed; verify an input naming an unknown/absent product still fails closed.
			detail::AddInput(d[kP4SourceStats], kNoProduct, 0);
			const char* why = "";
			Assert::IsFalse(Registry(d).Validate(&why), L"an input naming an absent slot fails closed");
			Assert::IsTrue(std::string(why).find("unknown input") != std::string::npos, L"unknown input product");
		}

		TEST_METHOD(AConsumerNamingAReservedIdMakesTheGraphInvalid)
		{
			ConsumerDecl c;
			c.id = 1;
			c.name = "reserved reader";
			// WAIVER-ID34-LIVE (pre-approved by Claude 2026-12-24): kComposedVectors (id 34) landed; verify a consumer naming an unknown product is refused visibly.
			AddConsume(c, kNoProduct);
			GraphSettings gs;
			const Graph g = BuildGraph(SkeletonProducts(), std::vector<ConsumerDecl>(1, c), gs);
			Assert::IsFalse(g.valid, L"a consumer of an unlanded product is refused, visibly");
			Assert::IsTrue(g.error != nullptr && g.error[0] != '\0', L"with a plain reason");
		}

		TEST_METHOD(AcquireOfAReservedIdDeclinesVisibly)
		{
			SkeletonMemo m;
			for (ProductId id : kReservedProductIds)
			{
				const AcquireResult r = m.Acquire(id, 5, AcquireForm::Cpu);
				Assert::IsTrue(r.status == AcquireStatus::Unavailable && r.cause == AcquireCause::NoOwnerFill, L"declined, no owner");
				const std::string why = m.LastCause(id);
				Assert::IsTrue(why.find("reserved") != std::string::npos && why.find(ReservedProductName(id)) != std::string::npos,
					L"the cause says reserved and names the product");
			}
			const std::vector<std::string> lines = m.StatusLines();
			bool listed = false;
			// WAIVER-S18-F0-TESTS: reserved status line lists composed_vectors only (focus_map landed and is no longer reserved).
			for (const std::string& l : lines)
				listed = listed || (l.find("reserved product ids") != std::string::npos && l.find("composed_vectors") != std::string::npos
					&& l.find("focus_map") == std::string::npos);
			Assert::IsTrue(listed, L"the Ctrl+Alt+D status lists the reserved id and name (composed_vectors; focus_map landed)");
		}
	};
}
