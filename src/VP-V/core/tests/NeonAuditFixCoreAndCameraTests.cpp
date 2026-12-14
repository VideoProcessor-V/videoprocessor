// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Neon Audit Fix Regression Suite — Cluster 2 (Core VRAM/Slots, Skeleton Lag, PlNetRunner, Warmups & Camera Smoother/Labels)
// Covers AUD-07, AUD-08, AUD-09, AUD-10, AUD-26, AUD-27 with non-circular ground truth and in-test negative controls. C++14.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <afxwin.h>
#include "CppUnitTest.h"

#include <VP-V/core/Indicator.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/lib/FileFrameTiming.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/host/VpvPreparedAnalysisOwner.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelGeometry.h>
#include <VP-V/modules/motion/estimation/global_model/GlobalModelTemporal.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/scaling/rebase/RebaseWarmup.h>
#include <VP-V/nets/PlNetRunner.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <atomic>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
namespace NeonAuditFixCoreAndCameraNs
{
	namespace
	{
		struct RecordingLabelDevice : CameraLink::ILabelDevice
		{
			int produced = 0;
			uint64_t lastSeq = ~uint64_t(0);
			double lastMarker = 0.0;
			int lastFieldGridW = 0;

			bool Produce(const CameraModel::CameraMotion& rec, const CameraLink::FieldCopy* field, CameraLink::LabelTarget) override
			{
				++produced;
				lastSeq = rec.seq;
				lastMarker = rec.params.h[2];
				lastFieldGridW = field ? field->gridW : 0;
				return true;
			}

			pl_tex TextureOf(CameraLink::LabelTarget t) const override
			{
				return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x4000u + (t.live ? 0x100u : 0u) + static_cast<uintptr_t>(t.index)));
			}
		};

		struct StubCameraLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override
			{
				return std::shared_ptr<const CameraModel::CameraMotion>();
			}
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override
			{
				return std::shared_ptr<const CameraModel::CameraMotion>();
			}
			bool FitEntryOf(uint64_t, std::shared_ptr<const CameraModel::CameraMotion>& rec) const override
			{
				rec.reset();
				return false;
			}
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView&) override
			{
				return false;
			}
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override
			{
				return std::shared_ptr<const CameraModel::GuidanceFrame>();
			}
		};

		struct MiniLabelRig
		{
			VpSkeleton::Graph graph;
			std::unique_ptr<VpSkeleton::SlotTable> table;
			std::unique_ptr<VpSkeleton::CpuBuffers> p7Bytes;
			std::unique_ptr<VpSkeleton::CpuBuffers> fieldBytes;
			std::unique_ptr<VpIndicator::Indicator> indicator;
			uint64_t gen = 1;

			explicit MiniLabelRig(uint64_t generation) : gen(generation)
			{
				VpSkeleton::GraphSettings gs;
				gs.dims.width = 320;
				gs.dims.height = 160;
				gs.laneLead = 2;
				gs.queueDepth = 6;
				gs.lookAheadWalk = 2;
				gs.ofaPresent = true;

				CameraLink::CameraDemandInput din;
				din.active[static_cast<int>(CameraLink::CameraConsumer::Diagnostics)] = true;
				din.active[static_cast<int>(CameraLink::CameraConsumer::TemporalDetail)] = true;
				std::vector<VpSkeleton::ConsumerDecl> consumers;
				CameraLink::DeclareCameraConsumers(din, consumers);

				graph = VpSkeleton::BuildGraph(VpSkeleton::SkeletonProducts(), consumers, gs);
				table.reset(new VpSkeleton::SlotTable(graph));
				const VpSkeleton::Node* np7 = table->NodeOf(VpSkeleton::kP7CameraFit);
				const VpSkeleton::Node* npf = table->NodeOf(VpSkeleton::kCameraFitField);
				p7Bytes.reset(new VpSkeleton::CpuBuffers(*np7));
				fieldBytes.reset(new VpSkeleton::CpuBuffers(*npf));
				indicator.reset(new VpIndicator::Indicator(1, 64));

				PublishPrerequisites(0);
				table->Resolve(0, indicator->Seal(0), [](const VpSkeleton::Node& n, uint64_t, int, VpAncestry::Header&, uint32_t) {
					return n.id != VpSkeleton::kP7CameraFit && n.id != VpSkeleton::kCameraFitField &&
						n.id != VpSkeleton::kP8CameraLabels && n.id != VpSkeleton::kP9CameraSmoothed;
				});
			}

			void PublishPrerequisites(uint64_t seq)
			{
				for (size_t i = 0; i < table->Count(); ++i)
				{
					const VpSkeleton::Node& n = table->NodeAt(i);
					if (n.id == VpSkeleton::kP7CameraFit || n.id == VpSkeleton::kCameraFitField ||
						n.id == VpSkeleton::kP8CameraLabels || n.id == VpSkeleton::kP9CameraSmoothed)
						continue;
					VpSkeleton::SlotSet& s = table->At(i);
					VpSkeleton::LaneTicket t;
					if (s.Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) != VpSkeleton::ClaimResult::Claimed)
						continue;
					VpAncestry::Header& hdr = s.LaneHeader(t);
					VpSkeleton::LaneInputs pins;
					table->LaneAncestors(n.id, seq, hdr, pins);
					hdr.honoured = indicator->StampOf(seq);
					s.Publish(t);
					pins.Unpin();
				}
			}

			VpSkeleton::LaneLeaseSource P8Lease()
			{
				VpSkeleton::SlotTable* t = table.get();
				VpIndicator::Indicator* ind = indicator.get();
				const uint64_t g = gen;
				return [t, ind, g]() {
					VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(t, nullptr, ind);
					l.generation = g;
					return l;
				};
			}

			VpSkeleton::LaneLeaseSource P7Lease()
			{
				VpSkeleton::SlotTable* t = table.get();
				VpSkeleton::CpuBuffers* b = p7Bytes.get();
				VpIndicator::Indicator* ind = indicator.get();
				const uint64_t g = gen;
				return [t, b, ind, g]() {
					VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(t, b, ind);
					l.generation = g;
					return l;
				};
			}

			VpSkeleton::LaneLeaseSource FieldLease()
			{
				VpSkeleton::SlotTable* t = table.get();
				VpSkeleton::CpuBuffers* b = fieldBytes.get();
				VpIndicator::Indicator* ind = indicator.get();
				const uint64_t g = gen;
				return [t, b, ind, g]() {
					VpSkeleton::LaneLease l = VpSkeleton::LaneLease::Borrow(t, b, ind);
					l.generation = g;
					return l;
				};
			}

			bool PublishP7AndField(uint64_t seq, double marker)
			{
				constexpr int kGW = 20, kGH = 10;
				CameraLink::FieldCopy f;
				f.seq = seq;
				f.pairFrom = seq - 1;
				f.pairTo = seq;
				f.gridW = kGW;
				f.gridH = kGH;
				f.blockSize = 16.0;
				f.fwdX.assign(static_cast<size_t>(kGW * kGH), static_cast<float>(marker));
				f.fwdY.assign(static_cast<size_t>(kGW * kGH), 0.0f);
				f.fwdTrust.assign(static_cast<size_t>(kGW * kGH), 1.0f);

				CameraModel::CameraMotion rec{};
				rec.seq = seq;
				rec.pairFrom = seq - 1;
				rec.pairTo = seq;
				rec.pairSeconds = 1.0 / 24.0;
				rec.valid = true;
				rec.reason = CameraModel::Reason::Ok;
				rec.picture = { 0, 0, 320, 160 };
				rec.params.type = CameraModel::ModelType::Similarity;
				rec.params.h[2] = marker;
				rec.smoothedParams = rec.params;
				rec.confidence = 0.95;
				rec.blockGridW = kGW;
				rec.blockGridH = kGH;
				auto blocks = std::make_shared<CameraModel::BlockData>();
				blocks->gridW = kGW;
				blocks->gridH = kGH;
				blocks->blockSize = 16.0;
				blocks->modelX.assign(static_cast<size_t>(kGW * kGH), static_cast<float>(marker));
				blocks->modelY.assign(static_cast<size_t>(kGW * kGH), 0.0f);
				blocks->resX.assign(static_cast<size_t>(kGW * kGH), 0.0f);
				blocks->resY.assign(static_cast<size_t>(kGW * kGH), 0.0f);
				blocks->label.assign(static_cast<size_t>(kGW * kGH), static_cast<uint8_t>(CameraModel::Label::Camera));
				blocks->tinyMover.assign(static_cast<size_t>(kGW * kGH), 0u);
				blocks->excluded.assign(static_cast<size_t>(kGW * kGH), 0u);
				rec.blocks = blocks;

				const VpIndicator::Stamp stamp = indicator->StampOf(seq);

				VpSkeleton::SlotSet* p7 = table->Find(VpSkeleton::kP7CameraFit);
				VpSkeleton::LaneTicket tp7;
				if (!p7 || p7->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &tp7) != VpSkeleton::ClaimResult::Claimed)
					return false;
				VpAncestry::Header& hp7 = p7->LaneHeader(tp7);
				VpSkeleton::LaneInputs pins7;
				table->LaneAncestors(VpSkeleton::kP7CameraFit, seq, hp7, pins7);
				uint8_t* dst7 = p7Bytes->Ring(static_cast<size_t>(tp7.slot));
				std::memset(dst7, 0, p7Bytes->Bytes());
				if (CameraLink::EncodeRecordPod(rec, dst7, p7Bytes->Bytes()) == 0)
				{
					pins7.Unpin();
					p7->Abandon(tp7);
					return false;
				}
				hp7.honoured = stamp;
				const bool ok7 = (p7->Publish(tp7) == VpSkeleton::PublishResult::Published);
				pins7.Unpin();
				if (!ok7)
					return false;

				VpSkeleton::SlotSet* pf = table->Find(VpSkeleton::kCameraFitField);
				VpSkeleton::LaneTicket tpf;
				if (!pf || pf->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &tpf) != VpSkeleton::ClaimResult::Claimed)
					return false;
				VpAncestry::Header& hpf = pf->LaneHeader(tpf);
				VpSkeleton::LaneInputs pinsF;
				table->LaneAncestors(VpSkeleton::kCameraFitField, seq, hpf, pinsF);
				uint8_t* dstF = fieldBytes->Ring(static_cast<size_t>(tpf.slot));
				std::memset(dstF, 0, fieldBytes->Bytes());
				if (CameraLink::EncodeFitFieldPod(f, dstF, fieldBytes->Bytes()) == 0)
				{
					pinsF.Unpin();
					pf->Abandon(tpf);
					return false;
				}
				hpf.honoured = stamp;
				const bool okF = (pf->Publish(tpf) == VpSkeleton::PublishResult::Published);
				pinsF.Unpin();
				return okF;
			}
		};
	}

	TEST_CLASS(NeonAuditFixCoreAndCameraTests)
	{
	public:
		// AUD-07: FixedLagSmoother preserves Rotation3D projective chirp (h[6] != 0) on pure Rotation3D windows,
		// upgrades mixed [Rotation3D, Similarity, Similarity] windows instead of failing SolveMinimal(Similarity, 4),
		// and promotes Compose(Rotation3D, Similarity) to Homography so Invert preserves projective terms.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud07_CameraSmootherRotation3DPreservesProjectiveChirpAndPromotesCompose)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud07_CameraSmootherRotation3DPreservesProjectiveChirpAndPromotesCompose)
		{
			const CameraModel::Rect pic{ 0, 0, 1920, 1080 };
			const double focal = std::hypot(1920.0, 1080.0);
			const CameraModel::Params gtRot = CameraModel::ComposeRotation3D(0.0, 0.015, 0.0, focal);
			Assert::AreEqual(int(CameraModel::ModelType::Rotation3D), int(gtRot.type));
			Assert::IsTrue(std::fabs(gtRot.h[6]) > 1.0e-7, L"Ground-truth Rotation3D yaw must carry non-zero projective h20");

			// Negative control proving the pre-fix bug: SolveMinimal(Similarity, 4) returns false because MinimalCount(Similarity) == 2.
			CameraModel::Sample fourCorners[4]{};
			fourCorners[0] = { -960.0, -540.0, 12.0, 0.0, 1.0 };
			fourCorners[1] = {  960.0, -540.0, 12.5, 0.0, 1.0 };
			fourCorners[2] = { -960.0,  540.0, 12.0, 0.0, 1.0 };
			fourCorners[3] = {  960.0,  540.0, 12.5, 0.0, 1.0 };
			CameraModel::Params failedSim{};
			Assert::IsFalse(CameraModel::SolveMinimal(CameraModel::ModelType::Similarity, fourCorners, 4, failedSim),
				L"AUD-07 negative control: SolveMinimal(Similarity, count=4) returns false");

			// 1. Pure 3-frame Rotation3D window preserves ModelType::Rotation3D and matches ground-truth yaw across all 4 corners.
			{
				CameraModel::FixedLagSmoother smoother(1);
				for (uint64_t seq = 1; seq <= 3; ++seq)
				{
					CameraModel::CameraMotion rec{};
					rec.seq = seq;
					rec.valid = true;
					rec.reason = CameraModel::Reason::Ok;
					rec.picture = pic;
					rec.pairSeconds = 1.0 / 24.0;
					rec.params = gtRot;
					smoother.Push(rec);
				}
				CameraModel::Params sm{};
				Assert::IsTrue(smoother.Smoothed(2, sm), L"AUD-07: Pure Rotation3D window must smooth cleanly");
				Assert::AreEqual(int(CameraModel::ModelType::Rotation3D), int(sm.type),
					L"AUD-07: Pure Rotation3D window must preserve ModelType::Rotation3D");
				Assert::IsTrue(std::fabs(sm.h[6] - gtRot.h[6]) <= 1.0e-6,
					L"AUD-07: Smoothed Rotation3D must preserve projective chirp h20");
				Assert::IsTrue(CameraModel::MaxCornerDifference(sm, gtRot, pic) <= 1.0e-4);
			}

			// 2. Mixed [Rotation3D, Similarity, Similarity] window upgrades to projective 4-corner fit and succeeds.
			CameraModel::SimilarityRates simRates{};
			simRates.tx = 240.0;
			const CameraModel::Params simPan = CameraModel::FromSimilarity(simRates, 1.0 / 24.0);
			{
				CameraModel::FixedLagSmoother mixed(1);
				for (uint64_t seq = 1; seq <= 3; ++seq)
				{
					CameraModel::CameraMotion rec{};
					rec.seq = seq;
					rec.valid = true;
					rec.reason = CameraModel::Reason::Ok;
					rec.picture = pic;
					rec.pairSeconds = 1.0 / 24.0;
					rec.params = (seq == 1) ? gtRot : simPan;
					mixed.Push(rec);
				}
				CameraModel::Params smMixed{};
				Assert::IsTrue(mixed.Smoothed(2, smMixed),
					L"AUD-07: Mixed Rotation3D + Similarity window with Similarity centre must succeed");
				Assert::IsFalse(CameraModel::IsDegenerate(smMixed, pic));
			}

			// 3. Compose(Rotation3D, Similarity) promotes to Homography so Invert(composed) is exact projective inverse.
			{
				bool compOk = false;
				const CameraModel::Params composed = CameraModel::Compose(gtRot, simPan, &compOk);
				Assert::IsTrue(compOk);
				Assert::AreEqual(int(CameraModel::ModelType::Homography), int(composed.type),
					L"AUD-07: Compose(Rotation3D, Similarity) must promote to Homography rather than affine Similarity");
				bool invOk = false;
				const CameraModel::Params inv = CameraModel::Invert(composed, &invOk);
				Assert::IsTrue(invOk);
				const CameraModel::Params roundTrip = CameraModel::Compose(composed, inv, &compOk);
				Assert::IsTrue(compOk);
				Assert::IsTrue(CameraModel::MaxCornerDifference(roundTrip, CameraModel::IdentityParams(CameraModel::ModelType::Homography), pic) <= 1.0e-5,
					L"AUD-07: Invert(Compose(Rotation3D, Similarity)) must preserve projective terms");
			}
		}

		// AUD-08: CameraLabelFill reads on-time P7 + FitField sources in NextSeq, RunLane, and LabelsFor (ReadP7Record)
		// when lag-bridge P7 is empty because ahead-fit published on-time.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud08_CameraLabelFillServesLabelsFromOnTimeP7WhenBridgeSlotIsEmpty)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud08_CameraLabelFillServesLabelsFromOnTimeP7WhenBridgeSlotIsEmpty)
		{
			StubCameraLink stubLink;

			// Positive case: bridge rig has prerequisites for seq=1 (no P7/FitField), while onTimeRig has P7 + FitField for seq=1.
			{
				MiniLabelRig bridgeRig(10);
				MiniLabelRig onTimeRig(20);
				bridgeRig.PublishPrerequisites(1);
				onTimeRig.PublishPrerequisites(1);
				Assert::IsTrue(onTimeRig.PublishP7AndField(1, 37.5));

				RecordingLabelDevice dev;
				CameraLink::CameraLabelFill fill(onTimeRig.P8Lease(), stubLink, dev);
				fill.SetP7Source(bridgeRig.P7Lease());
				fill.SetFieldSource(bridgeRig.FieldLease());
				fill.SetOnTimeSources(onTimeRig.P7Lease(), onTimeRig.FieldLease());
				fill.OnFrameStart(1, 1);

				Assert::IsTrue(fill.GapWork()->HasWork(),
					L"AUD-08: NextSeq must see on-time P7 + FitField even when lag-bridge P7 is empty");
				fill.GapWork()->RunChunk(1000);
				Assert::AreEqual(1, dev.produced, L"AUD-08: RunLane must produce P8 from on-time P7 + FitField");
				Assert::IsTrue(std::fabs(dev.lastMarker - 37.5) <= 1.0e-6);

				onTimeRig.table->Resolve(1, onTimeRig.indicator->Seal(1),
					[&fill](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& h, uint32_t) {
						if (n.id == VpSkeleton::kP8CameraLabels)
							return fill.FillLive(s, live, h);
						return n.id != VpSkeleton::kP7CameraFit && n.id != VpSkeleton::kCameraFitField;
					});

				CameraLink::CameraLabelsView view{};
				Assert::IsTrue(fill.LabelsFor(1, CameraLink::CameraConsumer::TemporalDetail, view),
					L"AUD-08: LabelsFor -> ReadP7Record must read on-time P7 and serve the P8 texture");
				Assert::IsTrue(view.available && view.tex != nullptr);
				Assert::AreEqual(uint64_t(1), fill.Counters().served.load());
			}

			// Negative control: without SetOnTimeSources, an empty lag-bridge P7 produces nothing and LabelsFor reports absent.
			{
				MiniLabelRig bridgeOnly(10);
				bridgeOnly.PublishPrerequisites(1);
				RecordingLabelDevice devNeg;
				CameraLink::CameraLabelFill fillNeg(bridgeOnly.P8Lease(), stubLink, devNeg);
				fillNeg.SetP7Source(bridgeOnly.P7Lease());
				fillNeg.SetFieldSource(bridgeOnly.FieldLease());
				fillNeg.OnFrameStart(1, 1);

				Assert::IsFalse(fillNeg.GapWork()->HasWork(),
					L"AUD-08 negative control: without on-time sources, empty lag-bridge P7 has no gap work");
				bridgeOnly.table->Resolve(1, bridgeOnly.indicator->Seal(1),
					[&fillNeg](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& h, uint32_t) {
						if (n.id == VpSkeleton::kP8CameraLabels)
							return fillNeg.FillLive(s, live, h);
						return n.id != VpSkeleton::kP7CameraFit && n.id != VpSkeleton::kCameraFitField;
					});
				CameraLink::CameraLabelsView viewNeg{};
				Assert::IsFalse(fillNeg.LabelsFor(1, CameraLink::CameraConsumer::TemporalDetail, viewNeg));
				Assert::AreEqual(uint64_t(1), fillNeg.Counters().absent.load());
			}
		}

		// AUD-09: Merging duplicate VramUserId declarations across VramUsers and PlanTiers computes
		// effMerged = min(eff(A), eff(B)) so lossy steps are never overwritten by lossless or higher-step owners.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud09_VramUsersAndPlanTiersMergeLosslessStepsConservatively)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud09_VramUsersAndPlanTiersMergeLosslessStepsConservatively)
		{
			auto& vu = VpSkeleton::VramUsers::Instance();
			const int ownerAllLossless = 1;
			const int ownerOneStepLossless = 2;
			const int ownerLossyFirst = 3;
			struct VramCleanup
			{
				VpSkeleton::VramUsers* inst;
				const void* a;
				const void* b;
				const void* c;
				~VramCleanup()
				{
					inst->WithdrawAll(a);
					inst->WithdrawAll(b);
					inst->WithdrawAll(c);
				}
			} cleanup{ &vu, &ownerAllLossless, &ownerOneStepLossless, &ownerLossyFirst };

			constexpr uint16_t kTestUserId = VpSkeleton::kUserBasicChroma;
			constexpr uint16_t kPeerUserId = uint16_t(VpSkeleton::kUserBasicChroma + 100u);
			constexpr uint64_t kMiB = 1024ull * 1024ull;

			VpSkeleton::VramUser uAll{};
			uAll.id = kTestUserId;
			uAll.name = "test-all-lossless";
			uAll.tier = VpSkeleton::Tier::T1;
			uAll.lossless = true;
			uAll.losslessSteps = 0;
			uAll.shedOrder = 10;
			uAll.levels = { 64u * kMiB, 32u * kMiB, 0u };
			uAll.levelText = { nullptr, "half", "off" };

			VpSkeleton::VramUser uStep1 = uAll;
			uStep1.lossless = false;
			uStep1.losslessSteps = 1;

			vu.Declare(&ownerAllLossless, uAll, 32u * kMiB);
			vu.Declare(&ownerOneStepLossless, uStep1, 32u * kMiB);

			const VpSkeleton::VramUsers::Snapshot snap = vu.Take();
			bool foundMerged = false;
			VpSkeleton::VramUser mergedPositive{};
			for (const VpSkeleton::VramUser& m : snap.users)
			{
				if (m.id == kTestUserId)
				{
					foundMerged = true;
					mergedPositive = m;
					Assert::IsFalse(m.lossless, L"AUD-09: Merged user cannot claim all steps are lossless when one owner has lossy step 2");
					Assert::AreEqual(uint8_t(1), m.losslessSteps,
						L"AUD-09: Merging lossless=true with losslessSteps=1 must preserve losslessSteps=1");
					Assert::AreEqual(64u * kMiB, m.heldBytes,
						L"P1-07: Merged VramUser must preserve summed heldBytes from Declare()");
				}
			}
			Assert::IsTrue(foundMerged, L"Expected merged VramUser in snapshot");

			// Direct PlanTiers verification: with 192 MiB effective budget (240 MiB * kHeadroomStart 0.80) and a competing lossy T1 peer (128 MiB, shedOrder=0 < 10),
			// mergedPositive (losslessSteps=1) sheds its lossless step 0->1 first (128->64 MiB), sparing the lossy peer.
			VpSkeleton::Registry reg;
			VpSkeleton::Graph g;
			VpSkeleton::CardProfile card;
			card.vramBudgetBytes = 240u * kMiB;
			card.vramUsageBytes = 0u;
			VpSkeleton::VramUser peer{};
			peer.id = kPeerUserId;
			peer.name = "test-lossy-peer";
			peer.tier = VpSkeleton::Tier::T1;
			peer.lossless = false;
			peer.losslessSteps = 0;
			peer.shedOrder = 0;
			peer.levels = { 128u * kMiB, 0u };
			peer.levelText = { nullptr, "off" };
			{
				VpSkeleton::TierInput ti;
				ti.headroom = VpSkeleton::kHeadroomStart;
				ti.otherUsers = { mergedPositive, peer };
				const VpSkeleton::TierPlan tp = VpSkeleton::PlanTiers(reg, g, card, ti);
				const VpSkeleton::UserGrant* gMerged = tp.governor.Find(kTestUserId);
				const VpSkeleton::UserGrant* gPeer = tp.governor.Find(kPeerUserId);
				Assert::IsNotNull(gMerged, L"TEST-02: PlanTiers must grant merged user");
				Assert::IsNotNull(gPeer, L"TEST-02: PlanTiers must grant peer user");
				Assert::AreEqual(size_t(1), gMerged->level, L"TEST-02: lossless step 0->1 must shed before lossy peer");
				Assert::AreEqual(size_t(0), gPeer->level, L"TEST-02: lossy peer must be spared when merged lossless step fits budget");
			}

			// Negative control: merging (false, 0) first and (false, 1) second MUST stay (false, 0) rather than upgrading to 1!
			vu.WithdrawAll(&ownerAllLossless);
			vu.WithdrawAll(&ownerOneStepLossless);
			VpSkeleton::VramUser uLossy = uAll;
			uLossy.lossless = false;
			uLossy.losslessSteps = 0;
			vu.Declare(&ownerLossyFirst, uLossy, 0u);
			vu.Declare(&ownerOneStepLossless, uStep1, 32u * kMiB);

			const VpSkeleton::VramUsers::Snapshot snapLossy = vu.Take();
			VpSkeleton::VramUser mergedLossy{};
			bool foundLossy = false;
			for (const VpSkeleton::VramUser& m : snapLossy.users)
			{
				if (m.id == kTestUserId)
				{
					foundLossy = true;
					mergedLossy = m;
					Assert::IsFalse(m.lossless);
					Assert::AreEqual(uint8_t(0), m.losslessSteps,
						L"AUD-09 negative control: merging (false, 0) with (false, 1) must keep losslessSteps = 0");
				}
			}
			Assert::IsTrue(foundLossy, L"Expected lossy merged VramUser in snapshot");

			// Negative control in PlanTiers: when mergedLossy has losslessSteps=0, both users are lossy, so peer (shedOrder=0 < 10) sheds first.
			{
				VpSkeleton::TierInput ti;
				ti.headroom = VpSkeleton::kHeadroomStart;
				ti.otherUsers = { mergedLossy, peer };
				const VpSkeleton::TierPlan tp = VpSkeleton::PlanTiers(reg, g, card, ti);
				const VpSkeleton::UserGrant* gMerged = tp.governor.Find(kTestUserId);
				const VpSkeleton::UserGrant* gPeer = tp.governor.Find(kPeerUserId);
				Assert::IsNotNull(gMerged);
				Assert::IsNotNull(gPeer);
				Assert::AreEqual(size_t(0), gMerged->level, L"TEST-02 negative control: lossy merged user (shedOrder=10) must not shed before peer (shedOrder=0)");
				Assert::AreEqual(size_t(1), gPeer->level, L"TEST-02 negative control: lossy peer (shedOrder=0) must shed first");
			}
		}

		// AUD-10: Warmup Gate resets cleanly on Stop / EnterOriginalPathway instead of retaining stale
		// Ready / Failed / Retry state across pathway switches and adapter resets.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud10_WarmupGateClearsLatchedReadyAndFailureHistoryOnReset)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud10_WarmupGateClearsLatchedReadyAndFailureHistoryOnReset)
		{
			VpRebaseWarmup::Gate rg;
			const VpRebaseWarmup::Step rdPending = rg.Evaluate(
				true, "rk1", "1920x1080", VpRebaseWarmup::Status::Pending, 20.0);
			Assert::IsFalse(rdPending.allow, L"Pending warmup must hold engagement");
			Assert::IsFalse(rdPending.status.empty(), L"Pending warmup must publish preparing status");

			// Mark Ready in Gate's remembered readyKeys, then simulate Stop()/EnterOriginalPathway() resetting the gate
			// when the shared pl_cache is invalidated/recreated on a new adapter: without Reset(), Missing would still allow!
			const VpRebaseWarmup::Step rdReady = rg.Evaluate(
				true, "rk1", "1920x1080", VpRebaseWarmup::Status::Ready, 21.0);
			Assert::IsTrue(rdReady.allow);

			// Negative control without Reset(): Gate remembers "rk1" in readyKeys even if worker now reports Missing!
			const VpRebaseWarmup::Step rdStale = rg.Evaluate(
				true, "rk1", "1920x1080", VpRebaseWarmup::Status::Missing, 22.0);
			Assert::IsTrue(rdStale.allow,
				L"AUD-10 negative control: un-reset gate lets Missing key bypass warmup from stale readyKeys memory");

			// After gate reset (performed by Stop() / EnterOriginalPathway()), Missing key submits warmup and holds engagement!
			rg = VpRebaseWarmup::Gate();
			const VpRebaseWarmup::Step rdFresh = rg.Evaluate(
				true, "rk1", "1920x1080", VpRebaseWarmup::Status::Missing, 23.0);
			Assert::IsFalse(rdFresh.allow,
				L"AUD-10: Reset gate must hold engagement and re-submit warmup on fresh cache");
			Assert::IsTrue(rdFresh.submit);
		}

		// AUD-26 + AUD-27: VpSkeleton::InputSeq prevents seq < lag underflow aliasing to seq=0 and honors lead > 0,
		// and LumaCoeff::ForSystem / PlNetRunner::PostKernelOptions preserve ITU-R matrix coefficients cleanly.
		BEGIN_TEST_METHOD_ATTRIBUTE(Aud26_Aud27_SkeletonInputSeqUnderflowAndLeadPlusPlNetRunnerLumaWeights)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Aud26_Aud27_SkeletonInputSeqUnderflowAndLeadPlusPlNetRunnerLumaWeights)
		{
			// AUD-26: InputRef with lag = 2 on seq = 1 MUST return false instead of clamping to seq = 0.
			VpSkeleton::InputRef edgeLag{};
			edgeLag.product = VpSkeleton::kP4SourceStats;
			edgeLag.lag = 2;

			uint64_t resolved = 999u;
			Assert::IsFalse(VpSkeleton::InputSeq(edgeLag, 1u, &resolved),
				L"AUD-26: seq=1 < lag=2 must return false instead of silently reading seq=0");
			Assert::IsTrue(VpSkeleton::InputSeq(edgeLag, 2u, &resolved) && resolved == 0u,
				L"AUD-26 negative/positive control: seq=2 with lag=2 resolves legitimately to seq=0");

			// AUD-26: InputRef with lead = 1 resolves seq + 1 (which handwritten `seq >= lag ? seq - lag : 0` lost).
			VpSkeleton::InputRef edgeLead{};
			edgeLead.product = VpSkeleton::kP4SourceStats;
			edgeLead.lead = 1;
			Assert::IsTrue(VpSkeleton::InputSeq(edgeLead, 5u, &resolved) && resolved == 6u,
				L"AUD-26: InputSeq must honor InputRef::lead = 1 -> seq + 1 = 6");

			// AUD-27: PlNetRunner::PostKernelOptions defaults to ITU-R BT.709 while LumaCoeff::ForSystem separates BT.601 and BT.2020.
			const VpNets::PlNetRunner::PostKernelOptions opts;
			Assert::IsTrue(std::fabs(static_cast<double>(opts.kr) - LumaCoeff::kBt709Kr) < 1.0e-6);
			Assert::IsTrue(std::fabs(static_cast<double>(opts.kb) - LumaCoeff::kBt709Kb) < 1.0e-6);

			double w601[3] = {}, w709[3] = {}, w2020[3] = {};
			LumaCoeff::ForSystem(PL_COLOR_SYSTEM_BT_601, PL_COLOR_PRIM_UNKNOWN, w601);
			LumaCoeff::ForSystem(PL_COLOR_SYSTEM_BT_709, PL_COLOR_PRIM_UNKNOWN, w709);
			LumaCoeff::ForSystem(PL_COLOR_SYSTEM_BT_2020_NC, PL_COLOR_PRIM_BT_2020, w2020);
			Assert::IsTrue(std::fabs(w601[2] - w709[2]) > 0.04 && std::fabs(w2020[0] - w709[0]) > 0.05,
				L"AUD-27 negative control: BT.601 / BT.2020 luma weights diverge significantly from hardcoded BT.709");
		}

		// P1-02: PrepareFrameAnalysis resolves owning ImplState + queued fileNominalRange in O(1) through
		// production VpvAnalysisCacheRegistry slots with zero raw LibplaceboVideoRenderer* or m_queueMutex
		// dereference, no live eviction above 256 in-flight frames, and zero re-entrant ClearForHost deadlock.
		BEGIN_TEST_METHOD_ATTRIBUTE(P102_PrepareFrameAnalysisCacheRegistryEliminatesSiblingRendererDereference)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P102_PrepareFrameAnalysisCacheRegistryEliminatesSiblingRendererDereference)
		{
			struct FakeCache
			{
				int marker = 0;
			};
			struct FakeHost
			{
				VpvAnalysisCacheRegistry<FakeHost, FakeCache>* regOnDestroy = nullptr;
				int* clearCalls = nullptr;
				bool originalPathway = false;
				std::string sourceRange;
				uint8_t drawNominalRange = FileFrameTiming::kNominalRangeUnknown;
				uint64_t currentGen = 0;
				uint64_t currentFormatKey = 0;
				~FakeHost()
				{
					if (regOnDestroy)
					{
						if (clearCalls)
							++(*clearCalls);
						regOnDestroy->ClearForHost(this);
					}
				}
			};

			VpvAnalysisCacheRegistry<FakeHost, FakeCache> reg;
			auto hostA = std::make_shared<FakeHost>();
			hostA->sourceRange = "auto";
			hostA->drawNominalRange = FileFrameTiming::kNominalRangeLimited;
			auto hostB = std::make_shared<FakeHost>();
			hostB->sourceRange = "auto";
			hostB->drawNominalRange = FileFrameTiming::kNominalRangeLimited;

			auto resolveRange = [&](
				const std::shared_ptr<FakeCache>& cache,
				const std::vector<std::shared_ptr<FakeHost>>& active,
				uint64_t generation = 0u,
				uint64_t stateFormatKey = 0u) {
				uint8_t queuedRange = FileFrameTiming::kNominalRangeUnknown;
				std::shared_ptr<FakeHost> owner;
				if (!reg.Lookup(cache, owner, queuedRange))
					queuedRange = FileFrameTiming::kNominalRangeUnknown;
				std::vector<VpvPreparedAnalysisOwnerCandidate> candidates;
				candidates.reserve(active.size());
				size_t matchedIdx = ~size_t(0);
				for (size_t i = 0; i < active.size(); ++i)
				{
					VpvPreparedAnalysisOwnerCandidate c;
					c.originalPathway = active[i]->originalPathway;
					c.havePublished = true;
					c.sourceRange = active[i]->sourceRange;
					c.drawNominalRange = active[i]->drawNominalRange;
					c.currentGen = active[i]->currentGen;
					c.currentFormatKey = active[i]->currentFormatKey;
					if (owner && active[i] == owner)
						matchedIdx = candidates.size();
					candidates.push_back(std::move(c));
				}
				if (matchedIdx == ~size_t(0))
					queuedRange = FileFrameTiming::kNominalRangeUnknown;
				// Call production VpvResolvePreparedAnalysisOwner directly (zero local re-implementation).
				const VpvPreparedAnalysisOwnerCandidate* matched =
					VpvResolvePreparedAnalysisOwner(candidates, matchedIdx, generation, stateFormatKey);
				return VpvResolveNonDvSampleRangeOverride(
					matched ? matched->originalPathway : true,
					matched ? matched->sourceRange : std::string(),
					queuedRange,
					matched ? matched->drawNominalRange : FileFrameTiming::kNominalRangeUnknown,
					false, false, false, false, VideoFrameSampleRange::UNKNOWN);
			};

			auto cacheB = std::make_shared<FakeCache>();
			reg.Track(hostB, cacheB, FileFrameTiming::kNominalRangeFull);
			std::vector<std::shared_ptr<FakeHost>> twoHosts{ hostA, hostB };
			Assert::AreEqual(int(VideoFrameSampleRange::FULL), int(resolveRange(cacheB, twoHosts)),
				L"P1-02: production VpvAnalysisCacheRegistry resolves sibling hostB + queued FULL nominal range");

			// ABA negative control: another shared_ptr aliasing the same FakeCache* with a distinct control block must NOT match!
			FakeCache* rawAddr = cacheB.get();
			std::shared_ptr<FakeCache> aliasedSameAddr(rawAddr, [](FakeCache*) {});
			Assert::AreEqual(int(VideoFrameSampleRange::UNKNOWN), int(resolveRange(aliasedSameAddr, twoHosts)),
				L"P1-02 negative control: owner_before rejects distinct control block at identical raw pointer address");

			// Single-candidate fallback: untracked cache with 1 active host still matches candidates[0] drawNominalRange!
			auto untracked = std::make_shared<FakeCache>();
			std::vector<std::shared_ptr<FakeHost>> oneHost{ hostA };
			Assert::AreEqual(int(VideoFrameSampleRange::LIMITED), int(resolveRange(untracked, oneHost)),
				L"P1-02: untracked cache preserves single-candidate fallback");

			// > 256 live payloads across two hosts must never evict active entries; expired entries sweep cleanly on growth.
			std::vector<std::shared_ptr<FakeCache>> livePayloads;
			livePayloads.reserve(300u);
			for (size_t i = 0; i < 300u; ++i)
			{
				auto c = std::make_shared<FakeCache>();
				c->marker = static_cast<int>(i);
				reg.Track((i & 1u) ? hostB : hostA, c, FileFrameTiming::kNominalRangeFull);
				livePayloads.push_back(c);
			}
			Assert::IsTrue(reg.Size() >= 300u, L"P1-02: VpvAnalysisCacheRegistry must retain all > 256 live payloads");
			for (size_t i = 0; i < livePayloads.size(); ++i)
			{
				std::shared_ptr<FakeHost> gotHost;
				uint8_t gotRange = 0u;
				Assert::IsTrue(reg.Lookup(livePayloads[i], gotHost, gotRange));
				Assert::IsTrue(gotHost == ((i & 1u) ? hostB : hostA));
				Assert::AreEqual(uint8_t(FileFrameTiming::kNominalRangeFull), gotRange);
			}
			livePayloads.erase(livePayloads.begin(), livePayloads.begin() + 260);
			for (size_t i = 0; i < 400u; ++i)
			{
				auto transient = std::make_shared<FakeCache>();
				reg.Track(hostA, transient, FileFrameTiming::kNominalRangeLimited);
			}
			Assert::IsTrue(reg.Size() < 160u, L"P1-02: adaptive expired-only sweep reclaims expired payloads without dropping live ones");
			Assert::AreEqual(int(VideoFrameSampleRange::FULL), int(resolveRange(livePayloads.front(), twoHosts)));

			// Re-entrant destructor safety + host-scoped ClearForHost isolation:
			int dtorClears = 0;
			auto dyingSibling = std::make_shared<FakeHost>();
			dyingSibling->regOnDestroy = &reg;
			dyingSibling->clearCalls = &dtorClears;
			auto siblingCache = std::make_shared<FakeCache>();
			reg.Track(dyingSibling, siblingCache, FileFrameTiming::kNominalRangeFull);
			dyingSibling.reset();
			Assert::AreEqual(1, dtorClears);
			std::shared_ptr<FakeHost> outDead;
			uint8_t outDeadRange = 0u;
			Assert::IsFalse(reg.Lookup(siblingCache, outDead, outDeadRange),
				L"P1-02: ~FakeHost -> ClearForHost(this) removes sibling entries cleanly without deadlock");
			Assert::AreEqual(int(VideoFrameSampleRange::FULL), int(resolveRange(cacheB, twoHosts)),
				L"P1-02: sibling ClearForHost must not erase live hostB entries");
			reg.ClearForHost(hostB.get());
			Assert::AreEqual(int(VideoFrameSampleRange::UNKNOWN), int(resolveRange(cacheB, twoHosts)),
				L"P1-02: ClearForHost(hostB) removes hostB's tracked entries");

			// Production VpvResolvePreparedAnalysisOwner multi-host findUnique disambiguation & collision negative control:
			// 1) Ambiguous 2-host collision: hostA and hostB both at currentGen == 7 (formatKey == 0) -> nullptr / UNKNOWN.
			hostA->currentGen = 7u;
			hostB->currentGen = 7u;
			hostA->currentFormatKey = 0x100u;
			hostB->currentFormatKey = 0x200u;
			Assert::AreEqual(int(VideoFrameSampleRange::UNKNOWN), int(resolveRange(untracked, twoHosts, 7u, 0u)),
				L"P1-02 negative control: ambiguous 2-host currentGen collision must return nullptr / UNKNOWN");
			// 2) Disambiguation by (currentGen, currentFormatKey) pair uniquely selects hostB -> LIMITED.
			Assert::AreEqual(int(VideoFrameSampleRange::LIMITED), int(resolveRange(untracked, twoHosts, 7u, 0x200u)),
				L"P1-02: unique (currentGen, currentFormatKey) pair disambiguates hostB");
			// 3) Unique currentGen == 7 on hostB (hostA at 6) disambiguates hostB -> LIMITED even with stateFormatKey == 0.
			hostA->currentGen = 6u;
			Assert::AreEqual(int(VideoFrameSampleRange::LIMITED), int(resolveRange(untracked, twoHosts, 7u, 0u)),
				L"P1-02: unique currentGen disambiguates hostB");
			// 4) Negative control: unmatched generation + unmatched formatKey returns UNKNOWN.
			Assert::AreEqual(int(VideoFrameSampleRange::UNKNOWN), int(resolveRange(untracked, twoHosts, 99u, 0x999u)),
				L"P1-02 negative control: unmatched generation/formatKey returns UNKNOWN");

			// Structural verification on production LvrHostSubsystemBridges.cpp & LvrHostIngressAndQueue.cpp
			// with C/C++ comment stripping and balanced-brace body extraction.
			auto stripCppComments = [](const std::string& src) {
				std::string out;
				out.reserve(src.size());
				bool inLine = false, inBlock = false, inStr = false, inChr = false;
				for (size_t i = 0; i < src.size(); ++i)
				{
					const char c = src[i];
					const char next = (i + 1u < src.size()) ? src[i + 1u] : '\0';
					if (inLine)
					{
						if (c == '\n') { inLine = false; out.push_back(c); }
						continue;
					}
					if (inBlock)
					{
						if (c == '*' && next == '/') { inBlock = false; ++i; out.push_back(' '); }
						continue;
					}
					if (inStr)
					{
						out.push_back(c);
						if (c == '\\' && i + 1u < src.size()) { out.push_back(src[++i]); }
						else if (c == '"') { inStr = false; }
						continue;
					}
					if (inChr)
					{
						out.push_back(c);
						if (c == '\\' && i + 1u < src.size()) { out.push_back(src[++i]); }
						else if (c == '\'') { inChr = false; }
						continue;
					}
					if (c == '/' && next == '/') { inLine = true; ++i; continue; }
					if (c == '/' && next == '*') { inBlock = true; ++i; continue; }
					if (c == '"') { inStr = true; out.push_back(c); continue; }
					if (c == '\'') { inChr = true; out.push_back(c); continue; }
					out.push_back(c);
				}
				return out;
			};
			auto extractFunctionBody = [](const std::string& stripped, const char* sig) {
				const size_t fnAt = stripped.find(sig);
				if (fnAt == std::string::npos) return std::string();
				const size_t openBrace = stripped.find('{', fnAt);
				if (openBrace == std::string::npos) return std::string();
				int depth = 0;
				bool inStr = false, inChr = false;
				for (size_t i = openBrace; i < stripped.size(); ++i)
				{
					const char c = stripped[i];
					if (inStr)
					{
						if (c == '\\' && i + 1u < stripped.size()) ++i;
						else if (c == '"') inStr = false;
						continue;
					}
					if (inChr)
					{
						if (c == '\\' && i + 1u < stripped.size()) ++i;
						else if (c == '\'') inChr = false;
						continue;
					}
					if (c == '"') { inStr = true; continue; }
					if (c == '\'') { inChr = true; continue; }
					if (c == '{') ++depth;
					else if (c == '}')
					{
						--depth;
						if (depth == 0)
							return stripped.substr(fnAt, i - fnAt + 1u);
					}
				}
				return std::string();
			};

			std::string filePath = __FILE__;
			std::replace(filePath.begin(), filePath.end(), '/', '\\');
			const size_t srcIdx = filePath.rfind("\\src\\");
			Assert::IsTrue(srcIdx != std::string::npos);
			const std::string root = filePath.substr(0u, srcIdx + 1u);
			auto readSrc = [&](const char* rel) {
				std::ifstream in((root + rel).c_str(), std::ios::binary);
				Assert::IsTrue(in.is_open());
				return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			};
			const std::string bridges = stripCppComments(readSrc("src\\VP-V\\host\\LvrHostSubsystemBridges.cpp"));
			const std::string body = extractFunctionBody(bridges, "VpvHostAccess::ImplState::PrepareFrameAnalysis(");
			Assert::IsFalse(body.empty(), L"P1-02: could not extract PrepareFrameAnalysis body");
			Assert::IsTrue(body.find("AnalysisCacheRegistry().Lookup(") != std::string::npos);
			Assert::IsTrue(body.find("VpvResolvePreparedAnalysisOwner(") != std::string::npos);
			Assert::IsTrue(body.find("candidates.size() == 1") != std::string::npos);
			Assert::IsTrue(body.find("ownerRenderer") == std::string::npos,
				L"P1-02: PrepareFrameAnalysis must never copy or dereference raw ownerRenderer");
			Assert::IsTrue(body.find("m_queueMutex") == std::string::npos,
				L"P1-02: PrepareFrameAnalysis must never lock sibling LibplaceboVideoRenderer::m_queueMutex");
			Assert::IsTrue(body.find("FindRenderer") == std::string::npos,
				L"P1-02: PrepareFrameAnalysis must never look up raw RendererState* by LibplaceboVideoRenderer*");

			const std::string ingress = stripCppComments(readSrc("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp"));
			Assert::IsTrue(ingress.find("VpvTrackAnalysisCache(") != std::string::npos);
		}

		// P1-03: Production EarlyUpload::SyncVramDeclaration / ReleaseVramDeclaration serialize IsOpen() + AllocatedBytes()
		// -> VramUsers::DeclareFixed against Close() + Release(kUserEarlyUpload), preventing background upload completions
		// from re-declaring leaked VRAM after close, while LvrHostTeardown Stages 5 & 6 call VramUsers::WithdrawAll.
		BEGIN_TEST_METHOD_ATTRIBUTE(P103_EarlyUploadCloseSerializesVramUsersAndTeardownWithdrawsAll)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(P103_EarlyUploadCloseSerializesVramUsersAndTeardownWithdrawsAll)
		{
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"D3D11 WARP device must initialize for P1-03 EarlyUpload VRAM test");

			static int p103OwnerA = 1;
			static int p103OwnerB = 2;
			struct VramCleanup
			{
				~VramCleanup()
				{
					VpSkeleton::VramUsers::Instance().WithdrawAll(&p103OwnerA);
					VpSkeleton::VramUsers::Instance().WithdrawAll(&p103OwnerB);
				}
			} vramCleanup;

			auto heldEarlyBytes = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (size_t i = 0; i < snap.heldById.size(); ++i)
				{
					if (snap.heldById[i].first == VpSkeleton::kUserEarlyUpload)
						return snap.heldById[i].second;
				}
				return 0u;
			};
			VpSkeleton::VramUsers::Instance().WithdrawAll(&p103OwnerA);
			VpSkeleton::VramUsers::Instance().WithdrawAll(&p103OwnerB);
			const uint64_t baselineBytes = heldEarlyBytes();

			// 1. Direct open -> Upload -> SyncVramDeclaration -> Close -> ReleaseVramDeclaration contract + live 16-round WARP race.
			EarlyUpload pool;
			std::vector<uint8_t> frame(128u * 32u, 0x5Au);
			Assert::IsTrue(pool.Open(fixture.Device(), fixture.Gpu(), 2));
			{
				EarlyUpload::SlotHandle h0 = pool.Upload(frame.data(), 128u, 32);
				Assert::IsTrue(h0 != nullptr);
				pool.SyncVramDeclaration(&p103OwnerA, true);
				Assert::IsTrue(heldEarlyBytes() > baselineBytes,
					L"P1-03: SyncVramDeclaration on open uploaded pool must declare non-zero kUserEarlyUpload bytes");
			}
			pool.Close();
			EarlyUpload::ReleaseVramDeclaration(&p103OwnerA);
			Assert::AreEqual(baselineBytes, heldEarlyBytes());

			for (int round = 0; round < 16; ++round)
			{
				Assert::IsTrue(pool.Open(fixture.Device(), fixture.Gpu(), 2));
				std::atomic<bool> start{ false };
				std::thread worker([&]() {
					while (!start.load(std::memory_order_acquire))
						std::this_thread::yield();
					EarlyUpload::SlotHandle h = pool.Upload(frame.data(), 128u, 32);
					(void)h;
					pool.SyncVramDeclaration(&p103OwnerA, true);
				});
				struct WorkerGuard
				{
					std::atomic<bool>& flag;
					std::thread& th;
					~WorkerGuard()
					{
						flag.store(true, std::memory_order_release);
						if (th.joinable())
							th.join();
					}
				} workerGuard{ start, worker };
				start.store(true, std::memory_order_release);
				pool.Close();
				worker.join();
				EarlyUpload::ReleaseVramDeclaration(&p103OwnerA);
				Assert::AreEqual(baselineBytes, heldEarlyBytes(),
					L"P1-03: closed EarlyUpload pool must leave 0 leaked kUserEarlyUpload bytes after worker drain + ReleaseVramDeclaration");
			}

			// 2. Negative control + Stage5/Stage6 WithdrawAll proof: late unserialized DeclareFixed leaks non-zero bytes until WithdrawAll sweeps it.
			VpSkeleton::VramUsers::Instance().DeclareFixed(&p103OwnerB, VpSkeleton::kUserEarlyUpload, 65536u);
			VpSkeleton::VramUsers::Instance().DeclareFixed(&p103OwnerB, VpSkeleton::kUserFastObjects, 32768u);
			Assert::AreEqual(baselineBytes + 65536u, heldEarlyBytes(),
				L"P1-03 negative control: unserialized post-close DeclareFixed leaves phantom kUserEarlyUpload VRAM registered");
			VpSkeleton::VramUsers::Instance().WithdrawAll(&p103OwnerB);
			Assert::AreEqual(baselineBytes, heldEarlyBytes(),
				L"P1-03: WithdrawAll sweeps every remaining declaration for a destroyed/retired ImplState");

			// 3. Structural check on CaptureImpl.inl, LvrHostSubsystemBridges.cpp, LvrHostIngressAndQueue.cpp, and LvrHostTeardown.cpp.
			std::string filePath = __FILE__;
			std::replace(filePath.begin(), filePath.end(), '/', '\\');
			const size_t srcIdx = filePath.rfind("\\src\\");
			Assert::IsTrue(srcIdx != std::string::npos);
			const std::string root = filePath.substr(0u, srcIdx + 1u);
			auto readSrc = [&](const char* rel) {
				std::ifstream in((root + rel).c_str(), std::ios::binary);
				Assert::IsTrue(in.is_open());
				return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			};
			const std::string cap = readSrc("src\\VP-V\\modules\\input\\capture\\CaptureImpl.inl");
			Assert::IsTrue(cap.find("VpvCloseEarlyUploadVram(") != std::string::npos);
			Assert::IsTrue(cap.find("VpvSyncEarlyUploadVram(") != std::string::npos);

			const std::string bridges = readSrc("src\\VP-V\\host\\LvrHostSubsystemBridges.cpp");
			Assert::IsTrue(bridges.find("SyncVramDeclaration(") != std::string::npos);
			Assert::IsTrue(bridges.find("ReleaseVramDeclaration(") != std::string::npos);

			const std::string ingress = readSrc("src\\VP-V\\host\\LvrHostIngressAndQueue.cpp");
			Assert::IsTrue(ingress.find("VpvDrainEarlyUploadWorker(") != std::string::npos);
			Assert::IsTrue(ingress.find("VpvSyncEarlyUploadVram(*job.impl)") != std::string::npos);

			const std::string td = readSrc("src\\VP-V\\host\\LvrHostTeardown.cpp");
			const size_t st5 = td.find("void Stage5_ShaderCacheAndHubForget(");
			const size_t st6 = td.find("void Stage6_DestructorSafetyNet(", st5);
			const size_t tbl = td.find("kHostTeardownTable", st6);
			Assert::IsTrue(st5 != std::string::npos && st6 != std::string::npos && tbl != std::string::npos);
			Assert::IsTrue(td.substr(st5, st6 - st5).find("VramUsers::Instance().WithdrawAll(") != std::string::npos,
				L"P1-03: Stage5_ShaderCacheAndHubForget must call VramUsers::Instance().WithdrawAll");
			Assert::IsTrue(td.substr(st6, tbl - st6).find("VramUsers::Instance().WithdrawAll(s)") != std::string::npos,
				L"P1-03: Stage6_DestructorSafetyNet must call VramUsers::Instance().WithdrawAll(s)");
		}
	};
}
}
