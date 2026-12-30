// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include "SourceAnalysisState.h"
#include <VP-V/core/AnalysisLane.h>
#include <VP-V/core/LumaWeights.h>
#include <VP-V/core/RobustStats.h>
#include <VP-V/core/SealPoint.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/regions/CodingEvidence.h>
#include <VP-V/modules/input/source_analysis/identity/chain/ChainEstimator.h>
#include <VP-V/modules/scaling/rebase/KernelInverse.h>
#include <VP-V/modules/scaling/geometry/SourceGeometrySet.h>
#include <VP-V/modules/input/source_analysis/identity/shared/SourceQuality.h>
#include <VP-V/core/ComputeOnce.h>
#include <VP-V/modules/input/source_analysis/AnalysisAxis10.h>

#include <DebugLog.h>
#include <VP-V/core/lib/GeneralRateLog.h>

#include <VP-V/modules/drive/led_measure/NativeReadback.h>

#include <libplacebo/dispatch.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <sstream>

namespace SourceResolutionMonitor
{
	namespace
	{
		constexpr int kPixels = Monitor::kTile * Monitor::kTile;
		// Derived from FrameCutJudge::Seen's 4096-frame retention contract (SourceResolutionDetector.cpp:1484,
		// ~1 minute at 60 Hz) so shared U7 look-ahead coverage matches the fallback FrameCutJudge window.
		static constexpr size_t kU7AheadHistoryCap = 4096u;

		// One invocation per tile pixel: the native luma (or Rec. 709 luma of
		// an RGB plane) at the tile's origin, written as a float. Tiles of
		// tile_size px (at most Monitor::kTile), packed one after another.
		const char* const BODY = R"GLSL(
ivec2 g = ivec2(gl_GlobalInvocationID.xy);
int ts = int(tile_size);
int tile = g.x / ts;
int x = g.x - tile * ts;
if (tile < int(tiles) && g.y < ts) {
    vec4 pair = tile < 2 ? o01 : tile < 4 ? o23 : tile < 6 ? o45 : tile < 8 ? o67 :
                tile < 10 ? o89 : tile < 12 ? oab : tile < 14 ? ocd : oef;
    vec2 origin = (tile % 2) == 0 ? pair.xy : pair.zw;
    ivec2 p = clamp(ivec2(origin) + ivec2(x, g.y), ivec2(0), textureSize(src, 0) - ivec2(1));
    vec4 c = texelFetch(src, p, 0);
    float v = is_rgb > 0.5 ? dot(c.rgb, )GLSL" VP_LUMA_BT709_VEC3_TEXT R"GLSL() : c.r;
    int idx = (tile * ts + g.y) * ts + x;
#ifdef SR_IMG
    imageStore(out_img, ivec2(idx % SR_IMG, idx / SR_IMG), vec4(v));
#else
    values[idx] = v;
#endif
}
)GLSL";

		LedDrive::NativeTexReadback* Native(const std::shared_ptr<void>& holder)
		{
			return static_cast<LedDrive::NativeTexReadback*>(holder.get());
		}

		// Local wall-clock time for the history rows.
		std::string Clock()
		{
			SYSTEMTIME t{};
			GetLocalTime(&t);
			char text[32];
			snprintf(text, sizeof(text), "%02u:%02u:%02u.%03u", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
			return text;
		}
	}

	const char* WaitMissCauseText(WaitMissCause cause)
	{
		switch (cause)
		{
		case WaitMissCause::None: return "none";
		case WaitMissCause::LatePoll: return "late poll";
		case WaitMissCause::DropOrBacklog: return "drop/backlog";
		case WaitMissCause::BoundedWaitTimeout: return "wait timeout";
		}
		return "unknown";
	}

	Monitor::Monitor()
		: u7SceneSharedCount(0), u7SceneFallbackCount(0),
		p4StatsSharedCount(0), p4StatsFallbackCount(0),
		waitMissLatePollCount(0), waitMissDropOrBacklogCount(0), waitMissTimeoutCount(0),
		timedOutThrough(0), seenJobsDropped(0), seenHeldDropped(0), seenSubmitSkipped(0),
		deterministicWait(false), deterministicWaitBoundUs(0),
		deterministicSlackUs(0), deterministicGuardUs(0),
		deterministicWaitCalls(0), deterministicWaitYields(0),
		workerPausedForTest(false),
		bandMemo(nullptr)
	{
		chainEst.reset(new SourceIdentity::Chain::ChainEstimator());   // inert until SetChainEnabled(true): no thread, no tap
		worker = std::thread([this] { Worker(); });
		aheadThread = std::thread([this] { AheadWorker(); });
		// Test / debug switches (VP-V; the loop rig runs shadow mode before the keys are plumbed): VP_SOURCE_ID_CONSENSUS = off | shadow | on,
		// VP_SOURCE_ID_EVIDENCE = off | log | log+lines | log+lines+frames. Unset: nothing changes. A value that is not one of these is ignored.
		char value[64] = {};
		if (GetEnvironmentVariableA("VP_SOURCE_ID_CONSENSUS", value, sizeof(value)) > 0)
		{
			const std::string v = value;
			if (v == "shadow" || v == "on")
			{
				SetSourceIdMode(v == "on" ? SourceIdMode::On : SourceIdMode::Shadow);
				SetChainEnabled(true);
			}
		}
		if (GetEnvironmentVariableA("VP_SOURCE_ID_EVIDENCE", value, sizeof(value)) > 0)
		{
			if (!SetChainEvidence(std::string(), value))
				DebugLog::Log("VP_SOURCE_ID_EVIDENCE=%s is not an evidence level (off | log | log+lines | log+lines+frames): ignored", value);
		}
	}

	Monitor::~Monitor()
	{
		GeneralRate::NoteFallback(cutJudgeRateFallback, true, "source-resolution cut judge", 0.0);
		sceneDemand.Clear(this);   // the U7 raise never outlives the monitor
		{
			std::lock_guard<std::mutex> lock(outMutex);
			outStopping = true;
		}
		outCv.notify_all();
		if (chainEst) chainEst->Stop();   // its worker never calls back into the monitor; stopped first
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		wake.notify_all();
		if (worker.joinable()) worker.join();
		{
			std::lock_guard<std::mutex> lock(aheadMutex);
			aheadStopping = true;
		}
		aheadWake.notify_all();
		aheadDone.notify_all();
		if (aheadThread.joinable()) aheadThread.join();
		FlushHistory(true);
	}

	void Monitor::SetBandMemo(VpSkeleton::SkeletonMemo* memo)
	{
		bandMemo.store(memo, std::memory_order_release);
	}

	void Monitor::AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
		const std::vector<float>& tileX, const std::vector<float>& tileY, int baseTiles, int tileSize, double blackLevel)
	{
		AnalyseTilesForTest(tiles, count, seconds, nativeWidth, nativeHeight, tileX, tileY, baseTiles, tileSize, blackLevel, 0);
	}

	void Monitor::AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
		const std::vector<float>& tileX, const std::vector<float>& tileY, int baseTiles, int tileSize, double blackLevel, uint64_t sequence)
	{
		Job j;
		j.epoch = epoch.load(std::memory_order_acquire);
		j.sequence = sequence;
		j.values = tiles;
		j.tiles = count;
		j.codeMaximum = 1023;
		j.scale = 1023.0;
		j.seconds = seconds;
		j.nativeWidth = nativeWidth;
		j.nativeHeight = nativeHeight;
		j.tileX = tileX;
		j.tileY = tileY;
		j.baseTiles = (std::min)(baseTiles, count);
		j.tileSize = tileSize;
		j.blackLevel = blackLevel;
		Analyse(j);
	}

	void Monitor::AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
		const std::vector<float>& tileX, const std::vector<float>& tileY, int baseTiles)
	{
		Job j;
		j.values = tiles;
		j.tiles = count;
		j.codeMaximum = 1023;
		j.scale = 1023.0;
		j.seconds = seconds;
		j.nativeWidth = nativeWidth;
		j.nativeHeight = nativeHeight;
		j.tileX = tileX;
		j.tileY = tileY;
		j.baseTiles = (std::min)(baseTiles, count);
		j.epoch = epoch.load(std::memory_order_acquire);
		Analyse(j);
	}

	void (*Monitor::kernelFitProbeForTest)(Monitor&) = nullptr;

	void Monitor::AnalyseTilesForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight)
	{
		Job j;
		j.values = tiles;
		j.tiles = count;
		j.codeMaximum = 1023;
		j.scale = 1023.0;
		j.seconds = seconds;
		j.nativeWidth = nativeWidth;
		j.nativeHeight = nativeHeight;
		j.epoch = epoch.load(std::memory_order_acquire);
		Analyse(j);
	}

	SourceResolution::FrameEvidence Monitor::LookAheadEvidence(uint64_t from, uint64_t to) const
	{
		std::lock_guard<std::mutex> lock(frameJudgeMutex);
		const SourceResolution::FrameEvidence fallbackEv = frameJudge.Evidence(from, to);
		if (fallbackEv.covered)
			return fallbackEv;
		if (to > from && !u7AheadHistory.empty())
		{
			uint64_t expect = from + 1u;
			bool anyConfirmedCut = false;
			bool anyPendingCut = false;
			bool anyFadeBoundary = false;
			for (const U7AheadEntry& entry : u7AheadHistory)
			{
				if (entry.seq < expect)
					continue;
				if (entry.seq > expect)
					break;   // gap in (from, to]: not consecutively covered
				U7AheadEntry::Verdict v = entry.verdict;
				if (entry.fromFrameJudge && v == U7AheadEntry::Verdict::Pending)
				{
					if (frameJudge.Cancelled(entry.seq))
						v = U7AheadEntry::Verdict::Cancelled;
					else
					{
						for (const auto& c : frameJudge.Candidates())
						{
							if (c.sequence == entry.seq)
							{
								v = c.cancelled ? U7AheadEntry::Verdict::Cancelled
									: (c.confirmed ? U7AheadEntry::Verdict::Confirmed : U7AheadEntry::Verdict::Pending);
								break;
							}
						}
					}
				}
				if (v == U7AheadEntry::Verdict::Confirmed)
					anyConfirmedCut = true;
				else if (v == U7AheadEntry::Verdict::Pending)
					anyPendingCut = true;
				if (entry.fadeBoundaryCompleted)
					anyFadeBoundary = true;
				if (expect == to)
				{
					SourceResolution::FrameEvidence e;
					e.covered = true;
					e.cut = anyConfirmedCut || anyPendingCut;
					e.fadeBoundaryCompleted = anyFadeBoundary;
					e.unresolved = !anyConfirmedCut && anyPendingCut;
					return e;
				}
				++expect;
			}
		}
		return fallbackEv;
	}

	void Monitor::RecordCausalSharedScene(uint64_t seq, bool cut, bool fadeBoundaryCompleted)
	{
		if (seq == 0)
			return;
		if (!u7CausalHistory.empty() && seq <= u7CausalHistory.back().seq)
		{
			if (seq == u7CausalHistory.back().seq)
			{
				u7CausalHistory.back().cut = u7CausalHistory.back().cut || cut;
				u7CausalHistory.back().fadeBoundaryCompleted =
					u7CausalHistory.back().fadeBoundaryCompleted || fadeBoundaryCompleted;
				return;
			}
			u7CausalHistory.clear();
		}
		U7CausalEntry entry;
		entry.seq = seq;
		entry.cut = cut;
		entry.fadeBoundaryCompleted = fadeBoundaryCompleted;
		u7CausalHistory.push_back(entry);
		while (u7CausalHistory.size() > 256u)
			u7CausalHistory.pop_front();
	}

	SourceResolution::FrameEvidence Monitor::CausalSharedEvidence(uint64_t from, uint64_t to, uint64_t maxSeq) const
	{
		SourceResolution::FrameEvidence e;
		if (to <= from || to > maxSeq)
			return e;
		if (!u7CausalHistory.empty())
		{
			uint64_t expect = from + 1u;
			bool anyCut = false;
			bool anyFadeBoundary = false;
			for (const U7CausalEntry& entry : u7CausalHistory)
			{
				if (entry.seq > maxSeq)
					break;
				if (entry.seq < expect)
					continue;
				if (entry.seq > expect)
					break;
				if (entry.cut)
					anyCut = true;
				if (entry.fadeBoundaryCompleted)
					anyFadeBoundary = true;
				if (expect == to)
				{
					e.covered = true;
					e.cut = anyCut;
					e.fadeBoundaryCompleted = anyFadeBoundary;
					return e;
				}
				++expect;
			}
		}
		std::lock_guard<std::mutex> lock(frameJudgeMutex);
		if (!u7AheadHistory.empty())
		{
			uint64_t expect = from + 1u;
			bool anyConfirmedCut = false;
			bool anyPendingCut = false;
			bool anyFadeBoundary = false;
			for (const U7AheadEntry& entry : u7AheadHistory)
			{
				if (entry.seq > maxSeq)
					break;
				if (entry.seq < expect)
					continue;
				if (entry.seq > expect)
					break;
				if (entry.fromFrameJudge)
					break;   // frame-bound causal evidence uses shared U7 only, never future frameJudge
				if (entry.verdict == U7AheadEntry::Verdict::Confirmed)
					anyConfirmedCut = true;
				else if (entry.verdict == U7AheadEntry::Verdict::Pending)
					anyPendingCut = true;
				if (entry.fadeBoundaryCompleted)
					anyFadeBoundary = true;
				if (expect == to)
				{
					e.covered = true;
					e.cut = anyConfirmedCut || anyPendingCut;
					e.fadeBoundaryCompleted = anyFadeBoundary;
					e.unresolved = !anyConfirmedCut && anyPendingCut;
					return e;
				}
				++expect;
			}
		}
		return e;
	}

	void Monitor::ClearAheadEventLocked()
	{
		ahead.eventSequence = 0;
		ahead.ready = false;
		aheadAwaitTarget = false;
		aheadHaveJob = false;   // a queued, not yet taken job belongs to the dropped event; a job the worker has taken is its own
		++aheadJobGeneration;   // a taken job's verdict is then never applied
		aheadDone.notify_all();
	}

	void Monitor::ClearAheadEvent()
	{
		std::lock_guard<std::mutex> lock(aheadMutex);
		ClearAheadEventLocked();
	}

	namespace
	{
		// The deterministic run's wait policy: an explicit bound when configured, else the present slack less the guard.
		VpSkeleton::WaitPolicy MakeDeterministicPolicy(uint32_t configuredBoundUs, uint32_t slackUs, uint32_t guardUs)
		{
			VpSkeleton::WaitPolicy policy;
			policy.deterministicRun = true;
			if (configuredBoundUs > 0)
			{
				policy.explicitTestWait = true;
				policy.testWaitUs = configuredBoundUs;
			}
			else
			{
				policy.explicitTestWait = false;
				policy.presentSlackUs = slackUs;
				policy.guardUs = guardUs;
			}
			return policy;
		}
	}

	void Monitor::DropAheadEventMissed(uint64_t eventSequence)
	{
		{
			std::lock_guard<std::mutex> lock(aheadMutex);
			if (ahead.eventSequence == eventSequence) ClearAheadEventLocked();
		}
		aheadMissedCount.fetch_add(1, std::memory_order_relaxed);
	}

	bool Monitor::WaitForAheadVerdict(uint64_t eventSequence)
	{
		// The bounded wait of the deterministic frame-bound run (the same bound / slack as WaitForReadyDeterministic), here for the
		// look-ahead job of the event. Nothing in flight for it: no wait.
		const VpSkeleton::WaitPolicy policy = MakeDeterministicPolicy(deterministicWaitBoundUs.load(std::memory_order_acquire),
			deterministicSlackUs.load(std::memory_order_acquire), deterministicGuardUs.load(std::memory_order_acquire));
		const auto start = std::chrono::steady_clock::now();
		for (;;)
		{
			const long long elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
			const uint32_t waitedUs = elapsed > 0 ?
				static_cast<uint32_t>((std::min)(elapsed, static_cast<long long>((std::numeric_limits<uint32_t>::max)()))) : 0u;
			uint32_t waitMoreUs = 0;
			const VpSkeleton::WaitDecision decision = VpSkeleton::DecideWait(
				VpSkeleton::Variants::NonIdentical, true, VpSkeleton::SlotState::Writing, policy, waitedUs, &waitMoreUs);
			std::unique_lock<std::mutex> lock(aheadMutex);
			const bool current = ahead.eventSequence == eventSequence;
			if (aheadStopping || !current || ahead.ready || (!aheadHaveJob && !aheadBusy)) return current && ahead.ready;
			if (decision == VpSkeleton::WaitDecision::SealNow || decision == VpSkeleton::WaitDecision::BoundMissed) return false;
			aheadDone.wait_for(lock, std::chrono::microseconds(waitMoreUs > 0 ? waitMoreUs : 1u),
				[&] { return aheadStopping || ahead.eventSequence != eventSequence || ahead.ready; });
		}
	}

	void Monitor::SetAheadWorkerHoldForTest(bool hold)
	{
		{
			std::lock_guard<std::mutex> lock(aheadMutex);
			aheadHoldForTest = hold;
		}
		aheadWake.notify_all();
	}

	Monitor::AheadState Monitor::Ahead() const
	{
		std::lock_guard<std::mutex> lock(aheadMutex);
		return ahead;
	}

	void Monitor::LookAheadFrame(uint64_t sequence, int width, int height, const LumaSampler& luma,
		int left, int top, int right, int bottom)
	{
		LookAheadFrameCoded(sequence, width, height, luma, Vpv::AnalysisDomain::kAxisMax, left, top, right, bottom);
	}

	void Monitor::LookAheadFrame(uint64_t sequence, int width, int height, const CodedLumaSampler& luma,
		int left, int top, int right, int bottom)
	{
		LookAheadFrameCoded(sequence, width, height, luma.read, luma.codeMaximum, left, top, right, bottom, luma.blackLevel);
	}

	void Monitor::SetSharedSceneReader(SharedSceneFn reader)
	{
		std::lock_guard<std::mutex> lock(sharedReaderMutex);
		sharedSceneReader = std::move(reader);
	}

	void Monitor::SetSharedP4Reader(SharedP4Fn reader)
	{
		std::lock_guard<std::mutex> lock(sharedReaderMutex);
		sharedP4Reader = std::move(reader);
	}

	void Monitor::SyncSceneDemand(const void* host, bool running)
	{
		if (host != nullptr)
		{
			boundHost.store(host, std::memory_order_release);
			VpUnit::CodingEvidence::SummaryRegistry::Instance().SetForensicWanted(
				host, running && GetSourceIdMode() != SourceIdMode::Off);
		}
		sceneOwnerHost.store(running ? host : nullptr, std::memory_order_release);
		if (running)
			sceneDemand.Ensure(host, this, Vpv::Skeleton::kSceneDemandSourceResolution, "input.source_resolution (scene cuts)",
				Vpv::Skeleton::kSceneDemandReasonSourceResolution);
		else
		{
			GeneralRate::NoteFallback(cutJudgeRateFallback, true, "source-resolution cut judge", 0.0);
			sceneDemand.Clear(this);
		}
	}

	bool Monitor::ReadSharedScene(uint64_t seq, SharedSceneInput& out, const char** why) const
	{
		out = SharedSceneInput{};
		SharedSceneFn fn;
		{
			std::lock_guard<std::mutex> lock(sharedReaderMutex);
			fn = sharedSceneReader;
		}
		if (fn)
			return fn(seq, out, why);
		VpSkeleton::SceneRecordReader::SceneVerdict v;
		const void* const owner = sceneOwnerHost.load(std::memory_order_acquire);
		const bool ok = owner
			? VpSkeleton::SceneRecordReader::AcquireSceneForOwner(owner, seq, v, why)
			: VpSkeleton::SceneRecordReader::AcquireScene(seq, v, why);
		if (!ok)
			return false;
		out.cut = v.cut;
		out.fade = v.fade;
		out.fadeKeep = v.fadeKeep;
		out.fadeBoundaryCompleted = v.fadeBoundaryCompleted;
		return true;
	}

	bool Monitor::ReadSharedP4(uint64_t seq, SharedP4Input& out, const char** why) const
	{
		out = SharedP4Input{};
		SharedP4Fn fn;
		{
			std::lock_guard<std::mutex> lock(sharedReaderMutex);
			fn = sharedP4Reader;
		}
		if (fn)
			return fn(seq, out, why);
		VpUnit::SourceStats::Record rec;
		const void* const owner = sceneOwnerHost.load(std::memory_order_acquire);
		const bool ok = owner
			? VpSkeleton::SceneRecordReader::AcquireSourceStatsForOwner(owner, seq, rec, why)
			: VpSkeleton::SceneRecordReader::AcquireSourceStats(seq, rec, why);
		if (!ok)
			return false;
		const VpUnit::CutFadeJudge::BlankVerdict bv = VpUnit::CutFadeJudge::BlankOf(rec);
		out.blank = bv.blank;
		out.black = bv.black;
		out.flat = bv.flat;
		out.mean = VpUnit::SourceStats::NormalisedMean(rec);
		return true;
	}

	void Monitor::NoteU7Fallback(const char* why) const
	{
		u7SceneFallbackCount.fetch_add(1, std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(sharedReaderMutex);
		u7SceneFallbackWhyLast = (why != nullptr && why[0] != 0) ? why : "unavailable";
	}

	void Monitor::NoteP4Fallback(const char* why) const
	{
		p4StatsFallbackCount.fetch_add(1, std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(sharedReaderMutex);
		p4StatsFallbackWhyLast = (why != nullptr && why[0] != 0) ? why : "unavailable";
	}

	// A new look-ahead era (the epoch moved): the walk state restarts and the old era's high-water mark is kept to count the re-walk.
	void Monitor::BeginAheadEra(uint64_t newEpoch)
	{
		if (aheadLastSequence != 0)
			aheadPrevEraHigh = aheadLastSequence;
		aheadSeenEpoch = newEpoch;
		aheadLastSequence = 0;
		aheadLastMean = -1.0;
		aheadLastPattern.clear();
		aheadCutJudge = {};
		aheadReWalkFrames.store(0, std::memory_order_relaxed);
		// The cause is owned text (SR-4): copied under the leaf causeMutex; no other lock is held here (AutoFactors' scopes have ended).
		std::lock_guard<std::mutex> causeLock(causeMutex);
		aheadReWalkCauseText = renderCauseText.empty() ? std::string("era change") : renderCauseText;
	}

	// One queued frame walked again after a reset (visible in the status line and the compute-once report; never silent).
	void Monitor::NoteAheadReWalk()
	{
		const unsigned long long n = aheadReWalkFrames.fetch_add(1, std::memory_order_relaxed) + 1;
		const std::string cause = ReWalkCauseText();
		ComputeOnce::NoteReWalk("source-look-ahead", cause.c_str(), n == 1);
	}

	void Monitor::LookAheadFrameCoded(uint64_t sequence, int width, int height, const LumaSampler& luma, uint32_t codeMaximum,
		int left, int top, int right, int bottom, double blackOverride)
	{
		// Host call order: the look-ahead walk runs BEFORE the render's AutoFactors. After a Discontinuity() or SetFrameBound()
		// the era is already new but AutoFactors has not yet consumed autoReset and will start the ahead era (BeginAheadEra).
		// Walking now would read the queue in the old state and again after that reset (a duplicate); skip until it is consumed.
		// Only the consumer (AutoFactors) begins an ahead era; the walk never does. Discontinuity() publishes the epoch BEFORE it
		// stores autoReset (SR-4, intended), so a walk in between that began the era itself would begin it twice. The epoch is therefore
		// loaded first, then autoReset: the walk returns when a reset is pending OR the epoch is not the one the ahead era began for.
		// autoReset is a std::atomic<bool>: written release by the reset side, exchanged acq_rel by the consumer.
		// The skip is bounded. Every epoch bump (Discontinuity, SetFrameBound) is followed by an autoReset store, and every consumption of
		// autoReset reaches BeginAheadEra: AutoFactors directly, or ReleaseHeldFor via BeginBoundFrame -> pendingBoundReset -> AutoFactors.
		// The host fills the ahead queue only while source_resolution is auto (LvrHostAccess.inl, sourceAutoActive) and every such render
		// calls AutoFactors, so the walk is suspended at most until the next auto render; a reset raised while not in auto is consumed
		// before the next walk. Both epoch and aheadSeenEpoch start at 0, so the first walk runs without a consumer.
		ApplyPostedDiscontinuities();   // SR-6: a capture-thread cause lands before this frame is walked
		const uint64_t curEpoch = epoch.load(std::memory_order_acquire);
		if (autoReset.load(std::memory_order_acquire) || aheadSeenEpoch != curEpoch) return;
		// The within-era dedup: a sequence at or below the last walked one was already judged in this era. A new era (a
		// discontinuity or a frame-bound change) starts with aheadLastSequence 0, so the queued frames are walked again
		// and the cut or black frame already in the queue is judged again.
		if (!luma || sequence <= aheadLastSequence || codeMaximum == 0) return;
		const double axisRange = static_cast<double>(Vpv::AnalysisDomain::kAxisMax);   // axis-level thresholds (spread, noise) keep their meaning
		aheadLastSequence = sequence;
		if (aheadPrevEraHigh != 0 && sequence <= aheadPrevEraHigh)
			NoteAheadReWalk();
		left = (std::max)(0, left); top = (std::max)(0, top);
		right = (std::min)(width, right); bottom = (std::min)(height, bottom);
		const int w = right - left, h = bottom - top;
		const bool fixes = LatchFixes();
		const int tileSize = TileFor(h);
		if (w < 2 * tileSize || h < tileSize) return;
		// The tiles: the base 4 x 2 grid on the 16-px grid inside the picture, placed by the same SourceResolution::PlaceTiles
		// the frame path uses (SR-5: one placement formula; the dense rows are a frame-path refinement, so not asked for here).
		const std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(left, top, w, h, tileSize, false);
		if (places.empty()) return;   // the same "picture too small" judgement as the frame path
		const int tileCount = static_cast<int>(places.size());
		// O#5 M2: query shared U7 scene (cut) and shared P4 stats (BlankOf + mean) first;
		// fall back visibly to the local check only when a shared product is unavailable.
		SharedSceneInput sharedScene;
		const char* u7Why = "";
		const bool haveU7 = ReadSharedScene(sequence, sharedScene, &u7Why);
		if (haveU7)
			u7SceneSharedCount.fetch_add(1, std::memory_order_relaxed);
		else
			NoteU7Fallback(u7Why);

		SharedP4Input sharedP4;
		const char* p4Why = "";
		const bool haveP4 = ReadSharedP4(sequence, sharedP4, &p4Why);
		if (haveP4)
			p4StatsSharedCount.fetch_add(1, std::memory_order_relaxed);
		else
			NoteP4Fallback(p4Why);

		const bool fadeBoundary = haveU7 && sharedScene.fadeBoundaryCompleted;
		bool cut = false, blank = false;
		if (haveU7 && haveP4)
		{
			cut = sharedScene.cut;
			blank = fixes ? sharedP4.black : sharedP4.blank;
			aheadLastMean = sharedP4.mean;
		}
		else
		{
			// Cheap fallback check: the mean and spread on a sparse 32 x 32 grid per tile.
			double sum = 0.0, spread = 0.0;
			int count = 0;
			std::vector<double> pattern;
			// The sparse grid: 32 x 32 samples per tile whatever its size.
			const int step = (std::max)(4, tileSize / 32);
			const int half = tileSize / 2;
			for (int i = 0; i < tileCount; ++i)
			{
				const int x0 = places[static_cast<size_t>(i)].x0, y0 = places[static_cast<size_t>(i)].y0;
				double ts = 0.0, ts2 = 0.0, q[4] = {};
				double samples = 0.0;
				for (int y = 0; y < tileSize; y += step)
					for (int x = 0; x < tileSize; x += step)
					{
						const double v = NormalisedLuma(luma(x0 + x, y0 + y), codeMaximum);
						ts += v; ts2 += v * v;
						q[(y >= half ? 2 : 0) + (x >= half ? 1 : 0)] += v;
						samples += 1.0;
					}
				const double mean = ts / samples;
				spread = (std::max)(spread, std::sqrt((std::max)(0.0, ts2 / samples - mean * mean)));
				for (int k = 0; k < 4; ++k) pattern.push_back(q[k] / (samples / 4.0));
				sum += mean;
				++count;
			}
			const double mean = sum / count;
			if (haveU7)
			{
				cut = sharedScene.cut;
			}
			else if (fixes)
			{
				// Latch fixes: the tracker's shape-aware cut (a fade or a flash is not a cut).
				const SourceResolution::Tracker::Settings ts;
				const SourceResolution::Thresholds th;
				const std::vector<char> none(pattern.size(), 0);
				const double noise = th.flatSpreadCodes / axisRange;
				const double black = (blackOverride >= 0.0 && std::isfinite(blackOverride)) ? blackOverride : blackLevelSeen;
				double decorrelation = 0.0, share = 0.0, jump = 0.0;
				if (CutFixes())
				{
					// Cut fixes: the per-frame judge with the dark and flash rules; its candidates are the
					// look-ahead's cut events, and a candidate found to be a flash cancels its event below.
					std::lock_guard<std::mutex> lock(frameJudgeMutex);
					cut = frameJudge.Frame(sequence, pattern, black, noise, secondsPerFrame, ts);
				}
				else if (SourceResolution::PatternChange(aheadLastPattern, none, pattern, none, black, noise, decorrelation, share, &jump))
				{
					// Consecutive frames ahead: the motion level per frame interval (the frame rate measured).
					const bool measured = GeneralRate::NoteFallback(cutJudgeRateFallback, secondsPerFrame > 0.0, "source-resolution cut judge", 24.0); // GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback
					cut = aheadCutJudge.Judge(decorrelation, jump, measured ? secondsPerFrame : 1.0 / 24.0, ts); // GENERAL-REF: measured-rate fallback reported via GeneralRate::NoteFallback
					aheadLastPattern = pattern;
				}
				else if (SourceResolution::PatternChange(pattern, none, pattern, none, black, noise, decorrelation, share))
					aheadLastPattern = pattern;
			}
			else
			{
				cut = aheadLastMean >= 0.0 && std::fabs(mean - aheadLastMean) > SourceResolution::Tracker::Settings{}.cutLevel;
			}

			if (haveP4)
			{
				blank = fixes ? sharedP4.black : sharedP4.blank;
			}
			else if (fixes)
			{
				const SourceResolution::Thresholds th;
				const double black = (blackOverride >= 0.0 && std::isfinite(blackOverride)) ? blackOverride : blackLevelSeen;
				blank = spread < 3.0 / axisRange && mean <= black + th.nearBlackShare * (1.0 - black);
			}
			else
			{
				blank = spread < 3.0 / axisRange;   // no texture anywhere (black, a fade's end, flat)
			}
			aheadLastMean = haveP4 ? sharedP4.mean : mean;
		}
		if (haveU7)
		{
			// Reset fallback cut-judge continuity whenever shared U7 answers so a subsequent
			// fallback frame re-seeds cleanly instead of diffing against a stale earlier shot.
			aheadLastPattern.clear();
			aheadCutJudge = SourceResolution::Tracker::CutJudge();
		}
		{
			std::lock_guard<std::mutex> judgeLock(frameJudgeMutex);
			// W23-NEON-H1: reconcile existing fallback entries against frameJudge before Reset() so cancelled
			// flashes stay Cancelled and unconfirmed pending flashes are never falsely promoted to Confirmed.
			for (U7AheadEntry& entry : u7AheadHistory)
			{
				if (!entry.fromFrameJudge || entry.verdict != U7AheadEntry::Verdict::Pending)
					continue;
				if (frameJudge.Cancelled(entry.seq))
					entry.verdict = U7AheadEntry::Verdict::Cancelled;
				else
				{
					for (const auto& c : frameJudge.Candidates())
					{
						if (c.sequence == entry.seq)
						{
							entry.verdict = c.cancelled ? U7AheadEntry::Verdict::Cancelled
								: (c.confirmed ? U7AheadEntry::Verdict::Confirmed : U7AheadEntry::Verdict::Pending);
							break;
						}
					}
				}
			}
			const bool fromFallback = !haveU7 && fixes && CutFixes();
			U7AheadEntry::Verdict newVerdict = cut ? U7AheadEntry::Verdict::Confirmed : U7AheadEntry::Verdict::None;
			if (fromFallback)
			{
				if (frameJudge.Cancelled(sequence))
					newVerdict = U7AheadEntry::Verdict::Cancelled;
				else
				{
					for (const auto& c : frameJudge.Candidates())
					{
						if (c.sequence == sequence)
						{
							newVerdict = c.cancelled ? U7AheadEntry::Verdict::Cancelled
								: (c.confirmed ? U7AheadEntry::Verdict::Confirmed : U7AheadEntry::Verdict::Pending);
							break;
						}
					}
				}
			}
			if (haveU7)
				frameJudge.Reset();
			if (!u7AheadHistory.empty() && sequence <= u7AheadHistory.back().seq)
				u7AheadHistory.clear();
			u7AheadHistory.push_back(U7AheadEntry{ sequence, newVerdict, fromFallback, fadeBoundary });
			while (u7AheadHistory.size() > kU7AheadHistoryCap)
				u7AheadHistory.pop_front();
		}
		const bool pending = disengagePending || std::fabs(autoPending - autoApplied) > 0.01;
		bool analyse = false;
		{
			std::lock_guard<std::mutex> lock(aheadMutex);
			if (!pending)
			{
				if (ahead.eventSequence != 0 || aheadHaveJob) ClearAheadEventLocked();
				aheadAwaitTarget = false;
				return;
			}
			if (!haveU7 && fixes && CutFixes() && ahead.eventSequence != 0)
			{
				// A flash (back to the shape before within the flash window): no switch at it.
				bool flash = false;
				{
					std::lock_guard<std::mutex> judgeLock(frameJudgeMutex);
					flash = frameJudge.Cancelled(ahead.eventSequence);
				}
				if (flash) ClearAheadEventLocked();
			}
			if (ahead.eventSequence == 0 && (cut || fadeBoundary || blank))
			{
				ahead = AheadState{ sequence, 0, false, false, 1.0, ahead.verified, ahead.cancelled };
				++aheadJobGeneration;   // a job still in flight for the previous event never lands on this one
				aheadHaveJob = false;   // nor does a queued one
				aheadAwaitTarget = blank;
				analyse = !blank;
			}
			else if (ahead.eventSequence != 0 && aheadAwaitTarget && !blank)
			{
				aheadAwaitTarget = false;
				analyse = true;
			}
			if (analyse)
			{
				// SR-2: queue whenever there is something to analyse; a queued, not yet taken job is replaced (same or superseded event).
				ahead.targetSequence = sequence;
				++aheadJobGeneration;
				aheadTileCount = tileCount;
				aheadTileSize = tileSize;
				aheadCodeMaximum = static_cast<int>(codeMaximum);
				aheadBlackLevel = (blackOverride >= 0.0 && std::isfinite(blackOverride)) ? blackOverride : blackLevelSeen;   // SR-5: the source's own black (0 full range), as SubmitTiles carries it in the job
				aheadTiles.resize(static_cast<size_t>(aheadTileCount) * tileSize * tileSize);
				for (int i = 0; i < aheadTileCount; ++i)
				{
					const int x0 = places[static_cast<size_t>(i)].x0, y0 = places[static_cast<size_t>(i)].y0;
					float* t = &aheadTiles[static_cast<size_t>(i) * tileSize * tileSize];
					for (int y = 0; y < tileSize; ++y)
						for (int x = 0; x < tileSize; ++x) t[y * tileSize + x] = static_cast<float>(luma(x0 + x, y0 + y)) / static_cast<float>(codeMaximum);   // float division as before (1023.0f)
				}
				aheadHaveJob = true;
			}
		}
		if (analyse) aheadWake.notify_all();
	}

	void Monitor::AheadWorker()
	{
		for (;;)
		{
			std::vector<float> tiles;
			int count = 0, size = kTile, codeMaximum = static_cast<int>(Vpv::AnalysisDomain::kAxisMax);
			double blackLevel = 64.0 / 1023.0;
			uint64_t takenGeneration = 0;
			{
				std::unique_lock<std::mutex> lock(aheadMutex);
				aheadWake.wait(lock, [this] { return aheadStopping || aheadHaveJob; });
				if (aheadStopping) return;
				tiles.swap(aheadTiles);
				count = aheadTileCount;
				size = aheadTileSize;
				codeMaximum = aheadCodeMaximum;
				blackLevel = aheadBlackLevel;
				takenGeneration = aheadJobGeneration;
				aheadHaveJob = false;   // taken: a new job may be queued while this one is analysed
				aheadBusy = true;
				aheadWake.wait(lock, [this] { return aheadStopping || !aheadHoldForTest; });   // tests: hold after taking
				if (aheadStopping) return;
			}
			std::vector<SourceResolution::Spectrum> spectra(static_cast<size_t>(count));
			for (int i = 0; i < count; ++i)
				SourceResolution::Analyse(&tiles[static_cast<size_t>(i) * size * size], size, size, spectra[static_cast<size_t>(i)], codeMaximum);
			SourceResolution::Thresholds thresholds;
			thresholds.codeMaximum = codeMaximum;
			thresholds.blackLevel = blackLevel;   // carried with the job (SR-5): 0 for full range, 16 << (bits - 8) / codeMaximum for limited
			thresholds.latchFixes = LatchFixes();
			thresholds.codingUnavailable = true;   // the look-ahead reads the ratio only: no P16 acquire, coding neutral, no distribution
			aheadRan.store(true, std::memory_order_release);
			if (!textGuard.load(std::memory_order_acquire)) thresholds.textBand = 0.0;
			thresholds.mixedGuard = mixedGuard.load(std::memory_order_acquire);
			thresholds.codingFixes = codingFixes.load(std::memory_order_acquire);
			const SourceResolution::FrameReading r = SourceResolution::ReadFrame(spectra, thresholds);
			std::lock_guard<std::mutex> lock(aheadMutex);
			aheadBusy = false;
			if (takenGeneration == aheadJobGeneration)
			{
				// Only the job of the current event lands: a Discontinuity, a reset, a clear or a newer event moved the generation on.
				ahead.ready = true;
				ahead.informative = r.informative();
				ahead.ratio = r.ratio;
			}
			aheadDone.notify_all();
		}
	}

	void Monitor::SetHistoryFolder(const std::string& folder)
	{
		std::lock_guard<std::mutex> lock(mutex);
		chainHistoryFolder = folder;   // the evidence folder defaults to "sid-evidence" beside the history CSV
		ApplyChainEvidenceLocked();
		if (folder.empty()) { historyLog.Open(std::string(), std::string(), std::string()); return; }
		SYSTEMTIME t{};
		GetLocalTime(&t);
		char stamp[32];
		snprintf(stamp, sizeof(stamp), "%04u%02u%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		char started[96];
		snprintf(started, sizeof(started), "session started %04u-%02u-%02u %02u:%02u:%02u",
			t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		// The sessions kept: the newest kHistorySessions - 1 earlier ones (their names sort by time), plus this one.
		historyLog.Open(folder, stamp, Clock() + ",session" + std::string(12, ',') + started + SourceHistory::EmptyExtras(),
			kHistorySessions, historyRotateBytes > 0 ? historyRotateBytes : SourceHistory::kDefaultRotateBytes);
	}

	void Monitor::Record(const std::string& row, const std::string& extras)
	{
		historyLog.Append(Clock() + "," + row + extras);
	}

	void Monitor::FlushHistory(bool force)
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			const auto now = std::chrono::steady_clock::now();
			if (!historyLog.IsOpen() || !historyLog.Dirty() || (!force && now - lastFlush < std::chrono::seconds(5))) return;
			lastFlush = now;
		}
		// Append the queued rows (worker thread only; the log's queue lock is never held across the disk write).
		historyLog.Flush();
		// A failed write or dropped rows are visible: one log line each, and the standing note on the status line.
		std::string note;
		while (historyLog.TakeNotice(note))
			DebugLog::Log("%s", note.c_str());
		const std::string status = historyLog.Status();
		std::lock_guard<std::mutex> lock(mutex);
		snapshot.historyNote = status;
	}

	void Monitor::Release(pl_gpu g)
	{
		for (int i = 0; i < 2; ++i)
		{
			if (busy[i]) FinishSequence(pendingMeta[i].sequence);   // frame-bound: a copy that will never be analysed
			if (ring[i] && g) pl_buf_destroy(g, &ring[i]);
			ring[i] = nullptr;
			busy[i] = false;
		}
		if (LedDrive::NativeTexReadback* native = Native(nativeHolder))
			native->Release(g);
		nativeHolder.reset();
		nativeTried = false;
		nativeReadbackFailed.store(false, std::memory_order_release);
		gpu = nullptr;
		if (const void* prevHost = boundHost.exchange(nullptr, std::memory_order_acq_rel))
			VpUnit::CodingEvidence::SummaryRegistry::Instance().SetForensicWanted(prevHost, false);
		sceneOwnerHost.store(nullptr, std::memory_order_release);
		sceneDemand.Clear(this);
		if (chainEnabled.load(std::memory_order_acquire) && chainEst)
			chainEst->DetachTap();
	}

	void Monitor::PostDiscontinuity(const char* cause)
	{
		std::lock_guard<std::mutex> lock(postMutex);
		// Bounded while no frame runs. Each cause is one era change, so the newest are kept; a dropped one is counted and shown.
		if (postedCauses.size() >= 64)
		{
			postedCauses.erase(postedCauses.begin());
			postedDropped.fetch_add(1, std::memory_order_relaxed);
		}
		postedCauses.emplace_back(cause ? cause : "discontinuity");
		postedAny.store(true, std::memory_order_release);
	}

	void Monitor::ApplyPostedDiscontinuities()
	{
		if (!postedAny.load(std::memory_order_acquire)) return;
		std::vector<std::string> causes;
		{
			std::lock_guard<std::mutex> lock(postMutex);
			causes.swap(postedCauses);
			postedAny.store(false, std::memory_order_release);
		}
		for (const std::string& text : causes) Discontinuity(text.c_str());
	}

	void Monitor::Discontinuity(const char* cause)
	{
		DiscontinuityImpl(cause, nullptr);
	}

	void Monitor::DiscontinuityWithWindowForTest(const char* cause, const std::function<void()>& inWindow)
	{
		DiscontinuityImpl(cause, &inWindow);
	}

	void Monitor::DiscontinuityImpl(const char* cause, const std::function<void()>* inWindow)
	{
		// SR-10: the caller's text is copied (it may be a stack buffer); only owned text crosses to the worker.
		const std::string text = cause ? cause : "discontinuity";
		GeneralRate::NoteFallback(cutJudgeRateFallback, true, "source-resolution cut judge", 0.0);
		{
			std::lock_guard<std::mutex> aheadLock(aheadMutex);
			ClearAheadEventLocked();
		}
		{
			std::lock_guard<std::mutex> judgeLock(frameJudgeMutex);
			frameJudge.Reset();
			u7AheadHistory.clear();
		}
		if (chainEnabled.load(std::memory_order_acquire)) chainEst->NoteDiscontinuity(text.c_str());   // any thread: a leaf lock
		// A new era (results and jobs of the old one are dropped), taking effect at the render thread's next Frame / AutoFactor.
		// SR-4: the epoch moves BEFORE the cause is published, so a worker that sees the cause also sees the new epoch.
		lastFrameBoundSeconds.store(-1.0, std::memory_order_release);
		const uint64_t newEpoch = epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
		discontinuityEpoch.store(newEpoch, std::memory_order_release);
		{
			std::lock_guard<std::mutex> causeLock(causeMutex);
			pendingCauseText = text;
			renderCauseText = text;
			haveRenderCause = true;
		}
		discontinuityPending.store(true, std::memory_order_release);
		if (inWindow != nullptr && *inWindow) (*inWindow)();   // test seam only
		autoReset.store(true, std::memory_order_release);
		wake.notify_all();
	}

	std::string Monitor::ReWalkCauseText() const
	{
		std::lock_guard<std::mutex> causeLock(causeMutex);
		return aheadReWalkCauseText;
	}

	Snapshot Monitor::Read() const
	{
		const std::string chainText = chainEnabled.load(std::memory_order_acquire) ? ChainStatusCached() : std::string();
		const std::string heldText = ConventionNote();
		std::string u7Why, p4Why;
		{
			std::lock_guard<std::mutex> lock(sharedReaderMutex);
			u7Why = u7SceneFallbackWhyLast;
			p4Why = p4StatsFallbackWhyLast;
		}
		const unsigned long long u7Shared = u7SceneSharedCount.load(std::memory_order_relaxed);
		const unsigned long long u7Fallback = u7SceneFallbackCount.load(std::memory_order_relaxed);
		const unsigned long long p4Shared = p4StatsSharedCount.load(std::memory_order_relaxed);
		const unsigned long long p4Fallback = p4StatsFallbackCount.load(std::memory_order_relaxed);
		std::lock_guard<std::mutex> lock(mutex);
		if (!frameBound.load(std::memory_order_acquire))
		{
			Snapshot plain = snapshot;
			plain.chainNote = chainText;
			plain.conventionNote = heldText;
			plain.u7SceneShared = u7Shared;
			plain.u7SceneFallback = u7Fallback;
			plain.u7SceneFallbackWhy = u7Why;
			plain.p4StatsShared = p4Shared;
			plain.p4StatsFallback = p4Fallback;
			plain.p4StatsFallbackWhy = p4Why;
			plain.nativeReadbackFailed = nativeReadbackFailed.load(std::memory_order_acquire);
			plain.waitsMissed = waitsMissed.load(std::memory_order_relaxed);
			plain.lastWaitMissCause = lastWaitMissCause;
			plain.lastWaitMissFramesLate = lastWaitMissFramesLate;
			plain.lastWaitMissAnalyseMs = lastWaitMissAnalyseMs;
			plain.waitMissLatePoll = waitMissLatePollCount.load(std::memory_order_relaxed);
			plain.waitMissDropOrBacklog = waitMissDropOrBacklogCount.load(std::memory_order_relaxed);
			plain.waitMissTimeout = waitMissTimeoutCount.load(std::memory_order_relaxed);
			plain.aheadMissed = aheadMissedCount.load(std::memory_order_relaxed);
			plain.aheadReWalkFrames = aheadReWalkFrames.load(std::memory_order_relaxed);
			plain.postedDropped = postedDropped.load(std::memory_order_relaxed);
			plain.aheadReWalkCause = ReWalkCauseText();
			return plain;
		}
		// Frame-bound: the released analysis; the GPU-side status and the counters are live.
		Snapshot out = visible;
		out.chainNote = chainText;
		out.conventionNote = heldText;
		out.u7SceneShared = u7Shared;
		out.u7SceneFallback = u7Fallback;
		out.u7SceneFallbackWhy = u7Why;
		out.p4StatsShared = p4Shared;
		out.p4StatsFallback = p4Fallback;
		out.p4StatsFallbackWhy = p4Why;
		out.nativeReadbackFailed = nativeReadbackFailed.load(std::memory_order_acquire);
		out.notRead = snapshot.notRead;
		out.error = snapshot.error;
		out.frameBound = true;
		out.frameLead = frameLead.load(std::memory_order_acquire);
		out.heldNow = static_cast<unsigned>(heldCount);
		out.heldDropped = heldDropped.load(std::memory_order_relaxed);
		out.heldStale = heldStale.load(std::memory_order_relaxed);
		out.jobsDropped = jobsDropped.load(std::memory_order_relaxed);
		out.submitSkipped = submitSkipped.load(std::memory_order_relaxed);
		out.engagedReactive = engagedReactive.load(std::memory_order_relaxed);
		out.aheadMissed = aheadMissedCount.load(std::memory_order_relaxed);
		out.waitsMissed = waitsMissed.load(std::memory_order_relaxed);
		out.lastWaitMissCause = lastWaitMissCause;
		out.lastWaitMissFramesLate = lastWaitMissFramesLate;
		out.lastWaitMissAnalyseMs = lastWaitMissAnalyseMs;
		out.waitMissLatePoll = waitMissLatePollCount.load(std::memory_order_relaxed);
		out.waitMissDropOrBacklog = waitMissDropOrBacklogCount.load(std::memory_order_relaxed);
		out.waitMissTimeout = waitMissTimeoutCount.load(std::memory_order_relaxed);
		out.clockStepsBack = clockStepsBack.load(std::memory_order_relaxed);
		out.aheadReWalkFrames = aheadReWalkFrames.load(std::memory_order_relaxed);
		out.postedDropped = postedDropped.load(std::memory_order_relaxed);
		out.aheadReWalkCause = ReWalkCauseText();
		return out;
	}


	// ---- source identity (doc 61, P14) -------------------------------------------------------------------------------
	void Monitor::SetSourceIdMode(SourceIdMode mode)
	{
		sourceIdRequested.store(static_cast<int>(mode), std::memory_order_release);
		ApplySourceIdMode();
	}

	void Monitor::SetOriginalPathway(bool on)
	{
		originalPathway.store(on, std::memory_order_release);
		ApplySourceIdMode();
	}

	void Monitor::ApplySourceIdMode()
	{
		// The Original pathway forces source identity off (doc 78 D16: Bill has no source-resolution feature to extend).
		const SourceIdMode mode = originalPathway.load(std::memory_order_acquire) ? SourceIdMode::Off
			: static_cast<SourceIdMode>(sourceIdRequested.load(std::memory_order_acquire));
		const int was = sourceIdMode.exchange(static_cast<int>(mode), std::memory_order_acq_rel);
		const void* const ownerHost = sceneOwnerHost.load(std::memory_order_acquire);
		const void* const targetHost = ownerHost ? ownerHost : boundHost.load(std::memory_order_acquire);
		if (targetHost != nullptr)
			VpUnit::CodingEvidence::SummaryRegistry::Instance().SetForensicWanted(targetHost, ownerHost != nullptr && mode != SourceIdMode::Off);
		if (originalPathway.load(std::memory_order_acquire) && chainEnabled.load(std::memory_order_acquire) && chainEst)
			chainEst->DetachTap();
		if (was == static_cast<int>(SourceIdMode::Off) && mode != SourceIdMode::Off)
		{
			sourceId.Held().Reset();   // records from before an off period must not read as fresh (HeldState is mutex-guarded)
			sourceIdResetPending.store(true, std::memory_order_release);
		}
		if (chainEnabled.load(std::memory_order_acquire))
		{
			chainEst->SetOriginalPathway(originalPathway.load(std::memory_order_acquire));   // the estimator's own status says "Original pathway"
			chainEst->SetMode(mode == SourceIdMode::On ? SourceIdentity::Chain::EstimatorMode::On :
				(mode == SourceIdMode::Shadow ? SourceIdentity::Chain::EstimatorMode::Shadow : SourceIdentity::Chain::EstimatorMode::Off));
		}
	}

	namespace
	{
		double ClockNow(double seconds)
		{
			return seconds >= 0.0 ? seconds : std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}
	}

	SourceIdentity::QualityView Monitor::QualityView(double seconds) const
	{
		return QualityViewOf(Read(), seconds);
	}

	double Monitor::ViewNow(double seconds) const
	{
		if (seconds >= 0.0)
			return ClockNow(seconds);
		if (frameBound.load(std::memory_order_acquire))
		{
			const double lastSec = lastFrameBoundSeconds.load(std::memory_order_acquire);
			if (lastSec >= 0.0)
				return ClockNow(lastSec);
		}
		return ClockNow(-1.0);
	}

	double Monitor::SharedQuality(const Snapshot& s, SourceIdentity::QualityConsumer who, double seconds, double* effectiveBitsOut) const
	{
		const SourceIdentity::QualityView v = QualityViewOf(s, seconds);
		if (v.fallback.engaged)
			qualityFallbackReads[static_cast<size_t>(who)].fetch_add(1, std::memory_order_relaxed);
		if (effectiveBitsOut != nullptr)
			*effectiveBitsOut = v.effectiveBits;
		return v.quality;
	}

	Monitor::ScalingForensics Monitor::ReadScalingForensics(uint64_t seq, int delivW, int delivH, int cropW, int cropH, double seconds) const
	{
		ScalingForensics out{};
		if (!SourceIdConsensus())
			return out;
		const int64_t nowUs = static_cast<int64_t>(std::llround(ViewNow(seconds) * 1e6));
		if (delivW > 0 && delivH > 0)
		{
			SourceGeometry::Record gRec{};
			unsigned geoCause = 0u;
			if (ReadGeometry(gRec, geoCause, seq) &&
				(gRec.flags & SourceIdentity::Geometry::kFlagShadow) == 0u &&
				gRec.Cause(seq != 0 ? seq : SourceIdentity::Geometry::detail::kAnySeq, nowUs) == 0u)
			{
				SourceGeometry::ConfidentGeometry cg = SourceGeometry::ConfidentOf(gRec, SourceGeometry::Delivered{ delivW, delivH });
				if (!cg.AnyConfident() && (delivW != cropW || delivH != cropH) && cropW > 0 && cropH > 0)
					cg = SourceGeometry::ConfidentOf(gRec, SourceGeometry::Delivered{ cropW, cropH });
				if (cg.AnyConfident())
				{
					out.haveCodedRatio = true;
					out.codedRatioX = cg.axis[0].confident ? static_cast<float>(cg.axis[0].ratio) : 1.0f;
					out.codedRatioY = cg.axis[1].confident ? static_cast<float>(cg.axis[1].ratio) : 1.0f;
					float sharpConf = 0.0f;
					for (int a = 0; a < 2; ++a)
					{
						if (cg.axis[a].confident && cg.axis[a].sharpen.present && cg.axis[a].sharpen.amount > 0.0f)
						{
							const float c = cg.axis[a].sharpen.conf;
							const float unit = std::isfinite(c) ? (std::max)(0.0f, (std::min)(1.0f, c)) : 0.0f;
							sharpConf = (std::max)(sharpConf, unit);
						}
					}
					out.upstreamSharpenConf = sharpConf;
				}
			}
		}
		SourceIdentity::Record idRec{};
		if (sourceId.Held().ReadLatest(seq, idRec) &&
			idRec.unitVersion == SourceIdentity::kUnitVersion &&
			(idRec.flags & SourceIdentity::kFlagConsensusOn) != 0u &&
			(idRec.flags & SourceIdentity::kFlagShadow) == 0u &&
			idRec.maxAgeUs > 0 && nowUs >= idRec.timeUs && (nowUs - idRec.timeUs) <= idRec.maxAgeUs &&
			idRec.bitDepthOrigin != 0u &&
			std::isfinite(idRec.quantStepCodes) && idRec.quantStepCodes > 0.0f)
		{
			out.haveQuantStep = true;
			out.quantStepCodes10 = idRec.quantStepCodes;
		}
		return out;
	}

	SourceIdentity::QualityView Monitor::QualityViewOf(const Snapshot& s, double seconds) const
	{
		SourceIdentity::ClassicalQuality c;
		c.reading = s.reading;
		VpUnit::SourceQuality::CopyClassical(c, s);   // U12
		c.effectiveBits = s.effectiveBits;
		const bool on = SourceIdConsensus();
		if (!on)
			return SourceIdentity::View(nullptr, c, false, 0);
		SourceIdentity::Record rec;
		const bool have = sourceId.Held().ReadLatest(0, rec);
		return SourceIdentity::View(have ? &rec : nullptr, c, true, static_cast<int64_t>(std::llround(ViewNow(seconds) * 1e6)));
	}

	std::string Monitor::SourceIdStatusLine(double seconds) const
	{
		if (OriginalPathway())
			return "Source identity: off (Original pathway)";
		if (GetSourceIdMode() == SourceIdMode::Shadow)
			return "Source identity: shadow (classical decides)";
		const SourceIdentity::QualityView v = QualityView(seconds);
		SourceIdentity::Record rec;
		const bool have = sourceId.Held().ReadLatest(0, rec);
		std::string line = SourceIdentity::StatusLine(v, have ? &rec : nullptr);
		if (have && SourceIdConsensus())
		{
			const Snapshot fs = Read();
			if (!fs.forensicStatusText.empty())
				line += " | " + fs.forensicStatusText;
		}
		// With a chain estimator wired: say what it reads, or why the classical voters decide ("classical (chain: ...)").
		const SourceIdentity::Geometry::HeldState* source = geometrySource.load(std::memory_order_acquire);
		if (source != nullptr && SourceIdConsensus())
		{
			namespace Geo = SourceIdentity::Geometry;
			Geo::Record grec;
			unsigned geoCause = 0;
			const bool haveGeo = ReadGeometry(grec, geoCause);
			const Snapshot s = Read();
			Geo::Delivered delivered;
			delivered.width = s.nativeWidth;
			delivered.height = s.nativeHeight;
			const int64_t nowUs = static_cast<int64_t>(std::llround(ViewNow(seconds) * 1e6));
			const Geo::ConfidentGeometry confident = Geo::Confident(haveGeo ? &grec : nullptr, delivered, nowUs, Geo::Consumer::Status,
				Geo::detail::kAnySeq, haveGeo ? 0u : geoCause);
			const Geo::ProvisionalGeometry provisional = Geo::Provisional(haveGeo ? &grec : nullptr, delivered, nowUs,
				Geo::Consumer::Status, Geo::detail::kAnySeq, haveGeo ? 0u : geoCause);
			line += " | " + Geo::ChainStatusText(confident, provisional);
			// SID r2 (L6): a held single-axis re-base is visible here (not only in the debug log) while it lasts.
			const int heldAxis = singleAxisHeldAxis.load(std::memory_order_acquire);
			if (heldAxis == 0 || heldAxis == 1)
			{
				char buf[160];
				const double r = singleAxisHeldRatio.load(std::memory_order_acquire);
				const char* named = NamedHoldName(heldAxis == 0 ? r : 1.0, heldAxis == 0 ? 1.0 : r);
				if (named != nullptr)   // a named parked entry (owner 2026-11-11)
					std::snprintf(buf, sizeof(buf), " | held: %s (single-axis re-base parked; %s %.4f)", named, heldAxis == 0 ? "H" : "V", r);
				else
					std::snprintf(buf, sizeof(buf), " | single-axis re-base held (%s %.4f; two axes are required)", heldAxis == 0 ? "H" : "V", r);
				line += buf;
			}
		}
		return line;
	}

	bool Monitor::ConventionApplies() const
	{
		return rebaseConventionOnly.load(std::memory_order_acquire) && !OriginalPathway();
	}

	namespace
	{
		// SID r2 (owner 2026-11-11): a re-base of rH x rV on the delivered W x H raster is a TWO-AXIS CONVENTIONAL pair: one listed,
		// non-parked Scaling::GeometrySet geometry (the published list; no geometry law here).
		bool ConventionalRebase(double rH, double rV, int W, int H)
		{
			if (W <= 0 || H <= 0 || !(rH < 1.0) || !(rV < 1.0))
				return false;
			const int nx = static_cast<int>(std::lround(rH * W));
			const int ny = static_cast<int>(std::lround(rV * H));
			return Scaling::GeometrySet::AgreeingPair(nx, W, ny, H, W, H);
		}
	}

	const char* Monitor::NamedHoldName(double rH, double rV) const
	{
		const Scaling::GeometrySet::Geometry* e = Scaling::GeometrySet::RecogniseParked(rH, rV,
			conventionRasterW.load(std::memory_order_acquire), conventionRasterH.load(std::memory_order_acquire),
			geometryDetectMask.load(std::memory_order_acquire));
		return e != nullptr ? e->name : nullptr;
	}

	const char* Monitor::NamedHold(double rH, double rV, bool count)
	{
		namespace G = Scaling::GeometrySet;
		const G::Geometry* e = G::RecogniseParked(rH, rV, conventionRasterW.load(std::memory_order_acquire),
			conventionRasterH.load(std::memory_order_acquire), geometryDetectMask.load(std::memory_order_acquire));
		if (e == nullptr)
			return nullptr;
		const int i = G::IndexOf(e);
		if (count && !OriginalPathway() && i >= 0 && i < 32)
		{
			const unsigned n = namedHoldCounts[i].fetch_add(1u, std::memory_order_acq_rel) + 1u;
			DebugLog::Log("source_resolution: held: %s (re-base parked; H %.4f x V %.4f; episode %u of this entry)", e->name, rH, rV, n);
			char field[200];
			std::snprintf(field, sizeof(field), "held %s (%s) H %.4f x V %.4f episode %u", e->name, e->id, rH, rV, n);
			std::lock_guard<std::mutex> lock(mutex);
			Record("convention_held" + std::string(12, ',') + SourceHistory::Field(field));
		}
		return e->name;
	}

	unsigned Monitor::NamedHoldCount(const char* id) const
	{
		std::size_t count = 0;
		const Scaling::GeometrySet::Geometry* g = Scaling::GeometrySet::Geometries(count);
		for (std::size_t i = 0; i < count && i < 32; ++i)
			if (id != nullptr && std::string(id) == g[i].id)
				return namedHoldCounts[i].load(std::memory_order_acquire);
		return 0u;
	}

	bool Monitor::SetGeometryDetect(const std::string& value)
	{
		{
			std::lock_guard<std::mutex> lock(geometryDetectMutex);
			if (geometryDetectSet && value == geometryDetectValue)
				return false;   // unchanged: not re-parsed (audit LOW-1)
			geometryDetectValue = value;
			geometryDetectSet = true;
		}
		Scaling::GeometrySet::DetectMask mask = 0u;
		std::string unknown;
		Scaling::GeometrySet::ParseDetect(value, mask, unknown);
		geometryDetectMask.store(mask, std::memory_order_release);
		std::lock_guard<std::mutex> lock(geometryDetectMutex);
		if (unknown != geometryDetectUnknown && !unknown.empty())
			DebugLog::Log("source_geometry_detect: unknown entries ignored: %s", unknown.c_str());
		geometryDetectUnknown = unknown;
		return true;
	}

	FallbackCatalog::Decision Monitor::GeometryDetectFallback() const
	{
		std::lock_guard<std::mutex> lock(geometryDetectMutex);
		return FallbackCatalog::GeometryDetectUnknown(geometryDetectUnknown);
	}

	std::string Monitor::ConventionNote() const
	{
		if (OriginalPathway())
			return std::string();   // F3: the Original pathway holds nothing (no stale note)
		const int kind = conventionHeldKind.load(std::memory_order_acquire);
		const double h = conventionHeldH.load(std::memory_order_acquire), v = conventionHeldV.load(std::memory_order_acquire);
		char buf[160];
		// A held reading that is one named parked (detect-only) entry is shown by its name (owner 2026-11-11).
		const char* named = kind == 1 || kind == 2 ? NamedHoldName(h, v) : nullptr;
		if (named != nullptr)
		{
			// F169: inspect both H and V axes directly so asymmetric two-axis HD-in-4K (e.g. 1440x1080 in 2160)
			// is never mislabelled as single-axis.
			const bool twoAxes = (h < 1.0 && v < 1.0) || (h > 1.0 && v > 1.0);
			std::snprintf(buf, sizeof(buf), "held: %s (%s re-base parked; H %.4f x V %.4f)", named, twoAxes ? "anamorphic" : "single-axis", h, v);
			return buf;
		}
		if (kind == 1)
		{
			std::snprintf(buf, sizeof(buf), "single-axis re-base held (%s %.4f; two axes are required)", h < 1.0 ? "H" : "V", h < 1.0 ? h : v);
			return buf;
		}
		if (kind == 2)
		{
			std::snprintf(buf, sizeof(buf), "re-base held (non-standard size H %.4f x V %.4f; only listed two-axis sizes are re-based)", h, v);
			return buf;
		}
		// The consensus's own single-axis hold (L6; until now on SourceIdStatusLine only).
		const int axis = singleAxisHeldAxis.load(std::memory_order_acquire);
		if (axis == 0 || axis == 1)
		{
			const double r = singleAxisHeldRatio.load(std::memory_order_acquire);
			const char* l6 = NamedHoldName(axis == 0 ? r : 1.0, axis == 0 ? 1.0 : r);
			if (l6 != nullptr)
			{
				std::snprintf(buf, sizeof(buf), "held: %s (single-axis re-base parked; %s %.4f)", l6, axis == 0 ? "H" : "V", r);
				return buf;
			}
			std::snprintf(buf, sizeof(buf), "single-axis re-base held (%s %.4f; two axes are required)", axis == 0 ? "H" : "V",
				singleAxisHeldRatio.load(std::memory_order_acquire));
			return buf;
		}
		return std::string();
	}

	FallbackCatalog::Decision Monitor::ConventionHoldFallback() const
	{
		return FallbackCatalog::SourceResolutionHeld(ConventionNote());
	}

	bool Monitor::ConventionHoldChanged(FallbackCatalog::Decision& out)
	{
		HoldKey k;
		k.original = OriginalPathway();
		k.kind = conventionHeldKind.load(std::memory_order_acquire);
		k.h = conventionHeldH.load(std::memory_order_acquire);
		k.v = conventionHeldV.load(std::memory_order_acquire);
		k.axis = singleAxisHeldAxis.load(std::memory_order_acquire);
		k.ratio = singleAxisHeldRatio.load(std::memory_order_acquire);
		k.rasterW = conventionRasterW.load(std::memory_order_acquire);
		k.rasterH = conventionRasterH.load(std::memory_order_acquire);
		k.mask = geometryDetectMask.load(std::memory_order_acquire);
		if (seenHoldValid && k == seenHold)
			return false;   // the note's text is built only on a change (audit LOW-1)
		seenHold = k;
		seenHoldValid = true;
		out = ConventionHoldFallback();
		return true;
	}

	FallbackCatalog::Decision Monitor::SourceIdGateFallback() const
	{
		std::lock_guard<std::mutex> lock(gateMutex);
		return gateDecision;
	}

	void Monitor::SetGeometrySource(const SourceIdentity::Geometry::HeldState* held)
	{
		geometrySource.store(held, std::memory_order_release);
		sourceId.SetGeometrySource(held);
	}

	FallbackCatalog::Decision Monitor::SourceIdGeometryFallback() const
	{
		std::lock_guard<std::mutex> lock(gateMutex);
		return geometryDecision;
	}

	// ---- the chain estimator --------------------------------------------------------------------------------------------
	void Monitor::SetStreamKey(uint64_t key)
	{
		streamKey.store(key, std::memory_order_release);
		if (chainEnabled.load(std::memory_order_acquire)) chainEst->SetStreamKey(key);
	}

	void Monitor::SetSourceIdSafetyRules(bool on) { chainEst->SetSafetyRules(on); }
	void Monitor::SetSourceIdLatchAbrTrigger(bool on) { chainEst->SetLatchAbrStepTrigger(on); }
	void Monitor::SetChainJointLatch(const SourceIdentity::Chain::JointLatchSettings& s)
	{
		chainEst->SetJointLatchSettings(s);
		chainJointLatchOn.store(chainEst->GetJointLatchSettings().enabled, std::memory_order_release);   // the gated value the estimator keeps
	}
	void Monitor::SetChainStepMark(const SourceIdentity::Chain::StepMarkSettings& s)
	{
		chainEst->SetStepMarkSettings(s);
		chainStepMarkOn.store(chainEst->GetStepMarkSettings().enabled, std::memory_order_release);
	}
	void Monitor::SetChainConventionProposals(bool on) { chainEst->SetConventionDrivenProposals(on); }
	void Monitor::SetChainEdgeStats(const SourceIdentity::Chain::EdgeStatsSettings& s, bool empiricalFloor)
	{
		chainEst->SetEdgeStatsSettings(s, empiricalFloor);
	}
	void Monitor::SetSourceIdBlockClassicalAlone(bool on)
	{
		std::lock_guard<std::mutex> evidenceGuard(evidenceMutex);
		sourceId.SetBlockClassicalAloneEntry(on);
	}

	void Monitor::SetChainEnabled(bool on)
	{
		namespace Chain = SourceIdentity::Chain;
		chainEnabled.store(on, std::memory_order_release);
		if (on)
		{
			SetGeometrySource(&chainEst->Held());
			chainEst->SetOriginalPathway(originalPathway.load(std::memory_order_acquire));
			const SourceIdMode mode = GetSourceIdMode();
			chainEst->SetMode(mode == SourceIdMode::On ? Chain::EstimatorMode::On :
				(mode == SourceIdMode::Shadow ? Chain::EstimatorMode::Shadow : Chain::EstimatorMode::Off));
			ApplyChainEvidence();
		}
		else
		{
			chainEst->SetMode(Chain::EstimatorMode::Off);
			if (geometrySource.load(std::memory_order_acquire) == &chainEst->Held())
				SetGeometrySource(nullptr);
		}
	}

	void Monitor::SetChainTap(const void* owner)
	{
		chainTapExplicit.store(owner != nullptr, std::memory_order_release);
		if (owner != nullptr) chainEst->AttachTap(owner);
		else chainEst->DetachTap();
	}

	std::string Monitor::ChainStatusCached() const
	{
		std::lock_guard<std::mutex> g(chainStatusMutex);
		const auto now = std::chrono::steady_clock::now();
		if (!chainStatusValid || now - chainStatusAt > std::chrono::milliseconds(500))
		{
			std::string t = chainEst->StatusLine();
			const std::string evidence = chainEst->EvidenceStatusText();
			if (evidence != "evidence: off")
				t += " | " + evidence;
			t += " | " + SourceIdentity::Chain::StatusDetail::ChromaOriginStatusText();
			std::string notice;
			while (chainEst->TakeNotice(notice))   // one-time notices: the log, and the status line for 30 s
			{
				DebugLog::Log("%s", notice.c_str());
				chainNotice = notice;
				chainNoticeAt = now;
			}
			if (!chainNotice.empty() && now - chainNoticeAt < std::chrono::seconds(30))
				t += " | " + chainNotice;
			chainStatusText = t;
			chainStatusAt = now;
			chainStatusValid = true;
		}
		return chainStatusText;
	}

	void Monitor::ApplyChainEvidenceLocked()
	{
		namespace Chain = SourceIdentity::Chain;
		const std::string folder = !chainEvidenceFolder.empty() ? chainEvidenceFolder :
			(chainHistoryFolder.empty() ? std::string() : Chain::JoinPath(chainHistoryFolder, "sid-evidence"));
		Chain::EvidenceLevel level = Chain::EvidenceLevel::Off;
		Chain::ParseEvidenceLevel(chainEvidenceLevel, level);
		chainEst->SetEvidence(folder, level);
	}

	void Monitor::ApplyChainEvidence()
	{
		std::lock_guard<std::mutex> lock(mutex);
		ApplyChainEvidenceLocked();
	}

	bool Monitor::SetChainEvidence(const std::string& folder, const std::string& level)
	{
		SourceIdentity::Chain::EvidenceLevel parsed = SourceIdentity::Chain::EvidenceLevel::Off;
		if (!SourceIdentity::Chain::ParseEvidenceLevel(level, parsed))
			return false;
		std::lock_guard<std::mutex> lock(mutex);
		chainEvidenceFolder = folder;
		chainEvidenceLevel = SourceIdentity::Chain::EvidenceLevelText(parsed);
		ApplyChainEvidenceLocked();
		return true;
	}

#if defined(VP_SID_EVALUATION_BUILD)
	void Monitor::SetChainEstimatorForTest(std::unique_ptr<SourceIdentity::Chain::ChainEstimator> estimator)
	{
		if (!estimator || chainEnabled.load(std::memory_order_acquire)) return;   // never swapped under a running chain
		if (chainEst) chainEst->Stop();
		chainEst = std::move(estimator);
		chainJointLatchOn.store(chainEst ? chainEst->GetJointLatchSettings().enabled : false, std::memory_order_release);
		chainStepMarkOn.store(chainEst ? chainEst->GetStepMarkSettings().enabled : false, std::memory_order_release);
	}
#endif

	void Monitor::RequestChainEvidenceDump(const std::string& why) { chainEst->RequestEvidenceDump(why); }
	bool Monitor::TakeChainNotice(std::string& text) { return chainEst->TakeNotice(text); }
	std::string Monitor::ChainStatusLine() const { return chainEst->StatusLine(); }
	std::string Monitor::ChainDetailText() const { return chainEst->DetailText(); }
	std::string Monitor::ChainEvidenceStatusText() const { return chainEst->EvidenceStatusText(); }

	Monitor::GeometryViews Monitor::GeometryView(double seconds) const
	{
		namespace Geo = SourceIdentity::Geometry;
		GeometryViews v;
		Geo::Record rec;
		unsigned cause = 0;
		const bool have = ReadGeometry(rec, cause);
		const Snapshot s = Read();
		Geo::Delivered delivered;
		delivered.width = s.nativeWidth;
		delivered.height = s.nativeHeight;
		const int64_t nowUs = static_cast<int64_t>(std::llround(ViewNow(seconds) * 1e6));
		v.confident = Geo::Confident(have ? &rec : nullptr, delivered, nowUs, Geo::Consumer::Status, ~0ull, cause);
		v.provisional = Geo::Provisional(have ? &rec : nullptr, delivered, nowUs, Geo::Consumer::QualityPattern, ~0ull, cause);
		return v;
	}

	bool Monitor::ReadGeometry(SourceGeometry::Record& rec, unsigned& cause, uint64_t seq) const
	{
		cause = 0;
		const SourceGeometry::HeldState* source = geometrySource.load(std::memory_order_acquire);
		if (source == nullptr)
		{
			cause = SourceGeometry::kCauseAbsent;
			return false;
		}
		if (!source->ReadLatest(seq, rec, &cause))
			return false;   // nothing yet (absent), another unit version or a corrupt record: the cause is named
		if (rec.evalSeq < sourceId.GeometryFloor())
		{
			cause = SourceGeometry::kCauseAbsent;   // sealed before the last discontinuity: as if nothing were published
			return false;
		}
		return true;
	}

	int Monitor::ApplySourceIdRebase(SourceIdentity::IndicatorPort& port)
	{
		SourceIdentity::Record rec;
		if (!SourceIdConsensus() || !sourceId.Held().ReadLatest(0, rec))
			return 0;
		return sourceIdRebase.Poll(rec, port);
	}

	Monitor::IdGate Monitor::SourceIdGate(double now)
	{
		IdGate g;
		g.on = SourceIdConsensus();
		if (!g.on)
		{
			std::lock_guard<std::mutex> lock(gateMutex);
			if (gateDecision.engaged || gateDecision.id.empty())
				gateDecision = FallbackCatalog::Released("product.source_quality");
			return g;
		}
		SourceIdentity::Record rec;
		const char* why = nullptr;
		if (!sourceId.Held().ReadLatest(0, rec))
			why = "no record";
		else if (rec.unitVersion != SourceIdentity::kUnitVersion)
			why = "unit version";
		else if ((rec.flags & SourceIdentity::kFlagShadow) != 0)
			why = "shadow record";   // a shadow record is for logs only: never an input (defence in depth)
		else
		{
			const int64_t nowUs = static_cast<int64_t>(std::llround(now * 1e6));
			if (rec.maxAgeUs > 0 && (nowUs - rec.timeUs > rec.maxAgeUs || nowUs < rec.timeUs - rec.maxAgeUs))
				why = "stale";
		}
		{
			std::lock_guard<std::mutex> lock(gateMutex);
			gateDecision = why ? FallbackCatalog::ProductFallback("product.source_quality", std::string("auto engage: ") + why)
				: FallbackCatalog::Released("product.source_quality");
		}
		if (why)
			return g;
		g.fresh = true;
		g.latchedH = rec.Latched(SourceIdentity::Field::AxisH);
		g.latchedV = rec.Latched(SourceIdentity::Field::AxisV);
		g.ratioH = g.latchedH ? rec.ratioH : 1.0;
		g.ratioV = g.latchedV ? rec.ratioV : 1.0;
		g.seq = rec.seq;
		g.timeUs = rec.timeUs;
		return g;
	}

	std::string Monitor::NotReadReason(const pl_frame& source)
	{
		const pl_tex luma = source.num_planes > 0 ? source.planes[0].texture : nullptr;
		if (!luma) return "no source";
		// Dolby Vision used to be skipped as a "packed signal"; its planes are the
		// unpacked 12-bit IPT (I in planes[0]), so it is read like YCbCr luma.
		if (!luma->params.sampleable) return "source not sampleable";
		return std::string();
	}

	void Monitor::PrepareGpu(pl_gpu g)
	{
		if (gpu && gpu != g) Release(nullptr);
		gpu = g;
		if (!nativeTried)
		{
			// D3D11: two native staging slots of the whole tile buffer (once per GPU).
			nativeTried = true;
			const bool isD3d11 = gpu && pl_d3d11_get(gpu) != nullptr;
			std::shared_ptr<LedDrive::NativeTexReadback> created = std::make_shared<LedDrive::NativeTexReadback>();
			const int rows = (kMaxTiles * kPixels + kReadbackWidth - 1) / kReadbackWidth;
			if (created->Create(gpu, 2, kReadbackWidth, rows, DXGI_FORMAT_R32_FLOAT))
			{
				nativeHolder = created;
				nativeReadbackFailed.store(false, std::memory_order_release);
			}
			else
			{
				if (isD3d11)
					nativeReadbackFailed.store(true, std::memory_order_release);
				DebugLog::Log("Source resolution: the non-blocking tile readback is unavailable (not D3D11 or no staging); libplacebo's readback");
			}
		}
	}

	void Monitor::CollectFinished(double seconds, bool bound)
	{
		LedDrive::NativeTexReadback* const native = Native(nativeHolder);
		const bool isD3d11 = gpu && pl_d3d11_get(gpu) != nullptr;

		// Collect finished copies (never waits: D3D11, a DO_NOT_WAIT map of the staging copy;
		// elsewhere libplacebo's poll). On D3D11 without native staging, never fall back to
		// pl_buf_read (blocks for a GPU-frame stall on the render thread); fail the slot cleanly.
		for (int i = 0; i < 2; ++i)
		{
			if (!busy[i]) continue;
			if (!native && isD3d11)
			{
				Job done = pendingMeta[i];
				busy[i] = false;
				FinishSequence(done.sequence);
				Fail("the non-blocking tile readback is unavailable", seconds);
				continue;
			}
			bool nativeFailed = false;
			if (native)
			{
				const LedDrive::ReadState state = native->Poll(i);
				if (state == LedDrive::ReadState::Pending) continue;
				nativeFailed = state == LedDrive::ReadState::Failed;
			}
			else if (pl_buf_poll(gpu, ring[i], 0))
				continue;
			Job done = pendingMeta[i];
			const size_t count = static_cast<size_t>(done.tiles) * done.tileSize * done.tileSize;
			bool ok = false;
			if (native)
			{
				// Whole rows of the R32F image, then trimmed to the tiles' samples.
				const int rows = static_cast<int>((count + kReadbackWidth - 1) / kReadbackWidth);
				done.values.resize(static_cast<size_t>(rows) * kReadbackWidth);
				if (nativeFailed || !native->Read(i, done.values.data(), kReadbackWidth * sizeof(float), rows))
					DebugLog::Log("Source resolution: the native tile readback reported an error (HRESULT 0x%08lx)",
						static_cast<unsigned long>(native->LastError()));
				else
				{
					done.values.resize(count);
					ok = true;
				}
			}
			else
			{
				done.values.resize(count);
				ok = pl_buf_read(gpu, ring[i], 0, done.values.data(), done.values.size() * sizeof(float));
			}
			busy[i] = false;
			if (!ok)
			{
				FinishSequence(done.sequence);
				Fail("the readback failed", seconds);
				continue;
			}
			// R3 (resync_event on): a copy of a frame from before a FULL resync is not evidence of
			// the new source. Keys are 0 when not driven: never dropped.
			if (done.streamKey != streamKey.load(std::memory_order_acquire))
			{
				staleJobsDropped.fetch_add(1, std::memory_order_relaxed);
				FinishSequence(done.sequence);
				continue;
			}
			// Tests only (gate r3 2026-10-18): VP_TEST_SOURCE_MONITOR_DIGEST=1 logs a digest of the
			// tiles the monitor read, so a GPU test can show its input is bit-identical whatever
			// runs after it (the detail stages). Off in ordinary runs; read per readback (a few a
			// second) so a test process that keeps the renderer DLL loaded can switch it.
			char digestValue[8] = {};
			if (GetEnvironmentVariableA("VP_TEST_SOURCE_MONITOR_DIGEST", digestValue, sizeof(digestValue)) > 0 && digestValue[0] == '1')
			{
				uint64_t fnv = 1469598103934665603ull;
				const unsigned char* bytes = reinterpret_cast<const unsigned char*>(done.values.data());
				for (size_t b = 0; b < done.values.size() * sizeof(float); ++b) { fnv ^= bytes[b]; fnv *= 1099511628211ull; }
				DebugLog::Log("Source resolution input digest: tiles %d, tile %d, fnv %016llx", done.tiles, done.tileSize,
					static_cast<unsigned long long>(fnv));
			}
			{
				std::lock_guard<std::mutex> lock(mutex);
				if (bound)
				{
					// Frame-bound: a FIFO (no copy replaces another); overflow drops the oldest, counted.
					if (jobQueue.size() >= kJobQueueCap)
					{
						FinishSequence(jobQueue.front().sequence);
						jobQueue.pop_front();
						jobsDropped.fetch_add(1, std::memory_order_relaxed);
					}
					jobQueue.push_back(std::move(done));
				}
				else
				{
					job = std::move(done);   // a newer copy replaces one the worker has not started
					haveJob = true;
				}
			}
			wake.notify_all();
		}
	}

	std::string Monitor::NoteSource(const pl_frame& source, uint64_t sourceSequence, double raw)
	{
		// What the source is (a change is a discontinuity) and whether it can be read.
		const pl_tex luma = source.num_planes > 0 ? source.planes[0].texture : nullptr;
		const std::string notRead = NotReadReason(source);
		char sig[160];
		snprintf(sig, sizeof(sig), "%dx%d sys%d lev%d bits%d/%d/%d trc%d prim%d", luma ? luma->params.w : 0, luma ? luma->params.h : 0,
			static_cast<int>(source.repr.sys), static_cast<int>(source.repr.levels), source.repr.bits.sample_depth,
			source.repr.bits.color_depth, source.repr.bits.bit_shift, static_cast<int>(source.color.transfer), static_cast<int>(source.color.primaries));
		if (signature != sig)
		{
			if (!signature.empty()) Discontinuity("source format change");
			signature = sig;
		}
		// SR-12: judged here on the CPU from the luma size and the crop (the same placement law SubmitTiles uses), so it shows
		// after FrameBegin without a GPU pass. A source with no luma plane has its own not-read reason.
		pictureTooSmall = luma != nullptr && PlaceFor(source, frameBound.load(std::memory_order_acquire), nullptr, nullptr).empty();
		// SR-11: frame-bound with a source clock that does not move (no source or capture rate) stops the
		// analysis; shown, never silent. Two frames in a row without a step is the sign (one repeat can be a repeat).
		if (frameBound.load(std::memory_order_acquire) && haveRateRaw && raw == lastRateRaw) ++rateStalled;
		else rateStalled = 0;
		haveRateRaw = true;
		lastRateRaw = raw;
		// SR-12: a picture too small for the tile grid has nothing to measure (no place for a tile).
		std::string shown = notRead;
		if (shown.empty() && rateStalled >= 2) shown = "no rate";
		if (shown.empty() && pictureTooSmall) shown = "picture too small";
		if (shown != notReadLogged)
		{
			notReadLogged = shown;
			std::lock_guard<std::mutex> lock(mutex);
			snapshot.notRead = shown;
		}
		if (luma && chainEnabled.load(std::memory_order_acquire) && !originalPathway.load(std::memory_order_acquire))   // SR-9: Original feeds no estimator
		{
			// The frame's source time and active rectangle for the chain estimator (a short leaf lock, nothing else).
			const bool cropFinite = std::isfinite(source.crop.x0) && std::isfinite(source.crop.y0) &&
				std::isfinite(source.crop.x1) && std::isfinite(source.crop.y1);
			const float wf = static_cast<float>((std::max)(0, luma->params.w));
			const float hf = static_cast<float>((std::max)(0, luma->params.h));
			const float ax0 = cropFinite ? (std::max)(0.0f, (std::min)(wf, (std::min)(source.crop.x0, source.crop.x1))) : 0.0f;
			const float ay0 = cropFinite ? (std::max)(0.0f, (std::min)(hf, (std::min)(source.crop.y0, source.crop.y1))) : 0.0f;
			const float ax1 = cropFinite ? (std::max)(0.0f, (std::min)(wf, (std::max)(source.crop.x0, source.crop.x1))) : 0.0f;
			const float ay1 = cropFinite ? (std::max)(0.0f, (std::min)(hf, (std::max)(source.crop.y0, source.crop.y1))) : 0.0f;
			const bool hasCrop = cropFinite && ax1 > ax0 && ay1 > ay0;
			if (!chainTapExplicit.load(std::memory_order_acquire) && (chainProbe++ % 60u) == 0u)
			{
				const void* tapHost = boundHost.load(std::memory_order_acquire);
				if (tapHost != nullptr && VpFrameAnalysis::SourceFrameTap::StoreFor(tapHost) != nullptr)
					chainEst->AttachTap(tapHost);
				else
				{
					const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
					if (owners.size() == 1)
						chainEst->AttachTap(owners[0]);   // idempotent; a lost registration is made again
				}
			}
			chainEst->NoteFrame(sourceSequence, raw, hasCrop ? static_cast<int>(std::lround(ax0)) : 0, hasCrop ? static_cast<int>(std::lround(ay0)) : 0,
				hasCrop ? static_cast<int>(std::lround(ax1 - ax0)) : 0, hasCrop ? static_cast<int>(std::lround(ay1 - ay0)) : 0);
			if (chainFormatSent != signature)
			{
				chainFormatSent = signature;
				chainEst->SetFormatInfo(signature);
			}
		}
		return notRead;
	}

	void Monitor::Frame(pl_gpu g, pl_dispatch dispatch, const pl_frame& source, uint64_t sourceSequence, double seconds)
	{
		if (!g || !dispatch) return;
		ApplyPostedDiscontinuities();
		// One call, in the order the monitor always had: clock and release, GPU set-up, collect the finished
		// copies, what the source is, then the tile copy. (The renderer uses FrameBegin / FrameSubmit instead.)
		const bool bound = frameBound.load(std::memory_order_acquire);
		// Frame-bound: the monitor's source clock (monotone) and the results this frame may see.
		const double raw = seconds;   // the frame's own source seconds (the trackers' clock)
		if (bound) seconds = BeginBoundFrame(sourceSequence, seconds);
		PrepareGpu(g);
		CollectFinished(seconds, bound);
		const std::string notRead = NoteSource(source, sourceSequence, raw);
		SubmitTiles(dispatch, source, sourceSequence, raw, seconds, bound, notRead);
	}

	void Monitor::FrameBegin(const pl_frame& source, uint64_t sourceSequence, double seconds)
	{
		ApplyPostedDiscontinuities();
		// CPU only, no GPU call: the frame-bound clock and release (the decision of this frame may see
		// the results released here), then what the source is. The GPU work follows in FrameSubmit.
		const bool bound = frameBound.load(std::memory_order_acquire);
		if (carry.valid)
			NoteCopySkipped();   // the previous frame never reached FrameSubmit: counted, never silent
		if (bound && seconds >= 0.0)
			lastFrameBoundSeconds.store(seconds, std::memory_order_release);
		carry.raw = seconds;
		carry.seconds = bound ? BeginBoundFrame(sourceSequence, seconds) : seconds;
		carry.bound = bound;
		carry.sequence = sourceSequence;
		carry.valid = true;
		NoteSource(source, sourceSequence, seconds);
	}

	bool Monitor::FrameSubmit(pl_gpu g, pl_dispatch dispatch, const pl_frame& source, uint64_t sourceSequence)
	{
		if (!carry.valid || carry.sequence != sourceSequence) return false;
		carry.valid = false;
		if (!g || !dispatch)
		{
			NoteCopySkipped();   // the frame had no GPU work: counted, never silent
			return false;
		}
		PrepareGpu(g);
		CollectFinished(carry.seconds, carry.bound);
		const double submittedBefore = lastSubmit;
		SubmitTiles(dispatch, source, sourceSequence, carry.raw, carry.seconds, carry.bound, NotReadReason(source));
		return lastSubmit != submittedBefore;   // the tile pass and its copy were issued (FrameQuiet flushes only then)
	}

	std::vector<SourceResolution::TilePlace> Monitor::PlaceFor(const pl_frame& source, bool bound, int* baseTiles, int* tileSize) const
	{
		// Tiles inside the active picture on the frame's 16-pixel grid (the
		// coding measures need block boundaries where the encoder put them).
		const pl_tex luma = source.num_planes > 0 ? source.planes[0].texture : nullptr;
		if (!luma) return std::vector<SourceResolution::TilePlace>();
		const bool cropFinite = std::isfinite(source.crop.x0) && std::isfinite(source.crop.y0) &&
			std::isfinite(source.crop.x1) && std::isfinite(source.crop.y1);
		const float wf = static_cast<float>((std::max)(0, luma->params.w));
		const float hf = static_cast<float>((std::max)(0, luma->params.h));
		const float cx0 = cropFinite ? (std::max)(0.0f, (std::min)(wf, (std::min)(source.crop.x0, source.crop.x1))) : 0.0f;
		const float cy0 = cropFinite ? (std::max)(0.0f, (std::min)(hf, (std::min)(source.crop.y0, source.crop.y1))) : 0.0f;
		const float cx1 = cropFinite ? (std::max)(0.0f, (std::min)(wf, (std::max)(source.crop.x0, source.crop.x1))) : 0.0f;
		const float cy1 = cropFinite ? (std::max)(0.0f, (std::min)(hf, (std::max)(source.crop.y0, source.crop.y1))) : 0.0f;
		const float w = cx1 > cx0 ? cx1 - cx0 : static_cast<float>(luma->params.w);
		const float h = cy1 > cy0 ? cy1 - cy0 : static_cast<float>(luma->params.h);
		const float x0 = cx1 > cx0 ? cx0 : 0.0f, y0 = cy1 > cy0 ? cy0 : 0.0f;
		// The base 4 x 2 grid first (unchanged, so frame signatures compare across a switch),
		// then the dense rows while a lower reading is declared or gathered.
		const int size = TileFor(h);
		if (tileSize) *tileSize = size;
		// Frame-bound: the dense grid as of the released analysis, not as the worker is now.
		const bool dense = bound ? denseGridApplied.load(std::memory_order_acquire) : denseGrid.load(std::memory_order_acquire);
		int base = 0;
		std::vector<SourceResolution::TilePlace> places = SourceResolution::PlaceTiles(x0, y0, w, h, size, dense, &base);
		if (baseTiles) *baseTiles = base;
		return places;
	}

	void Monitor::SubmitTiles(pl_dispatch dispatch, const pl_frame& source, uint64_t sourceSequence, double raw, double seconds,
		bool bound, const std::string& notRead)
	{
		const pl_tex luma = source.num_planes > 0 ? source.planes[0].texture : nullptr;
		LedDrive::NativeTexReadback* const native = Native(nativeHolder);
		if (!notRead.empty() || seconds - lastSubmit < intervalSeconds) return;

		int baseTiles = 0;
		int tileSize = 0;
		const std::vector<SourceResolution::TilePlace> places = PlaceFor(source, bound, &baseTiles, &tileSize);
		pictureTooSmall = places.empty();   // the same judgement NoteSource made at FrameBegin
		if (places.empty()) return;
		float origins[2 * kMaxTiles] = {};
		const int tiles = (std::min)(kMaxTiles, static_cast<int>(places.size()));
		for (int i = 0; i < tiles; ++i)
		{
			origins[i * 2] = static_cast<float>(places[static_cast<size_t>(i)].x0);
			origins[i * 2 + 1] = static_cast<float>(places[static_cast<size_t>(i)].y0);
		}

		const int slot = nextSlot;
		if (busy[slot])
		{
			// The oldest copy is still on its way: skip, never wait. Frame-bound: counted and shown
			// (this frame gets no analysis; GPU timing decided it, so the run is not reproducible).
			if (bound) submitSkipped.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const size_t bytes = static_cast<size_t>(kMaxTiles) * kPixels * sizeof(float);
		if (!native && !ring[slot])
		{
			pl_buf_params params{};
			params.size = bytes;
			params.storable = true;
			params.host_readable = true;
			ring[slot] = pl_buf_create(gpu, &params);
			if (!ring[slot])
			{
				Fail("cannot create the readback buffer", seconds);
				return;
			}
		}
		pl_buffer_var var{};
		var.var = pl_var_float("values");
		var.var.dim_a = kMaxTiles * kPixels;
		var.layout = pl_std430_layout(0, &var.var);
		pl_shader_desc descriptors[2] = {};
		descriptors[0].desc.name = "src";
		descriptors[0].desc.type = PL_DESC_SAMPLED_TEX;
		descriptors[0].binding.object = luma;
		descriptors[0].binding.address_mode = PL_TEX_ADDRESS_CLAMP;
		descriptors[0].binding.sample_mode = PL_TEX_SAMPLE_NEAREST;
		if (native)
		{
			descriptors[1].desc.name = "out_img";
			descriptors[1].desc.type = PL_DESC_STORAGE_IMG;
			descriptors[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
			descriptors[1].binding.object = native->Target(slot);
		}
		else
		{
			descriptors[1].desc.name = "out_values";
			descriptors[1].desc.type = PL_DESC_BUF_STORAGE;
			descriptors[1].desc.access = PL_DESC_ACCESS_WRITEONLY;
			descriptors[1].binding.object = ring[slot];
			descriptors[1].buffer_vars = &var;
			descriptors[1].num_buffer_vars = 1;
			descriptors[1].memory = PL_MEMORY_COHERENT;
		}
		const float tileCount = static_cast<float>(tiles);
		const float tileSizeVar = static_cast<float>(tileSize);
		const float rgb = luma->params.format->num_components >= 3 ? 1.0f : 0.0f;
		const pl_shader_var variables[11] = {
			{ pl_var_float("tiles"), &tileCount, true },
			{ pl_var_float("tile_size"), &tileSizeVar, true },
			{ pl_var_float("is_rgb"), &rgb, true },
			{ pl_var_vec4("o01"), &origins[0], true },
			{ pl_var_vec4("o23"), &origins[4], true },
			{ pl_var_vec4("o45"), &origins[8], true },
			{ pl_var_vec4("o67"), &origins[12], true },
			{ pl_var_vec4("o89"), &origins[16], true },
			{ pl_var_vec4("oab"), &origins[20], true },
			{ pl_var_vec4("ocd"), &origins[24], true },
			{ pl_var_vec4("oef"), &origins[28], true } };
		pl_custom_shader custom{};
		static const std::string nativeHeader = "#define SR_IMG " + std::to_string(kReadbackWidth) + "\n";
		custom.description = "VideoProcessor source resolution tiles";
		custom.header = native ? nativeHeader.c_str() : nullptr;
		custom.body = BODY;
		custom.input = PL_SHADER_SIG_NONE;
		custom.output = PL_SHADER_SIG_NONE;
		custom.descriptors = descriptors;
		custom.num_descriptors = 2;
		custom.variables = variables;
		custom.num_variables = 11;
		custom.compute = true;
		custom.compute_group_size[0] = 16;
		custom.compute_group_size[1] = 16;
		pl_shader sh = pl_dispatch_begin(dispatch);
		if (!sh)
		{
			Fail("dispatch begin failed", seconds);
			return;
		}
		if (!pl_shader_custom(sh, &custom))
		{
			pl_dispatch_abort(dispatch, &sh);
			Fail("the tile shader was refused", seconds);
			return;
		}
		pl_dispatch_compute_params compute{};
		compute.shader = &sh;
		compute.dispatch_size[0] = tiles * tileSize / 16;
		compute.dispatch_size[1] = tileSize / 16;
		compute.dispatch_size[2] = 1;
		if (!pl_dispatch_compute(dispatch, &compute))
		{
			Fail("the tile copy failed", seconds);
			return;
		}
		if (native)
			native->Queue(slot);
		Job& meta = pendingMeta[slot];
		meta.values.clear();
		meta.streamKey = streamKey.load(std::memory_order_acquire);   // R3 (0 when not driven)
		meta.tiles = tiles;
		meta.tileSize = tileSize;
		meta.baseTiles = (std::min)(baseTiles, tiles);
		meta.tileX.clear();
		meta.tileY.clear();
		meta.tileOriginX.clear();
		meta.tileOriginY.clear();
		for (int i = 0; i < tiles; ++i)
		{
			meta.tileX.push_back(places[static_cast<size_t>(i)].centreX);
			meta.tileY.push_back(places[static_cast<size_t>(i)].centreY);
			meta.tileOriginX.push_back(static_cast<uint32_t>((std::max)(0, places[static_cast<size_t>(i)].x0)));
			meta.tileOriginY.push_back(static_cast<uint32_t>((std::max)(0, places[static_cast<size_t>(i)].y0)));
		}
		const int sampleDepth = source.repr.bits.sample_depth > 0 ? source.repr.bits.sample_depth : luma->params.format->component_depth[0];
		const int colorDepth = source.repr.bits.color_depth > 0 ? source.repr.bits.color_depth : sampleDepth;
		meta.codeMaximum = (1 << (std::min)(16, (std::max)(1, colorDepth))) - 1;
		meta.scale = (std::pow(2.0, (std::min)(16, (std::max)(1, sampleDepth))) - 1.0) / std::pow(2.0, source.repr.bits.bit_shift);
		if (luma->params.format->type == PL_FMT_FLOAT) meta.scale = meta.codeMaximum;   // float planes hold normalised values
		// The signal's black (normalised): full range 0, limited 16 << (bits - 8).
		meta.blackLevel = source.repr.levels == PL_COLOR_LEVELS_FULL ? 0.0 : 16.0 * (meta.codeMaximum + 1) / 256.0 / meta.codeMaximum;
		blackLevelSeen = meta.blackLevel;
		meta.seconds = raw;   // the frame's own source seconds (the trackers' clock)
		meta.sequence = sourceSequence;
		meta.epoch = epoch.load(std::memory_order_acquire);
		meta.nativeWidth = luma->params.w;
		meta.nativeHeight = luma->params.h;
		busy[slot] = true;
		nextSlot = (slot + 1) % 2;
		lastSubmit = seconds;
		if (bound) NoteSubmitted(sourceSequence);
	}

	void Monitor::Fail(const char* what, double seconds)
	{
		// Logged once per cause; retried after a minute.
		lastSubmit = seconds + 60.0;
		std::lock_guard<std::mutex> lock(mutex);
		if (snapshot.error != what) DebugLog::Log("Source resolution: %s", what);
		snapshot.error = what;
	}

	void Monitor::Worker()
	{
		for (;;)
		{
			Job current;
			std::string cause;
			bool haveCause = false;
			bool have = false;
			{
				std::unique_lock<std::mutex> lock(mutex);
				wake.wait(lock, [this] {
					return stopping || (!workerPausedForTest
						&& (haveJob || !jobQueue.empty() || discontinuityPending.load(std::memory_order_acquire)));
				});
				if (stopping) return;
				haveCause = discontinuityPending.exchange(false, std::memory_order_acq_rel);
				if (haveCause)
				{
					std::lock_guard<std::mutex> causeLock(causeMutex);
					cause = pendingCauseText;
				}
				if (!jobQueue.empty())
				{
					// Frame-bound FIFO.
					have = true;
					current = std::move(jobQueue.front());
					jobQueue.pop_front();
					current.hadBacklog = !jobQueue.empty();
				}
				else
				{
					have = haveJob;
					if (have)
					{
						current = std::move(job);
						haveJob = false;
					}
				}
			}
			// Efficiency 2026-10-24: evidenceMutex (then mutex) serialises a reset with an analysis
			// whose kernel fit runs with `mutex` released (tests analyse on their own thread).
			if (haveCause)
			{
				std::lock_guard<std::mutex> evidenceGuard(evidenceMutex);
				std::lock_guard<std::mutex> lock(mutex);
				ResetEvidence(cause.c_str());
			}
			if (!have) continue;
			// R3: a job queued before a FULL resync whose reset ran first (keys 0 when not driven).
			if (current.streamKey != streamKey.load(std::memory_order_acquire))
			{
				staleJobsDropped.fetch_add(1, std::memory_order_relaxed);
				FinishSequence(current.sequence);
				continue;
			}
			// SR-4: a copy taken before a Discontinuity() (its reset ran above) is not evidence of the new era, in every mode.
			if (current.epoch != epoch.load(std::memory_order_acquire))
			{
				heldStale.fetch_add(1, std::memory_order_relaxed);
				FinishSequence(current.sequence);
				continue;
			}
			Analyse(current);
			FlushHistory(false);
		}
	}

	void Monitor::ResetEvidence(const char* cause)
	{
		// Every piece of evidence: the trackers, the kernel votes, the coherence / live history.
		tracker.Discontinuity(cause);
		trackerV.Discontinuity(cause);
		trackerH.Discontinuity(cause);
		{
			std::lock_guard<std::mutex> judgeLock(frameJudgeMutex);
			u7AheadHistory.clear();
		}
		denseGrid.store(false, std::memory_order_release);
		aheadRan.store(false, std::memory_order_release);   // a new stream: the look-ahead note is re-earned
		coherenceV.clear();
		coherenceH.clear();
		kernelVotes.clear();
		snapshot.kernel = -1;
		snapshot.kernelVotes = snapshot.kernelAgree = 0;
		snapshot.axisRatioX = snapshot.axisRatioY = 1.0;
		snapshot.axisConfidence = 0.0;
		live.clear();
		coherence.clear();
		lastCuts = tracker.Cuts();
		lastFadeBoundaries = tracker.FadeBoundariesCompleted();
		qualitySmoothed = -1.0;
		bitsSmoothed = 0.0;
		lastAnalysedSeconds = -1.0;
		lastAnalysedSequence.store(0, std::memory_order_release);
		u7CausalHistory.clear();
		chainWasBlank = false;   // a new era: the first blank frame is an edge again
		chainWindowPolicy.Reset();   // and a mixed episode of the old era neither ends nor arms a cut in the new one
		lastUpscaleRefTable.entries.clear();   // NEW-H1: discard prior-era retained upscale reference details
		// Source identity (worker thread): a new title/source starts from native/unknown (no stamp: the Indicator's FULL
		// already bumps both axes). The era's first sequence: P14g records sealed before it are never used (GeometryFloor).
		sourceId.Discontinuity(sourceIdLastRowSeq + 1, streamKey.load(std::memory_order_acquire));
		sourceIdLastCuts = tracker.Cuts();
		bitDepthSprt.Reset();
		haveAnchorHist = false;
		lastForensicSeconds = -1.0;
		lastForensicCutSeq = 0;
		snapshot.forensicQuantStepCodes = 1.0;
		snapshot.forensicBitDepthOrigin = 0;
		snapshot.forensicGpuSummaryUsed = false;
		snapshot.forensicStatusText.clear();
		snapshot.frameQuality = 1.0;
		snapshot.frameNoise = -1.0;
		snapshot.frameFade = false;
		snapshot.reading = false;
		snapshot.liveRatio = snapshot.declaredRatio = snapshot.frameRatio = 1.0;
		snapshot.confidence = 0.0;
		snapshot.discontinuities = tracker.Discontinuities();
		snapshot.lastDiscontinuity = cause;
		snapshot.evidenceEpoch = epoch.load(std::memory_order_acquire);   // SR-4: read after the cause was taken
		Record(std::string("discontinuity,,,,,1,0,,,,,") + "1," + SourceHistory::Field(cause));
	}

	void Monitor::Analyse(Job& j)
	{
		std::lock_guard<std::mutex> evidenceGuard(evidenceMutex);   // efficiency 2026-10-24: order evidenceMutex -> mutex
		const auto start = std::chrono::steady_clock::now();   // wall clock: analyseMs, display only
		const bool bound = frameBound.load(std::memory_order_acquire);
		bool workerReset = false;   // frame-bound: carried by the held result instead of autoReset
		std::vector<SourceResolution::Spectrum> spectra(static_cast<size_t>(j.tiles));
		const int T = j.tileSize > 0 ? j.tileSize : kTile;
		const int pixels = T * T;
		std::vector<float> luma(static_cast<size_t>(pixels));
		std::vector<std::vector<float>> codeTiles(static_cast<size_t>(j.tiles));   // for the kernel fit
		auto codingPack = std::make_shared<VpUnit::CodingEvidence::TilePack>();   // P16 kCodingEvidence: the owner measures the coding of these tiles
		codingPack->tiles = j.tiles;
		codingPack->tileSize = T;
		codingPack->codeMaximum = j.codeMaximum;
		codingPack->luma.reserve(static_cast<size_t>(j.tiles) * pixels);
		for (int t = 0; t < j.tiles; ++t)
		{
			const float* src = j.values.data() + static_cast<size_t>(t) * pixels;
			for (int i = 0; i < pixels; ++i)
			{
				const double code = std::round(src[i] * j.scale);
				luma[i] = static_cast<float>((std::min)(static_cast<double>(j.codeMaximum), (std::max)(0.0, code)) / j.codeMaximum);
			}
			SourceResolution::Analyse(luma.data(), T, T, spectra[static_cast<size_t>(t)], j.codeMaximum);
			codeTiles[static_cast<size_t>(t)] = luma;
			codingPack->luma.insert(codingPack->luma.end(), luma.begin(), luma.end());
		}
		{
			// P16 through the skeleton's Acquire (the one path; no private measurement; the only exception is the visible, owner-called
			// no-store fallback below): the sole store owner is the renderer's identity
			// (as SetChainTap's discovery). Not acquired = the coding readings stay neutral and Describe says why.
			const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
			const uint64_t memoSeq = j.sequence != 0 ? j.sequence : ++codingSeq;
			std::vector<VpUnit::CodingEvidence::TileMeasure> measured;
			std::string why;
			// The shared input is ABSENT (no renderer store at all: a standalone monitor - the latch tests, tools - or a renderer torn
			// down / re-created while jobs are still queued): the VISIBLE fallback calls the owning unit (rules 1/5, rule 25 addendum),
			// the same MeasurePack its owner fill runs, counted there and here and shown in Describe. Not a private measurement.
			// With a renderer present a failed acquire stays unavailable and visible.
			const void* codingHost = boundHost.load(std::memory_order_acquire);
			if (codingHost != nullptr && VpFrameAnalysis::SourceFrameTap::StoreFor(codingHost) == nullptr)
				codingHost = nullptr;
			const bool noStore = owners.empty();
			bool got = false;
			if (noStore)
			{
				got = VpUnit::CodingEvidence::Hub::Instance().MeasureWithoutMemo(*codingPack, measured);
				if (!got) why = "tile pack unreadable";
			}
			else if (codingHost != nullptr)
				got = VpUnit::CodingEvidence::Hub::Instance().AcquireTiles(codingHost, memoSeq, codingPack, measured, why);
			else if (owners.size() == 1)
				got = VpUnit::CodingEvidence::Hub::Instance().AcquireTiles(owners[0], memoSeq, codingPack, measured, why);
			else
				why = "several renderers";
			codingWithoutMemoNow = noStore && got;
			if (codingWithoutMemoNow) ++codingWithoutMemoFrames;
			codingUnavailableNow = !got || measured.size() != spectra.size();
			codingWhyNow = codingUnavailableNow ? (why.empty() ? "tile count" : why) : std::string();
			if (!codingUnavailableNow)
				for (size_t t = 0; t < spectra.size(); ++t) spectra[t].coding = std::move(measured[t]);
		}
		const SourceIdMode idModeEarly = GetSourceIdMode();
		const int containerBits = (std::max)(8, (std::min)(12, static_cast<int>(std::lround(std::log2(j.codeMaximum + 1.0)))));
		const double containerStep10 = std::ldexp(1.0, 10 - containerBits);
		SourceResolution::Thresholds thresholds;
		thresholds.codeMaximum = j.codeMaximum;
		if (idModeEarly == SourceIdMode::On && snapshot.forensicQuantStepCodes > containerStep10)
			thresholds.effectiveStepCodes = snapshot.forensicQuantStepCodes / containerStep10;
		if (!textGuard.load(std::memory_order_acquire)) thresholds.textBand = 0.0;
		thresholds.mixedGuard = mixedGuard.load(std::memory_order_acquire);
		thresholds.codingFixes = codingFixes.load(std::memory_order_acquire);
		const bool fixes = LatchFixes();
		thresholds.latchFixes = fixes;
		thresholds.codingUnavailable = codingUnavailableNow;   // P16: the h3-latch distribution is then unknown, never "moved"
		thresholds.blackLevel = j.blackLevel;
		// The tiles' positions (the overlay spread) and the base grid for the frame signature:
		// switching between the base and the dense grid is neither a cut nor a new shot.
		if (j.tileX.size() == static_cast<size_t>(j.tiles) && j.tileY.size() == static_cast<size_t>(j.tiles))
		{
			thresholds.tileX = j.tileX;
			thresholds.tileY = j.tileY;
		}
		thresholds.signatureTiles = j.baseTiles;
		const SourceResolution::FrameReading frame = SourceResolution::ReadFrame(spectra, thresholds);

		// O#5 M3: query shared U7 scene (cut + fade) and shared P4 stats (BlankOf + NormalisedMean) for sequenced frames
		// before taking `mutex`; unavailable reads fall back visibly to tile-based measurements.
		bool haveU7 = false, haveP4 = false;
		bool spanFadeBoundaryCompleted = false;
		uint64_t highestReadU7Seq = 0;
		SharedSceneInput sharedScene;
		SharedP4Input sharedP4;
		if (j.sequence != 0)
		{
			const char* u7Why = "";
			haveU7 = ReadSharedScene(j.sequence, sharedScene, &u7Why);
			if (haveU7)
			{
				u7SceneSharedCount.fetch_add(1, std::memory_order_relaxed);
				highestReadU7Seq = j.sequence;
				spanFadeBoundaryCompleted = sharedScene.fadeBoundaryCompleted;
			}
			else
				NoteU7Fallback(u7Why);

			const uint64_t prevSeq = lastAnalysedSequence.load(std::memory_order_acquire);
			if (prevSeq > 0 && j.sequence > prevSeq + 1)
			{
				const uint64_t scanStart = (j.sequence - prevSeq > 64) ? (j.sequence - 64) : (prevSeq + 1);
				for (uint64_t s = scanStart; s < j.sequence; ++s)
				{
					SharedSceneInput interScene;
					const char* interWhy = "";
					if (ReadSharedScene(s, interScene, &interWhy))
					{
						RecordCausalSharedScene(s, interScene.cut, interScene.fadeBoundaryCompleted);
						if (s > highestReadU7Seq)
							highestReadU7Seq = s;
						if (interScene.fadeBoundaryCompleted)
							spanFadeBoundaryCompleted = true;
					}
				}
			}
			if (haveU7)
				RecordCausalSharedScene(j.sequence, sharedScene.cut, sharedScene.fadeBoundaryCompleted);

			const char* p4Why = "";
			haveP4 = ReadSharedP4(j.sequence, sharedP4, &p4Why);
			if (haveP4)
				p4StatsSharedCount.fetch_add(1, std::memory_order_relaxed);
			else
				NoteP4Fallback(p4Why);
		}
		const bool effectiveBlank = haveP4 ? (!frame.informative() || sharedP4.blank) : !frame.informative();
		const bool effectiveBlack = haveP4 ? sharedP4.black : frame.black;
		const double effectiveMean = haveP4 ? sharedP4.mean : frame.mean;
		const bool effectiveFade = haveU7 ? sharedScene.fade : false;

		// Source identity (doc 61 SID-2): the relative-noise measurement of the frame's informative tiles, taken BEFORE `mutex`
		// is held (the render thread's Read() never waits for it). Off (the default): nothing is measured.
		const SourceIdMode idMode = GetSourceIdMode();
		const bool idOn = idMode != SourceIdMode::Off;   // running (Shadow or On)
		if (sourceIdResetPending.exchange(false, std::memory_order_acq_rel))
		{
			sourceId.Discontinuity(j.sequence != 0 ? j.sequence : snapshot.frames + 1, streamKey.load(std::memory_order_acquire));   // switched on: a clean start
			chainWindowPolicy.Reset();
			lastUpscaleRefTable.entries.clear();
			bitDepthSprt.Reset();
			haveAnchorHist = false;
			lastForensicSeconds = -1.0;
			lastForensicCutSeq = 0;
		}
		sourceId.SetConsensusOn(idMode == SourceIdMode::On);
		sourceId.SetShadow(idMode == SourceIdMode::Shadow);
		std::vector<SourceIdentity::FrameQuality::TileNoise> idNoise;
		if (idOn)
		{
			constexpr size_t kMaxNoiseTiles = 4;   // bounded cost: the first informative tiles in tile order (deterministic)
			VpSkeleton::SkeletonMemo* const memoPtr = bandMemo.load(std::memory_order_acquire);
			const bool haveOrigins = (j.tileOriginX.size() == static_cast<size_t>(j.tiles)
				&& j.tileOriginY.size() == static_cast<size_t>(j.tiles)
				&& j.nativeWidth > 0 && j.nativeHeight > 0);
			for (int t = 0; t < j.tiles && idNoise.size() < kMaxNoiseTiles; ++t)
				if (SourceResolution::Informative(spectra[static_cast<size_t>(t)], thresholds))
				{
					SourceIdentity::FrameQuality::TileOrigin origin;
					if (haveOrigins)
					{
						origin.x = j.tileOriginX[static_cast<size_t>(t)];
						origin.y = j.tileOriginY[static_cast<size_t>(t)];
						origin.frameW = static_cast<uint32_t>(j.nativeWidth);
						origin.frameH = static_cast<uint32_t>(j.nativeHeight);
					}
					idNoise.push_back(SourceIdentity::FrameQuality::MeasureNoise(
						codeTiles[static_cast<size_t>(t)].data(), T, haveOrigins ? memoPtr : nullptr, j.sequence, origin));
				}
		}

		SourceIdentity::Forensics::BitDepthSprtAccumulator::StateView forensicView{};
		forensicView.quantStepCodes = containerStep10;
		forensicView.effectiveBits = static_cast<double>(containerBits);
		bool forensicGpuUsedNow = false;
		std::string forensicNoteNow;
		if (idOn)
		{
			uint32_t hist10[1024] = {};
			SourceIdentity::Forensics::SmoothLatticeInput lat{};
			const void* sumHost = sceneOwnerHost.load(std::memory_order_acquire);
			if (sumHost == nullptr)
			{
				const void* latched = boundHost.load(std::memory_order_acquire);
				if (latched != nullptr && VpFrameAnalysis::SourceFrameTap::StoreFor(latched) != nullptr)
					sumHost = latched;
			}
			if (sumHost == nullptr)
			{
				const std::vector<const void*> owners = VpFrameAnalysis::SourceFrameTap::StoreOwners();
				if (owners.size() == 1u)
					sumHost = owners[0];
			}
			VpUnit::CodingEvidence::SummaryEntry sumEntry;
			if (sumHost != nullptr && j.sequence != 0 &&
				VpUnit::CodingEvidence::SummaryRegistry::Instance().FindSeq(sumHost, j.sequence, &sumEntry) &&
				!sumEntry.missing && sumEntry.summary.hasForensics)
			{
				forensicGpuUsedNow = true;
				std::memcpy(hist10, sumEntry.summary.hist10, sizeof(hist10));
				for (size_t b = 0; b < 8u; ++b)
					lat.d1Counts[b] = sumEntry.summary.smoothD1Counts[b];
				for (size_t q = 0; q < 4u; ++q)
					for (size_t r = 0; r < 4u; ++r)
						lat.msbLsbTable[q][r] = sumEntry.summary.msbLsbTable[q][r];
			}
			else
			{
				++forensicTileFallbackFrames;
				const double to10 = 1023.0;
				for (int t = 0; t < j.tiles; ++t)
				{
					const std::vector<float>& ct = codeTiles[static_cast<size_t>(t)];
					for (int ty = 1; ty + 1 < T; ++ty)
					{
						const size_t row = static_cast<size_t>(ty) * static_cast<size_t>(T);
						for (int tx = 1; tx + 1 < T; ++tx)
						{
							const int cc = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row + static_cast<size_t>(tx)] * to10))));
							++hist10[cc];
							if (cc != 0 && cc != 16 && cc != 64 && cc != 940 && cc != 1023)
								++lat.msbLsbTable[(cc >> 8) & 3][cc & 3];
							if (tx + 2 < T)
							{
								const int cl = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row + static_cast<size_t>(tx - 1)] * to10))));
								const int cr = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row + static_cast<size_t>(tx + 1)] * to10))));
								const int cu = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row - static_cast<size_t>(T) + static_cast<size_t>(tx)] * to10))));
								const int cd = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row + static_cast<size_t>(T) + static_cast<size_t>(tx)] * to10))));
								const int cru = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row - static_cast<size_t>(T) + static_cast<size_t>(tx + 1)] * to10))));
								const int crd = (std::max)(0, (std::min)(1023, static_cast<int>(std::lround(ct[row + static_cast<size_t>(T) + static_cast<size_t>(tx + 1)] * to10))));
								const int adx = std::abs(cr - cc);
								const int d2x = std::abs(cr - 2 * cc + cl);
								const int d2y = std::abs(cd - 2 * cc + cu);
								const int ady0 = std::abs(cd - cu);
								const int ady1 = std::abs(crd - cru);
								if (adx >= 1 && adx <= 8 && (std::max)(d2x, d2y) <= adx && ady0 <= 4 && ady1 <= 4)
									++lat.d1Counts[adx - 1];
							}
						}
					}
				}
			}
			uint64_t histTotal = 0;
			for (int c10 = 0; c10 < 1024; ++c10)
				histTotal += hist10[c10];
			double l1Diff = 1.0;
			if (histTotal > 0u)
			{
				const double invTot = 1.0 / static_cast<double>(histTotal);
				if (haveAnchorHist)
				{
					l1Diff = 0.0;
					for (int c10 = 0; c10 < 1024; ++c10)
						l1Diff += std::fabs(static_cast<double>(hist10[c10]) * invTot - anchorHistNorm[c10]);
				}
				if (!haveAnchorHist || l1Diff >= 0.50 || (haveU7 && sharedScene.cut))
				{
					for (int c10 = 0; c10 < 1024; ++c10)
						anchorHistNorm[c10] = static_cast<double>(hist10[c10]) * invTot;
					haveAnchorHist = true;
				}
			}
			SourceIdentity::Forensics::BitDepthSprtAccumulator::FrameUpdateInput fin;
			fin.containerBits = containerBits;
			fin.u7Cut = haveU7 && sharedScene.cut;
			if (fin.u7Cut && j.sequence != 0)
				lastForensicCutSeq = j.sequence;
			fin.u7FadeOrFlash = effectiveFade || effectiveBlank || effectiveBlack;
			fin.dtSeconds = (lastForensicSeconds >= 0.0 && j.seconds > lastForensicSeconds)
				? (j.seconds - lastForensicSeconds) : 0.5;
			lastForensicSeconds = j.seconds;
			fin.histL1DiffFromAnchor = l1Diff;
			fin.primaryComb = SourceIdentity::Forensics::EvaluateCombBank(hist10, 1024, 1);
			fin.lattice = SourceIdentity::Forensics::EvaluateSmoothStepLattice(lat, fin.primaryComb.effectiveRungs);
			if (!fin.primaryComb.informative)
				++forensicLowRungFrames;
			// Fold D6 latent descale comb from latest fresh P14g record when present.
			SourceIdentity::Geometry::Record grecForForensics;
			unsigned geoCauseForensics = 0;
			if (ReadGeometry(grecForForensics, geoCauseForensics, j.sequence) &&
				(GetSourceIdMode() != SourceIdMode::On || (grecForForensics.flags & SourceIdentity::Geometry::kFlagShadow) == 0u) &&
				grecForForensics.evalSeq >= lastForensicCutSeq &&
				grecForForensics.Cause(j.sequence != 0 ? j.sequence : SourceIdentity::Geometry::detail::kAnySeq,
					static_cast<int64_t>(std::llround(j.seconds * 1e6))) == 0u &&
				grecForForensics.bitDepthOrigin == static_cast<uint8_t>(SourceIdentity::Forensics::BitDepthOrigin::EightBitUpscaled) &&
				grecForForensics.quantStepCodes > 1.0f)
			{
				fin.latentDescaleComb.informative = true;
				fin.latentDescaleComb.detected = true;
				fin.latentDescaleComb.maxRCal = SourceIdentity::Forensics::DerivedCombThreshold() + 12.0;
				fin.latentDescaleComb.quantStepCodes = static_cast<double>(grecForForensics.quantStepCodes);
				fin.latentDescaleComb.origin = SourceIdentity::Forensics::BitDepthOrigin::EightBitUpscaled;
			}
			forensicView = bitDepthSprt.Step(fin);
			forensicNoteNow = bitDepthSprt.FormatStatusLine(containerBits);
			if (!fin.primaryComb.informative && !forensicView.latchedEightBit && !forensicView.latchedNative)
				forensicNoteNow += " (fallback: container default, N_eff < 16)";
			else if (!forensicGpuUsedNow)
				forensicNoteNow += " (tile fallback: no GPU P16 forensic summary)";
		}

		// Efficiency 2026-10-24: a unique_lock so the kernel fit (below) runs unlocked.
		std::unique_lock<std::mutex> lock(mutex);
		{
			const int shots = evidenceShots.load(std::memory_order_acquire);
			const double seconds = evidenceSeconds.load(std::memory_order_acquire);
			tracker.SetEvidence(shots, seconds);
			trackerV.SetEvidence(2 * shots, 2.0 * seconds);
			trackerH.SetEvidence(2 * shots, 2.0 * seconds);
			tracker.SetLatchFixes(fixes);
			const bool cut = CutFixes();
			tracker.SetCutFixes(cut);
			trackerV.SetCutFixes(cut);
			trackerH.SetCutFixes(cut);
			trackerV.SetLatchFixes(fixes);
			trackerH.SetLatchFixes(fixes);
		}
		// Latch fixes: a gap with no frames (or time going backwards) is a discontinuity of the whole
		// monitor with its own reason - not of the tracker alone (the kernel votes, the coherence
		// history and the per-axis state went on, and auto blamed "detail above the re-based height").
		if (fixes && lastAnalysedSeconds >= 0.0)
		{
			const double gap = j.seconds - lastAnalysedSeconds;
			if (gap < 0.0 || gap > tracker.GetSettings().maximumGapSeconds)
			{
				char text[96];
				if (gap < 0.0) snprintf(text, sizeof(text), "the source clock went backwards");
				else snprintf(text, sizeof(text), "a gap of %.1f s with no frames", gap);
				gapReason = text;
				if (chainEnabled.load(std::memory_order_acquire)) chainEst->NoteDiscontinuity(gapReason.c_str());
				ResetEvidence(gapReason.c_str());
				if (bound) workerReset = true;
				else autoReset.store(true, std::memory_order_release);
			}
		}
		lastAnalysedSeconds = j.seconds;
		if (j.sequence != 0)
		{
			const uint64_t prevSeq = lastAnalysedSequence.load(std::memory_order_acquire);
			if (j.sequence < prevSeq)
				lastAnalysedSequence.store(highestReadU7Seq > 0 ? highestReadU7Seq : j.sequence, std::memory_order_release);
			else if (highestReadU7Seq > prevSeq)
				lastAnalysedSequence.store(highestReadU7Seq, std::memory_order_release);
			else if (prevSeq == 0)
				lastAnalysedSequence.store(j.sequence, std::memory_order_release);
		}
		const unsigned long long trackerResets = tracker.Discontinuities();
		// Cut fixes + F40: pass shared U7 evidence into the tracker in BOTH live and default frame-bound
		// modes. In frame-bound mode, strictly causal shared U7 records (seq <= j.sequence) are queried so
		// decisions never depend on frames after the one decided.
		const SourceResolution::EvidenceSource look = [this, bound, curSeq = j.sequence](uint64_t from, uint64_t to) {
			if (!bound)
			{
				const SourceResolution::FrameEvidence ev = LookAheadEvidence(from, to);
				if (ev.covered)
					return ev;
			}
			return CausalSharedEvidence(from, to, curSeq);
		};
		const SourceResolution::EvidenceSource* lookAhead = fixes && CutFixes() && j.sequence != 0 ? &look : nullptr;
		// N2 (SID train r2): with the consensus On, the chain's latest usable record reads an axis CONFIDENTLY below native. The record is
		// the latest SEALED one with evalSeq <= this frame's sequence (the P14g contract, as the pipeline's chain vote reads it; the newest
		// of all only without sequences), fresh by its own maximum age and of this era. PER AXIS: a confident axis holds ONLY its own
		// tracker (axis 0 = H -> trackerH, axis 1 = V -> trackerV; the combined tracker when either is confident) and is exempt from the
		// classical safety veto only on that axis (chainHoldMask -> Vote.vetoExemptFields). While it holds, ONE native-looking frame is
		// no evidence that ends the tracker's window or declaration (Tracker::SetChainContradictsNative), and it is no classical veto on
		// that axis: the veto would otherwise pin the consensus native on every informative native-looking frame and the chain could
		// never be adopted. When the chain stops reading an axis confidently (native, UNSURE, absent, stale) that axis's flag drops and
		// the original rules apply to it again. BOUNDED (S1): the hold lasts only while the record is fresh and confident, and while it
		// holds the chain estimator evaluates at its acquiring cadence (NoteNativeHeld), so its own reading re-tests quickly. The
		// trackers are only held in On (they are the original decision); the veto exemption also applies in Shadow so the logged
		// would-be is what On decides.
		bool chainHoldsAxis[2] = { false, false };   // [0] = H, [1] = V
		if (idMode != SourceIdMode::Off)   // Shadow too: the would-be of the consensus must be what On would decide
		{
			namespace Geo = SourceIdentity::Geometry;
			Geo::Record grec;
			unsigned geoCause = 0;
			const uint64_t frameSeq = j.sequence;   // 0 (no sequences: tests, live without frame binding) = the newest record
			if (ReadGeometry(grec, geoCause, frameSeq) &&
				grec.Cause(frameSeq != 0 ? frameSeq : Geo::detail::kAnySeq, static_cast<int64_t>(std::llround(j.seconds * 1e6))) == 0u)
			{
				const Geo::ConfidentGeometry v = Geo::ConfidentOf(grec, Geo::Delivered());
				const double tol = sourceId.Settings_().consensus.ratioTolerance;
				for (int a = 0; a < 2; ++a)
					chainHoldsAxis[a] = v.axis[a].confident && v.axis[a].ratio < 1.0 - tol;
			}
		}
		const bool chainContradicts = chainHoldsAxis[0] || chainHoldsAxis[1];
		const unsigned chainHoldMask = (chainHoldsAxis[0] ? 1u : 0u) | (chainHoldsAxis[1] ? 2u : 0u);
		const bool holdOn = idMode == SourceIdMode::On;   // the trackers are the ORIGINAL decision: only On changes them
		tracker.SetChainContradictsNative(holdOn && chainContradicts);
		trackerH.SetChainContradictsNative(holdOn && chainHoldsAxis[0]);
		trackerV.SetChainContradictsNative(holdOn && chainHoldsAxis[1]);
		const unsigned long long heldBefore[3] = { tracker.ChainHeld(), trackerH.ChainHeld(), trackerV.ChainHeld() };
		const SourceResolution::FrameReading frameV = SourceResolution::AxisFrame(frame, true);
		const SourceResolution::FrameReading frameH = SourceResolution::AxisFrame(frame, false);
		// NEW-H1: snapshot tracker ReferenceDetail BEFORE tracker.Update() runs so Shadow mode's window.clear()
		// on the first native 4K frame does not wipe the observed upscale reference before BuildClassicalFreshForChain.
		// Only ChainJointLatch / ChainStepMark read the per-frame classical snapshot: capture and build it only while one is enabled.
		const bool chainSnapshotWanted = chainJointLatchOn.load(std::memory_order_acquire) || chainStepMarkOn.load(std::memory_order_acquire);
		ClassicalRefDetailSnapshot refsForChain = (idOn && chainEnabled.load(std::memory_order_acquire) && chainSnapshotWanted)
			? CaptureTrackerReferenceDetails(tracker, trackerH, trackerV, j.nativeWidth, j.nativeHeight,
				chainContradicts, &lastUpscaleRefTable)
			: ClassicalRefDetailSnapshot();
		tracker.Update(frame, j.seconds, false, j.sequence, lookAhead);
		trackerV.Update(frameV, j.seconds, false, j.sequence, lookAhead);
		trackerH.Update(frameH, j.seconds, false, j.sequence, lookAhead);
		nativeHeldByChain.store(tracker.ChainHeld() + trackerV.ChainHeld() + trackerH.ChainHeld(), std::memory_order_relaxed);
		if (chainContradicts && chainEnabled.load(std::memory_order_acquire))
		{
			// A native-looking informative frame was just left out on an axis (On) or would have been (Shadow): the estimator re-tests at
			// its acquiring cadence. Shadow holds nothing - the trackers decide as in Off - but it sends the same notes, by the same
			// predicate as Tracker::Update's early return (informative and reading native on that tracker's axis), so the estimator's
			// cadence and the would-be revert time are what On's would be. The note only moves the estimator's schedule; no displayed
			// decision reads it.
			unsigned held = 0;
			if (holdOn)
			{
				if (trackerH.ChainHeld() != heldBefore[1]) held |= 1u;
				if (trackerV.ChainHeld() != heldBefore[2]) held |= 2u;
				if (tracker.ChainHeld() != heldBefore[0]) held |= chainHoldMask;
			}
			else
			{
				auto wouldHold = [](const SourceResolution::Tracker& t, const SourceResolution::FrameReading& f) {
					return f.informative() && f.ratio >= t.GetSettings().nativeAbove;
				};
				if (chainHoldsAxis[0] && wouldHold(trackerH, frameH)) held |= 1u;
				if (chainHoldsAxis[1] && wouldHold(trackerV, frameV)) held |= 2u;
				if (wouldHold(tracker, frame)) held |= chainHoldMask;
			}
			if (held != 0) chainEst->NoteNativeHeld(held);
		}
		// Latch fixes: the tracker reset itself for a cause the check above did not see: the rest too.
		if (fixes && tracker.Discontinuities() != trackerResets)
		{
			gapReason = tracker.LastDiscontinuity();
			if (chainEnabled.load(std::memory_order_acquire)) chainEst->NoteDiscontinuity(gapReason.c_str());
			kernelVotes.clear();
			coherence.clear();
			coherenceV.clear();
			coherenceH.clear();
			live.clear();
			lastCuts = tracker.Cuts();
			lastFadeBoundaries = tracker.FadeBoundariesCompleted();
			trackerV.Discontinuity(gapReason.c_str());
			trackerH.Discontinuity(gapReason.c_str());
			lastUpscaleRefTable.entries.clear();
			refsForChain.entries.clear();
			snapshot.lastDiscontinuity = gapReason;
			if (bound) workerReset = true;
			else autoReset.store(true, std::memory_order_release);
		}
		else if (idOn && chainEnabled.load(std::memory_order_acquire) && chainSnapshotWanted &&
			frame.informative() && (frame.ratio < 1.0 || frame.ratioH < 1.0 || frame.ratioV < 1.0))
		{
			// An upscaled frame adds samples to the tracker windows without clearing them; refresh refsForChain
			// and lastUpscaleRefTable so a newly observed upscale rate is available immediately on this frame too.
			refsForChain = CaptureTrackerReferenceDetails(tracker, trackerH, trackerV, j.nativeWidth, j.nativeHeight,
				chainContradicts, &lastUpscaleRefTable);
		}
		// The dense grid while any tracker has a lower reading declared or in its window (from the
		// next copy on); back to the base grid once all are native again.
		denseGrid.store(tracker.Ratio() < 1.0 || tracker.HasLowerInWindow() || trackerV.Ratio() < 1.0 || trackerV.HasLowerInWindow() ||
			trackerH.Ratio() < 1.0 || trackerH.HasLowerInWindow(), std::memory_order_release);
		// The live reading (spec 1a): ~2 s of informative frames, snapped on a cut or a completed fade boundary.
		const bool trackerFadeBoundaryNow = tracker.FadeBoundariesCompleted() != lastFadeBoundaries;
		if (spanFadeBoundaryCompleted && !trackerFadeBoundaryNow)
		{
			tracker.NoteFadeBoundaryCompleted(j.seconds);
			trackerV.NoteFadeBoundaryCompleted(j.seconds);
			trackerH.NoteFadeBoundaryCompleted(j.seconds);
		}
		const bool snapBoundaryNow = (tracker.Cuts() != lastCuts) ||
			(tracker.FadeBoundariesCompleted() != lastFadeBoundaries) ||
			spanFadeBoundaryCompleted ||
			(haveU7 && sharedScene.cut);
		if (snapBoundaryNow)
		{
			live.clear();
			lastCuts = tracker.Cuts();
			lastFadeBoundaries = tracker.FadeBoundariesCompleted();
		}
		while (!live.empty() && j.seconds - live.front().first > 2.0) live.pop_front();
		while (!coherence.empty() && j.seconds - coherence.front().first > 120.0) coherence.pop_front();
		while (!coherenceV.empty() && j.seconds - coherenceV.front().first > 120.0) coherenceV.pop_front();
		while (!coherenceH.empty() && j.seconds - coherenceH.front().first > 120.0) coherenceH.pop_front();
		// Latch fixes: the clarity behind a declaration comes from the frames since the last native
		// evidence (where the tracker's window starts again), not from 120 s holding a native shot.
		if (fixes)
		{
			auto since = [](std::deque<std::pair<double, double>>& c, const SourceResolution::Tracker& t) {
				if (t.Ratio() >= 1.0 && !t.HasLowerInWindow()) c.clear();
			};
			since(coherence, tracker);
			since(coherenceV, trackerV);
			since(coherenceH, trackerH);
		}
		if (frame.informative())
		{
			live.push_back({ j.seconds, frame.ratio });
			coherence.push_back({ j.seconds, (std::min)(frame.vertical.coherence, frame.horizontal.coherence) });
			coherenceV.push_back({ j.seconds, frame.vertical.coherence });
			coherenceH.push_back({ j.seconds, frame.horizontal.coherence });
		}
		std::vector<double> ratios;
		for (const auto& l : live) ratios.push_back(l.second);
		// Confidence of the declared value: the evidence (shots, seconds) and
		// how clearly both axes were resampled across the window.
		double coherenceMean = 0.0;
		for (const auto& c : coherence) coherenceMean += c.second;
		coherenceMean = coherence.empty() ? 0.0 : coherenceMean / coherence.size();
		// The evidence behind a tracker's declared value: its shots and seconds against its
		// standard - or, for a rendition change (F12, mid-shot, no shots), its seconds against
		// renditionSeconds alone, as the tracker itself declared it.
		auto evidenceOf = [](const SourceResolution::Tracker& t) {
			const SourceResolution::Tracker::Settings& s = t.GetSettings();
			if (t.DeclaredByRendition()) return (std::min)(1.0, t.EvidenceSeconds() / (std::max)(1e-9, s.renditionSeconds));
			// Latch fixes (owner 2026-10-17): the shots OR the time, whichever is met first.
			if (s.latchFixes)
				return (std::min)(1.0, (std::max)(t.Shots() / static_cast<double>((std::max)(1, s.minimumShots)),
					t.EvidenceSeconds() / (std::max)(1e-9, s.minimumSeconds)));
			return (std::min)(1.0, t.Shots() / static_cast<double>((std::max)(1, s.minimumShots))) *
				(std::min)(1.0, t.EvidenceSeconds() / (std::max)(1e-9, s.minimumSeconds));
		};
		const double evidence = evidenceOf(tracker);
		const double clarity = (std::min)(1.0, (std::max)(0.0, (coherenceMean - thresholds.coherence) / 0.3));

		// Spec 1b / 2d readings, smoothed over ~2 s (4 copies), snapped on a cut or a completed fade boundary.
		const bool cutNow = snapBoundaryNow || live.size() <= 1;
		if (qualitySmoothed < 0.0 || cutNow) qualitySmoothed = frame.bitrateQuality;
		else qualitySmoothed += 0.25 * (frame.bitrateQuality - qualitySmoothed);
		if (frame.effectiveBits > 0.0) bitsSmoothed = bitsSmoothed <= 0.0 || cutNow ? frame.effectiveBits : bitsSmoothed + 0.25 * (frame.effectiveBits - bitsSmoothed);
		else if (snapBoundaryNow) bitsSmoothed = 0.0;

		// Kernel-matched re-base: at a 2:1 reading (declared, or the one being gathered),
		// two informative tiles per analysed frame fitted against the candidate kernels;
		// accepted fits vote (docs/VP-stage12-build-plan.md). The kernel stands with 6
		// votes over 2 shots, 80% agreeing; a discontinuity clears it (below).
		{
			const double r = tracker.Ratio() < 1.0 ? tracker.Ratio() : tracker.Candidate();
			while (!kernelVotes.empty() && j.seconds - kernelVotes.front().seconds > 120.0) kernelVotes.pop_front();
			// SR-8: no consumer (switch off, source identity off) = no fits, and no stale votes.
			const bool fitsWanted = kernelMatchWanted.load(std::memory_order_acquire) || idOn;
			if (!fitsWanted) kernelVotes.clear();
			if (fitsWanted && std::fabs(r - 0.5) <= 0.02 && frame.informative() && j.tiles > 0)
			{
				const int signalBits = static_cast<int>(std::lround(std::log2(j.codeMaximum + 1.0)));
				double floorCodes = KernelInverse::FloorCodes(bitsSmoothed > 0.0 ? bitsSmoothed : signalBits, signalBits);
				if (holdOn && forensicView.quantStepCodes > containerStep10)
					floorCodes = (std::max)(floorCodes, KernelInverse::FloorCodesFromStep(forensicView.quantStepCodes, signalBits));
				// Efficiency 2026-10-24 (module pass): the fits (~25 ms each at 2:1) used to run with
				// `mutex` held, so the render thread's Read() (AutoFactor, the overlay) stalled ~50 ms
				// twice a second. The inputs are chosen under the lock (the counter, the informative
				// tiles, the shot), fitted unlocked, and the accepted votes published under the lock
				// in the same order. Every piece of evidence (trackers, votes, counter, bitsSmoothed)
				// is written only by this worker thread (ResetEvidence runs in Worker(); Discontinuity()
				// only sets an atomic), so the unlocked window cannot change a decision.
				int fitTiles[2] = { -1, -1 };
				int fitCount = 0;
				for (int k = 0; k < 2; ++k)
				{
					const int t = static_cast<int>((kernelFitCounter++) % static_cast<unsigned long long>(j.tiles));
					if (!SourceResolution::Informative(spectra[static_cast<size_t>(t)], thresholds)) continue;
					fitTiles[fitCount++] = t;
				}
				if (fitCount > 0)
				{
					const unsigned long long shot = tracker.Cuts();
					KernelInverse::TileFit fits[2];
					lock.unlock();
					if (kernelFitProbeForTest) kernelFitProbeForTest(*this);
					for (int k = 0; k < fitCount; ++k)
						fits[k] = KernelInverse::FitTile(codeTiles[static_cast<size_t>(fitTiles[k])].data(), T, T, j.codeMaximum);
					lock.lock();
					kernelFitsDone.fetch_add(static_cast<uint64_t>(fitCount), std::memory_order_acq_rel);
					for (int k = 0; k < fitCount; ++k)
						if (KernelInverse::Accept(fits[k], floorCodes))
							kernelVotes.push_back({ j.seconds, fits[k].best, shot });
				}
			}
			int best = -1, bestCount = 0;
			std::vector<int> counts(KernelInverse::Candidates().size(), 0);
			unsigned long long firstShot = ~0ull, lastShot = 0;
			for (const KernelVote& v : kernelVotes)
			{
				if (v.candidate < 0 || v.candidate >= static_cast<int>(counts.size())) continue;
				if (++counts[static_cast<size_t>(v.candidate)] > bestCount) { bestCount = counts[static_cast<size_t>(v.candidate)]; best = v.candidate; }
				firstShot = (std::min)(firstShot, v.shot);
				lastShot = (std::max)(lastShot, v.shot);
			}
			const int votes = static_cast<int>(kernelVotes.size());
			const bool stands = votes >= 6 && lastShot > firstShot && bestCount * 5 >= votes * 4;
			snapshot.kernel = stands ? best : -1;
			snapshot.kernelVotes = votes;
			snapshot.kernelAgree = bestCount;
		}

		snapshot.reading = true;
		snapshot.nativeWidth = j.nativeWidth;
		snapshot.nativeHeight = j.nativeHeight;
		snapshot.frameRatio = frame.ratio;
		snapshot.frameBlank = effectiveBlank;
		snapshot.frameBlack = effectiveBlack;
		snapshot.frameFade = effectiveFade;
		snapshot.liveRatio = RobustStats::Median(ratios, RobustStats::MedianRule::Upper, 1.0);
		// Latch precision (2026-10-17): the declared rate as the exact rendition behind it - an even
		// size of the frame within SourceResolution::kSnapBins of this tile's sweep, the simplest ratio (SnapRatio):
		// 128-px tiles at 1080 read a 540-line source as ~542, re-based 0.4 % off.
		snapshot.declaredRatio = SourceResolution::SnapRatio(tracker.Ratio(), j.nativeHeight, T);
		snapshot.confidence = tracker.Ratio() < 1.0 ? evidence * clarity : 0.0;
		// Dump v4 (VP_SID_DUMP_V4_DIR; identity/SidDiagDump.h): decided once per analysed frame; the rows below only read.
		// The rows are only TEXT here; the files are opened and written at the end of Analyse with `mutex` released (audit M3).
		const bool diagOn = diagFrames.MaybeOn(diagTag);
		std::string diagFrameRow, diagAbrRows;
		bool diagAbrWanted = false;
		double diagConfH = 0.0, diagConfV = 0.0;
		// Per axis, only while the both-axes reading is native: each declared axis's
		// evidence (the stricter standard) times how clearly that axis was resampled.
		{
			auto axisConfidence = [&](const SourceResolution::Tracker& t, const std::deque<std::pair<double, double>>& c) {
				double mean = 0.0;
				for (const auto& e : c) mean += e.second;
				mean = c.empty() ? 0.0 : mean / c.size();
				const double ev = evidenceOf(t);
				return ev * (std::min)(1.0, (std::max)(0.0, (mean - thresholds.singleAxisCoherence) / 0.3));
			};
			if (diagOn)
			{
				diagConfH = axisConfidence(trackerH, coherenceH);   // dump v4: the raw per-axis confidence, whatever the both-axes reading
				diagConfV = axisConfidence(trackerV, coherenceV);
			}
			snapshot.axisRatioX = snapshot.axisRatioY = 1.0;
			snapshot.axisConfidence = 0.0;
			if (tracker.Ratio() >= 1.0 && (trackerV.Ratio() < 1.0 || trackerH.Ratio() < 1.0))
			{
				snapshot.axisRatioY = SourceResolution::SnapRatio(trackerV.Ratio(), j.nativeHeight, T);
				snapshot.axisRatioX = SourceResolution::SnapRatio(trackerH.Ratio(), j.nativeWidth, T);
				double c = 1.0;
				if (trackerV.Ratio() < 1.0) c = (std::min)(c, axisConfidence(trackerV, coherenceV));
				if (trackerH.Ratio() < 1.0) c = (std::min)(c, axisConfidence(trackerH, coherenceH));
				snapshot.axisConfidence = c;
			}
		}
		VpUnit::SourceQuality::Store(snapshot, qualitySmoothed, bitsSmoothed);   // U12
		snapshot.codingUnavailable = codingUnavailableNow;
		snapshot.codingWhy = codingWhyNow;
		snapshot.codingWithoutMemo = codingWithoutMemoNow;
		snapshot.codingWithoutMemoFrames = codingWithoutMemoFrames;
		snapshot.aheadCodingNeutral = aheadRan.load(std::memory_order_acquire);
		if (idOn)
		{
			snapshot.forensicQuantStepCodes = forensicView.quantStepCodes;
			snapshot.forensicBitDepthOrigin = static_cast<uint8_t>(forensicView.origin);
			snapshot.forensicGpuSummaryUsed = forensicGpuUsedNow;
			snapshot.forensicTileFallbacks = forensicTileFallbackFrames;
			snapshot.forensicLowRungAbstains = forensicLowRungFrames;
			snapshot.forensicStatusText = forensicNoteNow;
		}
		VPV_COMPUTE_ONCE_AT("U12", static_cast<int64_t>(j.sequence != 0 ? j.sequence : snapshot.frames), ::ComputeOnce::Variant(j.nativeWidth, j.nativeHeight));   // compute-once detector 2
		snapshot.coherenceV = frame.vertical.coherence;
		snapshot.coherenceH = frame.horizontal.coherence;
		snapshot.cuts = tracker.Cuts();
		snapshot.cutSpan = tracker.LastCutSpan();
		snapshot.moments = tracker.CutMoments();
		snapshot.momentSpan = tracker.LastMomentSpan();
		snapshot.lastCutSeconds = tracker.LastCutSeconds();
		snapshot.shots = tracker.Shots();
		snapshot.evidenceSeconds = tracker.EvidenceSeconds();
		snapshot.flashes = tracker.Flashes();
		snapshot.coveredSteps = tracker.CoveredSteps();
		snapshot.discontinuities = tracker.Discontinuities();
		snapshot.analysedSequence = j.sequence;
		++snapshot.frames;
		snapshot.analyseMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		snapshot.tiles = j.tiles;
		if (sourceIdNoticeDirty.exchange(false, std::memory_order_acq_rel))
			sourceId.SetNoticeEnabled(sourceIdNotice.load(std::memory_order_acquire));
		// "Detail above the re-based size": every tracker is back to native with nothing gathered below it, on an
		// informative frame (the classical safety veto; consensus may not hold a re-base the evidence no longer has).
		// N2: the axes a confident chain contradicts are exempt from this veto (chainHoldMask travels in the vote); the others keep it.
		const bool detailAboveRaw = frame.informative() && tracker.Ratio() >= 1.0 && tracker.Candidate() >= 1.0 &&
			trackerV.Ratio() >= 1.0 && trackerV.Candidate() >= 1.0 && trackerH.Ratio() >= 1.0 && trackerH.Candidate() >= 1.0;
		// The CSV's detail_above is the veto as the consensus sees it: not raised when both axes are exempt (a one-axis exemption leaves
		// the other axis's veto standing, so it is still 1).
		const bool detailAbove = detailAboveRaw && chainHoldMask != 3u;
		const uint64_t rowSequence = j.sequence != 0 ? j.sequence : snapshot.frames;
		sourceIdLastRowSeq = rowSequence;
		const bool cutFlag = (snapshot.cuts != sourceIdLastCuts) || (haveU7 && sharedScene.cut);
		sourceIdLastCuts = snapshot.cuts;
		if (idOn && chainEnabled.load(std::memory_order_acquire))
		{
			// The events for the estimator's shot count and log, and the classical decision to compare with.
			const bool cutSeam = cutForTest.exchange(false, std::memory_order_acq_rel);   // the test seam (one-shot) adds a cut for the chain events only
			const bool chainCut = cutFlag || cutSeam;
			if (chainCut) chainEst->NoteEvent(SourceIdentity::Chain::EstimatorEvent::Cut, rowSequence);
			// Blank is an edge: a dark or flat scene flags it once, not on every evaluation.
			const bool blankNow = effectiveBlank;
			if (blankNow && !chainWasBlank) chainEst->NoteEvent(SourceIdentity::Chain::EstimatorEvent::Blank, rowSequence);
			chainWasBlank = blankNow;
			// Revert window: the evidence window is cleared at the END of a mixed (menu / overlay) episode and at the first cut after one; a
			// black frame (Blank above) and an ordinary cut never clear it. Frame-rate / cadence changes are not visible to the monitor.
			const bool mixedNow = frame.mixed || mixedForTest.load(std::memory_order_acquire);
			// Debounced (audit M2): a mixed episode counts only once it has lasted one ACQUIRING interval of source time (the estimator's plan,
			// measured, never a frame count); a one-frame blip clears nothing and arms nothing, a flickering menu is one episode.
			if (chainWindowPolicy.Frame(mixedNow, chainCut, j.seconds, chainEst->AcquiringIntervalSec()).clear)
				chainEst->NoteEvent(SourceIdentity::Chain::EstimatorEvent::ClearWindow, rowSequence);
			// SID r2 R7: while a counted menu / overlay episode is under way the estimator's upscale latch is not carried (the estimator ignores
			// this event unless its safety rules are on). The same episode feed as the revert window: nothing new is measured here.
			// M2: posted while the episode lasts; the estimator keeps at most ONE pending (coalesced), so other events are never evicted.
			if (chainWindowPolicy.CountedEpisodeActive())
				chainEst->NoteEvent(SourceIdentity::Chain::EstimatorEvent::MenuHold, rowSequence);
			chainEst->SetClassical(snapshot.reading, snapshot.axisRatioX < 1.0 ? snapshot.axisRatioX : snapshot.declaredRatio,
				snapshot.axisRatioY < 1.0 ? snapshot.axisRatioY : snapshot.declaredRatio);
			// Stage S2 (B1 / M1 / NEW-H1): forward fresh per-frame informative classical reading via the exact
			// public production helper (pre-update & latch-retained ReferenceDetail + PositiveDetailAboveNoRef fallback).
			if (chainSnapshotWanted)
			{
				chainEst->SetClassicalFresh(BuildClassicalFreshForChain(
					frame, refsForChain, mixedNow, rowSequence,
					static_cast<int64_t>(std::llround(j.seconds * 1e6)), intervalSeconds));
				chainSnapshotsBuilt.fetch_add(1, std::memory_order_relaxed);
			}
		}
		bool haveRecord = false;
		SourceIdentity::Record rec;
		if (idOn)
		{
			SourceIdentity::FrameInput in;
			in.seq = rowSequence;
			in.timeUs = static_cast<int64_t>(std::llround(j.seconds * 1e6));
			in.streamKey = j.streamKey;
			in.classical.reading = snapshot.reading;
			in.classical.declaredRatio = snapshot.declaredRatio;
			in.classical.confidence = snapshot.confidence;
			in.classical.axisRatioX = snapshot.axisRatioX;
			in.classical.axisRatioY = snapshot.axisRatioY;
			in.classical.axisConfidence = snapshot.axisConfidence;
			in.classical.kernel = snapshot.kernel;
			in.classical.kernelVotes = snapshot.kernelVotes;
			in.classical.kernelAgree = snapshot.kernelAgree;
			VpUnit::SourceQuality::CopyClassical(in.classical, snapshot);   // U12
			in.classical.detailAbove = detailAboveRaw;
			in.classical.chainHoldMask = static_cast<uint8_t>(chainHoldMask);   // 0 in Off (the record is not read there)
			in.deliveredRatio = frame.informative() ? frame.ratio : 0.0;
			in.noise = idNoise;
			in.apl = effectiveMean;
			in.blank = effectiveBlank;
			in.cut = cutFlag;
			in.fade = effectiveFade;
			in.nativeHeight = j.nativeHeight;
			in.quantStepCodes = static_cast<float>(forensicView.quantStepCodes);
			in.effectiveBits = static_cast<float>(forensicView.effectiveBits);
			in.bitDepthOrigin = static_cast<uint8_t>(forensicView.origin);
			in.sprtActive = true;
			const unsigned long long eventsBefore = sourceId.Events();
			sourceId.Push(in);
			if (sourceId.Events() != eventsBefore)
			{
				sourceIdEvents.fetch_add(sourceId.Events() - eventsBefore, std::memory_order_relaxed);
				if (chainEnabled.load(std::memory_order_acquire))
				{
					chainEst->NoteEvent(SourceIdentity::Chain::EstimatorEvent::AbrStep, rowSequence);   // SID r2 R5 switch (inert unless on)
					const SourceIdentity::AbrEvent& abrEv = sourceId.LastEvent();
					chainEst->NoteAbrStepEvent(abrEv.timeUs, abrEv.ratioStep, rowSequence);            // Stage S2 ChainStepMark (inert unless on)
				}
			}
			// Dump v4: every emitted ABR step event (boundary and report time) and every cut-confounded step the detector withheld.
			if (diagAbr.MaybeOn(diagTag))
			{
				using SourceIdentity::Diag::Num;
				const SourceIdentity::AbrStepDetector& det = sourceId.Detector();
				const std::string period = Num(static_cast<double>(det.MeasuredPeriodUs()) / 1e6);
				std::ostringstream f;
				if (sourceId.Events() != eventsBefore)
				{
					const SourceIdentity::AbrEvent& e = sourceId.LastEvent();
					f << "event," << rowSequence << ',' << Num(j.seconds) << ',' << e.seq << ',' << Num(static_cast<double>(e.timeUs) / 1e6) << ','
						<< (e.direction == SourceIdentity::AbrDirection::Drop ? "drop" : "rise") << ',' << Num(e.magnitude) << ',' << Num(e.ratioStep) << ','
						<< Num(e.confidence) << ',' << (e.onGrid ? 1 : 0) << ',' << (e.cutConfound ? 1 : 0) << ',' << period << '\n';
				}
				const uint64_t confounded = det.Confounded();
				if (confounded < diagConfounded)
					diagConfounded = 0;   // the detector was reset (a new source)
				for (; diagConfounded < confounded; ++diagConfounded)
					f << "confounded," << rowSequence << ',' << Num(j.seconds) << ",,,,,,,,1," << period << '\n';
				diagAbrRows = f.str();
				diagAbrWanted = true;
			}
			snapshot.frameQuality = sourceId.LastFrameQuality();
			snapshot.frameNoise = sourceId.LastNoise();
			// SHADOW: what the consensus would have changed, one line per field; the classical decision stands.
			haveRecord = sourceId.Held().ReadLatest(0, rec);
			if (idMode == SourceIdMode::Shadow)
				for (const std::string& line : SourceIdentity::WouldBeLines(sourceId.LastResult()))
				{
					DebugLog::Log("%s", line.c_str());
					Record("would_be" + std::string(12, ',') + SourceHistory::Field(line));
				}
		}
		if (diagOn)
		{
			using SourceIdentity::Diag::Num;
			std::ostringstream f;
			f << rowSequence << ',' << Num(j.seconds) << ',' << (idMode == SourceIdMode::On ? "on" : idMode == SourceIdMode::Shadow ? "shadow" : "off") << ','
				<< diagCodedBits.load(std::memory_order_acquire) << ',' << diagOutputBits.load(std::memory_order_acquire) << ','
				<< (frame.informative() ? 1 : 0) << ',' << frame.informativeTiles << ',' << frame.tiles << ',' << (frame.mixed ? 1 : 0) << ','
				<< (effectiveBlank ? 1 : 0) << ',' << (effectiveBlack ? 1 : 0) << ',' << (cutFlag ? 1 : 0) << ',' << snapshot.cuts << ','
				<< snapshot.shots << ',' << Num(frame.ratio) << ',' << Num(frame.ratioH) << ',' << Num(frame.ratioV) << ','
				<< Num(frame.horizontal.coherence) << ',' << Num(frame.vertical.coherence) << ',' << Num(tracker.Ratio()) << ','
				<< Num(tracker.Candidate()) << ',' << Num(trackerH.Ratio()) << ',' << Num(trackerH.Candidate()) << ',' << Num(trackerV.Ratio()) << ','
				<< Num(trackerV.Candidate()) << ',' << Num(snapshot.declaredRatio) << ',' << Num(snapshot.confidence) << ','
				<< Num(snapshot.axisRatioX) << ',' << Num(snapshot.axisRatioY) << ',' << Num(snapshot.axisConfidence) << ','
				<< Num(diagConfH) << ',' << Num(diagConfV) << ',' << (detailAboveRaw ? 1 : 0) << ',' << (detailAbove ? 1 : 0) << ','
				<< chainHoldMask << ',' << (idOn ? Num(snapshot.frameQuality) : std::string()) << ',' << (idOn ? Num(snapshot.frameNoise) : std::string())
				<< ',' << Num(effectiveMean) << ',' << sourceId.Events() << ',' << sourceId.Detector().Confounded() << ','
				<< Num(snapshot.evidenceSeconds) << '\n';
			diagFrameRow = f.str();
		}
		char row[256];
		snprintf(row, sizeof(row), "reading,%.4f,%.3f,%.3f,%.4f,%.4f,%.2f,%.2f,%.1f,%llu,%d/%d,%.4f,%.1f ms",
			frame.ratio, frame.vertical.coherence, frame.horizontal.coherence, snapshot.liveRatio, snapshot.declaredRatio,
			snapshot.confidence, VpUnit::SourceQuality::Of(snapshot), snapshot.effectiveBits, snapshot.cuts, frame.informativeTiles,
			frame.tiles, autoAppliedShared.load(std::memory_order_acquire), snapshot.analyseMs);
		{
			// The replay / identity columns (SourceHistory::Header): the frame's own readings and flags, the classical snapshot
			// behind the votes, then the consensus record (sid_*) when the pipeline runs.
			const std::vector<KernelInverse::Candidate>& kernels = KernelInverse::Candidates();
			const std::string kernelName = snapshot.kernel >= 0 && snapshot.kernel < static_cast<int>(kernels.size())
				? SourceHistory::Field(kernels[static_cast<size_t>(snapshot.kernel)].name) : std::string();
			char cols[640];
			const int n = snprintf(cols, sizeof(cols), ",%s,%.6f,%llu,%.4f,%.4f,%d,%d,%d,%d,%d,%.6f,%.4f,%.4f,%.3f,%d,%s,%d,%d",
				idMode == SourceIdMode::On ? "on" : idMode == SourceIdMode::Shadow ? "shadow" : "off", j.seconds,
				static_cast<unsigned long long>(rowSequence), frame.ratioV, frame.ratioH, detailAbove ? 1 : 0, frame.mixed ? 1 : 0,
				effectiveBlank ? 1 : 0, cutFlag ? 1 : 0, effectiveFade ? 1 : 0, effectiveMean,
				snapshot.axisRatioX, snapshot.axisRatioY, snapshot.axisConfidence, snapshot.kernel,
				kernelName.c_str(), snapshot.kernelVotes, snapshot.kernelAgree);
			if (idOn && haveRecord)
				snprintf(cols + n, sizeof(cols) - static_cast<size_t>(n), ",%.6f,%.2f,%d,%.4f,%.4f,%.4f,%s", snapshot.frameQuality, snapshot.frameNoise,
					rec.tier, rec.level, rec.ratioH, rec.ratioV,
					SourceHistory::Field(SourceIdentity::ReasonText(static_cast<SourceIdentity::ReasonCode>(rec.reason[static_cast<int>(SourceIdentity::Field::Quality)]))).c_str());
			else
				snprintf(cols + n, sizeof(cols) - static_cast<size_t>(n), ",,,,,,,");
			Record(row, cols);
		}
		if (bound)
		{
			// Frame-bound: a result that reaches the held queue AFTER its release point (the frame it belongs to
			// is already decided, D frames on) is applied late, so this run's decisions depended on the worker's
			// timing: classify exact per-miss cause (LatePoll vs DropOrBacklog) and count, never silent.
			// Skip sequences already billed as BoundedWaitTimeout (HIGH-3) and classify drops by per-event delta (MED-1).
			const uint64_t rel = releasedThrough.load(std::memory_order_acquire);
			const unsigned long long curJobs = jobsDropped.load(std::memory_order_relaxed);
			const unsigned long long curHeld = heldDropped.load(std::memory_order_relaxed);
			const unsigned long long curSkipped = submitSkipped.load(std::memory_order_relaxed);
			const bool newDropOrSkip = (curJobs != seenJobsDropped) || (curHeld != seenHeldDropped) || (curSkipped != seenSubmitSkipped);
			seenJobsDropped = curJobs;
			seenHeldDropped = curHeld;
			seenSubmitSkipped = curSkipped;
			if (j.sequence != 0 && j.sequence <= rel && j.sequence > timedOutThrough)
			{
				const uint64_t framesLate = (rel >= j.sequence) ? (rel - j.sequence + 1u) : 1u;
				const bool backlogOrDrop = j.hadBacklog || newDropOrSkip;
				RecordWaitMissLocked(backlogOrDrop ? WaitMissCause::DropOrBacklog : WaitMissCause::LatePoll,
					framesLate, snapshot.analyseMs);
			}
			PushHeld(j, workerReset);
			analysedThrough.store(j.sequence, std::memory_order_release);
			FinishSequence(j.sequence);
		}
		// Dump v4: the rows built above, written with `mutex` released (the render thread's Read / AutoFactors never wait on the file).
		const bool wantSuspicious = saveSuspiciousClipsRequested.load(std::memory_order_acquire)
			&& !originalPathway.load(std::memory_order_acquire);
		std::string suspiciousReason;
		std::string suspiciousPayload;
		if (wantSuspicious)
		{
			if (diagAbrWanted && !diagAbrRows.empty())
				suspiciousReason = "abr_step";
			else if (snapshot.forensicLowRungAbstains > suspiciousLastForensicLowRung)
			{
				suspiciousLastForensicLowRung = snapshot.forensicLowRungAbstains;
				suspiciousReason = "forensic_low_rung_abstain";
			}
			else if (snapshot.codingUnavailable && !snapshot.codingWhy.empty())
				suspiciousReason = "coding_unavailable";
			if (!suspiciousReason.empty())
			{
				// Any config change (disable/re-enable, dir switch, env-dir revert) clears dedup so the new sink sees it.
				if (suspiciousConfigGen.load(std::memory_order_acquire) != workerSuspiciousConfigGen)
					lastSuspiciousReason.clear();
				// Hardening: save only on change so persistent conditions (e.g. coding_unavailable) emit one file, not one per frame.
				// Do NOT latch lastSuspiciousReason here; only latch after SaveBundle(...) succeeds below.
				if (suspiciousReason != lastSuspiciousReason)
				{
					suspiciousPayload = "seq=" + std::to_string(j.sequence)
						+ " w=" + std::to_string(j.nativeWidth)
						+ " h=" + std::to_string(j.nativeHeight)
						+ " ratio=" + std::to_string(snapshot.declaredRatio)
						+ " conf=" + std::to_string(snapshot.confidence)
						+ " reason=" + suspiciousReason
						+ " note=" + snapshot.forensicStatusText
						+ "\n" + diagAbrRows;
				}
			}
			else
			{
				lastSuspiciousReason.clear();
			}
		}
		else
		{
			lastSuspiciousReason.clear();
		}
		if (!diagFrameRow.empty() || diagAbrWanted || !suspiciousPayload.empty())
		{
			lock.unlock();
			if (!diagFrameRow.empty() && diagFrames.Ready(diagTag, "a_frames", SourceIdentity::Diag::FramesHeaderV4()))
			{
				diagFrames.Out() << diagFrameRow;
				diagFrames.EndRow();
			}
			if (diagAbrWanted && diagAbr.Ready(diagTag, "a_abr", SourceIdentity::Diag::AbrHeaderV4()) && !diagAbrRows.empty())
			{
				diagAbr.Out() << diagAbrRows;
				diagAbr.EndRow();
			}
			if (!suspiciousPayload.empty())
			{
				// Hardening: worker thread is the SOLE owner of suspiciousClipSaver disk I/O; never hold suspiciousClipsMutex during writes.
				const uint64_t cfgGen = suspiciousConfigGen.load(std::memory_order_acquire);
				if (cfgGen != workerSuspiciousConfigGen)
				{
					bool pendingOn = false;
					std::string pendingDir;
					{
						std::lock_guard<std::mutex> sg(suspiciousClipsMutex);
						pendingOn = suspiciousClipsPendingEnabled;
						pendingDir = suspiciousClipsPendingDir;
						workerSuspiciousConfigGen = cfgGen;
					}
					if (!pendingOn)
					{
						suspiciousClipSaver.SetEnabled(false);
						lastSuspiciousReason.clear();
					}
					else if (pendingDir != suspiciousClipsDir || !suspiciousClipSaver.Enabled())
					{
						suspiciousClipsDir = pendingDir;
						lastSuspiciousReason.clear();
						SourceIdentity::Diag::SuspiciousClipSettings cfg;
						cfg.enabled = true;
						cfg.localDir = pendingDir;
						cfg.logSink = [](const std::string& line) { DebugLog::Log("%s", line.c_str()); };
						suspiciousClipSaver = SourceIdentity::Diag::SuspiciousClipSaver(cfg);
					}
				}
				if (saveSuspiciousClipsRequested.load(std::memory_order_acquire) && suspiciousClipSaver.Enabled())
				{
					if (suspiciousSessionTag.empty())
					{
						const auto nowEpoch = std::chrono::duration_cast<std::chrono::seconds>(
							std::chrono::system_clock::now().time_since_epoch()).count();
						suspiciousSessionTag = std::to_string(static_cast<long long>(nowEpoch)) + "_"
							+ std::to_string(SourceIdentity::Diag::NextInstance());
					}
					const std::string fileName = "sid_" + suspiciousSessionTag + "_"
						+ std::to_string(j.sequence != 0 ? j.sequence : snapshot.frames) + ".txt";
					if (suspiciousClipSaver.SaveBundle(fileName, suspiciousReason, suspiciousPayload.data(),
						static_cast<uint64_t>(suspiciousPayload.size())))
					{
						lastSuspiciousReason = suspiciousReason;
					}
				}
			}
		}
	}

	void Monitor::SetSaveSuspiciousClips(bool enabled, const std::string& localDir)
	{
		const bool effective = enabled && !originalPathway.load(std::memory_order_acquire);
		const bool applied = saveSuspiciousClipsApplied.load(std::memory_order_acquire);
		// H3: lock-free fast path on the per-frame render-thread call when:
		//  - off and already off, OR
		//  - on and already on with empty localDir and no prior explicit dir (env dir already resolved).
		// Transitioning from an explicit dir back to empty still re-resolves env dir once and clears the flag.
		if (!effective && !applied)
			return;
		if (effective && applied && localDir.empty() && !suspiciousClipsHadExplicitDir.load(std::memory_order_acquire))
			return;
		if (!effective)
		{
			{
				std::lock_guard<std::mutex> sg(suspiciousClipsMutex);
				suspiciousClipsPendingEnabled = false;
				suspiciousClipsPendingDir.clear();
				suspiciousConfigGen.fetch_add(1u, std::memory_order_acq_rel);
			}
			suspiciousClipsHadExplicitDir.store(false, std::memory_order_release);
			saveSuspiciousClipsRequested.store(false, std::memory_order_release);
			saveSuspiciousClipsApplied.store(false, std::memory_order_release);
			return;
		}
		std::string dir = localDir;
		const bool hadExplicitDir = !localDir.empty();
		if (dir.empty())
		{
#ifdef _MSC_VER
			char* v = nullptr;
			size_t len = 0;
			if (_dupenv_s(&v, &len, "VP_SID_SUSPICIOUS_CLIPS_DIR") == 0 && v != nullptr)
			{
				dir = v;
				std::free(v);
			}
			if (dir.empty() && _dupenv_s(&v, &len, "LOCALAPPDATA") == 0 && v != nullptr)
			{
				dir = std::string(v) + "\\VideoProcessor\\suspicious_clips";
				std::free(v);
			}
#else
			if (const char* v = std::getenv("VP_SID_SUSPICIOUS_CLIPS_DIR"))
				dir = v;
#endif
		}
		// Never perform disk I/O or seeding while holding suspiciousClipsMutex or on the render thread.
		// Publish pending config and bump generation BEFORE exposing saveSuspiciousClipsRequested = true.
		{
			std::lock_guard<std::mutex> sg(suspiciousClipsMutex);
			if (dir != suspiciousClipsPendingDir || !suspiciousClipsPendingEnabled)
			{
				suspiciousClipsPendingDir = std::move(dir);
				suspiciousClipsPendingEnabled = true;
				suspiciousConfigGen.fetch_add(1u, std::memory_order_acq_rel);
			}
		}
		suspiciousClipsHadExplicitDir.store(hadExplicitDir, std::memory_order_release);
		saveSuspiciousClipsRequested.store(true, std::memory_order_release);
		saveSuspiciousClipsApplied.store(true, std::memory_order_release);
	}

	void Monitor::SetDiagnosticTag(const std::string& tag)
	{
		diagTag.Set(tag);
		chainEst->SetDiagnosticTag(tag.empty() ? tag : tag + ".monchain");
	}

	void Monitor::SetDiagnosticDepths(int codedBits, int outputBits)
	{
		diagCodedBits.store(codedBits, std::memory_order_release);
		diagOutputBits.store(outputBits, std::memory_order_release);
		chainEst->SetDiagnosticDepths(codedBits, outputBits);
	}

	void Monitor::SetSelection(const std::string& value)
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (selection != value)
		{
			selection = value;
			if (value != "auto") autoAppliedShared.store(1.0, std::memory_order_release);
		}
	}

	std::string Monitor::Selection() const
	{
		std::lock_guard<std::mutex> lock(mutex);
		return selection;
	}

	double Monitor::AutoFactor(int nativeHeight, double minimumConfidence, std::string& why, double seconds, uint64_t renderSequence)
	{
		why.clear();
		const bool bound = frameBound.load(std::memory_order_acquire);
		// Frame-bound: source seconds only (never the steady clock), made monotone; and only the
		// analysis of frames <= renderSequence - D is visible.
		const double now = bound ? DecisionNow(seconds) : seconds >= 0.0 ? seconds :
			std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		bool boundReset = false;
		if (bound)
		{
			bool waited = false;
			bool waitedOk = true;
			if (deterministicWait.load(std::memory_order_acquire) &&
				(autoReset.load(std::memory_order_acquire) || !haveBoundWaitSeq || lastBoundWaitSeq != renderSequence) &&
				!ReadyFor(renderSequence))
			{
				waited = true;
				waitedOk = WaitForReadyDeterministic(renderSequence);
			}
			const bool released = ReleaseHeldFor(renderSequence, waited && !waitedOk);
			if (waited)
			{
				haveBoundWaitSeq = true;
				lastBoundWaitSeq = renderSequence;
			}
			const bool carried = pendingBoundReset.exchange(false, std::memory_order_acq_rel);
			boundReset = released || carried;
		}
		const Snapshot s = Read();
		const double before = autoApplied;
		const bool fixes = LatchFixes();
		// SID r2 N1: a chain latch release by its no-cut CEILING not shown yet (the counter only moves while the safety rules are on).
		// fx/dv-frame-quiet: frame-bound reads the releases stamped up to the frame the monitor may see (render sequence - D), not the live counter.
		latchCeilingCount = bound ? chainEst->LatchCeilingReleasesThrough(renderSequence > frameLead.load(std::memory_order_acquire) ?
			renderSequence - frameLead.load(std::memory_order_acquire) : 0) : chainEst->LatchCeilingReleases();
		latchCeilingPending = latchCeilingCount != latchCeilingSeen;
		latchCeilingGateClear = false;
		if (latchCeilingPending && latchCeilingFloorFor != latchCeilingCount)
		{
			// N2: the cue just appeared: the newest gate record seen so far is from before it.
			latchCeilingFloorFor = latchCeilingCount;
			latchCeilingFloorValid = gateLastValid;
			latchCeilingFloorSeq = gateLastSeq;
			latchCeilingFloorTimeUs = gateLastTimeUs;
		}
		// The source frame interval, measured (the pan speed's time base).
		if (renderSequence > clockSequence && clockSequence != 0)
		{
			const double per = (now - clockSeconds) / static_cast<double>(renderSequence - clockSequence);
			if (per > 0.0 && per < 1.0) secondsPerFrame = secondsPerFrame > 0.0 ? secondsPerFrame + 0.1 * (per - secondsPerFrame) : per;
		}
		if (renderSequence > clockSequence) { clockSequence = renderSequence; clockSeconds = now; }
		const bool resetFlagged = autoReset.exchange(false, std::memory_order_acq_rel);
		if (resetFlagged || boundReset)
		{
			{
				std::lock_guard<std::mutex> aheadLock(aheadMutex);
				ClearAheadEventLocked();
			}
			{
				std::lock_guard<std::mutex> judgeLock(frameJudgeMutex);
				frameJudge.Reset();
				u7AheadHistory.clear();
			}
			BeginAheadEra(epoch.load(std::memory_order_acquire));
			autoNotBeforeCuts = 0;
			lastDecisionSequence = 0;
			cutsNotUsable = ~0ull;
			clockSequence = 0;
			panSequence = 0;
			autoApplied = autoPending = 1.0;
			axisApplied[0] = axisApplied[1] = axisPending[0] = axisPending[1] = 1.0;   // SR-4: the per-axis state too, at once
			disengagePending = false;
			// SR-4 (live mode): after a Discontinuity() the snapshot read above can still be the old era's until the worker's reset
			// has run: nothing is wished until a snapshot from the new evidence era arrives.
			if (!bound && resetFlagged) awaitEvidenceEpoch = discontinuityEpoch.load(std::memory_order_acquire);
			awaitNoted = false;
			nextFadeSeconds = 0.0;   // a discontinuity: the old picture is not faded from
			lastEventSwitchSequence = renderSequence;
			if (before < 1.0) why = "native at once (" + (s.lastDiscontinuity.empty() ? std::string("discontinuity") : s.lastDiscontinuity) + ")";
		}
		uniformAwaitingEvidence = !bound && s.evidenceEpoch < awaitEvidenceEpoch;
		double wanted = s.reading && s.declaredRatio < 1.0 && s.confidence >= minimumConfidence ? s.declaredRatio : 1.0;
		// Source identity (doc 78 section 5, N1): with source_id_consensus On and a fresh record, WHAT is wanted is the CONSENSUS's
		// value (chain + classical voters) IN PLACE OF the tracker's declared value: a latched uniform ratio below native is the
		// wish, anything else is native. WHEN stays the original latch's: the same engage moments, dwell, crossfade and the same
		// gentle / immediate revert paths below. A stale or absent record: the classical value above, visibly (SourceIdGateFallback).
		// Off = the original, byte for byte; Shadow = the original decides (SourceIdGate is not 'on').
		double gateH = 1.0, gateV = 1.0;
		bool gateUsed = false;
		{
			const IdGate gate = SourceIdGate(seconds >= 0.0 ? seconds : now);
			if (latchCeilingPending)
			{
				// N2: the cue is used only through a fresh gate with the safety rules on (Shadow / Off / a stale record / rules off: dropped),
				// and only by the first fresh record after it: native on both axes (latched native, or not latched) uses it below; any
				// other reading drops it, so a later unrelated native switch takes its own path (cut-wait / release fade).
				const bool gateNative = gate.ratioH >= 0.99 && gate.ratioV >= 0.99;
				const bool afterCue = !latchCeilingFloorValid || gate.seq != latchCeilingFloorSeq || gate.timeUs != latchCeilingFloorTimeUs;
				if (!gate.on || !gate.fresh || !chainEst->SafetyRules())
					DropLatchCeilingCue();
				else if (gateNative)
					latchCeilingGateClear = true;
				else if (afterCue)
					DropLatchCeilingCue();
			}
			if (gate.fresh)
			{
				gateLastValid = true;
				gateLastSeq = gate.seq;
				gateLastTimeUs = gate.timeUs;
				const double tol = 0.03;
				const bool uniform = gate.latchedH && gate.latchedV && std::fabs(gate.ratioH - gate.ratioV) <= tol * (std::max)(gate.ratioH, gate.ratioV);
				wanted = uniform && gate.ratioH < 1.0 ? 0.5 * (gate.ratioH + gate.ratioV) : 1.0;
				gateUsed = true;
				gateH = gate.ratioH;
				gateV = gate.ratioV;
			}
		}
		if (uniformAwaitingEvidence)
		{
			wanted = 1.0;
			if (!awaitNoted && why.empty()) why = "native (waiting for the new source's first reading)";
			awaitNoted = true;
		}
		// SID r2 (owner 2026-11-11): only a TWO-AXIS CONVENTIONAL pair is re-based, the classical tracker's value (uniform: the same
		// ratio on both axes) and the consensus's uniform wish (its two latched ratios) alike; anything else is held (shown by
		// AutoFactors, never applied). Only with the raster width (AutoFactors); not in the Original pathway.
		uniformConventionHeld = false;
		if (wanted < 1.0 && autoConventionCheck && ConventionApplies())   // F4: width <= 0 holds (ConventionalRebase), as on the per-axis path
		{
			const double rH = gateUsed ? gateH : wanted, rV = gateUsed ? gateV : wanted;
			if (!ConventionalRebase(rH, rV, autoRasterWidth, nativeHeight))
			{
				uniformConventionHeld = true;
				uniformHeldH = rH;
				uniformHeldV = rV;
				wanted = 1.0;
			}
		}
		// Lines: an even height derived from the frame's own height (general).
		if (wanted < 1.0 && nativeHeight > 0)
		{
			const int lines = 2 * static_cast<int>(std::lround(wanted * nativeHeight * 0.5));
			wanted = lines < nativeHeight ? static_cast<double>(lines) / nativeHeight : 1.0;
		}
		const double tolerance = 0.01;
		if (wanted > autoApplied + tolerance || (wanted >= 1.0 && autoApplied < 1.0))
		{
			// Up (towards native). Detail above the re-based height (the declared reading rose)
			// is the harmful direction: at once. Only the confidence fell: at the next cut,
			// at most kDisengageWaitSeconds later, so the scaler does not change mid-scene.
			const bool detailAbove = !s.reading || s.declaredRatio > autoApplied + tolerance;
			// SID r2 N1: the consensus went native because the chain latch was released by its no-cut ceiling (no cut, black or fade came
			// within 60 s of its bound): at once, shown through the engage crossfade (source_resolution_crossfade_s), not the release fade.
			const bool ceiling = latchCeilingPending && latchCeilingGateClear && wanted >= 1.0;
			if (ceiling)
			{
				autoApplied = autoPending = wanted;
				disengagePending = false;
				nextFadeSeconds = fixes ? CrossfadeSeconds() : 0.0;
				latchCeilingSeen = latchCeilingCount;
				latchCeilingPending = false;
				why = "native by a crossfade (the upscale latch's no-cut ceiling)";
			}
			else if (detailAbove)
			{
				autoApplied = autoPending = wanted;
				disengagePending = false;
				nextFadeSeconds = fixes ? ReleaseFade() : 0.0;
				if (why.empty()) why = wanted >= 1.0 ? "native at once (detail above the re-based height)" : "raised at once (detail above the re-based height)";
			}
			else if (!disengagePending)
			{
				disengagePending = true;
				disengageSince = now;
				disengageCuts = s.moments;
				disengageFrames = s.frames;
				why = "confidence fell: native at the next cut or black (within 5 s)";
			}
			else if (s.moments != disengageCuts || (s.frameBlank && s.frames != disengageFrames) || now - disengageSince >= kDisengageWaitSeconds)
			{
				why = s.moments != disengageCuts ? "native at a cut (confidence fell)" :
					s.frameBlank && s.frames != disengageFrames ? "native during a black or flat frame (confidence fell)" :
					"native after 5 s without a cut (confidence fell)";
				autoApplied = autoPending = wanted;
				disengagePending = false;
				nextFadeSeconds = fixes ? ReleaseFade() : 0.0;
			}
		}
		else
			disengagePending = false;

		if (wanted < autoApplied - tolerance)
		{
			// Down: wait for the next cut so the picture never changes mid-shot.
			bool armed = false;
			if (std::fabs(wanted - autoPending) > tolerance)
			{
				// SR-1: a down move is pending only while this branch is taken on consecutive decisions, so this arms afresh.
				autoPending = wanted;
				autoPendingCuts = s.moments;
				autoPendingFrames = s.frames;
				autoPendingSince = now;
				armed = true;
				why = fixes ? "confirmed: waiting for a cut, a black, a fast pan or a low-detail moment (else a crossfade)" :
					"waiting for the next cut or black";
			}
			AheadState a;
			{
				std::lock_guard<std::mutex> lock(aheadMutex);
				a = ahead;
			}
			// SR-3: the look-ahead event is consumed only on the decision whose window (lastDecisionSequence, renderSequence] holds it.
			// A seek back (the render sequence below the last decision) starts the window at the beginning; a repeated one has none.
			const uint64_t windowLow = renderSequence < lastDecisionSequence ? 0 : lastDecisionSequence;
			if (renderSequence != 0 && a.eventSequence != 0)
			{
				bool missed = a.eventSequence <= windowLow;   // found late: its frame has been decided already
				if (!missed && a.eventSequence <= renderSequence && !a.ready)
				{
					if (bound && deterministicWait.load(std::memory_order_acquire))
						WaitForAheadVerdict(a.eventSequence);
					{
						std::lock_guard<std::mutex> lock(aheadMutex);
						a = ahead;
					}
					missed = a.eventSequence != 0 && !a.ready;
				}
				if (missed)
				{
					DropAheadEventMissed(a.eventSequence);
					a.eventSequence = 0;
				}
			}
			// Frame-bound too (refs/121 decision (i)): the look-ahead lands the engage on the next detected cut.
			// Arming does not consume this check: the arm frame evaluates the look-ahead verdict with the new pending value.
			const bool aheadDue = renderSequence != 0 && a.eventSequence != 0 && a.ready && renderSequence >= a.eventSequence;
			if (aheadDue)
			{
				// The frame after the cut / black, read ahead of display: it decides (SID-20: unreadable look-ahead never counts as agreement).
				const bool agrees = a.informative && std::fabs(a.ratio - wanted) <= 0.02;
				std::lock_guard<std::mutex> lock(aheadMutex);
				if (agrees)
				{
					autoApplied = wanted;
					// F35: hard switch ONLY on the exact event frame itself; if landed later, crossfade.
					const bool exactEventFrame = (renderSequence == a.eventSequence);
					nextFadeSeconds = exactEventFrame ? 0.0 : (fixes ? CrossfadeSeconds() : 0.0);
					lastEventSwitchSequence = exactEventFrame ? renderSequence : 0;
					++ahead.verified;
					why = exactEventFrame
						? "engaged at the cut / black (look-ahead verified)"
						: "engaged by a crossfade (look-ahead cut passed)";
				}
				else
				{
					autoPending = autoApplied;
					autoNotBeforeCuts = s.moments + 1;   // the event's cut, when the monitor sees it, is not used
					++ahead.cancelled;
					why = "look-ahead: the next shot disagrees - staying";
				}
				ahead.eventSequence = 0;
				ahead.ready = false;
			}
			else if (armed)
			{
				// The arm frame: the reactive triggers are not run on it.
			}
			else if (fixes)
			{
				// Latch fixes (owner 2026-10-17): switch at the first cut, real black, fast pan or
				// low-detail moment; after the longest wait, a crossfade.
				const bool cutAllowed = !(s.moments <= autoNotBeforeCuts && autoNotBeforeCuts != 0);
				const int trigger = EngageTrigger(s, autoPendingCuts, autoPendingFrames, autoPendingSince, now, renderSequence, cutAllowed, why);
				if (trigger != 0)
				{
					autoApplied = wanted;
					nextFadeSeconds = trigger == 2 ? CrossfadeSeconds() : 0.0;
					lastEventSwitchSequence = (trigger == 1) ? renderSequence : 0;
					// Frame-bound: the reactive trigger is the FALLBACK for an absent or stale look-ahead; counted and shown (Ctrl+I, Config status).
					if (bound && !(renderSequence != 0 && aheadLastSequence > renderSequence))
						engagedReactive.fetch_add(1, std::memory_order_relaxed);
				}
			}
			else if (s.moments <= autoNotBeforeCuts && autoNotBeforeCuts != 0)
			{
				// After a look-ahead cancel: wait for a later cut.
			}
			else if (s.moments != autoPendingCuts)
			{
				autoApplied = wanted;
				why = "engaged at a cut";
			}
			else if (s.frameBlank && s.frames != autoPendingFrames)
			{
				// A black or flat frame (a fade's dark end): the change cannot be seen.
				autoApplied = wanted;
				why = "engaged during a black or flat frame";
			}
		}
		else
		{
			// SR-1: the down branch was not taken (the reading recovered, or an up-wait is running): nothing is pending any more, so a
			// later down move re-arms with fresh cut / frame / time stamps instead of engaging on stale ones. A cancel's guard stays.
			autoPending = autoApplied;
			if (!disengagePending) ClearAheadEvent();
		}
		lastDecisionSequence = renderSequence;
		autoAppliedShared.store(autoApplied, std::memory_order_release);
		if (!why.empty())
		{
			char row[160];
			snprintf(row, sizeof(row), "auto,,,,,%.4f,%.2f,,,%llu,,%.4f,", s.declaredRatio, s.confidence, s.cuts, autoApplied);
			std::lock_guard<std::mutex> lock(mutex);
			Record(row + SourceHistory::Field(why));
		}
		return autoApplied;
	}

	void Monitor::AutoFactors(int nativeWidth, int nativeHeight, double minimumConfidence, std::string& why,
		double& factorX, double& factorY, double seconds, uint64_t renderSequence)
	{
		autoRasterWidth = nativeWidth;   // SID r2 (owner 2026-11-11): AutoFactor's convention check needs the raster width
		conventionRasterW.store(nativeWidth, std::memory_order_release);
		conventionRasterH.store(nativeHeight, std::memory_order_release);
		autoConventionCheck = true;
		const double uniform = AutoFactor(nativeHeight, minimumConfidence, why, seconds, renderSequence);
		autoConventionCheck = false;
		autoRasterWidth = 0;
		// What is held (shown through Snapshot::conventionNote, logged once per episode): 0 nothing, 1 single-axis, 2 non-standard size.
		const auto publishHeld = [this](int kind, double h, double v)
		{
			const int was = conventionHeldKind.exchange(kind, std::memory_order_acq_rel);
			conventionHeldH.store(h, std::memory_order_release);
			conventionHeldV.store(v, std::memory_order_release);
			if (kind != 0 && kind != was && NamedHold(h, v, true) == nullptr)   // a named parked entry: its own line and counter
				DebugLog::Log("source_resolution: %s re-base held (H %.4f x V %.4f; only two-axis listed sizes are re-based)",
					kind == 1 ? "single-axis" : "non-standard size", h, v);
		};
		const double now = frameBound.load(std::memory_order_acquire) ? DecisionNow(seconds) : seconds >= 0.0 ? seconds :
			std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		const Snapshot s = Read();
		// A discontinuity: the per-axis state back to native too.
		if (s.discontinuities != axisDiscontinuities)
		{
			axisDiscontinuities = s.discontinuities;
			axisApplied[0] = axisApplied[1] = axisPending[0] = axisPending[1] = 1.0;
		}
		// The geometry record's visible fallback (product.source_geometry): evaluated on every call while the consensus is On. The chain
		// records are stamped in the frame's RAW source seconds (as the estimator and P14 do); the never-backwards decision clock would
		// read every record stale after a backwards seek.
		{
			namespace Geo = SourceIdentity::Geometry;
			FallbackCatalog::Decision d = FallbackCatalog::Released(Geo::kFallbackId);
			if (SourceIdConsensus())
			{
				Geo::Record grec;
				unsigned readCause = 0;
				const bool have = ReadGeometry(grec, readCause);
				Geo::Delivered delivered;
				delivered.width = nativeWidth;
				delivered.height = nativeHeight;
				const int64_t nowUs = static_cast<int64_t>(std::llround((seconds >= 0.0 ? seconds : now) * 1e6));
				d = Geo::Confident(have ? &grec : nullptr, delivered, nowUs, Geo::Consumer::Status, Geo::detail::kAnySeq, have ? 0u : readCause).fallback;
			}
			std::lock_guard<std::mutex> lock(gateMutex);
			geometryDecision = d;
		}
		if (uniform < 1.0)
		{
			factorX = factorY = uniform;
			axisApplied[0] = axisApplied[1] = axisPending[0] = axisPending[1] = 1.0;
			singleAxisHeldAxis.store(-1, std::memory_order_release);   // F3: a uniform re-base holds no single axis
			singleAxisHeldLogged = false;
			if (uniformConventionHeld) publishHeld(2, uniformHeldH, uniformHeldV); else publishHeld(0, 1.0, 1.0);
			Transit(factorX, factorY, now);
			return;
		}
		// The wanted per-axis factors: even sizes from the frame's own (general).
		double wanted[2] = { 1.0, 1.0 };
		// Source identity (N1): with the consensus On and a fresh record the per-axis wish is the CONSENSUS's latched ratio of that axis
		// (native for an axis it has not latched), in place of the tracker's per-axis reading; otherwise the tracker's.
		const IdGate gate = SourceIdGate(seconds >= 0.0 ? seconds : now);
		if (!gate.fresh)
		{
			// F3: the consensus's single-axis hold lasts only while its record is fresh (also when no per-axis branch runs below).
			singleAxisHeldAxis.store(-1, std::memory_order_release);
			singleAxisHeldLogged = false;
		}
		int heldKind = 0;
		double heldH = 1.0, heldV = 1.0;
		if (!uniformAwaitingEvidence && (gate.fresh || (s.reading && s.axisConfidence >= minimumConfidence)))
		{
			const int sizes[2] = { nativeWidth, nativeHeight };
			double ratios[2] = { 1.0, 1.0 };
			if (gate.fresh)
			{
				ratios[0] = gate.latchedH ? gate.ratioH : 1.0;
				ratios[1] = gate.latchedV ? gate.ratioV : 1.0;
				// SID r2: two-axis-only re-base. Exactly one axis below native is detected and LOGGED, not applied, unless the switch is on.
				if ((ratios[0] < 1.0) != (ratios[1] < 1.0) && !singleAxisRebase.load(std::memory_order_acquire))
				{
					if (!singleAxisHeldLogged)
					{
						if (NamedHold(ratios[0] < 1.0 ? ratios[0] : 1.0, ratios[0] < 1.0 ? 1.0 : ratios[1], true) == nullptr)   // named: its own line
						DebugLog::Log("source_id: single-axis re-base held (axis %s ratio %.4f; two axes are required)", ratios[0] < 1.0 ? "H" : "V", ratios[0] < 1.0 ? ratios[0] : ratios[1]);
						singleAxisHeldLogged = true;
					}
					// L6: visible in the status line while held (SourceIdStatusLine).
					singleAxisHeldRatio.store(ratios[0] < 1.0 ? ratios[0] : ratios[1], std::memory_order_release);
					singleAxisHeldAxis.store(ratios[0] < 1.0 ? 0 : 1, std::memory_order_release);
					ratios[0] = ratios[1] = 1.0;
				}
				else
				{
					singleAxisHeldLogged = false;   // L6: any other state ends the held episode (the next one is logged again)
					singleAxisHeldAxis.store(-1, std::memory_order_release);
				}
				// SID r2 (owner 2026-11-11): two axes below native re-base only as a listed pair (else the uniform hold above is undone here).
				if (ratios[0] < 1.0 && ratios[1] < 1.0 && ConventionApplies() && !ConventionalRebase(ratios[0], ratios[1], nativeWidth, nativeHeight))
				{
					heldKind = 2;
					heldH = ratios[0];
					heldV = ratios[1];
					ratios[0] = ratios[1] = 1.0;
				}
			}
			else
			{
				singleAxisHeldAxis.store(-1, std::memory_order_release);   // L6: no consensus re-base, nothing held
				ratios[0] = s.axisRatioX;
				ratios[1] = s.axisRatioY;
				// SID r2 (owner 2026-11-11): the CLASSICAL per-axis reading re-bases only a two-axis conventional pair. One axis below native
				// (unless the single-axis switch is on) or a pair outside the list: held, shown, never applied.
				if (ConventionApplies() && (ratios[0] < 1.0 || ratios[1] < 1.0))
				{
					const bool single = (ratios[0] < 1.0) != (ratios[1] < 1.0);
					if (single ? !singleAxisRebase.load(std::memory_order_acquire) : !ConventionalRebase(ratios[0], ratios[1], nativeWidth, nativeHeight))
					{
						heldKind = single ? 1 : 2;
						heldH = ratios[0];
						heldV = ratios[1];
						ratios[0] = ratios[1] = 1.0;
					}
				}
			}
			for (int a = 0; a < 2; ++a)
				if (ratios[a] < 1.0 && sizes[a] > 0)
				{
					const int px = 2 * static_cast<int>(std::lround(ratios[a] * sizes[a] * 0.5));
					wanted[a] = px < sizes[a] ? static_cast<double>(px) / sizes[a] : 1.0;
				}
		}
		// The uniform wish AutoFactor held (non-standard size) is shown while nothing else re-bases.
		if (heldKind == 0 && uniformConventionHeld && wanted[0] >= 1.0 && wanted[1] >= 1.0)
		{
			heldKind = 2;
			heldH = uniformHeldH;
			heldV = uniformHeldV;
		}
		publishHeld(heldKind, heldH, heldV);
		const double tolerance = 0.01;
		std::string axisWhy;
		const bool up = wanted[0] > axisApplied[0] + tolerance || wanted[1] > axisApplied[1] + tolerance;
		if (up)
		{
			// Detail returned on an axis, or the confidence fell: native at once (the
			// conservative direction; the per-axis path is the stricter one).
			axisApplied[0] = (std::max)(axisApplied[0], wanted[0]);
			axisApplied[1] = (std::max)(axisApplied[1], wanted[1]);
			if (wanted[0] >= 1.0) axisApplied[0] = 1.0;
			if (wanted[1] >= 1.0) axisApplied[1] = 1.0;
			axisPending[0] = axisApplied[0];
			axisPending[1] = axisApplied[1];
			// SID r2 N1: after a no-cut ceiling release of the chain latch, the engage crossfade (as the uniform path).
			const bool ceiling = latchCeilingPending && gate.fresh && gate.ratioH >= 0.99 && gate.ratioV >= 0.99 && chainEst->SafetyRules();
			axisWhy = ceiling ? "per axis: native by a crossfade (the upscale latch's no-cut ceiling)" : "per axis: back towards native at once";
			nextFadeSeconds = LatchFixes() ? (ceiling ? CrossfadeSeconds() : ReleaseFade()) : 0.0;
			if (ceiling)
			{
				latchCeilingSeen = latchCeilingCount;
				latchCeilingPending = false;
			}
		}
		else if (wanted[0] < axisApplied[0] - tolerance || wanted[1] < axisApplied[1] - tolerance)
		{
			// Down: at the next cut or black frame, as the uniform path.
			if (std::fabs(wanted[0] - axisPending[0]) > tolerance || std::fabs(wanted[1] - axisPending[1]) > tolerance)
			{
				axisPending[0] = wanted[0];
				axisPending[1] = wanted[1];
				axisPendingCuts = s.moments;
				axisPendingFrames = s.frames;
				axisPendingSince = now;
				axisWhy = "per axis: waiting for the next cut or black";
			}
			else if (LatchFixes())
			{
				std::string triggerWhy;
				const int trigger = EngageTrigger(s, axisPendingCuts, axisPendingFrames, axisPendingSince, now, renderSequence, true, triggerWhy);
				if (trigger != 0)
				{
					axisApplied[0] = wanted[0];
					axisApplied[1] = wanted[1];
					nextFadeSeconds = trigger == 2 ? CrossfadeSeconds() : 0.0;
					lastEventSwitchSequence = (trigger == 1) ? renderSequence : 0;
					axisWhy = "per axis: " + triggerWhy;
				}
			}
			else if (s.moments != axisPendingCuts || (s.frameBlank && s.frames != axisPendingFrames))
			{
				axisApplied[0] = wanted[0];
				axisApplied[1] = wanted[1];
				axisWhy = s.moments != axisPendingCuts ? "per axis: engaged at a cut" : "per axis: engaged during a black or flat frame";
			}
		}
		else
		{
			// SR-1: no down move is pending any more (the reading recovered): the next one re-arms with fresh stamps.
			axisPending[0] = axisApplied[0];
			axisPending[1] = axisApplied[1];
		}
		if (!axisWhy.empty())
		{
			char row[200];
			snprintf(row, sizeof(row), "auto,,,,,%.4f,%.2f,,,%llu,,%.4f x %.4f,", s.axisRatioY, s.axisConfidence, s.cuts, axisApplied[0], axisApplied[1]);
			{
				std::lock_guard<std::mutex> lock(mutex);
				Record(row + SourceHistory::Field(axisWhy));
			}
			why = why.empty() ? axisWhy : why + "; " + axisWhy;
		}
		factorX = axisApplied[0];
		factorY = axisApplied[1];
		// SID r2 N1: a pending ceiling release with nothing engaged any more (the gate clear, both paths native) has nothing to fade.
		if (latchCeilingPending && latchCeilingGateClear && autoApplied >= 1.0 && axisApplied[0] >= 1.0 && axisApplied[1] >= 1.0)
		{
			latchCeilingSeen = latchCeilingCount;
			latchCeilingPending = false;
		}
		Transit(factorX, factorY, now);
	}

	int Monitor::EngageTrigger(const Snapshot& s, unsigned long long pendingCuts, unsigned long long pendingFrames, double pendingSince,
		double now, uint64_t renderSequence, bool cutAllowed, std::string& why)
	{
		// The look-ahead, while it runs, finds the cut on the frame itself: the tracker's (a tile copy
		// later) is not used then.
		const bool aheadLive = renderSequence != 0 && aheadLastSequence > renderSequence;
		const bool newFrame = s.frames != pendingFrames;
		// F35 (Routes 3 & 5): ONE rule — only hard-switch (return 1) when landing on the exact event
		// frame itself (renderSequence == 0 in unsequenced unit tests, or s.analysedSequence == renderSequence).
		// Whenever the reactive snapshot is delayed (frame-bound lead D, async worker lag, or a short queue dip
		// where !aheadLive momentarily), crossfade (return 2) instead of hard-switching mid-shot.
		const bool onEventFrame = (renderSequence == 0) || (s.analysedSequence != 0 && s.analysedSequence == renderSequence);
		// A cut found across a lost tile copy happened somewhere in a longer span: switching on it could
		// land mid-shot, so it waits for the next moment.
		if (cutAllowed && !aheadLive && s.moments != pendingCuts && s.moments != cutsNotUsable)
		{
			if (s.momentSpan <= 1.5 * intervalSeconds + 1e-6)
			{
				why = onEventFrame ? "engaged at a cut" : "engaged by a crossfade (delayed cut)";
				return onEventFrame ? 1 : 2;
			}
			cutsNotUsable = s.moments;
		}
		if (!aheadLive && s.frameBlack && newFrame)
		{
			why = onEventFrame ? "engaged during a real black" : "engaged by a crossfade (delayed black)";
			return onEventFrame ? 1 : 2;
		}
		// A fast pan: motion blur hides the change (MotionValidity's pair, at most two frames old).
		if (panSequence != 0 && renderSequence != 0 && renderSequence - (std::min)(renderSequence, panSequence) <= 2 &&
			secondsPerFrame > 0.0 && s.nativeHeight > 0)
		{
			const double heightsPerSecond = panPixelsPerFrame / secondsPerFrame / s.nativeHeight;
			if (heightsPerSecond >= kPanHeightsPerSecond)
			{
				const bool onPanFrame = (panSequence == renderSequence);
				why = onPanFrame ? "engaged during a fast pan" : "engaged by a crossfade (delayed fast pan)";
				return onPanFrame ? 1 : 2;
			}
		}
		// A moment of very low detail: no tile above the floor (nothing the change could show on).
		if (!aheadLive && s.frameBlank && newFrame)
		{
			why = onEventFrame ? "engaged during a low-detail moment" : "engaged by a crossfade (delayed low-detail moment)";
			return onEventFrame ? 1 : 2;
		}
		if (now - pendingSince >= EngageMaxWait()) { why = "engaged by a crossfade (no cut within the wait)"; return 2; }
		return 0;
	}

	void Monitor::Transit(double factorX, double factorY, double now)
	{
		if (!LatchFixes())
		{
			fadeFromX = lastFactorX = factorX;
			fadeFromY = lastFactorY = factorY;
			fadeDuration = 0.0;
			nextFadeSeconds = 0.0;
			return;
		}
		if (std::fabs(factorX - lastFactorX) > 1e-9 || std::fabs(factorY - lastFactorY) > 1e-9)
		{
			// From what is on screen now (mid-fade: the path being left stays the 'from').
			const double w = FadeWeight(now - fadeStart, fadeDuration);
			if (w >= 1.0) { fadeFromX = lastFactorX; fadeFromY = lastFactorY; }
			fadeStart = now;
			// Back to what is being faded from (a reversal mid-fade): nothing left to fade.
			const bool same = std::fabs(fadeFromX - factorX) <= 1e-9 && std::fabs(fadeFromY - factorY) <= 1e-9;
			fadeDuration = same ? 0.0 : nextFadeSeconds;
			lastFactorX = factorX;
			lastFactorY = factorY;
		}
		nextFadeSeconds = 0.0;
	}

	Monitor::Transition Monitor::AutoTransition(double seconds) const
	{
		const double now = frameBound.load(std::memory_order_acquire) ? DecisionPeek(seconds) : seconds >= 0.0 ? seconds :
			std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		Transition t;
		t.toX = lastFactorX;
		t.toY = lastFactorY;
		t.weight = FadeWeight(now - fadeStart, fadeDuration);
		t.fromX = t.weight < 1.0 ? fadeFromX : lastFactorX;
		t.fromY = t.weight < 1.0 ? fadeFromY : lastFactorY;
		t.duration = fadeDuration;
		return t;
	}

	void Monitor::DeferTransitionWhileHeld(double activeX, double activeY, double now)
	{
		if (!LatchFixes())
			return;
		if (std::fabs(lastFactorX - activeX) <= 1e-9 && std::fabs(lastFactorY - activeY) <= 1e-9)
			return;
		// F35 (Route 1): warm-up held the factor change off the event frame itself. Never allow a
		// zero-fade hard switch on later release — upgrade any cut-armed fadeDuration == 0 to a
		// full CrossfadeSeconds() crossfade from the held active factors and refresh fadeStart.
		lastEventSwitchSequence = 0;
		const double resolvedNow = frameBound.load(std::memory_order_acquire)
			? DecisionPeek(now)
			: (now >= 0.0 ? now : std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
		if (!(fadeDuration > 0.0) || std::fabs(activeX - fadeFromX) > 1e-9 || std::fabs(activeY - fadeFromY) > 1e-9)
		{
			fadeFromX = activeX;
			fadeFromY = activeY;
			if (!(fadeDuration > 0.0))
				fadeDuration = CrossfadeSeconds();
		}
		fadeStart = resolvedNow;
	}

	void Monitor::EnsureCrossfadeOnFactorChange(double previousX, double previousY, double activeX, double activeY,
		double now, uint64_t renderSequence)
	{
		if (!LatchFixes())
			return;
		if (std::fabs(activeX - previousX) <= 1e-9 && std::fabs(activeY - previousY) <= 1e-9)
			return;
		const Transition tr = AutoTransition(now);
		if (tr.Active() && std::fabs(tr.toX - activeX) <= 1e-9 && std::fabs(tr.toY - activeY) <= 1e-9)
			return;
		// Only a zero-fade switch landing on its exact event frame (not held by warm-up) may hard-switch.
		if (renderSequence != 0 && lastEventSwitchSequence == renderSequence)
			return;
		StartCrossfade(previousX, previousY, activeX, activeY, now);
	}

	void Monitor::StartCrossfade(double fromX, double fromY, double toX, double toY, double now)
	{
		if (!LatchFixes())
			return;
		const double dur = CrossfadeSeconds();
		if (!(dur > 0.0))
			return;
		const double resolvedNow = frameBound.load(std::memory_order_acquire)
			? DecisionPeek(now)
			: (now >= 0.0 ? now : std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count());
		fadeFromX = fromX;
		fadeFromY = fromY;
		lastFactorX = toX;
		lastFactorY = toY;
		fadeStart = resolvedNow;
		fadeDuration = dur;
		lastEventSwitchSequence = 0;
	}

	double Monitor::FadeWeight(double elapsed, double duration)
	{
		if (!(duration > 0.0) || elapsed >= duration) return 1.0;
		if (elapsed <= 0.0) return 0.0;
		return elapsed / duration;
	}

	void Monitor::FadeMixTimestamps(double weight, float timestamps[2])
	{
		// libplacebo's frame mixer with the triangle filter (radius 1) samples each frame's weight
		// at its timestamp: the old path at -w, the new at 1 - w give (1 - w, w); at w = 0 the new
		// path is outside the radius and at w = 1 the old one is, so the endpoints are each path alone.
		const double w = (std::min)(1.0, (std::max)(0.0, weight));
		timestamps[0] = static_cast<float>(-w);
		timestamps[1] = static_cast<float>(1.0 - w);
	}

	float Monitor::FadeMixValue(float oldValue, float newValue, double weight)
	{
		// libplacebo's pl_render_image_mix on two frames (renderer.c): weights from the triangle
		// filter, frames outside its radius skipped, contributions at or below 1e-3 culled (never
		// the frame nearest to 0), normalised by their sum, accumulated in float.
		float ts[2];
		FadeMixTimestamps(weight, ts);
		const int nearest = std::fabs(ts[0]) <= std::fabs(ts[1]) ? 0 : 1;
		float weights[2] = { 0.0f, 0.0f };
		float sum = 0.0f;
		for (int i = 0; i < 2; ++i)
		{
			if (std::fabs(ts[i]) >= 1.0f) continue;
			const float wi = 1.0f - std::fabs(ts[i]);
			if (std::fabs(wi) <= 1e-3f && i != nearest) continue;
			weights[i] = wi;
			sum += wi;
		}
		if (sum <= 0.0f) return nearest == 0 ? oldValue : newValue;
		float out = 0.0f;
		out += (weights[0] / sum) * oldValue;
		out += (weights[1] / sum) * newValue;
		return out;
	}

	// ---- Frame-bound mode ----

	void Monitor::SetFrameBound(bool on, uint32_t leadFramesD)
	{
		const uint32_t lead = (std::min)(leadFramesD, static_cast<uint32_t>(1u << 20));
		const bool was = frameBound.load(std::memory_order_acquire);
		if (was == on && (!on || frameLead.load(std::memory_order_acquire) == lead)) return;   // off -> off: nothing to do
		{
			std::lock_guard<std::mutex> lock(mutex);
			heldHead = heldCount = 0;
			jobQueue.clear();
			visible = snapshot;
			lastWaitMissCause = WaitMissCause::None;
			lastWaitMissFramesLate = 0;
			lastWaitMissAnalyseMs = 0.0;
			timedOutThrough = 0;
			seenJobsDropped = seenHeldDropped = seenSubmitSkipped = 0;
		}
		{
			std::lock_guard<std::mutex> judgeLock(frameJudgeMutex);
			u7AheadHistory.clear();
		}
		{
			std::lock_guard<std::mutex> lock(outMutex);
			outstanding.clear();
		}
		outCv.notify_all();
		submitClock.Reset();
		decideClock.Reset();
		lastSubmit = -1e9;
		haveRateRaw = false;
		rateStalled = 0;
		haveBoundWaitSeq = false;
		lastBoundWaitSeq = 0;
		denseGridApplied.store(false, std::memory_order_release);
		// A fresh era: a reset carried from the previous era is superseded by this one's (autoReset
		// below), and reproducibility is judged per era (losses of the previous era are not this run's).
		pendingBoundReset.store(false, std::memory_order_release);
		releasedThrough.store(0, std::memory_order_release);
		jobsDropped.store(0, std::memory_order_relaxed);
		heldDropped.store(0, std::memory_order_relaxed);
		submitSkipped.store(0, std::memory_order_relaxed);
		engagedReactive.store(0, std::memory_order_relaxed);
		aheadMissedCount.store(0, std::memory_order_relaxed);
		waitsMissed.store(0, std::memory_order_relaxed);
		waitMissLatePollCount.store(0, std::memory_order_relaxed);
		waitMissDropOrBacklogCount.store(0, std::memory_order_relaxed);
		waitMissTimeoutCount.store(0, std::memory_order_relaxed);
		deterministicWaitCalls.store(0, std::memory_order_relaxed);
		deterministicWaitYields.store(0, std::memory_order_relaxed);
		lastFrameBoundSeconds.store(-1.0, std::memory_order_release);
		frameLead.store(lead, std::memory_order_release);
		frameBound.store(on, std::memory_order_release);
		// A fresh era on the render side (the clocks changed domain): no worker-side reset, so the
		// analysis already under way is not disturbed; what is visible is reset at the next Frame / AutoFactor.
		{
			std::lock_guard<std::mutex> causeLock(causeMutex);
			renderCauseText = "frame-bound mode changed";
			haveRenderCause = true;
		}
		epoch.fetch_add(1, std::memory_order_acq_rel);
		autoReset.store(true, std::memory_order_release);
	}

	void Monitor::UpdateFrameLead(uint32_t leadFramesD)
	{
		if (!frameBound.load(std::memory_order_acquire))
		{
			SetFrameBound(true, leadFramesD);
			return;
		}
		const uint32_t lead = (std::min)(leadFramesD, static_cast<uint32_t>(1u << 20));
		const uint32_t prev = frameLead.exchange(lead, std::memory_order_acq_rel);
		if (lead > prev)
			outCv.notify_all();
	}

	void Monitor::InjectResultForTest(const Snapshot& result, uint64_t sequence)
	{
		{
			std::lock_guard<std::mutex> evidenceGuard(evidenceMutex);
			std::lock_guard<std::mutex> lock(mutex);
			const std::string notRead = snapshot.notRead, error = snapshot.error;
			const uint64_t evidenceEpoch = snapshot.evidenceEpoch;
			snapshot = result;
			snapshot.notRead = notRead;
			snapshot.error = error;
			snapshot.evidenceEpoch = evidenceEpoch;
			if (snapshot.analysedSequence == 0)
				snapshot.analysedSequence = sequence;
			if (!frameBound.load(std::memory_order_acquire)) return;
			Job j;
			j.sequence = sequence;
			j.epoch = epoch.load(std::memory_order_acquire);
			PushHeld(j, false);
			analysedThrough.store(sequence, std::memory_order_release);
		}
		FinishSequence(sequence);
	}

	double Monitor::SourceClock::Advance(double raw, std::atomic<unsigned long long>& stepsBack)
	{
		if (!have)
		{
			have = true;
			lastRaw = raw;
			lastMapped = raw;
			return lastMapped;
		}
		if (raw < lastRaw)
		{
			// A seek (source time backwards): the mapped time holds, and goes on from here.
			stepsBack.fetch_add(1, std::memory_order_relaxed);
			lastRaw = raw;
			return lastMapped;
		}
		lastMapped += raw - lastRaw;
		lastRaw = raw;
		return lastMapped;
	}

	double Monitor::SourceClock::Peek(double raw) const
	{
		if (!have) return raw;
		return raw < lastRaw ? lastMapped : lastMapped + (raw - lastRaw);
	}

	double Monitor::DecisionNow(double seconds) { return decideClock.Advance(seconds, clockStepsBack); }

	double Monitor::DecisionPeek(double seconds) const { return decideClock.Peek(seconds); }

	void Monitor::SubmitJobForTest(const std::vector<float>& tiles, int count, double seconds, int nativeWidth, int nativeHeight,
		int baseTiles, int tileSize, double blackLevel, uint64_t sequence)
	{
		Job j;
		j.epoch = epoch.load(std::memory_order_acquire);
		j.streamKey = streamKey.load(std::memory_order_acquire);
		j.sequence = sequence;
		j.values = tiles;
		j.tiles = count;
		j.codeMaximum = 1023;
		j.scale = 1023.0;
		j.seconds = seconds;
		j.nativeWidth = nativeWidth;
		j.nativeHeight = nativeHeight;
		j.baseTiles = (std::min)(baseTiles, count);
		j.tileSize = tileSize;
		j.blackLevel = blackLevel;
		NoteSubmitted(sequence);
		{
			std::lock_guard<std::mutex> lock(mutex);
			if (jobQueue.size() >= kJobQueueCap)
			{
				FinishSequence(jobQueue.front().sequence);
				jobQueue.pop_front();
				jobsDropped.fetch_add(1, std::memory_order_relaxed);
			}
			jobQueue.push_back(std::move(j));
		}
		wake.notify_all();
	}

	void Monitor::SetWorkerPausedForTest(bool paused)
	{
		if (paused)
		{
			// Acquire evidenceMutex before mutex (same lock order as Worker/ResetEvidence) so any in-flight
			// analysis finishes before returning.
			std::lock_guard<std::mutex> evidenceGuard(evidenceMutex);
			std::lock_guard<std::mutex> lock(mutex);
			workerPausedForTest = true;
			return;
		}
		{
			std::lock_guard<std::mutex> lock(mutex);
			workerPausedForTest = false;
		}
		wake.notify_all();
	}

	void Monitor::NoteSubmitted(uint64_t sequence)
	{
		std::lock_guard<std::mutex> lock(outMutex);
		outstanding.push_back(sequence);
	}

	void Monitor::FinishSequence(uint64_t sequence)
	{
		bool erased = false;
		{
			std::lock_guard<std::mutex> lock(outMutex);
			for (auto it = outstanding.begin(); it != outstanding.end(); ++it)
			{
				if (*it == sequence)
				{
					outstanding.erase(it);
					erased = true;
					break;
				}
			}
		}
		if (erased)
			outCv.notify_all();
	}

	void Monitor::RecordWaitMissLocked(WaitMissCause cause, uint64_t framesLate, double analyseMs)
	{
		waitsMissed.fetch_add(1, std::memory_order_relaxed);
		switch (cause)
		{
		case WaitMissCause::LatePoll:
			waitMissLatePollCount.fetch_add(1, std::memory_order_relaxed);
			break;
		case WaitMissCause::DropOrBacklog:
			waitMissDropOrBacklogCount.fetch_add(1, std::memory_order_relaxed);
			break;
		case WaitMissCause::BoundedWaitTimeout:
			waitMissTimeoutCount.fetch_add(1, std::memory_order_relaxed);
			break;
		case WaitMissCause::None:
			break;
		}
		lastWaitMissCause = cause;
		lastWaitMissFramesLate = framesLate;
		lastWaitMissAnalyseMs = analyseMs >= 0.0 ? analyseMs : snapshot.analyseMs;
	}

	void Monitor::NoteWaitMissed()
	{
		NoteWaitMissed(WaitMissCause::BoundedWaitTimeout, 0);
	}

	void Monitor::NoteWaitMissed(WaitMissCause cause, uint64_t renderSequence, uint64_t framesLate, double analyseMs)
	{
		const uint64_t lead = frameLead.load(std::memory_order_acquire);
		const uint64_t through = renderSequence >= lead ? renderSequence - lead : 0u;
		uint64_t computedLate = framesLate;
		if (computedLate == 0 && renderSequence != 0)
		{
			const uint64_t done = analysedThrough.load(std::memory_order_acquire);
			computedLate = through > done ? (through - done) : 1u;
		}
		std::lock_guard<std::mutex> lock(mutex);
		if (cause == WaitMissCause::BoundedWaitTimeout)
		{
			const uint64_t mark = renderSequence != 0 ? through : releasedThrough.load(std::memory_order_acquire);
			if (mark > timedOutThrough)
				timedOutThrough = mark;
		}
		RecordWaitMissLocked(cause, computedLate, analyseMs);
	}

	void Monitor::BindLaneReadyProbe(VpSkeleton::AnalysisLane& lane)
	{
		auto lastSeq = std::make_shared<std::atomic<uint64_t>>(0);
		lane.SetReadyProbe(
			[this, lastSeq](uint64_t s) {
				lastSeq->store(s, std::memory_order_release);
				return ReadyFor(s);
			},
			[this, lastSeq]() {
				NoteWaitMissed(WaitMissCause::BoundedWaitTimeout, lastSeq->load(std::memory_order_acquire));
			});
	}

	void Monitor::UnbindLaneReadyProbe(VpSkeleton::AnalysisLane& lane)
	{
		lane.SetReadyProbe(nullptr, nullptr);
	}

	void Monitor::SetDeterministicWait(bool deterministic, uint32_t boundUs)
	{
		deterministicWaitBoundUs.store(boundUs, std::memory_order_release);
		deterministicWait.store(deterministic, std::memory_order_release);
	}

	void Monitor::SetDeterministicSlack(uint32_t presentSlackUs, uint32_t guardUs)
	{
		deterministicSlackUs.store(presentSlackUs, std::memory_order_release);
		deterministicGuardUs.store(guardUs, std::memory_order_release);
	}

	bool Monitor::DeterministicWait() const
	{
		return deterministicWait.load(std::memory_order_acquire);
	}

	unsigned long long Monitor::DeterministicWaitCalls() const
	{
		return deterministicWaitCalls.load(std::memory_order_relaxed);
	}

	unsigned long long Monitor::DeterministicWaitYields() const
	{
		return deterministicWaitYields.load(std::memory_order_relaxed);
	}

	bool Monitor::WaitForReadyDeterministic(uint64_t renderSequence, uint32_t presentSlackUs, uint32_t guardUs)
	{
		if (!frameBound.load(std::memory_order_acquire) || !deterministicWait.load(std::memory_order_acquire))
			return ReadyFor(renderSequence);
		deterministicWaitCalls.fetch_add(1, std::memory_order_relaxed);
		if (ReadyFor(renderSequence))
			return true;

		const bool useStoredSlack = (presentSlackUs == 0 && guardUs == 0);
		const VpSkeleton::WaitPolicy policy = MakeDeterministicPolicy(deterministicWaitBoundUs.load(std::memory_order_acquire),
			useStoredSlack ? deterministicSlackUs.load(std::memory_order_acquire) : presentSlackUs,
			useStoredSlack ? deterministicGuardUs.load(std::memory_order_acquire) : guardUs);
		const auto start = std::chrono::steady_clock::now();
		for (;;)
		{
			if (ReadyFor(renderSequence))
				return true;
			const long long elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
				std::chrono::steady_clock::now() - start).count();
			const uint32_t waitedUs = elapsed > 0
				? static_cast<uint32_t>((std::min)(elapsed, static_cast<long long>((std::numeric_limits<uint32_t>::max)())))
				: 0u;
			uint32_t waitMoreUs = 0;
			const VpSkeleton::WaitDecision decision = VpSkeleton::DecideWait(
				VpSkeleton::Variants::NonIdentical, true, VpSkeleton::SlotState::Writing, policy, waitedUs, &waitMoreUs);
			if (decision == VpSkeleton::WaitDecision::SealNow)
				return ReadyFor(renderSequence);
			if (decision == VpSkeleton::WaitDecision::BoundMissed)
			{
				NoteWaitMissed(WaitMissCause::BoundedWaitTimeout, renderSequence);
				return false;
			}
			deterministicWaitYields.fetch_add(1, std::memory_order_relaxed);
			const uint64_t lead = frameLead.load(std::memory_order_acquire);
			const uint64_t through = renderSequence >= lead ? renderSequence - lead : 0u;
			std::unique_lock<std::mutex> lock(outMutex);
			auto isReadyLocked = [&]() -> bool {
				if (outStopping || renderSequence < lead)
					return true;
				for (const uint64_t o : outstanding)
					if (o <= through)
						return false;
				return true;
			};
			if (isReadyLocked())
				return !outStopping;
			outCv.wait_for(lock, std::chrono::microseconds(waitMoreUs > 0 ? waitMoreUs : 1u), isReadyLocked);
			if (outStopping)
				return false;
		}
	}

	bool Monitor::ReadyFor(uint64_t s) const
	{
		const uint64_t lead = frameLead.load(std::memory_order_acquire);
		if (s < lead) return true;   // no frame <= s - D exists
		const uint64_t through = s - lead;
		std::lock_guard<std::mutex> lock(outMutex);
		for (const uint64_t o : outstanding)
			if (o <= through) return false;
		return true;
	}

	void Monitor::PushHeld(const Job& j, bool reset)
	{
		if (heldCount == kHeldCap)
		{
			heldHead = (heldHead + 1) % kHeldCap;   // the oldest result is dropped, counted
			--heldCount;
			heldDropped.fetch_add(1, std::memory_order_relaxed);
		}
		Held& h = held[(heldHead + heldCount) % kHeldCap];
		h.sequence = j.sequence;
		h.epoch = j.epoch;
		h.snap = snapshot;
		h.dense = denseGrid.load(std::memory_order_acquire);
		h.reset = reset;
		++heldCount;
	}

	void Monitor::ResetVisible()
	{
		visible.reading = false;
		visible.liveRatio = visible.declaredRatio = visible.frameRatio = 1.0;
		visible.confidence = 0.0;
		visible.axisRatioX = visible.axisRatioY = 1.0;
		visible.axisConfidence = 0.0;
		visible.kernel = -1;
		visible.kernelVotes = visible.kernelAgree = 0;
		++visible.discontinuities;
		std::lock_guard<std::mutex> causeLock(causeMutex);
		visible.lastDiscontinuity = haveRenderCause ? renderCauseText : std::string("discontinuity");
	}

	double Monitor::BeginBoundFrame(uint64_t sourceSequence, double seconds)
	{
		const double mapped = submitClock.Advance(seconds, clockStepsBack);
		// O#6: deterministic-only bounded ready wait (live mode returns immediately without sleeping).
		// WaitForReadyDeterministic fast-returns true with 0 yields when ReadyFor is already true,
		// incrementing DeterministicWaitCalls() so callers/tests distinguish deterministic checks from live mode.
		const bool detWait = deterministicWait.load(std::memory_order_acquire);
		bool waitedOk = true;
		if (detWait)
			waitedOk = WaitForReadyDeterministic(sourceSequence);
		// The renderer's order is Discontinuity -> Frame -> AutoFactor(s): a reset this release
		// consumed (the flagged discontinuity or a held worker reset) is carried to AutoFactor.
		if (ReleaseHeldFor(sourceSequence, detWait && !waitedOk))
			pendingBoundReset.store(true, std::memory_order_release);
		if (detWait)
		{
			haveBoundWaitSeq = true;
			lastBoundWaitSeq = sourceSequence;
		}
		return mapped;
	}

	bool Monitor::ReleaseHeldFor(uint64_t sequence, bool timedOut)
	{
		const uint64_t lead = frameLead.load(std::memory_order_acquire);
		const uint64_t through = sequence >= lead ? sequence - lead : 0;
		// A Discontinuity() (render thread, in frame order): a reset of what is visible, ahead of
		// anything analysed after it.
		const bool flagged = autoReset.exchange(false, std::memory_order_acq_rel);
		bool reset = false;
		std::lock_guard<std::mutex> lock(mutex);
		if (flagged)
		{
			ResetVisible();
			denseGridApplied.store(false, std::memory_order_release);
			releasedThrough.store(0, std::memory_order_release);   // a new stretch: earlier release points mean nothing
			timedOutThrough = 0;
			haveBoundWaitSeq = false;
			lastBoundWaitSeq = 0;
			reset = true;
		}
		if (timedOut && through > timedOutThrough)
			timedOutThrough = through;
		if (through > releasedThrough.load(std::memory_order_relaxed))
			releasedThrough.store(through, std::memory_order_release);
		const uint64_t era = epoch.load(std::memory_order_acquire);
		while (heldCount > 0)
		{
			Held& h = held[heldHead];
			if (h.epoch != era)
			{
				heldStale.fetch_add(1, std::memory_order_relaxed);
			}
			else if (h.sequence <= through)
			{
				visible = h.snap;
				denseGridApplied.store(h.dense, std::memory_order_release);
				if (h.reset) reset = true;
			}
			else
				break;
			heldHead = (heldHead + 1) % kHeldCap;
			--heldCount;
		}
		return reset;
	}

	static std::string DescribeBase(const Snapshot& s, double autoRatio, bool autoSelected)
	{
		char line[400];
		if (!s.notRead.empty())
		{
			snprintf(line, sizeof(line), "Source resolution: not read (%s)", s.notRead.c_str());
			return line;
		}
		if (!s.reading && !s.error.empty())
		{
			snprintf(line, sizeof(line), "Source resolution: not read (%s)", s.error.c_str());
			return line;
		}
		if (!s.reading)
		{
			snprintf(line, sizeof(line), "Source resolution: measuring%s%s", s.lastDiscontinuity.empty() ? "" : " (after ",
				s.lastDiscontinuity.empty() ? "" : (s.lastDiscontinuity + ")").c_str());
			return line;
		}
		const std::string liveText = SourceResolution::Describe(s.liveRatio, s.nativeHeight);
		const std::string declaredText = SourceResolution::Describe(s.declaredRatio, s.nativeHeight);
		char bits[32] = "";
		if (s.effectiveBits > 0.0) snprintf(bits, sizeof(bits), ", %.1f-bit", s.effectiveBits);
		char autoText[96] = "";
		if (autoSelected)
			snprintf(autoText, sizeof(autoText), "; auto %s", autoRatio < 1.0 ? ("re-based to " + SourceResolution::Describe(autoRatio, s.nativeHeight)).c_str() : "native");
		snprintf(line, sizeof(line), "Source resolution: %s (declared %s, confidence %.2f); bitrate quality %.2f%s%s",
			liveText.c_str(), declaredText.c_str(), s.confidence, s.bitrateQuality, bits, autoText);
		std::string text = line;
		if (s.codingUnavailable) text += "; coding evidence unavailable (" + s.codingWhy + "); source latch: distribution unavailable";   // P16 not acquired: shown, never silent
		if (s.codingWithoutMemo || s.codingWithoutMemoFrames > 0)   // P16's no-store fallback: shown, never silent
			text += "; coding evidence measured by its owner without a memo (no renderer store; " + std::to_string(s.codingWithoutMemoFrames) + " frame(s))";
		if (s.aheadCodingNeutral) text += "; look-ahead reads the ratio only (coding evidence not measured there)";
		return text;
	}

	std::string Describe(const Snapshot& s, double autoRatio, bool autoSelected)
	{
		std::string text = DescribeBase(s, autoRatio, autoSelected);
		if (s.u7SceneFallback > 0)
			text += "; U7 scene fallback " + std::to_string(s.u7SceneFallback) +
				(s.u7SceneFallbackWhy.empty() ? std::string() : " (" + s.u7SceneFallbackWhy + ")");
		if (s.p4StatsFallback > 0)
			text += "; P4 stats fallback " + std::to_string(s.p4StatsFallback) +
				(s.p4StatsFallbackWhy.empty() ? std::string() : " (" + s.p4StatsFallbackWhy + ")");
		if (s.nativeReadbackFailed)
			text += "; D3D11 non-blocking readback failed (blocking libplacebo readback)";
		if (!s.historyNote.empty()) text += "; " + s.historyNote;
		if (!s.chainNote.empty()) text += "; " + s.chainNote;
		if (autoSelected && !s.conventionNote.empty()) text += "; " + s.conventionNote;   // AutoFactors refreshes it only under auto
		if (s.aheadMissed != 0)
			text += "; look-ahead verdict missed " + std::to_string(s.aheadMissed) + "x (not ready at its cut: no engage on it)";
		if (s.postedDropped > 0)   // capture-thread discontinuities lost to the queue bound: shown, never silent
			text += "; posted discontinuities dropped: " + std::to_string(s.postedDropped);
		if (s.aheadReWalkFrames > 0)   // the queued frames walked again after a reset: shown, never log-only
			text += "; look-ahead re-walk after reset: " + std::to_string(s.aheadReWalkFrames) + " frames, last cause " + s.aheadReWalkCause;
		if (!s.frameBound) return text;
		char bound[200];
		snprintf(bound, sizeof(bound), "; frame-bound D=%u: held %u, dropped %llu, stale %llu, jobs dropped %llu, copies skipped %llu, waits missed %llu, clock steps back %llu",
			s.frameLead, s.heldNow, s.heldDropped, s.heldStale, s.jobsDropped, s.submitSkipped, s.waitsMissed, s.clockStepsBack);
		std::string out = text + bound;
		if (s.engagedReactive != 0)
			out += "; engaged " + std::to_string(s.engagedReactive) + "x without the look-ahead (reactive fallback: the cut could not be read ahead)";
		if (s.waitsMissed != 0)
		{
			char miss[256];
			snprintf(miss, sizeof(miss),
				"; last wait miss: %s (%llu frames late, analyseMs %.1f; late poll %llu, drop/backlog %llu, wait timeout %llu)",
				WaitMissCauseText(s.lastWaitMissCause),
				static_cast<unsigned long long>(s.lastWaitMissFramesLate),
				s.lastWaitMissAnalyseMs,
				s.waitMissLatePoll,
				s.waitMissDropOrBacklog,
				s.waitMissTimeout);
			out += miss;
		}
		if (s.heldDropped != 0 || s.jobsDropped != 0 || s.submitSkipped != 0 || s.waitsMissed != 0)
			out += " (analyses were lost to timing: this run is not reproducible)";
		return out;
	}

	ClassicalRefDetailSnapshot CaptureTrackerReferenceDetails(
		const SourceResolution::Tracker& tracker,
		const SourceResolution::Tracker& trackerH,
		const SourceResolution::Tracker& trackerV,
		int rasterW, int rasterH,
		bool chainLatched,
		ClassicalRefDetailSnapshot* retained)
	{
		ClassicalRefDetailSnapshot out;
		out.tolerance = tracker.GetSettings().tolerance;
		out.detailMarginDecades = tracker.GetSettings().detailMarginDecades;
		out.nativeFloorDecades = tracker.GetSettings().nativeFloorDecades;

		auto isFiniteRef = [](double v) { return std::isfinite(v); };
		auto entryHasFinite = [&](const ClassicalRefDetailSnapshot::Entry& e) {
			return isFiniteRef(e.refH) || isFiniteRef(e.refV) || isFiniteRef(e.refComb);
		};

		bool anyFreshFinite = false;
		auto addRef = [&](double r) {
			if (!std::isfinite(r) || !(r > 0.0) || !(r < 1.0))
				return;
			for (size_t i = 0; i < out.entries.size(); ++i)
				if (std::fabs(out.entries[i].ratio - r) <= 1e-6)
					return;
			ClassicalRefDetailSnapshot::Entry e;
			e.ratio = r;
			e.refH = trackerH.ReferenceDetail(r);
			e.refV = trackerV.ReferenceDetail(r);
			e.refComb = tracker.ReferenceDetail(r);
			if (entryHasFinite(e))
				anyFreshFinite = true;
			out.entries.push_back(e);
		};

		addRef(tracker.Ratio());
		addRef(tracker.Candidate());
		addRef(trackerH.Ratio());
		addRef(trackerH.Candidate());
		addRef(trackerV.Ratio());
		addRef(trackerV.Candidate());
		// SID fix M5 (owner 11-08 22:40, doc 115 row 11, vp-general-not-fixed): the candidate ratios come from the SCALING module's
		// published geometries on this raster (plus the trackers' own ratios above), never from a private list in source identity.
		if (rasterW > 0 && rasterH > 0)
		{
			std::size_t gCount = 0;
			const Scaling::GeometrySet::Geometry* geoms = Scaling::GeometrySet::Geometries(gCount);
			for (std::size_t gi = 0; gi < gCount; ++gi)
			{
				double grx[2], gry[2];
				const int forms = Scaling::GeometrySet::RatioForms(geoms[gi], rasterW, rasterH, grx, gry);
				for (int fi = 0; fi < forms; ++fi)
				{
					addRef(grx[fi]);
					addRef(gry[fi]);
				}
			}
		}

		if (retained != nullptr)
		{
			if (chainLatched)
			{
				// Merge retained finite references where the live tracker window was cleared (Shadow mode)
				// or expired (> 120 s windowSeconds) while the chain remains latched.
				const double matchTol = (std::isfinite(out.tolerance) && out.tolerance > 0.0) ? out.tolerance : 0.03;
				for (size_t i = 0; i < out.entries.size(); ++i)
				{
					ClassicalRefDetailSnapshot::Entry& e = out.entries[i];
					if (isFiniteRef(e.refH) && isFiniteRef(e.refV) && isFiniteRef(e.refComb))
						continue;
					int bestIdx = -1;
					double bestDiff = matchTol;
					for (size_t k = 0; k < retained->entries.size(); ++k)
					{
						const double d = std::fabs(retained->entries[k].ratio - e.ratio);
						if (d <= bestDiff)
						{
							bestDiff = d;
							bestIdx = static_cast<int>(k);
						}
					}
					if (bestIdx >= 0)
					{
						const ClassicalRefDetailSnapshot::Entry& re = retained->entries[static_cast<size_t>(bestIdx)];
						if (!isFiniteRef(e.refH) && isFiniteRef(re.refH)) e.refH = re.refH;
						if (!isFiniteRef(e.refV) && isFiniteRef(re.refV)) e.refV = re.refV;
						if (!isFiniteRef(e.refComb) && isFiniteRef(re.refComb)) e.refComb = re.refComb;
					}
				}
				for (size_t k = 0; k < retained->entries.size(); ++k)
				{
					const ClassicalRefDetailSnapshot::Entry& re = retained->entries[k];
					if (!entryHasFinite(re))
						continue;
					bool present = false;
					for (size_t i = 0; i < out.entries.size(); ++i)
						if (std::fabs(out.entries[i].ratio - re.ratio) <= 1e-6)
						{
							present = true;
							break;
						}
					if (!present)
						out.entries.push_back(re);
				}
				bool anyMergedFinite = false;
				for (size_t i = 0; i < out.entries.size(); ++i)
					if (entryHasFinite(out.entries[i]))
					{
						anyMergedFinite = true;
						break;
					}
				if (anyMergedFinite)
					*retained = out;
			}
			else
			{
				if (anyFreshFinite)
					*retained = out;
				else
					retained->entries.clear();
			}
		}

		return out;
	}

	SourceIdentity::Chain::ClassicalFreshInput BuildClassicalFreshForChain(
		const SourceResolution::FrameReading& frame,
		const ClassicalRefDetailSnapshot& refs,
		bool mixedNow,
		uint64_t frameSeq,
		int64_t timeUs,
		double analysisIntervalSec)
	{
		// Stage S2 (B1 / M1 / NEW-H1): forward fresh per-frame informative classical reading (NEVER sticky
		// tracker native state!) for ChainJointLatch / ChainStepMark.
		// Rule 4: subtitle and inFade are explicitly false here because SourceResolutionMonitor does not yet
		// receive a dedicated subtitle-overlay or fade-detector feed.
		const double freshH = (frame.informative() && frame.ratioH < 1.0) ? frame.ratioH : (frame.informative() ? frame.ratio : 1.0);
		const double freshV = (frame.informative() && frame.ratioV < 1.0) ? frame.ratioV : (frame.informative() ? frame.ratio : 1.0);
		SourceIdentity::Chain::ClassicalFreshInput cfi;
		cfi.valid = frame.informative();
		cfi.ratioH = freshH;
		cfi.ratioV = freshV;
		cfi.detailAbove = false;   // B1: NEVER pass sticky tracker detailAboveRaw here; per-candidate check lives in detailAboveAtRatio
		cfi.mixed = mixedNow;
		cfi.subtitle = false;      // Rule 4: not yet fed from SourceResolutionMonitor.cpp
		cfi.inFade = false;        // Rule 4: not yet fed from SourceResolutionMonitor.cpp
		cfi.frameSeq = frameSeq;
		cfi.timeUs = timeUs;
		cfi.analysisIntervalSec = analysisIntervalSec;

		if (frame.informative() && !frame.verticalPower.empty() && !frame.horizontalPower.empty())
		{
			struct DetailAboveSnapshot
			{
				SourceResolution::FrameReading frame;
				ClassicalRefDetailSnapshot refs;
			};
			std::shared_ptr<DetailAboveSnapshot> snap = std::make_shared<DetailAboveSnapshot>();
			// Copy only the physical per-frame spectral/floor/contrast fields needed by DetailAbove & PositiveDetailAboveNoRef.
			snap->frame.tiles = frame.tiles;
			snap->frame.informativeTiles = frame.informativeTiles;
			snap->frame.ratio = frame.ratio;
			snap->frame.ratioV = frame.ratioV;
			snap->frame.ratioH = frame.ratioH;
			snap->frame.verticalPower = frame.verticalPower;
			snap->frame.horizontalPower = frame.horizontalPower;
			snap->frame.effectiveBits = frame.effectiveBits;
			snap->frame.mixed = frame.mixed;
			snap->frame.black = frame.black;
			snap->frame.quantisationFloor = frame.quantisationFloor;
			snap->frame.contrast = frame.contrast;
			snap->refs = refs;

			cfi.detailAboveAtRatio = [snap](double rx, double ry) -> bool {
				const double tol = (std::isfinite(snap->refs.tolerance) && snap->refs.tolerance > 0.0)
					? snap->refs.tolerance : 0.03;
				const double detailMargin = std::isfinite(snap->refs.detailMarginDecades)
					? snap->refs.detailMarginDecades : 0.07;
				const double nativeFloor = std::isfinite(snap->refs.nativeFloorDecades)
					? snap->refs.nativeFloorDecades : 0.5;

				auto findRef = [&](double r, double& refH, double& refV, double& refComb) -> bool {
					refH = std::numeric_limits<double>::infinity();
					refV = std::numeric_limits<double>::infinity();
					refComb = std::numeric_limits<double>::infinity();
					if (!std::isfinite(r) || !(r > 0.0) || !(r < 1.0))
						return false;
					int bestIdx = -1;
					double bestDiff = tol;
					for (size_t i = 0; i < snap->refs.entries.size(); ++i)
					{
						const double d = std::fabs(snap->refs.entries[i].ratio - r);
						if (d <= bestDiff)
						{
							bestDiff = d;
							bestIdx = static_cast<int>(i);
						}
					}
					if (bestIdx < 0)
						return false;
					refH = snap->refs.entries[static_cast<size_t>(bestIdx)].refH;
					refV = snap->refs.entries[static_cast<size_t>(bestIdx)].refV;
					refComb = snap->refs.entries[static_cast<size_t>(bestIdx)].refComb;
					return true;
				};

				const SourceResolution::FrameReading axisH = SourceResolution::AxisFrame(snap->frame, false);
				const SourceResolution::FrameReading axisV = SourceResolution::AxisFrame(snap->frame, true);
				// NEW-HIGH-1: active-coherence guard. When this frame's own mirror coherence already confirmed an
				// upscale at or below the queried ratio, do NOT fire detail_above (sub-harmonics strictly below
				// the frame's coherent ratio, e.g. 0.25 when frameH == 0.5, remain checked).
				const double frameH = (snap->frame.ratioH < 1.0) ? snap->frame.ratioH : snap->frame.ratio;
				const double frameV = (snap->frame.ratioV < 1.0) ? snap->frame.ratioV : snap->frame.ratio;

				bool hasRefX = false;
				if (std::isfinite(rx) && rx > 0.0 && rx < 1.0 && !(frameH < 1.0 && frameH <= rx + tol))
				{
					double refHx = 0.0, refVx = 0.0, refCx = 0.0;
					const bool found = findRef(rx, refHx, refVx, refCx);
					hasRefX = found && (std::isfinite(refHx) || std::isfinite(refCx));
					if (hasRefX)
					{
						if (std::isfinite(refHx) &&
							SourceResolution::PositiveDetailAboveWithRef(axisH, rx, refHx, detailMargin, nativeFloor))
							return true;
						if (std::isfinite(refCx) &&
							SourceResolution::PositiveDetailAboveWithRef(axisH, rx, refCx, detailMargin, nativeFloor))
							return true;
					}
					else if (SourceResolution::PositiveDetailAboveNoRef(axisH, rx, detailMargin, nativeFloor))
					{
						return true;
					}
				}

				bool hasRefY = false;
				if (std::isfinite(ry) && ry > 0.0 && ry < 1.0 && !(frameV < 1.0 && frameV <= ry + tol))
				{
					double refHy = 0.0, refVy = 0.0, refCy = 0.0;
					const bool found = findRef(ry, refHy, refVy, refCy);
					hasRefY = found && (std::isfinite(refVy) || std::isfinite(refCy));
					if (hasRefY)
					{
						if (std::isfinite(refVy) &&
							SourceResolution::PositiveDetailAboveWithRef(axisV, ry, refVy, detailMargin, nativeFloor))
							return true;
						if (std::isfinite(refCy) &&
							SourceResolution::PositiveDetailAboveWithRef(axisV, ry, refCy, detailMargin, nativeFloor))
							return true;
					}
					else if (SourceResolution::PositiveDetailAboveNoRef(axisV, ry, detailMargin, nativeFloor))
					{
						return true;
					}
				}

				if (std::isfinite(rx) && std::isfinite(ry) && rx > 0.0 && rx < 1.0 && ry > 0.0 && ry < 1.0 &&
					std::fabs(rx - ry) <= tol)
				{
					const double rMid = 0.5 * (rx + ry);
					if (!(snap->frame.ratio < 1.0 && snap->frame.ratio <= rMid + tol))
					{
						double refHc = 0.0, refVc = 0.0, refComb = 0.0;
						const bool found = findRef(rMid, refHc, refVc, refComb);
						if (found && std::isfinite(refComb))
						{
							if (SourceResolution::PositiveDetailAboveWithRef(snap->frame, rMid, refComb, detailMargin, nativeFloor))
								return true;
						}
						else if (!hasRefX && !hasRefY &&
							SourceResolution::PositiveDetailAboveNoRef(snap->frame, rMid, detailMargin, nativeFloor))
						{
							return true;
						}
					}
				}

				return false;
			};
		}

		return cfi;
	}
}
