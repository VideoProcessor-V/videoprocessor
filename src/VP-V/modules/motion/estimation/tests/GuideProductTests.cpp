// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// Camera link K4-1/2: the p7g_camera_guide declaration pins (d = 0: P7 read at lag 0), and lane == live (the same unit
// BuildGuide, byte-equal); a late lane result is discarded. CPU only.
#include "CameraLinkTestSupport.h"
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceScheduler.h>

#include <map>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		struct Link : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> rec;
			std::shared_ptr<const CameraLink::FieldCopy> field;
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return rec; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t s) const override { return s >= 1 ? rec : nullptr; }
			// CP-A1-D4-CAMLABEL-FIELDCOPY: the pool entry gives the record only (the fit field is the p7f_camera_fit_field product).
			bool FitEntryOf(uint64_t s, std::shared_ptr<const CameraModel::CameraMotion>& outRec) const override
			{
				outRec = CausalRecord(s);
				return outRec != nullptr;
			}
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView&) override { return false; }
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }

			// P-CAMERA-ACQUIRE Addendum 2: the scheduler reads camera(N) and its on-time verdict from the P7 SLOT. `rec` is mirrored there
			// for the frames these tests guide (as CausalRecord serves it for every s >= 1; frame 0 stays empty). Wire() gives a scheduler
			// the slot; at the base it has no slot seam and keeps reading this link (unchanged).
			static constexpr uint64_t kLastFrame = 4;
			CameraLinkTest::P7SlotFeed feed;
			void Wire(CameraLink::GuidanceScheduler& s) { CameraLinkTest::TrySetP7Source(s, feed.Source(), 0); }
		};

		void Fill(Link& l)
		{
			CameraSynth::Field f(CameraSynth::Grid4K());
			f.FromModel(CameraSynth::PanModel(12, 0));
			f.AddNoise(0.05, 11);
			l.field = CameraLinkTest::CopyOf(f, 1);
			CameraModel::Fitter fitter;
			l.rec = std::make_shared<const CameraModel::CameraMotion>(fitter.Fit(f.Input(1.0 / 24, 1)));
			for (uint64_t s = 1; s <= Link::kLastFrame; ++s)
				Assert::IsTrue(l.feed.Put(s, *l.rec), L"premise: camera(s) mirrored into the P7 slot");
		}

		CameraLink::GuidanceSettings Settings()
		{
			CameraLink::GuidanceSettings s;
			s.switches.modelGlobal = s.switches.narrowWindow = s.switches.e1Skip = s.switches.staticGate = true;
			return s;
		}
	}

	TEST_CLASS(GuideProductTests)
	{
	public:
		TEST_METHOD(DeclarationIsPinned)
		{
			using namespace VpSkeleton;
			Assert::AreEqual(int(kSourceIdentity) + 1, int(kP7gCameraGuide), L"registered right after P14 (doc 72 item 1)");
			const Registry reg = SkeletonProducts();
			const char* why = "";
			Assert::IsTrue(reg.Validate(&why), L"dense, inputs known, no cycle");
			Assert::AreEqual(size_t(kSkeletonProductEnd), reg.Size());
			const ProductDecl& p = reg.Get(kP7gCameraGuide);
			Assert::AreEqual(std::string("p7g_camera_guide"), std::string(p.token));
			Assert::IsTrue(p.backend == Backend::Cpu && p.tier == Tier::T0 && p.residency == Residency::SystemRam);
			Assert::AreEqual(2, int(p.inputCount));
			Assert::AreEqual(int(kP7CameraFit), int(p.inputs[0].product));
			Assert::AreEqual(0, int(p.inputs[0].lag), L"d = 0: camera(N) = P7(N), the fit of the same pair");
			Assert::AreEqual(int(kP4SourceStats), int(p.inputs[1].product));
			Assert::AreEqual(0, int(p.inputs[1].lag));
			Assert::AreEqual(uint32_t(20), uint32_t(p.size.terms[0].bytesPerCell));
			Dims d4k;
			d4k.width = 3840; d4k.height = 2160;
			Assert::AreEqual(uint64_t(240u * 135u * 20u + 256u), BytesOf(p.size, d4k), L"about 0.6 MB at 4K");
			Assert::AreEqual(0, int(kGuideDefaultLag), L"the registered lag is 0: there is no measured lag and no late path");
			// The row and the consumer (registered in core/ProductCatalog.h).
			const Catalog::ProductRow* row = Catalog::RowOf(kP7gCameraGuide);
			Assert::IsNotNull(row);
			Assert::AreEqual(int(kP7gCameraGuide), int(row->id));
			Assert::AreEqual(CameraLink::kCameraUnitVersion, row->unitVersion, L"same unit as P7..P9");
			const auto consumers = Catalog::ConsumersOf(kP7gCameraGuide);
			Assert::AreEqual(size_t(1), consumers.size());
			const ConsumerDecl& c = consumers[0]->decl;
			Assert::AreEqual(1, int(c.count));
			Assert::AreEqual(int(kP7gCameraGuide), int(c.consumes[0].product));
		}

		TEST_METHOD(AGraphWithTheGuideConsumerReadsP7AtLagZeroAndBuilds)
		{
			using namespace VpSkeleton;
			const Registry reg = SkeletonProducts();
			const auto consumers = Catalog::ConsumersOf(kP7gCameraGuide);
			Assert::AreEqual(size_t(1), consumers.size());
			std::vector<ConsumerDecl> cs;
			cs.push_back(consumers[0]->decl);
			const Graph g = BuildGraph(reg, cs, CameraLinkTest::Settings(2));
			Assert::IsTrue(g.valid, L"valid graph");
			Assert::IsTrue(g.Has(kP7gCameraGuide) && g.Has(kP7CameraFit) && g.Has(kP4SourceStats));
			Assert::AreEqual(int(reg.Get(kP7CameraFit).history), int(g.Find(kP7CameraFit)->historyFull),
				L"d = 0: the guide keeps no extra P7 history");
			const Graph none = BuildGraph(reg, {}, CameraLinkTest::Settings(2));
			Assert::IsFalse(none.Has(kP7gCameraGuide), L"absent when nobody wants it");
		}

		TEST_METHOD(LaneAndLiveResultsAreByteEqual)
		{
			Link link;
			Fill(link);
			CameraLink::GuidanceScheduler lane(link, Settings());
			link.Wire(lane);
			CameraLink::GuidanceScheduler live(link, Settings());
			link.Wire(live);
			Assert::IsTrue(lane.PublishLane(3), L"the worker published first");
			const CameraLink::GuideResult a = lane.Guide(3);
			const CameraLink::GuideResult b = live.Guide(3);
			Assert::IsTrue(a.fromLane && !b.fromLane);
			Assert::IsTrue(a.frame != nullptr && b.frame != nullptr);
			Assert::IsTrue(CameraLink::SameGuide(*a.frame, *b.frame), L"same function, same bytes");
			Assert::IsTrue(a.frame->HasBlocks());
			Assert::AreEqual(uint64_t(1), lane.Counters().fromLane);
			Assert::AreEqual(uint64_t(1), live.Counters().fromLive);
		}

		TEST_METHOD(ALateLaneResultIsDiscardedNotMerged)
		{
			Link link;
			Fill(link);
			CameraLink::GuidanceScheduler s(link, Settings());
			link.Wire(s);
			const CameraLink::GuideResult live = s.Guide(3);
			Assert::IsTrue(live.frame != nullptr && !live.fromLane);
			Assert::IsFalse(s.PublishLane(3), L"the render asked first");
			Assert::AreEqual(uint64_t(1), s.Counters().laneDiscarded);
			// A second ask recomputes live (the lane slot was never filled).
			const CameraLink::GuideResult again = s.Guide(3);
			Assert::IsFalse(again.fromLane);
			Assert::IsTrue(CameraLink::SameGuide(*live.frame, *again.frame));
		}

		TEST_METHOD(BuildGuideIsDeterministic)
		{
			Link link;
			Fill(link);
			CameraLink::GuideInputs in;
			in.record = link.rec.get();
			in.prevField = link.field.get();
			in.ctx.nextPairSeconds = 1.0 / 24;
			const CameraLink::GuidanceSettings s = Settings();
			const CameraLink::GuideResult a = CameraLink::BuildGuide(s.switches, s.config, in);
			const CameraLink::GuideResult b = CameraLink::BuildGuide(s.switches, s.config, in);
			Assert::IsTrue(a.frame && b.frame && CameraLink::SameGuide(*a.frame, *b.frame));
			// A cut flag changes the plan (skip), proving the P4(N) flags are inputs.
			in.ctx.cut = true;
			CameraModel::MeasurementSwitches cs = s.switches;
			cs.cutSkip = true;
			const CameraLink::GuideResult c = CameraLink::BuildGuide(cs, s.config, in);
			Assert::IsTrue(c.frame != nullptr && c.frame->skipMatcher);
		}
		TEST_METHOD(LaneAndLiveStayByteEqualWhileTheGovernorIsTripped)
		{
			Link link;
			Fill(link);
			CameraLink::GuidanceSettings st = Settings();
			CameraLink::GuidanceScheduler lane(link, st);
			link.Wire(lane);
			CameraLink::GuidanceScheduler live(link, st);
			link.Wire(live);
			// Trip both governors (narrow + E1 off, model global / static stay).
			const float bad[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			for (CameraLink::GuidanceScheduler* s : { &lane, &live })
			{
				Assert::IsTrue(s->Guide(3, 1.0 / 24).frame != nullptr);
				s->OnCounts(3, bad, 1.0 / 24);
				Assert::IsTrue(s->Governor().Tripped());
			}
			Assert::IsTrue(lane.PublishLane(4), L"the lane builds under the governed switches");
			const CameraLink::GuideResult a = lane.Guide(4, 1.0 / 24);
			const CameraLink::GuideResult b = live.Guide(4, 1.0 / 24);
			Assert::IsTrue(a.fromLane && !b.fromLane);
			Assert::IsTrue(a.frame != nullptr && b.frame != nullptr);
			Assert::IsTrue(CameraLink::SameGuide(*a.frame, *b.frame));
			Assert::IsFalse(a.frame->narrow || a.frame->e1Skip, L"narrow and E1 are off while tripped, lane and live alike");
			Assert::IsTrue(a.frame->useModelGlobal);
		}

		TEST_METHOD(ALaneResultBuiltBeforeTheTripIsNotUsedAfterIt)
		{
			Link link;
			Fill(link);
			CameraLink::GuidanceScheduler s(link, Settings());
			link.Wire(s);
			Assert::IsFalse(s.PublishLane(0), L"no camera(0): nothing to build, nothing stored");
			Assert::AreEqual(uint64_t(0), s.Counters().lanePublished);
			Assert::IsTrue(s.PublishLane(4));   // built with narrow + E1 on
			const float bad[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
			Assert::IsTrue(s.Guide(3, 1.0 / 24).frame != nullptr);
			s.OnCounts(3, bad, 1.0 / 24);
			Assert::IsTrue(s.Governor().Tripped());
			const CameraLink::GuideResult g2 = s.Guide(4, 1.0 / 24);
			Assert::IsFalse(g2.fromLane, L"different governed switches: computed live, the stale lane result is dropped");
			Assert::IsTrue(g2.frame != nullptr && !g2.frame->narrow);
		}
	};
}
