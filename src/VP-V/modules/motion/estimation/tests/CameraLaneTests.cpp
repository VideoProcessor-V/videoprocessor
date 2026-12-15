// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera live, step 2: CameraLane (link/CameraLane.*) is the LAG BRIDGE until SK-W2, held through the SK-W LEASE path. The fit
// (CameraLinkCore::AttachLane) and the label fill hold the table through owned leases; every Build / Clear is a new generation, a job
// submitted against an older one is refused (PublishOutcome::StaleLane, counted, shown) and the holder rebinds. The bridge itself keeps
// only the lagged seal: the graph holds P7 (and P8 only when labels are wanted; the same declarations the skeleton receives), the input
// markers are published per frame, the seal runs kSealLag frames behind the render and accepts a lane-published fit, a fit after its
// seal is late and never published, a field-less frame is told apart from a late fit, and a sequence that goes backwards or jumps is
// reported so the owner rebuilds. The fit cost is posted to the motion pass-timer inbox. CPU only (a real CameraLinkCore in
// deterministic mode, no GPU).
#include "CameraLinkTestSupport.h"
#include <VP-V/core/PassTimerInbox.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLane.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>

#include <memory>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		const uint64_t kLag = CameraLink::CameraLane::kSealLag;

		struct LaneRig
		{
			CameraLink::CameraLane lane;
			std::shared_ptr<VpIndicator::Indicator> indicator = std::make_shared<VpIndicator::Indicator>(1, 256);
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core{ store };
			bool labels = false;

			// P-CAMERA-ACQUIRE Addendum 2: the P7 slot carries the fit's blocks (PanJob: 240 x 135 blocks of 16 px), so the lane is built
			// for that picture (a smaller one refuses the record).
			static uint32_t Width() { return CameraLinkTest::SynthDims().width; }
			static uint32_t Height() { return CameraLinkTest::SynthDims().height; }

			explicit LaneRig(bool withLabels = false) : labels(withLabels)
			{
				Assert::IsTrue(lane.Build(Width(), Height(), labels, indicator), L"the camera graph builds");
				CameraLink::CameraLinkSettings on;
				on.p7Wanted = true;
				on.deterministic = true;
				core.OnSettings(on);
				core.AttachLane(lane.Source(VpSkeleton::kP7CameraFit));   // the lease path (as live), never the borrowed raw pointers
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24;
				core.SetTimingFacts(tf);
				core.Producer()->NoteTiming();
			}

			// One frame: the shared seal (the Indicator), then the lane's frame (markers, lagged seal). The fit rebinds by itself at
			// Submit and at its publish (CameraFitWorker::Rebind).
			bool Frame(uint64_t seq, CameraLink::CameraLane::Sealed& sealed)
			{
				indicator->Seal(seq);
				return lane.OnFrame(seq, *indicator, sealed);
			}
			// The fit of the field of `seq`, as the core's worker would run it (deterministic: on this thread).
			void Fit(uint64_t seq)
			{
				Submit(seq);
				core.ProcessPending();
			}
			void Submit(uint64_t seq)
			{
				CameraLink::FramePhaseFacts f;
				f.seq = seq;
				core.SubmitField(CameraLinkTest::PanJob(seq, 8).field, f);
			}
		};
	}

	TEST_CLASS(CameraLaneTests)
	{
	public:
		TEST_METHOD(TheGraphHoldsP7AndP8OnlyWhenLabelsAreWanted)
		{
			CameraLink::CameraLane plain;
			Assert::IsTrue(plain.Build(1920, 1080, false));
			Assert::IsTrue(plain.Table() != nullptr && plain.P7Bytes() != nullptr);
			Assert::IsTrue(plain.Table()->Find(VpSkeleton::kP7CameraFit) != nullptr, L"P7 is in the camera graph");
			Assert::IsTrue(plain.Table()->NodeOf(VpSkeleton::kP8CameraLabels) == nullptr, L"no labels consumer: no P8");
			Assert::IsFalse(plain.HasLabels());
			Assert::AreEqual(0, plain.LabelRing());

			CameraLink::CameraLane labelled;
			Assert::IsTrue(labelled.Build(1920, 1080, true));
			Assert::IsTrue(labelled.HasLabels());
			Assert::IsTrue(labelled.Table()->NodeOf(VpSkeleton::kP8CameraLabels) != nullptr, L"P8 exists once labels are wanted");
			Assert::IsTrue(labelled.LabelRing() > 0);

			labelled.Clear();
			Assert::IsFalse(labelled.Built());
			Assert::IsTrue(labelled.Table() == nullptr);
		}

		// The bridge's graph comes from the SAME declarations the camera gives the skeleton (LiveCameraDemand): the two cannot drift apart.
		TEST_METHOD(TheBridgeGraphIsBuiltFromTheDeclarationsTheSkeletonReceives)
		{
			for (int labels = 0; labels <= 1; ++labels)
			{
				std::vector<VpSkeleton::ConsumerDecl> declared;
				CameraLink::DeclareCameraConsumers(CameraLink::LiveCameraDemand(labels != 0), declared);
				Assert::AreEqual<size_t>(labels != 0 ? 2u : 1u, declared.size());
				VpSkeleton::GraphSettings gs;
				gs.dims.width = 1920;
				gs.dims.height = 1080;
				gs.renderAhead = CameraLink::CameraLane::kSealLag;
				gs.laneLead = 2;
				gs.queueDepth = 16;
				gs.ofaPresent = false;
				const VpSkeleton::Graph g = VpSkeleton::BuildGraph(VpSkeleton::SkeletonProducts(), declared, gs);
				Assert::IsTrue(g.valid);
				CameraLink::CameraLane lane;
				Assert::IsTrue(lane.Build(1920, 1080, labels != 0));
				Assert::AreEqual(g.Has(VpSkeleton::kP8CameraLabels), lane.Table()->NodeOf(VpSkeleton::kP8CameraLabels) != nullptr);
				Assert::AreEqual(g.Has(VpSkeleton::kP7CameraFit), lane.Table()->NodeOf(VpSkeleton::kP7CameraFit) != nullptr);
				Assert::AreEqual(g.Has(VpSkeleton::kP3AnalysisField), lane.Table()->NodeOf(VpSkeleton::kP3AnalysisField) != nullptr);
				Assert::AreEqual(g.Has(VpSkeleton::kP4SourceStats), lane.Table()->NodeOf(VpSkeleton::kP4SourceStats) != nullptr);
			}
		}

		TEST_METHOD(TheBridgeHandsOutOwnedLeasesWithANewGenerationAtEveryBuild)
		{
			std::shared_ptr<VpIndicator::Indicator> ind = std::make_shared<VpIndicator::Indicator>(1, 256);
			CameraLink::CameraLane lane;
			const VpSkeleton::LaneLease none = lane.Lease(VpSkeleton::kP7CameraFit);
			Assert::IsFalse(none.Valid(), L"no state: an invalid lease");
			Assert::IsTrue(lane.Build(1920, 1080, true, ind));
			const VpSkeleton::LaneLease p7 = lane.Lease(VpSkeleton::kP7CameraFit);
			Assert::IsTrue(p7.Owned() && p7.Valid(), L"an OWNED lease, as AnalysisLane::Lease gives (never a borrowed one)");
			Assert::IsTrue(p7.generation >= 1);
			Assert::IsTrue(p7.table == lane.Table());
			Assert::IsTrue(p7.bytes == lane.P7Bytes(), L"P7 is a CPU product: its bytes ring is in the lease");
			Assert::IsTrue(p7.indicator == ind.get(), L"the stamp source the fit reads after its pins");
			const VpSkeleton::LaneLease p8 = lane.Lease(VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8.Valid() && p8.bytes == nullptr && p8.generation == p7.generation);
			Assert::AreEqual(p7.generation, lane.Source(VpSkeleton::kP7CameraFit)().generation, L"the source reads the current lease");
			// A rebuild: the old state lives on in the lease, the new one has a higher generation.
			std::weak_ptr<const void> oldState = p7.hold;
			Assert::IsTrue(lane.Build(1920, 1080, false, ind));
			const VpSkeleton::LaneLease next = lane.Lease(VpSkeleton::kP7CameraFit);
			Assert::IsTrue(next.generation > p7.generation);
			Assert::IsTrue(VpSkeleton::LaneLeaseNewer(next, p7));
			Assert::IsFalse(oldState.expired(), L"the held lease keeps the old table alive");
			Assert::IsTrue(p7.table->Find(VpSkeleton::kP7CameraFit) != nullptr, L"... and readable");
			// Clear: an invalid lease that is still newer than every lease of the dropped state.
			lane.Clear();
			const VpSkeleton::LaneLease cleared = lane.Lease(VpSkeleton::kP7CameraFit);
			Assert::IsFalse(cleared.Valid());
			Assert::IsTrue(VpSkeleton::LaneLeaseNewer(cleared, next));
		}

		TEST_METHOD(ALaneGenerationChangeRebindsTheFitAndRefusesTheStaleJobVisibly)
		{
			LaneRig rig;
			CameraLink::CameraLane::Sealed sealed;
			for (uint64_t seq = 1; seq <= 2; ++seq)
			{
				Assert::IsTrue(rig.Frame(seq, sealed));
				rig.Fit(seq);
			}
			Assert::AreEqual<uint64_t>(2, rig.core.Counters().published.load());
			const uint64_t gen1 = rig.lane.Generation();
			std::weak_ptr<const void> oldState = rig.lane.Lease(VpSkeleton::kP7CameraFit).hold;
			rig.Submit(3);   // queued against generation gen1
			Assert::IsTrue(rig.lane.Build(LaneRig::Width(), LaneRig::Height(), false, rig.indicator), L"the bridge is rebuilt (a new generation)");
			Assert::IsTrue(rig.lane.Generation() > gen1);
			Assert::IsFalse(oldState.expired(), L"the worker's lease keeps the old table alive: nothing is freed under the fit");
			rig.core.ProcessPending();
			const CameraLink::FitCounters& c = rig.core.Counters();
			Assert::AreEqual<uint64_t>(1, c.staleLane.load(), L"the job of the old generation is refused");
			Assert::AreEqual<uint64_t>(1, c.rebound.load(), L"the worker rebound to the new generation");
			Assert::AreEqual<uint64_t>(2, c.published.load(), L"nothing was posted into the new graph's slots");
			Assert::IsTrue(rig.core.CausalRecord(3) == nullptr, L"a refused record is never served");
			Assert::IsTrue(CameraLink::StatusLine(c).find("1 stale lane") != std::string::npos, L"visible in the camera status line");
			Assert::IsTrue(oldState.expired(), L"once the worker rebound, the old state dies with its last holder");
			// The next frames run on the new generation: published again, no further refusal.
			for (uint64_t seq = 4; seq <= 6; ++seq)
			{
				Assert::IsTrue(rig.Frame(seq, sealed));
				rig.Fit(seq);
			}
			Assert::AreEqual<uint64_t>(1, c.staleLane.load(), L"no further refusals");
			Assert::IsTrue(c.published.load() >= 4, L"fits reach the new table");
			Assert::IsTrue(rig.core.CausalRecord(6) != nullptr);
		}

		TEST_METHOD(TheFitCostIsPostedToTheMotionPassTimerInbox)
		{
			LaneRig rig;
			{
				PassTimers::Accumulator earlier;   // whatever other tests left in the process-wide inbox
				PassTimers::Inbox::Motion().DrainInto(earlier);
			}
			const uint64_t postedBefore = PassTimers::Inbox::Motion().Posted();
			CameraLink::CameraLane::Sealed sealed;
			Assert::IsTrue(rig.Frame(1, sealed));
			rig.Fit(1);
			Assert::AreEqual<uint64_t>(1, rig.core.Counters().published.load());
			PassTimers::Accumulator acc;
			Assert::IsTrue(PassTimers::Inbox::Motion().DrainInto(acc) >= 1);
			Assert::IsTrue(PassTimers::Inbox::Motion().Posted() > postedBefore);
			const PassTimers::Stat* fit = acc.Find(PassTimers::Rows::kCameraFit);
			Assert::IsNotNull(fit, L"camera.fit reached the inbox the host drains into the pass-timer readout");
			Assert::IsTrue(fit->kind == PassTimers::Kind::CpuWork, L"the fit is work");
			Assert::IsTrue(fit->lastMs > 0.0, L"a measured cost");
			Assert::IsNull(acc.Find(PassTimers::Rows::kCameraReadback), L"no readback without a GPU ring: nothing invented");
		}

		TEST_METHOD(TheSealRunsKSealLagFramesBehindAndAcceptsALanePublishedFit)
		{
			LaneRig rig;
			uint64_t sealedFrames = 0, acceptedFits = 0;
			for (uint64_t seq = 1; seq <= 14; ++seq)
			{
				CameraLink::CameraLane::Sealed sealed;
				Assert::IsTrue(rig.Frame(seq, sealed));
				if (seq < kLag)
					Assert::IsFalse(sealed.any, L"nothing has left the window yet");
				else
				{
					Assert::IsTrue(sealed.any);
					Assert::AreEqual(seq - kLag, sealed.seq, L"exactly the frame that left the window");
					++sealedFrames;
					if (sealed.p7Published)
						++acceptedFits;
				}
				rig.Fit(seq);   // the fit of this frame's field is published long before its seal (the window)
			}
			Assert::AreEqual<uint64_t>(14 - kLag + 1, sealedFrames, L"frames 0 (the warm-up frame) .. 8");
			Assert::AreEqual<uint64_t>(14, rig.core.Counters().published.load(), L"every fit reached its P7 slot");
			Assert::AreEqual<uint64_t>(0, rig.core.Counters().late.load(), L"none was late");
			Assert::AreEqual<uint64_t>(0, rig.core.Counters().staleLane.load(), L"one generation throughout: nothing refused");
			Assert::IsTrue(acceptedFits >= sealedFrames - 2, L"the seal accepted the published fits (the warm-up frame has none)");
			Assert::AreEqual<uint64_t>(0, rig.lane.MarkerFailures(), L"no input marker failed after the warm-up frame");
		}

		TEST_METHOD(AFitThatArrivesAfterItsSealIsLateAndNeverPublished)
		{
			LaneRig rig;
			for (uint64_t seq = 1; seq <= kLag + 2; ++seq)
			{
				CameraLink::CameraLane::Sealed sealed;
				Assert::IsTrue(rig.Frame(seq, sealed));
			}
			// Frame 1 was sealed at frame kLag + 1 without a P7: its fit now is late.
			rig.Fit(1);
			Assert::AreEqual<uint64_t>(0, rig.core.Counters().published.load(), L"a late record is never served");
			Assert::AreEqual<uint64_t>(1, rig.core.Counters().late.load());
			Assert::IsTrue(rig.core.CausalRecord(1) == nullptr);
		}

		TEST_METHOD(AFrameWithoutAFieldIsToldApartFromALateFit)
		{
			LaneRig rig;
			rig.lane.NoteField(3);   // the engine had a verified field for frame 3 only (frame 2 was a cadence repeat)
			bool sawThree = false, sawTwo = false;
			for (uint64_t seq = 1; seq <= 10; ++seq)
			{
				CameraLink::CameraLane::Sealed sealed;
				Assert::IsTrue(rig.Frame(seq, sealed));
				if (sealed.any && sealed.seq == 3)
				{
					sawThree = true;
					Assert::IsTrue(sealed.hadField);
				}
				if (sealed.any && sealed.seq == 2)
				{
					sawTwo = true;
					Assert::IsFalse(sealed.hadField, L"nothing to fit there: not a late fit");
				}
			}
			Assert::IsTrue(sawThree && sawTwo);
		}

		TEST_METHOD(ABackwardsOrJumpingSequenceIsReportedForARebuild)
		{
			LaneRig rig;
			CameraLink::CameraLane::Sealed sealed;
			Assert::IsTrue(rig.Frame(10, sealed));
			Assert::IsTrue(rig.Frame(11, sealed));
			Assert::IsFalse(rig.Frame(11, sealed), L"the same frame twice");
			Assert::IsFalse(rig.Frame(5, sealed), L"backwards");
			Assert::IsFalse(rig.Frame(11 + 1000, sealed), L"a jump past the window");
			const uint64_t sealedBefore = rig.lane.FramesSealed();
			Assert::IsTrue(rig.Frame(12, sealed), L"a refused call changed nothing: the next frame is accepted");
			Assert::IsTrue(rig.lane.FramesSealed() >= sealedBefore);
		}

		TEST_METHOD(TwoHundredFramesWrapTheRingsCleanlyAndReleaseEveryPin)
		{
			LaneRig rig;
			const VpSkeleton::SlotSet* p7 = rig.lane.Table()->Find(VpSkeleton::kP7CameraFit);
			const size_t ring = p7->Ring();
			Assert::IsTrue(ring < 100, L"the test wraps the ring many times");
			uint64_t sealedCount = 0;
			for (uint64_t seq = 1; seq <= 240; ++seq)
			{
				CameraLink::CameraLane::Sealed sealed;
				Assert::IsTrue(rig.Frame(seq, sealed));
				if (sealed.any)
					++sealedCount;
				rig.Fit(seq);
			}
			// A pin that was never released would keep a slot unwritable: the next tenant's Claim / Writable would fail and the fit would be
			// late, an input marker would fail, or PinRef would give up. None of that happened over 240 frames (> 30 ring wraps).
			Assert::AreEqual<uint64_t>(240, rig.core.Counters().published.load(), L"every fit reached its slot: no slot stayed pinned");
			Assert::AreEqual<uint64_t>(0, rig.core.Counters().late.load());
			Assert::AreEqual<uint64_t>(0, rig.lane.MarkerFailures());
			Assert::AreEqual<uint64_t>(240 - kLag + 1, sealedCount, L"one frame sealed per call after the window filled");
			for (size_t i = 0; i < rig.lane.Table()->Count(); ++i)
			{
				const VpSkeleton::SlotCounters& c = rig.lane.Table()->At(i).Counters();
				Assert::AreEqual<uint64_t>(0, c.pinGiveUps.load(), L"PinRef never gave up");
				Assert::AreEqual<uint64_t>(0, c.overruns.load(), L"no overrun: no slot was reclaimed before its release");
				Assert::AreEqual<uint64_t>(0, c.doubleSeals.load());
			}
			// The newest frames are still readable (their slots are the live tenants after the wraps).
			Assert::IsTrue(rig.core.CausalRecord(240) != nullptr);
		}

		TEST_METHOD(MarkersAreOnlyPublishedForTheInputNodes)
		{
			LaneRig rig(true);
			CameraLink::CameraLane::Sealed sealed;
			Assert::IsTrue(rig.Frame(1, sealed));
			Assert::IsTrue(rig.lane.MarkersPublished() > 0);
			const VpSkeleton::SlotSet* p7 = rig.lane.Table()->Find(VpSkeleton::kP7CameraFit);
			Assert::IsTrue(p7->StateOf(1) == VpSkeleton::SlotState::Empty, L"P7 is the fit's, never a marker");
			const VpSkeleton::SlotSet* p8 = rig.lane.Table()->Find(VpSkeleton::kP8CameraLabels);
			Assert::IsTrue(p8->StateOf(1) == VpSkeleton::SlotState::Empty, L"P8 is the label fill's, never a marker");
		}

		// CP-A1-D4-CAMLABEL-FIELDCOPY: PublishMarkers skips P7's fit field. A marker there would take the slot before the camera worker's
		// claim (claim refused, so P8 never gets labels): the field slot stays the worker's, and the worker's publish into it succeeds.
		TEST_METHOD(TheFitFieldIsNeverAMarkerAndTheWorkersClaimOfItSucceeds)
		{
			LaneRig rig(true);
			const VpSkeleton::SlotSet* field = rig.lane.Table()->Find(VpSkeleton::kCameraFitField);
			Assert::IsNotNull(field, L"premise: the labelled bridge graph holds P8's declared fit field");
			// The production wiring (CameraExtension): the bridge's field storage goes to the core before the lane is attached.
			rig.core.SetFieldSources(rig.lane.Source(VpSkeleton::kCameraFitField), VpSkeleton::LaneLeaseSource());
			rig.core.AttachLane(rig.lane.Source(VpSkeleton::kP7CameraFit));
			CameraLink::CameraLane::Sealed sealed;
			Assert::IsTrue(rig.Frame(1, sealed));
			Assert::IsTrue(rig.lane.MarkersPublished() > 0, L"premise: the markers of the input nodes were published");
			Assert::IsTrue(field->StateOf(1) == VpSkeleton::SlotState::Empty, L"the fit field is the worker's, never a marker");
			rig.Fit(1);
			Assert::IsTrue(field->StateOf(1) == VpSkeleton::SlotState::Published, L"the worker's claim of the field slot succeeded");
			Assert::AreEqual(uint64_t(0), rig.core.Counters().fieldClaimRefused.load(), L"no claim refused");
			Assert::AreEqual(uint64_t(0), rig.core.Counters().fieldNoStorage.load(), L"the field storage reached the worker");
		}

		// W5-3 X2: CameraLane skeleton hooks stay 100% inert when unattached (camera_link == Off) or detached, and when attached
		// observe P7/P8 seal outcomes and live-fill ONLY kP8CameraLabels from a sealed P7 + p7f_camera_fit_field (declining unsealed P7).
		TEST_METHOD(CameraLaneSkeletonHooksStayInertWhenDetachedAndObserveSealAndLiveFillP8WhenAttached)
		{
			struct FakeExternalDemand : Vpv::Skeleton::IExternalDemand
			{
				const void* observedHost = nullptr;
				SealObserver sealObs;
				ExternalLiveFill liveFill;
				int setSealCalls = 0;
				int setLiveFillCalls = 0;
				void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
					const std::vector<VpSkeleton::ProductId>&) override {}
				void ClearExternalDemand(const void*, const void*) override {}
				VpSkeleton::LaneLease LeaseFor(const void*, VpSkeleton::ProductId) override { return VpSkeleton::LaneLease(); }
				void SetSealObserver(const void* host, SealObserver observer) override
				{
					observedHost = host;
					sealObs = std::move(observer);
					++setSealCalls;
				}
				void SetExternalLiveFill(const void* host, ExternalLiveFill fill) override
				{
					observedHost = host;
					liveFill = std::move(fill);
					++setLiveFillCalls;
				}
			};
			struct FakeLabelDevice : CameraLink::ILabelDevice
			{
				int produced = 0;
				CameraLink::LabelTarget lastTarget;
				bool Produce(const CameraModel::CameraMotion&, const CameraLink::FieldCopy*, CameraLink::LabelTarget t) override
				{
					++produced;
					lastTarget = t;
					return true;
				}
				pl_tex TextureOf(CameraLink::LabelTarget t) const override
				{
					return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000 + (t.live ? 0x100 : 0) + t.index));
				}
			};

			LaneRig rig(true);
			rig.core.SetFieldSources(rig.lane.Source(VpSkeleton::kCameraFitField), VpSkeleton::LaneLeaseSource());
			rig.core.AttachLane(rig.lane.Source(VpSkeleton::kP7CameraFit));

			FakeLabelDevice labelDev;
			CameraLink::CameraLabelFill fill(rig.lane.Source(VpSkeleton::kP8CameraLabels), *rig.core.Link(), labelDev);
			fill.SetFieldSource(rig.lane.Source(VpSkeleton::kCameraFitField));
			// P-CAMERA-ACQUIRE: P8 reads the P7 record from the P7 slot (CameraLabelFill::SetP7Source; no-op at base).
			CameraLinkTest::TrySetP7Source(fill, rig.lane.Source(VpSkeleton::kP7CameraFit), 0);
			rig.lane.SetLabelFill(&fill);

			// 1. Camera-OFF / unattached state: strictly inert (0 hooks attached, 0 observations, 0 fills).
			Assert::IsFalse(rig.lane.SkeletonHooksAttached());
			Assert::AreEqual(uint64_t(0), rig.lane.SkeletonSealsObserved());
			Assert::AreEqual(uint64_t(0), rig.lane.ExternalP8LiveFills());
			Assert::AreEqual(uint64_t(0), rig.lane.ExternalP8LiveDeclines());

			FakeExternalDemand demand;
			int fakeHost = 0;
			rig.lane.AttachSkeletonHooks(&demand, &fakeHost);
			Assert::IsTrue(rig.lane.SkeletonHooksAttached());
			Assert::IsTrue(static_cast<bool>(demand.sealObs) && static_cast<bool>(demand.liveFill));

			// 2. Negative controls on live-fill hook:
			// (a) Non-P8 external node (kP7CameraFit) is refused immediately without touching CameraLabelFill.
			const VpSkeleton::Node* p7Node = rig.lane.Table()->NodeOf(VpSkeleton::kP7CameraFit);
			const VpSkeleton::Node* p8Node = rig.lane.Table()->NodeOf(VpSkeleton::kP8CameraLabels);
			Assert::IsNotNull(p7Node);
			Assert::IsNotNull(p8Node);
			VpAncestry::Header hdr;
			Assert::IsFalse(demand.liveFill(*p7Node, 1, 0, hdr, 0), L"D-K1: P7 never runs live on render thread");
			Assert::AreEqual(uint64_t(0), rig.lane.ExternalP8LiveDeclines(), L"non-P8 node ignored before P8 decline counter");
			Assert::AreEqual(0, labelDev.produced);

			// (b) P8 live-fill before P7(1) is sealed -> visibly declined (ExternalP8LiveDeclines == 1, fill.Counters().declined == 1).
			CameraLink::CameraLane::Sealed bridgeSealed;
			Assert::IsTrue(rig.Frame(1, bridgeSealed));
			Assert::IsFalse(demand.liveFill(*p8Node, 1, 0, hdr, 0), L"unsealed P7(1) must decline P8 live fill");
			Assert::AreEqual(uint64_t(1), rig.lane.ExternalP8LiveDeclines());
			Assert::AreEqual(uint64_t(0), rig.lane.ExternalP8LiveFills());
			Assert::AreEqual(uint64_t(1), fill.Counters().declined.load());
			CameraLink::CameraLabelsView view;
			Assert::IsFalse(fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, view) || view.available,
				L"negative control: declined live fill never serves stale/invented labels");

			// 3. Positive case: publish P7(2) + p7f(2), seal P7(2) & p7f(2) in the table, then invoke X2 P8 live-fill & seal observer.
			Assert::IsTrue(rig.Frame(2, bridgeSealed));
			rig.Fit(2);
			const VpIndicator::Stamp s2 = rig.indicator->StampOf(2);
			Assert::IsTrue(rig.lane.Table()->Find(VpSkeleton::kP7CameraFit)->Seal(2, [&](const VpAncestry::Header& h) {
				return VpIndicator::SameFor(h.honoured, s2, ~VpIndicator::CounterMask(0))
					? VpSkeleton::SealReason::Accepted : VpSkeleton::SealReason::StampMismatch;
			}).outcome == VpSkeleton::SealOutcome::Sealed);
			Assert::IsTrue(rig.lane.Table()->Find(VpSkeleton::kCameraFitField)->Seal(2, [&](const VpAncestry::Header& h) {
				return VpIndicator::SameFor(h.honoured, s2, ~VpIndicator::CounterMask(0))
					? VpSkeleton::SealReason::Accepted : VpSkeleton::SealReason::StampMismatch;
			}).outcome == VpSkeleton::SealOutcome::Sealed);

			Assert::IsTrue(demand.liveFill(*p8Node, 2, 0, hdr, 0), L"sealed P7(2) + p7f(2) live-fills kP8CameraLabels");
			Assert::AreEqual(uint64_t(1), rig.lane.ExternalP8LiveFills());
			Assert::AreEqual(1, labelDev.produced);
			Assert::IsTrue(labelDev.lastTarget.live && labelDev.lastTarget.index == 0);

			VpSkeleton::ProductFrameResult r7{}, r8{};
			r7.id = VpSkeleton::kP7CameraFit;
			r7.final = VpSkeleton::SealOutcome::Sealed;
			r7.liveFilled = false;
			r8.id = VpSkeleton::kP8CameraLabels;
			r8.final = VpSkeleton::SealOutcome::Sealed;
			r8.liveFilled = true;
			demand.sealObs(2, { r7, r8 });
			Assert::AreEqual(uint64_t(1), rig.lane.SkeletonSealsObserved());
			const CameraLink::CameraLane::SkeletonSealObservation obs = rig.lane.LastSkeletonSeal();
			Assert::AreEqual(uint64_t(2), obs.seq);
			Assert::IsTrue(obs.p7Sealed && obs.p8Sealed && obs.p8LiveFilled);

			// 4. DetachSkeletonHooks clears callbacks on IExternalDemand AND flips alive guard so any retained copy is a no-op.
			const auto staleObsCopy = demand.sealObs;
			const auto staleFillCopy = demand.liveFill;
			rig.lane.DetachSkeletonHooks();
			Assert::IsFalse(rig.lane.SkeletonHooksAttached());
			Assert::IsFalse(static_cast<bool>(demand.sealObs) || static_cast<bool>(demand.liveFill));
			staleObsCopy(99, { r7, r8 });
			Assert::IsFalse(staleFillCopy(*p8Node, 2, 0, hdr, 0));
			Assert::AreEqual(uint64_t(1), rig.lane.SkeletonSealsObserved(), L"alive guard blocks stale observer copy after detach");
			Assert::AreEqual(uint64_t(1), rig.lane.ExternalP8LiveFills(), L"alive guard blocks stale live-fill copy after detach");
		}

		// GAP-15 (Batch 3): CameraLane::SealOne calls fill->MirrorOnTimeInputsToLane(seq) directly even when
		// GapWork did not run, mirroring kP7CameraFit + kCameraFitField into the lane table with ancestorCount == 2,
		// while omitting kCameraFitField fails closed.
		BEGIN_TEST_METHOD_ATTRIBUTE(SealOneMirrorsOnTimeInputsDirectlyWithoutGapWorkAndFailsClosedWhenFieldMissing)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SealOneMirrorsOnTimeInputsDirectlyWithoutGapWorkAndFailsClosedWhenFieldMissing)
		{
			struct CountingLabelDevice : CameraLink::ILabelDevice
			{
				VpSkeleton::SlotTable* laneTable = nullptr;
				int produced = 0;
				bool mirroredInputsSealed = false;
				bool Produce(const CameraModel::CameraMotion& rec, const CameraLink::FieldCopy*, CameraLink::LabelTarget) override
				{
					++produced;
					if (laneTable != nullptr)
					{
						VpSkeleton::SlotSet* p7 = laneTable->Find(VpSkeleton::kP7CameraFit);
						VpSkeleton::SlotSet* pf = laneTable->Find(VpSkeleton::kCameraFitField);
						mirroredInputsSealed = p7 != nullptr && pf != nullptr
							&& p7->StateOf(rec.seq) == VpSkeleton::SlotState::Sealed
							&& pf->StateOf(rec.seq) == VpSkeleton::SlotState::Sealed
							&& p7->Read(rec.seq, true).kind == VpSkeleton::ReadInfo::Ring
							&& pf->Read(rec.seq, true).kind == VpSkeleton::ReadInfo::Ring;
					}
					return true;
				}
				pl_tex TextureOf(CameraLink::LabelTarget t) const override
				{
					return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000 + (t.live ? 0x100 : 0) + t.index));
				}
			};

			// Separate on-time table where P7 + kCameraFitField are published, and a lane with P8 labels enabled.
			CameraLinkTest::Rig onTimeRig{ 2, CameraLinkTest::SynthDims() };
			FrameAnalysis::Store onTimeStore;
			CameraLink::CameraLinkCore onTimeCore(onTimeStore);
			CameraLink::CameraLinkSettings on;
			on.p7Wanted = true;
			on.deterministic = true;
			onTimeCore.OnSettings(on);
			onTimeCore.SetFieldSources(onTimeRig.FieldSource(), VpSkeleton::LaneLeaseSource());
			onTimeCore.AttachGraph(onTimeRig.table.get(), onTimeRig.bytes.get(), onTimeRig.indicator.get());
			CameraLink::TimingFacts tf;
			tf.measuredSourceHz = 24;
			onTimeCore.SetTimingFacts(tf);
			onTimeCore.Producer()->NoteTiming();

			LaneRig laneRig(/*withLabels=*/true);
			CountingLabelDevice dev;
			dev.laneTable = laneRig.lane.Table();
			CameraLink::CameraLabelFill fill(*laneRig.lane.Table(), *onTimeCore.Link(), dev, laneRig.indicator.get());
			fill.SetFieldSource(laneRig.lane.Source(VpSkeleton::kCameraFitField));
			CameraLinkTest::TrySetP7Source(fill, laneRig.lane.Source(VpSkeleton::kP7CameraFit), 0);
			fill.SetOnTimeSources(CameraLinkTest::P7SourceOf(onTimeRig), onTimeRig.FieldSource());
			laneRig.lane.SetLabelFill(&fill);

			// Publish P7 + kCameraFitField ONLY on onTimeRig for seq = 1 (NEVER calling GapWork!).
			onTimeRig.PublishInputs(1);
			CameraLink::FramePhaseFacts f1;
			f1.seq = 1;
			onTimeCore.SubmitField(CameraLinkTest::PanJob(1, 8).field, f1);
			onTimeCore.ProcessPending();

			// Advance laneRig frames 1..kLag first (which seals warm-up seq = 0 with no on-time P7/FitField),
			// then snapshot P8 counters and advance seq = 1 + kLag so SealOne(1) executes directly inside OnFrame.
			CameraLink::CameraLane::Sealed sealed;
			for (uint64_t s = 1; s <= kLag; ++s)
				Assert::IsTrue(laneRig.Frame(s, sealed));
			VpSkeleton::SlotSet* p8Slot = laneRig.lane.Table()->Find(VpSkeleton::kP8CameraLabels);
			Assert::IsNotNull(p8Slot);
			const uint64_t missingBeforeSeal1 = p8Slot->Counters().inputMissing.load();
			const uint64_t invalidBeforeSeal1 = p8Slot->Counters().invalid.load();
			Assert::IsTrue(laneRig.Frame(1 + kLag, sealed));
			const bool sealedOne = sealed.any && sealed.seq == 1;
			Assert::IsTrue(sealedOne, L"SealOne(1) executed at seq = 1 + kLag");
			Assert::IsTrue(sealed.p7Published, L"SealOne(1) mirrored kP7CameraFit from on-time table and sealed it");
			Assert::AreEqual(1, dev.produced, L"SealOne(1) live-filled kP8CameraLabels from mirrored inputs without GapWork");
			Assert::IsTrue(dev.mirroredInputsSealed,
				L"SealOne(1) sealed both mirrored kP7CameraFit(1) and kCameraFitField(1) as Ring slots before FillLive");
			Assert::AreEqual(uint64_t(1), p8Slot->Counters().live.load(),
				L"SealOne(1) live-filled kP8CameraLabels once");
			Assert::AreEqual(missingBeforeSeal1, p8Slot->Counters().inputMissing.load(),
				L"SealOne(1) had zero inputMissing refusals for kP8CameraLabels");
			Assert::AreEqual(invalidBeforeSeal1, p8Slot->Counters().invalid.load(),
				L"SealOne(1) had zero invalid seals for kP8CameraLabels");
			Assert::AreEqual(uint64_t(0), p8Slot->Counters().invalid.load(),
				L"kP8CameraLabels had zero invalid seals overall");

			// Paired pre-ReleaseAfter provenance verification: SealOne(1) calls ReleaseAfter(1) immediately after Resolve(1),
			// releasing history-0 kP8CameraLabels(1). Mirror + Resolve on a clean lane before ReleaseAfter(1) to inspect header.
			{
				LaneRig provRig(/*withLabels=*/true);
				CountingLabelDevice provDev;
				provDev.laneTable = provRig.lane.Table();
				CameraLink::CameraLabelFill provFill(*provRig.lane.Table(), *onTimeCore.Link(), provDev, provRig.indicator.get());
				provFill.SetFieldSource(provRig.lane.Source(VpSkeleton::kCameraFitField));
				CameraLinkTest::TrySetP7Source(provFill, provRig.lane.Source(VpSkeleton::kP7CameraFit), 0);
				provFill.SetOnTimeSources(CameraLinkTest::P7SourceOf(onTimeRig), onTimeRig.FieldSource());
				CameraLink::CameraLane::Sealed provSealed;
				for (uint64_t s = 1; s <= kLag; ++s)
					Assert::IsTrue(provRig.Frame(s, provSealed));
				Assert::IsTrue(provFill.MirrorOnTimeInputsToLane(1),
					L"paired provenance check: MirrorOnTimeInputsToLane(1) mirrors P7 + kCameraFitField directly");
				provRig.lane.Table()->Resolve(1, provRig.indicator->StampOf(1),
					[&provFill](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& hdr, uint32_t) -> bool {
						return n.id == VpSkeleton::kP8CameraLabels && provFill.FillLive(s, live, hdr);
					});
				Assert::AreEqual(1, provDev.produced, L"paired Resolve(1) live-filled kP8CameraLabels");
				Assert::IsTrue(provDev.mirroredInputsSealed,
					L"paired Resolve(1) sealed mirrored kP7CameraFit(1) and kCameraFitField(1) as Ring slots");
				VpSkeleton::SlotSet* provP8 = provRig.lane.Table()->Find(VpSkeleton::kP8CameraLabels);
				Assert::IsNotNull(provP8);
				const VpSkeleton::ReadInfo p8Info = provP8->Read(1, true);
				Assert::IsTrue(p8Info.header != nullptr && p8Info.header->ancestorCount == 2u,
					L"SealOne(1) sealed kP8CameraLabels with 2-ancestor provenance");
				provRig.lane.Table()->ReleaseAfter(1);
			}

			// Negative control (seq = 2): on-time has P7(2) but NO kCameraFitField(2) -> MirrorOnTimeInputsToLane(2) returns false.
			// Re-attach onTimeCore after clearing field sources so the worker's env drops fieldLeaseSource.
			onTimeCore.SetFieldSources(VpSkeleton::LaneLeaseSource(), VpSkeleton::LaneLeaseSource());
			onTimeCore.AttachGraph(onTimeRig.table.get(), onTimeRig.bytes.get(), onTimeRig.indicator.get());
			onTimeRig.PublishInputs(2);
			CameraLink::FramePhaseFacts f2;
			f2.seq = 2;
			onTimeCore.SubmitField(CameraLinkTest::PanJob(2, 8).field, f2);
			onTimeCore.ProcessPending();
			Assert::IsTrue(onTimeRig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(2) == VpSkeleton::SlotState::Published,
				L"negative control premise: on-time kP7CameraFit(2) is published");
			Assert::IsTrue(onTimeRig.table->Find(VpSkeleton::kCameraFitField)->StateOf(2) == VpSkeleton::SlotState::Empty,
				L"negative control premise: on-time kCameraFitField(2) is absent");
			Assert::IsFalse(fill.MirrorOnTimeInputsToLane(2),
				L"negative control: MirrorOnTimeInputsToLane(2) fails closed when on-time kCameraFitField is missing");
		}
	};
}
