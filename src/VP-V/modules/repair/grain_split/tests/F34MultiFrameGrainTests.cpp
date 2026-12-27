// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Batch 3A F34 Multi-Frame Grain Separation & ComposedVectors verification tests.
// Pure C++14, top-level TEST_CLASS (never inside an anonymous namespace).
// Registered centrally in VideoProcessor-Test.vcxproj.items.props by the Coordinator.

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include "CppUnitTest.h"

#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/VariantKey.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/config/VpvSchemaKeys.h>
#include <VP-V/modules/control/skeleton/GpuProductTexBackend.h>
#include <VP-V/modules/input/capture/EarlyUpload.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/queue_timing/VpQueueRules.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/VectorDemand.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineState.h>
#include <VP-V/modules/repair/grain_split/GrainLevel.h>
#include <VP-V/modules/repair/grain_split/GrainLevelTemporalGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSeparationHostConnection.h>
#include <VP-V/modules/repair/grain_split/GrainSplitGpu.h>
#include <VP-V/modules/repair/grain_split/GrainSplitVariantOwner.h>
#include <VP-V/modules/repair/grain_split/GrainTierPolicy.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <vprenderer/OptionalRendererLayout.h>

#include <libplacebo/d3d11.h>
#include <libplacebo/dispatch.h>
#include <libplacebo/gpu.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace F34MultiFrameGrainTests
{
	TEST_CLASS(F34ContractAndTelemetryTests)
	{
	public:
		TEST_METHOD(Point1_NoSelfFeeding_SingleVsMultiKeyAndTemporalGuard)
		{
			VpSkeleton::VariantKey singleKey;
			singleKey.width = 1920;
			singleKey.height = 1080;
			singleKey.range = VpSkeleton::kRangeLimited;
			singleKey.planeForm = VpSkeleton::kPlaneFormClean;
			singleKey.splitLaw = VpSkeleton::kSplitLawSingle;

			VpSkeleton::VariantKey multiKey = singleKey;
			multiKey.splitLaw = VpSkeleton::kSplitLawMulti;

			Assert::IsTrue(singleKey != multiKey, L"Single and Multi keys must never collide");
			Assert::AreNotEqual(singleKey.Hash(), multiKey.Hash(), L"Single and Multi hashes must differ");
			Assert::IsFalse(multiKey.IsDefault(), L"Multi splitLaw key must never be treated as default");
			Assert::IsTrue(multiKey.Text().find("split_law=multi") != std::string::npos, L"Multi splitLaw must print explicitly");
			Assert::IsTrue((multiKey.Axes() & VpSkeleton::VariantKey::kAxisSplitLaw) != 0u, L"Multi splitLaw must set kAxisSplitLaw");

			// Production Point 1 guard: TemporalEstimator::ValidateSingleFrameInputs accepts Single and refuses Multi.
			GrainSplit::Gpu::Frame singleFrame;
			singleFrame.splitLaw = VpSkeleton::kSplitLawSingle;
			GrainSplit::Gpu::Frame multiFrame;
			multiFrame.splitLaw = VpSkeleton::kSplitLawMulti;

			GrainSplit::LevelGpu::TemporalInput okIn;
			okIn.curSplit = &singleFrame;
			GrainSplit::LevelGpu::TemporalNeighbourInput okNb;
			okNb.split = &singleFrame;
			okIn.neighbours = &okNb;
			okIn.neighbourCount = 1u;
			std::string err;
			Assert::IsTrue(GrainSplit::LevelGpu::TemporalEstimator::ValidateSingleFrameInputs(okIn, err),
				L"Single-frame current and neighbour splits must pass Point 1 guard");

			// Negative control 1: feeding a Multi current split back into the temporal pass must be refused visibly.
			GrainSplit::LevelGpu::TemporalInput badCur = okIn;
			badCur.curSplit = &multiFrame;
			err.clear();
			Assert::IsFalse(GrainSplit::LevelGpu::TemporalEstimator::ValidateSingleFrameInputs(badCur, err),
				L"Self-feeding Multi current split must be refused");
			Assert::IsTrue(err.find("no self-feeding") != std::string::npos, L"Refusal must name no self-feeding");

			// Negative control 2: feeding a Multi neighbour split into the temporal pass must be refused visibly.
			GrainSplit::LevelGpu::TemporalNeighbourInput badNb;
			badNb.split = &multiFrame;
			GrainSplit::LevelGpu::TemporalInput badNbIn = okIn;
			badNbIn.neighbours = &badNb;
			badNbIn.neighbourCount = 1u;
			err.clear();
			Assert::IsFalse(GrainSplit::LevelGpu::TemporalEstimator::ValidateSingleFrameInputs(badNbIn, err),
				L"Self-feeding Multi neighbour split must be refused");
			Assert::IsTrue(err.find("no self-feeding") != std::string::npos, L"Neighbour refusal must name no self-feeding");
		}

		TEST_METHOD(Point2_OneFormPerFrame_SkeletonMemoLatchImmutability)
		{
			VpSkeleton::SkeletonMemo memo;

			bool latched = true;
			const VpSkeleton::FrameSplitForm unlatched = memo.FrameSplitFormOf(42, &latched);
			Assert::IsFalse(latched, L"Frame 42 starts unlatched");
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawSingle), unlatched.splitLaw);

			// First latch decides frame 42's form once before readers run.
			const VpSkeleton::FrameSplitForm first = memo.LatchFrameSplitForm(42, VpSkeleton::kSplitLawMulti, "");
			Assert::AreEqual(uint64_t(42), first.seq);
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawMulti), first.splitLaw);

			// Negative control: a second attempt to re-latch frame 42 as Single MUST NOT overwrite the latched Multi form.
			const VpSkeleton::FrameSplitForm second = memo.LatchFrameSplitForm(42, VpSkeleton::kSplitLawSingle, "attempted_override");
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawMulti), second.splitLaw,
				L"Once latched, every reader of frame 42 must observe the identical splitLaw");
			const VpSkeleton::FrameSplitForm readBack = memo.FrameSplitFormOf(42, &latched);
			Assert::IsTrue(latched, L"Frame 42 must remain latched");
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawMulti), readBack.splitLaw);

			// Discontinuity clears latched forms for the new epoch.
			memo.BumpEpoch(VpSkeleton::SkeletonMemo::InvalidateCause::Discontinuity);
			(void)memo.FrameSplitFormOf(42, &latched);
			Assert::IsFalse(latched, L"BumpEpoch must clear stale per-frame split latches");
		}

		TEST_METHOD(Point3_NoMixedPairs_SymmetricFallbackAndMemoCounter)
		{
			const char* reason = "";
			const uint8_t symMS = VpSkeleton::ResolveSymmetricPairSplitLaw(
				VpSkeleton::kSplitLawMulti, VpSkeleton::kSplitLawSingle, &reason);
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawSingle), symMS, L"Mixed (Multi, Single) pair must fall back to Single");
			Assert::AreEqual(std::string("mixed_pair_fallback_to_single"), std::string(reason));

			const uint8_t symSM = VpSkeleton::ResolveSymmetricPairSplitLaw(
				VpSkeleton::kSplitLawSingle, VpSkeleton::kSplitLawMulti, &reason);
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawSingle), symSM, L"Mixed (Single, Multi) pair must fall back to Single");
			Assert::AreEqual(std::string("mixed_pair_fallback_to_single"), std::string(reason));

			const uint8_t sameMulti = VpSkeleton::ResolveSymmetricPairSplitLaw(
				VpSkeleton::kSplitLawMulti, VpSkeleton::kSplitLawMulti, &reason);
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawMulti), sameMulti);
			Assert::AreEqual(std::string(""), std::string(reason));

			const uint8_t sameSingle = VpSkeleton::ResolveSymmetricPairSplitLaw(
				VpSkeleton::kSplitLawSingle, VpSkeleton::kSplitLawSingle, &reason);
			Assert::AreEqual(uint8_t(VpSkeleton::kSplitLawSingle), sameSingle);
			Assert::AreEqual(std::string(""), std::string(reason));

			// Verify visible SkeletonMemo counter & status line for mixed-pair fallback.
			VpSkeleton::SkeletonMemo memo;
			Assert::AreEqual(uint64_t(0), memo.MixedPairFallbacks());
			memo.NoteMixedPairFallback();
			Assert::AreEqual(uint64_t(1), memo.MixedPairFallbacks());
			bool foundLine = false;
			for (const std::string& line : memo.StatusLines())
				if (line.find("mixed_pair_fallback_to_single 1") != std::string::npos)
					foundLine = true;
			Assert::IsTrue(foundLine, L"SkeletonMemo::StatusLines must surface mixed_pair_fallback_to_single count");
		}

		TEST_METHOD(Point4_RangeValidity_UnstampedRefusedAndLimitedFullDistinct)
		{
			VpSkeleton::VariantKey unstamped;
			Assert::AreEqual(uint8_t(VpSkeleton::kRangeUnstamped), unstamped.range);
			Assert::IsTrue(unstamped.IsDefault());

			VpSkeleton::VariantKey lim;
			lim.range = VpSkeleton::kRangeLimited;
			VpSkeleton::VariantKey full;
			full.range = VpSkeleton::kRangeFull;

			// Verify IsDefault() delegates to Axes() == 0u so explicit range never prints "default" or hashes to 0.
			Assert::IsFalse(lim.IsDefault(), L"Explicit kRangeLimited must not be default");
			Assert::IsFalse(full.IsDefault(), L"Explicit kRangeFull must not be default");
			Assert::AreNotEqual(uint64_t(0), lim.Hash(), L"Explicit kRangeLimited must not hash to 0");
			Assert::AreNotEqual(uint64_t(0), full.Hash(), L"Explicit kRangeFull must not hash to 0");
			Assert::AreNotEqual(lim.Hash(), full.Hash(), L"Limited and Full hashes must differ");
			Assert::IsTrue(lim != full, L"Limited and Full must never alias");
			Assert::AreEqual(std::string("range=limited"), lim.Text());
			Assert::AreEqual(std::string("range=full"), full.Text());
			Assert::AreEqual(uint8_t(VpSkeleton::kRangeLimited), lim.Canonical().range,
				L"Canonical() must never erase explicit range stamp to kRangeUnstamped");

			// Exercise real SkeletonMemo::Acquire refusal for range_unstamped + distinct fill for Limited vs Full.
			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			int fillCalls = 0;
			VpSkeleton::OwnerFill fill;
			fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
			fill.requireRangeStamp = true;
			fill.fill = [&fillCalls](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) {
				++fillCalls;
				out.bytes.assign(4u, req.variant.range);
				return true;
			};
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Cpu,
					VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP10GrainSplit), fill)
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			// Negative control: unstamped range MUST be refused visibly with "range_unstamped".
			VpSkeleton::VariantKey badKey;
			badKey.width = 1920;
			badKey.height = 1080;
			badKey.planeForm = VpSkeleton::kPlaneFormClean;
			badKey.range = VpSkeleton::kRangeUnstamped;
			const VpSkeleton::AcquireResult refused = memo.Acquire(VpSkeleton::kP10GrainSplit, 10, VpSkeleton::AcquireForm::Cpu, badKey);
			Assert::IsFalse(refused.Ok(), L"Unstamped range must be refused");
			Assert::IsTrue(refused.cause == VpSkeleton::AcquireCause::VariantUndeclared);
			Assert::IsTrue(memo.LastCause(VpSkeleton::kP10GrainSplit).find("range_unstamped") != std::string::npos,
				L"Refusal cause must visibly include range_unstamped");
			Assert::AreEqual(0, fillCalls, L"Owner fill must not run for unstamped range");

			// Positive control: Limited and Full succeed and never alias each other in memo_.
			VpSkeleton::VariantKey limKey = badKey;
			limKey.range = VpSkeleton::kRangeLimited;
			VpSkeleton::VariantKey fullKey = badKey;
			fullKey.range = VpSkeleton::kRangeFull;
			const VpSkeleton::AcquireResult rLim = memo.Acquire(VpSkeleton::kP10GrainSplit, 10, VpSkeleton::AcquireForm::Cpu, limKey);
			const VpSkeleton::AcquireResult rFull = memo.Acquire(VpSkeleton::kP10GrainSplit, 10, VpSkeleton::AcquireForm::Cpu, fullKey);
			Assert::IsTrue(rLim.Ok() && rFull.Ok(), L"Explicit Limited and Full acquires must succeed");
			Assert::AreEqual(2, fillCalls, L"Limited and Full must occupy distinct memo entries (zero aliasing)");
			Assert::AreEqual(uint8_t(VpSkeleton::kRangeLimited), rLim.cpu[0]);
			Assert::AreEqual(uint8_t(VpSkeleton::kRangeFull), rFull.cpu[0]);
		}

		TEST_METHOD(F163_MissingWeightTrust_ProductionFlowSamplerGlslEmission)
		{
			// Verify the live production GLSL emitted by TemporalEstimator::FlowSamplerGlslSnippet:
			// bilinear mode must return un-rescaled tSum (missing-weight proportional trust scaling, F163 / X23)
			// and never divide tSum / wSum; non-bilinear mode must guard !(f.z > 0.0).
			const std::string glslBilinear = GrainSplit::LevelGpu::TemporalEstimator::FlowSamplerGlslSnippet(16, 16, 16, true, false);
			Assert::IsTrue(glslBilinear.find("return vec3(dSum / wSum, tSum);") != std::string::npos,
				L"Production bilinear flow sampler must return un-rescaled tSum (F163 / X-motion X23)");
			Assert::IsTrue(glslBilinear.find("tSum / wSum") == std::string::npos,
				L"Production bilinear flow sampler must NOT rescale trust by tSum / wSum");

			const std::string glslBilinearInv = GrainSplit::LevelGpu::TemporalEstimator::FlowSamplerGlslSnippet(16, 16, 16, true, true);
			Assert::IsTrue(glslBilinearInv.find("return vec3(dSum / wSum, tSum);") != std::string::npos,
				L"Inverted-forward bilinear flow sampler must also return un-rescaled tSum");
			Assert::IsTrue(glslBilinearInv.find("tSum / wSum") == std::string::npos,
				L"Inverted-forward bilinear flow sampler must NOT rescale trust by tSum / wSum");

			const std::string glslNearest = GrainSplit::LevelGpu::TemporalEstimator::FlowSamplerGlslSnippet(16, 16, 16, false, false);
			Assert::IsTrue(glslNearest.find("if (!glt_flow_finite(f.xyz) || !(f.z > 0.0))") != std::string::npos,
				L"Non-bilinear flow sampler branch must guard !(f.z > 0.0)");
		}

		TEST_METHOD(F153_ProductSlots_ActualBytesGuardAndVariantOwnerAxes)
		{
			const uint32_t served = GrainSplit::Gpu::VariantOwner::ServedAxes();
			const uint32_t chromaServed = GrainSplit::Gpu::VariantOwner::ChromaServedAxes();
			const uint32_t f183Mask = VpSkeleton::VariantKey::kAxisRange
				| VpSkeleton::VariantKey::kAxisPlaneForm
				| VpSkeleton::VariantKey::kAxisSplitLaw;
			Assert::AreEqual(f183Mask, served & f183Mask, L"VariantOwner::ServedAxes must serve F183 axes");
			Assert::AreEqual(f183Mask, chromaServed & f183Mask, L"VariantOwner::ChromaServedAxes must serve F183 axes");

			// Exercise real VpSkeleton::PlanTiers actual-bytes override (ProductSlots.cpp F153).
			const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts(false);
			VpSkeleton::ConsumerDecl c;
			c.id = 0x0501;
			c.name = "f153 probe";
			VpSkeleton::AddConsume(c, VpSkeleton::kP10GrainSplit, 0);
			VpSkeleton::GraphSettings gs;
			gs.dims = VpSkeleton::Dims{ 1920, 1080 };
			gs.laneLead = 2;
			const VpSkeleton::Graph g = VpSkeleton::BuildGraph(reg, std::vector<VpSkeleton::ConsumerDecl>(1, c), gs);
			Assert::IsTrue(g.valid, L"Graph with P10 consumer must be valid");

			VpSkeleton::CardProfile card;
			card.vramBudgetBytes = 8ull << 30;
			card.vramUsageBytes = 0;
			card.computeScale = 1.0;
			card.uploadGBps = 12.0;

			// Baseline without actual override.
			VpSkeleton::TierInput baseIn;
			const VpSkeleton::TierPlan basePlan = VpSkeleton::PlanTiers(reg, g, card, baseIn);
			uint64_t baseP10Extra = 0;
			for (const VpSkeleton::TierEntry& e : basePlan.entries)
				if (e.id == VpSkeleton::kP10GrainSplit)
					baseP10Extra = e.extraBytes;
			Assert::IsTrue(baseP10Extra > 0u, L"Baseline P10 ring bytes must be positive");

			// Negative control / F153 guard: a zero-byte ActualBuffer entry MUST NOT zero out planned bytes.
			VpSkeleton::TierInput zeroIn = baseIn;
			zeroIn.actual.push_back(VpSkeleton::ActualBuffer{ VpSkeleton::kP10GrainSplit, 0u });
			const VpSkeleton::TierPlan zeroPlan = VpSkeleton::PlanTiers(reg, g, card, zeroIn);
			uint64_t zeroP10Extra = 0;
			for (const VpSkeleton::TierEntry& e : zeroPlan.entries)
				if (e.id == VpSkeleton::kP10GrainSplit)
					zeroP10Extra = e.extraBytes;
			Assert::AreEqual(baseP10Extra, zeroP10Extra, L"F153: zero-byte ActualBuffer must not clobber planned P10 bytes");

			// Positive control: a positive ActualBuffer entry overrides P10 per-buffer bytes accurately.
			const uint64_t compactPerBuf = 16600000u;
			VpSkeleton::TierInput posIn = baseIn;
			posIn.actual.push_back(VpSkeleton::ActualBuffer{ VpSkeleton::kP10GrainSplit, compactPerBuf });
			const VpSkeleton::TierPlan posPlan = VpSkeleton::PlanTiers(reg, g, card, posIn);
			uint64_t posP10Extra = 0;
			uint8_t p10Ring = 0;
			for (const VpSkeleton::Node& n : g.nodes)
				if (n.id == VpSkeleton::kP10GrainSplit)
					p10Ring = n.ring;
			for (const VpSkeleton::TierEntry& e : posPlan.entries)
				if (e.id == VpSkeleton::kP10GrainSplit)
					posP10Extra = e.extraBytes;
			Assert::AreEqual(compactPerBuf * uint64_t(p10Ring), posP10Extra,
				L"F153: positive ActualBuffer must set P10 ring bytes to actual * ring");
		}

		TEST_METHOD(ComposedVectors_Id34_UnreservedAndCatalogRegistered)
		{
			const VpSkeleton::Registry reg = VpSkeleton::SkeletonProducts();
			const char* why = "";
			Assert::IsTrue(reg.Validate(&why), L"Registry must validate with ComposedVectors (id 34) unreserved");
			Assert::AreEqual(size_t(0), VpSkeleton::kReservedProductCount);
			Assert::AreEqual(size_t(0), reg.ReservedAbsent());
			Assert::IsFalse(VpSkeleton::IsReservedProduct(VpSkeleton::kComposedVectors));
			Assert::IsTrue(reg.Has(VpSkeleton::kComposedVectors) && VpSkeleton::kComposedVectors == 34);
			const VpSkeleton::Catalog::ProductRow* row = VpSkeleton::Catalog::RowOf(VpSkeleton::kComposedVectors);
			Assert::IsNotNull(row, L"kComposedVectors must have a ProductCatalog row");
			Assert::AreEqual(std::string("motion/estimation/composed"), std::string(row->unit));
		}

		TEST_METHOD(ReservedBandGrainShareCell_DefaultInvalid)
		{
			GrainLevel::BandGrainShareCell cell;
			Assert::AreEqual(0.0f, cell.grainShare);
			Assert::AreEqual(uint8_t(0), cell.grainShareValid);
			Assert::AreEqual(4.5, GrainLevel::kOwnerBudget4kMs);
		}

		TEST_METHOD(VectorDemand_GrainSeparationStartsEngineAndPlacement)
		{
			Assert::AreEqual(std::string("grain separation"),
				std::string(VectorDemand::Name(VectorDemand::Consumer::GrainSeparation)));
			Assert::IsTrue(VectorDemand::Starts(VectorDemand::Consumer::GrainSeparation));
			Assert::IsFalse(VectorDemand::ReuseOnly(VectorDemand::Consumer::GrainSeparation));
			Assert::IsTrue(VectorDemand::DomainOf(VectorDemand::Consumer::GrainSeparation) == VectorDemand::Domain::SourceField);

			VectorDemand::Input in;
			in.enabled = true;
			in.slotsRun = true;
			in.pairsExpected = true;
			in.wants[static_cast<int>(VectorDemand::Consumer::GrainSeparation)] = true;
			const VectorDemand::Decision d = VectorDemand::DecideForHost(in);
			Assert::IsTrue(d.mode == VectorDemand::Mode::Forward, L"GrainSeparation must start forward motion engine");
			Assert::IsTrue(d.producer, L"GrainSeparation must run motion producer");
			Assert::IsTrue(d.Serves(VectorDemand::Consumer::GrainSeparation));
			Assert::IsTrue(VectorDemand::StatusLine(d).find("grain separation") != std::string::npos);
			Assert::IsTrue(VectorDemand::StatusLine(d).find("residual stabilise") == std::string::npos);

			const VpSkeleton::Catalog::Placement pl = VpSkeleton::Catalog::PlacementOf(VectorDemand::Consumer::GrainSeparation);
			Assert::IsTrue(pl.unit == VpSkeleton::Catalog::PathwayUnit::Repair);
			Assert::AreEqual(std::string("grain separation"), std::string(pl.family));
		}

		TEST_METHOD(ConfigFields_F34SubsettingsAndSourceIdSuspiciousClipDefaults)
		{
			VpvRenderer::Fields f;
			Assert::IsTrue(f.grainSeparation == GrainLevel::GrainSeparationMode::Off,
				L"grain_separation must remain default OFF");
			Assert::AreEqual(std::string("auto"), f.grainSepNeighbours);
			Assert::AreEqual(4, f.grainSepDctShifts);
			Assert::AreEqual(1.0, f.grainSepKappa);
			Assert::IsFalse(f.sourceIdSaveSuspiciousClips,
				L"source_id_save_suspicious_clips must default to false (off)");
		}

		TEST_METHOD(VariantOwner_FillAndFillChroma_GuardsAndCanonicalRange)
		{
			// Canonical(defaults) must NEVER erase explicit range even when defaults.range matches.
			VpSkeleton::VariantKey defaults;
			defaults.width = 1920;
			defaults.height = 1080;
			defaults.range = VpSkeleton::kRangeLimited;
			defaults.planeForm = VpSkeleton::kPlaneFormClean;

			VpSkeleton::VariantKey lim = defaults;
			const VpSkeleton::VariantKey canonLim = lim.Canonical(defaults);
			Assert::AreEqual(uint8_t(VpSkeleton::kRangeLimited), canonLim.range,
				L"Canonical(defaults) must preserve kRangeLimited even when defaults.range == kRangeLimited");
			Assert::IsFalse(canonLim.IsDefault(), L"Preserved range stamp keeps key non-default");

			VpSkeleton::VariantKey full = defaults;
			full.range = VpSkeleton::kRangeFull;
			Assert::AreEqual(uint8_t(VpSkeleton::kRangeFull), full.Canonical(full).range,
				L"Canonical(defaults) must preserve kRangeFull even when defaults.range == kRangeFull");

			// Verify ReserveFor reserves 3 immutable per-frame R32F output textures for kSplitLawMulti (CRITICAL #1)
			// and ChromaReserveFor returns 0 for unsupported kSplitLawMulti (HIGH #5).
			VpSkeleton::VariantKey multiKey = GrainSplit::Gpu::VariantFor(1920, 1080, 1.0, 10);
			multiKey.range = VpSkeleton::kRangeLimited;
			multiKey.planeForm = VpSkeleton::kPlaneFormClean;
			multiKey.splitLaw = VpSkeleton::kSplitLawMulti;
			Assert::AreEqual(uint64_t(1920u) * uint64_t(1080u) * 4u * 3u,
				GrainSplit::Gpu::VariantOwner::ReserveFor(multiKey),
				L"ReserveFor(kSplitLawMulti) must reserve 3 immutable per-frame R32F textures");

			VpSkeleton::VariantKey multiChroma = GrainSplit::Gpu::ChromaVariantFor(1, 960, 540, 1.0, 10);
			multiChroma.range = VpSkeleton::kRangeLimited;
			multiChroma.planeForm = VpSkeleton::kPlaneFormClean;
			multiChroma.splitLaw = VpSkeleton::kSplitLawMulti;
			Assert::AreEqual(uint64_t(0), GrainSplit::Gpu::VariantOwner::ChromaReserveFor(multiChroma),
				L"ChromaReserveFor must return 0 for unsupported kSplitLawMulti");

			// Minimal IOwnerGpuDevice stub so VariantOwner::Fill and FillChroma execute their live guard paths.
			struct StubGpuDevice : VpSkeleton::IOwnerGpuDevice
			{
				int gpuDummy = 1;
				int dispDummy = 2;
				void* OwnerGpu() const override { return const_cast<int*>(&gpuDummy); }
				void* OwnerDispatch() const override { return const_cast<int*>(&dispDummy); }
				bool CreateOwnerTexture(const VpSkeleton::TexShape&, VpSkeleton::GpuMemoHandle&, std::string& why) override
				{
					why = "stub device";
					return false;
				}
			} stubDev;

			VpSkeleton::SkeletonMemo memo;
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuDevice(&stubDev);
			memo.SetGpuBudget(true, 512ull << 20);

			GrainSplit::Gpu::VariantOwner owner;
			Assert::IsTrue(owner.Register(memo, 1920, 1080) == VpSkeleton::SkeletonMemo::Registration::Registered);
			Assert::IsTrue(owner.RegisterChroma(memo, 960, 540) == VpSkeleton::SkeletonMemo::Registration::Registered);

			// HIGH #3: If frame 50 already latched Single, VariantOwner::Fill MUST visibly refuse kSplitLawMulti.
			(void)memo.LatchFrameSplitForm(50, VpSkeleton::kSplitLawSingle, "single_latched_first");
			const VpSkeleton::AcquireResult multiAfterSingle = memo.Acquire(
				VpSkeleton::kP10GrainSplit, 50, VpSkeleton::AcquireForm::Gpu, multiKey);
			Assert::IsFalse(multiAfterSingle.Ok(), L"kSplitLawMulti must be refused when frame already latched Single");
			Assert::IsTrue(owner.LastError().find("frame_split_form_latched_single") != std::string::npos,
				L"VariantOwner::Fill must decline with frame_split_form_latched_single");

			// HIGH #5: FillChroma must visibly refuse kSplitLawMulti.
			const VpSkeleton::AcquireResult chromaMulti = memo.Acquire(
				VpSkeleton::kP10cGrainSplitChroma, 50, VpSkeleton::AcquireForm::Gpu, multiChroma);
			Assert::IsFalse(chromaMulti.Ok(), L"FillChroma must refuse kSplitLawMulti");
			Assert::IsTrue(owner.LastChromaError().find("chroma_multi_split_unsupported") != std::string::npos,
				L"FillChroma must decline with chroma_multi_split_unsupported");

			// HIGH #5: FillChroma must visibly refuse unstamped range when planeForm is set.
			VpSkeleton::VariantKey unstampedChroma = GrainSplit::Gpu::ChromaVariantFor(1, 960, 540, 1.0, 10);
			unstampedChroma.range = VpSkeleton::kRangeUnstamped;
			unstampedChroma.planeForm = VpSkeleton::kPlaneFormClean;
			unstampedChroma.splitLaw = VpSkeleton::kSplitLawSingle;
			const VpSkeleton::AcquireResult chromaUnstamped = memo.Acquire(
				VpSkeleton::kP10cGrainSplitChroma, 50, VpSkeleton::AcquireForm::Gpu, unstampedChroma);
			Assert::IsFalse(chromaUnstamped.Ok(), L"FillChroma must refuse unstamped range when planeForm is set");
			Assert::IsTrue(memo.LastCause(VpSkeleton::kP10cGrainSplitChroma).find("range_unstamped") != std::string::npos,
				L"Unstamped chroma range must visibly report range_unstamped");

			// Clean up memo before stubDev leaves scope.
			memo.ReleaseGpuSpots();
			memo.SetGpuDevice(nullptr);
		}

		TEST_METHOD(IN49_GrainSeparationHostConnection_FadeStartEdgeAndPixelOutputs)
		{
			Vpv::GrainSeparationHost::Connection conn;

			// Frame 1: steady non-fade, wantPixelOutputs = false.
			const GrainSplit::LevelGpu::TemporalFrameOffer f1 = conn.BuildFrameOfferBase(
				24.0, 100.0, 4, false, false, false, 1, true, false, false);
			Assert::IsTrue(f1.reset == GrainLevel::Reset::None);
			Assert::IsFalse(f1.fading);
			Assert::IsFalse(f1.wantPixelOutputs);

			// Frame 2: rising edge confirmedFade false -> true emits Reset::FadeStart + fading = true + wantPixelOutputs = true.
			const GrainSplit::LevelGpu::TemporalFrameOffer f2 = conn.BuildFrameOfferBase(
				24.0, 141.67, 4, false, false, false, 1, true, true, true);
			Assert::IsTrue(f2.reset == GrainLevel::Reset::FadeStart, L"Rising fade edge must emit Reset::FadeStart");
			Assert::IsTrue(f2.fading, L"offer.fading must be true during fade");
			Assert::IsTrue(f2.wantPixelOutputs, L"offer.wantPixelOutputs must propagate true");

			// Frame 3: sustained fade true -> true must NOT re-emit Reset::FadeStart (edge-only), while keeping fading = true.
			const GrainSplit::LevelGpu::TemporalFrameOffer f3 = conn.BuildFrameOfferBase(
				24.0, 183.33, 4, false, false, false, 1, true, true, true);
			Assert::IsTrue(f3.reset == GrainLevel::Reset::None, L"Sustained fade must not re-trigger Reset::FadeStart");
			Assert::IsTrue(f3.fading, L"offer.fading must stay true while fade continues");

			// Frame 4: fade ends (true -> false).
			const GrainSplit::LevelGpu::TemporalFrameOffer f4 = conn.BuildFrameOfferBase(
				24.0, 225.0, 4, false, false, false, 1, true, false, false);
			Assert::IsTrue(f4.reset == GrainLevel::Reset::None);
			Assert::IsFalse(f4.fading);

			// Frame 5: new fade start (false -> true) re-arms and emits Reset::FadeStart.
			const GrainSplit::LevelGpu::TemporalFrameOffer f5 = conn.BuildFrameOfferBase(
				24.0, 266.67, 4, false, false, false, 1, true, true, true);
			Assert::IsTrue(f5.reset == GrainLevel::Reset::FadeStart, L"New fade rising edge must re-emit Reset::FadeStart");

			// Precedence negative controls: discontinuity -> MotionEpoch and confirmedCut -> Cut override fade start.
			const GrainSplit::LevelGpu::TemporalFrameOffer fDisc = conn.BuildFrameOfferBase(
				24.0, 308.33, 4, false, true, true, 2, true, false, true);
			Assert::IsTrue(fDisc.reset == GrainLevel::Reset::MotionEpoch);
			const GrainSplit::LevelGpu::TemporalFrameOffer fCut = conn.BuildFrameOfferBase(
				24.0, 350.0, 4, false, false, true, 2, true, true, true);
			Assert::IsTrue(fCut.reset == GrainLevel::Reset::Cut);
		}

		TEST_METHOD(F87_U1ComputeOnceVariant_AxesDistinctAndPointerInvariant)
		{
			pl_tex_t texA{};
			texA.params.w = 1920;
			texA.params.h = 1080;
			pl_tex_t texB{};
			texB.params.w = 1920;
			texB.params.h = 1080;
			Assert::IsTrue(&texA != &texB, L"Distinct stack addresses required for pointer-invariance check");

			const GrainSplit::Gpu::ActiveRect rect{ 0, 0, 1920, 1080 };
			const uint64_t hA = GrainSplit::Gpu::U1ComputeOnceVariant(
				&texA, 0, false, false, 16, 1.0, 0.0, rect,
				VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormClean, VpSkeleton::kSplitLawSingle);
			const uint64_t hB = GrainSplit::Gpu::U1ComputeOnceVariant(
				&texB, 0, false, false, 16, 1.0, 0.0, rect,
				VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormClean, VpSkeleton::kSplitLawSingle);
			Assert::AreEqual(hA, hB, L"F87: U1ComputeOnceVariant must be invariant to raw pl_tex pointer addresses");

			const uint64_t hFull = GrainSplit::Gpu::U1ComputeOnceVariant(
				&texA, 0, false, false, 16, 1.0, 0.0, rect,
				VpSkeleton::kRangeFull, VpSkeleton::kPlaneFormClean, VpSkeleton::kSplitLawSingle);
			const uint64_t hUnstamped = GrainSplit::Gpu::U1ComputeOnceVariant(
				&texA, 0, false, false, 16, 1.0, 0.0, rect,
				VpSkeleton::kRangeUnstamped, VpSkeleton::kPlaneFormClean, VpSkeleton::kSplitLawSingle);
			const uint64_t hRaw = GrainSplit::Gpu::U1ComputeOnceVariant(
				&texA, 0, false, false, 16, 1.0, 0.0, rect,
				VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormRaw, VpSkeleton::kSplitLawSingle);
			const uint64_t hMulti = GrainSplit::Gpu::U1ComputeOnceVariant(
				&texA, 0, false, false, 16, 1.0, 0.0, rect,
				VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormClean, VpSkeleton::kSplitLawMulti);

			// Audit C S8: range/planeForm stamps that do not change split pixels MUST collide in U1
			// so two identical splits with different stamps still trigger the U1 duplicate alarm.
			Assert::AreEqual(hA, hFull, L"S8: range stamp does not change split pixels and must not hide U1 duplicates");
			Assert::AreEqual(hA, hUnstamped, L"S8: unstamped range must not hide U1 duplicates");
			Assert::AreEqual(hA, hRaw, L"S8: planeForm stamp does not change split pixels and must not hide U1 duplicates");
			Assert::AreNotEqual(hA, hMulti, L"splitLaw Single vs Multi must produce distinct U1ComputeOnceVariant");
		}

		TEST_METHOD(F34Subsettings_BuildTemporalConfigAndSchemaValidation)
		{
			VpvRenderer::Fields s;
			s.grainSeparation = GrainLevel::GrainSeparationMode::Full;
			s.grainSepNeighbours = "6";
			s.grainSepDctShifts = 2;
			s.grainSepKappa = 1.75;
			const GrainSplit::LevelGpu::TemporalRuntimeConfig cfg6 =
				Vpv::GrainSeparationHost::Connection::BuildTemporalConfig(s, false, 4, false);
			Assert::AreEqual(6, cfg6.params.backFrames);
			Assert::AreEqual(0, cfg6.params.aheadFrames);
			Assert::AreEqual(2, cfg6.params.dctShifts);
			Assert::IsTrue(std::fabs(cfg6.params.neighbourKappa - 1.75) < 1e-12);

			s.grainSepNeighbours = "8";
			s.grainSepDctShifts = 4;
			s.grainSepKappa = 2.5;
			const GrainSplit::LevelGpu::TemporalRuntimeConfig cfg8 =
				Vpv::GrainSeparationHost::Connection::BuildTemporalConfig(s, false, 4, false);
			Assert::AreEqual(6, cfg8.params.backFrames);
			Assert::AreEqual(2, cfg8.params.aheadFrames);
			Assert::AreEqual(4, cfg8.params.dctShifts);
			Assert::IsTrue(std::fabs(cfg8.params.neighbourKappa - 2.5) < 1e-12);

			s.grainSepNeighbours = "12";
			const GrainSplit::LevelGpu::TemporalRuntimeConfig cfg12 =
				Vpv::GrainSeparationHost::Connection::BuildTemporalConfig(s, false, 4, false);
			Assert::AreEqual(8, cfg12.params.backFrames);
			Assert::AreEqual(4, cfg12.params.aheadFrames);

			// Original pathway negative control: forces GrainSeparationMode::Off.
			const GrainSplit::LevelGpu::TemporalRuntimeConfig cfgOrig =
				Vpv::GrainSeparationHost::Connection::BuildTemporalConfig(s, true, 4, false);
			Assert::IsTrue(cfgOrig.mode == GrainLevel::GrainSeparationMode::Off);

			// VpvSchemaKeys live validation (positive + out-of-range/malformed negative controls).
			using V = RendererProfileConfig::ProfileSchemaHooks::Verdict;
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_neighbours", "auto") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_neighbours", "6") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_neighbours", "8") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_neighbours", "12") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_neighbours", "4") == V::Invalid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_neighbours", "16") == V::Invalid);

			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_dct_shifts", "2") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_dct_shifts", "4") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_dct_shifts", "3") == V::Invalid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_dct_shifts", "8") == V::Invalid);

			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_kappa", "0.5") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_kappa", "1.0") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_kappa", "3.0") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_kappa", "0.25") == V::Invalid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_kappa", "3.5") == V::Invalid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "grain_sep_kappa", "1/2") == V::Invalid);

			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "source_id_save_suspicious_clips", "off") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "source_id_save_suspicious_clips", "on") == V::Valid);
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::Validate("input", "source_id_save_suspicious_clips", "maybe") == V::Invalid);
		}

		TEST_METHOD(DynamicLookahead_AllFiveSteps_DerivedFromDelayRateAndPrepTime)
		{
			// Owner 2026-12-25: target is 8 back + 4 ahead; ahead (4, 3, 2, 1, 0) is derived purely from
			// delay budget, source/film rate, display rate, and measured upload + motion time (no fixed 8+3 for film,
			// no hardcoded 200/250 ms assumptions).
			GrainLevel::DynamicLookaheadInput base;
			base.sourceHz = 24.0;
			base.displayHz = 60.0;
			base.signalHz = 60.0;
			base.swapchainFrames = DelayBudget::kSwapchainFrames;
			base.displayPhaseRefreshes = 1;
			base.processingMs = DelayBudget::kProcessingAllowanceMs;
			base.uploadMs = 15.0;
			base.motionMs = 25.0;   // upload + motion = 40 ms -> 24@60 full 8+4 needs ~281.3 ms
			base.queueAhead = 6;
			base.targetAhead = 4;
			base.lowLatency = false;

			// Step 8+4 at 24@60 when delay allows it (350 ms) — proves NO fixed 8+3 for film.
			GrainLevel::DynamicLookaheadInput d350 = base;
			d350.delayBudgetMs = 350.0;
			const GrainLevel::DynamicLookaheadResult r4 = GrainLevel::ComputeAvailableAhead(d350);
			Assert::AreEqual(4, r4.ahead, L"24@60 at 350 ms must yield full 8+4");
			Assert::IsTrue(r4.reason == GrainLevel::LookaheadReason::FullWindow);
			Assert::AreEqual(std::string("grain 8+4: full window"),
				GrainLevel::FormatCtrlIWindowLine(8, r4.ahead, r4.reason, d350.delayBudgetMs));

			// Step 8+3 at 24@60 with 250 ms delay -> exact Ctrl+I string "grain 8+3: delay 250 ms".
			GrainLevel::DynamicLookaheadInput d250 = base;
			d250.delayBudgetMs = 250.0;
			const GrainLevel::DynamicLookaheadResult r3 = GrainLevel::ComputeAvailableAhead(d250);
			Assert::AreEqual(3, r3.ahead, L"24@60 at 250 ms must yield 8+3");
			Assert::IsTrue(r3.reason == GrainLevel::LookaheadReason::DelayBudget);
			Assert::AreEqual(std::string("grain 8+3: delay 250 ms"),
				GrainLevel::FormatCtrlIWindowLine(8, r3.ahead, r3.reason, d250.delayBudgetMs));

			// Step 8+2 at 24@60 with 200 ms delay.
			GrainLevel::DynamicLookaheadInput d200 = base;
			d200.delayBudgetMs = 200.0;
			const GrainLevel::DynamicLookaheadResult r2 = GrainLevel::ComputeAvailableAhead(d200);
			Assert::AreEqual(2, r2.ahead, L"24@60 at 200 ms must yield 8+2");
			Assert::AreEqual(std::string("grain 8+2: delay 200 ms"),
				GrainLevel::FormatCtrlIWindowLine(8, r2.ahead, r2.reason, d200.delayBudgetMs));

			// Step 8+1 at 24@60 with 160 ms delay.
			GrainLevel::DynamicLookaheadInput d160 = base;
			d160.delayBudgetMs = 160.0;
			const GrainLevel::DynamicLookaheadResult r1 = GrainLevel::ComputeAvailableAhead(d160);
			Assert::AreEqual(1, r1.ahead, L"24@60 at 160 ms must yield 8+1");
			Assert::AreEqual(std::string("grain 8+1: delay 160 ms"),
				GrainLevel::FormatCtrlIWindowLine(8, r1.ahead, r1.reason, d160.delayBudgetMs));

			// Step 8+0 at 24@60 with 110 ms delay.
			GrainLevel::DynamicLookaheadInput d110 = base;
			d110.delayBudgetMs = 110.0;
			const GrainLevel::DynamicLookaheadResult r0 = GrainLevel::ComputeAvailableAhead(d110);
			Assert::AreEqual(0, r0.ahead, L"24@60 at 110 ms must yield 8+0");
			Assert::AreEqual(std::string("grain 8+0: delay 110 ms"),
				GrainLevel::FormatCtrlIWindowLine(8, r0.ahead, r0.reason, d110.delayBudgetMs));

			// 60@60 and 50@50 both fit full 8+4 inside 250 ms.
			GrainLevel::DynamicLookaheadInput s60 = d250;
			s60.sourceHz = 60.0;
			s60.displayHz = 60.0;
			s60.signalHz = 60.0;
			Assert::AreEqual(4, GrainLevel::ComputeAvailableAhead(s60).ahead, L"60@60 at 250 ms must yield full 8+4");

			GrainLevel::DynamicLookaheadInput s50 = d250;
			s50.sourceHz = 50.0;
			s50.displayHz = 50.0;
			s50.signalHz = 50.0;
			Assert::AreEqual(4, GrainLevel::ComputeAvailableAhead(s50).ahead, L"50@50 at 250 ms must yield full 8+4");

			// 24@24 needs ~331 ms for 8+4: 250 ms gives 8+2, 350 ms gives 8+4.
			GrainLevel::DynamicLookaheadInput s24on24 = base;
			s24on24.displayHz = 24.0;
			s24on24.signalHz = 0.0;
			s24on24.uploadMs = 11.0;
			s24on24.motionMs = 20.0;
			s24on24.delayBudgetMs = 250.0;
			Assert::AreEqual(2, GrainLevel::ComputeAvailableAhead(s24on24).ahead, L"24@24 at 250 ms must yield 8+2");
			s24on24.delayBudgetMs = 350.0;
			Assert::AreEqual(4, GrainLevel::ComputeAvailableAhead(s24on24).ahead, L"24@24 at 350 ms must yield full 8+4");

			// Longer delay (400 ms) grows look-ahead up to reader demand (up to kAheadCeiling = 6).
			GrainLevel::DynamicLookaheadInput d400 = base;
			d400.delayBudgetMs = 400.0;
			d400.targetAhead = static_cast<int>(VpSkeleton::kAheadCeiling);
			d400.queueAhead = static_cast<int>(VpSkeleton::kAheadCeiling);
			Assert::AreEqual(static_cast<int>(VpSkeleton::kAheadCeiling),
				GrainLevel::ComputeAvailableAhead(d400).ahead,
				L"400 ms delay must grow look-ahead up to reader target (kAheadCeiling)");

			// Audit C S3: measured conversion time (conversionMs) must enter preparation time (prepMs = conversionMs + uploadMs + motionMs).
			{
				GrainLevel::DynamicLookaheadInput dConv = d250;
				dConv.conversionMs = 0.0;
				const GrainLevel::DynamicLookaheadResult rNoConv = GrainLevel::ComputeAvailableAhead(dConv);
				Assert::AreEqual(3, rNoConv.ahead, L"S3 negative control: without conversion time, 24@60 at 250 ms fits 8+3");
				dConv.conversionMs = 30.0;   // pushes prepMs from 40 -> 70 ms, dropping usableMs by 30 ms -> 8+2
				const GrainLevel::DynamicLookaheadResult rWithConv = GrainLevel::ComputeAvailableAhead(dConv);
				Assert::AreEqual(70.0, rWithConv.prepMs, 1e-6, L"S3: prepMs must include conversionMs + uploadMs + motionMs");
				Assert::AreEqual(2, rWithConv.ahead, L"S3: measured conversionMs must reduce available ahead when crossing a frame period");
			}

			// Audit B S2: Low latency uses 10 back + 0 ahead visibly.
			GrainLevel::DynamicLookaheadInput ll = d350;
			ll.lowLatency = true;
			const GrainLevel::DynamicLookaheadResult rLL = GrainLevel::ComputeAvailableAhead(ll);
			Assert::AreEqual(0, rLL.ahead);
			const GrainLevel::ResolvedWindow wLL = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 4, true);
			Assert::AreEqual(10, wLL.back, L"Audit B S2: Low latency Full window must use 10 back frames");
			Assert::AreEqual(0, wLL.ahead, L"Audit B S2: Low latency Full window must use 0 ahead frames");
			Assert::AreEqual(std::string("grain 10+0: low latency"),
				GrainLevel::FormatCtrlIWindowLine(wLL.back, rLL.ahead, rLL.reason, ll.delayBudgetMs));
		}

		TEST_METHOD(DynamicLookahead_SettlingHysteresis_NoOscillationAndAutoRecovery)
		{
			GrainLevel::GrainTierLadder ladder;
			GrainLevel::GrainTierStepInput in;
			in.mode = GrainLevel::GrainSeparationMode::Auto;
			in.sourcePeriodMs = 1000.0 / 24.0;
			in.delayBudgetMs = 250.0;
			in.displayHz = 60.0;
			in.signalHz = 60.0;
			in.uploadMs = 15.0;
			in.motionMs = 25.0;
			in.queueAhead = 6;
			in.hasMeasurement = true;
			in.measuredGpuMs = 2.0;   // well below 12% of 41.67 ms (5.0 ms)
			in.multiFrameNeighboursActive = true;

			// Initial settle at 250 ms -> 8+3 with exact Ctrl+I window line.
			in.nowMs = 0.0;
			const GrainLevel::GrainTierStepResult r0 = ladder.Step(in);
			Assert::AreEqual(8, r0.window.back);
			Assert::AreEqual(3, r0.window.ahead);
			Assert::AreEqual(std::string("grain 8+3: delay 250 ms"), r0.ctrlIWindowLine);
			Assert::IsTrue(r0.statusLine.find("grain separation: grain 8+3: delay 250 ms") == 0u,
				L"Ctrl+I status line must expose exact active window and delay reason");

			// Explicit in-test negative control: prove raw ComputeAvailableAhead(motionMs=60) really yields 2 (not 3).
			{
				GrainLevel::DynamicLookaheadInput probe;
				probe.delayBudgetMs = 250.0;
				probe.sourceHz = 24.0;
				probe.displayHz = 60.0;
				probe.signalHz = 60.0;
				probe.uploadMs = 15.0;
				probe.motionMs = 60.0;
				probe.queueAhead = 6;
				probe.targetAhead = 4;
				Assert::AreEqual(2, GrainLevel::ComputeAvailableAhead(probe).ahead,
					L"Negative control: raw ComputeAvailableAhead(motionMs=60) must drop to 2");
				probe.motionMs = 100.0;
				Assert::AreEqual(1, GrainLevel::ComputeAvailableAhead(probe).ahead,
					L"Negative control: raw ComputeAvailableAhead(motionMs=100) must drop to 1");
			}

			// Ping-pong single-frame motion jitter (alternating 25 ms <-> 60 ms every 500 ms for 6 s):
			// MUST stay rock-steady at 8+3 with ZERO frame-to-frame oscillation.
			for (int i = 1; i <= 12; ++i)
			{
				in.nowMs = i * 500.0;
				in.motionMs = (i % 2 == 1) ? 60.0 : 25.0;
				const GrainLevel::GrainTierStepResult rJit = ladder.Step(in);
				Assert::AreEqual(3, rJit.window.ahead,
					L"Alternating prep spikes must NEVER oscillate look-ahead frame-to-frame");
			}

			// Sustained elevated motion time (100 ms -> raw 1 ahead) for >= kGrainTierDownAfterMs (2000 ms) steps down to 8+1.
			in.motionMs = 100.0;
			in.nowMs = 7000.0;
			Assert::AreEqual(3, ladder.Step(in).window.ahead, L"First frame of deficit starts dwell timer");
			in.nowMs = 8500.0;
			Assert::AreEqual(3, ladder.Step(in).window.ahead, L"Below 2000 ms dwell holds steady at 8+3");
			in.nowMs = 9100.0;
			const GrainLevel::GrainTierStepResult rDown = ladder.Step(in);
			Assert::AreEqual(1, rDown.window.ahead, L"Sustained >=2000 ms deficit steps cleanly to 8+1");
			Assert::AreEqual(std::string("grain 8+1: delay 250 ms"), rDown.ctrlIWindowLine,
				L"Ctrl+I line must reflect stepped-down 8+1 window");

			// Single calm frame must NOT immediately bounce back up (hysteresis).
			in.motionMs = 25.0;
			in.nowMs = 9200.0;
			Assert::AreEqual(1, ladder.Step(in).window.ahead, L"Single calm frame must not bounce back up");
			in.nowMs = 15000.0;
			Assert::AreEqual(1, ladder.Step(in).window.ahead, L"Below 10000 ms calm dwell holds steady at 8+1");

			// Multi-step calm recovery: steps UP one step per kGrainTierUpCalmMs (10000 ms): 8+1 -> 8+2 -> 8+3!
			in.nowMs = 19300.0;
			const GrainLevel::GrainTierStepResult rRec1 = ladder.Step(in);
			Assert::AreEqual(2, rRec1.window.ahead, L"First 10 s calm window recovers one step (8+1 -> 8+2)");
			Assert::AreEqual(std::string("grain 8+2: delay 250 ms"), rRec1.ctrlIWindowLine,
				L"Ctrl+I line must show intermediate 8+2 recovery step");

			in.nowMs = 29400.0;
			const GrainLevel::GrainTierStepResult rRec2 = ladder.Step(in);
			Assert::AreEqual(3, rRec2.window.ahead, L"Second 10 s calm window recovers to full available 8+3");
			Assert::AreEqual(std::string("grain 8+3: delay 250 ms"), rRec2.ctrlIWindowLine,
				L"Ctrl+I line must show recovered 8+3 window");

			// Explicit delay setting raise (250 ms -> 350 ms) immediately re-settles to full 8+4.
			in.delayBudgetMs = 350.0;
			in.nowMs = 29500.0;
			const GrainLevel::GrainTierStepResult r350 = ladder.Step(in);
			Assert::AreEqual(4, r350.window.ahead, L"Raising delay to 350 ms must settle immediately to 8+4");
			Assert::AreEqual(std::string("grain 8+4: full window"), r350.ctrlIWindowLine);
		}

		TEST_METHOD(DynamicLookahead_EdgeCases_FallbackReasonsAndImmediateResettle)
		{
			// 1. delayBudgetMs == 0 / NaN / negative / sourceHz == 0 fall back cleanly to queueAhead.
			{
				GrainLevel::DynamicLookaheadInput in;
				in.delayBudgetMs = 0.0;
				in.sourceHz = 24.0;
				in.queueAhead = 3;
				in.targetAhead = 4;
				const GrainLevel::DynamicLookaheadResult rZero = GrainLevel::ComputeAvailableAhead(in);
				Assert::AreEqual(3, rZero.ahead);
				Assert::IsTrue(rZero.reason == GrainLevel::LookaheadReason::QueueDepth);
				Assert::AreEqual(std::string("grain 8+3: queue depth"),
					GrainLevel::FormatCtrlIWindowLine(8, rZero.ahead, rZero.reason, 0.0));

				in.delayBudgetMs = std::numeric_limits<double>::quiet_NaN();
				Assert::AreEqual(3, GrainLevel::ComputeAvailableAhead(in).ahead, L"NaN delay must fall back cleanly to queueAhead");

				in.delayBudgetMs = -100.0;
				Assert::AreEqual(3, GrainLevel::ComputeAvailableAhead(in).ahead, L"Negative delay must fall back cleanly to queueAhead");

				in.delayBudgetMs = 250.0;
				in.sourceHz = 0.0;
				Assert::AreEqual(3, GrainLevel::ComputeAvailableAhead(in).ahead, L"sourceHz == 0 must fall back cleanly to queueAhead");
			}

			// 2. QueueDepth-bound reason when delay fits 4 but queue only holds 2.
			{
				GrainLevel::DynamicLookaheadInput in;
				in.delayBudgetMs = 350.0;
				in.sourceHz = 24.0;
				in.displayHz = 60.0;
				in.signalHz = 60.0;
				in.uploadMs = 15.0;
				in.motionMs = 25.0;
				in.queueAhead = 2;
				in.targetAhead = 4;
				const GrainLevel::DynamicLookaheadResult rQ = GrainLevel::ComputeAvailableAhead(in);
				Assert::AreEqual(2, rQ.ahead);
				Assert::IsTrue(rQ.reason == GrainLevel::LookaheadReason::QueueDepth);
				Assert::AreEqual(std::string("grain 8+2: queue depth"),
					GrainLevel::FormatCtrlIWindowLine(8, rQ.ahead, rQ.reason, in.delayBudgetMs));
			}

			// 3. fixedCostsMsOverride (live QueueHold::fixedMs with render-ahead / pulldown cadence lead) prevents drift.
			{
				GrainLevel::DynamicLookaheadInput in;
				in.delayBudgetMs = 250.0;
				in.sourceHz = 24.0;
				in.displayHz = 60.0;
				in.uploadMs = 10.0;
				in.motionMs = 20.0;
				in.queueAhead = 6;
				in.targetAhead = 4;
				in.fixedCostsMsOverride = 60.0;   // hold = 190, usable = 160 -> floor(160/41.67) = 3
				Assert::AreEqual(3, GrainLevel::ComputeAvailableAhead(in).ahead);
				in.fixedCostsMsOverride = 120.0;  // +60 ms render-ahead/cadence lead -> hold = 130, usable = 100 -> 2
				Assert::AreEqual(2, GrainLevel::ComputeAvailableAhead(in).ahead,
					L"fixedCostsMsOverride must shift ahead immediately when render-ahead/cadence lead raises fixedMs");
			}

			// 4. displayHz / signalHz / swapchainFrames changes trigger immediateResettle without 2 s / 10 s dwell.
			{
				GrainLevel::GrainTierLadder ladder;
				GrainLevel::GrainTierStepInput in;
				in.mode = GrainLevel::GrainSeparationMode::Full;
				in.sourcePeriodMs = 1000.0 / 24.0;
				in.delayBudgetMs = 250.0;
				in.displayHz = 60.0;
				in.signalHz = 60.0;
				in.swapchainFrames = 2;
				in.uploadMs = 15.0;
				in.motionMs = 25.0;
				in.queueAhead = 6;
				in.multiFrameNeighboursActive = true;
				in.nowMs = 0.0;
				Assert::AreEqual(3, ladder.Step(in).window.ahead);

				// Switch display 60 Hz -> 24 Hz (1 frame later, 42 ms elapsed):
				// fixed = (2 + 1) * 41.67 + 8 = 133 ms, hold = 117 ms, usable = 117 - 40 = 77 ms -> floor(77 / 41.67) = 1 (8+1).
				in.displayHz = 24.0;
				in.signalHz = 0.0;
				in.nowMs = 42.0;
				Assert::AreEqual(1, ladder.Step(in).window.ahead,
					L"displayHz/signalHz format change must immediately re-settle without waiting 2 s");

				// Swapchain depth 2 -> 4 (1 frame later): must immediately re-settle downward to 8+0.
				in.swapchainFrames = 4;
				in.nowMs = 84.0;
				Assert::AreEqual(0, ladder.Step(in).window.ahead,
					L"swapchainFrames change must immediately re-settle");

				// Original pathway forces Off and clears Ctrl+I line.
				in.originalPathway = true;
				in.nowMs = 126.0;
				const GrainLevel::GrainTierStepResult rOrig = ladder.Step(in);
				Assert::IsTrue(rOrig.activeTier == GrainLevel::ActiveGrainTier::Off);
				Assert::AreEqual(0, rOrig.window.Total());
				Assert::AreEqual(std::string("grain off"), rOrig.ctrlIWindowLine);
			}

			// 5. Lean & Minimal interaction + truthful single-frame wording when multiFrameNeighboursActive == false && delay == 0.
			{
				GrainLevel::GrainTierLadder ladder;
				GrainLevel::GrainTierStepInput in;
				in.mode = GrainLevel::GrainSeparationMode::Lean;
				in.sourcePeriodMs = 1000.0 / 24.0;
				in.delayBudgetMs = 0.0;
				in.queueAhead = 4;
				in.multiFrameNeighboursActive = false;
				in.nowMs = 0.0;
				const GrainLevel::GrainTierStepResult rLeanSf = ladder.Step(in);
				Assert::AreEqual(6, rLeanSf.window.back);
				Assert::AreEqual(2, rLeanSf.window.ahead);
				Assert::IsTrue(rLeanSf.statusLine.find("grain separation:") == 0u);
				Assert::IsTrue(rLeanSf.statusLine.find("single-frame") != std::string::npos,
					L"Single-frame mode without delay budget must keep truthful (single-frame) label");
				Assert::IsTrue(rLeanSf.statusLine.find("6+2") == std::string::npos,
					L"Single-frame mode must not claim multi-frame 6+2");

				// Audit C Must-Fix #2 negative control: active delay hold (250 ms) with 0 neighbours MUST still say single-frame!
				{
					GrainLevel::GrainTierLadder sfDelayLadder;
					GrainLevel::GrainTierStepInput sfIn;
					sfIn.mode = GrainLevel::GrainSeparationMode::Full;
					sfIn.sourcePeriodMs = 1000.0 / 24.0;
					sfIn.delayBudgetMs = 250.0;
					sfIn.displayHz = 60.0;
					sfIn.queueAhead = 4;
					sfIn.multiFrameNeighboursActive = false;
					sfIn.singleFrameReason = "no neighbour frames";
					sfIn.nowMs = 0.0;
					const GrainLevel::GrainTierStepResult rSfDelay = sfDelayLadder.Step(sfIn);
					Assert::IsTrue(rSfDelay.ctrlIWindowLine.find("single-frame") != std::string::npos,
						L"Must-Fix #2: Ctrl+I must say single-frame when 0 neighbours are active even with delayBudgetMs > 0");
					Assert::IsTrue(rSfDelay.ctrlIWindowLine.find("8+4") == std::string::npos && rSfDelay.ctrlIWindowLine.find("8+3") == std::string::npos,
						L"Must-Fix #2: Ctrl+I must never claim 8+4/8+3 when 0 neighbours are active");
					Assert::IsTrue(rSfDelay.statusLine.find("single-frame") != std::string::npos,
						L"Must-Fix #2: StatusLine must say single-frame when 0 neighbours are active even with delayBudgetMs > 0");
				}

				in.mode = GrainLevel::GrainSeparationMode::Minimal;
				in.delayBudgetMs = 250.0;
				in.displayHz = 60.0;
				in.multiFrameNeighboursActive = true;
				in.nowMs = 42.0;
				const GrainLevel::GrainTierStepResult rMin = ladder.Step(in);
				Assert::AreEqual(6, rMin.window.back);
				Assert::AreEqual(0, rMin.window.ahead);
				Assert::AreEqual(std::string("grain 6+0: full window"), rMin.ctrlIWindowLine);
			}
		}

		TEST_METHOD(Point4_QueueAheadCapacityAndArrivalTriggeredMotionWalk)
		{
			// Limit #1 ("target minus 1" fix): when delay hold is active, target IS the post-dequeue hold count
			// (ahead frames), so QueueAheadCapacityForTarget must NOT subtract 1.
			Assert::AreEqual(size_t(0), VpQueueRules::QueueAheadCapacityForTarget(0, true, 16),
				L"Hold-active target=0 must yield 0");
			Assert::AreEqual(size_t(4), VpQueueRules::QueueAheadCapacityForTarget(4, true, 16),
				L"Hold-active target=4 must expose 4 ahead slots (never target - 1 = 3)");
			Assert::AreEqual(size_t(6), VpQueueRules::QueueAheadCapacityForTarget(6, true, 16),
				L"Longer delay target=6 must expose all 6 ahead slots within capacity");
			Assert::AreEqual(size_t(4), VpQueueRules::QueueAheadCapacityForTarget(6, true, 5),
				L"Hold-active ahead capacity remains bounded by capacity - 1");

			// Negative controls (non-hold frame-count / low-latency pre-leave paths keep target - 1).
			Assert::AreEqual(size_t(4), VpQueueRules::QueueAheadCapacityForTarget(5, false, 16),
				L"Non-hold frame-count target=5 keeps target - 1 = 4");
			Assert::AreEqual(size_t(1), VpQueueRules::QueueAheadCapacityForTarget(2, false, 16),
				L"Low-latency Games target=2 keeps target - 1 = 1");
			Assert::AreEqual(size_t(0), VpQueueRules::QueueAheadCapacityForTarget(1, false, 16),
				L"Low-latency Competitive target=1 keeps target - 1 = 0");

			// Limit #2b (arrival-triggered motion walk during delay hold wait):
			Assert::IsTrue(VpQueueRules::ShouldTriggerArrivalMotionWalk(10, 9, 4, 9, 4),
				L"Newly arrived frame (seq 10 > lastSubmitted 9) must trigger motion walk immediately");
			Assert::IsFalse(VpQueueRules::ShouldTriggerArrivalMotionWalk(10, 9, 4, 10, 4),
				L"Already-walked unchanged queue must NOT spin");
			Assert::IsTrue(VpQueueRules::ShouldTriggerArrivalMotionWalk(10, 9, 5, 10, 4),
				L"Conversion completing on a queued frame must re-trigger motion walk immediately");
			Assert::IsFalse(VpQueueRules::ShouldTriggerArrivalMotionWalk(10, 10, 5, 9, 4),
				L"Already-submitted newest frame needs no extra walk");

			// Point 5: EarlyUpload dynamic pool slot growth stays strictly within CapBytes() memory budget.
			const size_t frame4kBytes = size_t(3840) * size_t(2160) * 4u;   // 33,177,600 B
			const size_t cap1GiB = size_t(1) << 30;
			const size_t cap256MiB = size_t(256) << 20;                     // fits floor(268,435,456 / 33,177,600) = 8 slots
			Assert::AreEqual(10, EarlyUpload::ComputeTargetSlots(6, 10, frame4kBytes, cap1GiB),
				L"Longer delay must grow EarlyUpload slot count when within CapBytes");
			Assert::AreEqual(8, EarlyUpload::ComputeTargetSlots(6, 12, frame4kBytes, cap256MiB),
				L"EarlyUpload slot growth must cap strictly to floor(CapBytes / frameBytes)");
			Assert::AreEqual(8, EarlyUpload::ComputeTargetSlots(8, 5, frame4kBytes, cap1GiB),
				L"EnsureSlotCount must never shrink live open slots");
			Assert::AreEqual(6, EarlyUpload::ComputeTargetSlots(6, 10, frame4kBytes, 0),
				L"Zero byte cap must prevent unbounded slot growth");
		}

		TEST_METHOD(MustFix1_RealHostPath_PopulateNeighboursAndComposedVectors_Steps43210)
		{
			// Real host-path test for Must-Fix #1, A1, A2, S7, M3/M10:
			//   - Exercises Vpv::GrainSeparationHost::Connection::PopulateNeighboursFromHost over a real SkeletonMemo,
			//     real kComposedVectors (id 34) owner fill backed by VpComposed::Product + VectorEnginePairSource,
			//     and M3/M10 kept single-frame D (kP10dSingleSplitD, id 39) with zero P13/P10 neighbour re-splits
			//     across settled ahead steps 4, 3, 2, 1, 0 and low-latency 10+0.
			//   - Fails immediately if host wiring (engine / kComposedVectors / kP10dSingleSplitD) is removed.
			constexpr int kW = 128;
			constexpr int kH = 128;
			constexpr int kGridW = 16;
			constexpr int kGridH = 16;
			constexpr double kBlockPx = 8.0;

			struct StubTrustMemo final : VpMotion::IFlowTrustMemo
			{
				std::vector<float> trust;
				StubTrustMemo() : trust(static_cast<size_t>(kGridW) * kGridH, 1.0f) {}
				const float* CellTrust(float) const override { return trust.data(); }
				const float* CellTrustBackward(float) const override { return trust.data(); }
			};

			struct FakeHostVectorEngine final : VpMotion::IVectorEngine
			{
				StubTrustMemo trustMemo;
				std::vector<int16_t> fwdRaw;
				std::vector<int16_t> bwdRaw;
				uint64_t minSeq = 1;
				uint64_t maxSeq = 30;

				FakeHostVectorEngine()
				{
					const size_t cells = static_cast<size_t>(kGridW) * kGridH;
					fwdRaw.resize(cells * 2u);
					bwdRaw.resize(cells * 2u);
					for (size_t i = 0; i < cells; ++i)
					{
						// +1.0 source px per step forward (32 = 1.0 engine px at enginePxToSource = 1.0), -1.0 backward.
						fwdRaw[i * 2u] = 32;
						fwdRaw[i * 2u + 1u] = 0;
						bwdRaw[i * 2u] = -32;
						bwdRaw[i * 2u + 1u] = 0;
					}
				}

				uint64_t LatestVerifiedFieldSeq() const override { return maxSeq; }
				uint64_t FieldEra() const override { return 1; }
				bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return true; }
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				bool FlowOf(uint64_t seq, VpMotion::FlowView& out) const override
				{
					out = VpMotion::FlowView{};
					if (seq <= minSeq || seq > maxSeq)
						return false;
					out.from = seq - 1u;
					out.to = seq;
					out.gridW = kGridW;
					out.gridH = kGridH;
					out.blockSize = kBlockPx;
					out.blockSizeY = kBlockPx;
					out.rawForward = fwdRaw.data();
					out.rawBackward = bwdRaw.data();
					out.rawUnitsPerEnginePx = 32.0;
					out.enginePxToSource = 1.0;
					out.enginePxToSourceY = 1.0;
					out.cellEnginePx = 8;
					out.engineW = kW;
					out.engineH = kH;
					out.trustMemo = &trustMemo;
					return true;
				}
			} fakeEngine;

			pl_fmt_t r16Fmt{};
			r16Fmt.type = PL_FMT_UNORM;
			r16Fmt.num_components = 1;
			r16Fmt.component_depth[0] = 16;

			pl_tex_t dummyTex{};
			dummyTex.params.w = kW;
			dummyTex.params.h = kH;
			dummyTex.params.format = &r16Fmt;
			dummyTex.params.sampleable = true;

			pl_tex_t dummyBlocksTex{};
			dummyBlocksTex.params.w = kW / 16;
			dummyBlocksTex.params.h = kH / 16;
			dummyBlocksTex.params.format = &r16Fmt;
			dummyBlocksTex.params.sampleable = true;

			VpSkeleton::SkeletonMemo memo;
			int hostTag = 0;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());

			// Register P13 view fill delegating to real SourcePlanes::MakeOwnerFill() for seq 1..30,
			// and count calls to prove the M3/M10 fast path never touches P13 or P10 when kP10dSingleSplitD is registered.
			struct ScopedForgetHost
			{
				const void* host = nullptr;
				~ScopedForgetHost() { if (host) Vpv::Capture::SourcePlanes::Forget(host); }
			} forgetHostGuard{ &hostTag };
			int p13FillCalls = 0;
			int p10FillCalls = 0;
			VpSkeleton::OwnerFill realP13Fill = Vpv::Capture::SourcePlanes::MakeOwnerFill();
			VpSkeleton::OwnerFill p13Fill;
			p13Fill.view = true;
			p13Fill.frameScoped = true;
			p13Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) -> bool {
				++p13FillCalls;
				if (req.seq < 1u || req.seq > 30u)
					return false;
				Vpv::Capture::SourcePlaneSet sp;
				sp.seq = req.seq;
				sp.planes = 1;
				sp.tex[0] = &dummyTex;
				sp.components[0] = 1;
				sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
				sp.repr.bits.sample_depth = 16;
				sp.repr.bits.color_depth = 10;
				sp.repr.bits.bit_shift = 6;
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				Vpv::Capture::SourcePlanes::Offer(&hostTag, sp);
				return realP13Fill.fill(req, m, out);
			};
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, std::move(p13Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			// Register P10 single-frame view fill matching unified VariantFor (requireRangeStamp = true).
			pl_bit_encoding r16Bits{};
			r16Bits.sample_depth = 16;
			r16Bits.color_depth = 10;
			r16Bits.bit_shift = 6;
			const double expectedCu = VpvGpu::CodeUnit(&dummyTex, r16Bits, 10);
			VpSkeleton::OwnerFill p10Fill;
			p10Fill.view = true;
			p10Fill.frameScoped = true;
			p10Fill.requireRangeStamp = true;
			p10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
			p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
				++p10FillCalls;
				if (req.variant.splitLaw != VpSkeleton::kSplitLawSingle || req.variant.range == VpSkeleton::kRangeUnstamped)
					return false;
				auto f = std::make_shared<GrainSplit::Gpu::Frame>();
				f->split = &dummyTex;
				f->blocks = &dummyBlocksTex;
				f->w = kW;
				f->h = kH;
				f->bw = kW / 16;
				f->bh = kH / 16;
				f->B = 16;
				f->scale = 1.0;
				f->codeUnit = expectedCu;
				f->component = 0;
				f->storage = GrainSplit::Storage::Full;
				f->seq = req.seq;
				f->version = GrainSplit::kUnitVersion;
				f->splitLaw = VpSkeleton::kSplitLawSingle;
				out.gpu.resource = f.get();
				out.gpu.keepAlive = f;
				out.gpu.width = static_cast<uint32_t>(kW);
				out.gpu.height = static_cast<uint32_t>(kH);
				return true;
			};
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					GrainSplit::Gpu::kOwnerUnit, std::move(p10Fill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			// Register M3/M10 kept single-frame D owner (kP10dSingleSplitD, id 39) required by PopulateNeighboursFromHost.
			VpSkeleton::OwnerFill p10dFill;
			p10dFill.view = true;
			p10dFill.frameScoped = true;
			p10dFill.requireRangeStamp = true;
			p10dFill.variantAxes = GrainSplit::Gpu::VariantOwner::SingleSplitDServedAxes();
			p10dFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
				if (req.seq < 1u || req.seq > 30u ||
					req.variant.splitLaw != VpSkeleton::kSplitLawSingle ||
					req.variant.range == VpSkeleton::kRangeUnstamped)
					return false;
				auto df = std::make_shared<GrainSplit::Gpu::SingleSplitDFrame>();
				df->dTex = &dummyTex;
				df->w = kW;
				df->h = kH;
				df->active = GrainSplit::Gpu::ActiveRect{ 0, 0, kW, kH };
				df->codeUnit = expectedCu;
				df->baseScale = 1.0f;
				df->seq = req.seq;
				df->range = req.variant.range;
				df->splitLaw = VpSkeleton::kSplitLawSingle;
				out.gpu.resource = df.get();
				out.gpu.keepAlive = df;
				out.gpu.width = static_cast<uint32_t>(kW);
				out.gpu.height = static_cast<uint32_t>(kH);
				return true;
			};
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu,
					GrainSplit::Gpu::kOwnerUnit, std::move(p10dFill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			Vpv::GrainSeparationHost::Connection conn;
			const uint64_t curSeq = 15u;
			auto pairOk = [](uint64_t, uint64_t) { return true; };

			// Test ALL FIVE settled ahead windows: 4, 3, 2, 1, 0!
			for (int ahead : { 4, 3, 2, 1, 0 })
			{
				GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, ahead, false);
				Assert::AreEqual(8, win.back);
				Assert::AreEqual(ahead, win.ahead);

				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs;
				conn.PopulateNeighboursFromHost(
					&hostTag, &memo, &fakeEngine, pairOk,
					curSeq, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, false, 2.0, win, nbs);

				Assert::IsTrue(memo.HasOwnerFill(VpSkeleton::kComposedVectors, VpSkeleton::AcquireForm::Cpu),
					L"Real host path must register kComposedVectors (id 34) owner fill on SkeletonMemo");
				Assert::AreEqual(static_cast<size_t>(8 + ahead), nbs.size(),
					L"Real host path must populate exact settled window (8 back + ahead) neighbours");

				int backCount = 0;
				int aheadCount = 0;
				for (const auto& nb : nbs)
				{
					Assert::IsNotNull(nb.dTex, L"Neighbour must carry kept single-frame D texture (kP10dSingleSplitD)");
					Assert::IsTrue(nb.flow.ownedPlane != nullptr && nb.flow.Has(),
						L"Neighbour must carry real composed vector plane from kComposedVectors (id 34)");
					Assert::IsTrue(nb.dPin != nullptr,
						L"Neighbour must pin kP10dSingleSplitD keepAlive handle safely");
					if (nb.offset < 0) ++backCount;
					if (nb.offset > 0) ++aheadCount;
				}
				Assert::AreEqual(0, p13FillCalls, L"M3/M10 fast path must never invoke P13 neighbour lookup on hit");
				Assert::AreEqual(0, p10FillCalls, L"M3/M10 fast path must never invoke P10 neighbour re-split on hit");
				Assert::AreEqual(8, backCount, L"Exact 8 backward neighbours populated");
				Assert::AreEqual(ahead, aheadCount, L"Exact settled ahead neighbour count populated");
			}

			// Audit B S2: Low latency (10 back + 0 ahead) populates 10 backward neighbours and 0 ahead!
			{
				const GrainLevel::ResolvedWindow llWin = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 4, true);
				Assert::AreEqual(10, llWin.back);
				Assert::AreEqual(0, llWin.ahead);
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> llNbs;
				conn.PopulateNeighboursFromHost(
					&hostTag, &memo, &fakeEngine, pairOk,
					curSeq, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, true, 2.0, llWin, llNbs);
				Assert::AreEqual(size_t(10), llNbs.size(), L"Low latency host path must populate 10 back + 0 ahead neighbours");
				for (const auto& nb : llNbs)
					Assert::IsTrue(nb.offset < 0 && nb.offset >= -10, L"Low latency neighbours must be strictly backward (-1..-10)");
			}

			// Negative control 1: removing host vector engine wiring leaves neighbours empty (proves test fails without host wiring!).
			{
				const GrainLevel::ResolvedWindow fullWin = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 4, false);
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> emptyNbs;
				conn.PopulateNeighboursFromHost(
					&hostTag, &memo, nullptr, pairOk,
					curSeq, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, false, 2.0, fullWin, emptyNbs);
				Assert::IsTrue(emptyNbs.empty(), L"Negative control: absent host vector engine must yield 0 neighbours");
			}

			// Negative control 2 (S7 / Point 4): unknown range is visibly refused (kComposedVectors & P10).
			{
				const GrainLevel::ResolvedWindow fullWin = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 4, false);
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> unkNbs;
				conn.PopulateNeighboursFromHost(
					&hostTag, &memo, &fakeEngine, pairOk,
					curSeq, kW, kH, PL_COLOR_LEVELS_UNKNOWN, 1, false, false, 2.0, fullWin, unkNbs);
				Assert::IsTrue(unkNbs.empty(), L"S7 negative control: PL_COLOR_LEVELS_UNKNOWN must not populate unstamped neighbours");

				const VpSkeleton::VariantKey badCvKey = Vpv::GrainSeparationHost::ComposedVectorVariantFor(
					VpComposed::Dir::Back, 1, kW, kH, VpSkeleton::kRangeUnstamped);
				const VpSkeleton::AcquireResult badCvRes = memo.Acquire(
					VpSkeleton::kComposedVectors, curSeq, VpSkeleton::AcquireForm::Cpu, badCvKey);
				Assert::IsFalse(badCvRes.Ok(), L"kComposedVectors (id 34) must visibly refuse kRangeUnstamped");
			}

			// A1 / A2 unified VariantFor & LumaSplitScaleForHeight contract check:
			{
				const GrainSplit::Gpu::ActiveRect crop{ 0, 16, 128, 112 };
				const VpSkeleton::VariantKey kDefault = GrainSplit::Gpu::VariantFor(
					128, 128, 1.0, 10, crop, 0, VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::VariantKey kClean = GrainSplit::Gpu::VariantFor(
					128, 128, 1.0, 10, crop, 0, VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormClean, VpSkeleton::kSplitLawSingle);
				Assert::IsTrue(kDefault == kClean, L"A1: kPlaneFormClean must equal kPlaneFormDefault so cropped frames never split twice");
				Assert::AreEqual(1.0, GrainSplit::Gpu::LumaSplitScaleForHeight(720), 1e-12, L"A2: 720p luma split scale must floor at 1.0");
				Assert::AreEqual(1.0, GrainSplit::Gpu::LumaSplitScaleForHeight(1080), 1e-12, L"A2: 1080p luma split scale must be 1.0");
				Assert::AreEqual(2.0, GrainSplit::Gpu::LumaSplitScaleForHeight(2160), 1e-12, L"A2: 4K luma split scale must be 2.0");
				Assert::AreEqual(4.0, GrainSplit::Gpu::LumaSplitScaleForHeight(4320), 1e-12, L"A2: 8K luma split scale must be 4.0");
			}

			memo.ReleaseGpuSpots();
		}

		// F34 M1 + M2: Verify real VectorEngineState::PruneBehindRender() + 16-pair P2Slot ring edge
		// (default 3 back negative control -> 8+4 reaches 8 back -> 10+6 fits exact 16-pair ring edge with 0 evictions).
		TEST_METHOD(M1_M2_RealVectorEngineState_PruneAndRingEdge_10BackPlus6Ahead)
		{
			VpMotion::VectorEngineState state;
			Assert::AreEqual(MotionAhead::kPairsKeptBehind, state.PairsKeptBehind(),
				L"Default retention with no reader declaring >3 must stay kPairsKeptBehind (3)");
			Assert::AreEqual(10, MotionAhead::kMaxPairsKeptBehind,
				L"Max pairs kept behind must equal 16 - kAheadCeiling(6) = 10");

			auto makeFlow = [](int gw, int gh) -> MotionAhead::FlowPtr {
				auto f = std::make_shared<MotionAhead::Flow>();
				f->halfW = gw * 8;
				f->halfH = gh * 8;
				f->gridW = gw;
				f->gridH = gh;
				f->forward.assign(static_cast<size_t>(gw) * gh * 2u, int16_t(32));
				f->backward.assign(static_cast<size_t>(gw) * gh * 2u, int16_t(-32));
				return f;
			};

			// Negative control: default retention (3 pairs behind) prunes pairs older than renderSeq - 2.
			for (uint64_t to = 2; to <= 30; ++to)
			{
				Assert::IsTrue(state.p2Slot->Publish(to - 1, to, 0, makeFlow(8, 8)));
				state.PruneBehindRender(to);
			}
			Assert::IsTrue(state.FindCurrent(29, 30) != nullptr);
			Assert::IsTrue(state.FindCurrent(28, 29) != nullptr);
			Assert::IsTrue(state.FindCurrent(27, 28) != nullptr);
			Assert::IsTrue(state.FindCurrent(26, 27) == nullptr,
				L"Negative control: default retention of 3 must drop pair (26,27) at frame 30");

			// Positive case (standard 8+4): declared back=8 keeps pairs (22,23)..(29,30) after PruneBehindRender(30).
			state.p2Slot->SetGeneration(1);
			state.SetDeclaredPairsKeptBehind(8);
			Assert::AreEqual(8, state.PairsKeptBehind());
			for (uint64_t to = 2; to <= 30; ++to)
			{
				Assert::IsTrue(state.p2Slot->Publish(to - 1, to, 1, makeFlow(8, 8)));
				state.PruneBehindRender(to);
			}
			for (uint64_t k = 0; k < 8; ++k)
			{
				Assert::IsTrue(state.FindCurrent(29 - k, 30 - k) != nullptr,
					L"Declared back=8 must retain all 8 pairs behind render frame 30");
			}
			Assert::IsTrue(state.FindCurrent(21, 22) == nullptr,
				L"Declared back=8 must prune pair older than 8 behind");

			// Edge test: 10 back + 6 ahead == 16 pairs == kP2RingPairs (zero evictions, every pair retained!).
			// Advance motionValidity stream generation to match the store generation so FindCurrent accepts gen 2.
			state.motionValidity.Invalidate(MotionValidity::Cause::Seek);
			const uint64_t edgeGen = state.motionValidity.StreamGeneration();
			Assert::AreEqual<uint64_t>(2u, edgeGen);
			state.p2Slot->SetGeneration(edgeGen);
			state.SetDeclaredPairsKeptBehind(10);
			Assert::AreEqual(10, state.PairsKeptBehind());
			const auto beforeEdge = state.p2Slot->GetStats();
			const uint64_t renderSeq = 20;
			for (uint64_t to = renderSeq - 9; to <= renderSeq + 6; ++to)
			{
				Assert::IsTrue(state.p2Slot->Publish(to - 1, to, edgeGen, makeFlow(8, 8)));
			}
			state.PruneBehindRender(renderSeq);
			const auto afterEdge = state.p2Slot->GetStats();
			Assert::AreEqual(beforeEdge.evicted, afterEdge.evicted,
				L"10 back + 6 ahead (16 pairs) must fit kP2RingPairs=16 with zero evictions");
			for (uint64_t to = renderSeq - 9; to <= renderSeq + 6; ++to)
			{
				Assert::IsTrue(state.FindCurrent(to - 1, to) != nullptr,
					L"Every pair in [render-9, render+6] must survive PruneBehindRender(render)");
			}

			// Clamp guard: requesting > 10 behind caps safely at kMaxPairsKeptBehind (10).
			state.SetDeclaredPairsKeptBehind(15);
			Assert::AreEqual(10, state.PairsKeptBehind());
			// Restoring Off / 0 returns to kPairsKeptBehind (3).
			state.SetDeclaredPairsKeptBehind(0);
			Assert::AreEqual(MotionAhead::kPairsKeptBehind, state.PairsKeptBehind());
		}

		// F34 M3: 100-frame split counter test on a REAL SkeletonMemo proving kP10dSingleSplitD (id 39)
		// keeps each frame's single-frame D plane for the declared window (back=8), releases behind it,
		// and executes EXACTLY 1 D-extraction and EXACTLY 1 single-frame P10 split per new frame (0 neighbour re-splits!).
		TEST_METHOD(M3_KeptDPlane_ExactlyOneSplitPerNewFrame_100Frames)
		{
			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr int kGrid = 8;
			constexpr uint64_t kFrames = 100;
			constexpr uint8_t kBack = 8;

			struct StubTrust final : VpMotion::IFlowTrustMemo
			{
				std::vector<float> t;
				StubTrust() : t(static_cast<size_t>(kGrid) * kGrid, 1.0f) {}
				const float* CellTrust(float) const override { return t.data(); }
				const float* CellTrustBackward(float) const override { return t.data(); }
			};
			struct LocalEngine final : VpMotion::IVectorEngine
			{
				StubTrust trust;
				std::vector<int16_t> fwd, bwd;
				LocalEngine() : fwd(static_cast<size_t>(kGrid) * kGrid * 2u, 0), bwd(static_cast<size_t>(kGrid) * kGrid * 2u, 0) {}
				uint64_t LatestVerifiedFieldSeq() const override { return kFrames; }
				uint64_t FieldEra() const override { return 1; }
				bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return true; }
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				bool FlowOf(uint64_t seq, VpMotion::FlowView& out) const override
				{
					if (seq < 2u || seq > kFrames) return false;
					out = VpMotion::FlowView{};
					out.from = seq - 1u;
					out.to = seq;
					out.gridW = kGrid;
					out.gridH = kGrid;
					out.blockSize = 8.0;
					out.blockSizeY = 8.0;
					out.rawForward = fwd.data();
					out.rawBackward = bwd.data();
					out.rawUnitsPerEnginePx = 32.0;
					out.enginePxToSource = 1.0;
					out.enginePxToSourceY = 1.0;
					out.cellEnginePx = 8;
					out.engineW = kW;
					out.engineH = kH;
					out.trustMemo = &trust;
					return true;
				}
			} eng;

			pl_fmt_t r32Fmt{};
			r32Fmt.type = PL_FMT_FLOAT;
			r32Fmt.num_components = 1;
			r32Fmt.component_depth[0] = 32;
			pl_tex_t dTexDummy{};
			dTexDummy.params.w = kW;
			dTexDummy.params.h = kH;
			dTexDummy.params.format = &r32Fmt;
			dTexDummy.params.sampleable = true;

			VpSkeleton::SkeletonMemo memo;
			int hostTag = 0;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());

			uint64_t p10Splits = 0;
			uint64_t singleDFills = 0;

			// Frame-scoped kP10GrainSplit (matches production VariantOwner::MakeOwnerFill).
			VpSkeleton::OwnerFill p10Fill;
			p10Fill.view = true;
			p10Fill.frameScoped = true;
			p10Fill.requireRangeStamp = true;
			p10Fill.variantAxes = GrainSplit::Gpu::VariantOwner::ServedAxes();
			p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool {
				++p10Splits;
				auto f = std::make_shared<GrainSplit::Gpu::Frame>();
				f->split = &dTexDummy;
				f->blocks = &dTexDummy;
				f->w = kW;
				f->h = kH;
				f->bw = kW / 16;
				f->bh = kH / 16;
				f->B = 16;
				f->scale = 1.0;
				f->codeUnit = 1.0 / 1023.0;
				f->component = 0;
				f->seq = req.seq;
				f->version = GrainSplit::kUnitVersion;
				f->splitLaw = VpSkeleton::kSplitLawSingle;
				out.gpu.resource = f.get();
				out.gpu.keepAlive = f;
				out.gpu.width = static_cast<uint32_t>(kW);
				out.gpu.height = static_cast<uint32_t>(kH);
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
				GrainSplit::Gpu::kOwnerUnit, std::move(p10Fill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			// Kept kP10dSingleSplitD (Scope::Window, historyFrames = 8, frameScoped = false).
			VpSkeleton::OwnerFill dFill;
			dFill.view = true;
			dFill.frameScoped = false;
			dFill.keepFrames = kBack;
			dFill.historyFrames = kBack;
			dFill.requireRangeStamp = true;
			dFill.variantAxes = GrainSplit::Gpu::VariantOwner::SingleSplitDServedAxes();
			dFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) -> bool {
				const VpSkeleton::VariantKey singleKey = GrainSplit::Gpu::VariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), req.variant.range,
					VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::AcquireResult sRes = m.Acquire(VpSkeleton::kP10GrainSplit, req.seq, VpSkeleton::AcquireForm::Gpu, singleKey);
				if (!sRes.Ok())
					return false;
				++singleDFills;
				auto df = std::make_shared<GrainSplit::Gpu::SingleSplitDFrame>();
				df->dTex = &dTexDummy;
				df->w = kW;
				df->h = kH;
				df->active = { 0, 0, kW, kH };
				df->seq = req.seq;
				df->range = req.variant.range;
				df->splitLaw = VpSkeleton::kSplitLawSingle;
				out.scope = VpSkeleton::OwnerFillOutput::Scope::Window;
				out.gpu.resource = df.get();
				out.gpu.keepAlive = df;
				out.gpu.width = static_cast<uint32_t>(kW);
				out.gpu.height = static_cast<uint32_t>(kH);
				return true;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10dSingleSplitD, VpSkeleton::AcquireForm::Gpu,
				GrainSplit::Gpu::kOwnerUnit, std::move(dFill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			Vpv::GrainSeparationHost::Connection conn;
			const GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 0, false);
			auto pairOk = [](uint64_t, uint64_t) { return true; };

			for (uint64_t t = 1; t <= kFrames; ++t)
			{
				memo.OnSeal(t);
				// Current frame populates its own kept D plane ONCE.
				const VpSkeleton::VariantKey curDKey = GrainSplit::Gpu::SingleSplitDVariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), VpSkeleton::kRangeLimited);
				const VpSkeleton::AcquireResult curD = memo.Acquire(VpSkeleton::kP10dSingleSplitD, t, VpSkeleton::AcquireForm::Gpu, curDKey);
				Assert::IsTrue(curD.Ok());

				// Populate up to 8 back neighbours purely through PopulateNeighboursFromHost (ZERO P13 fallback!).
				std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs;
				GrainLevel::NeighbourMissCounts misses;
				double compMs = -1.0, splitMs = -1.0;
				conn.PopulateNeighboursFromHost(
					&hostTag, &memo, &eng, pairOk,
					t, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, false, 2.0, win,
					nbs, 10, &misses, &compMs, &splitMs);
				const size_t expectedNbs = static_cast<size_t>((std::min<uint64_t>)(t - 1u, static_cast<uint64_t>(kBack)));
				Assert::AreEqual(expectedNbs, nbs.size(), L"All back neighbours must be served from kept kP10dSingleSplitD");
				for (const auto& nb : nbs)
				{
					Assert::IsNotNull(nb.dTex, L"M3 fast path must populate nb.dTex");
					Assert::IsTrue(nb.dPin != nullptr, L"M3 fast path must hold nb.dPin keep-alive");
				}
				Assert::IsTrue(compMs >= 0.0 && splitMs >= 0.0, L"S7 timings must be non-negative");
			}

			Assert::AreEqual(kFrames, singleDFills,
				L"M3: 100-frame run must compute kP10dSingleSplitD EXACTLY 1 time per new frame (zero neighbour re-splits)");
			Assert::AreEqual(kFrames, p10Splits,
				L"M3: 100-frame run must execute EXACTLY 1 single-frame P10 split per new frame (zero neighbour re-splits)");

			// Verify release behind the window (frame 91 is 9 behind frame 100 -> released!).
			const VpSkeleton::VariantKey oldKey = GrainSplit::Gpu::SingleSplitDVariantFor(
				kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), VpSkeleton::kRangeLimited);
			const VpSkeleton::AcquireResult tooOld = memo.Acquire(VpSkeleton::kP10dSingleSplitD, kFrames - kBack - 1u, VpSkeleton::AcquireForm::Gpu, oldKey);
			Assert::IsFalse(tooOld.Ok(), L"M3: frames older than the declared back window must be released behind the window");

			memo.ReleaseGpuSpots();
		}

		// F34 M4, M5, M6, S3, S7 contracts + PrivateTextureScan safety check.
		TEST_METHOD(M4_M5_M6_S3_S7_ContractsAndThreadSafety)
		{
			// M4: Unified pixel accessor ViewGlslPixels returns multi pixels when latched Multi, single when Single.
			pl_tex_t dummy{};
			GrainSplit::Gpu::Frame singleFrame;
			singleFrame.split = &dummy;
			singleFrame.blocks = &dummy;
			singleFrame.storage = GrainSplit::Storage::Full;
			singleFrame.codeUnit = 1.0 / 1023.0;
			singleFrame.splitLaw = VpSkeleton::kSplitLawSingle;
			const std::string singleGlsl = GrainSplit::Gpu::ViewGlslPixels(singleFrame);
			Assert::IsTrue(singleGlsl.find("#define GS_HAS_MULTI_PIXELS 0") != std::string::npos);
			Assert::IsTrue(singleGlsl.find("gs_clean_d") != std::string::npos);

			GrainSplit::Gpu::Frame multiFrame = singleFrame;
			multiFrame.splitLaw = VpSkeleton::kSplitLawMulti;
			multiFrame.multiCleanD = &dummy;
			multiFrame.multiGrainD = &dummy;
			const std::string multiGlsl = GrainSplit::Gpu::ViewGlslPixels(multiFrame);
			Assert::IsTrue(multiGlsl.find("#define GS_HAS_MULTI_PIXELS 1") != std::string::npos);
			Assert::IsTrue(multiGlsl.find("gs_multi_clean_d") != std::string::npos);
			Assert::IsTrue(multiGlsl.find("gs_multi_grain_d") != std::string::npos);

			// M1/M2: DeclaredWindowNeed returns 8+4 standard, 10+0 low latency, 0+0 Off / Original.
			VpvRenderer::Fields s;
			s.grainSeparation = GrainLevel::GrainSeparationMode::Full;
			const GrainLevel::ResolvedWindow stdDecl = Vpv::GrainSeparationHost::Connection::DeclaredWindowNeed(s, false, 4, false);
			Assert::AreEqual(8, stdDecl.back);
			Assert::AreEqual(4, stdDecl.ahead);
			const GrainLevel::ResolvedWindow llDecl = Vpv::GrainSeparationHost::Connection::DeclaredWindowNeed(s, false, 4, true);
			Assert::AreEqual(10, llDecl.back);
			Assert::AreEqual(0, llDecl.ahead);
			const GrainLevel::ResolvedWindow origDecl = Vpv::GrainSeparationHost::Connection::DeclaredWindowNeed(s, true, 4, false);
			Assert::AreEqual(0, origDecl.back);
			Assert::AreEqual(0, origDecl.ahead);

			// S3: Ctrl+I NEVER says "full window" for any reduced-neighbour miss cause.
			for (GrainLevel::LookaheadReason r : {
				GrainLevel::LookaheadReason::VectorsMissing,
				GrainLevel::LookaheadReason::PictureNotKept,
				GrainLevel::LookaheadReason::Memory,
				GrainLevel::LookaheadReason::NeighboursFiltered })
			{
				const std::string line = GrainLevel::FormatCtrlIWindowLine(3, 2, r, 0.0);
				Assert::IsTrue(line.find("full window") == std::string::npos,
					L"S3: reduced-neighbour status must never claim 'full window'");
			}
			Assert::IsTrue(GrainLevel::FormatCtrlIWindowLine(3, 2, GrainLevel::LookaheadReason::VectorsMissing, 0.0).find("vectors missing") != std::string::npos);
			Assert::IsTrue(GrainLevel::FormatCtrlIWindowLine(3, 2, GrainLevel::LookaheadReason::PictureNotKept, 0.0).find("picture not kept") != std::string::npos);
			Assert::IsTrue(GrainLevel::FormatCtrlIWindowLine(3, 2, GrainLevel::LookaheadReason::Memory, 0.0).find("memory") != std::string::npos);

			// M6: Concurrent off-render-thread ForgetHistory / Release + render-thread flush never race/crash.
			Vpv::GrainSeparationHost::Connection conn;
			int hostTag = 0;
			std::atomic<bool> stop{ false };
			std::thread queueThread([&]() {
				for (int i = 0; i < 200; ++i)
				{
					conn.ForgetHistory(&hostTag);
					if (i % 50 == 0)
						conn.Release(&hostTag, nullptr);
				}
				stop.store(true, std::memory_order_release);
			});
			while (!stop.load(std::memory_order_acquire))
			{
				conn.FlushPendingComposedClearOnRenderThread();
			}
			queueThread.join();
			conn.FlushPendingComposedClearOnRenderThread();
		}

		// CRITICAL #2 (F34 Section A#7): Real end-to-end host-path + TD multi-pixel verification over 30 frames.
		// Wires REAL VectorEngineState (with real PruneBehindRender), REAL SkeletonMemo, REAL VariantOwner fills
		// (kP10GrainSplit Single + Multi, kP10dSingleSplitD kept D), REAL TemporalEstimator on D3D11/WARP, and
		// TD's ViewGlslPixels / BindViewPixels consumer.
		// Proves:
		//   1. 8 backward pairs survive VectorEngineState::PruneBehindRender and PopulateNeighboursFromHost reaches 8 back.
		//   2. Exactly 1 single-frame P10 split and 1 kept-D extraction run per new frame (30/30, zero neighbour re-splits).
		//   3. TD emits GS_HAS_MULTI_PIXELS 1 and binds gs_multi_clean_d / gs_multi_grain_d to the immutable copies.
		//   4. Omitting the host offer call fails kSplitLawMulti acquisition visibly and leaves TD on GS_HAS_MULTI_PIXELS 0.
		BEGIN_TEST_METHOD_ATTRIBUTE(A7_RealHostPath_VectorEngineState_SkeletonMemo_VariantOwner_TdMultiPixels_30Frames)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(A7_RealHostPath_VectorEngineState_SkeletonMemo_VariantOwner_TdMultiPixels_30Frames)
		{
			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr uint64_t kFrames = 30;
			constexpr int kBack = 8;
			constexpr double kCodeUnit10 = 64.0 / 65535.0;

			// 1. Strict RAII D3D11 / libplacebo device (reverse-order teardown).
			struct ScopedD3d11
			{
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				std::string name;
				~ScopedD3d11()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) pl_d3d11_destroy(&d3d11);
					if (log) pl_log_destroy(&log);
				}
				bool Create()
				{
					pl_log_params lp{};
					lp.log_level = PL_LOG_ERR;
					log = pl_log_create(PL_API_VER, &lp);
					if (!log) return false;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&name);
					d3d11 = pl_d3d11_create(log, &dp);
					if (!d3d11 || !d3d11->gpu) return false;
					gpu = d3d11->gpu;
					dispatch = pl_dispatch_create(log, gpu);
					return dispatch != nullptr;
				}
			} dev;
			Assert::IsTrue(dev.Create(), L"A#7: D3D11/WARP device creation failed");

			struct A7OwnerDevice final : VpSkeleton::IOwnerGpuDevice
			{
				pl_gpu gpu;
				pl_dispatch dispatch;
				VpLaneProducts::GpuTexBackend backend;
				std::vector<pl_tex> made;
				A7OwnerDevice(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d), backend(g, false) {}
				~A7OwnerDevice() override
				{
					for (pl_tex& t : made)
						if (t) pl_tex_destroy(gpu, &t);
				}
				void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(gpu)); }
				void* OwnerDispatch() const override { return static_cast<void*>(dispatch); }
				uint64_t OwnerMaxSharedMemory() const override { return gpu ? uint64_t(gpu->glsl.max_shmem_size) : 0u; }
				bool CreateOwnerTexture(const VpSkeleton::TexShape& shape, VpSkeleton::GpuMemoHandle& out, std::string& why) override
				{
					out = VpSkeleton::GpuMemoHandle();
					const pl_tex tex = backend.Create(shape);
					if (!tex)
					{
						why = backend.lastError;
						return false;
					}
					made.push_back(tex);
					out.resource = const_cast<void*>(static_cast<const void*>(tex));
					out.width = shape.w;
					out.height = shape.h;
					out.format = static_cast<uint32_t>(shape.fmt);
					out.bytes = VpSkeleton::ShapeBytes(shape);
					out.keepAlive = std::shared_ptr<void>(out.resource, [](void*) {});
					return true;
				}
			} ownerDev(dev.gpu, dev.dispatch);

			// 2. Seed synthetic R16 UNORM 10-bit luma texture via GpuTexBackend + staging blit
			// (product textures from GpuTexBackend are created with host_writable = false).
			VpSkeleton::TexShape lumaShape;
			lumaShape.w = kW;
			lumaShape.h = kH;
			lumaShape.fmt = VpSkeleton::TexFormat::R16;
			pl_tex srcLuma = ownerDev.backend.Create(lumaShape);
			Assert::IsNotNull(srcLuma, L"A#7: failed to allocate synthetic R16 source luma texture");
			ownerDev.made.push_back(srcLuma);
			std::vector<uint16_t> lumaData(static_cast<size_t>(kW) * kH);
			for (int y = 0; y < kH; ++y)
				for (int x = 0; x < kW; ++x)
					lumaData[static_cast<size_t>(y) * kW + x] = static_cast<uint16_t>((320u + ((x * 5u + y * 3u) % 64u)) << 6);
			pl_tex_params stp{};
			stp.w = kW;
			stp.h = kH;
			stp.format = srcLuma->params.format;
			stp.blit_src = true;
			stp.initial_data = lumaData.data();
			pl_tex staging = pl_tex_create(dev.gpu, &stp);
			Assert::IsNotNull(staging, L"A#7: failed to allocate staging texture for synthetic luma");
			Assert::IsTrue(srcLuma->params.blit_dst, L"A#7: synthetic R16 luma texture must support blit_dst");
			pl_tex_blit_params bp{};
			bp.src = staging;
			bp.dst = srcLuma;
			bp.src_rc = { 0, 0, 0, kW, kH, 1 };
			bp.dst_rc = { 0, 0, 0, kW, kH, 1 };
			bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_tex_blit(dev.gpu, &bp);
			pl_tex_destroy(dev.gpu, &staging);

			// 3. Real VectorEngineState configured for 8 back pairs + real PruneBehindRender.
			VpMotion::VectorEngineState vecState;
			vecState.SetDeclaredPairsKeptBehind(kBack);

			struct A7Trust final : VpMotion::IFlowTrustMemo
			{
				std::vector<float> t;
				A7Trust() : t(size_t(8) * 8, 1.0f) {}
				const float* CellTrust(float) const override { return t.data(); }
				const float* CellTrustBackward(float) const override { return t.data(); }
			};
			struct A7VecEngine final : VpMotion::IVectorEngine
			{
				VpMotion::VectorEngineState& st;
				A7Trust trust;
				uint64_t latest = 0;
				explicit A7VecEngine(VpMotion::VectorEngineState& s) : st(s) {}
				uint64_t LatestVerifiedFieldSeq() const override { return latest; }
				uint64_t FieldEra() const override { return 1; }
				bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return true; }
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				bool FlowOf(uint64_t seq, VpMotion::FlowView& out) const override
				{
					if (seq < 2u || seq > latest) return false;
					const MotionAhead::FlowPtr fp = st.FindCurrent(seq - 1u, seq);
					if (!fp || fp->forward.empty() || fp->backward.empty()) return false;
					out = VpMotion::FlowView{};
					out.from = seq - 1u;
					out.to = seq;
					out.gridW = fp->gridW;
					out.gridH = fp->gridH;
					out.blockSize = 8.0;
					out.blockSizeY = 8.0;
					out.rawForward = fp->forward.data();
					out.rawBackward = fp->backward.data();
					out.rawUnitsPerEnginePx = 32.0;
					out.enginePxToSource = 1.0;
					out.enginePxToSourceY = 1.0;
					out.cellEnginePx = 8;
					out.engineW = kW;
					out.engineH = kH;
					out.trustMemo = &trust;
					return true;
				}
			} eng(vecState);

			// 4. Real SkeletonMemo + REAL P13 SourcePlanes + REAL VariantOwner (kP10GrainSplit & kP10dSingleSplitD).
			VpSkeleton::SkeletonMemo memo;
			int hostTag = 0;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(256) << 20);
			memo.SetGpuDevice(&ownerDev);

			struct ScopedSourcePlanesGuard
			{
				const void* host;
				~ScopedSourcePlanesGuard() { if (host) Vpv::Capture::SourcePlanes::Forget(host); }
			} spGuard{ &hostTag };
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			GrainSplit::Gpu::VariantOwner owner;
			Assert::IsTrue(owner.Register(memo, kW, kH) == VpSkeleton::SkeletonMemo::Registration::Registered);
			Assert::IsTrue(owner.RegisterSingleSplitD(memo, kW, kH, static_cast<uint8_t>(kBack)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			// 5. Real TemporalEstimator wired via MultiFrameSplitLookupHook (saved & restored via RAII).
			struct ScopedEstimator
			{
				pl_gpu g;
				GrainSplit::LevelGpu::TemporalEstimator est;
				explicit ScopedEstimator(pl_gpu gpu) : g(gpu) {}
				~ScopedEstimator() { est.Release(g); }
			} estGuard(dev.gpu);

			static GrainSplit::Gpu::MultiFrameSplitView s_offeredView;
			static const void* s_expectedHost = nullptr;
			static uint64_t s_offeredSeq = 0;
			struct ScopedLookupHookGuard
			{
				GrainSplit::Gpu::MultiFrameSplitLookupFn prev;
				explicit ScopedLookupHookGuard(GrainSplit::Gpu::MultiFrameSplitLookupFn fn)
					: prev(GrainSplit::Gpu::MultiFrameSplitLookupHook().exchange(fn, std::memory_order_acq_rel)) {}
				~ScopedLookupHookGuard()
				{
					GrainSplit::Gpu::MultiFrameSplitLookupHook().store(prev, std::memory_order_release);
					s_offeredView = GrainSplit::Gpu::MultiFrameSplitView{};
					s_expectedHost = nullptr;
					s_offeredSeq = 0;
				}
			} lookupGuard([](const void* h, uint64_t seq) -> GrainSplit::Gpu::MultiFrameSplitView {
				if (h == s_expectedHost && seq == s_offeredSeq && s_offeredView.valid)
					return s_offeredView;
				return GrainSplit::Gpu::MultiFrameSplitView{};
			});
			s_expectedHost = &hostTag;

			// Register kP10gGrainLevel owner fill backed by real TemporalEstimator::Compute (uses host offer).
			bool hostOfferEnabled = true;
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> pendingNbs;
			VpSkeleton::OwnerFill p10gFill;
			p10gFill.view = true;
			p10gFill.frameScoped = true;
			p10gFill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) -> bool {
				if (!hostOfferEnabled)
				{
					out.declineReason = "host_offer_omitted";
					return false;
				}
				const VpSkeleton::VariantKey sk = GrainSplit::Gpu::VariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0),
					VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::AcquireResult sRes = m.Acquire(VpSkeleton::kP10GrainSplit, req.seq, VpSkeleton::AcquireForm::Gpu, sk);
				if (!sRes.Ok() || !sRes.gpu.resource) return false;
				const auto* sFrame = static_cast<const GrainSplit::Gpu::Frame*>(sRes.gpu.resource);

				GrainSplit::LevelGpu::TemporalInput tin;
				tin.curSplit = sFrame;
				tin.curLuma = srcLuma;
				tin.curLumaComponent = 0;
				tin.curLumaCodeUnit = kCodeUnit10;
				tin.sourceHz = 24.0;
				tin.activeTier = GrainLevel::ActiveGrainTier::Full;
				tin.wantPixelOutputs = true;
				tin.hasSettledWindow = true;
				tin.settledWindow = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 0, false);
				tin.neighbours = pendingNbs.empty() ? nullptr : pendingNbs.data();
				tin.neighbourCount = pendingNbs.size();
				tin.params.split = GrainSplit::DefaultParams();
				tin.params.split.sourceBits = 10;

				GrainSplit::LevelGpu::TemporalResult tr;
				if (!estGuard.est.Compute(dev.gpu, dev.dispatch, tin, tr) || !tr.ok || !tr.cleanD || !tr.grainD)
					return false;

				s_offeredSeq = req.seq;
				s_offeredView.cleanD = tr.cleanD;
				s_offeredView.grainD = tr.grainD;
				s_offeredView.keff = tr.keff;
				s_offeredView.w = kW;
				s_offeredView.h = kH;
				s_offeredView.valid = true;

				out.gpu.resource = const_cast<void*>(static_cast<const void*>(tr.p10g));
				out.gpu.width = static_cast<uint32_t>(sFrame->bw);
				out.gpu.height = static_cast<uint32_t>(sFrame->bh);
				out.gpu.keepAlive = std::shared_ptr<void>(out.gpu.resource, [](void*) {});
				return true;
			};
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP10gGrainLevel, VpSkeleton::AcquireForm::Gpu,
					GrainSplit::Gpu::kOwnerUnit, std::move(p10gFill))
				== VpSkeleton::SkeletonMemo::Registration::Registered);

			Vpv::GrainSeparationHost::Connection conn;
			const GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 0, false);
			auto pairOk = [](uint64_t, uint64_t) { return true; };

			int maxBackReached = 0;
			int multiTdReadOk = 0;
			for (uint64_t t = 1; t <= kFrames; ++t)
			{
				// Offer P13 source plane for frame t.
				Vpv::Capture::SourcePlaneSet sp;
				sp.seq = t;
				sp.planes = 1;
				sp.tex[0] = srcLuma;
				sp.components[0] = 1;
				sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
				sp.repr.bits.sample_depth = 16;
				sp.repr.bits.color_depth = 10;
				sp.repr.bits.bit_shift = 6;
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, sp));

				// Populate real VectorEngineState pair (t-1, t) and prune behind render(t).
				if (t >= 2u)
				{
					auto flow = std::make_shared<MotionAhead::Flow>();
					flow->halfW = kW;
					flow->halfH = kH;
					flow->gridW = 8;
					flow->gridH = 8;
					flow->forward.assign(size_t(8) * 8 * 2u, int16_t(0));
					flow->backward.assign(size_t(8) * 8 * 2u, int16_t(0));
					Assert::IsTrue(vecState.p2Slot->Publish(t - 1u, t, 0, std::move(flow)));
				}
				eng.latest = t;
				vecState.PruneBehindRender(t);

				memo.OnSeal(t);
				s_offeredView.valid = false;

				// Populate backward neighbours through the REAL host path (uses kept kP10dSingleSplitD id 39).
				pendingNbs.clear();
				conn.PopulateNeighboursFromHost(
					&hostTag, &memo, &eng, pairOk,
					t, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, false, 2.0, win, pendingNbs, 10);
				if (static_cast<int>(pendingNbs.size()) > maxBackReached)
					maxBackReached = static_cast<int>(pendingNbs.size());

				// Populate kept D plane for frame t (triggers 1 single-frame P10 split + 1 D extraction).
				const VpSkeleton::VariantKey curDKey = GrainSplit::Gpu::SingleSplitDVariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), VpSkeleton::kRangeLimited);
				Assert::IsTrue(memo.Acquire(VpSkeleton::kP10dSingleSplitD, t, VpSkeleton::AcquireForm::Gpu, curDKey).Ok());

				// Acquire kSplitLawMulti via REAL VariantOwner::Fill (produces immutable multiCleanD/multiGrainD copies).
				const VpSkeleton::VariantKey multiKey = GrainSplit::Gpu::VariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0),
					VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawMulti);
				const VpSkeleton::AcquireResult multiRes = memo.Acquire(
					VpSkeleton::kP10GrainSplit, t, VpSkeleton::AcquireForm::Gpu, multiKey);
				Assert::IsTrue(multiRes.Ok() && multiRes.gpu.resource != nullptr,
					L"A#7: real VariantOwner::Fill(kSplitLawMulti) must succeed with host offer");

				// Verify TD consumer reads multi pixels (GS_HAS_MULTI_PIXELS == 1 and binds multiCleanD/multiGrainD).
				const auto* mf = static_cast<const GrainSplit::Gpu::Frame*>(multiRes.gpu.resource);
				Assert::IsTrue(mf->HasMultiFrameSplit(), L"A#7: published multi frame must have multiCleanD & multiGrainD");
				const std::string tdGlsl = GrainSplit::Gpu::ViewGlslPixels(*mf);
				Assert::IsTrue(tdGlsl.find("#define GS_HAS_MULTI_PIXELS 1") != std::string::npos,
					L"A#7: TD consumer ViewGlslPixels must emit GS_HAS_MULTI_PIXELS 1");
				std::vector<pl_shader_desc> descs;
				GrainSplit::Gpu::BindViewPixels(*mf, descs);
				bool boundClean = false, boundGrain = false;
				for (const pl_shader_desc& d : descs)
				{
					if (d.desc.name && std::strcmp(d.desc.name, "gs_multi_clean_d") == 0 && d.binding.object == mf->multiCleanD)
						boundClean = true;
					if (d.desc.name && std::strcmp(d.desc.name, "gs_multi_grain_d") == 0 && d.binding.object == mf->multiGrainD)
						boundGrain = true;
				}
				Assert::IsTrue(boundClean && boundGrain,
					L"A#7: TD consumer BindViewPixels must bind gs_multi_clean_d and gs_multi_grain_d");
				++multiTdReadOk;
			}

			Assert::AreEqual(kBack, maxBackReached, L"A#7: 8 backward neighbours must be reached after PruneBehindRender");
			Assert::AreEqual(static_cast<int>(kFrames), multiTdReadOk, L"A#7: TD must read multi pixels on all 30 frames");
			Assert::AreEqual(kFrames, owner.Computes(), L"A#7: exactly 1 single-frame P10 split per new frame (30 total)");
			Assert::AreEqual(kFrames, owner.SingleSplitDComputes(), L"A#7: exactly 1 kept D-plane extraction per new frame (30 total)");

			// Negative control: omitting the host offer call MUST fail kSplitLawMulti acquisition visibly
			// and leave TD reading single-frame pixels (GS_HAS_MULTI_PIXELS 0, no multi bindings).
			{
				const uint64_t tNeg = kFrames + 1u;
				Vpv::Capture::SourcePlaneSet sp;
				sp.seq = tNeg;
				sp.planes = 1;
				sp.tex[0] = srcLuma;
				sp.components[0] = 1;
				sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
				sp.repr.bits.sample_depth = 16;
				sp.repr.bits.color_depth = 10;
				sp.repr.bits.bit_shift = 6;
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, sp));
				memo.OnSeal(tNeg);

				hostOfferEnabled = false;
				s_offeredView.valid = false;
				const VpSkeleton::VariantKey multiKey = GrainSplit::Gpu::VariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0),
					VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawMulti);
				const VpSkeleton::AcquireResult negMulti = memo.Acquire(
					VpSkeleton::kP10GrainSplit, tNeg, VpSkeleton::AcquireForm::Gpu, multiKey);
				Assert::IsFalse(negMulti.Ok(), L"A#7 negative control: omitting host offer must fail kSplitLawMulti acquire");

				const VpSkeleton::VariantKey singleKey = GrainSplit::Gpu::VariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0),
					VpSkeleton::kRangeLimited, VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
				const VpSkeleton::AcquireResult negSingle = memo.Acquire(
					VpSkeleton::kP10GrainSplit, tNeg, VpSkeleton::AcquireForm::Gpu, singleKey);
				Assert::IsTrue(negSingle.Ok() && negSingle.gpu.resource != nullptr);
				const auto* sf = static_cast<const GrainSplit::Gpu::Frame*>(negSingle.gpu.resource);
				Assert::IsFalse(sf->HasMultiFrameSplit());
				const std::string tdGlsl = GrainSplit::Gpu::ViewGlslPixels(*sf);
				Assert::IsTrue(tdGlsl.find("#define GS_HAS_MULTI_PIXELS 0") != std::string::npos,
					L"A#7 negative control: without host offer, TD must stay on GS_HAS_MULTI_PIXELS 0");
				std::vector<pl_shader_desc> descs;
				GrainSplit::Gpu::BindViewPixels(*sf, descs);
				for (const pl_shader_desc& d : descs)
				{
					Assert::IsFalse(d.desc.name && std::strcmp(d.desc.name, "gs_multi_clean_d") == 0);
					Assert::IsFalse(d.desc.name && std::strcmp(d.desc.name, "gs_multi_grain_d") == 0);
				}
			}

			memo.ReleaseGpuSpots();
		}

		// Must-Fix #2: Ahead frames with a letterbox crop must split EXACTLY ONCE per frame (never twice!),
		// kept in Compact form (8 B/px) until their own render and released immediately on the seal after render.
		BEGIN_TEST_METHOD_ATTRIBUTE(M2_AheadFourFramesWithCrop_SplitsExactlyOncePerFrame_CompactUntilRender)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M2_AheadFourFramesWithCrop_SplitsExactlyOncePerFrame_CompactUntilRender)
		{
			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr int kAhead = 4;
			constexpr uint64_t kRenderFrames = 40;
			constexpr uint64_t kTotalFrames = kRenderFrames + kAhead;
			const GrainSplit::Gpu::ActiveRect kCrop{ 0, 8, kW, kH - 8 };

			struct ScopedD3d11
			{
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				std::string name;
				~ScopedD3d11()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) pl_d3d11_destroy(&d3d11);
					if (log) pl_log_destroy(&log);
				}
				bool Create()
				{
					pl_log_params lp{};
					lp.log_level = PL_LOG_ERR;
					log = pl_log_create(PL_API_VER, &lp);
					if (!log) return false;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&name);
					d3d11 = pl_d3d11_create(log, &dp);
					if (!d3d11 || !d3d11->gpu) return false;
					gpu = d3d11->gpu;
					dispatch = pl_dispatch_create(log, gpu);
					return dispatch != nullptr;
				}
			} dev;
			Assert::IsTrue(dev.Create(), L"M2: D3D11/WARP device creation failed");

			struct M2OwnerDevice final : VpSkeleton::IOwnerGpuDevice
			{
				pl_gpu gpu;
				pl_dispatch dispatch;
				VpLaneProducts::GpuTexBackend backend;
				std::vector<pl_tex> made;
				M2OwnerDevice(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d), backend(g, false) {}
				~M2OwnerDevice() override
				{
					for (pl_tex& t : made)
						if (t) pl_tex_destroy(gpu, &t);
				}
				void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(gpu)); }
				void* OwnerDispatch() const override { return static_cast<void*>(dispatch); }
				uint64_t OwnerMaxSharedMemory() const override { return gpu ? uint64_t(gpu->glsl.max_shmem_size) : 0u; }
				bool CreateOwnerTexture(const VpSkeleton::TexShape& shape, VpSkeleton::GpuMemoHandle& out, std::string& why) override
				{
					out = VpSkeleton::GpuMemoHandle();
					const pl_tex tex = backend.Create(shape);
					if (!tex) { why = backend.lastError; return false; }
					made.push_back(tex);
					out.resource = const_cast<void*>(static_cast<const void*>(tex));
					out.width = shape.w;
					out.height = shape.h;
					out.format = static_cast<uint32_t>(shape.fmt);
					out.bytes = VpSkeleton::ShapeBytes(shape);
					out.keepAlive = std::shared_ptr<void>(out.resource, [](void*) {});
					return true;
				}
			} ownerDev(dev.gpu, dev.dispatch);

			VpSkeleton::TexShape lumaShape;
			lumaShape.w = kW;
			lumaShape.h = kH;
			lumaShape.fmt = VpSkeleton::TexFormat::R16;
			pl_tex srcLuma = ownerDev.backend.Create(lumaShape);
			Assert::IsNotNull(srcLuma);
			ownerDev.made.push_back(srcLuma);

			VpSkeleton::SkeletonMemo memo;
			int hostTag = 0;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(256) << 20);
			memo.SetGpuDevice(&ownerDev);
			memo.SetKeepFrames(8u); // verify AheadUntilRender releases right after render, NOT kept 8 frames behind!

			// REAL P13 SourcePlanes owner serving cropped 10-bit limited-range luma for frames 1..kTotalFrames.
			struct ScopedSourcePlanesGuard
			{
				const void* host;
				~ScopedSourcePlanesGuard() { if (host) Vpv::Capture::SourcePlanes::Forget(host); }
			} spGuard{ &hostTag };
			Assert::IsTrue(
				memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, Vpv::Capture::SourcePlanes::MakeOwnerFill())
				== VpSkeleton::SkeletonMemo::Registration::Registered);
			auto offerFramePlanes = [&](uint64_t seq) {
				Vpv::Capture::SourcePlaneSet sp;
				sp.seq = seq;
				sp.planes = 1;
				sp.tex[0] = srcLuma;
				sp.components[0] = 1;
				sp.repr.sys = PL_COLOR_SYSTEM_BT_709;
				sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
				sp.repr.bits.sample_depth = 16;
				sp.repr.bits.color_depth = 10;
				sp.repr.bits.bit_shift = 6;
				sp.crop = { static_cast<float>(kCrop.x0), static_cast<float>(kCrop.y0),
					static_cast<float>(kCrop.x1), static_cast<float>(kCrop.y1) };
				sp.hasCropRecord = true;
				return Vpv::Capture::SourcePlanes::Offer(&hostTag, sp);
			};

			GrainSplit::Gpu::VariantOwner owner;
			Assert::IsTrue(owner.Register(memo, kW, kH) == VpSkeleton::SkeletonMemo::Registration::Registered);
			Assert::IsTrue(owner.RegisterSingleSplitD(memo, kW, kH, 8u) == VpSkeleton::SkeletonMemo::Registration::Registered);

			const VpSkeleton::VariantKey singleKey = GrainSplit::Gpu::VariantFor(
				kW, kH, 1.0, 10, kCrop, uint8_t(0), VpSkeleton::kRangeLimited,
				VpSkeleton::kPlaneFormDefault, VpSkeleton::kSplitLawSingle);
			const VpSkeleton::VariantKey dKey = GrainSplit::Gpu::SingleSplitDVariantFor(
				kW, kH, 1.0, 10, kCrop, uint8_t(0), VpSkeleton::kRangeLimited);

			for (uint64_t t = 1; t <= kRenderFrames; ++t)
			{
				memo.OnSeal(t);
				// AheadUntilRender guarantee: frame t-1's ahead split MUST be released immediately after its own render!
				if (t >= 3u)
				{
					const VpSkeleton::AcquireResult prevSplit = memo.TryReadPublishedGpu(
						VpSkeleton::kP10GrainSplit, t - 1u, singleKey);
					Assert::IsFalse(prevSplit.Ok(),
						L"M2: ahead Compact P10 split must be released immediately after its own render seal");
				}
				// Reset SourcePlanes per render frame (matching SourcePlanesModule::OnFrame(Begin)) so the
				// offer table never exceeds SourcePlanes::kMaxOffers == 4 across the 1 current + 4 ahead frames.
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				// Prepare current frame's own D if not already made ahead (only t == 1).
				Assert::IsTrue(offerFramePlanes(t), L"M2: current frame P13 offer must succeed");
				Assert::IsTrue(memo.Acquire(VpSkeleton::kP10dSingleSplitD, t, VpSkeleton::AcquireForm::Gpu, dKey).Ok());
				// Start a fresh offer window for the 4 ahead frames t+1..t+4 (4 == SourcePlanes::kMaxOffers).
				Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
				// Prepare 4 ahead frames t+1..t+4 (triggers Compact AheadUntilRender P10 split once per frame).
				for (int a = 1; a <= kAhead; ++a)
				{
					const uint64_t aSeq = t + static_cast<uint64_t>(a);
					if (aSeq <= kTotalFrames)
					{
						Assert::IsTrue(offerFramePlanes(aSeq), L"M2: ahead frame P13 offer must succeed within kMaxOffers");
						Assert::IsTrue(memo.Acquire(VpSkeleton::kP10dSingleSplitD, aSeq, VpSkeleton::AcquireForm::Gpu, dKey).Ok());
					}
				}
				// Frame t's own render reads kP10GrainSplit: MUST hit cached Compact split (0 re-split) for t >= 2!
				const VpSkeleton::AcquireResult curSplit = memo.Acquire(
					VpSkeleton::kP10GrainSplit, t, VpSkeleton::AcquireForm::Gpu, singleKey);
				Assert::IsTrue(curSplit.Ok() && curSplit.gpu.resource != nullptr);
				if (t >= 2u)
				{
					Assert::IsTrue(curSplit.status == VpSkeleton::AcquireStatus::Reused,
						L"M2: cropped ahead frame must be REUSED at its own render, never split twice");
					const auto* gs = static_cast<const GrainSplit::Gpu::Frame*>(curSplit.gpu.resource);
					Assert::IsTrue(gs->storage == GrainSplit::Storage::Compact && gs->splitB != nullptr,
						L"M2: ahead P10 split must be stored in Compact form (splitA + splitB)");
				}
			}

			Assert::AreEqual(kTotalFrames, owner.Computes(),
				L"M2: 40 render frames + 4 ahead with crop must execute EXACTLY 1 P10 split per frame (44 total)");
			Assert::AreEqual(kTotalFrames, owner.SingleSplitDComputes(),
				L"M2: 40 render frames + 4 ahead with crop must execute EXACTLY 1 kept-D extract per frame (44 total)");
			memo.ReleaseGpuSpots();
		}

		// Must-Fix #10 (S2): When kP10dSingleSplitD is not registered, PopulateNeighboursFromHost MUST refuse
		// visibly instead of falling back to re-splitting up to 12 neighbours again each frame.
		TEST_METHOD(M10_UnregisteredKeptDOwner_RefusesVisiblyWithoutResplitting)
		{
			constexpr int kW = 64;
			constexpr int kH = 64;
			VpMotion::VectorEngineState vecState;
			vecState.SetDeclaredPairsKeptBehind(8);
			struct M10Trust final : VpMotion::IFlowTrustMemo
			{
				std::vector<float> t;
				M10Trust() : t(size_t(8) * 8, 1.0f) {}
				const float* CellTrust(float) const override { return t.data(); }
				const float* CellTrustBackward(float) const override { return t.data(); }
			};
			struct M10Eng final : VpMotion::IVectorEngine
			{
				VpMotion::VectorEngineState& st;
				M10Trust trust;
				uint64_t latest = 0;
				explicit M10Eng(VpMotion::VectorEngineState& s) : st(s) {}
				uint64_t LatestVerifiedFieldSeq() const override { return latest; }
				uint64_t FieldEra() const override { return 1; }
				bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
				float FieldScale() const override { return 1.0f; }
				bool GlobalFromEngine() const override { return false; }
				bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
				bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
				bool FlowIsCpuResident() const override { return true; }
				void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
				bool FlowOf(uint64_t seq, VpMotion::FlowView& out) const override
				{
					if (seq < 2u || seq > latest) return false;
					const MotionAhead::FlowPtr fp = st.FindCurrent(seq - 1u, seq);
					if (!fp) return false;
					out = VpMotion::FlowView{};
					out.from = seq - 1u; out.to = seq;
					out.gridW = fp->gridW; out.gridH = fp->gridH;
					out.blockSize = 8.0; out.blockSizeY = 8.0;
					out.rawForward = fp->forward.data(); out.rawBackward = fp->backward.data();
					out.rawUnitsPerEnginePx = 32.0; out.enginePxToSource = 1.0; out.enginePxToSourceY = 1.0;
					out.cellEnginePx = 8; out.engineW = kW; out.engineH = kH; out.trustMemo = &trust;
					return true;
				}
			} eng(vecState);

			for (uint64_t t = 2; t <= 9; ++t)
			{
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = kW; flow->halfH = kH; flow->gridW = 8; flow->gridH = 8;
				flow->forward.assign(size_t(8) * 8 * 2u, int16_t(0));
				flow->backward.assign(size_t(8) * 8 * 2u, int16_t(0));
				Assert::IsTrue(vecState.p2Slot->Publish(t - 1u, t, 0, std::move(flow)));
			}
			eng.latest = 9;

			VpSkeleton::SkeletonMemo memo;
			int hostTag = 0;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			uint64_t p10Splits = 0;
			VpSkeleton::OwnerFill p10Fill;
			p10Fill.view = true;
			p10Fill.frameScoped = true;
			p10Fill.fill = [&](const VpSkeleton::OwnerFillRequest&, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput&) -> bool {
				++p10Splits;
				return false;
			};
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
				GrainSplit::Gpu::kOwnerUnit, std::move(p10Fill)) == VpSkeleton::SkeletonMemo::Registration::Registered);

			Vpv::GrainSeparationHost::Connection conn;
			VpvRenderer::Fields fields;
			fields.grainSeparation = GrainLevel::GrainSeparationMode::Full;
			conn.OnSettingsApplied(&hostTag, fields, false, 4, false, nullptr);

			const GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, 0, false);
			std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs;
			GrainLevel::NeighbourMissCounts misses;
			conn.PopulateNeighboursFromHost(
				&hostTag, &memo, &eng, [](uint64_t, uint64_t) { return true; },
				9, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, false, 2.0, win, nbs, 10, &misses);

			Assert::IsTrue(nbs.empty(), L"M10: must refuse old fallback path when kP10dSingleSplitD is unregistered");
			Assert::AreEqual(uint64_t(0), p10Splits, L"M10: zero P10 neighbour re-splits allowed");
			Assert::AreEqual(win.back + win.ahead, misses.pictureNotKept, L"M10: refusal must count missing neighbours");

			bool sawEngaged = false;
			std::string engagedReason;
			conn.SyncStatusAndFallbacks(&hostTag, [&](const FallbackCatalog::Decision& d) {
				if (d.id == "grain_separation_d_owner" && d.engaged)
				{
					sawEngaged = true;
					engagedReason = d.reason;
				}
			});
			Assert::IsTrue(sawEngaged && !engagedReason.empty(),
				L"M10: refusal must engage visible grain_separation_d_owner fallback reason on screen");
			Assert::IsTrue(conn.StatusShown().find("refusing neighbour re-split") != std::string::npos,
				L"M10: StatusShown must expose the refusal reason");
		}

		// Must-Fix #4 (F34 A7): Real host-path test driving VpvHostAccess::OnEntrance through the renderer DLL
		// with 12 frames (8+4 window, queueAhead = 4). Fails immediately if LvrHostRenderEntrance.cpp:1488
		// (s.OfferGrainSeparationFrame) is removed.
		TEST_METHOD(A7_RealHostOnEntrance_8Plus4_OffersThroughHostEntrance)
		{
			struct GrainOnEntranceTestOut
			{
				uint32_t onEntranceCalls;
				int32_t hasOffer;
				uint64_t offerSeq;
				uint32_t pendingOfferCount;
				int32_t settledBack;
				int32_t settledAhead;
				double lastOfferRateHz;
				int32_t memoValid;
				uint32_t populatedNeighbours;
				uint32_t populatedBack;
				uint32_t populatedAhead;
				char diag[256];
			};
			using Fn = int(__cdecl*)(void* outVoid, size_t outSize);

			static int s_moduleAnchor = 0;
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&s_moduleAnchor), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(true)) + L"\\" + OptionalRendererLayout::PluginFileName(true));
			HMODULE dll = LoadLibraryExW(pluginPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(dll, (L"Build the Release renderer DLLs before this test: " + pluginPath).c_str());
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } guard{ dll };

			const Fn fn = reinterpret_cast<Fn>(GetProcAddress(dll, "VideoProcessorLibplaceboGrainOnEntranceForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fn),
				L"A7: renderer DLL must export VideoProcessorLibplaceboGrainOnEntranceForTest");

			GrainOnEntranceTestOut out{};
			const int rc = fn(&out, sizeof(out));
			Assert::AreEqual(1, rc, L"A7: OnEntrance 12-frame host drive must succeed");
			Assert::AreEqual(uint32_t(12), out.onEntranceCalls, L"A7: all 12 frames must drive OnEntrance");
			Assert::AreEqual(int32_t(1), out.hasOffer,
				L"A7: OnEntrance must call OfferGrainSeparationFrame (fails if LvrHostRenderEntrance.cpp:1497 is removed)");
			Assert::AreEqual(uint64_t(12), out.offerSeq, L"A7: last offered seq must be 12");
			Assert::AreEqual(uint32_t(4), out.pendingOfferCount, L"A7: pending offers ring must hold latest 4 frames");
			Assert::AreEqual(int32_t(8), out.settledBack, L"A7: 8+4 host entrance must settle 8 back");
			Assert::AreEqual(int32_t(4), out.settledAhead, L"A7: 8+4 host entrance must settle 4 ahead");
			Assert::IsTrue(std::fabs(out.lastOfferRateHz - 24.0) < 1e-6, L"A7: offered source rate must be 24 Hz");
			Assert::AreEqual(int32_t(1), out.memoValid, L"Closing R2 follow-up: host SkeletonMemo must be valid");
			const std::wstring diagW(out.diag, out.diag + std::strlen(out.diag));
			Assert::AreEqual(uint32_t(12), out.populatedNeighbours,
				(L"Closing R2 follow-up: host OfferGrainSeparationFrame must call PopulateNeighboursFromHost (8 back + 4 ahead); fails if LvrHostSubsystemBridges.cpp:807 is removed; diag=" + diagW).c_str());
			Assert::AreEqual(uint32_t(8), out.populatedBack, L"Closing R2 follow-up: host PopulateNeighboursFromHost must populate 8 back neighbours");
			Assert::AreEqual(uint32_t(4), out.populatedAhead, L"Closing R2 follow-up: host PopulateNeighboursFromHost must populate 4 ahead neighbours");
		}

		// Must-Fix #1 (AUDIT-3-8-CLOSE-A block 1): A single transient refusal of an ahead frame's split
		// (over-budget OR P13 "early upload not attached yet") MUST be retryable (never permanently latched),
		// MUST NOT cause a ~9-frame hole in back neighbours, MUST pass "memory" for over-budget refusals,
		// and the refused frame MUST still get its split when it reaches its own render.
		BEGIN_TEST_METHOD_ATTRIBUTE(M1_AheadSplitTransientRefusal_RetryableNoBackHoleAndMemoryCause)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M1_AheadSplitTransientRefusal_RetryableNoBackHoleAndMemoryCause)
		{
			constexpr int kW = 64;
			constexpr int kH = 64;
			constexpr int kBack = 8;
			constexpr int kAhead = 4;

			struct ScopedD3d11
			{
				pl_log log = nullptr;
				pl_d3d11 d3d11 = nullptr;
				pl_gpu gpu = nullptr;
				pl_dispatch dispatch = nullptr;
				std::string name;
				~ScopedD3d11()
				{
					if (dispatch) pl_dispatch_destroy(&dispatch);
					if (d3d11) pl_d3d11_destroy(&d3d11);
					if (log) pl_log_destroy(&log);
				}
				bool Create()
				{
					pl_log_params lp{};
					lp.log_level = PL_LOG_ERR;
					log = pl_log_create(PL_API_VER, &lp);
					if (!log) return false;
					const pl_d3d11_params dp = ExtendedRangeGpuProbe::TestDeviceParams(&name);
					d3d11 = pl_d3d11_create(log, &dp);
					if (!d3d11 || !d3d11->gpu) return false;
					gpu = d3d11->gpu;
					dispatch = pl_dispatch_create(log, gpu);
					return dispatch != nullptr;
				}
			} dev;
			Assert::IsTrue(dev.Create(), L"M1: D3D11/WARP device creation failed");

			struct LocalOwnerDevice final : VpSkeleton::IOwnerGpuDevice
			{
				pl_gpu gpu;
				pl_dispatch dispatch;
				VpLaneProducts::GpuTexBackend backend;
				std::vector<pl_tex> made;
				LocalOwnerDevice(pl_gpu g, pl_dispatch d) : gpu(g), dispatch(d), backend(g, false) {}
				~LocalOwnerDevice() override
				{
					for (pl_tex& t : made)
						if (t) pl_tex_destroy(gpu, &t);
				}
				void* OwnerGpu() const override { return const_cast<void*>(static_cast<const void*>(gpu)); }
				void* OwnerDispatch() const override { return static_cast<void*>(dispatch); }
				uint64_t OwnerMaxSharedMemory() const override { return gpu ? uint64_t(gpu->glsl.max_shmem_size) : 0u; }
				bool CreateOwnerTexture(const VpSkeleton::TexShape& shape, VpSkeleton::GpuMemoHandle& out, std::string& why) override
				{
					out = VpSkeleton::GpuMemoHandle();
					const pl_tex tex = backend.Create(shape);
					if (!tex) { why = backend.lastError; return false; }
					made.push_back(tex);
					out.resource = const_cast<void*>(static_cast<const void*>(tex));
					out.width = shape.w;
					out.height = shape.h;
					out.format = static_cast<uint32_t>(shape.fmt);
					out.bytes = VpSkeleton::ShapeBytes(shape);
					out.keepAlive = std::shared_ptr<void>(out.resource, [](void*) {});
					return true;
				}
			} ownerDev(dev.gpu, dev.dispatch);

			VpSkeleton::TexShape lumaShape;
			lumaShape.w = kW;
			lumaShape.h = kH;
			lumaShape.fmt = VpSkeleton::TexFormat::R16;
			pl_tex srcLuma = ownerDev.backend.Create(lumaShape);
			Assert::IsNotNull(srcLuma);
			ownerDev.made.push_back(srcLuma);
			std::vector<uint16_t> lumaData(static_cast<size_t>(kW) * kH, uint16_t(512u << 6));
			pl_tex_params stp{};
			stp.w = kW; stp.h = kH; stp.format = srcLuma->params.format; stp.blit_src = true; stp.initial_data = lumaData.data();
			pl_tex staging = pl_tex_create(dev.gpu, &stp);
			Assert::IsNotNull(staging);
			pl_tex_blit_params bp{};
			bp.src = staging; bp.dst = srcLuma;
			bp.src_rc = { 0, 0, 0, kW, kH, 1 }; bp.dst_rc = { 0, 0, 0, kW, kH, 1 };
			bp.sample_mode = PL_TEX_SAMPLE_NEAREST;
			pl_tex_blit(dev.gpu, &bp);
			pl_tex_destroy(dev.gpu, &staging);

			auto runCase = [&](bool overBudgetRefusal) {
				VpSkeleton::SkeletonMemo memo;
				int hostTag = 0;
				memo.SetHost(&hostTag);
				memo.SetRenderThread(std::this_thread::get_id());
				memo.SetGpuDispatcherPresent(true);
				memo.SetGpuBudget(true, uint64_t(256) << 20);
				memo.SetGpuDevice(&ownerDev);

				struct ScopedSp { const void* h; ~ScopedSp() { if (h) Vpv::Capture::SourcePlanes::Forget(h); } } spGuard{ &hostTag };

				struct DummyTrust final : VpMotion::IFlowTrustMemo
				{
					std::vector<float> t;
					DummyTrust() : t(64u, 1.0f) {}
					const float* CellTrust(float) const override { return t.data(); }
					const float* CellTrustBackward(float) const override { return t.data(); }
				} trust;
				struct DummyEngine final : VpMotion::IVectorEngine
				{
					const DummyTrust* tr = nullptr;
					std::vector<int16_t> fwd, bwd;
					uint64_t latest = 26u;
					int engW = 64;
					int engH = 64;
					DummyEngine() : fwd(128u, 0), bwd(128u, 0) {}
					uint64_t LatestVerifiedFieldSeq() const override { return latest; }
					uint64_t FieldEra() const override { return 1u; }
					bool FieldOf(uint64_t, VpMotion::VerifiedField&) const override { return false; }
					float FieldScale() const override { return 1.0f; }
					bool GlobalFromEngine() const override { return false; }
					bool EngineGlobal(uint64_t, VpMotion::GlobalVec&) const override { return false; }
					bool PairSpansSlip(uint64_t, uint64_t) const override { return false; }
					bool FlowIsCpuResident() const override { return true; }
					void SetPreEstimateHook(VpMotion::IPreEstimateHook*) override {}
					bool FlowOf(uint64_t seq, VpMotion::FlowView& out) const override
					{
						if (seq < 2u || seq > latest) return false;
						out = VpMotion::FlowView{};
						out.from = seq - 1u;
						out.to = seq;
						out.gridW = 8;
						out.gridH = 8;
						out.blockSize = 8.0;
						out.blockSizeY = 8.0;
						out.rawForward = fwd.data();
						out.rawBackward = bwd.data();
						out.rawUnitsPerEnginePx = 32.0;
						out.enginePxToSource = 1.0;
						out.enginePxToSourceY = 1.0;
						out.cellEnginePx = 8;
						out.engineW = engW;
						out.engineH = engH;
						out.trustMemo = tr;
						return true;
					}
				} eng;
				eng.tr = &trust;
				eng.engW = kW;
				eng.engH = kH;

				// Real P13 owner fill with one-shot "early upload not attached yet" injection on seq 14.
				// Offer the requested frame on demand inside the fill because SourcePlanes::kMaxOffers == 4
				// per render frame (matching MustFix1_RealHostPath_PopulateNeighboursAndComposedVectors_Steps43210).
				std::atomic<bool> refuseP13Once{ !overBudgetRefusal };
				const uint64_t targetSeq = 14u;
				auto offerSrc = [&](uint64_t s) {
					Vpv::Capture::SourcePlaneSet sp;
					sp.seq = s; sp.planes = 1; sp.tex[0] = srcLuma; sp.components[0] = 1;
					sp.repr.sys = PL_COLOR_SYSTEM_BT_709; sp.repr.levels = PL_COLOR_LEVELS_LIMITED;
					sp.repr.bits.sample_depth = 16; sp.repr.bits.color_depth = 10; sp.repr.bits.bit_shift = 6;
					Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, sp));
				};
				VpSkeleton::OwnerFill realP13 = Vpv::Capture::SourcePlanes::MakeOwnerFill();
				VpSkeleton::OwnerFill wrappedP13 = realP13;
				wrappedP13.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.seq == targetSeq && refuseP13Once.exchange(false))
					{
						out.retryableDecline = true;
						out.declineReason = "p13: early upload not attached yet";
						return false;
					}
					if (req.seq >= 1u && req.seq <= 26u)
						offerSrc(req.seq);
					return realP13.fill(req, m, out);
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
					Vpv::Capture::SourcePlanes::kUnit, wrappedP13) == VpSkeleton::SkeletonMemo::Registration::Registered);

				// Real VariantOwner P10 fill with one-shot OverBudget injection on seq 14.
				GrainSplit::Gpu::VariantOwner owner;
				std::atomic<bool> refuseSplitOnce{ overBudgetRefusal };
				VpSkeleton::OwnerFill realP10 = owner.MakeOwnerFill(kW, kH);
				VpSkeleton::OwnerFill wrappedP10 = realP10;
				wrappedP10.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo& m, VpSkeleton::OwnerFillOutput& out) -> bool {
					if (req.seq == targetSeq && refuseSplitOnce.exchange(false))
					{
						out.retryableDecline = true;
						out.declineCause = VpSkeleton::AcquireCause::OverBudget;
						out.declineReason = "over budget (test injection)";
						return false;
					}
					return realP10.fill(req, m, out);
				};
				Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kP10GrainSplit, VpSkeleton::AcquireForm::Gpu,
					GrainSplit::Gpu::kOwnerUnit, wrappedP10) == VpSkeleton::SkeletonMemo::Registration::Registered);
				Assert::IsTrue(owner.RegisterSingleSplitD(memo, kW, kH, static_cast<uint8_t>(kBack)) == VpSkeleton::SkeletonMemo::Registration::Registered);

				Vpv::GrainSeparationHost::Connection conn;
				const GrainLevel::ResolvedWindow win = GrainLevel::ResolveWindow(GrainLevel::ActiveGrainTier::Full, kAhead, false);
				auto pairOk = [](uint64_t, uint64_t) { return true; };

				const VpSkeleton::VariantKey dKey = GrainSplit::Gpu::SingleSplitDVariantFor(
					kW, kH, 1.0, 10, GrainSplit::Gpu::ActiveRect{}, uint8_t(0), VpSkeleton::kRangeLimited);
				eng.latest = 26u;

				VpSkeleton::QueueWindowTerms terms;
				terms.renderAhead = 4; terms.presentLag = 4; terms.history = kBack;
				terms.laneLead = kAhead; terms.lookAheadWalk = 0; terms.aheadNeed = kAhead;
				terms.wired = VpSkeleton::QueueWindowTerms::kAll;
				for (uint64_t t = 1u; t <= 22u; ++t)
				{
					memo.SetWindow(VpSkeleton::DeriveWindow(terms, t, 0));
					memo.OnSeal(t);
					// Populate current frame D.
					Assert::IsTrue(memo.Acquire(VpSkeleton::kP10dSingleSplitD, t, VpSkeleton::AcquireForm::Gpu, dKey).Ok(),
						L"M1: every frame (including previously refused ahead frame 14) must get its D split at its own render");

					std::vector<GrainSplit::LevelGpu::TemporalNeighbourInput> nbs;
					GrainLevel::NeighbourMissCounts misses;
					conn.PopulateNeighboursFromHost(&hostTag, &memo, &eng, pairOk,
						t, kW, kH, PL_COLOR_LEVELS_LIMITED, 1, false, false, 2.0, win, nbs, 10, &misses);

					int gotBack = 0, gotAhead = 0;
					for (const auto& nb : nbs)
					{
						if (nb.offset < 0) ++gotBack;
						else if (nb.offset > 0) ++gotAhead;
					}
					if (t == 10u)
					{
						// Frame 14 (= t+4) was transiently refused ONCE: fewer ahead (3), all 8 back stay!
						Assert::AreEqual(kBack, gotBack, L"M1: transient ahead refusal must keep all 8 back neighbours on frame 10");
						Assert::AreEqual(kAhead - 1, gotAhead, L"M1: frame 10 must drop only the transiently refused ahead frame 14");
						if (overBudgetRefusal)
							Assert::IsTrue(misses.memory > 0, L"M1: over-budget refusal MUST report misses.memory > 0 ('memory' on screen)");
						else
							Assert::AreEqual(0, misses.memory, L"M1: source-not-ready refusal must NOT falsely report misses.memory");
					}
					else if (t >= 11u && t <= 22u)
					{
						// Next frames keep ALL 8 back neighbours (ZERO ~9-frame hole!) and full 4 ahead.
						Assert::AreEqual(kBack, gotBack, L"M1: no ~9-frame hole in back neighbours after transient ahead refusal");
						Assert::AreEqual(kAhead, gotAhead, L"M1: retried ahead frame 14 must recover all 4 ahead slots");
					}
				}
				// Negative control: a permanent owner-fill refusal (RGB source, no luma plane) MUST stay latched
				// (ownerFill called once, NOT retried on a second Acquire).
				{
					Vpv::Capture::SourcePlaneSet rgbSp;
					rgbSp.seq = 27u; rgbSp.planes = 1; rgbSp.tex[0] = srcLuma; rgbSp.components[0] = 3; rgbSp.rgb = true;
					rgbSp.repr.sys = PL_COLOR_SYSTEM_RGB; rgbSp.repr.levels = PL_COLOR_LEVELS_LIMITED;
					rgbSp.repr.bits.sample_depth = 16; rgbSp.repr.bits.color_depth = 10; rgbSp.repr.bits.bit_shift = 6;
					memo.SetWindow(VpSkeleton::DeriveWindow(terms, 27u, 0));
					memo.OnSeal(27u);
					Vpv::Capture::SourcePlanes::BeginFrame(&hostTag);
					Assert::IsTrue(Vpv::Capture::SourcePlanes::Offer(&hostTag, rgbSp));
					const uint64_t ownerFillsBefore = memo.CountersOf(VpSkeleton::kP10dSingleSplitD).ownerFillCalls;
					const auto bad1 = memo.Acquire(VpSkeleton::kP10dSingleSplitD, 27u, VpSkeleton::AcquireForm::Gpu, dKey);
					const auto bad2 = memo.Acquire(VpSkeleton::kP10dSingleSplitD, 27u, VpSkeleton::AcquireForm::Gpu, dKey);
					Assert::IsFalse(bad1.Ok());
					Assert::IsFalse(bad2.Ok());
					Assert::AreEqual(uint64_t(1u),
						memo.CountersOf(VpSkeleton::kP10dSingleSplitD).ownerFillCalls - ownerFillsBefore,
						L"M1 negative control: permanent RGB-source decline must be latched (called once, not retried)");
				}

				memo.ReleaseGpuSpots();
			};

			runCase(/*overBudgetRefusal=*/true);
			runCase(/*overBudgetRefusal=*/false);
		}

		// Must-Fix #2 (AUDIT-3-8-CLOSE-A block 2): Host test through REAL VpvHostAccess::OnEntrance and
		// VpvHostAccess::AfterRender with a synthetic 64x64 picture, matcher, and real GrainLevelModule:
		//   - 30 frames all Multi,
		//   - second pair uses the kept level from the prior frame's post-reader pin (FAILS if LvrHostRenderEntrance.cpp:1596 is removed),
		//   - "grain unknown" FallbackCatalog notice shown when no reader made a level (FAILS if LvrHostRenderEntrance.cpp:1602 is removed).
		BEGIN_TEST_METHOD_ATTRIBUTE(M2_HostGrainPinAndUnknownFallback_OnEntranceAfterRender_30FramesMulti)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(M2_HostGrainPinAndUnknownFallback_OnEntranceAfterRender_30FramesMulti)
		{
			struct GrainPinHostTestOut
			{
				uint32_t framesRun;
				uint32_t multiFrames;
				int32_t unknownFallbackEngaged;
				int32_t unknownAfterKnownReleased;
				int32_t secondPairGrainKnown;
				int32_t secondPairUsedRetained;
				int32_t secondPairEstimateOk;
				int32_t errStep;
				char unknownReason[128];
				char secondPairStatus[128];
				uint32_t firstSingleSeq;
				char firstSingleDiag[192];
			};
			using Fn = int(__cdecl*)(void* outVoid, size_t outSize);

			static int s_pinAnchor = 0;
			HMODULE self = nullptr;
			Assert::IsTrue(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&s_pinAnchor), &self) != FALSE);
			wchar_t modulePath[MAX_PATH] = {};
			GetModuleFileNameW(self, modulePath, MAX_PATH);
			const std::wstring fullPath(modulePath);
			const std::wstring root = fullPath.substr(0, fullPath.find_last_of(L"\\/"));
			const std::wstring pluginPath = SettingsTestSupport::ResolveBesideOrParentW(root,
				std::wstring(OptionalRendererLayout::DirectoryName(true)) + L"\\" + OptionalRendererLayout::PluginFileName(true));
			HMODULE dll = LoadLibraryExW(pluginPath.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			Assert::IsNotNull(dll, (L"Build the Release renderer DLLs before this test: " + pluginPath).c_str());
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } guard{ dll };

			const Fn fn = reinterpret_cast<Fn>(GetProcAddress(dll, "VideoProcessorLibplaceboGrainPinHostForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(fn),
				L"M2: renderer DLL must export VideoProcessorLibplaceboGrainPinHostForTest");

			GrainPinHostTestOut out{};
			const int rc = fn(&out, sizeof(out));
			Assert::AreEqual(1, rc,
				(L"M2: host grain-pin test failed at errStep=" + std::to_wstring(out.errStep)).c_str());
			Assert::AreEqual(int32_t(1), out.unknownFallbackEngaged,
				L"M2: AfterRender must engage FallbackCatalog 'motion.grain_level' (fails if LvrHostRenderEntrance.cpp:1602 is removed)");
			Assert::IsTrue(std::string(out.unknownReason).find("grain unknown") != std::string::npos,
				L"M2: 'motion.grain_level' fallback reason must say 'grain unknown'");
			Assert::AreEqual(int32_t(1), out.unknownAfterKnownReleased,
				L"M2: 'motion.grain_level' fallback must release once a grain level is known");
			Assert::AreEqual(uint32_t(30), out.framesRun, L"M2: all 30 frames must run OnEntrance + AfterRender");
			if (out.multiFrames != 30u)
			{
				char diagBuf[320];
				std::snprintf(diagBuf, sizeof(diagBuf), "M2 multiFrames=%u firstSingleSeq=%u diag=%s\n",
					out.multiFrames, out.firstSingleSeq, out.firstSingleDiag);
				Logger::WriteMessage(diagBuf);
			}
			Assert::AreEqual(uint32_t(30), out.multiFrames, L"M2: all 30 frames must publish Multi splitLaw");
			Assert::AreEqual(int32_t(1), out.secondPairEstimateOk, L"M2: second pair Estimate must succeed");
			Assert::AreEqual(int32_t(1), out.secondPairGrainKnown,
				L"M2: second pair must use the retained post-reader pin (fails if LvrHostRenderEntrance.cpp:1596 is removed)");
			Assert::AreEqual(int32_t(1), out.secondPairUsedRetained,
				L"M2: second pair status must identify retained pin (fails if LvrHostRenderEntrance.cpp:1596 is removed)");
		}
	};
}
