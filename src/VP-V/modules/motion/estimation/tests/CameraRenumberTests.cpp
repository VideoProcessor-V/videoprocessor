// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// GEM-127 (CAM-LINK-LIFECYCLE, MUST-4), TEST FIRST (lead20/plan-CE-gemini-packages.md s2): when the source sequence is RENUMBERED (the
// engine's field era, the one vectors-valid epoch, changes and the frame numbers restart lower), the three per-link latches must not hold
// the camera on the old numbering:
//   (1) the worker's render position (CameraFitWorker::Tick only moves it forward): the AHEAD FIT must judge new-era frames on time again;
//   (2) the on-time seal marks (m_onTimeMark / m_retired): the LAG-BRIDGE seal of a new-era frame must run (not be skipped or judged by an
//       old-era mark), from the FIRST frame of the new era;
//   (3) the label fill's floor (CameraLabelFill::OnFrameStart only raises it): P8 GAP WORK must resume for the new numbering.
// Plus a 10 000-reset run of (1) and (2) with nothing in flight (deterministic). These tests FAIL on the code before the GEM-127 fix, by design. CPU only.
#include "CameraLinkTestSupport.h"
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/AheadFlow.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <d3d11.h>
#include <libplacebo/d3d11.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <chrono>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		using CameraLinkTest::Rig;

		struct WarpTestDevice
		{
			pl_log log = nullptr;
			pl_d3d11 d3d11 = nullptr;

			static void OnPlLog(void* priv, enum pl_log_level level, const char* msg)
			{
				if (!priv || !msg || level > PL_LOG_WARN)
					return;
				auto* out = static_cast<std::string*>(priv);
				*out += msg;
				*out += '\n';
			}

			~WarpTestDevice()
			{
				CaptureLog(nullptr);
				if (d3d11)
					pl_d3d11_destroy(&d3d11);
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
				d3d11 = pl_d3d11_create(log, &dp);
				return d3d11 != nullptr;
			}

			void CaptureLog(std::string* sink)
			{
				if (!log)
					return;
				pl_log_params lp{};
				if (sink)
				{
					lp.log_level = PL_LOG_WARN;
					lp.log_cb = &OnPlLog;
					lp.log_priv = sink;
				}
				else
				{
					lp.log_level = PL_LOG_NONE;
				}
				pl_log_update(log, &lp);
			}

		};

		void AssertCleanLibplaceboLog(const std::string& log, const std::string& context = std::string())
		{
			std::string remaining;
			std::istringstream lines(log);
			for (std::string entry; std::getline(lines, entry);)
			{
				while (!entry.empty() && (entry.back() == '\r' || entry.back() == ' '))
					entry.pop_back();
				static const std::string slow = "(slow!)";
				const bool isSlow = entry.compare(0, 6, "Spent ") == 0 && entry.find(" ms ") != std::string::npos &&
					entry.size() >= slow.size() && entry.compare(entry.size() - slow.size(), slow.size(), slow) == 0;
				if (!isSlow)
					remaining += entry + "\n";
			}
			const std::string message = (context.empty() ? std::string() : context + ": ") +
				"libplacebo logged a warning or error: " + remaining;
			Assert::IsTrue(remaining.empty(), std::wstring(message.begin(), message.end()).c_str());
		}

		// An engine whose field era (the vectors-valid epoch) the test moves; no field, no seed, no flow (the ahead source is a stub).
		struct EraEngine : VpMotion::IVectorEngine
		{
			std::atomic<uint64_t> era{ 1 };
			uint64_t LatestVerifiedFieldSeq() const override { return 0; }
			uint64_t FieldEra() const override { return era.load(std::memory_order_acquire); }
			bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
			float FieldScale() const override { return 1.0f; }
			bool SeedFieldOf(uint64_t, VpMotion::SeedField& out) const override { out = VpMotion::SeedField(); return false; }
			bool GlobalFromEngine() const override { return false; }
			bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
			bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
			bool FlowIsCpuResident() const override { return false; }
			bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
			void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
		};

		VpSkeleton::LaneLeaseSource SourceOf(Rig& r)
		{
			VpSkeleton::SlotTable* t = r.table.get();
			VpSkeleton::CpuBuffers* b = r.bytes.get();
			VpIndicator::Indicator* i = r.indicator.get();
			return [t, b, i]() { return VpSkeleton::LaneLease::Borrow(t, b, i); };
		}

		std::shared_ptr<CameraLink::FieldCopy> AheadField(uint64_t seq, double tx)
		{
			auto c = std::make_shared<CameraLink::FieldCopy>(*CameraLinkTest::PanJob(seq, tx).field);
			c->origin = CameraLink::FieldOrigin::Ahead;
			return c;
		}

		// The core in ahead mode (the ahead fit needs the worker thread; every test waits for it to be idle before it reads): the bridge rig, an on-time target the test can swap (a renumbered lane), the
		// era engine. The store knows frames 1..32.
		struct AheadCore
		{
			// P-CAMERA-ACQUIRE Addendum 2: the P7 slot carries the record's blocks, so both lanes are sized for the ahead fields' picture.
			Rig bridge{ 2, CameraLinkTest::SynthDims() };
			mutable std::mutex onTimeMu;
			std::shared_ptr<Rig> onTime{ std::make_shared<Rig>(2, CameraLinkTest::SynthDims()) };
			uint64_t onTimeGen = 1;
			FrameAnalysis::Store store;
			EraEngine engine;
			std::unique_ptr<CameraLink::CameraLinkCore> core;

			AheadCore()
			{
				for (uint64_t seq = 1; seq <= 32; ++seq)
				{
					FrameAnalysis::Identity id;
					id.seq = seq;
					id.width = 64;
					id.height = 36;
					store.Begin(id, FrameAnalysis::kCamera);
				}
				core.reset(new CameraLink::CameraLinkCore(store));
				CameraLink::CameraLinkSettings s;
				s.p7Wanted = true;
				s.aheadFit = true;
				core->OnSettings(s);
				core->SetEngine(&engine);
				core->SetAheadSource([](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; },
					CameraLink::PairFactsProvider());
				core->AttachOnTime([this]() {
					std::shared_ptr<Rig> snap;
					uint64_t gen = 0;
					{
						std::lock_guard<std::mutex> lk(onTimeMu);
						snap = onTime;
						gen = onTimeGen;
					}
					VpSkeleton::LaneLease l;
					if (snap)
					{
						l.hold = snap;
						l.table = snap->table.get();
						l.bytes = snap->bytes.get();
						l.indicator = snap->indicator.get();
						l.generation = gen;
					}
					return l;
				}, "test lane");
				core->AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
			}

			~AheadCore()
			{
				if (core)
					core->DetachGraph();
			}

			void Frame(uint64_t seq)
			{
				CameraLink::FramePhaseFacts f;
				f.seq = f.renderSeq = seq;
				core->OnFrameStart(f);
			}

			// The renumber: the engine's epoch moves and the on-time lane is a new one (its slots hold nothing of the old numbering).
			void RenumberWithoutDrain()
			{
				++engine.era;
				auto next = std::make_shared<Rig>(2, CameraLinkTest::SynthDims());
				{
					std::lock_guard<std::mutex> lk(onTimeMu);
					onTime = std::move(next);
					++onTimeGen;
				}
			}

			void Renumber()
			{
				if (core && core->Worker())
					core->Worker()->WaitIdle();
				RenumberWithoutDrain();
			}

			uint64_t BridgeSeals() const { return core->Counters().sealedOk.load() + core->Counters().sealedLate.load() - core->Counters().onTimeSealed.load(); }
		};

		// A link that has a usable record for every frame (the fill reads only the record from it; the field comes from the product).
		struct AnyRecordLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> rec;
			AnyRecordLink()
			{
				auto r = std::make_shared<CameraModel::CameraMotion>();
				r->valid = true;
				r->reason = CameraModel::Reason::Ok;
				r->confidence = 0.9;
				// P-CAMERA-ACQUIRE Addendum 2: P8 takes the record WITH its blocks from the P7 slot (a slot record without blocks is counted
				// absent), so the record carries the label grid of the fields it is published with (PanJob: CameraSynth::Grid4K).
				const CameraSynth::GridSpec g = CameraSynth::Grid4K();
				auto b = std::make_shared<CameraModel::BlockData>();
				b->gridW = g.w;
				b->gridH = g.h;
				b->blockSize = g.blockSize;
				b->label.assign(static_cast<size_t>(g.w) * static_cast<size_t>(g.h), uint8_t(CameraModel::Label::Camera));
				r->blocks = b;
				rec = r;
			}
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return rec; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override { return rec; }
			bool FitEntryOf(uint64_t, std::shared_ptr<const CameraModel::CameraMotion>& out) const override { out = rec; return true; }
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView&) override { return false; }
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }
		};

		struct CountingDevice : CameraLink::ILabelDevice
		{
			std::vector<uint64_t> seqs;
			uint64_t next = 0;
			bool Produce(const CameraModel::CameraMotion&, const CameraLink::FieldCopy* f, CameraLink::LabelTarget) override
			{
				seqs.push_back(next);
				return f != nullptr;
			}
			pl_tex TextureOf(CameraLink::LabelTarget) const override { return nullptr; }
		};

		// Publish P7(seq) and its fit field under the same stamp. P-CAMERA-ACQUIRE: P8 reads the record from the P7 SLOT, so the slot holds
		// the encoded record (`rec`, numbered seq; the base read it from the link and ignored the bytes).
		void PublishP7AndField(Rig& r, uint64_t seq, const CameraModel::CameraMotion& rec)
		{
			r.PublishInputs(seq);
			CameraModel::CameraMotion numbered = rec;
			numbered.seq = seq;
			numbered.pairFrom = seq - 1;
			numbered.pairTo = seq;
			const VpIndicator::Stamp st = r.indicator->StampOf(seq);
			const VpSkeleton::ProductId ids[] = { VpSkeleton::kCameraFitField, VpSkeleton::kP7CameraFit };
			for (VpSkeleton::ProductId id : ids)
			{
				VpSkeleton::SlotSet* s = r.table->Find(id);
				VpSkeleton::LaneTicket t;
				Assert::IsTrue(s->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) == VpSkeleton::ClaimResult::Claimed, L"premise: claimed");
				VpAncestry::Header& h = s->LaneHeader(t);
				VpSkeleton::LaneInputs pins;
				r.table->LaneAncestors(id, seq, h, pins);
				if (id == VpSkeleton::kCameraFitField)
					Assert::IsTrue(CameraLink::EncodeFitFieldPod(*CameraLinkTest::PanJob(seq, 8).field, r.fieldBytes->Ring(static_cast<size_t>(t.slot)), r.fieldBytes->Bytes()) > 0);
				else
					Assert::IsTrue(CameraLink::EncodeRecordPod(numbered, r.bytes->Ring(static_cast<size_t>(t.slot)), r.bytes->Bytes()) > 0);
				h.honoured = st;
				s->Publish(t);
				pins.Unpin();
			}
		}
	}

	TEST_CLASS(CameraRenumberTests)
	{
	public:
		// (1) AHEAD FIT: the worker's render position follows the renumbered sequence, so a new-era frame ahead of the render is still on
		// time (before: the position stayed at the old high-water mark and every new-era ahead fit was taken as already sealed: bridged).
		TEST_METHOD(AfterARenumberTheAheadFitJudgesFramesAgainstTheNewRenderPosition)
		{
			AheadCore c;
			for (uint64_t s = 1; s <= 20; ++s)
				c.Frame(s);
			Assert::AreEqual(uint64_t(20), c.core->Worker()->RenderPosition(), L"premise: the render position follows the frames");
			c.Renumber();
			c.Frame(3);
			Assert::AreEqual(uint64_t(3), c.core->Worker()->RenderPosition(), L"the renumbered render position is the new frame, not the old high-water mark");
			// Frame 4 is ahead of the render (3): its ahead fit is published on time into the (new) on-time lane.
			c.onTime->PublishInputs(4);
			const uint64_t onTimeBefore = c.core->Counters().aheadOnTime.load(), bridgedBefore = c.core->Counters().aheadBridged.load();
			Assert::IsTrue(c.core->SubmitAheadField(AheadField(4, 4.0)), L"premise: the ahead field is accepted");
			c.core->Worker()->WaitIdle();
			Assert::AreEqual(onTimeBefore + 1, c.core->Counters().aheadOnTime.load(), L"the new-era frame ahead of the render is published on time");
			Assert::AreEqual(bridgedBefore, c.core->Counters().aheadBridged.load(), L"not bridged as if its seal had already run");

			// T03-01 live-worker drain check without pre-drain WaitIdle(): park an unpublishable Era-1 ahead job
			// (onTime inputs for seq = 9 not published -> LateInputs -> Parked() == 1), call RenumberWithoutDrain()
			// while the job remains parked on the live worker, and verify Frame(1) drains it cleanly as aheadLate >= 1.
			AheadCore liveDrain;
			liveDrain.Frame(1);
			const uint64_t lateBefore = liveDrain.core->Counters().aheadLate.load();
			Assert::IsTrue(liveDrain.core->SubmitAheadField(AheadField(9, 4.0)), L"submit unpublishable Era-1 ahead job");
			for (int i = 0; i < 5000 && liveDrain.core->Worker()->Parked() == 0; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Assert::AreEqual<size_t>(1u, liveDrain.core->Worker()->Parked(), L"Era-1 job parked on live worker before renumber");
			liveDrain.RenumberWithoutDrain();
			liveDrain.Frame(1);
			liveDrain.core->Worker()->WaitIdle();
			Assert::AreEqual<size_t>(0u, liveDrain.core->Worker()->Parked(), L"Frame(1) drains parked Era-1 job after RenumberWithoutDrain");
			Assert::IsTrue(liveDrain.core->Counters().aheadLate.load() >= lateBefore + 1u,
				L"parked Era-1 job drained across RenumberWithoutDrain is counted visibly in aheadLate");
		}

		// (2) LAG-BRIDGE SEAL: a frame the old numbering decided on time (its retired / on-time marks) does not decide the same frame number
		// of the new numbering. From the FIRST new-era frame, the bridge seals it (counted) and the on-time seal judges nothing it did not
		// publish in this era.
		TEST_METHOD(AfterARenumberTheLagBridgeSealsAReusedFrameNumberFromTheFirstNewFrame)
		{
			AheadCore c;
			c.Frame(1);
			// Era 1: frame 2 is published on time and sealed by the on-time path (it retires the bridge's seal of frame 2).
			c.onTime->PublishInputs(1);
			c.onTime->Retire(1);
			c.onTime->PublishInputs(2);
			Assert::IsTrue(c.core->SubmitAheadField(AheadField(2, 4.0)));
			c.core->Worker()->WaitIdle();
			c.onTime->table->Resolve(2, c.onTime->indicator->StampOf(2), [](const VpSkeleton::Node&, uint64_t, int, VpAncestry::Header&, uint32_t) { return false; });
			const uint64_t bridgeBefore2 = c.BridgeSeals();
			c.Frame(2);
			Assert::AreEqual(uint64_t(1), c.core->Counters().onTimeSealed.load(), L"premise: era 1 sealed frame 2 on time");
			Assert::AreEqual(bridgeBefore2, c.BridgeSeals(), L"premise: the bridge did not seal frame 2 a second time");
			for (uint64_t s = 3; s <= 6; ++s)
				c.Frame(s);
			// The renumber: frame numbers restart; frame 2 of the new numbering has nothing published on time.
			c.Renumber();
			const uint64_t bridge = c.BridgeSeals();
			const uint64_t rejected = c.core->Counters().onTimeRejected.load();
			c.Frame(1);
			c.Frame(2);
			Assert::AreEqual(bridge + 2, c.BridgeSeals(), L"the lag bridge seals new-era frames 1 and 2 (frame 2 is not skipped as retired by era 1)");
			Assert::AreEqual(rejected, c.core->Counters().onTimeRejected.load(), L"the on-time seal judges no new-era frame by an old-era mark");
			Assert::AreEqual(uint64_t(1), c.core->Counters().onTimeSealed.load(), L"nothing new was sealed on time");
		}

		// (3) P8 GAP WORK: the label fill's floor of the old numbering does not hide the new numbering's frames (the renumbered lane is a new
		// generation of the table).
		TEST_METHOD(AfterARenumberP8GapWorkResumesForTheNewNumbering)
		{
			Rig first;
			std::unique_ptr<Rig> second;
			std::atomic<int> gen{ 1 };
			Rig* cur = &first;
			AnyRecordLink link;
			CountingDevice device;
			auto lease = [&gen, &cur]() {
				VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(cur->table.get(), cur->bytes.get(), cur->indicator.get());
				l.generation = static_cast<uint64_t>(gen.load());
				return l;
			};
			CameraLink::CameraLabelFill fill(lease, link, device);
			fill.SetFieldSource([&gen, &cur]() {
				VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(cur->table.get(), cur->fieldBytes.get(), cur->indicator.get());
				l.generation = static_cast<uint64_t>(gen.load());
				return l;
			});
			// P-CAMERA-ACQUIRE: the P7 product's lease (P8 reads the record from its slot) follows the same generation (no-op at base).
			CameraLinkTest::TrySetP7Source(fill, [&gen, &cur]() {
				VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(cur->table.get(), cur->bytes.get(), cur->indicator.get());
				l.generation = static_cast<uint64_t>(gen.load());
				return l;
			}, 0);
			// Old numbering: frames up to 20 rendered; P8 is produced for frame 1 (premise: the gap work runs at all).
			PublishP7AndField(first, 1, *link.rec);
			Assert::IsTrue(fill.GapWork()->HasWork(), L"premise: P7 and its field published, P8 gap work exists");
			fill.GapWork()->RunChunk(1000);
			Assert::AreEqual(uint64_t(1), fill.Counters().lane.load(), L"premise: produced in the gap");
			for (uint64_t s = 1; s <= 20; ++s)
				fill.OnFrameStart(s);
			// The renumber: a new lane generation, frame numbers restart at 3.
			second.reset(new Rig());
			cur = second.get();
			gen = 2;
			fill.OnFrameStart(3);
			PublishP7AndField(*second, 3, *link.rec);
			Assert::IsTrue(fill.GapWork()->HasWork(), L"the new numbering's frame 3 is gap work (the old floor 20 does not hide it)");
			fill.GapWork()->RunChunk(1000);
			Assert::AreEqual(uint64_t(2), fill.Counters().lane.load(), L"P8 is produced for the renumbered frame");
			Assert::AreEqual(uint64_t(1), fill.Counters().rebound.load(), L"the new generation was taken");
		}

		// (1) + (2), 10 000 renumbers (deterministic: no job is in flight, so every read is exact): after every epoch change the render position is the new frame and the bridge seals
		// every frame once (no latch accumulates across resets).
		TEST_METHOD(TenThousandRenumbersKeepTheRenderPositionAndTheBridgeSealCurrent)
		{
			AheadCore c;
			for (uint64_t s = 1; s <= 8; ++s)
				c.Frame(s);
			const uint64_t seals0 = c.BridgeSeals();
			const int kResets = 10000;
			int positionMisses = 0;
			for (int i = 0; i < kResets; ++i)
			{
				++c.engine.era;   // the epoch moves; the on-time lane keeps its table (nothing is published on time in this run)
				const uint64_t seq = 1 + static_cast<uint64_t>(i % 5);
				c.Frame(seq);
				c.Frame(seq + 1);
				if (c.core->Worker()->RenderPosition() != seq + 1)
					++positionMisses;
			}
			Assert::AreEqual(0, positionMisses, L"every renumbered frame is the render position");
			Assert::AreEqual(seals0 + 2u * kResets, c.BridgeSeals(), L"the bridge sealed every frame of every numbering exactly once");
			Assert::AreEqual(uint64_t(0), c.core->Counters().onTimeSealed.load() + c.core->Counters().onTimeRejected.load(),
				L"no on-time verdict without an on-time publish");
		}

		// GAP-05 (Batch 3): with p9Wanted = true (m_smoother active), an in-flight G=1 ahead-fit worker job
		// (+24 px) gated across an un-drained renumber/resyncGen advance to G=2 (0 px) is blocked from pushing
		// into m_smoother by m_activeResyncGen (even though it publishes to the bridge with IsPublished(o) == true),
		// whereas a single-generation G=1 (+24 px -> 0 px) negative control retains causal smoother inertia (> 2.0 px).
		BEGIN_TEST_METHOD_ATTRIBUTE(P9SmootherRejectsInFlightPreviousGenerationAheadFitAcrossRenumberWithSingleGenControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P9SmootherRejectsInFlightPreviousGenerationAheadFitAcrossRenumberWithSingleGenControl)
		{
			auto makeAheadCopy = [](uint64_t seq, double txSourcePx, const VpIndicator::Stamp& stamp) {
				auto copy = std::make_shared<CameraLink::AheadCopy>();
				copy->seq = seq;
				copy->pairFrom = seq > 0 ? seq - 1 : 0;
				copy->pairTo = seq;
				copy->gridW = 60;
				copy->gridH = 34;
				copy->cellEnginePx = 4;
				copy->engineW = 240;
				copy->engineH = 136;
				copy->unitsPerEnginePx = 32.0;
				copy->enginePxToSource = 4.0;
				copy->stamp = stamp;
				const size_t cells = copy->Cells();
				const int16_t rawDx = static_cast<int16_t>(std::lround(txSourcePx / copy->enginePxToSource * copy->unitsPerEnginePx));
				copy->forward.assign(cells * 2, 0);
				copy->backward.assign(cells * 2, 0);
				for (size_t i = 0; i < cells; ++i)
				{
					copy->forward[i * 2] = rawDx;
					copy->backward[i * 2] = static_cast<int16_t>(-rawDx);
				}
				copy->forwardCost.assign(cells, 10u);
				copy->trustToleranceEnginePx = 1.5f;
				copy->trust.assign(cells, 1.0f);
				copy->bwdTrust.assign(cells, 1.0f);
				return copy;
			};

			auto makeStampedAheadField = [](uint64_t seq, double txSourcePx, const VpIndicator::Stamp& stamp) {
				CameraSynth::GridSpec g;
				g.w = 60; g.h = 34; g.blockSize = 16.0;
				CameraSynth::Field f(g);
				f.FromModel(CameraSynth::PanModel(txSourcePx, 0.0));
				f.AddNoise(0.05, 100 + seq);
				auto c = CameraLinkTest::CopyOf(f, seq);
				c->origin = CameraLink::FieldOrigin::Ahead;
				c->stamp = stamp;
				return c;
			};

			struct P9AheadRig
			{
				const VpSkeleton::Dims dims{ 960u, 544u };
				Rig bridge{ 2, { 960u, 544u } };
				mutable std::mutex onTimeMu;
				std::shared_ptr<Rig> onTime{ std::make_shared<Rig>(2, VpSkeleton::Dims{ 960u, 544u }, /*renderAhead=*/2) };
				uint64_t onTimeGen = 1;
				FrameAnalysis::Store store;
				EraEngine engine;
				std::mutex gateMu;
				std::condition_variable gateCv;
				bool gateArmed = false;
				bool workerInFlight = false;
				bool gateReleased = false;
				std::unique_ptr<CameraLink::CameraLinkCore> core;

				P9AheadRig()
				{
					for (uint64_t seq = 1; seq <= 32; ++seq)
					{
						FrameAnalysis::Identity id;
						id.seq = seq;
						id.width = 960;
						id.height = 544;
						store.Begin(id, FrameAnalysis::kCamera);
					}
					core.reset(new CameraLink::CameraLinkCore(store));
					CameraLink::CameraLinkSettings s;
					s.p7Wanted = true;
					s.p9Wanted = true;
					s.p9LaneLead = 2;
					s.aheadFit = true;
					core->OnSettings(s);
					CameraLink::TimingFacts tf;
					tf.measuredSourceHz = 24.0;
					core->SetTimingFacts(tf);
					core->SetEngine(&engine);
					core->SetAheadGrid(60, 34);
					core->SetAheadSource(
						[](uint64_t, float, CameraLink::AheadCopy&) { return CameraLink::AheadRefusal::NoPair; },
						CameraLink::PairFactsProvider(),
						[this](CameraLink::AheadCopy& c) {
							std::unique_lock<std::mutex> lk(gateMu);
							if (gateArmed && c.seq == 2)
							{
								workerInFlight = true;
								gateCv.notify_all();
								gateCv.wait(lk, [this]() { return gateReleased; });
							}
						});
					core->AttachOnTime([this]() {
						std::shared_ptr<Rig> snap;
						uint64_t gen = 0;
						{
							std::lock_guard<std::mutex> lk(onTimeMu);
							snap = onTime;
							gen = onTimeGen;
						}
						VpSkeleton::LaneLease l;
						if (snap)
						{
							l.hold = snap;
							l.table = snap->table.get();
							l.bytes = snap->bytes.get();
							l.indicator = snap->indicator.get();
							l.generation = gen;
						}
						return l;
					}, "p9 test lane");
					core->AttachGraph(bridge.table.get(), bridge.bytes.get(), bridge.indicator.get());
				}

				~P9AheadRig()
				{
					{
						std::lock_guard<std::mutex> lk(gateMu);
						gateReleased = true;
					}
					gateCv.notify_all();
					if (core)
						core->DetachGraph();
				}

				void Frame(uint64_t seq)
				{
					CameraLink::FramePhaseFacts f;
					f.seq = f.renderSeq = seq;
					core->OnFrameStart(f);
				}

				void AdvanceToNewGenerationWithoutDrain()
				{
					++engine.era;
					auto next = std::make_shared<Rig>(2, dims, /*renderAhead=*/2);
					next->indicator->Advance(VpIndicator::kContinuity, VpResync::Cause::LiveQueueReset, 1);
					next->indicator->Seal(1);
					{
						std::lock_guard<std::mutex> lk(onTimeMu);
						onTime = std::move(next);
						++onTimeGen;
					}
				}
			};

			// 1. Cross-generation race: G=1 seq=2 (+24 px) is genuinely in-flight on the worker when era/resyncGen advances to G=2 (0 px).
			{
				P9AheadRig rig;
				Assert::IsNotNull(rig.core->Smoother(), L"premise: p9Wanted=true created CameraSmoother");
				rig.Frame(1);

				const VpIndicator::Stamp stampG1 = rig.onTime->indicator->StampOf(1);
				rig.bridge.PublishInputs(1);
				Assert::IsTrue(rig.core->SubmitAheadField(makeStampedAheadField(1, 24.0, stampG1)));
				rig.core->Worker()->WaitIdle();

				{
					std::lock_guard<std::mutex> lk(rig.gateMu);
					rig.gateArmed = true;
				}
				Assert::IsTrue(rig.core->SubmitAheadCopy(makeAheadCopy(2, 24.0, stampG1)));
				{
					std::unique_lock<std::mutex> lk(rig.gateMu);
					Assert::IsTrue(rig.gateCv.wait_for(lk, std::chrono::seconds(5), [&rig]() { return rig.workerInFlight; }),
						L"worker entered ProcessJob on G=1 seq=2 ahead copy");
				}

				// Advance to G=2 WITHOUT pre-draining via WaitIdle(): reset smoother on Frame(1..2) and queue G=2 0 px frames 3..5.
				rig.AdvanceToNewGenerationWithoutDrain();
				rig.Frame(1);
				rig.Frame(2);
				rig.bridge.PublishInputs(2);   // allow late G=1 seq=2 to publish into bridge (IsPublished(o) == true) so m_activeResyncGen is tested!

				// Non-anchored balanced window at seq=3..5 ({0, -3, +6}: 3*0 + 2*(-3) + 1*(+6) == 0) keeps G=2 SmoothedRecord(3)
				// at 0.0 px when G=1 seq=2 is rejected, while keeping anchored == false so single-gen inertia > 2.0 px in control.
				static const double kTxAfter[3] = { 0.0, -3.0, 6.0 };
				const VpIndicator::Stamp stampG2 = rig.onTime->indicator->StampOf(3);
				Assert::AreNotEqual(CameraLink::GenerationsOf(stampG1), CameraLink::GenerationsOf(stampG2),
					L"premise: G=2 resyncGeneration hash differs from G=1");
				for (uint64_t s = 3; s <= 5; ++s)
				{
					rig.onTime->PublishInputs(s);
					Assert::IsTrue(rig.core->SubmitAheadField(makeStampedAheadField(s, kTxAfter[s - 3], rig.onTime->indicator->StampOf(s))));
				}

				const uint64_t bridgedBeforeRelease = rig.core->Counters().aheadBridged.load();
				{
					std::lock_guard<std::mutex> lk(rig.gateMu);
					rig.gateReleased = true;
				}
				rig.gateCv.notify_all();
				rig.core->Worker()->WaitIdle();

				Assert::AreEqual(bridgedBeforeRelease + 1u, rig.core->Counters().aheadBridged.load(),
					L"premise: late G=1 seq=2 published into bridge (IsPublished(o) == true), reaching OnResult smoother gate");
				CameraLink::SmoothQueryResult qr2;
				Assert::IsFalse(rig.core->Smoother()->Query(2, qr2),
					L"m_activeResyncGen rejected late in-flight G=1 seq=2 record from pushing into G=2 smoother");

				bool isSmoothed = false;
				const auto sm3 = rig.core->SmoothedRecord(3, &isSmoothed);
				Assert::IsNotNull(sm3.get(), L"G=2 SmoothedRecord(3) exists");
				Assert::IsTrue(isSmoothed, L"G=2 seq=3 smoothed with lead 2");
				Assert::IsTrue(std::fabs(CameraLink::ActiveParams(*sm3).h[2]) < 0.05,
					L"G=2 SmoothedRecord(3) stays uncontaminated (|tx| < 0.05 px) after late G=1 +24 px completion");
			}

			// 2. Paired single-generation negative control: in one unbroken G=1 (+24 px at seq=1,2 -> 0 px at seq=3..5),
			// causal smoother inertia keeps SmoothedRecord(3) tx > 2.0 px.
			{
				P9AheadRig ctrl;
				ctrl.Frame(1);
				const VpIndicator::Stamp stampG1 = ctrl.onTime->indicator->StampOf(1);
				ctrl.bridge.PublishInputs(1);
				Assert::IsTrue(ctrl.core->SubmitAheadField(makeStampedAheadField(1, 24.0, stampG1)));
				ctrl.core->Worker()->WaitIdle();

				static const double kTxAfter[3] = { 0.0, -3.0, 6.0 };
				ctrl.onTime->PublishInputs(2);
				Assert::IsTrue(ctrl.core->SubmitAheadCopy(makeAheadCopy(2, 24.0, stampG1)));
				for (uint64_t s = 3; s <= 5; ++s)
				{
					ctrl.onTime->PublishInputs(s);
					Assert::IsTrue(ctrl.core->SubmitAheadField(makeStampedAheadField(s, kTxAfter[s - 3], stampG1)));
				}
				ctrl.core->Worker()->WaitIdle();

				bool isSmCtrl = false;
				const auto smCtrl3 = ctrl.core->SmoothedRecord(3, &isSmCtrl);
				Assert::IsNotNull(smCtrl3.get());
				Assert::IsTrue(isSmCtrl);
				Assert::IsTrue(CameraLink::ActiveParams(*smCtrl3).h[2] > 2.0,
					L"negative control: single-generation +24 px -> 0 px retains causal smoother inertia (tx > 2.0 px)");
			}
		}

		// GAP-05 (Batch 3, WARP GPU): PollFields / OnPostSubmitGap drops out-of-order readbacks (seq <= m_lastSubmittedSeq)
		// without corrupting P9 SmoothedRecord, and resets producer + smoother cleanly across a forward sequence gap.
		BEGIN_TEST_METHOD_ATTRIBUTE(PollFieldsAndPostSubmitGapDropOutOfOrderSeqAndResetP9SmootherAcrossForwardJump)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(PollFieldsAndPostSubmitGapDropOutOfOrderSeqAndResetP9SmootherAcrossForwardJump)
		{
			WarpTestDevice fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create the libplacebo test device");
			std::string plLog;
			struct LogCaptureGuard
			{
				WarpTestDevice& f;
				LogCaptureGuard(WarpTestDevice& fix, std::string* s) : f(fix) { f.CaptureLog(s); }
				~LogCaptureGuard() { f.CaptureLog(nullptr); }
			} logGuard(fixture, &plLog);
			pl_gpu gpu = fixture.d3d11 ? fixture.d3d11->gpu : nullptr;

			auto makeSeedTex = [gpu](int w, int h, float vxSourcePx) -> pl_tex {
				pl_fmt fmt = pl_find_fmt(gpu, PL_FMT_FLOAT, 4, 32, 32,
					static_cast<enum pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_HOST_READABLE));
				Assert::IsNotNull(fmt, L"rgba32f format available on WARP");
				std::vector<float> texels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
				for (size_t i = 0; i < static_cast<size_t>(w) * static_cast<size_t>(h); ++i)
				{
					texels[i * 4u + 0u] = vxSourcePx;
					texels[i * 4u + 1u] = 0.0f;
					texels[i * 4u + 2u] = 0.5f;
					texels[i * 4u + 3u] = 1.0f;
				}
				pl_tex_params tp{};
				tp.w = w;
				tp.h = h;
				tp.format = fmt;
				tp.sampleable = true;
				tp.host_writable = true;
				tp.host_readable = true;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t);
				pl_tex_transfer_params up{};
				up.tex = t;
				up.ptr = texels.data();
				Assert::IsTrue(pl_tex_upload(gpu, &up));
				return t;
			};

			struct TexOwner
			{
				pl_gpu g = nullptr;
				pl_tex t = nullptr;
				TexOwner(pl_gpu gpuIn, pl_tex texIn) : g(gpuIn), t(texIn) {}
				~TexOwner() { if (g && t) pl_tex_destroy(g, &t); }
			};

			const int kW = 60, kH = 34;
			TexOwner posFwd(gpu, makeSeedTex(kW, kH, 18.0f));
			TexOwner posBwd(gpu, makeSeedTex(kW, kH, -18.0f));
			TexOwner badFwd(gpu, makeSeedTex(kW, kH, -50.0f));
			TexOwner badBwd(gpu, makeSeedTex(kW, kH, 50.0f));
			TexOwner zeroFwd(gpu, makeSeedTex(kW, kH, 0.0f));
			TexOwner zeroBwd(gpu, makeSeedTex(kW, kH, 0.0f));

			struct ScriptedSeedEngine : VpMotion::IVectorEngine
			{
				struct Step
				{
					uint64_t deliveredSeq = 0;
					pl_tex fwd = nullptr;
					pl_tex bwd = nullptr;
					VpIndicator::Stamp stamp;
				};
				uint64_t latest = 0;
				std::vector<Step> steps;
				uint64_t LatestVerifiedFieldSeq() const override { return latest; }
				uint64_t FieldEra() const override { return 1; }
				bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool SeedFieldOf(uint64_t s, VpMotion::SeedField& out) const override
				{
					out = VpMotion::SeedField();
					if (s == 0 || s > steps.size())
						return false;
					const Step& st = steps[s - 1];
					out.seq = st.deliveredSeq;
					out.pairFrom = st.deliveredSeq - 1;
					out.pairTo = st.deliveredSeq;
					out.fwd = st.fwd;
					out.bwd = st.bwd;
					out.gridW = 60;
					out.gridH = 34;
					out.blockSize = 16;
					out.scaleToSourcePx = 1.0f;
					out.sourceGridW = 60;
					out.sourceGridH = 34;
					out.sadTrustMax = 3.0f;
					out.weightPenalty = 6.0f;
					out.consistencyPx = 1.5f;
					out.stamp = st.stamp;
					return true;
				}
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return false; }
				bool FlowOf(uint64_t, VpMotion::FlowView&) const override { return false; }
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
			} eng;

			FrameAnalysis::Store store;
			for (uint64_t seq = 1; seq <= 32; ++seq)
			{
				FrameAnalysis::Identity id;
				id.seq = seq;
				id.width = 960;
				id.height = 544;
				store.Begin(id, FrameAnalysis::kCamera);
			}
			Rig lane(2, { 960u, 544u }, /*renderAhead=*/16);
			CameraLink::CameraLinkCore core(store);
			struct CoreCleanup
			{
				CameraLink::CameraLinkCore& c;
				~CoreCleanup() { c.OnGpuReleased(); c.DetachGraph(); }
			} cleanup{ core };

			CameraLink::CameraLinkSettings s;
			s.p7Wanted = true;
			s.p9Wanted = true;
			s.p9LaneLead = 2;
			s.aheadFit = false;
			s.deterministic = false;
			core.OnSettings(s);
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24.0;
			core.SetTimingFacts(tf);
			const int readerId = core.RegisterReader(*lane.indicator);
			Assert::IsTrue(readerId >= 0);
			core.SetEngine(&eng);
			core.AttachGraph(lane.table.get(), lane.bytes.get(), lane.indicator.get());
			core.OnGpuCreated(gpu, fixture.log);

			auto waitD3d11ImmediateRetire = [gpu]() {
				pl_gpu_finish(gpu);
				if (pl_d3d11 d = pl_d3d11_get(gpu))
				{
					ID3D11DeviceContext* imm = nullptr;
					d->device->GetImmediateContext(&imm);
					if (imm)
					{
						D3D11_QUERY_DESC qd{};
						qd.Query = D3D11_QUERY_EVENT;
						ID3D11Query* q = nullptr;
						if (SUCCEEDED(d->device->CreateQuery(&qd, &q)) && q)
						{
							imm->End(q);
							imm->Flush();
							BOOL done = FALSE;
							for (int i = 0; i < 2000; ++i)
							{
								if (imm->GetData(q, &done, sizeof(done), 0) == S_OK && done)
									break;
								std::this_thread::sleep_for(std::chrono::milliseconds(1));
							}
							q->Release();
						}
						imm->Release();
					}
				}
			};

			auto pumpStep = [&](uint64_t deliveredSeq, pl_tex fwd, pl_tex bwd, bool publishLaneInputs, bool expectFit) {
				if (publishLaneInputs)
					lane.PublishInputs(deliveredSeq);
				const uint64_t fittedBefore = core.Counters().fitted.load();
				eng.steps.push_back({ deliveredSeq, fwd, bwd, lane.indicator->StampOf(deliveredSeq) });
				eng.latest = static_cast<uint64_t>(eng.steps.size());
				CameraLink::FramePhaseFacts f;
				f.seq = f.renderSeq = deliveredSeq;
				core.OnFrameStart(f);
				waitD3d11ImmediateRetire();
				core.OnPostSubmitGap();
				core.Worker()->WaitIdle();
				if (expectFit)
				{
					for (int i = 0; i < 200 && core.Counters().fitted.load() == fittedBefore; ++i)
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
						core.OnPostSubmitGap();
						core.Worker()->WaitIdle();
					}
				}
				else
				{
					// Ensure the D3D11 readback slot actually polled to Ready and entered SubmitReady (proving the drop guard ran).
					for (int i = 0; i < 5; ++i)
					{
						core.OnPostSubmitGap();
						core.Worker()->WaitIdle();
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
				}
			};

			// 1. In-order seq = 1, 2, 3, 4 (+18 px): with p9LaneLead = 2 (newest >= seq + 2), seq = 2 settles at +18 px.
			pumpStep(1, posFwd.t, posBwd.t, true, true);
			pumpStep(2, posFwd.t, posBwd.t, true, true);
			pumpStep(3, posFwd.t, posBwd.t, true, true);
			pumpStep(4, posFwd.t, posBwd.t, true, true);

			bool sm2 = false;
			const auto rec2Before = core.SmoothedRecord(2, &sm2);
			Assert::IsNotNull(rec2Before.get());
			Assert::IsTrue(sm2);
			Assert::IsTrue(std::fabs(CameraLink::ActiveParams(*rec2Before).h[2] - 18.0) < 0.75,
				L"premise: seq=2 smoothed record tracks +18 px pan");
			const uint64_t publishedBeforeDup = core.Counters().published.load();

			// 2. Out-of-order seq = 2 (-50 px) arriving after seq = 4: SubmitReady drops seq <= m_lastSubmittedSeq!
			pumpStep(2, badFwd.t, badBwd.t, false, false);
			Assert::AreEqual(publishedBeforeDup, core.Counters().published.load(),
				L"out-of-order seq=2 readback is dropped by seq <= m_lastSubmittedSeq before worker submission");
			const auto rec2After = core.SmoothedRecord(2, &sm2);
			Assert::IsNotNull(rec2After.get());
			Assert::IsTrue(std::fabs(CameraLink::ActiveParams(*rec2After).h[2] - 18.0) < 0.75,
				L"dropped out-of-order -50 px readback never corrupts P9 smoothed record");

			// 3. Forward jump + continuity reset to seq = 10..12 (0 px): NoteReset + m_smootherResetPending clear +18 px inertia.
			const uint64_t resetsBeforeGap = core.Counters().resets.load();
			lane.indicator->Advance(VpIndicator::kContinuity, VpResync::Cause::LiveQueueReset, 10);
			lane.indicator->Seal(10);
			lane.indicator->Observe(10);
			pumpStep(10, zeroFwd.t, zeroBwd.t, true, true);
			pumpStep(11, zeroFwd.t, zeroBwd.t, true, true);
			pumpStep(12, zeroFwd.t, zeroBwd.t, true, true);

			Assert::IsTrue(core.Counters().resets.load() > resetsBeforeGap,
				L"forward gap seq 4 -> 10 triggered NoteReset on CameraFitProducer");
			bool sm10 = false;
			const auto rec10 = core.SmoothedRecord(10, &sm10);
			Assert::IsNotNull(rec10.get());
			Assert::IsTrue(sm10);
			Assert::IsTrue(std::fabs(CameraLink::ActiveParams(*rec10).h[2]) < 0.05,
				L"forward jump + m_smootherResetPending resets P9 smoother cleanly (|tx(10)| < 0.05 px)");

			AssertCleanLibplaceboLog(plLog);
		}
	};
}
