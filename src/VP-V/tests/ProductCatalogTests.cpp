// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SA0: the product catalog (src/VP-V/core/ProductCatalog.h): one node per product over the full consumer set, fallbacks,
// live-fill ownership, unit versions, VRAM per tier, the generated docs/design/product-graph.md region and the
// "no private product descriptors" scan. CPU only.

#include <VP-V/core/ProductCatalog.h>
#include <VP-V/modules/input/source_analysis/lane/LaneCpuProducts.h>
#include <VP-V/modules/input/source_analysis/light_level/LightLevelLut.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/identity/SourceGeometryProduct.h>
#include <VP-V/modules/input/source_analysis/identity/SourceIdProduct.h>
#include <VP-V/modules/input/source_analysis/focus_map/FocusMap.h>
#include <VP-V/modules/input/source_analysis/regions/RegionEvidence.h>
#include <VP-V/modules/scaling/rebase/RebaseDecision.h>
#include <VP-V/modules/motion/estimation/scene_camera/SceneCameraEngine.h>
#include <VP-V/modules/repair/grain_split/GrainSplit.h>
#include <VP-V/modules/repair/temporal_detail/TemporalDetail.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductContracts.h>

#include "SettingsTestSupport.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ProductCatalogTestsNs
{
	using namespace VpSkeleton;
	using namespace VpSkeleton::Catalog;

	GraphSettings Settings(const Dims& d, uint8_t laneLead, bool ofa = true)
	{
		GraphSettings gs;
		gs.dims = d;
		gs.laneLead = laneLead;
		gs.queueDepth = 6;
		gs.lookAheadWalk = 2;
		gs.ofaPresent = ofa;
		return gs;
	}

	std::string Normalise(std::string s)
	{
		s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
		return s;
	}

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
		std::replace(s.begin(), s.end(), '/', '\\');
		return s;
	}

	TEST_CLASS(ProductCatalogTests)
	{
	public:
		TEST_METHOD(FullGraphHasExactlyOneNodePerProduct)
		{
			const Registry reg = SkeletonProducts();
			Assert::IsTrue(reg.Validate());
			const Dims d = { 3840, 2160 };
			for (int ofa = 0; ofa <= 1; ++ofa)
				for (uint8_t lane : { uint8_t(0), uint8_t(1), uint8_t(3) }) {
					const GraphSettings gs = Settings(d, lane, ofa != 0);
					const Graph g = FullGraph(gs, reg);
					Assert::IsTrue(g.valid, L"full graph valid");
					std::set<int> seen;
					for (const Node& n : g.nodes) {
						Assert::IsTrue(n.id < reg.Size(), L"no unknown ids");
						Assert::IsTrue(seen.insert(int(n.id)).second, L"one node per product");
					}
					for (const ConsumerRow& c : ConsumerRows())
						for (size_t k = 0; k < c.decl.count; ++k) {
							const ProductId asked = c.decl.consumes[k].product;
							Assert::IsTrue(reg.Has(asked), L"consumer asks for a registered product");
							bool reduced = false;
							const ProductId made = Resolve(reg, asked, gs, &reduced);
							Assert::IsTrue(g.Has(made), L"every consumer's product resolves to a node");
						}
					// Spot the substitutions.
					Assert::AreEqual(ofa != 0, g.Has(kP2VectorPair));
					Assert::AreEqual(ofa == 0, g.Has(kP2mMatcherPair));
					Assert::AreEqual(lane >= 2, g.Has(kP9CameraSmoothed));
				}
			// W6-1 (26d6ead42 / TEST-H-02): single-frame P4 source stats depend only on kFull + kSettingsAnalysis
			// (invariant to kContinuity), whereas temporal pair products (P2/P3) retain content = kFull | kContinuity.
			const VpIndicator::CounterMask p4Reads = reg.Get(kP4SourceStats).reads;
			Assert::AreEqual(VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kSettingsAnalysis), p4Reads,
				L"kP4SourceStats reads mask must be fullOnly | kSettingsAnalysis (no kContinuity)");
			Assert::AreEqual(VpIndicator::CounterMask(0), p4Reads & VpIndicator::Bit(VpIndicator::kContinuity),
				L"kP4SourceStats must NOT depend on kContinuity");
			const VpIndicator::CounterMask contentMask = VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kContinuity);
			Assert::AreEqual(contentMask, reg.Get(kP2VectorPair).reads & contentMask,
				L"negative control: temporal kP2VectorPair must still require kFull | kContinuity");
			Assert::AreEqual(contentMask, reg.Get(kP3AnalysisField).reads & contentMask,
				L"negative control: temporal kP3AnalysisField must still require kFull | kContinuity");
		}

		TEST_METHOD(ConsumersAreUniqueAndEachDeclaresAnExistingFallback)
		{
			std::set<int> ids;
			std::set<uint32_t> keys;
			const std::string fallbackHeader = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot()
				+ "src\\VP-V\\core\\FallbackCatalog.h");
			const std::string fallbackSource = SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot()
				+ "src\\VP-V\\core\\FallbackCatalog.cpp");
			Assert::IsTrue(!fallbackHeader.empty() && !fallbackSource.empty(), L"FallbackCatalog.{h,cpp} readable");
			const std::string fallbackText = fallbackHeader + fallbackSource;
			for (const ConsumerRow& c : ConsumerRows()) {
				Assert::IsTrue(ids.insert(int(c.decl.id)).second, L"unique consumer ids");
				Assert::IsTrue(keys.insert(PathwayKey(c)).second, L"unique pathway order");
				Assert::IsTrue(c.fallbackId != nullptr && c.fallbackId[0] != '\0', L"a fallback is declared");
				Assert::IsNotNull(FallbackCatalog::FindProductEntry(c.fallbackId), L"the fallback id exists in the catalog table");
				Assert::IsTrue(fallbackText.find(std::string("\"") + c.fallbackId + "\"") != std::string::npos,
					L"the fallback id appears in FallbackCatalog.{h,cpp}");
				Assert::IsTrue(c.decl.hasReducedMode);
				Assert::IsTrue(c.module != nullptr && c.module[0] != '\0');
			}
			Assert::IsTrue(ConsumerRows().size() >= 19 + size_t(VectorDemand::kConsumerCount) + size_t(CameraLink::kCameraConsumerCount));
		}

		TEST_METHOD(ModuleBuildersAgreeWithTheCatalog)
		{
			for (int i = 0; i < VectorDemand::kConsumerCount; ++i) {
				const ConsumerDecl want = VectorDemand::DeclarationOf(VectorDemand::ConsumerAt(i));
				bool found = false;
				for (const ConsumerRow& c : ConsumerRows())
					if (c.decl.id == want.id) {
						found = true;
						Assert::AreEqual(int(want.count), int(c.decl.count));
						for (size_t k = 0; k < want.count; ++k)
							Assert::AreEqual(int(want.consumes[k].product), int(c.decl.consumes[k].product));
						Assert::AreEqual(want.holdsSpan, c.decl.holdsSpan);
					}
				Assert::IsTrue(found, L"vector-demand consumer present");
			}
			for (int i = 0; i < CameraLink::kCameraConsumerCount; ++i) {
				const ConsumerDecl want = CameraLink::DeclarationOf(CameraLink::ConsumerAt(i));
				bool found = false;
				for (const ConsumerRow& c : ConsumerRows())
					if (c.decl.id == want.id) {
						found = true;
						Assert::AreEqual(int(want.count), int(c.decl.count));
						for (size_t k = 0; k < want.count; ++k) {
							Assert::AreEqual(int(want.consumes[k].product), int(c.decl.consumes[k].product));
							Assert::AreEqual(int(want.consumes[k].lag), int(c.decl.consumes[k].lag));
						}
					}
				Assert::IsTrue(found, L"camera consumer present");
			}
		}

		TEST_METHOD(LiveFillOwnerMatchesAnIndependentlyWrittenTable)
		{
			// Expected owners written by hand from the pathway order (input < motion < repair < scaling < ... , render
			// order within a unit) and the declared reads, NOT computed with the catalog's own functions. Only reads of
			// the same frame (lag 0) can fill a slot live, so camera measurement (P7 at lag 1) is never an owner.
			struct Expect { ProductId id; const char* family; };
			const Expect expected[] = {
				{ kP0RebaseDecision, "entrance stages" },
				{ kP1HalfLuma, "optical-flow producer" },
				{ kP2VectorPair, "optical-flow producer" },
				{ kP3AnalysisField, "entrance stages" },       // the entrance segment (input 45) reads the analysis field
				{ kP4SourceStats, "source resolution monitor" },
				{ kP5MonitorTiles, "source resolution monitor" },
				{ kP6EntranceAhead, "entrance stages" },
				{ kP7CameraFit, "camera measurement" },     // WAIVER-C810-P7-OWNER: row 29 "camera pair global (P7 owner fill)" at motion 15 owns live-fill for P7
				{ kP8CameraLabels, "occlusion mask" },      // camera occlusion filler (motion 45) precedes the repair readers
				{ kP9CameraSmoothed, "camera object split" },
				{ kP10GrainSplit, "region evidence (derived maps)" },
				{ kP10cGrainSplitChroma, "chroma from luma" },
				{ kP11RegionBlockStats, "region evidence (derived maps)" },
				{ kP12LightLevel, "region evidence (derived maps)" },
				{ kP13SourceRing, "temporal detail" },
				{ kTdAnalysis, "temporal detail" },
				{ kTdRefstore, "temporal detail" },
				{ kTdAdmission, "temporal detail" },
				// Doc 72: p7g is read by the camera guidance row (motion 24); the engine products are read at lag 0 by the engine rows (family
				// "temporal detail", repair 13-14) which come before every Scaling / Output / deband reader, so the engine is the live-fill owner.
				{ kP7gCameraGuide, "camera guidance" },
				{ kCodingEvidence, "temporal detail" },
				{ kQualityPattern, "temporal detail" },
				{ kRefinedField, "temporal detail" },
				{ kTdAnchorRefs, "temporal detail" },
				{ kTdDelta, "temporal detail" },
				{ kTdMaps, "temporal detail" },
				{ kTdTrailSummary, "temporal detail" },
				{ kBandMemo, "interpolator / hiccup repair" },
				// WAIVER-S18-F0-TESTS: kFocusMap (P17) landed (unreserved from fixed table); row 30 ("focus map (screen pass)") reads kEdgeMap and row 31 ("temporal detail") reads kFocusMap.
				{ kEdgeMap, "focus map (screen pass)" },
				{ kFocusMap, "temporal detail" },
				{ kFaceMask, "temporal detail" },
				// P6-CATALOG (SCO-S-2): row 3 declares the kP10gGrainLevel AdaptiveDownscaleStage.cpp Acquires (scaling 20, its only reader row).
				{ kP10gGrainLevel, "adaptive downscale (grain map)" },
				// F34 / AUDIT-3-8-A §5 granted: kComposedVectors (id 34) landed; row 37 "grain separation (composed vectors)" owns live-fill.
				{ kComposedVectors, "grain separation" },
				// F34 M3: kP10dSingleSplitD (id 39) kept single-frame D band; row 37 "grain separation" owns live-fill.
				{ kP10dSingleSplitD, "grain separation" },
			};
			const Registry reg = SkeletonProducts();
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s6): kSceneCamera (id 40) is produced inside
			// MotionWarp::Estimate and served read-only by SceneCameraFill.h with no catalog consumer rows yet (8 exemptions).
			Assert::AreEqual(size_t(kSkeletonProductEnd) - kReservedProductCount - 8u, sizeof(expected) / sizeof(expected[0]),
				L"every product but the matcher pair, the three held-state records (source identity, source geometry, room light), "
				L"the causal quality pattern, the camera fit field (read only by P8, as P8's declared input), the re-based planes "
				L"(read only as the DECLARED input of P10, P10c, P11 and kBandMemo, asserted below) and kSceneCamera (read-only fill, no consumer rows yet) has an expectation");
			Assert::IsNull(LiveFillOwner(kSceneCamera), L"kSceneCamera has no live-fill owner (read-only fill of MotionWarp::Estimate output)");
			Assert::IsTrue(ConsumersOf(kSceneCamera).empty(), L"no catalog consumer row reads kSceneCamera yet (CAMERA-BUILD-SPEC-2 s6)");
			// CF-D D1/D2: rebased_planes (id 38) is in the camera fit field's category: no consumer row reads it, its readers are the grain
			// owners whose fills acquire it for a stage > 0 key. The exemption above holds ONLY with those reads declared on the graph
			// (AddInput(kRebasedPlanes, 0)); an undeclared read is a catalog gap and fails here.
			Assert::IsNull(LiveFillOwner(kRebasedPlanes), L"the re-based planes have no live-fill owner (published by the re-base stage)");
			Assert::IsTrue(ConsumersOf(kRebasedPlanes).empty(), L"no consumer row reads the re-based planes; the grain owners do");
			for (const ProductId reader : { ProductId(kP10GrainSplit), ProductId(kP10cGrainSplitChroma), ProductId(kP11RegionBlockStats),
				ProductId(kBandMemo) }) {
				const ProductDecl& d = reg.Get(reader);
				bool declared = false, otherDeclared = false;
				for (uint8_t k = 0; k < d.inputCount; ++k) {
					declared = declared || (d.inputs[k].product == kRebasedPlanes && d.inputs[k].lag == 0);
					otherDeclared = otherDeclared || d.inputs[k].product != kRebasedPlanes;
				}
				const std::wstring at = L"product " + std::to_wstring(reader) + L": ";
				Assert::IsTrue(otherDeclared, (at + L"control: the scan reads its declared inputs (P13 / P1 / P10 reads)").c_str());
				Assert::IsTrue(declared, (at + L"declares kRebasedPlanes at lag 0 (its owner fill reads it for a stage > 0 key)").c_str());
			}
			// CP-A1-D4-CAMLABEL-FIELDCOPY: p7f_camera_fit_field is written by the camera worker BEFORE P7 is published and read only by P8 (a
			// declared product input, no consumer row): no consumer can fill it live, so it has no live-fill owner and no consumer.
			Assert::IsNull(LiveFillOwner(kCameraFitField), L"the camera fit field has no live-fill owner (camera worker publishes it with P7)");
			Assert::IsTrue(ConsumersOf(kCameraFitField).empty(), L"no consumer row reads the camera fit field; P8 is its one reader");
			// WAIVER-S18-F0-TESTS: kEdgeMap now has a catalog reader row (row 30 "focus map (screen pass)"), so its exemption is dropped.
			Assert::IsNotNull(LiveFillOwner(kEdgeMap), L"kEdgeMap has a live-fill owner: the focus map screen pass reads it");
			// P6-CATALOG (SCO-S-2): the kP10gGrainLevel exemption is dropped: row 3 (adaptive downscale) now declares the read it performs,
			// so the grain level has an expectation in the table above.
			Assert::IsNotNull(LiveFillOwner(kP10gGrainLevel), L"kP10gGrainLevel has a live-fill owner: the adaptive downscale row reads it");
			// The causal quality pattern is a substitute (read as P15 by its declared id): nobody reads it by its own id.
			Assert::IsNull(LiveFillOwner(kQualityPatternCausal));
			for (const Expect& e : expected) {
				const ConsumerRow* owner = LiveFillOwner(e.id);
				Assert::IsNotNull(owner, L"an owner exists");
				Assert::AreEqual(std::string(e.family), std::string(owner->family));
			}
			// The matcher pair is read as P2 (declared id): nobody reads it by its own id, and it is lane-produced.
			Assert::IsNull(LiveFillOwner(kP2mMatcherPair));
			// P14 source identity is HELD STATE (doc 61 D-SID1): its consumers read the latest sealed record (lag 1), so no
			// consumer can fill it live; it still has readers.
			Assert::IsNull(LiveFillOwner(kSourceIdentity), L"no live fill for the held-state source identity");
			Assert::IsFalse(ConsumersOf(kSourceIdentity).empty());
			for (const ConsumerRow* c : ConsumersOf(kSourceIdentity))
				for (size_t k = 0; k < c->decl.count; ++k)
					if (c->decl.consumes[k].product == kSourceIdentity)
						Assert::IsTrue(c->decl.consumes[k].lag >= 1, L"a held-state read is lag >= 1");
			// P14g source_geometry is HELD STATE too (wave S2, doc 78 section 6): readers at lag >= 1 only, so no live fill; it has readers.
			Assert::IsNull(LiveFillOwner(kSourceGeometry), L"no live fill for the held-state source geometry");
			Assert::IsFalse(ConsumersOf(kSourceGeometry).empty());
			for (const ConsumerRow& c : ConsumerRows())
				for (size_t k = 0; k < c.decl.count; ++k)
					if (c.decl.consumes[k].product == kSourceGeometry)
						Assert::IsTrue(c.decl.consumes[k].lag >= 1, L"a held-state read is lag >= 1");
			size_t unread = 0;
			for (const ProductDecl& d : reg.All())
				if (ConsumersOf(d.id).empty() && d.backend != Backend::RenderOnly)
					++unread;
			// WAIVER-S18-F0-TESTS: kEdgeMap now has a reader row (row 30 "focus map (screen pass)"), so unread drops from 5 + kReservedProductCount to 4 + kReservedProductCount.
			// P6-CATALOG (SCO-S-2): the P10g grain level is read by row 3, so unread drops from 4 + kReservedProductCount to 3 + kReservedProductCount.
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s6): kSceneCamera (id 40, Backend::Cpu) has no consumer rows yet, so unread is 4 + kReservedProductCount.
			Assert::AreEqual(size_t(4) + kReservedProductCount, unread,
				L"the matcher pair, the causal quality pattern (substitutes read by the declared id), the camera fit field (read only by P8 "
				L"as its declared input, CP-A1-D4), kSceneCamera (read-only fill with no consumer rows yet, owner 28 Dec 2026 camera spec) "
				L"and the reserved absent slots of the fixed id table");

			// Over the ACTIVE consumers: with the temporal-detail camera row off, P7's owner is the next lag-0 reader.
			std::vector<uint16_t> active;
			for (const ConsumerRow& c : ConsumerRows())
				if (c.decl.id != CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail).id)
					active.push_back(c.decl.id);
			// WAIVER-C810-P7-OWNER: row 29 "camera pair global (P7 owner fill)" at motion 15 is active when only TemporalDetail is off.
			Assert::AreEqual(std::string("camera measurement"), std::string(LiveFillOwner(kP7CameraFit, &active)->family));
			// Preserve prior fallback-owner invariant: with BOTH row 29 (kCatalogConsumerIdBase + 29) and TemporalDetail off,
			// the next lag-0 reader of kP7CameraFit is still "detail pulse".
			std::vector<uint16_t> activeNoP7OwnerNoTd;
			for (const ConsumerRow& c : ConsumerRows())
				if (c.decl.id != uint16_t(kCatalogConsumerIdBase + 29)
					&& c.decl.id != CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail).id)
					activeNoP7OwnerNoTd.push_back(c.decl.id);
			const ConsumerRow* fallbackOwner = LiveFillOwner(kP7CameraFit, &activeNoP7OwnerNoTd);
			Assert::IsNotNull(fallbackOwner, L"next lag-0 owner exists when row 29 and TemporalDetail are off");
			Assert::AreEqual(std::string("detail pulse"), std::string(fallbackOwner->family));
			// Only camera measurement active: it reads P7 at lag 1, so nothing can fill P7 live from it.
			std::vector<uint16_t> only(1, CameraLink::DeclarationOf(CameraLink::CameraConsumer::Measurement).id);
			Assert::IsNull(LiveFillOwner(kP7CameraFit, &only));
			Assert::IsFalse(ConsumersOf(kP7CameraFit, false, &only).empty());
			// A family with several rows is one reader.
			size_t families = 0;
			for (const ConsumerRow* c : ConsumersOf(kP8CameraLabels))
				families += std::string(c->family) == "temporal detail" ? 1u : 0u;
			Assert::IsTrue(families <= 1);
		}

		TEST_METHOD(EngineProductsAreWiredToTheFiveConsumerReadPathsAndTheEngineRows)
		{
			// The consumer rows state exactly the sets TdProducts::NeededBy states (the read paths in the modules use that function),
			// and every engine product has a reader (consumer rows or engine rows).
			auto readSet = [](uint16_t index, std::set<int>& into) {
				const uint16_t id = uint16_t(kCatalogConsumerIdBase + index);
				bool found = false;
				for (const ConsumerRow& c : ConsumerRows())
					if (c.decl.id == id) {
						found = true;
						for (size_t k = 0; k < c.decl.count; ++k)
							into.insert(int(c.decl.consumes[k].product));
					}
				Assert::IsTrue(found, L"consumer row present");
			};
			auto expectSet = [](TdProducts::Consumer who) {
				std::set<int> s2;
				for (ProductId p : TdProducts::NeededBy(who))
					s2.insert(int(p));
				return s2;
			};
			std::set<int> scaler, dither, chroma, sigma, deband, engine;
			readSet(19, scaler);
			readSet(20, dither);
			readSet(21, chroma);
			readSet(22, sigma);
			readSet(23, deband);
			readSet(24, engine);
			readSet(25, engine);
			Assert::IsTrue(scaler == expectSet(TdProducts::Consumer::AdaptiveScaler), L"adaptive scaling read path");
			Assert::IsTrue(dither == expectSet(TdProducts::Consumer::DitherNeed), L"dither need read path");
			Assert::IsTrue(chroma == expectSet(TdProducts::Consumer::ChromaStage), L"chroma read path");
			Assert::IsTrue(sigma == expectSet(TdProducts::Consumer::SigmaDelta), L"sigma-delta read path");
			Assert::IsTrue(deband == expectSet(TdProducts::Consumer::Deband), L"deband read path");
			Assert::IsTrue(engine == expectSet(TdProducts::Consumer::Engine), L"engine rows");
			// Every engine-product id (the three redefined + the appended) is a registry product with a catalog row of the right unit.
			const Registry reg = SkeletonProducts();
			size_t seen = 0;
			for (const TdProducts::Contract& c : TdProducts::Contracts()) {
				++seen;
				Assert::IsTrue(reg.Has(c.id));
				Assert::AreEqual(std::string(c.token), std::string(reg.Get(c.id).token));
				if (c.id == kQualityPatternCausal) continue;   // the substitute is read through the declared id of quality_pattern
				Assert::IsFalse(ConsumersOf(c.id).empty(), L"every engine product has a reader");
			}
			Assert::AreEqual(size_t(TdProducts::kCount), seen);
			// Each row names its consumer's fallback id (its own existing entry); the engine rows use the engine's.
			for (const ConsumerRow& c : ConsumerRows()) {
				const uint16_t index = uint16_t(c.decl.id - kCatalogConsumerIdBase);
				if (c.decl.id < kCatalogConsumerIdBase || index > 25) continue;
				if (index == 19) Assert::AreEqual(std::string(TdProducts::FallbackIdOf(TdProducts::Consumer::AdaptiveScaler)), std::string(c.fallbackId));
				if (index == 20) Assert::AreEqual(std::string(TdProducts::FallbackIdOf(TdProducts::Consumer::DitherNeed)), std::string(c.fallbackId));
				if (index == 21) Assert::AreEqual(std::string(TdProducts::FallbackIdOf(TdProducts::Consumer::ChromaStage)), std::string(c.fallbackId));
				if (index == 22) Assert::AreEqual(std::string(TdProducts::FallbackIdOf(TdProducts::Consumer::SigmaDelta)), std::string(c.fallbackId));
				if (index == 23) Assert::AreEqual(std::string(TdProducts::FallbackIdOf(TdProducts::Consumer::Deband)), std::string(c.fallbackId));
				if (index >= 24 && index <= 25) {
					Assert::AreEqual(std::string(TdProducts::FallbackIdOf(TdProducts::Consumer::Engine)), std::string(c.fallbackId));
					Assert::AreEqual(std::string("temporal detail"), std::string(c.family));
				}
			}
			// The registered p7g and its consumer row (id 20 of the registry: registered, not claimed).
			Assert::AreEqual(int(kSourceIdentity) + 1, int(kP7gCameraGuide));
			Assert::AreEqual(size_t(1), ConsumersOf(kP7gCameraGuide).size());
		}

		TEST_METHOD(HeldStateProductsAreReadAtLagOneOrMoreOnlyAndHaveNoLivePool)
		{
			// P14 source identity and P14g source geometry are the held-state products: the writer outside the frame loop publishes, every reader
			// takes the latest sealed record. Enforced: no lag-0 / look-ahead read (Registry::Validate, BuildGraph), no live pool.
			const Registry reg = SkeletonProducts();
			size_t held = 0;
			for (const ProductDecl& d : reg.All())
				if (d.heldState) {
					++held;
					Assert::IsTrue(d.id == kSourceIdentity || d.id == kSourceGeometry || d.id == kRoomLight, L"only the three records");
					// Every catalog reader reads it at lag >= 1 (a lag-0 reader would have been refused by the graph).
					for (const ConsumerRow& c : ConsumerRows())
						for (size_t k = 0; k < c.decl.count; ++k)
							if (c.decl.consumes[k].product == d.id)
								Assert::IsTrue(c.decl.consumes[k].lag >= 1, L"a held-state read is lag >= 1");
					// No product declares a lag-0 / lead input on it either.
					for (const ProductDecl& o : reg.All())
						for (size_t k = 0; k < o.inputCount; ++k)
							if (o.inputs[k].product == d.id)
								Assert::IsTrue(o.inputs[k].lag >= 1 && o.inputs[k].lead == 0);
				}
			Assert::AreEqual(size_t(3), held);
			Assert::IsTrue(reg.Get(kSourceIdentity).heldState && reg.Get(kSourceGeometry).heldState);
			for (uint8_t lane : { uint8_t(0), uint8_t(1), uint8_t(3) }) {
				const Graph g = FullGraph(Settings(Dims{ 3840, 2160 }, lane), reg);
				Assert::IsTrue(g.valid, L"the full catalog graph still builds with the rule enforced");
				for (ProductId id : { kSourceIdentity, kSourceGeometry }) {
					const Node* n = g.Find(id);
					Assert::IsNotNull(n);
					Assert::IsTrue(n->heldState);
					Assert::AreEqual(0, int(n->livePool), L"no live pool");
					Assert::AreEqual(uint64_t(0), n->liveBytes);
					Assert::IsTrue(n->ring >= n->history + 1, L"the ring keeps its history");
				}
			}
			// A consumer at lag 0 on either record is refused, visibly.
			for (ProductId id : { kSourceIdentity, kSourceGeometry }) {
				ConsumerDecl c;
				c.id = 1;
				c.name = "lag-zero reader";
				AddConsume(c, id, 0);
				const Graph bad = BuildGraph(reg, std::vector<ConsumerDecl>(1, c), Settings(Dims{ 1920, 1080 }, 1));
				Assert::IsFalse(bad.valid);
				Assert::IsTrue(std::string(bad.error).find("held-state") != std::string::npos);
				Assert::AreEqual(int(id), int(bad.errorProduct));
			}
		}

		TEST_METHOD(EveryRegistryProductHasACatalogRow)
		{
			const Registry reg = SkeletonProducts();
			Assert::AreEqual(reg.Size() - kReservedProductCount, ProductRows().size());   // the reserved ids of the fixed table are absent slots: no row
			for (const ProductId reserved : kReservedProductIds)
				Assert::IsNull(RowOf(reserved), L"a reserved id of the fixed table has no catalog row until its product lands");
			for (const ProductDecl& d : reg.All()) {
				if (!reg.Has(d.id))
					continue;   // a reserved absent slot of the fixed id table
				const ProductRow* row = RowOf(d.id);
				Assert::IsNotNull(row);
				Assert::IsTrue(row->unit != nullptr && row->unit[0] != '\0');
			}
			// The row the [register_owner] WAIVER of 0c359a5c4 / 6dbfb9883 grants: P7's fit field is owned by the camera's own folder, the
			// same register owner as P7 / P8 (one row, registered once).
			{
				const ProductRow* field = RowOf(kCameraFitField);
				Assert::IsNotNull(field, L"the camera fit field has its catalog row");
				Assert::AreEqual(std::string("motion/estimation/global_model"), std::string(field->unit), L"owned by the camera unit's folder");
				Assert::AreEqual(std::string(RowOf(kP7CameraFit)->unit), std::string(field->unit), L"the same register owner as P7");
				int rows = 0;
				for (const ProductRow& r : ProductRows())
					rows += r.id == kCameraFitField ? 1 : 0;
				Assert::AreEqual(1, rows, L"registered once");
			}
			// No consumer row drops a read: every declared read count fits (MakeRow asserts it) and is non-empty.
			for (const ConsumerRow& c : ConsumerRows())
				Assert::IsTrue(c.decl.count > 0 && c.decl.count <= kMaxConsumes && !c.overflow && !c.decl.overflow);
			Assert::AreEqual(std::string(), ValidateConsumerRows(), L"Release-visible: no catalog row dropped a read");
#ifdef NDEBUG
			{   // Release has no assert: a row naming one read too many is flagged, not silently truncated.
				std::vector<ProductId> many(kMaxConsumes + 1, kP4SourceStats);
				ConsumerRow row = MakeRow(0x7f, "overflow probe", "test", PathwayUnit::Input, 1, {}, FallbackKind::OwnReduced, "product.source_id", false, {});
				for (ProductId p : many) AddConsume(row.decl, p);
				Assert::IsTrue(row.decl.overflow, L"AddConsume flags the extra read");
				Assert::AreEqual(size_t(kMaxConsumes), size_t(row.decl.count));
				const size_t n = kMaxConsumes + 1;
				ConsumerRow big = MakeRow(0x7e, "overflow probe 2", "test", PathwayUnit::Input, 2,
					{ kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats, kP4SourceStats },
					FallbackKind::OwnReduced, "product.source_id");
				Assert::IsTrue(n == 11 && big.overflow && big.decl.overflow, L"MakeRow flags the row (and the decl) in Release");
			}
#endif
		}

		TEST_METHOD(UnitVersionsMatchTheUnitsAndVerifyUnitEngagesAFallback)
		{
			struct Pair { ProductId id; uint32_t unit; };
			const Pair pairs[] = {
				{ kP0RebaseDecision, VpRebase::kUnitVersion }, { kP6EntranceAhead, VpRebase::kUnitVersion },
				{ kP1HalfLuma, VpLaneProducts::kHalfLumaVersion }, { kP5MonitorTiles, SourceResolution::kUnitVersion },
				{ kP2VectorPair, VectorDemand::kUnitVersion }, { kP3AnalysisField, VectorDemand::kUnitVersion },
				{ kP4SourceStats, VpLaneProducts::kStatsVersion },
				{ kP7CameraFit, CameraLink::kCameraUnitVersion }, { kP8CameraLabels, CameraLink::kCameraUnitVersion },
				{ kP9CameraSmoothed, CameraLink::kCameraUnitVersion },
				{ kCameraFitField, CameraLink::kCameraUnitVersion },   // CP-A1-D4-CAMLABEL-FIELDCOPY: the camera unit's fit field
				{ kP11RegionBlockStats, RegionEvidence::kUnitVersion },
				{ kP12LightLevel, LightLevel::kUnitVersion },
				{ kTdAnalysis, TdProducts::kUnitVersion }, { kTdRefstore, TdProducts::kUnitVersion },
				{ kTdAdmission, TdProducts::kUnitVersion },
				{ kSourceIdentity, SourceIdentity::kUnitVersion },
				{ kSourceGeometry, SourceGeometry::kUnitVersion },
				{ kFocusMap, FocusMap::kUnitVersion },
				{ kP10GrainSplit, GrainSplit::kUnitVersion }, { kP10cGrainSplitChroma, GrainSplit::kUnitVersion },
				{ kSceneCamera, VpSceneCamera::kUnitVersion },   // Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s6)
			};
			for (const Pair& p : pairs) {
				const ProductRow* row = RowOf(p.id);
				Assert::IsNotNull(row);
				Assert::AreEqual(p.unit, row->unitVersion, L"catalog expectation equals the unit constant");
				FallbackCatalog::Decision d;
				Assert::IsTrue(VerifyUnit(p.id, p.unit, &d));
				Assert::IsFalse(d.engaged);
			}
			// The temporal-detail engine products: each contract's unit version is the catalog's expectation.
			Assert::AreEqual(2u, kExpectedTemporalDetailUnit);
			Assert::AreEqual(2u, TdProducts::kUnitVersion);
			Assert::AreEqual(1u, TemporalDetail::kUnitVersion, L"the v1 module code (415 MB class store) stays v1 until the v2 engine replaces it");
			Assert::AreEqual(TdProducts::kCodingEvidenceUnit, kExpectedCodingEvidenceUnit);
			Assert::AreEqual(TdProducts::kQualityPatternUnit, kExpectedQualityPatternUnit);
			Assert::AreEqual(TdProducts::kFieldRefineUnit, kExpectedFieldRefineUnit);
			Assert::AreEqual(TdProducts::kMapsViewUnit, kExpectedTdMapsViewUnit);
			for (const TdProducts::Contract& c : TdProducts::Contracts()) {
				Assert::AreEqual(c.unitVersion, RowOf(c.id)->unitVersion, L"catalog expectation equals the unit constant");
				FallbackCatalog::Decision d;
				Assert::IsTrue(VerifyUnit(c.id, c.unitVersion, &d));
				Assert::IsFalse(d.engaged);
				Assert::IsFalse(VerifyUnit(c.id, c.unitVersion + 1, &d), L"a reader of another version engages the fallback");
				Assert::IsTrue(d.engaged);
			}
			// P10/P10c: the grain split unit's own constant (v3, GrainSplit::kUnitVersion = 3), checked above.
			// WAIVER-P10V3-01 (rule 28): an INTENDED unit-version bump 2 -> 3 with the v3 law (refs/116; ProductCatalog.h
			// kExpectedGrainSplitUnit = 3 in the same package), not a weakening: the assertion still pins one exact value.
			// WAIVER-P10V4-01 (coordinator brief 2026-11-12): unit-version bump 3 -> 4 with the NLF cap (refs/116b), still one exact value.
			// WAIVER-P10V5-01 (refs/127 A1): unit-version bump 4 -> 5 (STATS per chunk + REDUCE), still one exact value.
			Assert::AreEqual(5u, RowOf(kP10GrainSplit)->unitVersion);
			Assert::AreEqual(5u, RowOf(kP10cGrainSplitChroma)->unitVersion);

			FallbackCatalog::Decision bad;
			Assert::IsFalse(VerifyUnit(kP7CameraFit, CameraLink::kCameraUnitVersion + 1, &bad));
			Assert::IsTrue(bad.engaged);
			Assert::AreEqual(std::string("product.unit_version"), bad.id);
			Assert::IsTrue(bad.reason.find("expects") != std::string::npos);
			FallbackCatalog::Decision unknown;
			Assert::IsFalse(VerifyUnit(ProductId(0x7000), 1, &unknown));
			Assert::IsTrue(unknown.engaged);
			// A reader that declares version 0 against a versioned unit is a mismatch; an unversioned unit (the source ring)
			// never mismatches.
			FallbackCatalog::Decision zero;
			Assert::IsFalse(VerifyUnit(kP5MonitorTiles, 0, &zero));
			Assert::IsTrue(zero.engaged);
			Assert::IsTrue(VerifyUnit(kP13SourceRing, 7, nullptr));
		}

		TEST_METHOD(DeclaredSizesAreTheCorrectedOnes)
		{
			const Registry reg = SkeletonProducts();
			const Dims d4k = { 3840, 2160 };
			// P5: the real monitor tile buffer (16 tiles of 256 x 256 f32), independent of the frame size.
			Assert::AreEqual(uint64_t(4194304), BytesOf(reg.Get(kP5MonitorTiles).size, d4k));
			Assert::AreEqual(uint64_t(4194304), BytesOf(reg.Get(kP5MonitorTiles).size, Dims{ 1920, 1080 }));
			Assert::AreEqual(8388608u, kMonitorRingBytes);
			// P1: half R16 + engine8 half (3 B/half-px) + quarter R16 + engine8 quarter (3 B/quarter-px), system RAM (A4/A5).
			Assert::AreEqual(uint64_t(6220800 + 1555200), BytesOf(reg.Get(kP1HalfLuma).size, d4k));
			Assert::IsTrue(reg.Get(kP1HalfLuma).residency == Residency::SystemRam);
			// P4: 8 KB today (the producer layout) of system RAM.
			Assert::AreEqual(uint64_t(8192), BytesOf(reg.Get(kP4SourceStats).size, d4k));
			Assert::IsTrue(reg.Get(kP4SourceStats).residency == Residency::SystemRam);
			// td.memory (id 17, doc 72): the budget-governed floor, the WHOLE store: {1/4 axis: 55 B, 1/2 axis: 1 B, full: 2 B}; no history.
			Assert::AreEqual(uint64_t(960ull * 540 * 55 + 1920ull * 1080 * 1 + 3840ull * 2160 * 2), BytesOf(reg.Get(kTdMemory).size, d4k));
			Assert::AreEqual(0, int(reg.Get(kTdMemory).history));
			Assert::IsTrue(reg.Get(kTdMemory).singletonStore, L"td.memory is the one persistent store (read at lag 1, never governed as history)");
			Assert::AreEqual(std::string("td.memory"), std::string(reg.Get(kTdMemory).token));
			// P13: views only.
			Assert::AreEqual(uint64_t(0), BytesOf(reg.Get(kP13SourceRing).size, d4k));
			Assert::IsTrue(reg.Get(kP13SourceRing).backend == Backend::RenderOnly);
			// P10 reads P13; P11 reads P13 and P10; P12 reads P11.
			auto reads = [&](ProductId id, ProductId from) {
				for (size_t k = 0; k < reg.Get(id).inputCount; ++k)
					if (reg.Get(id).inputs[k].product == from)
						return true;
				return false;
			};
			Assert::IsTrue(reads(kP10GrainSplit, kP13SourceRing) && reads(kP11RegionBlockStats, kP13SourceRing));
			Assert::IsTrue(reads(kP11RegionBlockStats, kP10GrainSplit) && reads(kP12LightLevel, kP11RegionBlockStats));
			// The grain split's full form is recorded as a separate figure.
			Assert::AreEqual(32u, kGrainSplitFullBytesPerPixel);
		}

		TEST_METHOD(VramPerTierGrowsWithTheFrameAndSumsToTheGraphTotals)
		{
			const Dims dims[3] = { { 1920, 1080 }, { 3840, 2160 }, { 7680, 4320 } };
			uint64_t previous = 0;
			for (const Dims& d : dims) {
				const Graph g = FullGraph(Settings(d, 3));
				Assert::IsTrue(g.valid);
				const TierBytes t = VramByTier(g);
				Assert::AreEqual(g.totalRingBytes + g.totalLiveBytes, t.Total());
				Assert::IsTrue(t.Total() > previous, L"bigger frame, more bytes");
				previous = t.Total();
				Assert::IsTrue(t.Total(0) > 0 && t.Total(1) > 0 && t.Total(2) > 0, L"every tier holds something");
			}
			// Deterministic.
			Assert::AreEqual(VramByTier(FullGraph(Settings(dims[1], 3))).Total(), VramByTier(FullGraph(Settings(dims[1], 3))).Total());
		}

		TEST_METHOD(TdMemoryIsATwoBufferPingPongInTheVramTable)
		{
			const Registry reg = SkeletonProducts();
			const Dims d4k = { 3840, 2160 };
			const uint64_t store = BytesOf(reg.Get(kTdMemory).size, d4k);
			for (uint8_t lane : { uint8_t(1), uint8_t(3), uint8_t(6) })
				for (uint8_t renderAhead : { uint8_t(0), uint8_t(4) }) {
					GraphSettings gs = Settings(d4k, lane);
					gs.renderAhead = renderAhead;
					const Graph g = FullGraph(gs, reg);
					Assert::IsTrue(g.valid);
					const Node* n = g.Find(kTdMemory);
					Assert::IsNotNull(n);
					Assert::IsTrue(n->singletonStore);
					Assert::AreEqual(2, int(n->ring), L"ring = 2 whatever R and L are");
					Assert::AreEqual(0, int(n->livePool), L"no live pool");
					Assert::AreEqual(store, n->bufferBytes);
					Assert::AreEqual(2u * store, n->ringBytes, L"the VRAM table figure is 2x the store, not a ring of history + R + L slots");
					Assert::AreEqual(uint64_t(0), n->liveBytes);
					Assert::AreEqual(g.totalRingBytes + g.totalLiveBytes, VramByTier(g).Total(), L"the table sums the node figures");
				}
		}

		TEST_METHOD(EveryProductRingHoldsItsHistoryAtAnyMeasuredRateAndTheCapIsVisible)
		{
			// Unmeasured (the field maximum), 24p, 60p and 240 fps; a deep render-ahead and several lane jobs stress the extra slot terms.
			const double periods[] = { 0.0, 1001.0 / 24.0, 1001.0 / 60.0, 1000.0 / 120.0, 1000.0 / 240.0 };
			for (double period : periods) {
				const Registry reg = SkeletonProducts(false, false, period);
				Assert::IsTrue(reg.Validate());
				for (uint8_t lane : { uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(3) }) {
					GraphSettings gs = Settings(Dims{ 3840, 2160 }, lane);
					gs.renderAhead = 8;
					gs.laneJobsInFlight = 4;
					const Graph g = FullGraph(gs, reg);
					Assert::IsTrue(g.valid, L"the catalog graph never overflows the slot counts at any rate");
					for (const Node& n : g.nodes) {
						Assert::IsTrue(int(n.ring) >= int(n.history) + 1, L"ring >= history + 1");
						if (n.singletonStore)   // the ping-pong store: two buffers, lane-only (no live fill)
							Assert::IsTrue(int(n.ring) == 2 && n.livePool == 0, L"a single store is two buffers and has no live pool");
						else if (n.heldState)   // held state (P14, P14g): lane-only, read at lag >= 1; no live fill, so no live pool
							Assert::IsTrue(n.livePool == 0, L"a held-state product has no live pool");
						else
							Assert::IsTrue(int(n.livePool) >= int(n.history) + 1, L"live pool >= history + 1");
					}
					// The look-ahead form (quality_pattern) stays in the graph while the queue supplies any lead: effective lead = min(declared 2,
					// lane lead - 1), so lane 2 gives effective lead 1 (still quality_pattern, a shorter look-ahead) and lane >= 3 gives 2. Only a
					// lane lead of 0 or 1 gives no lead and resolves it to the causal substitute (a visible reduced mode). Both carry the same derived history depth.
					const Node* qp = g.Find(kQualityPattern);
					const Node* qc = g.Find(kQualityPatternCausal);
					Assert::IsTrue((qp != nullptr) == (lane >= 2), L"quality_pattern is in the graph exactly when the queue supplies some lead (lane lead >= 2)");
					Assert::IsTrue(lane >= 2 || qc != nullptr, L"otherwise the causal substitute stands in");
					if (qp) {
						Assert::AreEqual(int(lane == 2 ? 1 : 2), int(qp->lead), L"effective lead = min(declared 2, lane lead - 1): lane 2 gives 1, lane 3 gives 2");
						Assert::AreEqual(2, int(qp->declaredLead));
						Assert::IsFalse(qp->shortQueue, L"a shortened look-ahead is not the causal substitute");
					}
					const Node* record = qp ? qp : qc;
					Assert::IsNotNull(record);
					Assert::AreEqual(int(QualityPatternHistoryFrames(period)), int(record->history), L"the node carries the derived depth, no silent change");
				}
			}
			// The cap: 223 frames of the 2 s window = 111.5 fps. Visible above it, silent when nothing is capped.
			Assert::AreEqual(223, int(kRecordHistoryMax));
			Assert::IsTrue(RecordHistoryCapNote(0.0).empty());
			Assert::IsTrue(RecordHistoryCapNote(1001.0 / 24.0).empty());
			Assert::IsTrue(RecordHistoryCapNote(1000.0 / 100.0).empty());
			const std::string note = RecordHistoryCapNote(1000.0 / 240.0);
			Assert::IsTrue(note.find("quality pattern history capped at 223 frames (source rate above 111.5 fps)") != std::string::npos, L"the cap is named, never silent");
			Assert::AreEqual(223, int(QualityPatternHistoryFrames(1000.0 / 240.0)));
			Assert::IsFalse(FallbackCatalog::SkeletonHistoryCapped(note).reason.empty());
			Assert::IsFalse(FallbackCatalog::SkeletonHistoryCapped("").engaged);
		}

		TEST_METHOD(RecordHistoriesAreDerivedFromTheConfiguredQueue)
		{
			// history_seconds = max(floor, queue multiple x (R + L + look-ahead) x period); frames = ceil(seconds / period), capped at kRecordHistoryMax.
			const double p24 = 1001.0 / 24.0;
			const double p60 = 1001.0 / 60.0;
			Assert::AreEqual(unsigned(100), QueueFramesFor(8, 4, 88));
			// The floors hold on a short queue. At 24 p (41.708 ms) the floors are 2 s = ceil(47.95) = 48 frames of quality pattern and
			// 0.25 s = ceil(5.994) = 6 frames of trail summary. A queue of 3 frames (0.125 s) is under both floors; a queue of 7 frames
			// (7 x 41.708 = 291.96 ms) is far under the 2 s floor but ABOVE the 0.25 s floor, so the trail summary follows it: 7 frames.
			const unsigned shortQ = QueueFramesFor(2, 3, 2);
			const unsigned tinyQ = QueueFramesFor(0, 1, 2);
			Assert::AreEqual(unsigned(7), shortQ);
			Assert::AreEqual(48, int(QualityPatternHistoryFrames(p24, shortQ)));
			Assert::AreEqual(int(QualityPatternHistoryFrames(p24)), int(QualityPatternHistoryFrames(p24, shortQ)));
			Assert::AreEqual(6, int(TdTrailSummaryHistoryFrames(p24, tinyQ)));
			Assert::AreEqual(int(TdTrailSummaryHistoryFrames(p24)), int(TdTrailSummaryHistoryFrames(p24, tinyQ)));
			Assert::AreEqual(7, int(TdTrailSummaryHistoryFrames(p24, shortQ)), L"7 queue frames exceed the 0.25 s floor (6 frames): the queue sets the depth");
			// A long queue gives a longer history: 100 frames = 4.17 s at 24 p, above both floors. The same 100 frames are only 1.67 s at 60 p,
			// below the 2 s floor, so the quality pattern keeps its floor there (120 frames) while the trail summary follows the queue.
			Assert::AreEqual(100, int(QualityPatternHistoryFrames(p24, 100)));
			Assert::AreEqual(100, int(TdTrailSummaryHistoryFrames(p24, 100)));
			Assert::AreEqual(int(QualityPatternHistoryFrames(p60)), int(QualityPatternHistoryFrames(p60, 100)));
			Assert::AreEqual(100, int(TdTrailSummaryHistoryFrames(p60, 100)));
			// The registry carries the derived depths (the quality pattern, its causal substitute and the trail summary).
			const Registry reg100 = SkeletonProducts(false, false, p24, 100);
			Assert::IsTrue(reg100.Validate());
			Assert::AreEqual(100, int(reg100.Get(kQualityPattern).history));
			Assert::AreEqual(100, int(reg100.Get(kQualityPatternCausal).history));
			Assert::AreEqual(100, int(reg100.Get(kTdTrailSummary).history));
			Assert::AreEqual(48, int(SkeletonProducts(false, false, p24, 0).Get(kQualityPattern).history));
			// Unmeasured period: today's behaviour (the field maximum), whatever the queue.
			Assert::AreEqual(int(kRecordHistoryMax), int(QualityPatternHistoryFrames(0.0, 300)));
			Assert::IsTrue(RecordHistoryCapNote(0.0, true, true, 300).empty());
			// The cap and its visible note: exactly kRecordHistoryMax frames of queue is not capped, one more is, and the note names the queue.
			Assert::IsTrue(RecordHistoryCapNote(p24, true, true, kRecordHistoryMax).empty());
			const std::string over = RecordHistoryCapNote(p24, true, true, unsigned(kRecordHistoryMax) + 1u);
			Assert::IsTrue(over.find("quality pattern history capped at 223 frames (the configured queue asks for 224 frames)") != std::string::npos, L"the queue cap is named");
			Assert::IsTrue(over.find("td trail summary history capped at 223 frames (the configured queue asks for 224 frames)") != std::string::npos);
			Assert::AreEqual(int(kRecordHistoryMax), int(QualityPatternHistoryFrames(p24, 300)));
			// A rate-driven cap keeps its own wording, whatever a short queue adds.
			Assert::IsTrue(RecordHistoryCapNote(1000.0 / 240.0, true, true, 7).find("quality pattern history capped at 223 frames (source rate above 111.5 fps)") != std::string::npos);
			// Through a built graph: the note reads the graph's own queue (R + L + look-ahead walk), and the capped node holds the cap.
			GraphSettings gs = Settings(Dims{ 3840, 2160 }, 1);
			gs.renderAhead = 0;
			gs.lookAheadWalk = 300;
			const Registry regCap = SkeletonProducts(false, false, p24, QueueFrames(gs));
			const Graph g = FullGraph(gs, regCap);
			Assert::IsTrue(g.valid, L"a queue-driven cap still fits the slot counts at a lane lead of 1");
			const Node* causal = g.Find(kQualityPatternCausal);
			Assert::IsNotNull(causal);
			Assert::AreEqual(int(kRecordHistoryMax), int(causal->history));
			Assert::IsTrue(GraphHistoryCapNote(g, p24).find("(the configured queue asks for 301 frames)") != std::string::npos);
		}

		// C17 (doc 93 W0-4, the seed of the conformance checker): every declared input is either READ as declared or carries an explicit flag.
		// Declarations stay as they are (graph order, live-fill owner unchanged); the flags say where the code differs today.
		TEST_METHOD(EveryDeclaredInputIsReadOrCarriesAFlag)
		{
			const Registry reg = SkeletonProducts();

			// 1. Product-level flags: each names a real product; NotYetConsumed / ViewIsActual name an input the product DECLARES (a flag on
			// a declaration that is gone is stale); ExternalView names an input it does NOT declare (else it is just a declaration).
			size_t notYet = 0, views = 0, ext = 0, reserved = 0;
			for (const ProductFlag& f : ProductFlags()) {
				Assert::IsTrue(reg.Has(f.product), L"a product flag names a registry product");
				Assert::IsTrue(f.item != nullptr && f.item[0] == 'C', L"a flag names the consolidation item that makes it true (C<n>)");
				Assert::IsTrue(f.note != nullptr && f.note[0] != '\0');
				bool declared = false;
				if (f.input != kNoProduct) {
					Assert::IsTrue(reg.Has(f.input));
					const ProductDecl& d = reg.Get(f.product);
					for (size_t i = 0; i < d.inputCount; ++i)
						declared = declared || d.inputs[i].product == f.input;
				}
				switch (f.kind) {
				case FlagKind::NotYetConsumed:
					++notYet;
					Assert::IsTrue(declared, L"declared, not yet consumed: the input is declared");
					Assert::AreEqual(std::string("declared, not yet consumed"), std::string(Token(f.kind)));
					break;
				case FlagKind::ViewIsActual:
					++views;
					Assert::IsTrue(declared, L"view flag: the declared input exists");
					break;
				case FlagKind::ExternalView:
					++ext;
					Assert::IsFalse(declared, L"external view: the input is NOT a declaration");
					break;
				case FlagKind::Reserved:
					++reserved;
					Assert::IsTrue(f.input == kNoProduct, L"reserved applies to the whole product");
					break;
				case FlagKind::NotRead:
					Assert::Fail(L"NotRead is a consumer-row flag");
					break;
				case FlagKind::DeclaredNotAllocated:
					Assert::Fail(L"DeclaredNotAllocated is a reserve-row flag (core/ReserveRows.h), not a product flag");
					break;
				}
			}
			// The exact set (a new unread declaration must add its flag here AND in ProductFlags()).
			Assert::AreEqual(size_t(2), notYet, L"P2m, P3 declare P1 and read private copies (C9; P2 closed by 15b A6)");
			// P-CAMERA-ACQUIRE reviewer ruling (2026-12-05): P3 keeps its DECLARED P2 input and the matcher reads it through another view
			// (the engine's externalFlow), so it is a ViewIsActual flag (declared, read through another view), not an ExternalView.
			Assert::AreEqual(size_t(7), views,
				L"P10 -> tap view, P14g -> source-frame tap view, P15 / P15c -> FrameQuality view of the P5 tiles (WAIVER-P15DECL-01: 2 + 2), P3 -> P2 externalFlow, "
				L"FP3 (integrator ruling): P15 / P15c -> the CodingEvidence::SummaryRegistry view of their declared P16 (+2)");
			{
				bool p3View = false;
				for (const ProductFlag& f : ProductFlags())
					p3View = p3View || (f.product == kP3AnalysisField && f.input == kP2VectorPair && f.kind == FlagKind::ViewIsActual);
				Assert::IsTrue(p3View, L"P3 carries the ViewIsActual flag on its declared P2 (the matcher's externalFlow seed)");
			}
			for (ProductId p : { kQualityPattern, kQualityPatternCausal }) {
				bool flagged = false;
				for (const ProductFlag& f : ProductFlags())
					flagged = flagged || (f.product == p && f.input == kP5MonitorTiles && f.kind == FlagKind::ViewIsActual && std::string(f.note).find("identity/FrameQuality.h") != std::string::npos);
				Assert::IsTrue(flagged, L"P15 / P15c carry the ViewIsActual flag that names identity/FrameQuality.h");
			}
			Assert::AreEqual(size_t(2), ext, L"P7 reads P2 via FlowOf; P8 reads the P7 record's fit field (P2)");
			{
				// C10 15a K2 (F2) + CP-A1-D4-CAMLABEL-FIELDCOPY: the P8 external view is the P2 pair BEHIND the declared p7f_camera_fit_field
				// (P7's fit field, same stamp), never P3; the note no longer names the pool read (FitEntryOf gives the record only).
				bool p8Flagged = false;
				for (const ProductFlag& f : ProductFlags())
					p8Flagged = p8Flagged || (f.product == kP8CameraLabels && f.input == kP2VectorPair && f.kind == FlagKind::ExternalView
						&& std::string(f.note).find("p7f_camera_fit_field") != std::string::npos
						&& std::string(f.note).find("never P3") != std::string::npos
						&& std::string(f.note).find("FitEntryOf") == std::string::npos);
				Assert::IsTrue(p8Flagged, L"P8 carries the ExternalView flag on P2 behind p7f_camera_fit_field (never P3, no pool read)");
				// The camera fit field itself is declared, so it needs no flag.
				for (const ProductFlag& f : ProductFlags())
					Assert::IsFalse(f.product == kCameraFitField || f.input == kCameraFitField, L"the declared P8 -> fit field edge carries no flag");
			}
			Assert::AreEqual(size_t(0), reserved, L"P10c now has a live GPU owner fill (15b A1); no product carries FlagKind::Reserved");

			// 2. The P2m / P3 declarations of P1 are KEPT (graph order unchanged), flagged rather than deleted;
			// WAIVER-W4-4-CATALOG-TESTS (15b A6): P2 (kP2VectorPair) now consumes P1 through the P1 owner (lane/P1EngineHalf), so its NotYetConsumed flag is removed.
			for (ProductId p : { kP2mMatcherPair, kP3AnalysisField }) {
				bool flagged = false;
				for (const ProductFlag& f : ProductFlags())
					flagged = flagged || (f.product == p && f.input == kP1HalfLuma && f.kind == FlagKind::NotYetConsumed);
				const ProductDecl& d = reg.Get(p);
				bool declaresP1 = false;
				for (size_t i = 0; i < d.inputCount; ++i)
					declaresP1 = declaresP1 || d.inputs[i].product == kP1HalfLuma;
				Assert::IsTrue(declaresP1, L"the P1 declaration is kept");
				Assert::IsTrue(flagged, L"and carries the not-yet-consumed (C9) flag");
			}
			{
				bool p2Flagged = false;
				for (const ProductFlag& f : ProductFlags())
					p2Flagged = p2Flagged || (f.product == kP2VectorPair && f.input == kP1HalfLuma && f.kind == FlagKind::NotYetConsumed);
				Assert::IsFalse(p2Flagged, L"15b A6: P2 reads P1 through the P1 owner (no NotYetConsumed flag)");
			}
			// BBP-B (L-B4): the matcher reads the P1 matcher pyramid variant; P3's flag names only what still builds its own.
			for (const ProductFlag& f : ProductFlags())
				if (f.product == kP3AnalysisField && f.input == kP1HalfLuma) {
					const std::string note(f.note);
					Assert::IsTrue(note.find("own inner pyramids") == std::string::npos, L"P3 no longer flagged as reading the matcher's own pyramids");
					Assert::IsTrue(note.find("fade-corrected B") != std::string::npos && note.find("RGB structure luma") != std::string::npos
						&& note.find("DV unpack") != std::string::npos && note.find("product.motion_warp") != std::string::npos,
						L"the named exceptions and the visible fallback row");
				}

			// 3. P10c (15b A1): live GPU owner fill (Acquire): its catalog row names the chroma owner fill.
			const ProductRow* c = RowOf(kP10cGrainSplitChroma);
			Assert::IsNotNull(c);
			Assert::AreEqual(std::string("grain split chroma owner fill (Acquire)"), std::string(c->laneProducer),
				L"P10c is served by the grain split chroma owner fill (Acquire)");

			// 4. Consumer-level flags: each names a catalog consumer row; NotRead / ViewIsActual name a DECLARED read of the row,
			// ExternalView names a read the row does NOT declare (B3-Z Z-DECL, lead 2026-11-11; expectation change = WAIVER-B3Z-01, coordinator approved 2026-11-12).
			// AUDIT-R2 F1 (B3-Z Z2): +4 NotRead (782 P1, 781 P1 / P4, 776 P4), +1 view (776 P5), DP/TR P4 item C7 -> D10
			// (expectation change = WAIVER-B3Z-02 (coordinator approved 2026-11-12)).
			size_t cNotRead = 0, cViews = 0, cExt = 0;
			for (const ConsumerFlag& f : ConsumerFlags()) {
				const ConsumerRow* row = nullptr;
				for (const ConsumerRow& r : ConsumerRows())
					if (r.decl.id == f.consumerId)
						row = &r;
				Assert::IsNotNull(row, L"a consumer flag names a catalog consumer row");
				bool declared = false;
				for (size_t k = 0; k < row->decl.count; ++k)
					declared = declared || row->decl.consumes[k].product == f.input;
				Assert::IsTrue(f.item != nullptr);
				// WAIVER-B3Z-02 (coordinator approved 2026-11-12, condition: exact item set, not a C/D prefix): every consumer flag names one of these register items.
				{
					const std::string item(f.item);
					// WAIVER-15D-P16: + "TD" (the debander's temporal-detail read path of coding_evidence, row 23; the item UnwiredConsumers already uses).
					Assert::IsTrue(item == "C9" || item == "C9b" || item == "C10" || item == "C2-cam" || item == "D6-D8" || item == "D8" || item == "D10" || item == "TD",
						L"consumer flag item is in the exact register set {C9, C9b, C10, C2-cam, D6-D8, D8, D10, TD}");
				}
				Assert::IsTrue(f.note != nullptr && f.note[0] != '\0');
				switch (f.kind) {
				case FlagKind::NotRead:
					++cNotRead;
					Assert::IsTrue(declared, L"the flagged read is a declared read of the row");
					break;
				case FlagKind::ViewIsActual:
					++cViews;
					Assert::IsTrue(declared, L"view flag: the declared read exists");
					break;
				case FlagKind::ExternalView:
					++cExt;
					Assert::IsFalse(declared, L"external view: the read is NOT a declaration of the row");
					break;
				default:
					Assert::Fail(L"NotYetConsumed / Reserved are product flags");
				}
			}
			// Detail pulse (id 0) and texture restore (id 1): P10 is flagged not read for both; P11 is now read live (15c C3b);
			// DP's P4 is not read, TR's P4 is a view through the scene group (WAIVER-15C-ROWS, gate-15c-X8-rows0-1-P4: row 1 GRANT, row 0 REFUSED);
			// the held identity read is not flagged.
			size_t dpTr = 0;
			for (const ConsumerFlag& f : ConsumerFlags())
				if ((f.consumerId == kCatalogConsumerIdBase + 0 || f.consumerId == kCatalogConsumerIdBase + 1) && f.kind == FlagKind::NotRead)
					++dpTr;
			// WAIVER-15C-C3B-P11-TESTS: DP/TR P11 NotRead flags removed (5 -> 3: DP P10, DP P4, TR P10).
			// WAIVER-W23-O7-DP-ROW0: DP Row 0 P4 migrated from NotRead (D10) to ViewIsActual (D8) (3 -> 2: DP P10, TR P10).
			// WAIVER-W4-4-CATALOG-TESTS (15c C7 / 15d J4): stale DP/TR P10 declarations and NotRead flags removed (2 -> 0).
			Assert::AreEqual(size_t(0), dpTr, L"DP/TR have no NotRead flags left (read P11, kBandMemo, and P4 view via U7)");
			// WAIVER-B3Z-02 (coordinator approved 2026-11-12): NotRead = DP / TR 6 + producer P1 + matcher P1, P4 + identification P4 = 10.
			// WAIVER-15C-ROWS (gate-15c-X8-rows0-1-P4): TR P4 NotRead -> ViewIsActual, so DP / TR 5 + the four F1 rows = 9.
			// WAIVER-15D-P16: + the debander TD read path's coding_evidence (row 23; P16 now has a producer) = 10.
			// WAIVER-15C-C3B-P11-TESTS: DP/TR P11 live reads remove 2 NotRead flags (10 -> 8).
			// WAIVER-W23-O7-DP-ROW0: DP Row 0 P4 NotRead -> ViewIsActual (8 -> 7).
			// WAIVER-W4-4-CATALOG-TESTS: DP/TR P10 (-2), producer P1 15b A6 (-1), identity P4 O#5 M5 NotRead->ViewIsActual (-1) (7 -> 3).
			// P6-CATALOG (SCO-S-1): chroma from luma's P13 view flag is removed with its declaration (no production caller); NotRead stays 3.
			Assert::AreEqual(size_t(3), cNotRead, L"matcher P1 / P4 + debander P16");
			{
				const ConsumerFlag* deb = ConsumerFlagOf(uint16_t(kCatalogConsumerIdBase + 23), kCodingEvidence);
				Assert::IsTrue(deb && deb->kind == FlagKind::NotRead && std::string(deb->item) == "TD", L"row 23 P16: not read today, item TD");
			}
			const uint16_t idProducer = uint16_t(kCatalogConsumerIdBase + 14), idMatcher = uint16_t(kCatalogConsumerIdBase + 13),
				idIdentity = uint16_t(kCatalogConsumerIdBase + 8);
			Assert::IsNull(ConsumerFlagOf(idProducer, kP1HalfLuma), L"782 P1 now reads through P1 owner (15b A6)");
			for (const ProductId p : { kP1HalfLuma, kP4SourceStats })
				Assert::IsTrue(ConsumerFlagOf(idMatcher, p) && ConsumerFlagOf(idMatcher, p)->kind == FlagKind::NotRead, L"781 P1 / P4 not read");
			Assert::IsTrue(ConsumerFlagOf(idIdentity, kP4SourceStats) && ConsumerFlagOf(idIdentity, kP4SourceStats)->kind == FlagKind::ViewIsActual,
				L"776 P4: view via SourceResolutionMonitor -> SourceIdPipeline.h (O#5 M5)");
			Assert::AreEqual(std::string("D8"), std::string(ConsumerFlagOf(idIdentity, kP4SourceStats)->item), L"776 P4: register item D8");
			Assert::AreEqual(std::string("D8"), std::string(ConsumerFlagOf(idMatcher, kP4SourceStats)->item), L"781 P4: register item D8");
			Assert::IsTrue(ConsumerFlagOf(idIdentity, kP5MonitorTiles) && ConsumerFlagOf(idIdentity, kP5MonitorTiles)->kind == FlagKind::ViewIsActual);
			// WAIVER-15C-ROWS / WAIVER-W23-O7-DP-ROW0: both DP P4 and TR P4 are scene-group views (D8, SceneRestart.h SceneRestartOf).
			const uint16_t idDp = uint16_t(kCatalogConsumerIdBase + 0), idTr = uint16_t(kCatalogConsumerIdBase + 1),
				idCfl = uint16_t(kCatalogConsumerIdBase + 11);
			Assert::IsTrue(ConsumerFlagOf(idDp, kP4SourceStats) && ConsumerFlagOf(idDp, kP4SourceStats)->kind == FlagKind::ViewIsActual, L"DP P4: view");
			Assert::AreEqual(std::string("D8"), std::string(ConsumerFlagOf(idDp, kP4SourceStats)->item), L"DP P4: register item D8");
			Assert::IsTrue(std::string(ConsumerFlagOf(idDp, kP4SourceStats)->note).find("SceneRestart.h SceneRestartOf") != std::string::npos,
				L"DP P4: the view is the scene group (SceneRestartOf)");
			Assert::IsTrue(ConsumerFlagOf(idTr, kP4SourceStats) && ConsumerFlagOf(idTr, kP4SourceStats)->kind == FlagKind::ViewIsActual, L"TR P4: view");
			Assert::AreEqual(std::string("D8"), std::string(ConsumerFlagOf(idTr, kP4SourceStats)->item), L"TR P4: register item D8");
			Assert::IsTrue(std::string(ConsumerFlagOf(idTr, kP4SourceStats)->note).find("SceneRestart.h SceneRestartOf") != std::string::npos,
				L"TR P4: the view is the scene group (SceneRestartOf)");
			// WAIVER-15C-ROWS (gate-15c-X8-row11-P13) had chroma from luma read P13's data as the render-time source pl_frame (view, C9b).
			// P6-CATALOG (SCO-S-1, spec amendment): CflModule has no production caller (placeholder module; ProductCatalogP6Tests scans
			// the sources), so row 11 declares no P13 read and carries no P13 flag (it returns with a renderer call site); row 11 is unwired.
			Assert::IsNull(ConsumerFlagOf(idCfl, kP13SourceRing), L"CfL P13: no flag (no declared P13 read)");
			// WAIVER-15C-ROWS (gate-15c-X8-row2-P3-r2): the debander's declared P3 read is the live matcher field through its Params (view, C9b).
			const uint16_t idDeband = uint16_t(kCatalogConsumerIdBase + 2);
			Assert::IsTrue(ConsumerFlagOf(idDeband, kP3AnalysisField) && ConsumerFlagOf(idDeband, kP3AnalysisField)->kind == FlagKind::ViewIsActual, L"deband P3: view");
			Assert::AreEqual(std::string("C9b"), std::string(ConsumerFlagOf(idDeband, kP3AnalysisField)->item), L"deband P3: register item C9b");
			Assert::IsTrue(std::string(ConsumerFlagOf(idDeband, kP3AnalysisField)->note).find("repair/deband/VpDebander.cpp") != std::string::npos,
				L"deband P3: the note names the file the N1 view rule checks");
			// WAIVER-W4-4-CATALOG-TESTS (15d J4): interpolator (row 9) and sigma-delta (row 4) P3 declared reads carry ViewIsActual naming their reader files.
			const uint16_t idInterp = uint16_t(kCatalogConsumerIdBase + 9), idSigma = uint16_t(kCatalogConsumerIdBase + 4);
			Assert::IsTrue(ConsumerFlagOf(idInterp, kP3AnalysisField) && ConsumerFlagOf(idInterp, kP3AnalysisField)->kind == FlagKind::ViewIsActual, L"interp P3: view");
			Assert::IsTrue(ConsumerFlagOf(idSigma, kP3AnalysisField) && ConsumerFlagOf(idSigma, kP3AnalysisField)->kind == FlagKind::ViewIsActual, L"sigma-delta P3: view");
			// WAIVER-W4-4-CATALOG-TESTS: NotRead 3 + external 7 + views 9 = 19.
			Assert::IsNull(ConsumerFlagOf(idDp, kP11RegionBlockStats), L"DP P11 is read live (no NotRead flag)");
			Assert::IsNull(ConsumerFlagOf(idTr, kP11RegionBlockStats), L"TR P11 is read live (no NotRead flag)");
			const uint16_t idCamFit = uint16_t(VectorDemand::kConsumerIdBase + int(VectorDemand::Consumer::CameraFit));
			Assert::AreEqual(size_t(7), cExt, L"synthesis x4 + DP + TR + adaptive downscale: P3 read at render");
			// P6-CATALOG (SCO-S-1): the CfL P13 view flag is removed (views 9 -> 8; total 19 -> 18 = NotRead 3 + external 7 + views 8).
			Assert::AreEqual(size_t(8), cViews, L"camera fit P2 + identity P5/P4 + DP/TR P4 + deband/interp/sigma-delta P3");
			Assert::AreEqual(size_t(18), ConsumerFlags().size());
			for (const ConsumerFlag& f : ConsumerFlags())
				if (f.kind != FlagKind::NotRead && !(f.consumerId == idIdentity && (f.input == kP5MonitorTiles || f.input == kP4SourceStats))
					&& !((f.consumerId == idDp || f.consumerId == idTr) && f.input == kP4SourceStats)
					&& !(f.consumerId == idCamFit && f.input == kP2VectorPair))
					Assert::IsTrue(f.input == kP3AnalysisField, L"the view / external-view consumer flags are the P3 render-time reads (and cam fit P2, 776 P5/P4, DP/TR P4)");

			// 4b. AUDIT-R2 F1 rule: a read of a product without a producer is never actual, and an unwired row reads nothing.
			const Registry regF1 = SkeletonProducts();
			Assert::IsNull(NoProducerReason(kP10cGrainSplitChroma), L"P10c has a live chroma owner fill (15b A1)");
			// WAIVER-W5-G5-P13: W5-4a wired the live hybrid view/ring GPU owner fill for kP13SourceRing; kTdMemory stays producer-less below.
			Assert::IsNull(NoProducerReason(kP13SourceRing), L"P13 has a live hybrid view/ring GPU owner fill (W5-4a G5)");
			Assert::IsNotNull(NoProducerReason(kTdMemory), L"td.memory: no producer");
			Assert::IsNull(NoProducerReason(kP1HalfLuma), L"P1 has a producer");
			Assert::IsNull(NoProducerReason(kSourceIdentity), L"held state is produced");
			for (const ConsumerRow& r : ConsumerRows()) {
				const std::string actual = ActualReads(r, regF1);
				const size_t notRead = actual.find("not read: ");
				const std::string readPart = actual.substr(0, notRead == std::string::npos ? actual.size() : notRead);
				for (size_t k = 0; k < r.decl.count; ++k) {
					const ProductId p = r.decl.consumes[k].product;
					if (!NoProducerReason(p) && !UnwiredConsumerOf(r.decl.id))
						continue;
					const std::string token = regF1.Get(p).token;
					bool listedAsRead = false;
					for (size_t at = readPart.find(token); at != std::string::npos; at = readPart.find(token, at + 1)) {
						const size_t end = at + token.size();
						const bool boundL = at == 0 || readPart[at - 1] == ' ';
						const bool boundR = end == readPart.size() || readPart[end] == ',' || readPart[end] == ';' || readPart[end] == '@' || readPart[end] == ' ';
						listedAsRead = listedAsRead || (boundL && boundR);
					}
					Assert::IsFalse(listedAsRead, L"a read of a producer-less product / of an unwired row is never actual");
				}
			}
			size_t unwiredFound = 0;
			for (const UnwiredConsumer& u : UnwiredConsumers())
				for (const ConsumerRow& r : ConsumerRows())
					if (r.decl.id == u.consumerId) {
						++unwiredFound;
						const bool isTdFamily = (r.family != nullptr && std::string(r.family).find("temporal detail") != std::string::npos);
						const bool isFaceC = (u.consumerId >= uint16_t(kCatalogConsumerIdBase + 32)
							&& u.consumerId <= uint16_t(kCatalogConsumerIdBase + 36)
							&& u.item != nullptr && std::string(u.item).find("face") != std::string::npos);
						// P6-CATALOG (SCO-S-1): rows 11 and 21 of the placeholder module scaling/chroma_upscale (no production caller).
						const bool isChromaPlaceholder = (u.consumerId == uint16_t(kCatalogConsumerIdBase + 11)
							|| u.consumerId == uint16_t(kCatalogConsumerIdBase + 21))
							&& std::string(r.module).find("VP-V/modules/scaling/chroma_upscale") == 0
							&& u.note != nullptr && std::string(u.note).find("placeholder") != std::string::npos;
						Assert::IsTrue(isTdFamily || isFaceC || isChromaPlaceholder,
							L"the unwired rows are the temporal-detail family, declared FACE-C consumers or the chroma_upscale placeholder rows");
					}
			Assert::AreEqual(UnwiredConsumers().size(), unwiredFound, L"every unwired id names a catalog row");
			Assert::IsNull(ConsumerFlagOf(idCamFit, kP3AnalysisField), L"S10J B-3: camera fit no longer flags kP3AnalysisField");
			const ConsumerFlag* cam = ConsumerFlagOf(idCamFit, kP2VectorPair);
			Assert::IsNotNull(cam);
			Assert::IsTrue(cam->kind == FlagKind::ViewIsActual && std::string(cam->item) == "C2-cam"
				&& std::string(cam->note).find("FlowOf") != std::string::npos
				&& std::string(cam->note).find("SeedFieldOf") != std::string::npos);

			// 5. The flags carry teeth: the NotRead claim is checked against the sources. If DetailPulse / TextureRestore start to reference a
			// skeleton product (any product alias, the product header, the analysis store or the lane producers), the flag is stale and must be
			// removed (C10 / D10 made it true). The other flags (P2 / P2m / P3 -> P1 not yet consumed, P10 -> P13 view, P14g -> P5 view, P7 -> P2
			// external view) stay human-pinned: they are counted and cross-checked against the registry above, but no scan proves them.
			namespace fs = std::filesystem;
			const std::string dir = SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules\\repair\\texture_restore\\";
			// WAIVER-15C-C3B-P11-TESTS + Wave B: DP/TR now live-read kP11RegionBlockStats (VpLaneProducts::P11BandTextures /
			// ExtractP11BandTextures) and kP10GrainSplit / GrainSplit::Gpu::ActiveRect; still-NotRead P4 tokens and all other
			// unconsumed skeleton product refs still trip.
			const std::regex reads("\\bkP4\\w*|SourceStats\\.h|LaneGpuProducts|LaneCpuProducts|\\bLaneProducts\\b|\\bVpLaneProducts\\b(?!::(?:P11BandTextures|ExtractP11BandTextures)\\b)|Products\\.h|FrameAnalysisStore|\\bProductId\\b");
			// The teeth: a real P4 / other unconsumed product ref in DetailPulse / TextureRestore still trips the scan; live P11 reader does not.
			Assert::IsTrue(std::regex_search(std::string("const auto& t = store.Get(kP4SourceStats);"), reads), L"a P4 product alias trips the scan");
			Assert::IsTrue(std::regex_search(std::string("VpLaneProducts::RegionStatsKernel k;"), reads), L"non-P11-band VpLaneProducts references still trip the scan");
			Assert::IsTrue(std::regex_search(std::string("using namespace VpLaneProducts;"), reads), L"using-directive for VpLaneProducts trips the scan");
			Assert::IsFalse(std::regex_search(std::string("auto bt = VpLaneProducts::ExtractP11BandTextures(pin);"), reads), L"live P11 band extraction is exempt");
			for (const char* name : { "DetailPulse.h", "DetailPulse.cpp", "TextureRestore.h", "TextureRestore.cpp" }) {
				const std::string path = dir + name;
				Assert::IsTrue(fs::exists(path), L"the DetailPulse / TextureRestore sources exist where the flag says");
				const std::string text = SettingsTestSupport::ReadFile(path);
				Assert::IsFalse(std::regex_search(text, reads), L"stale NotRead flag: the file now reads an unconsumed skeleton product");
			}

			// 6. The document prints the flags and the actual reads.
			const std::string doc = RenderDoc();
			Assert::IsTrue(doc.find("reads (actual today)") != std::string::npos);
			Assert::IsTrue(doc.find("declared, not yet consumed") != std::string::npos);
			Assert::IsTrue(doc.find("reserved, no producer") != std::string::npos);
			Assert::IsTrue(doc.find("external view (not declared)") != std::string::npos);
			Assert::IsTrue(doc.find("not read: ") != std::string::npos);
			Assert::IsTrue(doc.find("external view: ") != std::string::npos, L"the consumer table prints the undeclared render-time reads");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GeneratedDocRegionMatchesTheCatalog)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GeneratedDocRegionMatchesTheCatalog)
		{
			auto isWriteProductGraphDocEnabled = [](const char* raw) -> bool {
				return raw != nullptr && std::strcmp(raw, "1") == 0;
			};
			// Negative controls: unset, empty, "0", and "false" must NEVER trigger doc regeneration.
			Assert::IsFalse(isWriteProductGraphDocEnabled(nullptr));
			Assert::IsFalse(isWriteProductGraphDocEnabled(""));
			Assert::IsFalse(isWriteProductGraphDocEnabled("0"));
			Assert::IsFalse(isWriteProductGraphDocEnabled("false"));
			Assert::IsTrue(isWriteProductGraphDocEnabled("1"));

			const std::string path = SettingsTestSupport::RepoRoot() + "docs\\design\\product-graph.md";
			const std::string rendered = Normalise(RenderDoc());
			std::string text = Normalise(SettingsTestSupport::ReadFile(path));
			char* rawEnv = nullptr;
			size_t envLen = 0;
			const errno_t envErr = _dupenv_s(&rawEnv, &envLen, "VP_WRITE_PRODUCT_GRAPH_DOC");
			std::unique_ptr<char, decltype(&std::free)> envGuard(rawEnv, &std::free);
			const bool write = (envErr == 0) && isWriteProductGraphDocEnabled(envGuard.get());
			size_t b = text.find(kDocBegin);
			size_t e = text.find(kDocEnd);
			if (write) {
				Assert::IsTrue(b != std::string::npos && e != std::string::npos && e > b,
					L"docs/design/product-graph.md must contain generated region markers before regeneration");
				text = text.substr(0, b) + rendered + text.substr(e + std::string(kDocEnd).size());
				{
					std::ofstream out(path, std::ios::binary | std::ios::trunc);
					out << text;
					out.flush();
					Assert::IsTrue(out.good(), L"failed writing regenerated docs/design/product-graph.md");
				}
				text = Normalise(SettingsTestSupport::ReadFile(path));
				b = text.find(kDocBegin);
				e = text.find(kDocEnd);
			}
			Assert::IsTrue(b != std::string::npos && e != std::string::npos && e > b,
				L"docs/design/product-graph.md has the generated region markers");
			const std::string region = text.substr(b, e + std::string(kDocEnd).size() - b);
			Assert::AreEqual(rendered, region, L"regenerate with VP_WRITE_PRODUCT_GRAPH_DOC=1");
		}

		// FP3 T6 (fp3-spec.md scope 2 + 5; flag kind per integrator ruling 12-05: ViewIsActual): P15 / P15c have a producer (no longer
		// "reserved") and their DECLARED P16 input is actually read through the per-frame CPU summary registry view.
		// RED on 6bd6f7e0e: the rows say "reserved (lane CPU job)" and no P15 -> P16 flag exists.
		TEST_METHOD(QualityPatternNamesItsProducerAndFlagsTheP16SummaryRead)
		{
			for (ProductId p : { kQualityPattern, kQualityPatternCausal }) {
				const ProductRow* row = RowOf(p);
				Assert::IsNotNull(row);
				const std::string producer(row->laneProducer);
				Assert::IsTrue(producer.find("reserved") == std::string::npos, L"the P15 / P15c row is no longer reserved");
				Assert::IsTrue(producer.find("quality_pattern/QualityPatternProducer") != std::string::npos, L"the row names the lane CPU job");
				size_t flags = 0;
				for (const ProductFlag& f : ProductFlags())
					if (f.product == p && f.input == kCodingEvidence) {
						++flags;
						Assert::IsTrue(f.kind == FlagKind::ViewIsActual, L"the declared P16 input is read through a view (the summary registry)");
						Assert::AreEqual(std::string("C9b"), std::string(f.item));
						Assert::IsTrue(std::string(f.note).find("SummaryRegistry") != std::string::npos, L"the note names the registry");
					}
				Assert::AreEqual(size_t(1), flags, L"exactly one P16 flag per frame-role product");
				const ProductDecl& d = SkeletonProducts().Get(p);
				bool declaresP16 = false;
				for (size_t i = 0; i < d.inputCount; ++i)
					declaresP16 = declaresP16 || d.inputs[i].product == kCodingEvidence;
				Assert::IsTrue(declaresP16, L"a view flag sits on a declared input (the P16 pins are kept)");
			}
			// Negative control: the P16 product itself (the owner of the grids) carries no such flag, and its row is unchanged in kind.
			for (const ProductFlag& f : ProductFlags())
				Assert::IsFalse(f.product == kCodingEvidence && f.input == kCodingEvidence);
			Assert::IsNotNull(RowOf(kCodingEvidence));
		}

		TEST_METHOD(NoModuleHeaderDefinesItsOwnProductDescriptor)
		{
			namespace fs = std::filesystem;
			const std::string root = SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules";
			Assert::IsTrue(fs::exists(root));
			const std::regex def("struct\\s+(ProductDecl|ProductInfo)\\b|\\bkProductDecl\\b|\\bkProduct\\b");
			// SA2 (skeleton adoption, GrainNode) retires these two when it merges: the grain split's and the chroma
			// upscale's descriptors read the grain split and are owned by that package.
			const char* const allowed[] = { "\\repair\\grain_split\\grainsplit.h", "\\scaling\\chroma_upscale\\chromacfl.h" };
			size_t scanned = 0;
			std::string offenders;
			for (const fs::directory_entry& e : fs::recursive_directory_iterator(root)) {
				if (!e.is_regular_file())
					continue;
				const std::string ext = Lower(e.path().extension().string());
				if (ext != ".h" && ext != ".cpp")
					continue;
				const std::string path = e.path().string();
				const std::string low = Lower(path);
				if (low.find("\\tests\\") != std::string::npos)
					continue;
				bool skip = false;
				for (const char* a : allowed)
					skip = skip || low.size() >= std::strlen(a) && low.compare(low.size() - std::strlen(a), std::strlen(a), a) == 0;
				++scanned;
				if (skip)
					continue;
				std::istringstream lines(SettingsTestSupport::ReadFile(path));
				std::string line;
				int no = 0;
				while (std::getline(lines, line)) {
					++no;
					const size_t first = line.find_first_not_of(" \t");
					if (first == std::string::npos || line.compare(first, 2, "//") == 0 || line[first] == '*')
						continue;
					if (std::regex_search(line, def))
						offenders += path + ":" + std::to_string(no) + "\n";
				}
			}
			Assert::IsTrue(scanned > 50);
			Assert::AreEqual(std::string(), offenders);
		}

		TEST_METHOD(S10jCameraFitDeclaresOnlyP2AndP2SizeAccountsForEngineLuma)
		{
			const Registry reg = SkeletonProducts();
			const uint16_t idCamFit = uint16_t(VectorDemand::kConsumerIdBase + int(VectorDemand::Consumer::CameraFit));
			const ConsumerRow* camRow = nullptr;
			for (const ConsumerRow& r : ConsumerRows())
				if (r.decl.id == idCamFit)
					camRow = &r;
			Assert::IsNotNull(camRow, L"CameraFit consumer row exists in catalog");
			Assert::AreEqual(size_t(1), size_t(camRow->decl.count), L"S10J B-3: CameraFit declares exactly one input product");
			Assert::AreEqual(int(kP2VectorPair), int(camRow->decl.consumes[0].product), L"S10J B-3: CameraFit declares kP2VectorPair (never kP3AnalysisField)");

			// Negative control: another SourceField consumer (GrainMap) still declares both kP2VectorPair and kP3AnalysisField.
			const ConsumerDecl grainDecl = VectorDemand::DeclarationOf(VectorDemand::Consumer::GrainMap);
			Assert::AreEqual(size_t(2), size_t(grainDecl.count));
			Assert::AreEqual(int(kP3AnalysisField), int(grainDecl.consumes[1].product));

			// S10J B-4: kP2VectorPair declares the retained half-res 8-bit engine-luma plane (AddTerm(p2, 1, 1)), whereas
			// kP2mMatcherPair (matcher fallback pair, no engine-luma retention) carries only the 8x8 flow+cost term.
			for (const Dims& d : { Dims{ 1920, 1080 }, Dims{ 3840, 2160 } })
			{
				const uint64_t p2Bytes = BytesOf(reg.Get(kP2VectorPair).size, d);
				const uint64_t p2mBytes = BytesOf(reg.Get(kP2mMatcherPair).size, d);
				const uint64_t halfLuma8Bytes = CellsAt(d, 1) * 1u;
				Assert::AreEqual(p2mBytes + halfLuma8Bytes, p2Bytes,
					L"S10J B-4: kP2VectorPair size equals flow term plus one shared half-res 8-bit engine-luma plane");
			}
		}
	};
}
