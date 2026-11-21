// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Package D: Camera Test Seams (CPU-only deterministic tests using production-inert atomic seams in CameraTestSeams.h).
#include "CameraLinkTestSupport.h"
#include "PhotometricRefineScenes.h"
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/global_model/CameraTestSeams.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelFit.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricVerdict.h>
#include <VP-V/modules/motion/estimation/global_model/PhotometricWiring.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraUsable.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLane.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct SeamFakeLabelDevice : CameraLink::ILabelDevice
		{
			int produced = 0;
			bool Produce(const CameraModel::CameraMotion&, const CameraLink::FieldCopy*, CameraLink::LabelTarget) override
			{
				++produced;
				return true;
			}
			pl_tex TextureOf(CameraLink::LabelTarget t) const override
			{
				return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000 + (t.live ? 0x100 : 0) + t.index));
			}
		};

		struct ReadFitFieldRig
		{
			CameraLink::CameraLane lane;
			std::shared_ptr<VpIndicator::Indicator> indicator = std::make_shared<VpIndicator::Indicator>(1, 256);
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core{ store };
			SeamFakeLabelDevice device;
			std::unique_ptr<CameraLink::CameraLabelFill> fill;

			ReadFitFieldRig()
			{
				Assert::IsTrue(lane.Build(1920, 1080, true, indicator), L"CameraLane::Build with labels must succeed");
				CameraLink::CameraLinkSettings s;
				s.p7Wanted = true;
				s.deterministic = true;
				core.OnSettings(s);
				core.SetFieldSources(lane.Source(VpSkeleton::kCameraFitField), VpSkeleton::LaneLeaseSource());
				core.AttachLane(lane.Source(VpSkeleton::kP7CameraFit));
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24;
				core.SetTimingFacts(tf);
				core.Producer()->NoteTiming();
				fill.reset(new CameraLink::CameraLabelFill(lane.Source(VpSkeleton::kP8CameraLabels), *core.Link(), device));
				fill->SetFieldSource(lane.Source(VpSkeleton::kCameraFitField));
			}

			void PrepareAndFit(uint64_t seq)
			{
				indicator->Seal(seq);
				CameraLink::CameraLane::Sealed sealed;
				Assert::IsTrue(lane.OnFrame(seq, *indicator, sealed), L"lane.OnFrame must accept sequential frames");
				CameraLink::FramePhaseFacts f;
				f.seq = seq;
				Assert::IsTrue(core.SubmitField(CameraLinkTest::PanJob(seq, 8).field, f), L"SubmitField must succeed");
				core.ProcessPending();
			}
		};
	}

	TEST_CLASS(CameraReadFitFieldSeamTests)
	{
	public:
		// Seam 1: if the fit-field ring slot is sealed and released between DecodeFitFieldPod and the re-read check,
		// ReadFitField rejects the copy, increments fieldUnreadable, and never passes the recycled field to ILabelDevice.
		TEST_METHOD(ReadFitFieldRereadRejectsSlotRecycledMidRead)
		{
			ReadFitFieldRig rig;

			// Control (unarmed seam): frame 1 decodes cleanly and produces P8 labels.
			rig.PrepareAndFit(1);
			VpSkeleton::IGapWork* gap = rig.fill->GapWork();
			Assert::IsTrue(gap->HasWork(), L"frame 1 must be ready for P8 lane fill");
			gap->RunChunk(1000);
			Assert::AreEqual(1, rig.device.produced, L"control frame must reach label device");
			Assert::AreEqual<uint64_t>(1, rig.fill->Counters().lane.load(), L"control frame must publish P8");
			Assert::AreEqual<uint64_t>(0, rig.fill->Counters().fieldUnreadable.load(), L"control frame must be readable");

			// Armed seam: frame 2's fit-field slot is sealed + released mid-read (between DecodeFitFieldPod and re-read).
			rig.PrepareAndFit(2);
			VpSkeleton::SlotSet* pf = rig.lane.Table()->Find(VpSkeleton::kCameraFitField);
			VpSkeleton::SlotSet* p8 = rig.lane.Table()->Find(VpSkeleton::kP8CameraLabels);
			Assert::IsNotNull(pf);
			Assert::IsNotNull(p8);

			struct HookCtx
			{
				VpSkeleton::SlotSet* pf = nullptr;
				int calls = 0;
				uint64_t lastSeq = 0;
			} ctx{ pf, 0, 0 };

			auto hook = [](uint64_t seq, void* raw) {
				HookCtx* c = static_cast<HookCtx*>(raw);
				++c->calls;
				c->lastSeq = seq;
				c->pf->Seal(seq, [](const VpAncestry::Header&) { return VpSkeleton::SealReason::Accepted; });
				c->pf->Release(seq);
			};

			{
				CameraModel::CameraTestSeams::ScopedReadFitFieldHook guard(hook, &ctx);
				Assert::IsTrue(gap->HasWork(), L"frame 2 must be ready before hook fires");
				gap->RunChunk(1000);
			}

			Assert::AreEqual(1, ctx.calls, L"pre-reread hook must fire exactly once");
			Assert::AreEqual<uint64_t>(2, ctx.lastSeq, L"hook must observe seq 2");
			Assert::AreEqual(1, rig.device.produced, L"recycled fit field must never reach label device");
			Assert::AreEqual<uint64_t>(1, rig.fill->Counters().fieldUnreadable.load(), L"mid-read recycle must count fieldUnreadable");
			Assert::AreEqual<uint64_t>(1, rig.fill->Counters().laneBlocked.load(), L"mid-read recycle must block P8 lane publish");
			Assert::IsTrue(p8->StateOf(2) != VpSkeleton::SlotState::Published, L"P8 slot must be abandoned on unreadable field");
		}

		// Seam 1: if P7's slot ceases to match the fit-field stamp mid-read while the fit-field ring index itself stays
		// valid, ReadFitField's FitFieldMatchesP7 re-check still rejects the copy and counts fieldUnreadable.
		TEST_METHOD(ReadFitFieldRereadRejectsStampDriftMidRead)
		{
			ReadFitFieldRig rig;
			rig.PrepareAndFit(1);
			VpSkeleton::SlotSet* p7 = rig.lane.Table()->Find(VpSkeleton::kP7CameraFit);
			VpSkeleton::SlotSet* pf = rig.lane.Table()->Find(VpSkeleton::kCameraFitField);
			Assert::IsNotNull(p7);
			Assert::IsNotNull(pf);

			struct HookCtx
			{
				VpSkeleton::SlotSet* p7 = nullptr;
				int calls = 0;
			} ctx{ p7, 0 };

			auto hook = [](uint64_t seq, void* raw) {
				HookCtx* c = static_cast<HookCtx*>(raw);
				++c->calls;
				// Reject P7 mid-read while leaving pf untouched on the same ring index: b.kind == Ring && b.index == a.index
				// holds, so only FitFieldMatchesP7 catches the mid-read stamp/state drift.
				c->p7->Seal(seq, [](const VpAncestry::Header&) { return VpSkeleton::SealReason::StampMismatch; });
			};

			VpSkeleton::IGapWork* gap = rig.fill->GapWork();
			{
				CameraModel::CameraTestSeams::ScopedReadFitFieldHook guard(hook, &ctx);
				Assert::IsTrue(gap->HasWork(), L"frame 1 must be ready before hook fires");
				gap->RunChunk(1000);
			}

			Assert::AreEqual(1, ctx.calls, L"pre-reread hook must fire once");
			Assert::IsTrue(pf->Read(1, true).kind == VpSkeleton::ReadInfo::Ring, L"premise: fit-field slot itself stayed Ring");
			Assert::AreEqual(0, rig.device.produced, L"stamp-drifted fit field must never reach label device");
			Assert::AreEqual<uint64_t>(1, rig.fill->Counters().fieldUnreadable.load(), L"FitFieldMatchesP7 re-check failure must count fieldUnreadable");
			Assert::AreEqual<uint64_t>(1, rig.fill->Counters().laneBlocked.load(), L"P8 publish must be blocked");
		}
	};

	TEST_CLASS(CameraLaneSlotSizeSeamTests)
	{
	public:
		// Seam 2: when the fit-field product slot is even 1 byte below WorstCaseFitFieldPodBytes(w, h),
		// CameraLane::Build refuses visibly with an error naming slot bytes, required bytes, and dimensions.
		TEST_METHOD(CameraLaneBuildRejectsUndersizedFitFieldSlotVisibly)
		{
			const uint32_t w = 1920, h = 1080;
			const size_t worst = CameraLink::WorstCaseFitFieldPodBytes(w, h);
			Assert::IsTrue(worst > 64, L"premise: worst-case 1080p fit-field pod exceeds 64 bytes");

			// 1 byte short of the exact worst-case bound.
			{
				CameraModel::CameraTestSeams::ScopedFitFieldSlotBytesOverride guard(worst - 1);
				CameraLink::CameraLane lane;
				Assert::IsFalse(lane.Build(w, h, true), L"1-byte-short slot must fail Build visibly");
				Assert::IsFalse(lane.Built(), L"failed Build must leave lane unbuilt");
				Assert::IsNull(lane.Table(), L"failed Build must publish no SlotTable");
				Assert::IsTrue(lane.Error().find("camera fit field product too small") != std::string::npos, L"error must name undersized fit-field product");
				Assert::IsTrue(lane.Error().find(std::to_string(worst - 1)) != std::string::npos, L"error must report actual slot bytes");
				Assert::IsTrue(lane.Error().find(std::to_string(worst)) != std::string::npos, L"error must report required worst-case bytes");
				Assert::IsTrue(lane.Error().find("1920x1080") != std::string::npos, L"error must report source dimensions");
			}

			// Severely undersized slot (64 B).
			{
				CameraModel::CameraTestSeams::ScopedFitFieldSlotBytesOverride guard(64);
				CameraLink::CameraLane lane;
				Assert::IsFalse(lane.Build(w, h, true), L"64-byte slot must fail Build visibly");
				Assert::IsTrue(lane.Error().find("slot 64 B") != std::string::npos, L"error must include overridden 64 B slot size");
			}
		}

		// Seam 2: exact worst-case slot size succeeds (non-strict inequality), and disarming restores declared sizing.
		TEST_METHOD(CameraLaneBuildAcceptsExactWorstCaseSlotSizeAndDisarmsCleanly)
		{
			const uint32_t w = 1920, h = 1080;
			const size_t worst = CameraLink::WorstCaseFitFieldPodBytes(w, h);

			{
				CameraModel::CameraTestSeams::ScopedFitFieldSlotBytesOverride guard(worst);
				CameraLink::CameraLane lane;
				Assert::IsTrue(lane.Build(w, h, true), L"exact worst-case slot size must be accepted");
				Assert::IsTrue(lane.Built());
				Assert::IsTrue(lane.Error().empty(), L"successful Build must leave Error empty");
				const VpSkeleton::LaneLease fl = lane.Lease(VpSkeleton::kCameraFitField);
				Assert::IsNotNull(fl.bytes, L"fit-field CpuBuffers must be allocated");
				Assert::AreEqual<size_t>(worst, fl.bytes->Bytes(), L"allocated slot size must equal exact override");
			}

			// Guard exited -> seam disarmed -> declared product size (>= worst) used.
			Assert::AreEqual<size_t>(0, CameraModel::CameraTestSeams::TakeFitFieldSlotBytesOverride(), L"RAII guard must disarm to 0");
			CameraLink::CameraLane lane;
			Assert::IsTrue(lane.Build(w, h, true), L"unarmed Build must succeed with declared size");
			const VpSkeleton::LaneLease fl = lane.Lease(VpSkeleton::kCameraFitField);
			Assert::IsNotNull(fl.bytes);
			Assert::IsTrue(fl.bytes->Bytes() >= worst, L"declared slot size must cover worst-case fit-field pod");
		}
	};

	TEST_CLASS(CameraProducerLumaAttachSeamTests)
	{
	private:
		struct ConstantP010Frame
		{
			std::vector<uint16_t> words;
			AnalysisLumaSource source;

			ConstantP010Frame(int w, int h, uint8_t value8)
				: words(static_cast<size_t>(w) * static_cast<size_t>(h + h / 2), static_cast<uint16_t>(static_cast<uint16_t>(value8) << 8))
			{
				source.data = reinterpret_cast<const uint8_t*>(words.data());
				source.dataBytes = words.size() * sizeof(uint16_t);
				source.width = w;
				source.height = h;
				source.rowBytes = static_cast<size_t>(w) * sizeof(uint16_t);
				source.chromaRowBytes = static_cast<size_t>(w) * sizeof(uint16_t);
				source.format = AnalysisLumaFormat::P010;
				Assert::IsTrue(source.IsValid(), L"premise: synthetic P010 frame must satisfy AnalysisLumaSource::IsValid()");
			}
		};

		static bool WaitForFrames(MotionAhead::Producer& producer, unsigned long long expectedFrames)
		{
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (producer.GetStats().frames < expectedFrames)
			{
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			return true;
		}

	public:
		// Seam 3: MotionAhead::Producer attaches engine-size luma pairs to published P2 flows ONLY while
		// CameraConsumes() is true, and shares one immutable luma buffer per frame across consecutive pairs.
		TEST_METHOD(ProducerAttachesLumaOnlyWhileCameraConsumesAndSharesPerFrameCopy)
		{
			using CameraModel::CameraTestSeams::ProducerLumaOutcome;
			CameraModel::CameraTestSeams::ScopedProducerLumaAttachObserver obs;

			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->attachLuma = true;

			MotionAhead::Producer producer;
			Assert::IsTrue(producer.StartForTest(seam), L"StartForTest must start worker");

			// Camera NOT consuming: pairs publish with null lumaFrom / lumaTo (no copy allocated).
			producer.SetCameraConsumes(false);
			ConstantP010Frame f1(32, 16, 40), f2(32, 16, 80);
			producer.Submit(1, 1, f1.source);
			producer.Submit(2, 1, f2.source);
			Assert::IsTrue(WaitForFrames(producer, 2), L"frames 1..2 must finish");
			MotionAhead::FlowPtr p12 = producer.Take(1, 2);
			Assert::IsTrue(p12 != nullptr, L"pair (1,2) must be published");
			Assert::IsTrue(p12->lumaFrom == nullptr && p12->lumaTo == nullptr, L"camera off: no luma attached");
			Assert::AreEqual<uint64_t>(0, obs.Count(ProducerLumaOutcome::Attached));
			Assert::AreEqual<uint64_t>(1, obs.Count(ProducerLumaOutcome::SkippedNoLuma));

			// Camera consuming: start new generation so frame 3 seeds previousLuma, then pairs (3,4) and (4,5) attach luma.
			producer.SetCameraConsumes(true);
			ConstantP010Frame f3(32, 16, 50), f4(32, 16, 100), f5(32, 16, 150);
			producer.Submit(3, 2, f3.source);
			producer.Submit(4, 2, f4.source);
			producer.Submit(5, 2, f5.source);
			Assert::IsTrue(WaitForFrames(producer, 5), L"frames 3..5 must finish");

			MotionAhead::FlowPtr p34 = producer.Take(3, 4);
			MotionAhead::FlowPtr p45 = producer.Take(4, 5);
			Assert::IsTrue(p34 != nullptr && p45 != nullptr, L"pairs (3,4) and (4,5) must be published");
			Assert::IsTrue(p34->lumaFrom != nullptr && p34->lumaTo != nullptr, L"camera on: pair (3,4) must carry luma");
			Assert::IsTrue(p45->lumaFrom != nullptr && p45->lumaTo != nullptr, L"camera on: pair (4,5) must carry luma");
			const size_t expectedBytes = 16u * 8u;   // half of 32x16
			Assert::AreEqual<size_t>(expectedBytes, p34->lumaFrom->size());
			Assert::AreEqual<size_t>(expectedBytes, p34->lumaTo->size());
			Assert::AreEqual<uint8_t>(50, (*p34->lumaFrom)[0], L"frame 3 luma value must match P010 input");
			Assert::AreEqual<uint8_t>(100, (*p34->lumaTo)[0], L"frame 4 luma value must match P010 input");
			Assert::AreEqual<uint8_t>(150, (*p45->lumaTo)[0], L"frame 5 luma value must match P010 input");
			Assert::IsTrue(p34->lumaTo.get() == p45->lumaFrom.get(),
				L"frame 4's luma must be one shared copy across neighbouring pairs (3,4) and (4,5)");
			Assert::AreEqual<uint64_t>(2, obs.Count(ProducerLumaOutcome::Attached));
			Assert::AreEqual<uint64_t>(0, obs.Count(ProducerLumaOutcome::SkippedSizeMismatch));
			producer.Stop();
		}

		// Seam 3: toggling CameraConsumes() mid-stream never attaches a partial pair (null previousLuma on off->on,
		// null currentLuma on on->off).
		TEST_METHOD(ProducerTogglingCameraConsumesMidStreamAvoidsPartialAttach)
		{
			using CameraModel::CameraTestSeams::ProducerLumaOutcome;
			CameraModel::CameraTestSeams::ScopedProducerLumaAttachObserver obs;

			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->attachLuma = true;

			MotionAhead::Producer producer;
			Assert::IsTrue(producer.StartForTest(seam));

			// Frame 1 with camera OFF -> previousLuma stays null.
			producer.SetCameraConsumes(false);
			ConstantP010Frame f1(32, 16, 30), f2(32, 16, 60), f3(32, 16, 90), f4(32, 16, 120);
			producer.Submit(1, 1, f1.source);
			Assert::IsTrue(WaitForFrames(producer, 1));

			// Toggle ON before frame 2: pair (1,2) has no previousLuma -> neither side attached; frame 2 seeds previousLuma.
			producer.SetCameraConsumes(true);
			producer.Submit(2, 1, f2.source);
			Assert::IsTrue(WaitForFrames(producer, 2));
			MotionAhead::FlowPtr p12 = producer.Take(1, 2);
			Assert::IsTrue(p12 != nullptr);
			Assert::IsTrue(p12->lumaFrom == nullptr && p12->lumaTo == nullptr, L"off->on transition must not attach partial pair");

			// Frame 3 while ON: pair (2,3) has both sides.
			producer.Submit(3, 1, f3.source);
			Assert::IsTrue(WaitForFrames(producer, 3));
			MotionAhead::FlowPtr p23 = producer.Take(2, 3);
			Assert::IsTrue(p23 != nullptr && p23->lumaFrom != nullptr && p23->lumaTo != nullptr, L"steady ON pair must attach both sides");

			// Toggle OFF before frame 4: pair (3,4) has null currentLuma -> neither side attached.
			producer.SetCameraConsumes(false);
			producer.Submit(4, 1, f4.source);
			Assert::IsTrue(WaitForFrames(producer, 4));
			MotionAhead::FlowPtr p34 = producer.Take(3, 4);
			Assert::IsTrue(p34 != nullptr);
			Assert::IsTrue(p34->lumaFrom == nullptr && p34->lumaTo == nullptr, L"on->off transition must not attach partial pair");

			Assert::AreEqual<uint64_t>(1, obs.Count(ProducerLumaOutcome::Attached));
			Assert::AreEqual<uint64_t>(2, obs.Count(ProducerLumaOutcome::SkippedNoLuma));
			producer.Stop();
		}

		// Seam 3: when previousLuma and currentLuma differ in dimensions (e.g. target switched half -> quarter between
		// frames), AttachCameraLuma refuses the mismatched pair cleanly and counts SkippedSizeMismatch.
		TEST_METHOD(ProducerRefusesMismatchedLumaSizeOnTargetResize)
		{
			using CameraModel::CameraTestSeams::ProducerLumaOutcome;
			CameraModel::CameraTestSeams::ScopedProducerLumaAttachObserver obs;

			auto seam = std::make_shared<MotionAhead::Producer::TestEngine>();
			seam->attachLuma = true;

			MotionAhead::Producer producer;
			Assert::IsTrue(producer.StartForTest(seam));
			producer.SetCameraConsumes(true);

			// Frame 1 at half size (16x8 from 32x16).
			ConstantP010Frame f1(32, 16, 40), f2(32, 16, 80), f3(32, 16, 120);
			producer.Submit(1, 1, f1.source);
			Assert::IsTrue(WaitForFrames(producer, 1));

			// Switch target to quarter size (8x4) before frame 2 -> previousLuma is 16x8, currentLuma is 8x4.
			producer.SetTargetSize(8, 4);
			producer.Submit(2, 1, f2.source);
			Assert::IsTrue(WaitForFrames(producer, 2));
			MotionAhead::FlowPtr p12 = producer.Take(1, 2);
			Assert::IsTrue(p12 != nullptr);
			Assert::IsTrue(p12->lumaFrom == nullptr && p12->lumaTo == nullptr, L"mismatched luma sizes must not attach");
			Assert::AreEqual<uint64_t>(1, obs.Count(ProducerLumaOutcome::SkippedSizeMismatch), L"mismatch must be counted");

			// Frame 3 at the same quarter size (8x4): now both match and attach cleanly.
			producer.Submit(3, 1, f3.source);
			Assert::IsTrue(WaitForFrames(producer, 3));
			MotionAhead::FlowPtr p23 = producer.Take(2, 3);
			Assert::IsTrue(p23 != nullptr && p23->lumaFrom != nullptr && p23->lumaTo != nullptr);
			Assert::AreEqual<size_t>(8u * 4u, p23->lumaFrom->size());
			Assert::AreEqual<size_t>(8u * 4u, p23->lumaTo->size());
			Assert::AreEqual<uint64_t>(1, obs.Count(ProducerLumaOutcome::Attached));
			producer.Stop();
		}
	};

	TEST_CLASS(CameraVerdictCounterSeamTests)
	{
	private:
		static CameraSynth::Field MakePanField640x320(double tx, double ty, bool withBackward = false)
		{
			CameraSynth::GridSpec g;
			g.w = 40;
			g.h = 20;
			g.blockSize = 16;
			CameraSynth::Field f(g, R3Scenes::Pic(640, 320));
			f.FromModel(CameraSynth::PanModel(tx, ty), withBackward);
			return f;
		}

		static CameraModel::PairInput MakePairInput(const CameraSynth::Field& f, uint64_t seq)
		{
			return f.Input(1.0 / 24.0, seq);
		}

	public:
		// Seam 4: PhotometricVerdict is invoked exactly once when R3 photometric refinement actually runs (both on
		// Refined and on FellBack), and zero times when photometric input is absent, skipped (no luma / resolution), or cut.
		TEST_METHOD(PhotometricVerdictCalledOnceWhenRefineRunsAndZeroWhenSkipped)
		{
			using namespace CameraModel;
			const int w = 640, h = 320;
			const double s = 1.0;
			Assert::IsTrue(PhotometricFormPasses(s, static_cast<double>(h)), L"premise: s=1 passes resolution rule at 320 rows");
			Assert::IsFalse(PhotometricFormPasses(2.0, static_cast<double>(h)), L"premise: s=2 fails resolution rule at 320 rows");

			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(42, s, 45.0);
			const std::vector<uint8_t> imgA = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, 0.0, 0.0) }, 1.0, 0.0, 101, 0.0));
			const std::vector<uint8_t> imgB = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, 8.0, 0.0) }, 1.0, 0.0, 102, 0.0));
			const std::vector<uint8_t> imgOpposite = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, -8.0, 0.0) }, 1.0, 0.0, 103, 0.0));

			const CameraSynth::Field biasedField = MakePanField640x320(8.4, 0.0);

			CameraTestSeams::ScopedVerdictCallCounter counter;
			Fitter fitter;

			// (A) No PhotometricInput -> 0 verdict calls.
			{
				PairInput in = MakePairInput(biasedField, 1);
				const CameraMotion r = fitter.Fit(in);
				Assert::IsTrue(r.valid && r.reason == Reason::Ok);
				Assert::AreEqual<uint64_t>(0, counter.Calls(), L"no photometric input: 0 verdict calls");
			}

			// (B) Empty LumaPairView -> SkippedNoLuma, 0 verdict calls.
			{
				PairInput in = MakePairInput(biasedField, 2);
				PhotometricInput pi;
				in.photometric = &pi;
				fitter.Fit(in);
				Assert::IsTrue(pi.outcome == PhotometricOutcome::SkippedNoLuma);
				Assert::AreEqual<uint64_t>(0, counter.Calls(), L"SkippedNoLuma: 0 verdict calls");
			}

			// (C) Coarse luma (s = 2 at 320 rows) -> SkippedResolution, 0 verdict calls.
			{
				PairInput in = MakePairInput(biasedField, 3);
				PhotometricInput pi;
				pi.luma = R3Scenes::View8(imgA, imgB, w, h, 2.0);
				in.photometric = &pi;
				fitter.Fit(in);
				Assert::IsTrue(pi.outcome == PhotometricOutcome::SkippedResolution);
				Assert::AreEqual<uint64_t>(0, counter.Calls(), L"SkippedResolution: 0 verdict calls");
			}

			// (D) Valid luma pair matching true pan (8.0, 0.0) vs biased vectors (8.4, 0.0) -> Refined, +1 verdict call.
			{
				PairInput in = MakePairInput(biasedField, 4);
				PhotometricInput pi;
				pi.luma = R3Scenes::View8(imgA, imgB, w, h, s);
				in.photometric = &pi;
				const CameraMotion r = fitter.Fit(in);
				Assert::IsTrue(r.valid && pi.outcome == PhotometricOutcome::Refined, L"biased vectors must be refined by true luma pair");
				Assert::AreEqual<uint64_t>(1, counter.Calls(), L"Refined path must invoke PhotometricVerdict exactly once");
			}

			// (E) Opposite-pan luma pair -> FellBack, +1 verdict call (total = 2).
			{
				PairInput in = MakePairInput(biasedField, 5);
				PhotometricInput pi;
				pi.luma = R3Scenes::View8(imgA, imgOpposite, w, h, s);
				in.photometric = &pi;
				const CameraMotion r = fitter.Fit(in);
				Assert::IsTrue(r.valid && pi.outcome == PhotometricOutcome::FellBack, L"opposite luma must fall back");
				Assert::AreEqual<uint64_t>(2, counter.Calls(), L"FellBack path must still invoke PhotometricVerdict exactly once");
			}

			// (F) Cut frame without next pair -> NotAttempted, +0 verdict calls (total stays 2).
			{
				PairInput in = MakePairInput(biasedField, 6);
				in.cut = true;
				PhotometricInput pi;
				pi.luma = R3Scenes::View8(imgA, imgB, w, h, s);
				in.photometric = &pi;
				const CameraMotion r = fitter.Fit(in);
				Assert::IsTrue(r.reason == Reason::Cut && pi.outcome == PhotometricOutcome::NotAttempted);
				Assert::AreEqual<uint64_t>(2, counter.Calls(), L"cut frame must not invoke PhotometricVerdict");
			}
		}

		// Seam 4: when ScopedVerdictCallCounter is not armed (production), PhotometricVerdict does not touch the counter
		// and returns the refine result unchanged.
		TEST_METHOD(PhotometricVerdictCounterIsInertWhenDisarmed)
		{
			using namespace CameraModel;
			Assert::IsFalse(CameraTestSeams::VerdictCounter().armed.load(std::memory_order_acquire), L"must start disarmed");
			const uint64_t before = CameraTestSeams::VerdictCounter().calls.load(std::memory_order_acquire);
			RefineResult in;
			in.status = RefineStatus::Refined;
			in.model = R3Scenes::Translation(3.25, -1.5);
			const RefineResult out = PhotometricVerdict(R3Scenes::Translation(3.0, -1.0), in, 0.25);
			Assert::IsTrue(out.status == RefineStatus::Refined);
			Assert::AreEqual(3.25, out.model.h[2]);
			Assert::AreEqual(-1.5, out.model.h[5]);
			Assert::AreEqual(before, CameraTestSeams::VerdictCounter().calls.load(std::memory_order_acquire),
				L"disarmed PhotometricVerdict must not increment counter");
		}
	};

	TEST_CLASS(CameraComposeFailureSeamTests)
	{
	private:
		static bool AllFiniteParams(const CameraModel::Params& p)
		{
			for (int i = 0; i < 9; ++i)
				if (!std::isfinite(p.h[i]))
					return false;
			return true;
		}

		static CameraSynth::Field MakePanField640x320(double tx, double ty, bool withBackward)
		{
			CameraSynth::GridSpec g;
			g.w = 40;
			g.h = 20;
			g.blockSize = 16;
			CameraSynth::Field f(g, R3Scenes::Pic(640, 320));
			f.FromModel(CameraSynth::PanModel(tx, ty), withBackward);
			return f;
		}

	public:
		// Seam 5 (GEM-136 GlobalModelFit inverse check): a compose normalisation failure during Finish()'s backward
		// consistency check leaves devTerm = 0 -> sg.inverse = 0 -> Reason::InverseMismatch, confidence = 0, not usable,
		// and preserves finite params (no NaN/Inf/corrupt homography propagated).
		TEST_METHOD(GlobalModelFitComposeFailureSetsInverseMismatchWithoutCorruptModel)
		{
			using namespace CameraModel;
			const CameraSynth::Field field = MakePanField640x320(8.0, 0.0, true);
			Fitter fitter;

			// Control (unarmed): backward check passes with high inverse score and usable Ok verdict.
			{
				const CameraMotion r = fitter.Fit(field.Input(1.0 / 24.0, 1));
				Assert::IsTrue(r.valid && r.reason == Reason::Ok, L"control fit must succeed with Reason::Ok");
				Assert::IsTrue(r.signals.haveBackward && r.signals.inverse > 0.9, L"control backward inverse signal must be high");
				Assert::IsTrue(CameraLink::Usable(r), L"control fit must be usable");
			}

			// Armed seam: force Compose(B, model, &composeOk) to fail normalisation (h[8] = 0, ok = false).
			{
				CameraTestSeams::ScopedComposeFail guard(CameraTestSeams::ComposeFailSite::GlobalModelFitInverse, 1);
				const CameraMotion r = fitter.Fit(field.Input(1.0 / 24.0, 2));
				Assert::IsTrue(r.signals.haveBackward, L"backward check must have run");
				Assert::AreEqual(0.0, r.signals.inverse, L"compose failure must force sg.inverse == 0");
				Assert::IsTrue(r.reason == Reason::InverseMismatch, L"compose failure must yield Reason::InverseMismatch");
				Assert::AreEqual(0.0, r.confidence, L"verdict gate must drive confidence to 0 when sg.inverse == 0");
				Assert::IsFalse(CameraLink::Usable(r), L"InverseMismatch record must never be usable");
				Assert::IsTrue(AllFiniteParams(r.params), L"record params must remain finite");
				Assert::AreEqual(1.0, r.params.h[8], L"record params h[8] must stay normalised (never 0/corrupt)");
			}

			// After guard exits (disarmed): next fit recovers cleanly.
			{
				const CameraMotion r = fitter.Fit(field.Input(1.0 / 24.0, 3));
				Assert::IsTrue(r.valid && r.reason == Reason::Ok && r.signals.inverse > 0.9,
					L"disarmed fit must resume normal backward inverse check");
			}
		}

		// Seam 6 (GEM-136 PhotometricRefine Gauss-Newton step): a compose normalisation failure on the update step exits
		// immediately via FellBackDegenerate, leaving res.model bit-equal to the input model (no NaN/Inf/corrupt h[8]=0).
		TEST_METHOD(PhotometricRefineComposeFailureFallsBackDegeneratePreservingInputModel)
		{
			using namespace CameraModel;
			const int w = 640, h = 320;
			const double s = 1.0;
			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(77, s, 45.0);
			const std::vector<uint8_t> imgA = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, 0.0, 0.0) }, 1.0, 0.0, 201, 0.0));
			const std::vector<uint8_t> imgB = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, 8.0, 0.0) }, 1.0, 0.0, 202, 0.0));
			const LumaPairView lv = R3Scenes::View8(imgA, imgB, w, h, s);
			const Rect pic = R3Scenes::Pic(w, h);
			const Params initial = R3Scenes::Translation(8.4, 0.0);
			const InlierMask noMask;

			PhotometricRefiner refiner;

			// Control (unarmed): refines cleanly toward (8.0, 0.0).
			{
				const RefineResult r = refiner.Refine(initial, lv, pic, noMask);
				Assert::IsTrue(r.status == RefineStatus::Refined, L"control refine must succeed");
				Assert::IsTrue(std::fabs(r.model.h[2] - 8.0) < 0.1, L"control refine must converge near true 8.0 px pan");
				Assert::AreEqual<uint64_t>(1, refiner.Counters().refined);
				Assert::AreEqual<uint64_t>(0, refiner.Counters().fellBack);
			}

			// Armed seam: force Compose(p, Si, &composeOk) to fail normalisation (h[8] = 0, ok = false).
			{
				CameraTestSeams::ScopedComposeFail guard(CameraTestSeams::ComposeFailSite::PhotometricRefineStep, 1);
				const RefineResult r = refiner.Refine(initial, lv, pic, noMask);
				Assert::IsTrue(r.status == RefineStatus::FellBackDegenerate, L"compose failure must report FellBackDegenerate");
				Assert::IsTrue(AllFiniteParams(r.model), L"returned model must be finite");
				Assert::IsTrue(r.model.type == initial.type, L"returned model type must match input");
				for (int i = 0; i < 9; ++i)
					Assert::AreEqual(initial.h[i], r.model.h[i], L"FellBackDegenerate must preserve input model bit-identically");
				Assert::AreEqual<uint64_t>(1, refiner.Counters().refined, L"refined counter must not increment");
				Assert::AreEqual<uint64_t>(1, refiner.Counters().fellBack, L"fellBack counter must increment once");
			}

			// Disarmed: next refine succeeds cleanly.
			{
				const RefineResult r = refiner.Refine(initial, lv, pic, noMask);
				Assert::IsTrue(r.status == RefineStatus::Refined, L"disarmed refine must succeed again");
				Assert::AreEqual<uint64_t>(2, refiner.Counters().refined);
			}
		}

		// Seams 5 & 6 isolation + end-to-end safety: arming ONLY PhotometricRefineStep inside Fitter::Fit() makes R3
		// report FellBack / FellBackDegenerate while leaving GlobalModelFit's backward inverse check unaffected and the
		// returned CameraMotion valid, finite, and matching the clean vector fit.
		TEST_METHOD(FitterWithPhotometricComposeFailureKeepsCleanVectorModel)
		{
			using namespace CameraModel;
			const int w = 640, h = 320;
			const double s = 1.0;
			const std::vector<R3Scenes::Wave> waves = R3Scenes::MakeWaves(99, s, 45.0);
			const std::vector<uint8_t> imgA = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, 0.0, 0.0) }, 1.0, 0.0, 301, 0.0));
			const std::vector<uint8_t> imgB = R3Scenes::To8(R3Scenes::RenderD(w, h, s, { R3Scenes::Shifted(waves, 8.0, 0.0) }, 1.0, 0.0, 302, 0.0));
			const CameraSynth::Field biasedField = MakePanField640x320(8.4, 0.0, true);

			Fitter fitter;
			PairInput in = biasedField.Input(1.0 / 24.0, 1);
			PhotometricInput pi;
			pi.luma = R3Scenes::View8(imgA, imgB, w, h, s);
			in.photometric = &pi;

			CameraTestSeams::ScopedComposeFail guard(CameraTestSeams::ComposeFailSite::PhotometricRefineStep, 1);
			const CameraMotion r = fitter.Fit(in);

			Assert::IsTrue(pi.outcome == PhotometricOutcome::FellBack, L"photometric compose failure must report FellBack outcome");
			Assert::IsTrue(pi.result.status == RefineStatus::FellBackDegenerate, L"underlying refine status must be FellBackDegenerate");
			Assert::IsTrue(r.valid && r.reason == Reason::Ok, L"GlobalModelFit inverse check must remain unaffected (site isolation)");
			Assert::IsTrue(r.signals.haveBackward && r.signals.inverse > 0.9, L"backward inverse check must still succeed");
			Assert::IsTrue(AllFiniteParams(r.params), L"returned record params must be finite");
			Assert::AreEqual(1.0, r.params.h[8], L"returned record params h[8] must be 1.0");
			Assert::IsTrue(std::fabs(r.params.h[2] - 8.4) < 0.05, L"record must keep the clean vector model pan (8.4 px)");
		}
	};
}
