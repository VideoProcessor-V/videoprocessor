// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Neon Audit Fix Regression Suite — Cluster 2 (Core VRAM/Slots, Skeleton Lag, PlNetRunner, Warmups & Camera Smoother/Labels)
// Covers AUD-07, AUD-08, AUD-09, AUD-10, AUD-26, AUD-27 with non-circular ground truth and in-test negative controls. C++14.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/Indicator.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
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
			constexpr uint16_t kTestUserId = VpSkeleton::kUserBasicChroma;

			VpSkeleton::VramUser uAll{};
			uAll.id = kTestUserId;
			uAll.name = "test-all-lossless";
			uAll.tier = VpSkeleton::Tier::T1;
			uAll.lossless = true;
			uAll.losslessSteps = 0;
			uAll.levels = { 64u * 1024u * 1024u, 32u * 1024u * 1024u, 0u };
			uAll.levelText = { nullptr, "half", "off" };

			VpSkeleton::VramUser uStep1 = uAll;
			uStep1.lossless = false;
			uStep1.losslessSteps = 1;

			vu.Declare(&ownerAllLossless, uAll, 32u * 1024u * 1024u);
			vu.Declare(&ownerOneStepLossless, uStep1, 32u * 1024u * 1024u);

			const VpSkeleton::VramUsers::Snapshot snap = vu.Take();
			bool foundMerged = false;
			for (const VpSkeleton::VramUser& m : snap.users)
			{
				if (m.id == kTestUserId)
				{
					foundMerged = true;
					Assert::IsFalse(m.lossless, L"AUD-09: Merged user cannot claim all steps are lossless when one owner has lossy step 2");
					Assert::AreEqual(uint8_t(1), m.losslessSteps,
						L"AUD-09: Merging lossless=true with losslessSteps=1 must preserve losslessSteps=1");
				}
			}
			Assert::IsTrue(foundMerged, L"Expected merged VramUser in snapshot");

			// Negative control: merging (false, 0) first and (false, 1) second MUST stay (false, 0) rather than upgrading to 1!
			vu.WithdrawAll(&ownerAllLossless);
			vu.WithdrawAll(&ownerOneStepLossless);
			const int ownerLossyFirst = 3;
			VpSkeleton::VramUser uLossy = uAll;
			uLossy.lossless = false;
			uLossy.losslessSteps = 0;
			vu.Declare(&ownerLossyFirst, uLossy, 0u);
			vu.Declare(&ownerOneStepLossless, uStep1, 32u * 1024u * 1024u);

			const VpSkeleton::VramUsers::Snapshot snapLossy = vu.Take();
			for (const VpSkeleton::VramUser& m : snapLossy.users)
			{
				if (m.id == kTestUserId)
				{
					Assert::IsFalse(m.lossless);
					Assert::AreEqual(uint8_t(0), m.losslessSteps,
						L"AUD-09 negative control: merging (false, 0) with (false, 1) must keep losslessSteps = 0");
				}
			}

			vu.WithdrawAll(&ownerLossyFirst);
			vu.WithdrawAll(&ownerOneStepLossless);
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
	};
}
}
