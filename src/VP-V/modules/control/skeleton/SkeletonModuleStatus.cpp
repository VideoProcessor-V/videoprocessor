// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// SkeletonModule Section 13: Status Reporting, Commands, Query & Registration
#include <pch.h>
#include "SkeletonModuleInternal.h"

namespace Vpv
{
	namespace Skeleton
	{
		// 13. Status Reporting, Commands, Query & Module Registration
		// =========================================================================
		// Render thread: rebuilds the cached text the other threads read (every frame at first and while
		// something changes, then every kRefreshEvery frames).
		void SkeletonModule::Refresh(HostState& st)
		{
			const std::shared_ptr<Bundle> b = std::atomic_load(&st.bundle);
			const bool hasBundle = b != nullptr;
			const uint8_t queueWired = CurrentQueue(st.host).wired;
			const uint64_t queueKey = (uint64_t(st.queueFed.laneLead) << 40) | (uint64_t(st.queueUsed.laneLead) << 32) | (uint64_t(st.queueFed.renderAhead) << 24) |
				(uint64_t(st.queueUsed.renderAhead) << 16) | (st.starveEvents & 0xFFFFu);
			// U7-accuracy Q5 / K#10: evaluate cut veto state as an enum before `due` (zero heap allocations when !due).
			const SceneVetoCode vetoCode = SceneVetoOffCode(st.host);
			const bool noGrid = st.sceneNoGrid.load(std::memory_order_relaxed) != 0;   // the no-grid decision engages at once too
			const uint64_t sceneRunMisses = st.sceneRunRebuilt.load(std::memory_order_relaxed) + st.sceneRunReduced.load(std::memory_order_relaxed);
			const uint64_t provisionalCutWithdrawn = st.sceneProvisionalCutWithdrawn.load(std::memory_order_relaxed);
			const uint64_t extSealMisses = b ? b->lane.ExternalSealMisses() : 0u;
			const bool bundleChanged = b && b->epoch != st.shownBundleEpoch;
			const bool liveDriven = st.entranceLiveDriven.load(std::memory_order_acquire);
			const VpSkeleton::OverloadStep overloadStep = st.overload.State().step;
			const bool overloadFillMoved = st.overload.FillLine() != st.shownOverloadFillLine;
			const VpWarmupReaper::RetireState warmupRetireState =
				VpWarmupReaper::RetireStatusForHost(st.host, st.warmupOwnerId);
			const uint64_t warmupRetireKey =
				(static_cast<uint64_t>(warmupRetireState.pending) << 32) ^ warmupRetireState.overdue;
			const bool due = st.frames <= kEarlyRefreshFrames || st.frames % kRefreshEvery == 1 || st.waiting != st.shownWaiting ||
				hasBundle != st.shownBundle || queueWired != st.shownQueueWired || queueKey != st.shownQueueKey || vetoCode != st.shownVetoOff ||
				noGrid != st.shownNoGrid || sceneRunMisses != st.shownSceneRunMisses ||
				provisionalCutWithdrawn != st.shownProvisionalCutWithdrawn || extSealMisses != st.shownExternalSealMisses ||
				bundleChanged || liveDriven != st.shownEntranceLiveDriven ||
				overloadStep != st.shownOverloadStep || overloadFillMoved || warmupRetireKey != st.shownWarmupRetireKey;
			if (!due)
				return;
			st.shownExternalSealMisses = extSealMisses;
			if (bundleChanged)
			{
				st.shownBundleEpoch = b->epoch;
				st.shownDefStale = 0;
				st.shownLightPending = 0;
			}
			st.shownWarmupRetireKey = warmupRetireKey;
			st.shownVetoOff = vetoCode;
			const std::string vetoOff(SceneVetoOffText(vetoCode));
			st.shownNoGrid = noGrid;
			st.shownSceneRunMisses = sceneRunMisses;
			st.shownProvisionalCutWithdrawn = provisionalCutWithdrawn;
			st.shownEntranceLiveDriven = liveDriven;
			st.shownOverloadStep = overloadStep;
			st.shownOverloadFillLine = st.overload.FillLine();
			st.shownQueueKey = queueKey;
			st.shownQueueWired = queueWired;
			st.shownWaiting = st.waiting;
			st.shownBundle = hasBundle;

			std::vector<std::string> fb;
			std::vector<std::string> full;
			auto deltaSince = [](uint64_t cur, uint64_t& prev) {
				const uint64_t d = (cur >= prev) ? (cur - prev) : cur;
				prev = cur;
				return d;
			};
			auto addDecision = [&fb](const FallbackCatalog::Decision& d) {
				if (d.engaged)
					fb.push_back(d.id + ": " + d.reason);
			};
			addDecision(FallbackCatalog::SkeletonLane(st.waiting));
			const VpSkeleton::OverloadState& ovState = st.overload.State();
			const std::string overloadLine = ovState.line != nullptr ? std::string(ovState.line) : std::string("overload: none");
			addDecision(FallbackCatalog::SkeletonOverload(ovState.step != VpSkeleton::OverloadStep::None, overloadLine));
			std::string problems;
			for (const std::string& p : st.settings.laneProblems)
				problems += (problems.empty() ? "" : "; ") + p;
			addDecision(FallbackCatalog::SkeletonKeys(problems));
			if (st.settings.FaceWanted() || !FaceMask::RetireNote().empty())   // brief C: face.mask registration / detector state; also while a retire is pending
			{
				const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&st.face);
				addDecision(FaceMask::StatusDecision(st.settings.FaceWanted(), fp.get(), st.faceRegistered, false, st.faceRegistrationWhy));
			}
			const std::string warmupRetire = VpWarmupReaper::FormatRetireNote(warmupRetireState);
			if (!warmupRetire.empty())
				addDecision(VpWarmupReaper::MakeRetireFallbackDecision(warmupRetireState));
			addDecision(QueueDecision(queueWired));   // visible: the record histories sit at their floors until the queue is delivered
			{
				// The live queue feed (owner decision 2026-11-07): a feed above the ring-slot budget is capped, and a lane lead that fell below its
				// best is a visible queue starve (look-ahead products reduced, if the graph has any).
				std::string cap;
				if (st.queueFed.renderAhead > st.queueUsed.renderAhead)
					cap = "render-ahead depth capped at " + std::to_string(unsigned(st.queueUsed.renderAhead)) + " frame(s) (queue holds " +
						std::to_string(unsigned(st.queueFed.renderAhead)) + "; ring slot budget)";
				if (st.queueFed.laneLead > st.queueUsed.laneLead)
					cap += std::string(cap.empty() ? "" : "; ") + "lane lead capped at " + std::to_string(unsigned(st.queueUsed.laneLead)) +
						" frame(s) (queue holds " + std::to_string(unsigned(st.queueFed.laneLead)) + "; ring slot budget)";
				addDecision(FallbackCatalog::SkeletonLaneLeadCapped(cap));
				if (st.queueFed.wired & QueueShape::kLaneLead)
					addDecision(FallbackCatalog::SkeletonQueueStarve(st.queueUsed.laneLead, st.leadPeak, st.starveReduced, st.starveEvents));
				// S5: until the host delivers presentation facts the regulator's slack is derived from the render time.
				addDecision(FallbackCatalog::SkeletonRegulatorInput(hasBundle && !st.timing.measured, st.timing.noted, st.timing.lastNotedMs));
				addDecision(FallbackCatalog::SkeletonVramKnown((hasBundle && (st.settings.lane.mode == LaneSettings::Mode::On || (!st.laneRaise.empty() && st.raisedWantsGpu))) ? std::string(VpSkeleton::KnownUndeclaredVramUsers()) : std::string()));   // MV7 standing gap
				addDecision(FallbackCatalog::SkeletonEngineFeed(st.feedNeeded && st.engine == nullptr));   // SK-W stage D: P2m / P3 cannot be published
				{
					// Z3 (N#5): visible fallback whenever ahead P3 or P2 entries were overwritten or abandoned before publish.
					const std::shared_ptr<P2LaneFeed> p2f = std::atomic_load(&st.p2Feed);
					const uint64_t p2Epoch = p2f ? p2f->epoch : 0u;
					if (p2Epoch != st.shownP2FeedEpoch)
					{
						st.shownP2FeedEpoch = p2Epoch;
						st.shownP2Overwritten = 0;
					}
					const P2LaneFeed::Counters p2c = p2f ? p2f->Read() : P2LaneFeed::Counters();
					const uint64_t dFeedOv = deltaSince(st.feed.overwritten, st.shownFeedOverwritten);
					const uint64_t dFeedAb = deltaSince(st.feed.abandoned, st.shownFeedAbandoned);
					const uint64_t dP2Ov = deltaSince(p2c.overwritten, st.shownP2Overwritten);
					std::string aheadWhy;
					if (dFeedOv > 0)
						aheadWhy += (aheadWhy.empty() ? "" : "; ") + std::to_string(dFeedOv) + " ahead P3 field(s) overwritten before publish (since last refresh)";
					if (dFeedAb > 0)
						aheadWhy += (aheadWhy.empty() ? "" : "; ") + std::to_string(dFeedAb) + " ahead P3 field(s) abandoned (since last refresh)";
					if (dP2Ov > 0)
						aheadWhy += (aheadWhy.empty() ? "" : "; ") + std::to_string(dP2Ov) + " ahead P2 pair(s) overwritten before publish (since last refresh)";
					addDecision(FallbackCatalog::MotionFieldAhead(!aheadWhy.empty(), aheadWhy));
				}
				addDecision(FallbackCatalog::SkeletonSceneVeto(vetoOff));   // U7-accuracy Q5: the cut veto's reach, never silent
				{
					const uint64_t curNoGrid = st.sceneNoGrid.load(std::memory_order_relaxed);
					const uint64_t dNoGrid = deltaSince(curNoGrid, st.shownSceneNoGridCount);
					addDecision(FallbackCatalog::SkeletonSceneNoGrid(dNoGrid));   // U7 v2 no-grid fallback (cumulative in "Skeleton scene:")
				}
				// MV7 guard: a module that holds video memory is active but declared none of it: visible, never silent.
				addDecision(FallbackCatalog::SkeletonVramUsers(VpSkeleton::UnpopulatedUserNames(VpSkeleton::VramUsers::Instance().Take().unpopulated)));
			}
			// The GPU products (70b G5): shadow and "no render device" have no dispatcher and say so.
			const SkeletonGpuDispatcher* gd = st.dispatcher.get();
			const bool shadow = st.settings.lane.mode == LaneSettings::Mode::Shadow;
			addDecision(FallbackCatalog::SkeletonGpuShadow(shadow));
			addDecision(FallbackCatalog::SkeletonGpuDevice(!shadow && gd == nullptr && (st.laneRaise.empty() || st.raisedWantsGpu)));   // 15c-c8 + W23-4p: CPU-only raise has no GPU products by design; GPU raise requires a render device
			if (st.sealLateHook)
				fb.push_back("skeleton_lane: switched on after the first frame; the lane binds the shared seal at the next source era");
			if (!st.cardNote.empty())
				fb.push_back("skeleton_lane: " + st.cardNote + "; the tier plan assumes none");
			// W21-1: a valid DV frame whose 12-bit plane could not be allocated used the 10-bit tap (the one reachable refusal; IsValid()
			// implies the 12-bit law, DvTunnelTapLaw.h). Never silent.
			const uint64_t dvRefused = VpFrameAnalysis::DvTapRefusals();   // KEEP STICKY: exact contract tested by SkeletonDvTapLineTests
			if (dvRefused != 0)
				fb.push_back("skeleton_lane: analysis tap: 10-bit (DV 12-bit tap refused: " + std::to_string(dvRefused) +
					" frame(s), no memory for the 12-bit plane)");
			const uint64_t evicted = st.pendingEvicted.load(std::memory_order_relaxed);
			const uint64_t dEvicted = deltaSince(evicted, st.shownPendingEvicted);
			const uint64_t lost = st.dropsLost.load(std::memory_order_relaxed);   // KEEP STICKY: permanent data loss
			if (dEvicted != 0)
				fb.push_back("skeleton_lane: " + std::to_string(dEvicted) + " source frame(s) since last refresh (" +
					std::to_string(evicted) + " total) arrived before the lane graph or in another size and were not analysed");
			const uint64_t inferred = st.dropsInferred.load(std::memory_order_relaxed);
			const uint64_t dInferred = deltaSince(inferred, st.shownDropsInferred);
			if (dInferred != 0)
				fb.push_back("skeleton_lane: " + std::to_string(dInferred) + " dropped frame(s) since last refresh (" +
					std::to_string(inferred) + " total) were taken as consecutive sequences before the surviving frame (backlog flush)");
			if (lost != 0)
				fb.push_back("skeleton_lane: " + std::to_string(lost) + " queue drop(s) could not be reported to the lane");
			const unsigned long long faults = Faults().load(std::memory_order_relaxed);   // KEEP STICKY: callback exception
			if (faults != 0)
				fb.push_back("skeleton_fault: " + std::to_string(faults) + " skeleton callback exception(s) contained; analysis may be incomplete");
			uint64_t curDefStale = 0;
			uint64_t curLightPending = 0;

			std::string line;
			// 15c-c8: a raised lane says by whom on Ctrl+I ("analysis lane on (demand: LED drive) ..."), and the store raised with it too.
			const std::string mode = !st.laneRaise.empty() ? "on (demand: " + st.laneRaise + ")" :
				st.settings.lane.mode == LaneSettings::Mode::Shadow ? std::string("shadow") : std::string("on");
			std::string storeDemand;
			const bool storeRaised = VpFrameAnalysis::SourceFrameTap::StoreRaisedByDemand(st.host) &&
				VpFrameAnalysis::SourceFrameTap::StoreDemanded(st.host, &storeDemand);
			if (b)
			{
				const AnalysisLane& lane = b->lane;
				for (const FallbackCatalog::Decision& d : lane.Fallbacks())
					addDecision(d);
				for (const FallbackCatalog::Decision& d : b->memo->Decisions())
					addDecision(d);   // B1 G5: "skeleton acquire <product>" (cause, frame) while a product is not served
				// FP3-FBCOV: the frame-role producers (P15) are not kernels of the dispatcher; their lead reduction is shown here (no P15 node = no entry).
				for (const std::unique_ptr<VpSkeleton::ILaneProducer>* p : { &b->qualityP15, &b->qualityP15c })
					if (const QualityPattern::QualityPatternProducer* q = dynamic_cast<const QualityPattern::QualityPatternProducer*>(p->get()))
						for (const FallbackCatalog::Decision& d : q->Fallbacks())
							addDecision(d);
				addDecision(FocusMap::StatusDecision(b->focusStats.get(), b->focusRegistered, b->focusRegistrationWhy));   // L-FOCUS: registration + retention
				addDecision(FallbackCatalog::SkeletonGpuMemory(st.gpuMemoryNote));
				if (gd != nullptr && st.gpuMemoryNote.empty())
				{
					const bool gap = st.settings.gpuGap == GpuGapMode::AfterRender;
					addDecision(FallbackCatalog::SkeletonGpuLive(!liveDriven));   // W23-4p (G6): released once Entrance drives RunDeferredLive
					const AnalysisLane::DeferredReport defTotals = lane.DeferredTotals();
					curDefStale = defTotals.stale;
					const uint64_t dDefStale = deltaSince(curDefStale, st.shownDefStale);
					if (defTotals.failed > 0 || dDefStale > 0)   // failed stays STICKY; stale releases once recovered
						fb.push_back("skeleton_gpu_live: Entrance deferred live fill had " + std::to_string(defTotals.failed) +
							" failure(s) and " + std::to_string(dDefStale) + " stale drop(s) since last refresh (" +
							std::to_string(curDefStale) + " total stale)");
					addDecision(FallbackCatalog::SkeletonGpuGapAhead(gap));
					addDecision(FallbackCatalog::SkeletonGpuGapOff(!gap));
					addDecision(FallbackCatalog::SkeletonTapSource(Vpv::TapSource::Status(st.tapCounters, TapRingStats(st.host))));
					const bool chromaRingActive = st.settings.TapRingWanted() &&
						st.chromaAheadActive.load(std::memory_order_acquire);
					addDecision(FallbackCatalog::SkeletonGpuChroma(!chromaRingActive));   // SEAM-18: released when P13 chroma ahead is active
					curLightPending = b->lightPendingAsNone.load(std::memory_order_relaxed);
					const uint64_t dLightPending = deltaSince(curLightPending, st.shownLightPending);
					addDecision(FallbackCatalog::SkeletonGpuLightPending(dLightPending));   // A2: cumulative printed in `full` below
					// Item 6: skeleton_gpu_failed stays STICKY until dispatcher recreate/release:
					addDecision(FallbackCatalog::SkeletonGpuFailed(gd->Stats().failures, gd->LastError()));
					// The governor's tier decision: a GPU product whose lane ring did not fit is made in the render only.
					std::string shed;
					if (const std::shared_ptr<VpSkeleton::LaneState> ls = lane.State())
					{
						shed = FormatGpuShedSummary(*b, *ls);
					}
					addDecision(FallbackCatalog::SkeletonGpuShed(shed));
					// The dispatcher's own list already carries every kernel's (storage Compact/Full, P11 without bands, P12
					// frame-level, display facts: defaults, smoothing reset) and the products it could not allocate.
					for (const FallbackCatalog::Decision& d : gd->Fallbacks())
						addDecision(d);
				}
				const std::shared_ptr<VpSkeleton::LaneState> laneState = lane.State();
				if (laneState)
					addDecision(SkeletonModule::HistoryCapDecision(laneState->graph, b->configuredPeriodMs));
				full = lane.StatusLines();
				if (!st.laneRaise.empty() && !full.empty() && full[0] == "Analysis lane: on")
					full[0] += " (demand: " + st.laneRaise + "; analysis_lane = " +
						(st.configuredLaneMode == LaneSettings::Mode::Shadow ? "shadow" : "off") + " in the configuration, unchanged)";
				for (const std::string& memoLine : b->memo->StatusLines())
					full.push_back(memoLine);   // B1: reused / filled at read / unavailable (cause) per product asked
				// MV7 ledger (Ctrl+Alt+D): the VRAM users outside the product catalog, as the governor granted them (one line each; products are
				// listed by the lane's own status). A user below level 0 also has its governor notice in "Analysis: ..." (plan.notice).
				const VpSkeleton::ProductId regionProd = RegionProductId();
				if (const std::shared_ptr<const VpSkeleton::GovernorPlan> usersPlan = lane.CurrentGovernorPlan())   // GF-P2b MUST-4 (2): the current users plan
					for (const VpSkeleton::UserGrant& g : usersPlan->grants)
						if (g.id < VpSkeleton::kUserProductBase
							|| g.id == VpSkeleton::ProductVramUserId(VpSkeleton::kEdgeMap)
							|| (regionProd < VpSkeleton::kSkeletonProductEnd
								&& g.id == VpSkeleton::ProductVramUserId(regionProd)
								&& (!laneState || !laneState->graph.Has(regionProd))))
							full.push_back(std::string("VRAM ") + VpSkeleton::Token(g.tier) + " " + g.name + ": " + VpSkeleton::FormatMB(g.bytes) + " level " +
								std::to_string(g.level) + (g.shed ? " (off)" : g.reduced ? " (reduced)" : ""));
				if (gd != nullptr)
				{
					// The measured device cost of the GPU products (every pass of a frame; P10 is five passes), written by the dispatcher
					// as the lane job runs; read-only, no behaviour depends on it.
					for (const std::string& note : gd->StatusNotes())
						full.push_back(note);   // CE-1: "P16 GPU pass idle: no consumer" (nothing degraded, so not a fallback)
					AppendGpuProductCostLines(*gd, full);
				}
				line = std::string("analysis lane ") + mode + " " + Dimensions(b->dims) + ", " + std::to_string(st.frames) +
					" frames, ahead " + std::to_string(lane.TotalAhead()) + " in-render " + std::to_string(lane.TotalInRender()) +
					" declined " + std::to_string(lane.TotalDeclined());
				if (lane.P1Ahead() + lane.P1InRender() + lane.P4Ahead() + lane.P4InRender() > 0u)
				{
					char p1p4Buf[128] = {};
					std::snprintf(p1p4Buf, sizeof(p1p4Buf),
						" (P1 ahead %llu late %llu, P4 ahead %llu late %llu, max late-fill %.2f ms)",
						static_cast<unsigned long long>(lane.P1Ahead()),
						static_cast<unsigned long long>(lane.P1InRender()),
						static_cast<unsigned long long>(lane.P4Ahead()),
						static_cast<unsigned long long>(lane.P4InRender()),
						static_cast<double>(lane.P1P4LiveFillMaxUs()) / 1000.0);
					line += p1p4Buf;
				}
				if (lane.TotalWorkerExceptions() > 0u)
					line += ", worker exceptions " + std::to_string(lane.TotalWorkerExceptions());
				if (!lane.Active())
					line += " (lane unavailable)";
				if (st.periodMs > 0.0)
				{
					char period[40] = {};
					std::snprintf(period, sizeof(period), ", period %.2f ms", st.periodMs);
					line += period;
				}
				if (st.queueFed.wired & QueueShape::kLaneLead)
					line += ", lane lead " + std::to_string(unsigned(st.queueUsed.laneLead)) +
						(st.queueFed.laneLead != st.queueUsed.laneLead ? " (fed " + std::to_string(unsigned(st.queueFed.laneLead)) + ", capped)" : std::string());
			}
			else
				line = std::string("analysis lane ") + mode + ": " + (st.waiting.empty() ? std::string("starting") : st.waiting);
			if (storeRaised)
			{
				// 15c-c8: the store runs only for the demand (frame_analysis_store off in the configuration, unchanged).
				line += "; frame-analysis store on (demand: " + storeDemand + ")";
				full.push_back("Frame-analysis store: on (demand: " + storeDemand + "; frame_analysis_store = off in the configuration, unchanged)");
			}
			if (st.settings.FaceWanted() || !FaceMask::RetireNote().empty())
			{
				const std::shared_ptr<FaceMask::Producer> fp = std::atomic_load(&st.face);
				full.push_back(FaceMask::StatusLine(st.settings.FaceWanted(), fp.get()));   // brief C: Ctrl+I / Config status (on, or a retire pending)
			}
			if (!warmupRetire.empty())
				full.push_back(warmupRetire);
			full.push_back(st.budgetFeed.StatusLine());   // S0: the spare slot budget, never silent (rule 5)
			full.push_back(overloadLine);   // W4-1 / G3: the ONE OverloadArbiter state (Ctrl+Alt+D / skeleton status)
			if (!st.overload.FillLine().empty())
				full.push_back("Skeleton overload fills: " + st.overload.FillLine());
			{
				// Ctrl+I / Ctrl+Alt+D: the queue the lane is built for and the regulator's input, in plain words.
				const QueueShape& fq = st.queueFed;
				const QueueShape& uq = st.queueUsed;
				auto term = [](bool wired, unsigned fed, unsigned used) {
					if (!wired)
						return std::string("not fed");
					return fed == used ? std::to_string(used) : std::to_string(used) + " (fed " + std::to_string(fed) + ")";
				};
				full.push_back("Skeleton queue: render-ahead " + term((fq.wired & QueueShape::kRenderAhead) != 0, fq.renderAhead, uq.renderAhead) +
					", lane lead " + term((fq.wired & QueueShape::kLaneLead) != 0, fq.laneLead, uq.laneLead) + ", look-ahead walk " +
					term((fq.wired & QueueShape::kLookAhead) != 0, fq.lookAheadWalk, uq.lookAheadWalk) + "; queued ahead of output " +
					std::to_string(unsigned(uq.renderAhead) + unsigned(uq.laneLead)) + " frame(s); " + std::to_string(st.starveEvents) + " lead fall(s)");
				// P13-DECL: the VRAM reserve declared for the source ring and the temporal-detail store, per budget tier (shown, none taken).
				for (const std::string& rl : VpSkeleton::ReserveStatusLines(b ? b->dims : VpSkeleton::Dims()))
					full.push_back(rl);
				char regLine[512] = {};   // the fixed text alone is 237 characters: 240 cut off the " (none: shedding off)" suffix
				std::snprintf(regLine, sizeof(regLine), "Skeleton regulator input: derived from render time (observe only: the Begin..AfterRender span includes waits), %llu frame(s) observed (%llu skipped), last slack %.2f ms, span %.2f ms, %llu over the period; %llu measured frame(s) fed to the regulator%s",
					static_cast<unsigned long long>(st.timing.frames), static_cast<unsigned long long>(st.timing.skipped), st.timing.lastSlackMs,
					st.timing.lastRenderOnlyMs, static_cast<unsigned long long>(st.timing.missed), static_cast<unsigned long long>(st.timing.fed),
					st.timing.measured ? "" : " (none: shedding off)");
				full.push_back(regLine);
				char gateLine[256] = {};   // B4 S2
				std::snprintf(gateLine, sizeof(gateLine), "Skeleton regulator gate: %s; %llu host-measured render-only frame(s) noted, last %.2f ms, mean %.2f ms",
					GetRegulatorGate() == RegulatorGate::Act ? "act (the regulator sheds)" : "observe (recorded, not fed: nothing is shed)",
					static_cast<unsigned long long>(st.timing.noted), st.timing.lastNotedMs,
					st.timing.noted > 0 ? st.timing.notedMsSum / static_cast<double>(st.timing.noted) : 0.0);
				full.push_back(gateLine);
				if (st.feedNeeded || st.externalConsumers != 0)
				{
					char feedLine[640] = {};
					std::snprintf(feedLine, sizeof(feedLine),
						"Skeleton engine feed: %llu field(s) published (last frame %llu), %llu without a field, %llu slipped, %llu retried for missing inputs, %llu given up, %llu claim failure(s), %llu era reset(s); external demand: %llu consumer(s), %llu duplicate id(s), camera fit %s",
						static_cast<unsigned long long>(st.feed.published), static_cast<unsigned long long>(st.feed.lastSeq),
						static_cast<unsigned long long>(st.feed.noField), static_cast<unsigned long long>(st.feed.slip),
						static_cast<unsigned long long>(st.feed.ancestorsMissing), static_cast<unsigned long long>(st.feed.abandoned),
						static_cast<unsigned long long>(st.feed.claimFailed), static_cast<unsigned long long>(st.feed.eraResets),
						static_cast<unsigned long long>(st.externalConsumers), static_cast<unsigned long long>(st.externalDuplicates),
						st.wantsCameraFit ? "wanted" : "not wanted");
					full.push_back(feedLine);
					{
						// Y1b: P2 sink + ahead counters (CPU-readable: P2FeedCountersOf / FeedCountersOf).
						const std::shared_ptr<P2LaneFeed> feed = std::atomic_load(&st.p2Feed);
						const P2LaneFeed::Counters pc = feed ? feed->Read() : P2LaneFeed::Counters();
						char aheadLine[576] = {};
						std::snprintf(aheadLine, sizeof(aheadLine),
							"Skeleton motion products ahead: P2 %llu sealed ahead, %llu absent; P3 %llu ahead, %llu absent; P2 sink %s: %llu published, %llu parked (%llu waiting), %llu stale, %llu overwritten, %llu dropped (generation), %llu without a lane, %llu busy; %llu field(s) pushed out of the pending ring",
							static_cast<unsigned long long>(st.feed.p2Ahead), static_cast<unsigned long long>(st.feed.p2Absent),
							static_cast<unsigned long long>(st.feed.p3Ahead), static_cast<unsigned long long>(st.feed.p3Absent),
							feed ? "installed" : "not installed", static_cast<unsigned long long>(pc.published),
							static_cast<unsigned long long>(pc.parked), static_cast<unsigned long long>(pc.pending),
							static_cast<unsigned long long>(pc.stale), static_cast<unsigned long long>(pc.overwritten),
							static_cast<unsigned long long>(pc.generationDropped), static_cast<unsigned long long>(pc.noLease),
							static_cast<unsigned long long>(pc.renderTryBusy),
							static_cast<unsigned long long>(st.feed.overwritten));
						full.push_back(aheadLine);
					}
					const std::string claimNote = ClaimFailedNote(st.feed.claimFailed, st.queueUsed.laneLead == 0);
					if (!claimNote.empty())
						full.push_back(claimNote);
				}
				{
					// U7 v2 (Ctrl+I / Ctrl+Alt+D): the scene product's sequence judge and the vector cut veto, in plain words.
					const std::string vetoState = vetoOff.empty() ? std::string("on") : "off (" + vetoOff + ")";
					char sceneLine[1024] = {};
					std::snprintf(sceneLine, sizeof(sceneLine),
						"Skeleton scene: %llu verdict(s) confirmed with the next frame, %llu provisional, %llu tracker restart(s), %llu group(s) confirmed later; %llu provisional cut(s) withdrawn on confirmation; %llu cut(s) delivered late (%llu more than one frame late); %llu no-grid fallback verdict(s) (v1 pair law); vector cut veto %s, %llu vector pair(s) refused at confirmed cuts, %llu asked before their frame's verdict (%llu of them into a cut confirmed later) (all renderers and all vector readers, P2 CPU form included; a gap read asks each frame of its span)",
						static_cast<unsigned long long>(st.sceneConfirmed.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneProvisional.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneReprimes.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneRepublished.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(provisionalCutWithdrawn),
						static_cast<unsigned long long>(st.sceneLate.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneLateGap.load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(st.sceneNoGrid.load(std::memory_order_relaxed)),
						vetoState.c_str(),
						static_cast<unsigned long long>(MotionValidity::State::ConfirmedCutRefusalsAll().load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(ScenePairsUnjudged().load(std::memory_order_relaxed)),
						static_cast<unsigned long long>(ScenePairsAcrossLateCut().load(std::memory_order_relaxed)));
					full.push_back(sceneLine);
				}
				for (const std::string& l : PassTimers::Inbox::Motion().Lines())
					full.push_back("Skeleton cost row " + l);
				if (PassTimers::Inbox::Motion().Posted() != 0 || PassTimers::Inbox::Motion().Dropped() != 0)
					full.push_back("Skeleton cost rows: " + std::to_string(PassTimers::Inbox::Motion().Posted()) + " posted, " +
						std::to_string(PassTimers::Inbox::Motion().Dropped()) + " dropped (the queue is bounded; with nobody draining it the oldest is dropped)");   // MV7: the producers' posted timings (also drained into the pass-timer readout by the host)
			}
			{
				const uint64_t rebuilt = st.sceneRunRebuilt.load(std::memory_order_acquire);
				const uint64_t reduced = st.sceneRunReduced.load(std::memory_order_acquire);
				if (rebuilt != 0 || reduced != 0)
				{
					const uint64_t count = rebuilt + reduced;
					const uint64_t totalUs = st.sceneRunRebuildUsTotal.load(std::memory_order_relaxed);
					const uint64_t maxUs = st.sceneRunRebuildUsMax.load(std::memory_order_relaxed);
					const uint64_t lastUs = st.sceneRunRebuildUsLast.load(std::memory_order_relaxed);
					const double meanMs = static_cast<double>(totalUs) / (1000.0 * static_cast<double>(count));
					char timing[128] = {};
					std::snprintf(timing, sizeof(timing), "; rebuild time mean %.2f ms, max %.2f ms, last %.2f ms",
						meanMs, static_cast<double>(maxUs) / 1000.0, static_cast<double>(lastUs) / 1000.0);
					full.push_back("Skeleton scene: U7 fade run missing for " + std::to_string(count) + " frame(s): " +
						std::to_string(rebuilt) + " rebuilt exactly from older P4 records, " + std::to_string(reduced) +
						" with REDUCED evidence (the older records had left the lane ring; a slow fade there is found later)" + timing);
				}
			}
			if (st.settings.LaneWanted() || st.tapCounters.Fallbacks() != 0)
			{
				const std::string ring = Vpv::TapSource::DescribeRing(TapRingStats(st.host));
				full.push_back("Skeleton " + Vpv::TapSource::Describe(st.tapCounters) + (ring.empty() ? std::string() : "; " + ring) +
					(st.settings.tapSource == TapSourceMode::Cpu ? " (lane_tap_source cpu)" : ""));
			}
			full.push_back("Skeleton: " + std::to_string(st.frames) + " frames, " + std::to_string(st.srcFrames.load(std::memory_order_relaxed)) +
				" source frames tapped, " + std::to_string(st.dropsApplied) + " drops applied, " + std::to_string(st.gapsRun) +
				" idle gaps run, " + std::to_string(st.gapsSkipped) + " skipped (frame period unknown), " + std::to_string(st.configures) +
				" graph configure(s)");
			if (evicted != 0 || inferred != 0 || curDefStale != 0 || curLightPending != 0)
			{
				std::string totalsLine = "Skeleton cumulative transient counts:";
				bool first = true;
				auto appendTotal = [&](const char* label, uint64_t value) {
					if (value == 0)
						return;
					totalsLine += (first ? " " : ", ") + std::string(label) + " " + std::to_string(value);
					first = false;
				};
				appendTotal("pending evicted", evicted);
				appendTotal("drops inferred", inferred);
				appendTotal("deferred live stale", curDefStale);
				appendTotal("P12 light pending", curLightPending);
				full.push_back(std::move(totalsLine));
			}
			for (const std::string& l : fb)
				full.push_back(l);
			std::string text;
			for (const std::string& l : full)
				text += (text.empty() ? "" : "\n") + l;

			std::lock_guard<std::mutex> lock(st.statusMutex);
			st.fallbackLines.swap(fb);
			st.oneLine.swap(line);
			st.fullText.swap(text);
		}

		void SkeletonModule::OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& lines, const char* worker, const char*)
		{
			if (kind == RE::StatusKind::WorkerFault)
			{
				if (worker && std::strcmp(worker, kName) == 0)
					Faults().fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (kind == RE::StatusKind::WorkerOk)
				return;
			if (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
				return;
			const std::shared_ptr<HostRecord> rec = records_.Find(ctx.host);
			const std::shared_ptr<HostState> st = rec ? std::atomic_load(&rec->lane) : nullptr;
			const bool laneShown = st && (st->active.load(std::memory_order_acquire) || st->reporting.load(std::memory_order_acquire));
			if (!laneShown || !st->active.load(std::memory_order_acquire))
			{
				// L-CORE s3 (no silent fallbacks): without a lane the renderer's memo still shows its "skeleton acquire <product>" entries.
				if (kind == RE::StatusKind::Fallbacks)
					if (const std::shared_ptr<VpSkeleton::SkeletonMemo> m = MemoHostOf(ctx.host, false))
						for (const FallbackCatalog::Decision& d : m->Decisions())
							lines.push_back(d.id + ": " + d.reason);
			}
			// QKP B (rule 5): a window term nobody feeds is shown, never a silent zero (the memo's window, lane or not).
			if (kind == RE::StatusKind::Fallbacks)
				if (const std::shared_ptr<VpSkeleton::SkeletonMemo> mw = MemoHostOf(ctx.host, false))
				{
					const VpSkeleton::QueueWindow w = mw->Window();
					if (w.wired != 0 && w.wired != VpSkeleton::QueueWindowTerms::kAll)
						lines.push_back("skeleton_queue_window: not fed: " + VpSkeleton::NotFed(w.wired) + " (those terms read 0 until delivered)");
				}
			// Audit S4: queue drops past the per-event cap that the memo did not discard (lane or not), shown, never silent.
			if (kind == RE::StatusKind::Fallbacks)
				if (const std::shared_ptr<MemoHost> mhd = rec ? std::atomic_load(&rec->memo) : nullptr)
				{
					const uint64_t memoLost = mhd->dropsLost.load(std::memory_order_relaxed);
					if (memoLost != 0)
						lines.push_back("skeleton_memo: " + std::to_string(memoLost) + " dropped frame(s) past the per-event cap (" +
							std::to_string(kMaxDropsPerEvent) + ") were not discarded from the memo");
				}
			if (!st)
				return;
			const bool active = st->active.load(std::memory_order_acquire);
			if (!active && !st->reporting.load(std::memory_order_acquire))
				return;   // off: no lane line anywhere
			std::lock_guard<std::mutex> lock(st->statusMutex);
			if (kind == RE::StatusKind::Lines)
			{
				if (active && !st->oneLine.empty())
					lines.push_back(std::string(kLineKey) + "=" + st->oneLine);
			}
			else
			{
				for (const std::string& l : st->fallbackLines)
					lines.push_back(l);
			}
		}

		bool SkeletonModule::OnCommand(const RE::Context& ctx, const char* module, const char* command, std::string& reply)
		{
			if (!module || !command || std::strcmp(module, kName) != 0 || std::strcmp(command, "status") != 0)
				return false;
			const std::shared_ptr<HostState> st = LaneStateOf(ctx.host);
			if (!st || !st->active.load(std::memory_order_acquire))
			{
				reply = "skeleton: off (analysis_lane = off, or the Original pathway)";
				if (const std::shared_ptr<VpSkeleton::SkeletonMemo> m = MemoHostOf(ctx.host, false))
					for (const std::string& l : m->StatusLines())
						reply += "\n" + l;   // L-CORE: the memo works without the lane; its counters are shown
				return true;
			}
			std::lock_guard<std::mutex> lock(st->statusMutex);
			reply = st->fullText.empty() ? std::string("skeleton: starting") : st->fullText;
			return true;
		}

		void* SkeletonModule::Query(const char* iid)
		{
			if (iid && std::strcmp(iid, kExternalDemandQueryId) == 0)
				return static_cast<IExternalDemand*>(this);
			return nullptr;
		}

		std::string ClaimFailedNote(uint64_t claimFailed, bool backward)
		{
			if (claimFailed == 0)
				return std::string();
			const std::string n = std::to_string(claimFailed);
			return backward
				? "Skeleton engine feed: " + n + " pair(s) arrived after the seal of their frame (backward / low-latency mode: no look-ahead lead, so the field is complete only after its frame was sealed); no field is published for those frames and their readers use their own form (expected in this mode)"
				: "Skeleton engine feed: " + n + " field(s) not published because their frame had already left the ring or was published before the field arrived; their readers use their own form";
		}

		void RegisterSkeletonModule()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new SkeletonModule()));
		}
	}
}
