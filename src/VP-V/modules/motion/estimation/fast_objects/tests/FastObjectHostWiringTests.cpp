// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave B: Pure CPU host-wiring & consumer-contract tests for live Fast Objects:
//   * FastObjectSettings (ConfigFromSettings: default OFF, Original pathway forces OFF, storm ceiling clamp)
//   * FastObjectHostConnection (zero-footprint OFF / Original pathway, Skeleton raising demand,
//     live OnSettingsApplied & Release / on->off / VP-V->Original teardown back to 0 B VRAM, Rule 4 status/fallbacks)
//   * Vpv::MotionHost::PopulateInterpolatorFastObjects (strict IsMeasuredValid gating, exact frameIndex match,
//     curved/impulse evaluation, NaN/Inf guards, confidence top-k selection)
//   * TdV2::TdHostConnection fast-object protection mask (IsProtectableTrack rasterization, Clutter/Invalid
//     negative controls, exact frameIndex match, active crop-origin offset, NaN/Inf geometry guards)
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternRecord.h>
#include <VP-V/modules/motion/consumers/FrameInterpolator.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectFallbacks.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectHostConnection.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectSettings.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace FastObjectHostWiringTestsNs
{
	using namespace FastObjects;

	// Distinct non-null host keys (only compared by address).
	const int kHostTagA = 1;
	const int kHostTagB = 2;
	const void* HostKeyA() { return &kHostTagA; }
	const void* HostKeyB() { return &kHostTagB; }

	struct RecordingDemand : public Vpv::Skeleton::IExternalDemand
	{
		struct Declaration
		{
			const void* host = nullptr;
			const void* owner = nullptr;
			std::vector<VpSkeleton::ConsumerDecl> consumers;
			std::string reason;
		};

		uint64_t erasures = 0;
		unsigned long long setPlain = 0;
		unsigned long long setRaising = 0;
		unsigned long long clears = 0;
		unsigned long long memoFor = 0;
		unsigned long long sceneFactsQueries = 0;
		unsigned long long erasureQueries = 0;
		std::vector<Declaration> declarations;
		std::map<const void*, bool> registered;

		unsigned long long TotalCalls() const
		{
			return setPlain + setRaising + clears + memoFor + sceneFactsQueries + erasureQueries;
		}

		void SetExternalDemand(const void* host, const void* owner,
			const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&) override
		{
			++setPlain;
			declarations.push_back(Declaration{ host, owner, consumers, std::string() });
			registered[host] = true;
		}

		void ClearExternalDemand(const void* host, const void*) override
		{
			++clears;
			registered[host] = false;
		}

		void SetRaisingExternalDemand(const void* host, const void* owner,
			const std::vector<VpSkeleton::ConsumerDecl>& consumers,
			const std::vector<VpSkeleton::ProductId>&,
			const std::string& reason) override
		{
			++setRaising;
			declarations.push_back(Declaration{ host, owner, consumers, reason });
			registered[host] = true;
		}

		Vpv::Skeleton::FrameMemo MemoFor(const void*, uint64_t) override
		{
			++memoFor;
			return Vpv::Skeleton::FrameMemo();
		}

		bool SceneFactsOf(const void*, uint64_t, Vpv::Skeleton::SceneFacts& out) const override
		{
			++const_cast<RecordingDemand*>(this)->sceneFactsQueries;
			out = Vpv::Skeleton::SceneFacts();
			out.why = "synthetic empty";
			return false;
		}

		uint64_t ExternalErasures(const void*) const override
		{
			++const_cast<RecordingDemand*>(this)->erasureQueries;
			return erasures;
		}

		bool LastDeclares(VpSkeleton::ProductId p) const
		{
			if (declarations.empty())
				return false;
			for (const VpSkeleton::ConsumerDecl& d : declarations.back().consumers)
				for (size_t k = 0; k < d.count; ++k)
					if (d.consumes[k].product == p)
						return true;
			return false;
		}
	};

	struct EmptyTdProducts : public TdV2::ITdSharedProducts
	{
		bool ReadP15(uint64_t, QualityPattern::Record&, bool&) override { return false; }
		bool ReadP16(uint64_t, VpUnit::CodingEvidence::SummaryEntry&) override { return false; }
		bool ReadFocus(uint64_t, std::vector<uint8_t>&) override { return false; }
		bool ReadFace(uint64_t, std::vector<uint8_t>&) override { return false; }
	};

	struct FallbackRecorder
	{
		unsigned long long totalCalls = 0;
		std::map<std::string, FallbackCatalog::Decision> latest;

		FastObjectHostConnection::FallbackSync Sink()
		{
			return [this](const FallbackCatalog::Decision& d)
			{
				++totalCalls;
				latest[d.id] = d;
			};
		}

		bool IsEngaged(const char* id) const
		{
			const auto it = latest.find(id);
			return it != latest.end() && it->second.engaged;
		}

		bool AnyEngaged() const
		{
			for (const auto& kv : latest)
				if (kv.second.engaged)
					return true;
			return false;
		}
	};

	uint64_t FastObjectsDeclaredVramBytes()
	{
		const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
		for (const auto& kv : snap.heldById)
			if (kv.first == VpSkeleton::kUserFastObjects)
				return kv.second;
		return 0u;
	}

	FastObjectTrack MakeValidLinearTrack(uint32_t id, float cx, float cy, float vx, float vy,
		float radiusPx, float confidence)
	{
		FastObjectTrack trk;
		trk.id = id;
		trk.type = TrajectoryType::LinearGlide;
		trk.state = ValidityState::Valid;
		trk.cx = cx;
		trk.cy = cy;
		trk.vx = vx;
		trk.vy = vy;
		trk.pairSeconds = 1.0f / 60.0f;
		trk.radiusPx = radiusPx;
		trk.confidence = confidence;
		trk.positionMeasured = true;
		trk.posSigmaPx = 1.0f;
		trk.disocclusionCapsule.x0 = cx;
		trk.disocclusionCapsule.y0 = cy;
		trk.disocclusionCapsule.x1 = cx + vx;
		trk.disocclusionCapsule.y1 = cy + vy;
		trk.disocclusionCapsule.radiusPx = radiusPx + 2.0f;
		return trk;
	}

	FastObjectHostConnection::Frame MakeHostFrame(const VpvRenderer::Fields* settings, bool original,
		const void* host, uint64_t seq, Vpv::Skeleton::IExternalDemand* demand,
		FastObjectHostConnection::FallbackSync sink)
	{
		FastObjectHostConnection::Frame f;
		f.settings = settings;
		f.originalPathway = original;
		f.host = host;
		f.seq = seq;
		f.sourceWidth = 1920;
		f.sourceHeight = 1080;
		f.sourceBits = 10;
		f.timestampSec = static_cast<double>(seq) / 60.0;
		f.dtFromPrevSec = 1.0 / 60.0;
		f.demand = demand;
		f.syncFallback = std::move(sink);
		return f;
	}

	size_t CountNonZeroCells(const TdV2::CellMask& mask)
	{
		size_t n = 0;
		for (uint8_t v : mask.cells)
			if (v != 0u)
				++n;
		return n;
	}

	TEST_CLASS(FastObjectHostWiringTests)
	{
	public:
		TEST_METHOD(SettingsDefaultOffAndOriginalPathwayContract)
		{
			VpvRenderer::Fields def;
			Assert::IsFalse(def.fastObjects, L"fast_objects must default to OFF");
			Assert::IsFalse(def.pipelineOriginalPathway);

			const Config cfgDef = ConfigFromSettings(def);
			Assert::IsFalse(cfgDef.enabled, L"ConfigFromSettings must keep fast objects disabled by default");
			Assert::IsFalse(cfgDef.originalPathway);
			Assert::AreEqual(kDefaultStormCeiling, cfgDef.stormCeiling);

			VpvRenderer::Fields onVpv = def;
			onVpv.fastObjects = true;
			onVpv.fastObjectStormCeiling = 6;
			const Config cfgOn = ConfigFromSettings(onVpv);
			Assert::IsTrue(cfgOn.enabled, L"VP-V pathway with fast_objects: on must enable tracker config");
			Assert::IsFalse(cfgOn.originalPathway);
			Assert::AreEqual(6u, cfgOn.stormCeiling);

			// Original pathway MUST force fast objects OFF even when fast_objects == on.
			VpvRenderer::Fields onOrig = onVpv;
			onOrig.pipelineOriginalPathway = true;
			const Config cfgOrig = ConfigFromSettings(onOrig);
			Assert::IsFalse(cfgOrig.enabled, L"Original pathway must force fast objects OFF");
			Assert::IsTrue(cfgOrig.originalPathway);

			// Storm ceiling bounds: [1, kMaxBlobs].
			VpvRenderer::Fields lowClamp = onVpv;
			lowClamp.fastObjectStormCeiling = 0;
			Assert::AreEqual(1u, ConfigFromSettings(lowClamp).stormCeiling);
			lowClamp.fastObjectStormCeiling = -12;
			Assert::AreEqual(1u, ConfigFromSettings(lowClamp).stormCeiling);

			VpvRenderer::Fields highClamp = onVpv;
			highClamp.fastObjectStormCeiling = static_cast<int>(kMaxBlobs) + 99;
			Assert::AreEqual(kMaxBlobs, ConfigFromSettings(highClamp).stormCeiling);
		}

		TEST_METHOD(OffAndOriginalPathwayZeroFootprintWithActiveNegativeControl)
		{
			FastObjectHostConnection hostConn;
			RecordingDemand demand;
			FallbackRecorder fb;
			FastObjectTrackSet ts;

			// 1) Default settings (fast_objects: off) on VP-V.
			VpvRenderer::Fields offFields;
			hostConn.OnFrame(MakeHostFrame(&offFields, false, HostKeyA(), 1u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"OFF must stay inactive");
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes(), L"OFF must allocate 0 B VRAM");
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes(), L"OFF must declare 0 B in VramUsers");
			Assert::AreEqual(0ull, demand.TotalCalls(), L"OFF must make 0 Skeleton demand calls");
			Assert::AreEqual(0ull, fb.totalCalls, L"OFF must emit 0 fallback callbacks");
			Assert::IsTrue(hostConn.StatusShown().empty(), L"OFF must publish empty Ctrl+I status");
			Assert::IsFalse(hostConn.LatestTrackSet(ts));
			Assert::IsFalse(hostConn.TrackSetForFrame(1u, ts));

			// 2) Null settings pointer must exit immediately with zero footprint.
			hostConn.OnFrame(MakeHostFrame(nullptr, false, HostKeyA(), 2u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active());
			Assert::AreEqual(0ull, demand.TotalCalls());
			Assert::AreEqual(0ull, fb.totalCalls);

			// 3) Original pathway with fast_objects: on must ALSO exit immediately with zero footprint.
			VpvRenderer::Fields onFields;
			onFields.fastObjects = true;
			hostConn.OnFrame(MakeHostFrame(&onFields, true, HostKeyA(), 3u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"Original pathway must stay inactive even with fast_objects: on");
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes());
			Assert::AreEqual(0ull, demand.TotalCalls(), L"Original pathway must make 0 Skeleton demand calls");
			Assert::AreEqual(0ull, fb.totalCalls, L"Original pathway must emit 0 fallback callbacks");
			Assert::IsTrue(hostConn.StatusShown().empty(), L"Original pathway must publish empty status");

			// 4) Negative control on the EXACT same host/demand: enable on VP-V -> every observable moves!
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 4u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active(), L"Negative control: VP-V + fast_objects: on must activate");
			Assert::AreEqual(1ull, demand.setRaising, L"Negative control: must declare raising Skeleton demand");
			Assert::IsTrue(demand.registered[HostKeyA()]);
			Assert::AreEqual(size_t(1), demand.declarations.back().consumers.size());
			Assert::AreEqual(static_cast<unsigned int>(FastObjectHostConnection::kConsumerId),
				static_cast<unsigned int>(demand.declarations.back().consumers[0].id));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP1HalfLuma));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP4SourceStats));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP7CameraFit));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP8CameraLabels));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP9CameraSmoothed));
			Assert::IsTrue(demand.LastDeclares(VpSkeleton::kP10gGrainLevel));
			Assert::IsFalse(hostConn.StatusShown().empty(), L"Negative control: active host must publish status");
			Assert::IsTrue(fb.totalCalls > 0ull, L"Negative control: active host must sync fallbacks");
			Assert::IsTrue(fb.IsEngaged(kFallbackGpuId), L"Rule 4: null D3D11 device must surface visible fallback");

			hostConn.Release(fb.Sink());
			Assert::IsFalse(hostConn.Active());
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes());
			Assert::IsFalse(demand.registered[HostKeyA()]);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged(), L"Release must release every previously engaged fallback");
		}

		TEST_METHOD(LiveOnSettingsAppliedAndFullTeardownTransitions)
		{
			FastObjectHostConnection hostConn;
			RecordingDemand demand;
			FallbackRecorder fb;

			VpvRenderer::Fields onFields;
			onFields.fastObjects = true;
			VpvRenderer::Fields offFields;
			offFields.fastObjects = false;

			// Calling OnSettingsApplied while already inactive must be a silent no-op.
			hostConn.OnSettingsApplied(&offFields, false, fb.Sink());
			hostConn.OnSettingsApplied(&onFields, true, fb.Sink());
			Assert::AreEqual(0ull, demand.TotalCalls());
			Assert::AreEqual(0ull, fb.totalCalls);

			// Transition 1: Active -> OnSettingsApplied(on -> off).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 10u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			Assert::AreEqual(1ull, demand.setRaising);
			Assert::IsTrue(fb.IsEngaged(kFallbackGpuId));

			// Still-on VP-V OnSettingsApplied must keep active state intact.
			hostConn.OnSettingsApplied(&onFields, false, fb.Sink());
			Assert::IsTrue(hostConn.Active());
			Assert::AreEqual(0ull, demand.clears);

			// Switch on -> off via OnSettingsApplied (idle/paused seam).
			hostConn.OnSettingsApplied(&offFields, false, fb.Sink());
			Assert::IsFalse(hostConn.Active(), L"OnSettingsApplied(off) must tear down immediately");
			Assert::AreEqual(size_t(0), hostConn.AllocatedVramBytes());
			Assert::AreEqual(uint64_t(0), FastObjectsDeclaredVramBytes());
			Assert::AreEqual(1ull, demand.clears);
			Assert::IsFalse(demand.registered[HostKeyA()]);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged(), L"OnSettingsApplied(off) must release all fallbacks");

			// Transition 2: Active -> OnSettingsApplied(VP-V -> Original).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 11u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			Assert::AreEqual(2ull, demand.setRaising);
			hostConn.OnSettingsApplied(&onFields, true, fb.Sink());
			Assert::IsFalse(hostConn.Active(), L"OnSettingsApplied(Original) must tear down immediately");
			Assert::AreEqual(2ull, demand.clears);
			Assert::IsFalse(demand.registered[HostKeyA()]);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged());

			// Transition 3: Active -> live OnFrame(on -> off).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 12u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			hostConn.OnFrame(MakeHostFrame(&offFields, false, HostKeyA(), 13u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"Live OnFrame(off) must tear down");
			Assert::AreEqual(3ull, demand.clears);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged());

			// Transition 4: Active -> live OnFrame(VP-V -> Original).
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 14u, &demand, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			hostConn.OnFrame(MakeHostFrame(&onFields, true, HostKeyA(), 15u, &demand, fb.Sink()));
			Assert::IsFalse(hostConn.Active(), L"Live OnFrame(Original) must tear down");
			Assert::AreEqual(4ull, demand.clears);
			Assert::IsTrue(hostConn.StatusShown().empty());
			Assert::IsFalse(fb.AnyEngaged());

			// Transition 5: External erasure re-declaration + Release() idempotence.
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 16u, &demand, fb.Sink()));
			const unsigned long long raisesBeforeErase = demand.setRaising;
			demand.erasures += 1u;
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyA(), 17u, &demand, fb.Sink()));
			Assert::AreEqual(raisesBeforeErase + 1ull, demand.setRaising,
				L"Skeleton external erasure bump must trigger re-declaration on next frame");

			const unsigned long long clearsBeforeRelease = demand.clears;
			hostConn.Release(fb.Sink());
			Assert::IsFalse(hostConn.Active());
			Assert::AreEqual(clearsBeforeRelease + 1ull, demand.clears);
			Assert::IsFalse(fb.AnyEngaged());
			// Second Release() must be idempotent (zero extra clears).
			hostConn.Release(fb.Sink());
			Assert::AreEqual(clearsBeforeRelease + 1ull, demand.clears);

			// Transition 6: Missing Skeleton host must surface Rule 4 fallback visibly and tear down cleanly.
			hostConn.OnFrame(MakeHostFrame(&onFields, false, nullptr, 18u, nullptr, fb.Sink()));
			Assert::IsTrue(hostConn.Active());
			Assert::IsTrue(hostConn.StatusShown().find("skeleton unavailable") != std::string::npos,
				L"Rule 4: missing skeleton must be visible in Ctrl+I status");
			Assert::IsTrue(fb.IsEngaged(kFallbackAsyncId),
				L"Rule 4: missing skeleton must engage kFallbackAsyncId visibly");
			hostConn.Release(fb.Sink());
			Assert::IsFalse(hostConn.Active());
			Assert::IsFalse(fb.AnyEngaged());
		}

		TEST_METHOD(PopulateInterpolatorEnforcesIsMeasuredValidOnlyWithNegativeControls)
		{
			// Negative controls: Predicted, Uncertain, Coasting, Invalid, Clutter, and Valid+kCausalMode MUST NEVER be injected!
			{
				FastObjectTrackSet nonValid;
				nonValid.hasFrame = true;
				nonValid.frameIndex = 42u;
				nonValid.count = 6u;

				nonValid.tracks[0] = MakeValidLinearTrack(1u, 100.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[0].state = ValidityState::Predicted;

				nonValid.tracks[1] = MakeValidLinearTrack(2u, 200.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[1].state = ValidityState::Uncertain;

				nonValid.tracks[2] = MakeValidLinearTrack(3u, 300.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[2].state = ValidityState::Coasting;

				nonValid.tracks[3] = MakeValidLinearTrack(4u, 400.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[3].state = ValidityState::Invalid;

				nonValid.tracks[4] = MakeValidLinearTrack(5u, 500.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[4].type = TrajectoryType::Clutter;
				nonValid.tracks[4].state = ValidityState::Invalid;

				nonValid.tracks[5] = MakeValidLinearTrack(6u, 600.0f, 100.0f, 20.0f, 0.0f, 6.0f, 0.95f);
				nonValid.tracks[5].state = ValidityState::Valid;
				nonValid.tracks[5].flags |= TrackFlags::kCausalMode;

				Interpolator::Motion motion;
				motion.fastObjectCount = 3; // verify stale count is always cleared
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&nonValid, 0.5f, motion, 42u);
				Assert::AreEqual(0, motion.fastObjectCount,
					L"Predicted, Uncertain, Coasting, Invalid, Clutter, and causal tracks must NEVER enter Interpolator::Motion");

				// Same-input positive control: clearing kCausalMode on track[5] makes it measured-valid -> injected!
				nonValid.tracks[5].flags &= ~TrackFlags::kCausalMode;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&nonValid, 0.5f, motion, 42u);
				Assert::AreEqual(1, motion.fastObjectCount,
					L"Positive control: promoting track[5] to non-causal Valid must inject exactly 1 region");
				Assert::AreEqual(610.0f, motion.fastObjects[0].posX, 1e-4f);
				Assert::AreEqual(100.0f, motion.fastObjects[0].posY, 1e-4f);
				Assert::AreEqual(-10.0f, motion.fastObjects[0].toPrevX, 1e-4f);
				Assert::AreEqual(10.0f, motion.fastObjects[0].toNextX, 1e-4f);
				Assert::AreEqual(600.0f, motion.fastObjects[0].p0X, 1e-4f);
				Assert::AreEqual(620.0f, motion.fastObjects[0].p1X, 1e-4f);
				Assert::AreEqual(8.0f, motion.fastObjects[0].capRadiusPx, 1e-4f);
			}

			// Ballistic & Impulse exact trajectory evaluation parity with EvaluateTrackPosition.
			{
				FastObjectTrackSet curved;
				curved.hasFrame = true;
				curved.frameIndex = 77u;
				curved.count = 2u;

				// Ballistic track with gravity ay = 1080 px/s^2 over dt = 1/30 s.
				FastObjectTrack bal = MakeValidLinearTrack(10u, 300.0f, 400.0f, 30.0f, -12.0f, 5.0f, 0.90f);
				bal.type = TrajectoryType::Ballistic;
				bal.pairSeconds = 1.0f / 30.0f;
				bal.ay = 1080.0f;
				curved.tracks[0] = bal;

				// Impulse track bouncing at tau = 0.4, vertex (520, 220).
				FastObjectTrack imp = MakeValidLinearTrack(11u, 500.0f, 200.0f, 40.0f, -10.0f, 4.0f, 0.85f);
				imp.type = TrajectoryType::Impulse;
				imp.hasImpulse = true;
				imp.impulseTau = 0.4f;
				imp.impulseX = 520.0f;
				imp.impulseY = 220.0f;
				curved.tracks[1] = imp;

				const float phase = 0.25f;
				Interpolator::Motion motion;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&curved, phase, motion, 77u);
				Assert::AreEqual(2, motion.fastObjectCount);

				float expX = 0.0f, expY = 0.0f;
				EvaluateTrackPosition(bal, phase, expX, expY);
				Assert::AreEqual(expX, motion.fastObjects[0].posX, 1e-4f);
				Assert::AreEqual(expY, motion.fastObjects[0].posY, 1e-4f);
				Assert::AreEqual(bal.cx - expX, motion.fastObjects[0].toPrevX, 1e-4f);
				Assert::AreEqual(bal.cy - expY, motion.fastObjects[0].toPrevY, 1e-4f);
				Assert::AreEqual((bal.cx + bal.vx) - expX, motion.fastObjects[0].toNextX, 1e-4f);
				Assert::AreEqual((bal.cy + bal.vy) - expY, motion.fastObjects[0].toNextY, 1e-4f);

				EvaluateTrackPosition(imp, phase, expX, expY);
				Assert::AreEqual(expX, motion.fastObjects[1].posX, 1e-4f);
				Assert::AreEqual(expY, motion.fastObjects[1].posY, 1e-4f);
			}

			// NaN / Inf / negative radius guards.
			{
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				const float kInf = std::numeric_limits<float>::infinity();
				FastObjectTrackSet bad;
				bad.hasFrame = true;
				bad.frameIndex = 88u;
				bad.count = 6u;
				for (uint32_t i = 0; i < bad.count; ++i)
					bad.tracks[i] = MakeValidLinearTrack(100u + i, 100.0f, 100.0f, 10.0f, 0.0f, 5.0f, 0.9f);
				bad.tracks[0].cx = kNan;
				bad.tracks[1].cy = kInf;
				bad.tracks[2].vx = kNan;
				bad.tracks[3].radiusPx = -2.0f;
				bad.tracks[4].confidence = kNan;
				bad.tracks[5].radiusPx = kInf;

				Interpolator::Motion motion;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&bad, 0.5f, motion, 88u);
				Assert::AreEqual(0, motion.fastObjectCount, L"Non-finite or negative-radius tracks must be rejected");
			}

			// Top-kMaxFastObjects selection by confidence when > 4 valid tracks exist.
			{
				FastObjectTrackSet many;
				many.hasFrame = true;
				many.frameIndex = 99u;
				many.count = 6u;
				const float confs[6] = { 0.40f, 0.92f, 0.55f, 0.88f, 0.97f, 0.76f };
				for (uint32_t i = 0; i < 6u; ++i)
					many.tracks[i] = MakeValidLinearTrack(200u + i, 100.0f * static_cast<float>(i + 1u), 200.0f, 12.0f, 0.0f, 5.0f, confs[i]);

				Interpolator::Motion motion;
				Vpv::MotionHost::PopulateInterpolatorFastObjects(&many, 0.0f, motion, 99u);
				Assert::AreEqual(Interpolator::Motion::kMaxFastObjects, motion.fastObjectCount);
				// Expected winners: indices 1 (x=200, c=0.92), 3 (x=400, c=0.88), 4 (x=500, c=0.97), 5 (x=600, c=0.76).
				// Rejected: index 0 (x=100, c=0.40) and index 2 (x=300, c=0.55).
				for (int k = 0; k < motion.fastObjectCount; ++k)
				{
					Assert::IsTrue(motion.fastObjects[k].p0X != 100.0f && motion.fastObjects[k].p0X != 300.0f,
						L"Lowest-confidence tracks must be displaced when exceeding kMaxFastObjects");
				}
			}
		}

		TEST_METHOD(ExactFrameIndexMatchGuardNeverBorrowsStaleFrame)
		{
			FastObjectTrackSet set;
			set.hasFrame = true;
			set.frameIndex = 100u;
			set.count = 1u;
			set.tracks[0] = MakeValidLinearTrack(1u, 640.0f, 360.0f, 24.0f, -6.0f, 6.0f, 0.95f);

			// 1) PopulateInterpolatorFastObjects must NEVER borrow stale frame N-1 or future N+1.
			Interpolator::Motion motion;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/101u);
			Assert::AreEqual(0, motion.fastObjectCount, L"Interpolator must never borrow stale frame N-1");

			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/99u);
			Assert::AreEqual(0, motion.fastObjectCount, L"Interpolator must never borrow mismatched frame N+1");

			set.hasFrame = false;
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/100u);
			Assert::AreEqual(0, motion.fastObjectCount, L"hasFrame == false must yield 0 regions");
			set.hasFrame = true;

			// Positive control: exact match succeeds.
			Vpv::MotionHost::PopulateInterpolatorFastObjects(&set, 0.5f, motion, /*expectedFrameIndex=*/100u);
			Assert::AreEqual(1, motion.fastObjectCount, L"Positive control: exact frameIndex match must populate");

			// 2) FastObjectHostConnection::TrackSetForFrame rejects frame 0 and mismatched frames.
			FastObjectHostConnection hostConn;
			RecordingDemand demand;
			FallbackRecorder fb;
			VpvRenderer::Fields onFields;
			onFields.fastObjects = true;
			hostConn.OnFrame(MakeHostFrame(&onFields, false, HostKeyB(), 50u, &demand, fb.Sink()));
			FastObjectTrackSet out;
			Assert::IsFalse(hostConn.TrackSetForFrame(0u, out));
			Assert::IsFalse(hostConn.TrackSetForFrame(49u, out), L"Must never borrow stale N-1 snapshot");
			hostConn.Release(fb.Sink());

			// 3) TdHostConnection must NEVER rasterize stale frame N-1 tracks onto frame N.
			TdV2::TdHostConnection td;
			RecordingDemand tdDemand;
			EmptyTdProducts tdProducts;
			VpvRenderer::Fields tdFields;
			tdFields.temporalDetail = "on";

			TdV2::TdHostConnection::Frame tdFrame;
			tdFrame.settings = &tdFields;
			tdFrame.originalPathway = false;
			tdFrame.host = HostKeyB();
			tdFrame.seq = 101u;
			tdFrame.width = 1920;
			tdFrame.height = 1080;
			tdFrame.timeUs = 101 * 16667;
			tdFrame.demand = &tdDemand;
			tdFrame.products = &tdProducts;
			tdFrame.fastObjects = &set; // frameIndex == 100 != seq 101!

			td.OnFrame(tdFrame);
			Assert::IsFalse(td.LastInput().hasFastObjectMask,
				L"TD must never rasterize stale N-1 fast-object tracks onto frame N");
			Assert::IsNull(td.LastInput().FastObjectMaskCells());

			// Same-input positive control: exact match frameIndex == 101 rasterizes protection mask!
			set.frameIndex = 101u;
			td.OnFrame(tdFrame);
			Assert::IsTrue(td.LastInput().hasFastObjectMask,
				L"Positive control: exact frameIndex match must rasterize TD protection mask");
			Assert::IsNotNull(td.LastInput().FastObjectMaskCells());
			Assert::IsTrue(CountNonZeroCells(td.LastInput().fastObjectMask) > 0u);
			td.Release();
		}

		TEST_METHOD(TdHostConnectionProtectableMaskRasterizationAndClutterNegativeControl)
		{
			TdV2::TdHostConnection td;
			RecordingDemand demand;
			EmptyTdProducts products;
			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";

			auto runWithTrack = [&](uint64_t seq, const FastObjectTrack& trk)
			{
				FastObjectTrackSet set;
				set.hasFrame = true;
				set.frameIndex = seq;
				set.count = 1u;
				set.tracks[0] = trk;

				TdV2::TdHostConnection::Frame f;
				f.settings = &fields;
				f.originalPathway = false;
				f.host = HostKeyA();
				f.seq = seq;
				f.width = 1920;
				f.height = 1080;
				f.timeUs = static_cast<int64_t>(seq) * 16667;
				f.demand = &demand;
				f.products = &products;
				f.fastObjects = &set;
				td.OnFrame(f);
			};

			// Positive controls: EVERY protectable state (Valid, Predicted, Uncertain, Coasting) must protect ball cells!
			const ValidityState protectableStates[4] = {
				ValidityState::Valid,
				ValidityState::Predicted,
				ValidityState::Uncertain,
				ValidityState::Coasting
			};
			const int cellEdge = static_cast<int>(QualityPattern::kBlockGridCellEdge);
			const float ballX = 640.0f;
			const float ballY = 360.0f;
			const int expectedCellX = static_cast<int>(ballX) / cellEdge;
			const int expectedCellY = static_cast<int>(ballY) / cellEdge;

			for (int i = 0; i < 4; ++i)
			{
				FastObjectTrack trk = MakeValidLinearTrack(static_cast<uint32_t>(i + 1), ballX, ballY, 32.0f, 0.0f, 6.0f, 0.7f);
				trk.state = protectableStates[i];
				if (protectableStates[i] != ValidityState::Valid)
					trk.disocclusionCapsule = Capsule{}; // non-Valid tracks carry no swept capsule (zero-vector contract)
				Assert::IsTrue(IsProtectableTrack(trk));

				runWithTrack(static_cast<uint64_t>(200 + i), trk);
				Assert::IsTrue(td.LastInput().hasFastObjectMask,
					L"Valid/Predicted/Uncertain/Coasting tracks must produce TD protection mask");
				const TdV2::CellMask& mask = td.LastInput().fastObjectMask;
				Assert::IsTrue(mask.Valid());
				const size_t ballIdx = static_cast<size_t>(expectedCellY) * static_cast<size_t>(mask.cellsW) + static_cast<size_t>(expectedCellX);
				Assert::AreEqual(1, static_cast<int>(mask.cells[ballIdx]), L"Ball center cell must be protected");
				Assert::AreEqual(0, static_cast<int>(mask.cells[0]), L"Far top-left background cell must stay unprotected");
				Assert::IsTrue(td.StandIns().IsActive(TdV2::StandInKind::FastObjectMaskActive),
					L"FastObjectMaskActive stand-in must be visibly engaged");
				Assert::IsTrue(td.StatusShown().find("fast objects:") != std::string::npos,
					L"TD Ctrl+I status must report protected fast-object cell count");
			}

			// Uncertainty dilation: larger posSigmaPx must protect strictly more cells around the ball.
			FastObjectTrack tight = MakeValidLinearTrack(10u, ballX, ballY, 0.0f, 0.0f, 4.0f, 0.6f);
			tight.state = ValidityState::Coasting;
			tight.disocclusionCapsule = Capsule{};
			tight.posSigmaPx = 0.0f;
			runWithTrack(210u, tight);
			const size_t tightCells = CountNonZeroCells(td.LastInput().fastObjectMask);

			FastObjectTrack wide = tight;
			wide.posSigmaPx = 24.0f; // 3*24 = 72 px extra dilation
			runWithTrack(211u, wide);
			const size_t wideCells = CountNonZeroCells(td.LastInput().fastObjectMask);
			Assert::IsTrue(wideCells > tightCells,
				L"Larger position uncertainty posSigmaPx must expand TD protection footprint");

			// Negative controls: Clutter (even if state == Valid!) and Invalid MUST NEVER be protected!
			FastObjectTrack clutter = MakeValidLinearTrack(20u, ballX, ballY, 20.0f, 0.0f, 6.0f, 0.9f);
			clutter.type = TrajectoryType::Clutter;
			clutter.state = ValidityState::Valid;
			Assert::IsFalse(IsProtectableTrack(clutter));
			runWithTrack(220u, clutter);
			Assert::IsFalse(td.LastInput().hasFastObjectMask, L"Clutter must NEVER generate TD protection mask");
			Assert::IsFalse(td.StandIns().IsActive(TdV2::StandInKind::FastObjectMaskActive));
			Assert::IsTrue(td.StatusShown().find("fast objects:") == std::string::npos);

			FastObjectTrack invalid = MakeValidLinearTrack(21u, ballX, ballY, 20.0f, 0.0f, 6.0f, 0.9f);
			invalid.state = ValidityState::Invalid;
			Assert::IsFalse(IsProtectableTrack(invalid));
			runWithTrack(221u, invalid);
			Assert::IsFalse(td.LastInput().hasFastObjectMask, L"Invalid tracks must NEVER generate TD protection mask");

			td.Release();
		}

		TEST_METHOD(TdHostConnectionCropOriginOffsetAndNonFiniteGeometryGuards)
		{
			TdV2::TdHostConnection td;
			RecordingDemand demand;
			EmptyTdProducts products;
			VpvRenderer::Fields fields;
			fields.temporalDetail = "on";

			const int cellEdge = static_cast<int>(QualityPattern::kBlockGridCellEdge);

			auto runCropped = [&](uint64_t seq, const FastObjectTrackSet& set,
				int deliveredW, int deliveredH, float cropOriginX, float cropOriginY)
			{
				TdV2::TdHostConnection::Frame f;
				f.settings = &fields;
				f.originalPathway = false;
				f.host = HostKeyA();
				f.seq = seq;
				f.width = deliveredW;
				f.height = deliveredH;
				f.sourceWidth = 1920;
				f.sourceHeight = 1080;
				f.cropOriginX = cropOriginX;
				f.cropOriginY = cropOriginY;
				f.timeUs = static_cast<int64_t>(seq) * 16667;
				f.demand = &demand;
				f.products = &products;
				f.fastObjects = &set;
				td.OnFrame(f);
			};

			// 1) Active crop-origin translation: full-source ball at (640, 400) with crop origin (320, 160)
			//    must land at crop-relative (320, 240), NOT at un-offset (640, 400)!
			{
				FastObjectTrackSet set;
				set.hasFrame = true;
				set.frameIndex = 300u;
				set.count = 1u;
				set.tracks[0] = MakeValidLinearTrack(1u, 640.0f, 400.0f, 0.0f, 0.0f, 6.0f, 0.95f);
				set.tracks[0].posSigmaPx = 0.5f;

				runCropped(300u, set, 1280, 720, 320.0f, 160.0f);
				Assert::IsTrue(td.LastInput().hasFastObjectMask);
				const TdV2::CellMask& mask = td.LastInput().fastObjectMask;
				const int relCx = static_cast<int>(640.0f - 320.0f) / cellEdge;
				const int relCy = static_cast<int>(400.0f - 160.0f) / cellEdge;
				const int rawCx = static_cast<int>(640.0f) / cellEdge;
				const int rawCy = static_cast<int>(400.0f) / cellEdge;
				Assert::AreEqual(1, static_cast<int>(mask.cells[static_cast<size_t>(relCy) * mask.cellsW + relCx]),
					L"Crop-relative ball cell must be protected");
				Assert::AreEqual(0, static_cast<int>(mask.cells[static_cast<size_t>(rawCy) * mask.cellsW + rawCx]),
					L"Un-offset full-frame cell must NOT be protected when cropOrigin is non-zero");

				// Negative control: ball sitting inside the cropped-out top-left bar (48, 48) -> 0 cells in delivered crop.
				FastObjectTrackSet outside;
				outside.hasFrame = true;
				outside.frameIndex = 301u;
				outside.count = 1u;
				outside.tracks[0] = MakeValidLinearTrack(2u, 48.0f, 48.0f, 0.0f, 0.0f, 5.0f, 0.9f);
				outside.tracks[0].posSigmaPx = 0.5f;
				runCropped(301u, outside, 1280, 720, 320.0f, 160.0f);
				Assert::IsFalse(td.LastInput().hasFastObjectMask,
					L"Ball entirely outside active crop must mark 0 cells inside delivered crop");
			}

			// 2) NaN / Inf geometry guards: non-finite core track fields must be cleanly skipped with zero crash.
			{
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				const float kInf = std::numeric_limits<float>::infinity();
				FastObjectTrackSet nanSet;
				nanSet.hasFrame = true;
				nanSet.frameIndex = 310u;
				nanSet.count = 5u;
				for (uint32_t i = 0; i < nanSet.count; ++i)
					nanSet.tracks[i] = MakeValidLinearTrack(50u + i, 500.0f, 300.0f, 0.0f, 0.0f, 6.0f, 0.9f);
				nanSet.tracks[0].cx = kNan;
				nanSet.tracks[1].cy = kInf;
				nanSet.tracks[2].radiusPx = kNan;
				nanSet.tracks[3].posSigmaPx = kInf;
				nanSet.tracks[4].hasImpulse = true;
				nanSet.tracks[4].impulseX = kNan;
				nanSet.tracks[4].impulseY = 250.0f;

				runCropped(310u, nanSet, 1920, 1080, 0.0f, 0.0f);
				Assert::IsFalse(td.LastInput().hasFastObjectMask,
					L"All tracks with non-finite core/impulse geometry must be safely skipped");
			}

			// 3) Track with valid disc + NaN capsule ignores bad capsule safely and still protects valid ball disc;
			//    NaN cropOrigin falls back cleanly to 0.0f.
			{
				const float kNan = std::numeric_limits<float>::quiet_NaN();
				FastObjectTrackSet partial;
				partial.hasFrame = true;
				partial.frameIndex = 311u;
				partial.count = 1u;
				partial.tracks[0] = MakeValidLinearTrack(60u, 320.0f, 240.0f, 0.0f, 0.0f, 6.0f, 0.9f);
				partial.tracks[0].disocclusionCapsule.x1 = kNan;

				runCropped(311u, partial, 1920, 1080, kNan, kNan);
				Assert::IsTrue(td.LastInput().hasFastObjectMask,
					L"Valid ball disc must still be protected when capsule or cropOrigin is NaN");
				const TdV2::CellMask& mask = td.LastInput().fastObjectMask;
				const int cx = 320 / cellEdge;
				const int cy = 240 / cellEdge;
				Assert::AreEqual(1, static_cast<int>(mask.cells[static_cast<size_t>(cy) * mask.cellsW + cx]));
			}

			td.Release();
		}
	};
}
